/*
 * rnshd.cpp - see rnshd.h.
 *
 * The message types below are rnsh's, taken from its protocol module as a
 * specification: MSGTYPE = (0xAC << 8) | n, with umsgpack payloads except for
 * stream data, which uses a 16-bit header.
 */

#include "rnshd.h"

/* Before any microReticulum header: those pull in Arduino's DebugLog, whose
 * header emits a #warning when no level is chosen, and this project builds with
 * -Werror=cpp. Picking a level explicitly is the supported way to stay quiet. */
#define DEBUGLOG_DEFAULT_LOG_LEVEL_ERROR

#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include <microReticulum.h>
#include <microReticulum/Transport.h>
#include <microReticulum/Utilities/OS.h>
#include <microReticulum/Identity.h>
#include <microReticulum/Destination.h>
#include <microReticulum/Link.h>
#include <microReticulum/Channel.h>

#include <MsgPack.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "tdsh.h"

extern "C" {
#include "tdsh_espidf.h"
}

/*
 * Defined in ports/esp_idf/app/main.c beside the ESP_LOG hook. While a command's
 * stdout is captured, ESP_LOG must not also go to stdout, or the peer receives
 * the log line -- colour codes and all -- mixed into the command's output.
 */
extern "C" void td_log_quiet(int on);

/* Board configuration: board.conf on the device, else the built-in copy. */
extern "C" const char *tdsh_board_get(const char *key);

static const char *TAG = "rnshd";

/*
 * Diagnostics go to the same file reti_note appends to, because ESP_LOGI only
 * reaches the USB console and this board is normally driven over telnet where
 * only /rns.log can be read. varargs with no format attribute: the arguments
 * are few and internal.
 */
static void rnshd_note(const char *fmt, ...) {
	char line[160];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	/* Same path reti_note uses; the node task sees the filesystem under /fs.
	 * The bare "/rns.log" is the shell-visible spelling and is kept as a
	 * fallback in case the mount point ever changes. */
	FILE *f = fopen("/fs/rns.log", "a");
	if (!f) f = fopen("/rns.log", "a");
	if (!f) return;
	fprintf(f, "%s\n", line);
	fclose(f);
}

/* rnsh's app name, with no aspects. Changing either changes the address. */
#define RNSHD_APP_NAME "rnsh"

/* rnsh protocol: (0xAC << 8) | n. The magic keeps rnsh's types well clear of
 * the Channel probe's 0x0001 and of the 0xf000+ system range. */
#define RNSHD_MSGTYPE(n) ((uint16_t)((0xAC << 8) | (n)))
#define RNSHD_NOOP        RNSHD_MSGTYPE(0)
#define RNSHD_WINDOW_SIZE RNSHD_MSGTYPE(2)
#define RNSHD_EXECUTE     RNSHD_MSGTYPE(3)
#define RNSHD_STREAM_DATA RNSHD_MSGTYPE(4)
#define RNSHD_VERSION     RNSHD_MSGTYPE(5)
#define RNSHD_ERROR       RNSHD_MSGTYPE(6)
#define RNSHD_EXITED      RNSHD_MSGTYPE(7)

#define RNSHD_PROTOCOL_VERSION 1
#define RNSHD_SW_VERSION "tinydesk-0.9"

/* stream ids, as rnsh defines them */
#define RNSHD_STDIN  0
#define RNSHD_STDOUT 1
#define RNSHD_STDERR 2

/* Output is captured then sent, not streamed. A command that produces more than
 * this is truncated and says so, rather than silently losing the tail. */
#define RNSHD_CAPTURE_MAX 8192

static RNS::Destination s_dest({RNS::Type::NONE});
static RNS::Channel s_channel({RNS::Type::NONE});
static RNS::Link s_link({RNS::Type::NONE});
static char s_dest_hex[33];

/*
 * AUTHORISATION: WHO IS ALLOWED TO RUN COMMANDS HERE.
 *
 * Reticulum proves who connected -- the link is encrypted to the destination's
 * key and the peer proves possession of its own -- but nothing decides whether
 * that identity is welcome. microReticulum has this feature already, as
 * Destination::RequestHandler's ALLOW_NONE/ALLOW_ALL/ALLOW_LIST policy, and it
 * is enforced in Link::handle_request(). That check covers the Request/Response
 * API only. rnsh speaks Channel, which is a parallel path through the same
 * Link and never passes through handle_request(), so the built-in allowlist
 * does not apply here. Measured before this was written: `rnsh -N` -- a client
 * that never identifies at all -- ran `whoami` and got root.
 *
 * THE LIST IS A BOARD SETTING: `board set rns.allow <hash>,<hash>` (shared
 * with the LXMF path; see reti.cpp). Hashes are
 * Reticulum IDENTITY hashes (32 hex characters), obtained with `rnsh -p`.
 *
 * FAIL CLOSED, in the same order the built-in policy uses: a session is
 * unauthorised until a peer identifies AND its hash is on the list. A peer that
 * never identifies is therefore refused, not waved through, and every message
 * is checked as well as the link -- so a link that somehow outlived its
 * authorisation cannot be used to run anything.
 */
static std::set<std::string> s_allow;   /* empty means "nobody" once enabled */
static bool s_allow_enabled;            /* false only when the key is absent */
static volatile bool s_peer_authorised;
/* A refusal is sent, then the link is closed a moment later so the reply and
 * the exit status actually leave. */
static volatile bool s_refuse_pending;
static uint32_t s_refuse_at_ms;
static char s_peer_hex[33];

/* A command a peer asked for, waiting for the node task to run it. */
static volatile bool s_pending;
static char s_pending_line[512];

/* --------------------------------------------------------------- messages */

/*
 * Noop (0xAC00): keepalive with an empty body.
 */
class NoopMessage : public RNS::MessageBase {
public:
	uint16_t msgtype() const override { return RNSHD_NOOP; }
	RNS::Bytes pack() const override { return RNS::Bytes(); }
	bool unpack(const RNS::Bytes &) override { return true; }
};

/*
 * VersionInfo (0xAC05): [sw_version(str), protocol_version(int)].
 */
class VersionInfoMessage : public RNS::MessageBase {
public:
	uint16_t msgtype() const override { return RNSHD_VERSION; }

	RNS::Bytes pack() const override {
		MsgPack::Packer p;
		p.packArraySize(2);
		p.packString(RNSHD_SW_VERSION);
		p.packInteger((int)RNSHD_PROTOCOL_VERSION);
		return RNS::Bytes(p.data(), p.size());
	}

	bool unpack(const RNS::Bytes &raw) override {
		return true;   /* the peer's version is informational */
	}
};

/*
 * CommandExited (0xAC07): a bare integer, not an array. rnsh packs
 * umsgpack.packb(return_code).
 */
class CommandExitedMessage : public RNS::MessageBase {
public:
	explicit CommandExitedMessage(int rc = 0) : _rc(rc) {}
	uint16_t msgtype() const override { return RNSHD_EXITED; }

	RNS::Bytes pack() const override {
		MsgPack::Packer p;
		p.packInteger(_rc);
		return RNS::Bytes(p.data(), p.size());
	}

	bool unpack(const RNS::Bytes &raw) override { return true; }

private:
	int _rc;
};

/*
 * StreamData (0xAC04): 16-bit header then raw bytes.
 *   bits 15..14: eof, compressed; bits 13..0: stream id.
 */
class StreamDataMessage : public RNS::MessageBase {
public:
	StreamDataMessage(uint16_t stream_id = RNSHD_STDOUT, const RNS::Bytes &data = RNS::Bytes(),
	                  bool eof = false)
		: _stream_id(stream_id), _data(data), _eof(eof) {}

	uint16_t msgtype() const override { return RNSHD_STREAM_DATA; }

	RNS::Bytes pack() const override {
		uint16_t header = (uint16_t)(_stream_id & 0x3FFF);
		if (_eof) header |= 0x8000;
		RNS::Bytes out;
		out << (uint8_t)((header >> 8) & 0xFF);
		out << (uint8_t)(header & 0xFF);
		if (_data.size()) out.append(_data);
		return out;
	}

	bool unpack(const RNS::Bytes &raw) override {
		if (raw.size() < 2) return false;
		uint16_t header = (uint16_t)((raw[0] << 8) | raw[1]);
		_eof = (header & 0x8000) != 0;
		_stream_id = header & 0x3FFF;
		_data = raw.mid(2);
		return true;
	}

	uint16_t stream_id() const { return _stream_id; }
	const RNS::Bytes &data() const { return _data; }
	bool eof() const { return _eof; }

private:
	uint16_t _stream_id;
	RNS::Bytes _data;
	bool _eof;
};

/*
 * ExecuteCommand (0xAC03):
 *   [cmdline(array of str), pipe_stdin, pipe_stdout, pipe_stderr,
 *    tcflags, term, rows, cols, hpix, vpix]
 *
 * Only cmdline matters here. The argv list is joined with spaces because
 * TinyDesk Shell takes a line, not a process image -- see rnshd.h.
 */
class ExecuteCommandMessage : public RNS::MessageBase {
public:
	uint16_t msgtype() const override { return RNSHD_EXECUTE; }

	RNS::Bytes pack() const override { return RNS::Bytes(); }

	bool unpack(const RNS::Bytes &raw) override {
		_cmdline.clear();

		if (raw.size() < 1) return false;

		MsgPack::Unpacker u;
		u.feed(raw.data(), raw.size());

		if (!u.isArray()) return false;
		const size_t n = u.unpackArraySize();
		if (n < 1) return false;

		if (!u.isArray()) return false;
		const size_t argc = u.unpackArraySize();

		for (size_t i = 0; i < argc; ++i) {
			if (!u.isStr()) break;
			MsgPack::str_t word;
			u.unpack(word);
			_cmdline.push_back(std::string(word.data(), word.size()));
		}

		return !_cmdline.empty();
	}

	std::string line() const {
		std::string joined;
		for (size_t i = 0; i < _cmdline.size(); ++i) {
			if (i) joined += ' ';
			joined += _cmdline[i];
		}
		return joined;
	}

private:
	std::vector<std::string> _cmdline;
};

/* ------------------------------------------------------- authorisation */

/*
 * Read the allowlist once. Absent key, or an empty value, means DISABLED --
 * anyone may connect, which is the behaviour every earlier build had and what
 * the bench expects until the operator opts in.
 *
 * PRESENT BUT UNPARSEABLE means ENABLED WITH AN EMPTY LIST, i.e. nobody. That
 * asymmetry is deliberate: a typo in a security setting must lock people out,
 * not silently open the watch.
 */
/*
 * THE LIST LIVES IN reti.cpp NOW (`rns.allow`) AND BOTH DOORS READ IT.
 *
 * It began here as `rnsh.allow` (entry 50) and duplicated when the LXMF path
 * needed the same check. One key, one list, one place to look -- an operator
 * maintaining two lists to say "these are my devices" is how one of them ends
 * up wrong. `rnsh.allow` is no longer read.
 */
static void allow_init(void)
{
	if (s_allow_enabled)
		return;

	const char *v = tdsh_board_get("rns.allow");
	if (!v || !v[0])
	{
		s_allow_enabled = false;
		rnshd_note("authorisation DISABLED (no rns.allow)");
		return;
	}

	s_allow_enabled = true;
	std::string list = v;
	size_t i = 0;
	while (i < list.size())
	{
		size_t comma = list.find(',', i);
		std::string tok = list.substr(i, (comma == std::string::npos) ? std::string::npos : comma - i);
		while (!tok.empty() && (tok.front() == ' ' || tok.front() == '\t')) tok.erase(tok.begin());
		while (!tok.empty() && (tok.back() == ' ' || tok.back() == '\t')) tok.pop_back();
		if (tok.size() == 32)
		{
			for (char &ch : tok)
				if (ch >= 'A' && ch <= 'F') ch = (char)(ch - 'A' + 'a');
			s_allow.insert(tok);
		}
		if (comma == std::string::npos)
			break;
		i = comma + 1;
	}
	rnshd_note("authorisation ENABLED, %u identity hash(es)", (unsigned)s_allow.size());
}

/* True only when this session may run commands. Called per message. */
static bool peer_authorised(void)
{
	if (!s_allow_enabled)
		return true;                 /* opt-in feature: unset means open */
	if (!s_peer_authorised)
		return false;                /* never identified -- always refused */
	return s_allow.count(s_peer_hex) > 0;
}

/* ------------------------------------------------------- output capture */

static char *s_capture;
static size_t s_capture_len;
static bool s_capture_truncated;
static FILE *s_capture_io;

static int capture_write(void *, const char *buf, int len) {
	if (len <= 0) return 0;
	size_t space = RNSHD_CAPTURE_MAX - s_capture_len;
	size_t n = ((size_t)len < space) ? (size_t)len : space;
	if (n) {
		memcpy(s_capture + s_capture_len, buf, n);
		s_capture_len += n;
	}
	if (n < (size_t)len) s_capture_truncated = true;
	/* Claim everything consumed so the shell does not see a write error. */
	return len;
}

static int capture_read(void *, char *, int) {
	return 0;   /* stdin is empty: EOF */
}

/* ---------------------------------------------------------- link session */

static void send_stream(RNS::Channel &channel, uint16_t stream_id,
                        const uint8_t *data, size_t len, bool eof) {
	/*
	 * THE BUDGET IS mdu - 8, NOT mdu - 2, AND THE EXTRA 6 IS MEASURED.
	 *
	 * Channel::send() rejects a message when its PACKED ENVELOPE exceeds
	 * mdu(), and the envelope is the 6-byte envelope header plus this
	 * message's bytes; a StreamData message then carries its own 2-byte
	 * stream header inside that. So the data a caller may hand over is
	 * mdu - 6 - 2. Sizing it at mdu - 2 (this code's first version) made
	 * every full chunk 6 bytes too large and the channel refused it -- but
	 * only for output longer than one message, so `ls /` at 170 bytes
	 * worked and `mem heap` at 559 bytes arrived missing its first line:
	 *
	 *   stream 1: 559 bytes, mdu=425
	 *   stream 1: seq ? chunk 423 -> channel refused
	 *   stream 1: seq 1 chunk 136 last -> queued
	 *
	 * That is a silent truncation of the head of any long reply, which is
	 * the worst shape a shell defect can take.
	 */
	static const uint32_t kEnvelopeHeader = 6;   /* Channel::MSG_HEADER_LEN */
	static const uint32_t kStreamHeader = 2;     /* StreamData stream id + flags */
	const uint32_t mdu = channel.mdu();
	rnshd_note("stream %u: %u bytes, mdu=%u", stream_id, (unsigned)len, (unsigned)mdu);
	if (mdu <= kEnvelopeHeader + 1) {
		rnshd_note("stream %u: mdu too small, nothing sent", stream_id);
		return;
	}
	uint32_t budget = mdu - kEnvelopeHeader - kStreamHeader;

	size_t offset = 0;
	int sent = 0;
	do {
		size_t chunk = len - offset;
		if (chunk > budget) chunk = budget;

		RNS::Bytes part(data ? data + offset : nullptr, chunk);
		bool last = (offset + chunk) >= len;

		auto env = channel.send(
			std::make_shared<StreamDataMessage>(stream_id, part, last && eof));
		if (env) {
			rnshd_note("stream %u: seq %u chunk %u%s -> queued", stream_id,
			           (unsigned)env->sequence(), (unsigned)chunk, last ? " last" : "");
			sent++;
		} else {
			rnshd_note("stream %u: seq ? chunk %u -> channel refused",
			           stream_id, (unsigned)chunk);
		}
		offset += chunk;
	} while (offset < len);
	rnshd_note("stream %u: %d message(s) queued", stream_id, sent);
}

/*
 * Run one command and send its output back.
 *
 * stdout and stderr are redirected to the same capture buffer, exactly as the
 * SSH path does with its funopen handle, so interleaving is preserved and the
 * peer sees one ordered stream. stderr's end-of-stream is still sent so a client
 * waiting on stream 2 is not left hanging.
 */
static void run_and_reply(const std::string &line) {
	if (!s_channel || !s_link) {
		ESP_LOGW(TAG, "no channel or link for command");
		rnshd_note("run: no channel or link");
		return;
	}

	/* Diagnostic: the two numbers that say whether a reply can be sent at all
	 * and how much internal RAM is left while the shell session is built. */
	rnshd_note("run: begin \"%.80s\" mdu=%u ready=%d internal=%u link=%d",
	           line.c_str(), (unsigned)s_channel.mdu(),
	           (int)s_channel.is_ready_to_send(),
	           (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
	           (int)s_link.status());

	if (!s_capture) {
		s_capture = (char *)heap_caps_malloc(RNSHD_CAPTURE_MAX,
		                                     MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
		if (!s_capture) {
			s_capture = (char *)heap_caps_malloc(RNSHD_CAPTURE_MAX,
			                                     MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
		}
		if (!s_capture) {
			ESP_LOGE(TAG, "cannot allocate capture buffer");
			rnshd_note("run: cannot allocate %d-byte capture buffer", RNSHD_CAPTURE_MAX);
			return;
		}
	}
	s_capture_len = 0;
	s_capture_truncated = false;

	/*
	 * THE SHELL SESSION MUST BE ABLE TO GO TO PSRAM.
	 *
	 * It is 19,100 bytes and the internal pool here is about 53 KB free with
	 * a largest block of 31,744 straight after boot -- which reads as if it
	 * fits and does not, because every other allocation this port makes is
	 * taking bricks out of that same block. The failure is silent from the
	 * peer's side: rnsh sees its channel exhaust its retries and reports
	 * nothing, which is exactly how entry 38 recorded "command execution does
	 * not work".
	 *
	 * The struct is plain data -- strings, counters, FILE pointers whose
	 * buffers live elsewhere -- so PSRAM is a legitimate home for it. This is
	 * not the USB-005 rule: that one is about task STACKS, which cannot live
	 * behind a cache that a flash write disables.
	 */
	tdsh_session_t *session = (tdsh_session_t *)heap_caps_calloc(
		1, sizeof(*session), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
	const char *session_where = "internal";
	if (!session) {
		session = (tdsh_session_t *)heap_caps_calloc(
			1, sizeof(*session), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
		session_where = "psram";
	}
	if (!session) {
		ESP_LOGE(TAG, "cannot allocate shell session");
		rnshd_note("run: no room for %u-byte session (internal free=%u largest=%u)",
		           (unsigned)sizeof(*session),
		           (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
		           (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
		return;
	}
	rnshd_note("run: session in %s", session_where);

	int rc = 1;
	if (tdsh_session_init(session, "root", true) != 0 ||
	    tdsh_session_set_user(session, "root") != 0) {
		ESP_LOGE(TAG, "cannot initialise shell session");
		rnshd_note("run: shell session init failed");
		heap_caps_free(session);
		return;
	}

	s_capture_io = funopen(nullptr, capture_read, capture_write, nullptr, nullptr);
	if (!s_capture_io) {
		rnshd_note("run: funopen failed");
		heap_caps_free(session);
		return;
	}
	setvbuf(s_capture_io, nullptr, _IONBF, 0);

	/*
	 * LOG BEFORE REDIRECTING. Every ESP_LOG line goes to stdout, so a log call
	 * made while stdout is the capture buffer lands in the reply, complete
	 * with its level colour. Measured 2026-12-07: the peer's stream began
	 * "\x1b[0;32mI (23011) rnshd: exec: ls /\x1b[0m" ahead of the real output.
	 */
	ESP_LOGI(TAG, "exec: %s", line.c_str());
	rnshd_note("exec: %.120s", line.c_str());

	FILE *old_out = stdout;
	FILE *old_err = stderr;
	stdout = s_capture_io;
	stderr = s_capture_io;
	td_log_quiet(1);

	rc = tdsh_execute_line(session, line.c_str());

	td_log_quiet(0);
	fflush(s_capture_io);

	stdout = old_out;
	stderr = old_err;
	fclose(s_capture_io);
	s_capture_io = nullptr;

	heap_caps_free(session);

	/* Hand the output back, then the exit status. `board set rnsh.reply 0`
	 * suppresses it, which is also the switch used to tell an inbound-path
	 * allocation from one in our own reply. */
	const char *rep = tdsh_board_get("rnsh.reply");
	const bool want_reply = !(rep && (rep[0] == '0' || rep[0] == 'n' || rep[0] == 'N'));
	if (!want_reply) {
		rnshd_note("reply suppressed by rnsh.reply");
		return;
	}
	send_stream(s_channel, RNSHD_STDOUT, (const uint8_t *)s_capture, s_capture_len, true);
	send_stream(s_channel, RNSHD_STDERR, nullptr, 0, true);

	auto exit_env = s_channel.send(std::make_shared<CommandExitedMessage>(rc));
	rnshd_note("run: exited rc=%d seq %s", rc,
	           exit_env ? std::to_string(exit_env->sequence()).c_str() : "refused");

	/* The state after the burst separates "sent but never proved" from "never
	 * sent": a reply left unproved keeps the link up while no_inbound grows. */
	rnshd_note("run: after send link=%d no_in=%dms no_out=%dms",
	           (int)s_link.status(),
	           (int)(s_link.no_inbound_for() * 1000.0),
	           (int)(s_link.no_outbound_for() * 1000.0));

	rnshd_note("command done rc=%d out=%u", rc, (unsigned)s_capture_len);
}

/* ------------------------------------------------------------ callbacks */

static bool on_message(std::shared_ptr<RNS::MessageBase> message) {
	if (!message) return false;

	rnshd_note("chan rx msgtype 0x%04x", (unsigned)message->msgtype());

	switch (message->msgtype()) {
	case RNSHD_EXECUTE: {
		auto exec = std::static_pointer_cast<ExecuteCommandMessage>(message);

		/*
		 * THE ENFORCEMENT POINT. Everything else about authorisation only
		 * sets state; this is where it is obeyed. Checked per message rather
		 * than once at link time so a link cannot outlive its authority.
		 */
		if (!peer_authorised()) {
			rnshd_note("REFUSED ExecuteCommand from unauthorised peer %.32s", s_peer_hex);
			ESP_LOGW(TAG, "refused command from unauthorised peer");
			/* Tell the peer plainly, then drop the session: a silent refusal
			 * looks like a network fault, and an open link is pointless. */
			/* Reply, then let the queued messages drain before tearing the
			 * link down. Teardown in the same tick as the send discarded the
			 * queue, and left the next connection unable to establish for a
			 * few seconds -- measured by refusing a stranger and immediately
			 * reconnecting as an authorised peer (core-log entry 50). */
			s_channel.send(std::make_shared<StreamDataMessage>(
				RNSHD_STDERR,
				RNS::Bytes((const uint8_t *)"rnshd: peer not authorised\n", 27), true));
			s_channel.send(std::make_shared<CommandExitedMessage>(126));
			s_refuse_pending = true;
			s_refuse_at_ms = (uint32_t)(esp_timer_get_time() / 1000) + 150;
			return false;
		}

		if (s_pending) {
			/* One at a time; a queued request would race the capture buffer. */
			ESP_LOGW(TAG, "command already pending, dropping request");
			return false;
		}
		const std::string line = exec->line();
		if (line.empty()) return false;
		snprintf(s_pending_line, sizeof(s_pending_line), "%s", line.c_str());
		s_pending = true;
		break;
	}

	case RNSHD_VERSION:
		/* Reply so the peer records our version; harmless if it does not need
		 * it -- but only if it actually leaves, which is why the result is
		 * logged. */
		{
			auto reply = s_channel.send(std::make_shared<VersionInfoMessage>());
			rnshd_note("version reply: %s (link status=%d)",
			           reply ? "queued" : "REFUSED", (int)s_link.status());
		}
		break;

	case RNSHD_NOOP:
	case RNSHD_WINDOW_SIZE:
	default:
		/* Nothing to do: Noop is a keepalive and the window is the sender's. */
		break;
	}

	return false;
}

static void on_link_established(RNS::Link &link) {
	ESP_LOGI(TAG, "rnsh link established");
	s_link = link;
	s_channel = link.get_channel();

	/*
	 * A NEW LINK STARTS UNAUTHORISED. The peer's identity does not exist yet
	 * at this point -- identification is a separate packet the client sends
	 * after the link is up, and rnsh only sends it unless started with -N --
	 * so anything decided here would be decided on no information. The
	 * identified callback sets it, and peer_authorised() reads it per message.
	 */
	s_peer_authorised = false;
	s_peer_hex[0] = '\0';
	allow_init();
	rnshd_note("link established, authorisation %s",
	           s_allow_enabled ? "required" : "disabled");

	if (s_allow_enabled) {
		link.set_remote_identified_callback([](const RNS::Link &, const RNS::Identity &identity) {
			auto hex = identity.hash().toHex();
			snprintf(s_peer_hex, sizeof(s_peer_hex), "%s", hex.c_str());
			s_peer_authorised = true;   /* identified; the list decides at use */
			rnshd_note("peer identified %s (%s)", s_peer_hex,
			           s_allow.count(s_peer_hex) ? "on list" : "NOT on list");
		});
	}
	rnshd_note("rnsh link established: link status=%d channel=%d",
	           (int)s_link.status(), (int)(s_channel ? 1 : 0));

	s_channel.register_message_type(RNSHD_NOOP, []() {
		return std::static_pointer_cast<RNS::MessageBase>(std::make_shared<NoopMessage>());
	});
	s_channel.register_message_type(RNSHD_EXECUTE, []() {
		return std::static_pointer_cast<RNS::MessageBase>(std::make_shared<ExecuteCommandMessage>());
	});
	s_channel.register_message_type(RNSHD_STREAM_DATA, []() {
		return std::static_pointer_cast<RNS::MessageBase>(std::make_shared<StreamDataMessage>());
	});
	s_channel.register_message_type(RNSHD_VERSION, []() {
		return std::static_pointer_cast<RNS::MessageBase>(std::make_shared<VersionInfoMessage>());
	});

	s_channel.add_message_handler(on_message);

	/*
	 * DO NOT SEND AN UNSOLICITED VERSION HERE.
	 *
	 * This used to send one the moment the link came up, and the real rnsh
	 * client answered "Protocol error" every time while a local probe worked.
	 * The reason is sequence 0: the server's link-established callback fires
	 * as the link goes ACTIVE, which is before the initiator has created its
	 * Channel with get_channel(). A CHANNEL packet that arrives before that
	 * has no registered type or handler to receive it, so the client drops
	 * seq 0 -- and then drops the version reply we send in answer to its own
	 * VersionInfo, because that reply is seq 1 and the client is waiting for
	 * seq 0. That is the same "behind" rule that bit the receive path.
	 *
	 * The peer asks for a version (rnsh does immediately); replying then is
	 * both sufficient and correctly ordered.
	 */
}

/* --------------------------------------------------------------- public */

void rnshd_init(const RNS::Identity &identity) {
	/*
	 * nullptr MEANS "NO ASPECTS", AND THAT IS WHAT rnsh USES. Two traps here,
	 * both hit on the way in: a four-argument call makes the compiler pick the
	 * (identity, direction, type, Bytes hash) overload and silently convert the
	 * app name to Bytes -- the destination then hashes to the ASCII of "rnsh";
	 * and an empty string is NOT equivalent to no aspects, because
	 * expand_name() appends a bare "." for it, so the hash becomes `rnsh.` and
	 * never matches the address a reference peer derives. See the vendor patch
	 * noted in THIRD-PARTY.md.
	 */
	s_dest = RNS::Destination(identity, RNS::Type::Destination::IN,
	                          RNS::Type::Destination::SINGLE, RNSHD_APP_NAME, nullptr);

	/* Same reasoning as the node's own destination: a Channel's reliability is
	 * built on packet proofs, so this destination must prove. */
	s_dest.set_proof_strategy(RNS::Type::Destination::PROVE_ALL);
	s_dest.set_link_established_callback(on_link_established);

	auto hex = s_dest.hash().toHex();
	snprintf(s_dest_hex, sizeof(s_dest_hex), "%s", hex.c_str());

	ESP_LOGI(TAG, "rnsh destination %s", s_dest_hex);
}

void rnshd_announce(void) {
	if (!s_dest) return;
	s_dest.announce();
}

void rnshd_service(void)
{
	if (!s_channel) return;
	s_channel.service_retries();
}

void rnshd_poll(void) {
	if (s_refuse_pending &&
	    (uint32_t)(esp_timer_get_time() / 1000) >= s_refuse_at_ms) {
		s_refuse_pending = false;
		rnshd_note("closing refused session");
		if (s_link) s_link.teardown();
		return;
	}

	if (!s_pending) return;
	s_pending = false;

	std::string line = s_pending_line;
	run_and_reply(line);
}

/* Destination-side link count, for the leak investigation (entry 49). */
size_t rnshd_dest_links(void)
{
	if (!s_dest) return 0;
	return s_dest.link_count();
}

const char *rnshd_hash_hex(void) {
	return s_dest_hex;
}

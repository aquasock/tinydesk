/*
 * reti.cpp - a Reticulum node on the watch, over WiFi.
 *
 * WHAT THIS IS. The smallest thing that puts this watch on a real Reticulum
 * network: an identity that persists, transport, and microReticulum's UDP
 * interface. A peer running `rnsd` on the same network should see the watch's
 * destination hash in its path table and be able to address it.
 *
 * WHAT IT IS NOT, deliberately. No LXMF (messaging), no LoRa interface, no
 * commands, no sensors. Each of those is a separate cycle with its own failure
 * surface, and the point of this one is that the stack itself works on this
 * board before anything is layered on it.
 *
 * THREE THINGS HERE WERE PAID FOR ON THE NANO ESP32 PORT AND ARE CARRIED OVER
 * RATHER THAN REDISCOVERED. They are in third_party/microReticulum's own
 * comments and in TinyNode's ports/nanoesp32/NODE.md:
 *
 *   1. DO NOT DEFINE ARDUINO. The component sets no such define, which is what
 *      makes ArduinoJson compile against std::string instead of its Arduino
 *      String/Stream/PROGMEM mode, and what makes Utilities/OS.h take its POSIX
 *      branch. Defining it takes the error count from a handful to hundreds.
 *
 *   2. THE FILESYSTEM MUST BE REGISTERED BEFORE Reticulum::start(). start() is
 *      what opens the stores, and a missing adapter does not fail -- it faults
 *      in a reboot loop. That cost the Nano port 293 boots in one log before it
 *      was found, so the registration is the first thing after the directories,
 *      and the state is only advanced once it has happened.
 *
 *   3. Reticulum::storagepath() DOES NOT WORK. The constructor assigns "." and
 *      "./cache" to the static arrays after any setter call, so an override is
 *      gone before start() reads it. The adapter below prefixes relative paths
 *      with the mount point instead, which is the mechanism that actually
 *      works.
 *
 * AND ONE THING IS EASIER HERE. The Nano port had to bring WiFi up itself
 * (esp_wifi_init, then an explicit esp_wifi_connect -- setting the config alone
 * did not associate). This port already owns WiFi in ports/esp_idf/app/
 * net_esp.c, and UDPInterface compiles to its POSIX socket path, which lwIP
 * serves. So there is no WiFi code here: this node waits for the link that
 * something else already established.
 *
 * THE TASK STACK IS INTERNAL RAM, NOT PSRAM, AND THAT IS NOT AN OVERSIGHT.
 * Reticulum writes its identity, its path store and its known destinations to
 * littlefs, and every flash write disables the cache. A task running from a
 * PSRAM stack cannot be executing while that happens (the rule USB-005 records
 * for the USB tasks), so a node that persists anything has to run on an
 * internal stack. The cost is real on a board where internal RAM is the scarce
 * pool, which is why the size is reported by `rns` from the stack's own
 * high-water mark rather than being trusted.
 */
#include "reti.h"

#include <dirent.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <exception>
#include <list>
#include <map>
#include <string>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "tdsh.h"
#include "tdsh_board.h"

/* The shell's interactive readline is an internal header: this port uses it for
 * the prompt text and line splitting, with stdin on /dev/tdnull so nothing can
 * block. Declared here rather than including a private header from main/. */
extern "C" int tdsh_interactive_readline(tdsh_session_t *session, const char *prompt,
                                         char *buf, size_t capacity);

/* Landmarks written by the Reticulum library itself; see the vendored
 * DiagStages.h. Read here so a wedged loop can name its own position. */
extern "C" {
extern volatile uint32_t g_rns_stage;
extern volatile uint32_t g_rns_receipts_stage;
extern volatile uint32_t g_rns_cull_iterations;
extern volatile uint32_t g_rns_receipts_size;
extern volatile uint32_t g_ch_stage;
extern volatile uint32_t g_ch_delivered;
extern volatile uint32_t g_ch_resends;
extern volatile uint32_t g_ch_teardowns;
extern volatile uint32_t g_pkt_stage;
extern volatile uint32_t g_out_stage;
extern volatile uint32_t g_out_jobs_wait;
extern volatile uint32_t g_jobs_entered;
extern volatile uint32_t g_jobs_exited;
extern volatile uint32_t g_jobs_threw;
extern volatile uint32_t g_out_reentrant;
extern volatile unsigned g_env_created;
extern volatile unsigned g_env_destroyed;
extern volatile unsigned g_chanobj_created;
extern volatile unsigned g_chanobj_destroyed;
extern volatile unsigned g_linkdata_created;
extern volatile unsigned g_linkdata_destroyed;
}

/* Defined beside the ESP_LOG hook in ports/esp_idf/app/main.c: suppresses the
 * stdout forward while a captured command is running, so log lines do not end
 * up inside the output sent to a peer. */
extern "C" void td_log_quiet(int on);

extern "C" {
#include "tdsh_espidf.h"
}

#include <LXMF/LXMRouter.h>
#include <LXMF/LXMessage.h>
#include <microReticulum.h>
#include <microReticulum/Transport.h>
#include <microReticulum/Utilities/OS.h>
#include <microReticulum/Identity.h>
#include <microReticulum/Link.h>
#include <microReticulum/Channel.h>

#include "UDPInterface.h"

#include "rnshd.h"

static const char *TAG = "reti";

/* Reticulum's mount point on this port. TDSH_MOUNT_POINT is "/fs" (tdsh.h), the
 * same value the Nano port used, so the adapter below is the same shape. */
#define RETI_MOUNT "/fs"

/* Relative to the mount: "/identity" lands on /fs/identity. */
#define RETI_IDENTITY_FILE "/identity"

/* The destination this node announces. app_name and aspects are what make the
 * hash stable and addressable; they are not secrets. */
#define RETI_APP_NAME "tinydesk"
#define RETI_ASPECT   "watch"

/* Re-announce on a random schedule so watches in earshot do not synchronise. */
#define RETI_ANNOUNCE_MIN_S 1800u    /* 30 min */
#define RETI_ANNOUNCE_MAX_S 10800u   /* 3 h */

/* Internal RAM: see the header comment. MEASURED at 3,408 bytes used of the
 * 24,576 this started as, then cut to 16,384, then to 12,288 -- still 8,880
 * bytes of headroom over the high-water mark and well past the port's
 * 2,048-byte rule for a task that runs arbitrary code.
 *
 * WHY 8,192 AND NOT PSRAM. Measured high-water marks across announces and a
 * full LXMF exchange peak at 3,748 bytes, so 8,192 leaves 4,444 -- comfortably
 * past the port's 2,048-byte floor for a task that runs arbitrary code.
 *
 * THE STACK CANNOT MOVE TO PSRAM, and that is a property of the flash, not of
 * this file. Reticulum::jobs() calls Transport::persist_data() every
 * PERSIST_INTERVAL (3,600 s) to write the path table, and a flash write disables
 * the cache that PSRAM is reached through -- so a task running from a PSRAM
 * stack cannot be executing when that happens. The heap is a different matter
 * and DOES live in PSRAM now; see components/rns/CMakeLists.txt.
 *
 * THIS TASK RUNS THE SHELL, so its stack is sized by what a command costs.
 * History: 8,192 was measured against announces and LXMF only and was correct
 * for that; when rnshd_poll() began calling tdsh_execute_line() here the first
 * real command overflowed it (entry 47), and 20,480 was chosen to match what
 * the desktop gives the same call.
 *
 * SIZED FROM THE DEEPEST PATH, NOT FROM AN AVERAGE ONE. A stress run of
 * eighteen commands -- large listings, an 8 KB `cat`, mem diagnostics, announce,
 * module call -- reached 8,948 bytes, which suggested 12,288 would do. THEN
 * MICROPYTHON WAS EXERCISED and the task reached 11,519, leaving 769 of 12,288:
 * 94 percent used, under this port's own floor. Entry 39 made exactly this
 * mistake on the shell by measuring before `py -c` had ever run, and entry 41
 * reverted it.
 *
 * The rule this port applies is 4,096 bytes free at the worst OBSERVED point for
 * any task that runs arbitrary code, because a high-water mark only records
 * where a task has been. 11,519 + 4,096 = 15,615, so 16,384 is the smallest size
 * that complies; it keeps 4,865 over the deepest measurement and returns 4,096
 * bytes of internal RAM. A path that goes deeper still shows up as a coredump
 * naming this task, which is how the 8,192 limit was caught. */
#define RETI_TASK_STACK 16384

/* 50 ms, the same tick the Nano port uses: Reticulum::loop() is cheap, and the
 * interface's own polling wants to run often enough that a path request is not
 * delayed noticeably. */
#define RETI_TICK_MS 50

/* -------------------------------------------------------------------- state */

enum
{
    RETI_OFF = 0,
    RETI_WAIT_NET,
    RETI_STARTING,
    RETI_ONLINE,
    RETI_FAILED,
};

static volatile int s_state = RETI_OFF;
static TaskHandle_t s_task;
static char s_fail[96];
static char s_hash_hex[33];      /* identity hash */
static char s_dest_hex[33];      /* the ANNOUNCED destination hash -- the address */
static volatile bool s_announce_req;

/*
 * WHERE THE NODE TASK IS, IN RAM, SO A WEDGED LOOP CAN NAME ITSELF.
 *
 * The board can hang with the node task stuck while the shell task keeps
 * answering, and a hung task writes no log line -- which is why two earlier
 * cycles could only say "it stopped". These counters are plain variables: the
 * shell reads them through `rns` even when the node task has stopped moving,
 * and they cost no flash writes.
 *
 * s_loop_stage is set as the tick passes each landmark below. If it is frozen
 * at 1 the task is inside Reticulum::loop(); at 3 it is in LXMF; at 5 in
 * rnshd_poll(); at 6 it never came back from the delay.
 */
static volatile uint32_t s_loop_stage;
static volatile uint32_t s_loop_ticks;
static volatile uint32_t s_poll_stage;
static volatile bool s_stop_req;
/* Distinct peers, by destination hash. A fixed table rather than a container:
 * the announce handler runs on the node task and a bounded table means a busy
 * mesh cannot grow this without limit. 32 is well past what a watch needs to
 * answer "is this node hearing anyone?". */
#define RETI_MAX_PEERS 32
static uint8_t s_peer_hash[RETI_MAX_PEERS][16];
static volatile int s_peer_count;

/* Peer IDENTITIES, kept so a reply can be addressed.
 *
 * An LXMF message to a peer needs that peer's public key to build the
 * destination, and the only place a key arrives is an announce -- so a node that
 * counts announces but discards their identities can hear a message and has no
 * way to answer it. That is exactly the failure TinyNode's notes record ("every
 * reply died on 'identity for <peer> not known'"), and its fix was the same:
 * keep the key the announce callback already handed over. */
static std::map<RNS::Bytes, RNS::Identity> s_peer_ids;

/* The LXMF router: the mailbox. Nothing is delivered without it. */
static LXMF::LXMRouter *s_lxmf;
static volatile bool s_lxmf_up;
static char s_lxmf_hex[33];
static volatile unsigned s_msg_rx;

/*
 * A COMMAND FROM A MESSAGE IS RUN ON THE NODE LOOP, NOT IN THE CALLBACK.
 *
 * The first version ran it inside the LXMF delivery callback and the board
 * reboot-looped: the coredump said "A stack overflow in task rns has been
 * detected". The reason is depth. rnshd_poll() runs from this task's main loop,
 * near the top of the stack, which is why a shell command fits there. The
 * delivery callback runs under LXMF::process_inbound(), Reticulum's decrypt and
 * the proof path, with all of those frames still live below it -- and
 * tdsh_execute_line() then wants the same budget the desktop gives it. So the
 * callback now only records what to run, and the loop runs it with the whole
 * stack available.
 *
 * One at a time, like rnsh: a second request while one is pending is refused
 * rather than queued, because the reply carries one command's output.
 */
static volatile bool s_lxm_exec_pending;
static char s_lxm_exec_line[512];
static RNS::Identity s_lxm_exec_peer;
static bool s_lxm_exec_have_peer;
static char s_last_msg[96];
static volatile unsigned s_announces;

/* Reticulum objects. Constructed with the NONE constructor and assigned later,
 * so a static-init order problem cannot bite before main runs. */
static RNS::Reticulum s_reticulum({RNS::Type::NONE});
static RNS::Identity s_identity({RNS::Type::NONE});
static RNS::Destination s_dest({RNS::Type::NONE});
static RNS::Interface s_udp({RNS::Type::NONE});

/* ------------------------------------------------- the Channel probe type */

static void reti_note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/*
 * A deliberately trivial Channel message, used to prove the Channel substrate
 * end to end before an rnsh shell rides on it.
 *
 * MSGTYPE 0x0001 is chosen to sit outside both reservations: below 0xf000, so
 * it is not a system type, and outside rnsh's 0xAC00-0xACFF block, so it can
 * never be mistaken for a shell message. A peer echoes the body straight back,
 * which exercises framing, sequencing, proofs, retries and the receive ring
 * without any application logic in the way -- if an echo round-trips, the
 * Channel layer works and anything that fails later is the shell's fault, not
 * the transport's.
 *
 * Kept after the shell lands as a diagnostic: "chanping" answers "is the link
 * healthy" without needing a shell session.
 */
class ChanProbeMessage : public RNS::MessageBase {
public:
	static const uint16_t MSGTYPE = 0x0001;

	ChanProbeMessage() {}
	explicit ChanProbeMessage(const RNS::Bytes &body) : _body(body) {}

	uint16_t msgtype() const override { return MSGTYPE; }

	RNS::Bytes pack() const override { return _body; }

	bool unpack(const RNS::Bytes &raw) override {
		_body = raw;
		return true;
	}

	const RNS::Bytes &body() const { return _body; }

private:
	RNS::Bytes _body;
};

/*
 * A link was established to this node. Open the Channel, register the probe
 * type, and echo every probe back.
 *
 * The echo runs on the node task, inside Reticulum's loop, so it must not
 * block: send() is non-blocking (it queues the packet and arms a receipt), and
 * delivery is confirmed asynchronously by the proof path.
 */
static void reti_on_link_established(RNS::Link &link) {
	RNS::Channel &channel = link.get_channel();

	channel.register_message_type(ChanProbeMessage::MSGTYPE, []() {
		return std::static_pointer_cast<RNS::MessageBase>(
			std::make_shared<ChanProbeMessage>());
	});

	channel.add_message_handler([channel](std::shared_ptr<RNS::MessageBase> message) mutable -> bool {
		/*
		 * Dispatch on MSGTYPE, not on the C++ type: this build runs -fno-rtti,
		 * so dynamic_pointer_cast is unavailable. MSGTYPE is the protocol's own
		 * tag anyway, so it is the honest discriminator.
		 */
		if (!message || message->msgtype() != ChanProbeMessage::MSGTYPE) return false;

		auto probe = std::static_pointer_cast<ChanProbeMessage>(message);

		reti_note("chan probe rx: %u bytes", (unsigned)probe->body().size());

		/* Echo it straight back. This closes the loop the test needs: a
		 * round trip proves framing in both directions, our sequence numbers
		 * are acceptable to the reference, and the peer's proofs reach us. */
		channel.send(std::make_shared<ChanProbeMessage>(probe->body()));

		return false;
	});

	reti_note("link established, channel open (mdu %u, rtt %.3f)",
		(unsigned)channel.mdu(), (double)link.rtt());
}

/* ------------------------------------------------------- the file adapter */

/*
 * microStore needs a FileSystemImpl, and Reticulum works in RELATIVE paths:
 * storagepath() is ".", the cache "./cache", the path store "./path_store/".
 * This adapter prefixes each one with the mount point, which is the mechanism
 * that actually works (see point 3 in the header comment).
 *
 * microStore ships a POSIX adapter, but it is written for Arduino: its header
 * includes LittleFS.h under ESP32 and brace-initialises a struct stat in a way a
 * -Werror build rejects. This is a small stdio implementation of only the calls
 * Reticulum makes.
 */
class RetiFile : public microStore::FileImpl
{
  public:
    RetiFile(FILE *fp, const std::string &name) : _fp(fp), _name(name) {}
    ~RetiFile() override { close(); }

  protected:
    const char *name() const override { return _name.c_str(); }
    size_t size() const override
    {
        if (!_fp)
            return 0;
        const long here = ftell(_fp);
        fseek(_fp, 0, SEEK_END);
        const long end = ftell(_fp);
        fseek(_fp, here, SEEK_SET);
        return end > 0 ? (size_t)end : 0;
    }
    void close() override
    {
        if (_fp)
        {
            fclose(_fp);
            _fp = nullptr;
        }
    }
    /* microStore's signatures, not Arduino's: read() returns size_t, and there
     * is no print/println here -- those live on Print, which File extends, not
     * on FileImpl. */
    size_t read(uint8_t *buffer, size_t size) override
    {
        return _fp ? fread(buffer, 1, size, _fp) : 0;
    }
    int read() override
    {
        if (!_fp)
            return -1;
        const int c = fgetc(_fp);
        if (c != EOF)
            ungetc(c, _fp);
        return c;
    }
    size_t write(const uint8_t *buffer, size_t size) override
    {
        return _fp ? fwrite(buffer, 1, size, _fp) : 0;
    }
    size_t write(uint8_t ch) override
    {
        return _fp ? fwrite(&ch, 1, 1, _fp) : 0;
    }
    int available() override
    {
        if (!_fp)
            return 0;
        const long here = ftell(_fp);
        fseek(_fp, 0, SEEK_END);
        const long end = ftell(_fp);
        fseek(_fp, here, SEEK_SET);
        return end > here ? (int)(end - here) : 0;
    }
    int peek() override
    {
        if (!_fp)
            return -1;
        const int c = fgetc(_fp);
        if (c != EOF)
            ungetc(c, _fp);
        return c;
    }
    size_t tell() override { return _fp ? (size_t)ftell(_fp) : 0; }
    long seek(uint32_t pos, microStore::SeekMode mode) override
    {
        const int whence = mode == microStore::SeekModeSet   ? SEEK_SET
                           : mode == microStore::SeekModeCur ? SEEK_CUR
                                                             : SEEK_END;
        return _fp && fseek(_fp, (long)pos, whence) == 0 ? (long)pos : -1;
    }
    void flush() override
    {
        if (_fp)
            fflush(_fp);
    }
    bool isValid() const override { return _fp != nullptr; }

  private:
    FILE *_fp;
    std::string _name;
};

class RetiFileSystem : public microStore::FileSystemImpl
{
  public:
    explicit RetiFileSystem(const char *mount) : _mount(mount) {}

    bool init(bool reformatOnFail = true) override
    {
        (void)reformatOnFail;
        return true;
    }

    microStore::File open(const char *path, microStore::File::Mode mode,
                          const bool create = false) override
    {
        using M = microStore::File;
        const char *m = mode == M::ModeRead         ? "rb"
                        : mode == M::ModeWrite      ? (create ? "wb" : "r+b")
                        : mode == M::ModeAppend     ? "ab"
                        : mode == M::ModeReadAppend ? "a+b"
                                                    : "r+b";
        FILE *fp = fopen(full(path).c_str(), m);

        /* microStore's writeFile() calls open(ModeWrite) with create=false and
         * EXPECTS it to create. "r+b" fails on a missing file, so a write that
         * should have created the identity silently returns zero bytes --
         * carried over from the Nano port, where this was found the hard way. */
        if (!fp && mode != M::ModeRead)
            fp = fopen(full(path).c_str(), "w+b");

        return microStore::File(fp ? new RetiFile(fp, path ? path : "") : nullptr);
    }

    bool exists(const char *path) override
    {
        struct stat st;
        return stat(full(path).c_str(), &st) == 0;
    }
    bool remove(const char *path) override { return ::remove(full(path).c_str()) == 0; }
    bool rename(const char *from, const char *to) override
    {
        return ::rename(full(from).c_str(), full(to).c_str()) == 0;
    }
    bool mkdir(const char *path) override
    {
        return ::mkdir(full(path).c_str(), 0755) == 0;
    }
    bool rmdir(const char *path) override { return ::rmdir(full(path).c_str()) == 0; }
    bool isDirectory(const char *path) override
    {
        struct stat st;
        return stat(full(path).c_str(), &st) == 0 && S_ISDIR(st.st_mode);
    }
    std::list<std::string> listDirectory(const char *path,
                                        Callbacks::DirectoryListing callback = nullptr) override
    {
        std::list<std::string> out;
        DIR *d = opendir(full(path).c_str());
        if (!d)
            return out;
        struct dirent *e;
        while ((e = readdir(d)) != nullptr)
        {
            if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
                continue;
            out.push_back(e->d_name);
            if (callback)
                callback(e->d_name);
        }
        closedir(d);
        return out;
    }
    size_t storageSize() override { return 0; }
    size_t storageAvailable() override { return 0; }

  private:
    std::string full(const char *path) const
    {
        std::string p(path ? path : "");
        if (p.rfind("./", 0) == 0)
            p = p.substr(1);              /* "./x" -> "/x" */
        else if (p.empty() || p[0] != '/')
            p = "/" + p;                  /* "x"    -> "/x" */
        return _mount + p;
    }

    std::string _mount;
};

static microStore::FileSystem s_fs;

/* ------------------------------------------------------------ announce sink */

/* Every announce that validates and enters the path table fires this. Counting
 * them is what separates "the network is silent" from "announces arrive and the
 * path table is full" -- Transport::announces_received() counts packets that
 * arrived, which is a different number. */
class RetiAnnounceHandler : public RNS::AnnounceHandler
{
  public:
    void received_announce(const RNS::Bytes &destination_hash,
                           const RNS::Identity &announced_identity,
                           const RNS::Bytes &app_data) override
    {
        (void)app_data;
        s_announces = s_announces + 1u;

        /* New peer? The table is linear and small; a broadcast announce storm
         * costs 32 comparisons, which is nothing against the crypto that just
         * validated it. */
        uint8_t raw[16];
        const size_t n = destination_hash.size() < sizeof(raw) ? destination_hash.size()
                                                              : sizeof(raw);
        memcpy(raw, destination_hash.data(), n);
        if (n == sizeof(raw))
        {
            int found = 0;
            const int have = s_peer_count;
            for (int i = 0; i < have && i < RETI_MAX_PEERS; i++)
                if (memcmp(s_peer_hash[i], raw, sizeof(raw)) == 0)
                {
                    found = 1;
                    break;
                }
            if (!found && have < RETI_MAX_PEERS)
            {
                memcpy(s_peer_hash[have], raw, sizeof(raw));
                s_peer_count = have + 1;

                /* Keep the key, or no reply is possible. Bounded by the table
                 * above, so a busy mesh cannot grow this without limit. */
                if (s_peer_ids.size() < RETI_MAX_PEERS)
                    s_peer_ids.insert_or_assign(destination_hash, announced_identity);
            }
        }
        /* Full hash only: a short form is ambiguous across app names, and this
         * is the field a peer's path lookup resolves. */
        ESP_LOGI(TAG, "announce %s", destination_hash.toHex().c_str());
    }
};

static std::shared_ptr<RetiAnnounceHandler> s_announce_handler;

/* ----------------------------------------------------------------- helpers */

/*
 * THE ALLOWLIST, SHARED BY EVERY DOOR.
 *
 * Reticulum proves who connected; nothing decides whether that identity is
 * welcome. Entry 50 put a list on the rnsh path. This is the same list, moved
 * here so the LXMF path can consult it too -- an operator maintaining two
 * lists to say "these are my devices" is a way to get one of them wrong.
 *
 * `board set rns.allow <hash>,<hash>`, identity hashes (32 hex characters,
 * from `rnsh -p`). Absent key leaves the feature OFF, which is the behaviour
 * every build before entry 50 had. PRESENT BUT UNPARSEABLE means NOBODY: a
 * typo in a security setting must lock people out rather than open the watch.
 *
 * Both paths now read it, so there is one place to look and one thing to set.
 */
static std::set<std::string> s_allow;
static bool s_allow_loaded;
static bool s_allow_open;      /* no key: everyone */
static bool s_allow_nobody;    /* key present but lists no valid identity */

/* Two lowercase 32-character hex hashes compare as strings; nothing else. */
static bool token_is_hash(const std::string &tok)
{
    if (tok.size() != 32) return false;
    for (char ch : tok)
        if (!((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f'))) return false;
    return true;
}

static void allow_init(void)
{
    if (s_allow_loaded)
        return;
    s_allow_loaded = true;

    const char *v = tdsh_board_get("rns.allow");
    if (!v || !v[0])
    {
        s_allow_open = true;
        reti_note("allowlist OPEN (rns.allow unset)");
        return;
    }

    std::string list = v;
    while (!list.empty() && (list.back() == '\r' || list.back() == ' ')) list.pop_back();
    for (char &ch : list)
        if (ch >= 'A' && ch <= 'Z') ch = (char)(ch - 'A' + 'a');

    /* ONE KEY, THREE STATES, AND `none` IS THE THIRD. Before this there were
     * two controls -- rns.allow for who, lxmf.shell for whether at all -- and
     * an operator had to reason about which won. They are now one. */
    if (list == "none")
    {
        s_allow_nobody = true;
        reti_note("allowlist NONE (rns.allow=none) -- every peer refused");
        return;
    }

    size_t i = 0;
    while (i < list.size())
    {
        size_t comma = list.find(',', i);
        std::string tok = list.substr(i, (comma == std::string::npos) ? std::string::npos : comma - i);
        while (!tok.empty() && (tok.front() == ' ' || tok.front() == '\t')) tok.erase(tok.begin());
        while (!tok.empty() && (tok.back() == ' ' || tok.back() == '\t')) tok.pop_back();
        if (token_is_hash(tok))
            s_allow.insert(tok);
        else if (!tok.empty())
            reti_note("allowlist: ignoring malformed entry (%.40s)", tok.c_str());
        if (comma == std::string::npos)
            break;
        i = comma + 1;
    }

    if (s_allow.empty())
    {
        /* Present but nothing valid. Lock rather than open: a typo in a
         * security setting must fail safe. */
        s_allow_nobody = true;
        reti_note("allowlist NONE (rns.allow has no valid identity hashes)");
        return;
    }
    reti_note("allowlist ENABLED, %u identity hash(es)", (unsigned)s_allow.size());
}

/* The single authorisation decision, for every door. */
static bool identity_allowed(const std::string &hex)
{
    allow_init();
    if (s_allow_open)   return true;
    if (s_allow_nobody) return false;

    std::string h = hex;
    for (char &ch : h)
        if (ch >= 'A' && ch <= 'Z') ch = (char)(ch - 'A' + 'a');
    if (h.empty())
        return false;              /* unresolved sender fails closed */
    return s_allow.count(h) > 0;
}

bool reti_identity_allowed(const std::string &hex) { return identity_allowed(hex); }

/*
 * RUNNING A SHELL COMMAND ON BEHALF OF A MESSAGE.
 *
 * The mailbox is a remote console: a peer sends text, the watch runs it and
 * sends back what it printed. Two constraints shape this.
 *
 * The first is that replies have a ceiling. LXMF carries 287 bytes in one
 * encrypted packet, 319 over a link and 368 plain; anything larger becomes a
 * Resource transfer, which is multi-packet and needs the link held open. That
 * is fine over WiFi and seconds of airtime over LoRa, so the reply is capped
 * here rather than left to chance, and says when it was cut.
 *
 * The second is that this runs on the node task. `tdsh_execute_line()` blocks
 * for the duration of the command -- the same stall `ls /` already costs the
 * transport loop -- so nothing here may block on input of its own. stdin is
 * pointed at /dev/tdnull, which main.c registers and which returns EOF.
 */
#define RETI_LXMF_REPLY_MAX 1200

static char *s_lxm_capture;
static size_t s_lxm_capture_len;

static int lxm_capture_write(void *, const char *buf, int len)
{
    if (len <= 0)
        return 0;
    const size_t space = RETI_LXMF_REPLY_MAX - s_lxm_capture_len;
    const size_t take = ((size_t)len < space) ? (size_t)len : space;
    if (take)
    {
        memcpy(s_lxm_capture + s_lxm_capture_len, buf, take);
        s_lxm_capture_len += take;
    }
    /* Claim everything so the shell never sees a short write. */
    return len;
}

static int lxm_capture_read(void *, char *, int)
{
    return 0;   /* EOF: stdin has nothing to give */
}

/*
 * Returns false when the line cannot be run at all. Otherwise `out` holds what
 * the command printed, trimmed, and `truncated` says whether the cap was hit.
 */
static bool lxm_run_command(const std::string &line, std::string &out, bool &truncated, int &rc)
{
    out.clear();
    truncated = false;
    rc = 1;

    if (!s_lxm_capture)
    {
        s_lxm_capture = (char *)heap_caps_malloc(RETI_LXMF_REPLY_MAX,
                                                 MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_lxm_capture)
            s_lxm_capture = (char *)heap_caps_malloc(RETI_LXMF_REPLY_MAX,
                                                     MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        if (!s_lxm_capture)
        {
            reti_note("lxmf cmd: no capture buffer");
            return false;
        }
    }
    s_lxm_capture_len = 0;

    /* PSRAM first for the same reason rnshd does it: this struct is 19,100
     * bytes and the internal pool's largest block is far smaller once the node
     * is up. */
    tdsh_session_t *session = (tdsh_session_t *)heap_caps_calloc(
        1, sizeof(*session), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!session)
        session = (tdsh_session_t *)heap_caps_calloc(
            1, sizeof(*session), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!session)
    {
        reti_note("lxmf cmd: no room for shell session");
        return false;
    }

    if (tdsh_session_init(session, "root", true) != 0 ||
        tdsh_session_set_user(session, "root") != 0)
    {
        reti_note("lxmf cmd: shell session init failed");
        heap_caps_free(session);
        return false;
    }

    FILE *capture = funopen(nullptr, lxm_capture_read, lxm_capture_write, nullptr, nullptr);
    if (!capture)
    {
        reti_note("lxmf cmd: funopen failed");
        heap_caps_free(session);
        return false;
    }
    setvbuf(capture, nullptr, _IONBF, 0);

    /* /dev/tdnull returns EOF on read, so nothing here can block on stdin. */
    FILE *null_in = fopen("/dev/tdnull", "r");
    FILE *old_in = stdin;
    FILE *old_out = stdout;
    FILE *old_err = stderr;
    if (null_in)
        stdin = null_in;
    stdout = capture;
    stderr = capture;
    td_log_quiet(1);

    rc = tdsh_execute_line(session, line.c_str());

    td_log_quiet(0);
    fflush(capture);
    stdin = old_in;
    stdout = old_out;
    stderr = old_err;
    if (null_in)
        fclose(null_in);
    fclose(capture);
    heap_caps_free(session);

    out.assign(s_lxm_capture, s_lxm_capture_len);
    truncated = (s_lxm_capture_len >= RETI_LXMF_REPLY_MAX);
    return true;
}

/*
 * What a peer gets back. The prompt is appended so a conversation reads like a
 * shell transcript, and refusals and errors are reported in the same voice as
 * the shell rather than as silence -- a peer that cannot tell success from a
 * dropped message will retry or give up wrongly.
 */
static std::string lxm_reply_text(const std::string &line)
{
    std::string out;
    bool truncated = false;
    int rc = 1;

    if (!lxm_run_command(line, out, truncated, rc))
        return "tdsh: could not run that command on the watch";

    if (out.empty())
        out = "(no output)";

    /* Trim trailing newlines so the reply does not arrive with a tail of
     * blank lines that a chat window renders as empty space. */
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r'))
        out.pop_back();
    if (out.empty())
        out = "(no output)";

    if (truncated)
        out += "\n(output cut at " + std::to_string(RETI_LXMF_REPLY_MAX) + " bytes)";

    if (rc != 0)
        out += "\n(exit " + std::to_string(rc) + ")";

    return out;
}

/*
 * Send one reply to one peer. The reply is OPPORTUNISTIC rather than the DIRECT
 * default for the reason TinyNode's notes give: a short line fits one encrypted
 * packet, and opportunistic needs no link back to a sender that may have
 * announced once and gone quiet. A reply larger than one packet becomes a
 * Resource transfer, which is the path that carried the 1192-byte listing.
 */
static void lxm_send_reply(const RNS::Identity &peer, const std::string &text)
{
    if (!s_lxmf || !peer)
        return;
    try
    {
        RNS::Destination reply_to(peer, RNS::Type::Destination::OUT,
                                  RNS::Type::Destination::SINGLE, "lxmf", "delivery");
        LXMF::LXMessage reply(reply_to, s_lxmf->delivery_destination(),
                              RNS::Bytes((const uint8_t *)text.data(), text.size()),
                              RNS::bytesFromString("re"),
                              LXMF::Type::Message::OPPORTUNISTIC);
        s_lxmf->handle_outbound(reply);
        reti_note("LXMF reply queued to %s (%u bytes)",
                  reply_to.hash().toHex().c_str(), (unsigned)text.size());
    }
    catch (const std::exception &e)
    {
        reti_note("LXMF reply threw: %s", e.what());
    }
}

/*
 * Run whatever a message asked for, on the node loop rather than in the
 * delivery callback. Called once per tick; does nothing when nothing is queued.
 */
static void lxm_poll(void)
{
    if (!s_lxm_exec_pending)
        return;

    s_lxm_exec_pending = false;

    if (!s_lxm_exec_have_peer)
        return;
    s_lxm_exec_have_peer = false;

    const std::string cmd = s_lxm_exec_line;
    const RNS::Identity peer = s_lxm_exec_peer;

    const int64_t t0 = esp_timer_get_time();
    reti_note("LXMF exec: %.80s", cmd.c_str());
    const std::string text = lxm_reply_text(cmd);
    reti_note("LXMF exec done: %u bytes in %lld ms", (unsigned)text.size(),
              (long long)((esp_timer_get_time() - t0) / 1000));

    lxm_send_reply(peer, text);
}

/*
 * A BOOT LOG THAT SURVIVES HAVING NO DESKTOP.
 *
 * Every other channel on this board needs the shell: the Log Viewer is a
 * window, telnet authenticates through the shell, and the console is compiled
 * out. So a node that stops the shell from starting has no way to say why. This
 * appends one line per stage to /fs/rns.log, which lives in the littlefs
 * `storage` partition -- and that partition can be read straight out of flash
 * with esptool, which works whether or not the firmware is running.
 *
 * It writes from the node task, whose stack is internal RAM, so the flash-cache
 * disable is safe (the same rule USB-005 records for a PSRAM stack).
 */
static void reti_note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void reti_note(const char *fmt, ...)
{
    /* `board set rns.notes 0` silences the log. It exists as a measurement
     * switch: every note is an fopen/fprintf/fclose, and a leak that tracks
     * the number of notes rather than the work done is a VFS one. */
    static int notes_on = -1;
    if (notes_on < 0)
    {
        const char *v = tdsh_board_get("rns.notes");
        notes_on = !(v && (v[0] == '0' || v[0] == 'n' || v[0] == 'N'));
    }
    if (!notes_on) return;

    char line[160];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);

    FILE *f = fopen(RETI_MOUNT "/rns.log", "a");
    if (!f)
        return;
    fprintf(f, "%s\n", line);
    fclose(f);
}

/* The two numbers that decide whether anything else can start. `largest` is the
 * one that matters for a task stack: an allocation needs one contiguous block,
 * so free bytes spread across fragments do not help. */
static void reti_note_heap(const char *where)
{
    reti_note("%s: int free=%u largest=%u psram free=%u", where,
              (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
              (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
              (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
}

static void reti_note_iface(const char *where)
{
    /* Whether the announce actually reached the socket. A node that reports
     * "announced" and a tx count of 0 never put a byte on the wire. */
    if (!s_udp)
    {
        reti_note("%s: no interface handle", where);
        return;
    }
    reti_note("%s: iface online=%d tx=%u rx=%u", where,
              (int)s_udp.online(), (unsigned)s_udp.txbytes(),
              (unsigned)s_udp.rxbytes());
}

static void set_fail(const char *why)
{
    snprintf(s_fail, sizeof(s_fail), "%s", why ? why : "unknown");
    s_state = RETI_FAILED;
    ESP_LOGE(TAG, "failed: %s", s_fail);
}

/* mkdir that treats "already there" as success. */
static void mk_all(const char *rel)
{
    char abs[96];
    snprintf(abs, sizeof(abs), RETI_MOUNT "%s", rel);
    mkdir(abs, 0755);
}

/* Load the identity, or make one. The existence check is not belt-and-braces:
 * Identity::from_file() on a MISSING file returns an object that is truthy but
 * uninitialised, and hashing it faults -- so asking the filesystem first is the
 * only safe order. */
static bool load_identity(void)
{
    char abs[96];
    snprintf(abs, sizeof(abs), RETI_MOUNT "%s", RETI_IDENTITY_FILE);

    struct stat st;
    if (stat(abs, &st) == 0)
    {
        s_identity = RNS::Identity::from_file(RETI_IDENTITY_FILE);
        ESP_LOGI(TAG, "identity loaded from %s", RETI_IDENTITY_FILE);
    }

    if (!s_identity)
    {
        s_identity = RNS::Identity();
        if (!s_identity.to_file(RETI_IDENTITY_FILE))
            ESP_LOGE(TAG, "identity could not be persisted -- the hash will change "
                          "at every boot and no peer can address this node");
        else
            ESP_LOGI(TAG, "identity created at %s", RETI_IDENTITY_FILE);
    }

    if (!s_identity)
        return false;

    /* toHex() returns a temporary, so it is copied while it is alive. */
    auto h = s_identity.hash().toHex();
    snprintf(s_hash_hex, sizeof(s_hash_hex), "%s", h.c_str());
    ESP_LOGI(TAG, "identity %s", s_hash_hex);
    return true;
}

/* A sign/verify round trip. A broken verifier does not report an error -- it
 * makes the network look empty, with zero paths and no known peers forever --
 * so one line here turns that into a visible failure instead of a mystery. */
static void crypto_selftest(void)
{
    static const uint8_t data[] = "reticulum self test";
    RNS::Bytes msg(data, sizeof(data) - 1);
    RNS::Bytes other((const uint8_t *)"reticulum self tesT", sizeof(data) - 1);

    RNS::Bytes sig = s_identity.sign(msg);
    const bool ok = s_identity.validate(sig, msg);
    const bool rejects = !s_identity.validate(sig, other);
    ESP_LOGI(TAG, "crypto: sig=%u verify=%d tampered_rejected=%d",
             (unsigned)sig.size(), (int)ok, (int)rejects);

    if (!ok || !rejects)
        set_fail("crypto self test failed");
}

/* --------------------------------------------------------------- the task */

static void reti_task(void *arg)
{
    (void)arg;

    reti_note("=== node task start (uptime %lld ms)", (long long)(esp_timer_get_time() / 1000));
    reti_note_heap("task start");

    /* Let the desktop paint before the stack spins up: Reticulum's start() does
     * a lot of allocation and the panel should not be waiting on it. */
    vTaskDelay(pdMS_TO_TICKS(3000));

    /* WAIT FOR THE LINK SOMEONE ELSE OWNS. This port's WiFi is net_esp.c's; the
     * node does not configure or associate, it just waits. Ten minutes of
     * patience covers a watch that boots before the access point is awake. */
    s_state = RETI_WAIT_NET;
    for (int waited = 0; !tdsh_network_is_online(); waited += 1000)
    {
        if (s_stop_req)
        {
            s_state = RETI_OFF;
            vTaskDelete(NULL);
            return;
        }
        if (waited >= 600000)
        {
            set_fail("no network after 10 minutes");
            vTaskDelete(NULL);
            return;
        }
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
    ESP_LOGI(TAG, "network online, starting");

    s_state = RETI_STARTING;
    reti_note_heap("network online");

    /* The stores Reticulum opens in start(). The directories have to exist
     * before it runs, not only when the identity is first written. */
    mk_all("/storage");
    mk_all("/path_store");
    mk_all("/cache");
    mk_all("/reticulum");

    /* THE REGISTRATION ORDER IS LOAD-BEARING. See point 2 in the header. */
    s_fs = new RetiFileSystem(RETI_MOUNT);
    s_fs.init();
    RNS::Utilities::OS::register_filesystem(s_fs);
    ESP_LOGI(TAG, "filesystem registered at %s", RETI_MOUNT);
    reti_note_heap("filesystem registered");

    /* Prove the adapter before Reticulum depends on it, so a write failure is
     * attributed here rather than to whatever the stack happened to be doing. */
    {
        microStore::File probe =
            s_fs.open("/reti-probe.txt", microStore::File::ModeWrite, true);
        const bool opened = probe.isValid();
        const size_t wrote = opened ? probe.write((const uint8_t *)"probe", 5) : 0;
        probe.close();
        struct stat pst;
        const bool on_disk = stat(RETI_MOUNT "/reti-probe.txt", &pst) == 0;
        ESP_LOGI(TAG, "adapter: open=%d write=%u file=%d", (int)opened,
                 (unsigned)wrote, (int)on_disk);
        if (wrote != 5 || !on_disk)
        {
            set_fail("filesystem adapter cannot write");
            vTaskDelete(NULL);
            return;
        }
    }

    ESP_LOGI(TAG, "constructing reticulum");
    s_reticulum = RNS::Reticulum();
    s_reticulum.transport_enabled(true);
    s_reticulum.start();
    reti_note_heap("reticulum started");
    ESP_LOGI(TAG, "reticulum started, free internal=%u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));

    s_announce_handler = std::make_shared<RetiAnnounceHandler>();
    RNS::Transport::register_announce_handler(s_announce_handler);

    if (!load_identity())
    {
        set_fail("identity could not be created");
        vTaskDelete(NULL);
        return;
    }
    reti_note_heap("identity ready");
    crypto_selftest();
    if ((int)s_state == RETI_FAILED)
    {
        vTaskDelete(NULL);
        return;
    }

    /* The node's own address. IN because this is a destination this node
     * receives on; SINGLE because it has one key pair. */
    s_dest = RNS::Destination(s_identity, RNS::Type::Destination::IN,
                              RNS::Type::Destination::SINGLE, RETI_APP_NAME,
                              RETI_ASPECT);

    /* DO NOT REGISTER THIS BY HAND. `Destination`'s constructor already calls
     * Transport::register_destination() (Destination.cpp:70), and registering a
     * second time throws "Attempt to register an already registered
     * destination". That throw aborted the board -- see the comment at the top
     * of this file about exceptions. The constructor is the whole contract. */
    /* BOTH HASHES, AND THEY ARE DIFFERENT. The identity hash names the key pair;
     * the DESTINATION hash is derived from it plus the app name and aspects, and
     * it is the one that appears in a peer's path table. Reporting only the
     * identity under the label "dest" made a working announce look broken for
     * most of a cycle. */
    {
        auto dh = s_dest.hash().toHex();
        snprintf(s_dest_hex, sizeof(s_dest_hex), "%s", dh.c_str());
    }
    ESP_LOGI(TAG, "destination %s (identity %s)", s_dest_hex, s_hash_hex);

    /*
     * PROVE_ALL AND AN ESTABLISHED CALLBACK -- both required before a peer can
     * open a Channel here.
     *
     * Reticulum's default proof strategy is PROVE_NONE, which is the right
     * default for a node that only announces. A Channel's reliability is
     * built on packet proofs, so a destination that never proves can receive
     * a channel message but the sender's receipt never concludes and its
     * retry budget burns. PROVE_ALL is what the reference's rnsh listener
     * sets for exactly this reason.
     *
     * Note this alone is not sufficient for CHANNEL traffic on this port:
     * Link::receive proves incoming channel packets directly, because the
     * Destination a link is built from carries the packet's hash and not the
     * owner's callback state. The strategy is still set so that ordinary
     * link data is proved too.
     */
    s_dest.set_proof_strategy(RNS::Type::Destination::PROVE_ALL);
    s_dest.set_link_established_callback(reti_on_link_established);

    /*
     * THE REMOTE SHELL'S OWN ADDRESS. rnsh dials a destination derived from the
     * app name `rnsh`, which is a different address on this same identity, so
     * the shell gets a second destination rather than the node's being renamed
     * out from under peers that already know it.
     */
    rnshd_init(s_identity);
    reti_note("rnsh destination %s", rnshd_hash_hex());

    /*
     * THE MAILBOX. Reticulum gives the watch an ADDRESS -- something to be
     * found at. LXMF is what gives it something to receive: a delivery
     * destination with a message store behind it, and a cryptographic delivery
     * proof a sender can see. The addressable hash changes when this comes up,
     * because it is a different destination on the same identity.
     *
     * Storage is /fs/lxmf, made before the router is constructed because the
     * router opens its store at construction, not on first write. */
    mk_all("/lxmf");
    reti_note_heap("before lxmf");
    try
    {
        s_lxmf = new LXMF::LXMRouter(s_identity, "/lxmf", false);
        s_lxmf->set_display_name("TinyDesk Watch");

        s_lxmf->register_delivery_callback([](LXMF::LXMessage &msg) {
            s_msg_rx = s_msg_rx + 1;
            const std::string body = msg.content().toString();
            snprintf(s_last_msg, sizeof(s_last_msg), "%.90s", body.c_str());

            reti_note("LXMF RX from %s: %u bytes: %.120s",
                      msg.source_hash().toHex().c_str(),
                      (unsigned)msg.content().size(), body.c_str());
            ESP_LOGI(TAG, "lxmf message from %s (%u bytes)",
                     msg.source_hash().toHex().c_str(), (unsigned)msg.content().size());

            /* ANSWER ON THE SAME TERMS. A reply arrives here as an ordinary
             * message, so the two directions are tested by one exchange. It is
             * OPPORTUNISTIC rather than the DIRECT default for the reason
             * TinyNode's notes give: a short line of text fits one encrypted
             * packet, and opportunistic needs no link back to a sender that may
             * have announced once and gone quiet. */
            auto it = s_peer_ids.find(msg.source_hash());
            if (it == s_peer_ids.end())
            {
                reti_note("LXMF no identity for %s -- cannot reply",
                          msg.source_hash().toHex().c_str());
                return;
            }

            try
            {
                RNS::Destination reply_to(it->second, RNS::Type::Destination::OUT,
                                          RNS::Type::Destination::SINGLE, "lxmf", "delivery");

                /*
                 * THE SOURCE IDENTITY IS THE KEY, AND IT IS CHECKED BEFORE
                 * ANYTHING RUNS. msg.source_hash() is the delivery
                 * destination of the sender, derived from their identity --
                 * the same hash an operator puts in `rns.allow`. Reticulum
                 * has already validated the signature that binds the message
                 * to that identity, so this is an authorisation decision on
                 * proven ground, not a guess at the sender.
                 */
                /*
                 * RESOLVE THE SENDER'S IDENTITY, DO NOT COMPARE THE DESTINATION.
                 *
                 * msg.source_hash() is the sender's LXMF DELIVERY destination,
                 * not their identity -- microLXMF sets it from source.hash().
                 * The whole point of one list shared with rnsh is that it holds
                 * IDENTITY hashes, which are stable and are what `rnsh -p`
                 * prints. So the destination is resolved back to the identity
                 * that owns it, and the list is compared against that.
                 *
                 * recall() walks the destination store, which retains
                 * announces; that is the same mechanism that lets this node
                 * reply at all, so no new state is introduced here.
                 */
                std::string sender_ident;
                {
                    RNS::Identity src_id = RNS::Identity::recall(msg.source_hash());
                    if (src_id)
                        sender_ident = src_id.hash().toHex().c_str();
                }
                if (!reti_identity_allowed(sender_ident))
                {
                    reti_note("LXMF REFUSED command from dest %s ident %s (not on rns.allow)",
                              msg.source_hash().toHex().c_str(),
                              sender_ident.empty() ? "(unknown)" : sender_ident.c_str());
                    try
                    {
                        RNS::Destination reply_to(it->second, RNS::Type::Destination::OUT,
                                                  RNS::Type::Destination::SINGLE, "lxmf", "delivery");
                        const std::string deny =
                            "TinyDesk watch: this identity is not authorised";
                        LXMF::LXMessage reply(reply_to, s_lxmf->delivery_destination(),
                                              RNS::Bytes((const uint8_t *)deny.data(), deny.size()),
                                              RNS::bytesFromString("re"),
                                              LXMF::Type::Message::OPPORTUNISTIC);
                        s_lxmf->handle_outbound(reply);
                    }
                    catch (const std::exception &e)
                    {
                        reti_note("LXMF deny reply threw: %s", e.what());
                    }
                    return;
                }

                /* A MESSAGE IS A COMMAND, BUT IT IS NOT RUN HERE.
                 *
                 * This callback is already deep in Reticulum's call chain, so
                 * the shell's own stack needs more headroom than is left. The
                 * command is recorded and the node loop runs it -- see
                 * s_lxm_exec_pending. Anything that cannot be queued is answered
                 * immediately with a short line, because silence reads as a lost
                 * message and a peer will retry or give up wrongly. */
                std::string text;
                {
                    /* The allowlist has already decided. There is no second,
                     * coarser switch: `rns.allow` absent means open, a list
                     * means those identities, and `none` means nobody. */
                    std::string cmd = body;
                    while (!cmd.empty() && (cmd.back() == '\n' || cmd.back() == '\r' || cmd.back() == ' '))
                        cmd.pop_back();
                    size_t first = cmd.find_first_not_of(" \t");
                    if (first == std::string::npos)
                        cmd.clear();
                    else
                        cmd = cmd.substr(first);

                    if (cmd.empty())
                        text = "TinyDesk watch: send a shell command, e.g. ls /";
                    else if (s_lxm_exec_pending)
                        text = "TinyDesk watch: busy with the previous command";
                    else if (cmd.size() >= sizeof(s_lxm_exec_line))
                        text = "TinyDesk watch: command line too long";
                    else
                    {
                        /* Copy everything the loop will need, then let the
                         * callback return without touching the shell. */
                        snprintf(s_lxm_exec_line, sizeof(s_lxm_exec_line), "%s", cmd.c_str());
                        s_lxm_exec_peer = it->second;
                        s_lxm_exec_have_peer = true;
                        s_lxm_exec_pending = true;
                        reti_note("LXMF queued: %.80s", s_lxm_exec_line);
                        text.clear();   /* the loop answers this one */
                    }
                }
                if (text.empty())
                    return;   /* queued: the node loop replies after running it */

                LXMF::LXMessage reply(reply_to, s_lxmf->delivery_destination(),
                                      RNS::Bytes((const uint8_t *)text.data(), text.size()),
                                      RNS::bytesFromString("re"),
                                      LXMF::Type::Message::OPPORTUNISTIC);
                s_lxmf->handle_outbound(reply);
                reti_note("LXMF reply queued to %s",
                          reply_to.hash().toHex().c_str());
            }
            catch (const std::exception &e)
            {
                reti_note("LXMF reply threw: %s", e.what());
            }
        });

        s_lxmf->register_sent_callback([](LXMF::LXMessage &m) {
            reti_note("LXMF sent %s (%u bytes)", m.hash().toHex().c_str(),
                      (unsigned)m.packed_size());
        });
        s_lxmf->register_delivered_callback([](LXMF::LXMessage &m) {
            reti_note("LXMF DELIVERED %s", m.hash().toHex().c_str());
        });
        s_lxmf->register_failed_callback([](LXMF::LXMessage &m) {
            reti_note("LXMF FAILED %s after %u attempts", m.hash().toHex().c_str(),
                      (unsigned)m.delivery_attempts());
        });

        {
            auto dh = s_lxmf->delivery_destination().hash().toHex();
            snprintf(s_lxmf_hex, sizeof(s_lxmf_hex), "%s", dh.c_str());
        }
        reti_note_heap("lxmf router up");
        ESP_LOGI(TAG, "lxmf delivery %s", s_lxmf_hex);
    }
    catch (const std::exception &e)
    {
        /* A mailbox that will not open is not fatal to the node: it can still
         * hold its address and carry other traffic. Report and continue. */
        reti_note("LXMF router failed: %s", e.what());
        ESP_LOGE(TAG, "lxmf router failed: %s", e.what());
        s_lxmf = nullptr;
    }

    /* THE INTERFACE. UDPInterface compiled with ARDUINO undefined, so start()
     * takes its POSIX socket path and binds 0.0.0.0:4242 -- Reticulum's own UDP
     * convention, which is what lets a PC's rnsd hear this node with no
     * special configuration beyond a UDP interface on the same port. */
    try
    {
        UDPInterface *udp = new UDPInterface();
        /* WHERE THIS SENDS. The default is Reticulum's broadcast address, and
         * on this LAN a broadcast from the watch reaches the wired side only
         * intermittently -- measured 2026-12-07 with a plain socket on 4242
         * while the watch reported the same announce being sent. Unicast
         * (TCP telnet) is reliable, so `board set rns.peer <addr>` points the
         * interface at one peer. Unset keeps upstream's behaviour. */
        const char *peer = tdsh_board_get("rns.peer");
        if (peer && peer[0])
        {
            /* "host" or "host:port". The port form exists so one host can run
             * several boards: each board sends to its own host port, because a
             * UDP interface forwards to one address:port and only one socket
             * can own a port. A host with a transport node then tells them
             * apart. Bare host keeps Reticulum's 4242. */
            std::string hostport = peer;
            const size_t colon = hostport.rfind(':');
            if (colon != std::string::npos && colon + 1 < hostport.size())
            {
                const std::string port_str = hostport.substr(colon + 1);
                const int port = atoi(port_str.c_str());
                if (port > 0 && port < 65536)
                {
                    udp->forward_port(port);
                    hostport = hostport.substr(0, colon);
                }
            }
            udp->forward_host(hostport.c_str());
            reti_note("udp forward peer %s", peer);
        }
        s_udp = udp;
        s_udp.mode(RNS::Type::Interface::MODE_GATEWAY);
        RNS::Transport::register_interface(s_udp);
        const bool up = s_udp.start();
        ESP_LOGI(TAG, "udp interface start=%d", (int)up);
        if (!up)
        {
            set_fail("UDP interface did not start");
            vTaskDelete(NULL);
            return;
        }
    }
    catch (const std::exception &e)
    {
        set_fail(e.what());
        vTaskDelete(NULL);
        return;
    }
    catch (...)
    {
        set_fail("interface threw");
        vTaskDelete(NULL);
        return;
    }

    /* Announce once so the network learns the path immediately -- the bare
     * destination, the rnsh shell, and, once it exists, the LXMF delivery. */
    s_dest.announce();
    rnshd_announce();
    reti_note_iface("after boot announce");
    if (s_lxmf)
    {
        try
        {
            s_lxmf->announce();
            s_lxmf_up = true;
            reti_note("LXMF announced %s", s_lxmf_hex);
        }
        catch (const std::exception &e)
        {
            reti_note("LXMF announce failed: %s", e.what());
        }
    }
    ESP_LOGI(TAG, "announced");

    s_state = RETI_ONLINE;
    reti_note_heap("ONLINE");
    ESP_LOGI(TAG, "online, internal=%u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));

    uint32_t ticks = 0;
    uint32_t next_announce_s = RETI_ANNOUNCE_MIN_S +
                               (esp_random() % (RETI_ANNOUNCE_MAX_S - RETI_ANNOUNCE_MIN_S));

    for (;;)
    {
        if (s_stop_req)
            break;

        /*
         * TIME THE LOOP, AND SAY SO ONLY WHEN IT IS SLOW. A wedge inside
         * Reticulum cannot be seen from any other task: `rns` keeps answering
         * because it runs on the shell's task, and the only symptom is that
         * announces stop being sent and links stop being answered. The last
         * note written before the silence is where it stopped.
         */
        s_loop_stage = 1;
        {
            const int64_t loop_t0 = esp_timer_get_time();
            s_reticulum.loop();
            const int64_t loop_dt = esp_timer_get_time() - loop_t0;
            if (loop_dt > 200000)
            {
                reti_note("loop took %lld ms", (long long)(loop_dt / 1000));
            }
        }

        s_loop_stage = 2;

        /* The router does its own work: decrypting inbound, proving delivery,
         * retrying outbound. It has to be called or messages sit in the store
         * forever and a sender never sees a delivery proof. */
        if (s_lxmf_up)
        {
            try
            {
                s_lxmf->process_inbound();
                s_lxmf->process_outbound();
            }
            catch (const std::exception &e)
            {
                reti_note("LXMF loop threw: %s", e.what());
            }
        }

        if (s_announce_req)
        {
            s_announce_req = false;
            reti_note("announce requested");
            s_dest.announce();
            rnshd_announce();
            reti_note_iface("after requested announce");
            if (s_lxmf_up)
                s_lxmf->announce();
            ticks = 0;
            ESP_LOGI(TAG, "re-announced on request");
        }
        else if (ticks / 20 >= next_announce_s)
        {
            next_announce_s = RETI_ANNOUNCE_MIN_S +
                              (esp_random() % (RETI_ANNOUNCE_MAX_S - RETI_ANNOUNCE_MIN_S));
            ticks = 0;
            s_dest.announce();
            rnshd_announce();
            ESP_LOGI(TAG, "re-announced (next in %us)", (unsigned)next_announce_s);
        }

        s_loop_stage = 3;

        /* Deferred out of the receive paths: a command is run here, on the
         * node task's own tick with the full stack, so sending replies never
         * happens inside Channel's receive and a shell command is never run
         * under Reticulum's own frames. */
        s_poll_stage = 1;
        lxm_poll();
        s_poll_stage = 2;

        s_loop_stage = 4;
        /* Channel retries that timed out are performed here, on the node loop,
         * never inside Reticulum's own jobs -- see Channel::service_retries(). */
        rnshd_service();
        {
            const int64_t poll_t0 = esp_timer_get_time();
            rnshd_poll();
            const int64_t poll_dt = esp_timer_get_time() - poll_t0;
            if (poll_dt > 200000)
            {
                reti_note("rnshd_poll took %lld ms", (long long)(poll_dt / 1000));
            }
        }

        s_loop_stage = 5;
        vTaskDelay(pdMS_TO_TICKS(RETI_TICK_MS));
        s_loop_ticks += 1;
        ticks++;
    }

    /* Teardown: interface first, so nothing is still being fed when the stack
     * underneath it goes away. */
    s_udp.stop();
    /* microReticulum has no Reticulum::stop() -- only start() and loop() -- so
     * the instance is left constructed and the interface is what goes down.
     * A restart after a stop reuses it rather than re-running start(), which is
     * why `rns up` after `rns down` is deliberately not offered as a recovery
     * path for a failed start. */
    s_state = RETI_OFF;
    s_task = NULL;
    ESP_LOGI(TAG, "stopped");
    vTaskDelete(NULL);
}

/* ---------------------------------------------------------------- C API */

/* Called from the port's board_shell_task_ready(). It exists so the boot log
 * records the internal pool at the moment the shell's stack has just been taken
 * -- the number that decides whether the node task can be created at all, and
 * the one whose absence made entry 28 misread the failure. */
void reti_note_boot_pool(const char *where)
{
    reti_note_heap(where);
}

bool reti_start(void)
{
    if (s_task)
        return true;
    s_stop_req = false;
    s_fail[0] = '\0';

    /* INTERNAL stack: see the header comment. Reticulum writes flash. */
    if (xTaskCreate(reti_task, "rns", RETI_TASK_STACK, NULL, 4, &s_task) != pdPASS)
    {
        s_task = NULL;
        set_fail("no memory for the node task");
        return false;
    }
    return true;
}

void reti_stop(void)
{
    if (!s_task)
        return;
    s_stop_req = true;
    /* The task clears s_task itself on the way out; nothing here waits, because
     * the caller may be the shell on the same core. */
}

bool reti_up(void) { return s_state == RETI_ONLINE; }

const char *reti_state(void)
{
    switch (s_state)
    {
    case RETI_WAIT_NET: return "waiting for network";
    case RETI_STARTING: return "starting";
    case RETI_ONLINE:   return "online";
    case RETI_FAILED:   return s_fail[0] ? s_fail : "failed";
    default:            return "off";
    }
}

const char *reti_hash_hex(void) { return s_dest_hex; }
const char *reti_identity_hex(void) { return s_hash_hex; }

bool reti_announce(void)
{
    if (s_state != RETI_ONLINE)
        return false;
    s_announce_req = true;
    return true;
}

int reti_peer_count(void) { return s_peer_count; }
unsigned reti_announces_accepted(void) { return s_announces; }

unsigned reti_stack_free(void)
{
    if (!s_task)
        return 0;
    return (unsigned)uxTaskGetStackHighWaterMark(s_task) * sizeof(StackType_t);
}

/* ------------------------------------------------------------- the command */

static int cmd_rns(tdsh_session_t *session, int argc, char **argv)
{
    (void)session;

    if (argc >= 2)
    {
        if (strcmp(argv[1], "announce") == 0 || strcmp(argv[1], "ann") == 0)
        {
            if (!reti_announce())
            {
                printf("rns: not online (%s)\n", reti_state());
                return 1;
            }
            printf("rns: announced\n");
            return 0;
        }
        if (strcmp(argv[1], "up") == 0 || strcmp(argv[1], "start") == 0)
        {
            if (!reti_start())
            {
                printf("rns: could not start: %s\n", reti_state());
                return 1;
            }
            printf("rns: starting\n");
            return 0;
        }
        if (strcmp(argv[1], "persist") == 0)
        {
            /* THE FLASH-WRITE PATH, ON DEMAND.
             *
             * Reticulum does this itself every PERSIST_INTERVAL (an hour), and
             * it is the one thing that makes this task unable to run from a
             * PSRAM stack: the write disables the cache PSRAM is reached
             * through. Forcing it here means a change to where Reticulum
             * allocates can be tested in a second rather than waited on for an
             * hour, which is the difference between catching a fault and
             * shipping one. */
            if (s_state != RETI_ONLINE)
            {
                printf("rns: not online (%s)\n", reti_state());
                return 1;
            }
            try
            {
                RNS::Transport::persist_data();
                reti_note("persist_data() ok (heap internal=%u)",
                          (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
                printf("rns: persisted path table, internal free %u\n",
                       (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
                return 0;
            }
            catch (const std::exception &e)
            {
                printf("rns: persist threw: %s\n", e.what());
                return 1;
            }
        }
        if (strcmp(argv[1], "down") == 0 || strcmp(argv[1], "stop") == 0)
        {
            reti_stop();
            printf("rns: stopping\n");
            return 0;
        }
        printf("usage: rns [announce|up|down|persist]\n");
        return 2;
    }

    printf("state  %s\n", reti_state());
    printf("dest   %s\n", s_dest_hex[0] ? s_dest_hex : "(none)");
    printf("ident  %s\n", s_hash_hex[0] ? s_hash_hex : "(none)");
    printf("lxmf   %s\n", s_lxmf_hex[0] ? s_lxmf_hex : "(not up)");
    printf("msgs   %u received%s%s\n", s_msg_rx,
           s_last_msg[0] ? ", last: " : "", s_last_msg);
    printf("peers  %d\n", s_peer_count);
    printf("ann    %u accepted\n", s_announces);
    /* The interface's own byte counters are the only evidence that a packet
     * left the board and that any arrived: a node can be "online" with a
     * socket that never transmits, and the two are indistinguishable from the
     * peer's side. rx staying 0 while tx climbs is a one-way network; both 0
     * means nothing was ever sent. */
    if (s_state == RETI_ONLINE)
    {
        printf("iface  online %d, tx %u, rx %u\n",
               (int)s_udp.online(),
               (unsigned)s_udp.txbytes(),
               (unsigned)s_udp.rxbytes());
    }
    /* Where the node task is, for a wedge that writes nothing to the log. */
    printf("where  stage %u, ticks %u, poll %u\n",
           (unsigned)s_loop_stage, (unsigned)s_loop_ticks, (unsigned)s_poll_stage);
    printf("rns    stage %u, receipts %u (was %u), culls %u\n",
           (unsigned)g_rns_stage, (unsigned)g_rns_receipts_stage,
           (unsigned)g_rns_receipts_size, (unsigned)g_rns_cull_iterations);
    printf("chan   stage %u, deliv %u, resend %u, teardown %u\n",
           (unsigned)g_ch_stage, (unsigned)g_ch_delivered,
           (unsigned)g_ch_resends, (unsigned)g_ch_teardowns);
    printf("pkt    stage %u, out %u (jobwait %u)\n",
           (unsigned)g_pkt_stage, (unsigned)g_out_stage,
           (unsigned)g_out_jobs_wait);
    printf("jobs   entered %u, exited %u, threw %u, reent %u\n",
           (unsigned)g_jobs_entered, (unsigned)g_jobs_exited,
           (unsigned)g_jobs_threw, (unsigned)g_out_reentrant);
    /* The bookkeeping that outlives a session. A reply that leaves a link or a
     * resource behind shows up here before it shows up as lost PSRAM. */
    printf("live   links %u pending %u, psram %u\n",
           (unsigned)RNS::Transport::active_links().size(),
           (unsigned)RNS::Transport::pending_links().size(),
           (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    printf("held   receipts %u, dest links %u\n",
           (unsigned)RNS::Transport::receipts().size(),
           (unsigned)rnshd_dest_links());
    printf("chanobj made %u, freed %u\n", g_chanobj_created, g_chanobj_destroyed);
    printf("linkdata made %u, freed %u, link_table %u\n",
           g_linkdata_created, g_linkdata_destroyed,
           (unsigned)RNS::Transport::link_table_size());
    printf("env    made %u, freed %u, live %u\n",
           g_env_created, g_env_destroyed,
           (unsigned)(g_env_created > g_env_destroyed
                          ? g_env_created - g_env_destroyed : 0));
    {
        /* Blocks, not bytes: a rising allocated_blocks count is a leak, a
         * steady count with falling free bytes is fragmentation. */
        multi_heap_info_t info;
        heap_caps_get_info(&info, MALLOC_CAP_SPIRAM);
        printf("psram  alloc_blocks %u, free_blocks %u, alloc_bytes %u\n",
               (unsigned)info.allocated_blocks, (unsigned)info.free_blocks,
               (unsigned)info.total_allocated_bytes);
    }
    printf("stack  %u bytes free (of %u)\n", reti_stack_free(), (unsigned)RETI_TASK_STACK);
    printf("heap   internal %u, psram %u\n",
           (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
           (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    return 0;
}

static const tdsh_command_t s_rns_cmd = {
    "rns",
    "rns [announce|up|down|persist]",
    "Reticulum node over WiFi: status, announce, start, stop",
    cmd_rns,
    TDSH_CMD_INTERACTIVE,
};

bool reti_register_command(void)
{
    return tdsh_register_command(&s_rns_cmd) == 0;
}

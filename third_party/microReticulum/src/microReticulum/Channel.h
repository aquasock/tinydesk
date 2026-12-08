/*
 * Channel.h - the Channel layer for microReticulum.
 *
 * A faithful C++ port of the MIT Python reference, RNS/Channel.py, written
 * from that reference rather than from Leviculum (AGPL) or from rnsh
 * (Reticulum License, whose field-of-use clauses are not GPL-compatible).
 * The wire format, sequencing, windowing and retry arithmetic below all come
 * from the Python reference; where this port deliberately differs, the
 * difference is called out in a comment.
 *
 * WHY THIS EXISTS. Upstream microReticulum declares Channel and never
 * implements it: Channel.h is an empty shell, Link::get_channel() is
 * commented out, and the CHANNEL case in Link::receive() is commented out
 * along with the decryption it needs. Channel is what makes a Link usable
 * for an interactive shell -- ordered, reliable, retried delivery of small
 * messages -- so an rnsh-compatible shell cannot exist without it.
 *
 * SHAPE. Three layers, same as the reference:
 *
 *   MessageBase   one message type, with pack()/unpack() over Bytes
 *   Envelope      MSGTYPE|sequence|length header plus a packed message
 *   Channel       sequences, windows, retries and the two rings
 *
 * An Envelope rides one Link Packet, so a Channel message must fit the Link
 * MDU; larger payloads are the caller's problem (rnsh splits its own streams).
 *
 * THREADING. The reference uses an RLock. Here everything runs on the node's
 * single task, so a lock is unnecessary; the one re-entrancy that matters --
 * a delivery callback firing from inside send() -- is handled by the
 * already-delivered check in send(), as in the reference.
 */
#ifndef TWATCH_RNS_CHANNEL_H
#define TWATCH_RNS_CHANNEL_H

#include "DiagStages.h"
#include "Destination.h"
#include "Type.h"
#include "Bytes.h"

#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <stdint.h>
#include <vector>

#ifdef __cplusplus
namespace RNS {

class Packet;

/*
 * One message type carried by a Channel. Subclasses supply a MSGTYPE that is
 * unique within the channel and below 0xf000 (0xf000 and above are reserved
 * for system types such as stream data).
 */
class MessageBase {
public:
	virtual ~MessageBase() {}

	/* The type tag written into the envelope header. */
	virtual uint16_t msgtype() const = 0;

	/* The message body, without the envelope header. */
	virtual Bytes pack() const = 0;

	/* Populate from a body produced by pack() on the peer. */
	virtual bool unpack(const Bytes& raw) = 0;
};

/*
 * The adapter between a Channel and whatever actually transmits. The
 * reference defines this as an abstract base (LinkChannelOutlet) so that a
 * Channel can be tested without a Link; this port keeps that split, because
 * it is the only way to exercise sequencing without a network.
 *
 * Callbacks are std::function with no arguments rather than the reference's
 * callbacks taking the packet: the Channel already knows which envelope it
 * asked about, and passing the Packet back would only invite a lookup.
 */
class ChannelOutlet {
public:
	virtual ~ChannelOutlet() {}

	/* Transmit one envelope. False if it could not be sent at all. */
	virtual bool send(const Bytes& raw, Packet& packet_out) = 0;

	/* Retransmit a packet already sent once. */
	virtual bool resend(Packet& packet) = 0;

	/* Usable bytes in one message (Link MDU minus envelope header). */
	virtual uint16_t mdu() const = 0;

	/* Round-trip time in seconds, 0 when not yet measured. */
	virtual double rtt() const = 0;

	/* True when the underlying link can carry traffic right now. */
	virtual bool is_usable() const = 0;

	/* DELIVERED / FAILED / SENT, as Type::PacketReceipt::Status. */
	virtual Type::PacketReceipt::Status get_packet_state(const Packet& packet) const = 0;

	/* Fire cb() once the packet's proof arrives. */
	virtual void set_delivered_callback(const Packet& packet, std::function<void()> cb) = 0;

	/* Fire cb() if the packet is not proved within timeout seconds. */
	virtual void set_timeout_callback(const Packet& packet, std::function<void()> cb, double timeout) = 0;

	/*
	 * Change only the timeout of an already-armed packet, keeping its
	 * callback. The reference has no equivalent because a Python receipt's
	 * set_timeout() is a plain setter; here it is separate so that re-arming
	 * one envelope after another's delivery cannot silently drop the
	 * handler.
	 */
	virtual void retune_timeout(const Packet& packet, double timeout) = 0;

	/* The retry budget ran out: tear the link down. */
	virtual void timed_out() = 0;
};

/*
 * One sequenced message in flight, or waiting to be.
 *
 * The reference keeps a TS (id(self)) for bookkeeping; here an integer id is
 * used instead, because it is what the outlet callbacks capture and comparing
 * a pointer's identity through a shared_ptr wrapper is both fragile and
 * invisible in a log.
 */
class Envelope {
public:
	Envelope() { g_env_created += 1; }
	~Envelope() { g_env_destroyed += 1; }
	/*
	 * Defined in the .cpp because it parses the header, and parsing first is
	 * load-bearing: Channel's sequence-window check runs before unpack(), so a
	 * raw envelope that deferred parsing until unpack() presented itself as
	 * sequence 0 to that check and every message after the first was dropped
	 * as "behind". Declaring it here and parsing there keeps the order honest
	 * without letting unpack() depend on the factories just to read 6 bytes.
	 */
	explicit Envelope(const Bytes& raw);
	Envelope(std::shared_ptr<MessageBase> message, uint16_t sequence)
		: _sequence(sequence), _message(std::move(message)) { g_env_created += 1; }

	/* Parse the header and hand the body to the factory for its MSGTYPE. */
	bool unpack(const std::map<uint16_t, std::function<std::shared_ptr<MessageBase>()>>& factories);

	/* Serialise header plus body into _raw. False if the message refuses. */
	bool pack();

	inline uint16_t sequence() const { return _sequence; }
	inline const Bytes& raw() const { return _raw; }
	inline std::shared_ptr<MessageBase> message() const { return _message; }

public:
	/* Unique within the Channel, so outlet callbacks can name their envelope. */
	uint32_t _id = 0;
	Bytes _raw;
	uint16_t _msgtype = 0;
	uint16_t _sequence = 0;
	uint16_t _length = 0;
	std::shared_ptr<MessageBase> _message;
	/*
	 * Held indirectly because Packet.h includes Link.h includes Channel.h: at
	 * the point this header is parsed Packet is only forward-declared, so it
	 * cannot be a by-value member here. A shared_ptr to it is fine, and Packet
	 * is itself a handle onto shared state, so this adds one indirection and
	 * no copy.
	 */
	std::shared_ptr<Packet> _packet;
	int _tries = 0;
	bool _framed = false;   // _raw already carries the envelope header
	bool _unpacked = false;
	bool _packed = false;
	bool _tracked = false;
};

class Channel {
public:
	/* Window sizes and retry budget, from the reference. */
	static const uint16_t MSG_HEADER_LEN     = 6;      // MSGTYPE + sequence + length
	static const uint16_t WINDOW             = 2;
	static const uint16_t WINDOW_MIN         = 2;
	static const uint16_t WINDOW_MIN_LIMIT_SLOW   = 2;
	static const uint16_t WINDOW_MIN_LIMIT_MEDIUM = 5;
	static const uint16_t WINDOW_MIN_LIMIT_FAST   = 16;
	static const uint16_t WINDOW_MAX_SLOW    = 5;
	static const uint16_t WINDOW_MAX_MEDIUM  = 12;
	static const uint16_t WINDOW_MAX_FAST    = 48;
	static const uint16_t WINDOW_MAX         = WINDOW_MAX_FAST;
	static const uint16_t FAST_RATE_THRESHOLD = 10;
	static const uint16_t WINDOW_FLEXIBILITY = 4;
	static constexpr double RTT_FAST           = 0.18;
	static constexpr double RTT_MEDIUM         = 0.75;
	static constexpr double RTT_SLOW           = 1.45;
	static const uint16_t SEQ_MAX            = 0xFFFF;
	static const uint32_t SEQ_MODULUS        = 0x10000;
	static const int      MAX_TRIES          = 5;

public:
	Channel() {}
	explicit Channel(ChannelOutlet* outlet) { setup(outlet); }
	Channel(Type::NoneConstructor none) {}

	Channel(const Channel& channel) : _object(channel._object) {}
	Channel& operator = (const Channel& channel) {
		_object = channel._object;
		return *this;
	}
	inline explicit operator bool() const { return _object.get() != nullptr; }

	/* Attach an outlet and size the window to the link's measured RTT. */
	void setup(ChannelOutlet* outlet);

	/* Register a message type this channel can receive. */
	bool register_message_type(uint16_t msgtype,
	                           std::function<std::shared_ptr<MessageBase>()> factory);

	/* Called with each message that arrives in sequence. Return true to stop. */
	void add_message_handler(std::function<bool(std::shared_ptr<MessageBase>)> callback);

	/* A framed envelope arrived from the link (already decrypted). */
	void receive(const Bytes& raw);

	/* Sequence, transmit and track one message. nullptr on failure. */
	std::shared_ptr<Envelope> send(std::shared_ptr<MessageBase> message);

	/*
	 * Perform any retries that timed out. Call this from the owner's own loop,
	 * never from inside a Reticulum callback: the reference does this work on a
	 * daemon thread and this port has none, so the deferral is explicit. See
	 * _timed_out() for the two failure modes that make it necessary.
	 */
	void service_retries();

	uint16_t mdu() const;
	bool is_ready_to_send() const;

	void shutdown();

private:
	class Object;

	/*
	 * The receipt callbacks outlive any single call: a proof or a timeout can
	 * arrive after the caller has moved on, and after the link has closed and
	 * the Channel itself has been destroyed. They therefore operate on the
	 * shared Object rather than on `this`, so a late callback finds valid
	 * state -- possibly with _outlet already cleared, which the guard covers --
	 * instead of a dangling Channel. Capturing `this` here crashed the board
	 * in RNS::Channel::_timed_out on the first teardown-with-retry.
	 */
	static void _delivered(const std::shared_ptr<Object>& obj, uint32_t envelope_id);
	static void _do_timeout(const std::shared_ptr<Object>& obj, uint32_t envelope_id);
	static void _timed_out(const std::shared_ptr<Object>& obj, uint32_t envelope_id);
	static double _get_packet_timeout_time(const std::shared_ptr<Object>& obj, int tries);
	static void _update_packet_timeouts(const std::shared_ptr<Object>& obj);

	void _clear_rings();
	bool _emplace_envelope(std::shared_ptr<Envelope> envelope, std::deque<std::shared_ptr<Envelope>>& ring);
	void _run_callbacks(const std::shared_ptr<MessageBase>& message);

private:
	class Object {
	public:
		Object() { g_chanobj_created += 1; }
		~Object() { g_chanobj_destroyed += 1; }
		ChannelOutlet* _outlet = nullptr;
		std::deque<std::shared_ptr<Envelope>> _tx_ring;
		std::deque<std::shared_ptr<Envelope>> _rx_ring;
		/* Envelope ids whose timeout fired, waiting for service_retries(). */
		std::vector<uint32_t> _retry_pending;
		bool _servicing = false;
		std::vector<std::function<bool(std::shared_ptr<MessageBase>)>> _message_callbacks;
		std::map<uint16_t, std::function<std::shared_ptr<MessageBase>()>> _message_factories;
		uint16_t _next_sequence = 0;
		uint16_t _next_rx_sequence = 0;
		uint32_t _next_envelope_id = 1;
		uint16_t _window = WINDOW;
		uint16_t _window_max = WINDOW_MAX_SLOW;
		uint16_t _window_min = WINDOW_MIN;
		uint16_t _window_flexibility = WINDOW_FLEXIBILITY;
		int _max_tries = MAX_TRIES;
		int _fast_rate_rounds = 0;
		int _medium_rate_rounds = 0;
	};

	std::shared_ptr<Object> _object;
};

} // namespace RNS
#endif // __cplusplus

#endif // TWATCH_RNS_CHANNEL_H

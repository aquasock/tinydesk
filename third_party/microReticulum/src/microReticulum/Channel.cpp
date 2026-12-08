#include "DiagStages.h"

/* T-Watch Ultra port diagnostics (core-log entry 47): where _timed_out is. */
volatile uint32_t g_ch_stage = 0;
volatile uint32_t g_ch_delivered = 0;
volatile uint32_t g_ch_resends = 0;
volatile uint32_t g_ch_teardowns = 0;
/* Envelope lifetime: if created keeps outrunning destroyed, envelopes are
 * being retained -- the tx ring, or a reference cycle through the receipt
 * callbacks that capture the Channel's shared Object. */
volatile unsigned g_env_created = 0;
volatile unsigned g_chanobj_created = 0;
volatile unsigned g_chanobj_destroyed = 0;
volatile unsigned g_env_destroyed = 0;
volatile uint32_t g_env_ring = 0;
volatile uint32_t g_pkt_created = 0;
volatile uint32_t g_pkt_destroyed = 0;

/*
 * Channel.cpp - the Channel layer for microReticulum. See Channel.h.
 *
 * Ported from RNS/Channel.py (MIT, Mark Qvist and contributors). The
 * arithmetic here is deliberately the reference's, not an improvement on it,
 * because the peer running the reference is what this has to interoperate
 * with: window growth thresholds, the 1.5^tries backoff and the sequence
 * wrap handling all match.
 */

#include "Channel.h"
#include "DiagStages.h"
#include "Packet.h"
#include "Log.h"

#include <algorithm>
#include <cmath>

using namespace RNS;
using namespace RNS::Utilities;

/*
 * Bytes has no native 16-bit append, and its operator<< overloads are for
 * uint8_t/string/Bytes. The envelope header is big-endian on the wire, as
 * struct.pack(">HHH") produces.
 */
static uint16_t read_u16(const Bytes& bytes, size_t offset) {
	if (offset + 1 >= bytes.size()) return 0;
	return static_cast<uint16_t>((bytes[offset] << 8) | bytes[offset + 1]);
}

// ============================================================================
// Envelope
// ============================================================================

Envelope::Envelope(const Bytes& raw) : _raw(raw), _framed(true) {
	if (raw.size() >= Channel::MSG_HEADER_LEN) {
		_msgtype  = read_u16(raw, 0);
		_sequence = read_u16(raw, 2);
		_length   = read_u16(raw, 4);
	}
}

bool Envelope::pack() {
	if (!_message) {
		ERROR("Channel envelope has no message to pack");
		return false;
	}

	const Bytes body = _message->pack();

	Bytes framed;
	framed << static_cast<uint8_t>((_message->msgtype() >> 8) & 0xFF);
	framed << static_cast<uint8_t>(_message->msgtype() & 0xFF);
	framed << static_cast<uint8_t>((_sequence >> 8) & 0xFF);
	framed << static_cast<uint8_t>(_sequence & 0xFF);
	framed << static_cast<uint8_t>((body.size() >> 8) & 0xFF);
	framed << static_cast<uint8_t>(body.size() & 0xFF);

	if (body.size() > 0) {
		framed.append(body);
	}

	_raw = framed;
	_packed = true;
	_framed = true;

	return true;
}

bool Envelope::unpack(const std::map<uint16_t, std::function<std::shared_ptr<MessageBase>()>>& factories) {
	if (_raw.size() < Channel::MSG_HEADER_LEN) {
		ERRORF("Channel envelope too short: %u bytes", (unsigned)_raw.size());
		return false;
	}

	/* Header fields were parsed by the constructor; re-reading them here would
	 * be harmless but would hide the fact that the sequence is already known. */
	const uint16_t msgtype = _msgtype;
	const uint16_t length = _length;

	const Bytes body = _raw.mid(Channel::MSG_HEADER_LEN, length);

	const auto it = factories.find(msgtype);
	if (it == factories.end()) {
		ERRORF("Unable to find constructor for Channel MSGTYPE 0x%04x", msgtype);
		return false;
	}

	std::shared_ptr<MessageBase> message = it->second();
	if (!message) {
		ERRORF("Channel MSGTYPE 0x%04x factory returned nothing", msgtype);
		return false;
	}

	if (!message->unpack(body)) {
		ERRORF("Channel MSGTYPE 0x%04x refused a %u-byte body", msgtype, (unsigned)body.size());
		return false;
	}

	_message = std::move(message);
	_unpacked = true;

	return true;
}

// ============================================================================
// Channel
// ============================================================================

void Channel::setup(ChannelOutlet* outlet) {
	if (!_object) {
		_object = std::make_shared<Object>();
	}

	_object->_outlet = outlet;

	/*
	 * The reference sizes the initial window from the link's measured RTT,
	 * and collapses to a window of one when the link is slower than
	 * RTT_SLOW. A fresh link has rtt == 0, which takes the fast-looking
	 * branch with the slow maximum; that is the reference's behaviour and it
	 * self-corrects once proofs establish an RTT.
	 *
	 * Note the window is never 1 by growth -- only by this initial choice --
	 * so "stop and wait" is a property of a slow link, not a mode.
	 */
	if (outlet && outlet->rtt() > RTT_SLOW) {
		_object->_window = 1;
		_object->_window_max = 1;
		_object->_window_min = 1;
		_object->_window_flexibility = 1;
	} else {
		_object->_window = WINDOW;
		_object->_window_max = WINDOW_MAX_SLOW;
		_object->_window_min = WINDOW_MIN;
		_object->_window_flexibility = WINDOW_FLEXIBILITY;
	}
}

bool Channel::register_message_type(uint16_t msgtype,
                                    std::function<std::shared_ptr<MessageBase>()> factory) {
	if (!_object) {
		_object = std::make_shared<Object>();
	}

	if (msgtype >= 0xf000) {
		/* The reference reserves 0xf000+ for system types such as stream data. */
		ERRORF("Channel MSGTYPE 0x%04x is in the system-reserved range", msgtype);
		return false;
	}

	if (!factory) {
		ERRORF("Channel MSGTYPE 0x%04x registered without a factory", msgtype);
		return false;
	}

	_object->_message_factories[msgtype] = std::move(factory);

	return true;
}

void Channel::add_message_handler(std::function<bool(std::shared_ptr<MessageBase>)> callback) {
	if (!_object) {
		_object = std::make_shared<Object>();
	}
	_object->_message_callbacks.push_back(std::move(callback));
}

void Channel::_run_callbacks(const std::shared_ptr<MessageBase>& message) {
	/* Copy: a callback is allowed to add another one. */
	auto callbacks = _object->_message_callbacks;
	for (auto& cb : callbacks) {
		try {
			if (cb(message)) return;
		}
		catch (const std::exception& e) {
			ERRORF("Channel message callback threw: %s", e.what());
		}
	}
}

bool Channel::_emplace_envelope(std::shared_ptr<Envelope> envelope,
                                std::deque<std::shared_ptr<Envelope>>& ring) {
	for (const auto& existing : ring) {
		if (existing->_sequence == envelope->_sequence) {
			return false;   /* duplicate */
		}
	}

	ring.push_back(envelope);

	/*
	 * Keep the ring ordered by sequence so the contiguous-run scan below can
	 * start at the front. A short insertion sort is right here: the ring is
	 * at most the window deep.
	 */
	for (size_t i = ring.size(); i > 1; --i) {
		if (ring[i - 2]->_sequence > ring[i - 1]->_sequence) {
			std::swap(ring[i - 2], ring[i - 1]);
		} else {
			break;
		}
	}

	return true;
}

void Channel::receive(const Bytes& raw) {
	if (!_object || !_object->_outlet) {
		return;
	}

	try {
		auto envelope = std::make_shared<Envelope>(raw);

		/* Sequence window check, as the reference does it, wrap included. */
		if (envelope->_sequence < _object->_next_rx_sequence) {
			const uint32_t window_overflow =
				(_object->_next_rx_sequence + WINDOW_MAX) % SEQ_MODULUS;
			if (window_overflow < _object->_next_rx_sequence) {
				if (envelope->_sequence > window_overflow) {
					DEBUGF("Invalid packet sequence (%u) received on channel", envelope->_sequence);
					return;
				}
			} else {
				DEBUGF("Invalid packet sequence (%u) received on channel", envelope->_sequence);
				return;
			}
		} else if (envelope->_sequence > _object->_next_rx_sequence + WINDOW_MAX) {
			DEBUGF("Invalid packet sequence (%u) received on channel", envelope->_sequence);
			return;
		}

		if (!_emplace_envelope(envelope, _object->_rx_ring)) {
			DEBUG("Duplicate message received on channel");
			return;
		}

		/*
		 * Hand up every envelope that continues the run from
		 * _next_rx_sequence. Looping rather than the reference's single
		 * pass at wrap: the effect is identical, and this cannot leave a
		 * deliverable envelope sitting in the ring.
		 */
		while (true) {
			std::shared_ptr<Envelope> next;
			for (auto& e : _object->_rx_ring) {
				if (e->_sequence == _object->_next_rx_sequence) {
					next = e;
					break;
				}
			}

			if (!next) break;

			auto it = std::find(_object->_rx_ring.begin(), _object->_rx_ring.end(), next);
			if (it != _object->_rx_ring.end()) {
				_object->_rx_ring.erase(it);
			}

			_object->_next_rx_sequence =
				static_cast<uint16_t>((_object->_next_rx_sequence + 1) % SEQ_MODULUS);

			if (!next->_unpacked) {
				if (!next->unpack(_object->_message_factories)) {
					continue;
				}
			}

			_run_callbacks(next->_message);
		}
	}
	catch (const std::exception& e) {
		ERRORF("An error occurred while receiving data on channel: %s", e.what());
	}
}

bool Channel::is_ready_to_send() const {
	if (!_object || !_object->_outlet) return false;
	if (!_object->_outlet->is_usable()) return false;
	return true;
}

uint16_t Channel::mdu() const {
	if (!_object || !_object->_outlet) return 0;

	uint32_t mdu = _object->_outlet->mdu();
	if (mdu <= MSG_HEADER_LEN) return 0;

	mdu -= MSG_HEADER_LEN;   /* MSGTYPE + sequence + length */

	/*
	 * The reference subtracts the header twice: once from the Link MDU to get
	 * the channel MDU, then once more inside StreamDataMessage's OVERHEAD
	 * constant. Only the first subtraction belongs here -- this is the
	 * payload budget for a message body, and subtracting again would shrink
	 * every stream chunk by six bytes for no protocol reason.
	 */
	if (mdu > 0xFFFF) mdu = 0xFFFF;

	return static_cast<uint16_t>(mdu);
}

double Channel::_get_packet_timeout_time(const std::shared_ptr<Object>& obj, int tries) {
	if (!obj || !obj->_outlet) return 0.0;
	if (tries < 1) tries = 1;

	const double rtt = obj->_outlet->rtt();
	const double base = std::max(rtt * 2.5, 0.025);
	const double ring_depth = static_cast<double>(obj->_tx_ring.size()) + 1.5;

	return std::pow(1.5, static_cast<double>(tries - 1)) * base * ring_depth;
}

void Channel::_update_packet_timeouts(const std::shared_ptr<Object>& obj) {
	if (!obj || !obj->_outlet) return;

	for (auto& envelope : obj->_tx_ring) {
		if (!envelope->_packet) continue;
		const double updated = _get_packet_timeout_time(obj, envelope->_tries);
		obj->_outlet->retune_timeout(*envelope->_packet, updated);
	}
}

void Channel::_delivered(const std::shared_ptr<Object>& obj, uint32_t envelope_id) {
	if (!obj || !obj->_outlet) return;

	auto found = std::find_if(obj->_tx_ring.begin(), obj->_tx_ring.end(),
		[envelope_id](const std::shared_ptr<Envelope>& e) { return e->_id == envelope_id; });

	if (found == obj->_tx_ring.end()) {
		return;   /* already handled */
	}

	auto envelope = *found;
	envelope->_tracked = false;
	obj->_tx_ring.erase(found);

	/* Window growth, and the rate-based ceiling raise, exactly as reference. */
	if (obj->_window < obj->_window_max) {
		obj->_window += 1;
	}

	const double rtt = obj->_outlet->rtt();
	if (rtt != 0) {
		if (rtt > RTT_FAST) {
			obj->_fast_rate_rounds = 0;
			if (rtt > RTT_MEDIUM) {
				obj->_medium_rate_rounds = 0;
			} else {
				obj->_medium_rate_rounds += 1;
				if (obj->_window_max < WINDOW_MAX_MEDIUM &&
				    obj->_medium_rate_rounds == FAST_RATE_THRESHOLD) {
					obj->_window_max = WINDOW_MAX_MEDIUM;
					obj->_window_min = WINDOW_MIN_LIMIT_MEDIUM;
				}
			}
		} else {
			obj->_fast_rate_rounds += 1;
			if (obj->_window_max < WINDOW_MAX_FAST &&
			    obj->_fast_rate_rounds == FAST_RATE_THRESHOLD) {
				obj->_window_max = WINDOW_MAX_FAST;
				obj->_window_min = WINDOW_MIN_LIMIT_FAST;
			}
		}
	}
}

/*
 * A TIMEOUT IS RECORDED HERE AND SERVICED LATER, ON THE NODE LOOP.
 *
 * The reference dispatches this callback on a daemon thread, so the resend it
 * performs runs outside Transport::jobs(). This port has no thread runtime and
 * dispatches synchronously -- from inside jobs(), because receipts are swept in
 * the same function that sets Transport::_jobs_running. Doing the resend here
 * has two consequences that both wedge the board:
 *
 *   - Transport::outbound() waits for _jobs_running, which only this call's own
 *     caller can clear. That deadlock was measured at 33,808 spins (core-log
 *     entry 47) and is fixed by the re-entrancy guard in outbound().
 *   - even with that guard, resending inside the sweep creates a fresh receipt
 *     while Transport is culling receipts down to its cap, so the cull loop
 *     never reaches a size it is satisfied with. Measured: 588 iterations and
 *     still climbing.
 *
 * So the callback only notes which envelope timed out; the port calls
 * service_retries() from its own loop, where no Transport job is running, and
 * the work happens there. That is what the reference's thread boundary buys.
 */
void Channel::_timed_out(const std::shared_ptr<Object>& obj, uint32_t envelope_id) {
	if (!obj || !obj->_outlet) return;
	if (obj->_retry_pending.size() < 64) {
		obj->_retry_pending.push_back(envelope_id);
	}
}

void Channel::service_retries() {
	if (!_object || !_object->_outlet) return;
	if (_object->_servicing) return;
	_object->_servicing = true;

	std::vector<uint32_t> pending;
	pending.swap(_object->_retry_pending);
	for (uint32_t id : pending) {
		if (!_object || !_object->_outlet) break;
		_do_timeout(_object, id);
	}

	_object->_servicing = false;
}

void Channel::_do_timeout(const std::shared_ptr<Object>& obj, uint32_t envelope_id) {
	g_ch_stage = 1;
	if (!obj || !obj->_outlet) return;

	auto found = std::find_if(obj->_tx_ring.begin(), obj->_tx_ring.end(),
		[envelope_id](const std::shared_ptr<Envelope>& e) { return e->_id == envelope_id; });

	if (found == obj->_tx_ring.end()) {
		return;
	}

	auto envelope = *found;
	if (!envelope->_packet) return;

	g_ch_stage = 2;
	if (obj->_outlet->get_packet_state(*envelope->_packet) ==
	    Type::PacketReceipt::DELIVERED) {
		/* Proof arrived after the timeout was armed. */
		g_ch_delivered += 1;
		_delivered(obj, envelope_id);
		g_ch_stage = 3;
		return;
	}

	if (envelope->_tries >= obj->_max_tries) {
		ERROR("Retry count exceeded on channel, tearing down link");

		/*
		 * ORDER MATTERS. shutdown() clears _outlet, so the outlet has to be
		 * taken first; dereferencing it afterwards was the LoadProhibited
		 * that crashed the board in this function. The shared Object keeps
		 * the outlet pointer valid across the shutdown call.
		 */
		g_ch_teardowns += 1;
		ChannelOutlet* outlet = obj->_outlet;
		obj->_tx_ring.clear();
		obj->_rx_ring.clear();
		obj->_outlet = nullptr;

		if (outlet) outlet->timed_out();
		return;
	}

	envelope->_tries += 1;

	/* Back off the window on a loss, as the reference does. */
	if (obj->_window > obj->_window_min) {
		obj->_window -= 1;
		if (obj->_window_max > (obj->_window_min + obj->_window_flexibility)) {
			obj->_window_max -= 1;
		}
	}

	g_ch_stage = 4;
	g_ch_resends += 1;
	if (!obj->_outlet->resend(*envelope->_packet)) {
		ERROR("Failed to resend packet");
		g_ch_stage = 5;
		return;
	}
	g_ch_stage = 6;

	obj->_outlet->set_delivered_callback(*envelope->_packet,
		[obj, envelope_id]() { _delivered(obj, envelope_id); });

	obj->_outlet->set_timeout_callback(*envelope->_packet,
		[obj, envelope_id]() { _timed_out(obj, envelope_id); },
		_get_packet_timeout_time(obj, envelope->_tries));

	g_ch_stage = 7;
	_update_packet_timeouts(obj);
	g_ch_stage = 8;

	if (obj->_outlet->get_packet_state(*envelope->_packet) ==
	    Type::PacketReceipt::DELIVERED) {
		_delivered(obj, envelope_id);
	}
	g_ch_stage = 9;
}


std::shared_ptr<Envelope> Channel::send(std::shared_ptr<MessageBase> message) {
	if (!_object || !_object->_outlet || !message) {
		return nullptr;
	}

	if (!is_ready_to_send()) {
		ERROR("Channel is not ready to send");
		return nullptr;
	}

	const uint16_t reserved_sequence = _object->_next_sequence;

	auto envelope = std::make_shared<Envelope>(std::move(message), reserved_sequence);
	if (!envelope->pack()) {
		return nullptr;
	}

	if (envelope->_raw.size() > mdu()) {
		ERRORF("Packed message too big for packet: %u > %u",
			(unsigned)envelope->_raw.size(), (unsigned)mdu());
		return nullptr;
	}

	_object->_next_sequence = static_cast<uint16_t>((reserved_sequence + 1) % SEQ_MODULUS);

	const uint32_t envelope_id = _object->_next_envelope_id++;

	Packet packet{Type::NONE};
	if (!_object->_outlet->send(envelope->_raw, packet)) {
		/* Roll the sequence back so the peer sees no gap. */
		_object->_next_sequence = reserved_sequence;
		ERROR("Channel outlet did not transmit packet");
		return nullptr;
	}

	envelope->_id = envelope_id;
	envelope->_packet = std::make_shared<Packet>(packet);
	envelope->_tries += 1;
	envelope->_tracked = true;

	_object->_tx_ring.push_back(envelope);

	/*
	 * Capture the shared Object, not `this`. These callbacks fire from the
	 * proof and timeout paths, which can run after this Channel handle is
	 * gone; holding the Object keeps the state they touch alive.
	 */
	const std::shared_ptr<Object> obj = _object;

	obj->_outlet->set_delivered_callback(*envelope->_packet,
		[obj, envelope_id]() { _delivered(obj, envelope_id); });

	obj->_outlet->set_timeout_callback(*envelope->_packet,
		[obj, envelope_id]() { _timed_out(obj, envelope_id); },
		_get_packet_timeout_time(obj, envelope->_tries));

	_update_packet_timeouts(obj);

	if (obj->_outlet->get_packet_state(*envelope->_packet) ==
	    Type::PacketReceipt::DELIVERED) {
		_delivered(obj, envelope_id);
	}

	return envelope;
}

void Channel::_clear_rings() {
	if (!_object) return;
	_object->_tx_ring.clear();
	_object->_rx_ring.clear();
}

void Channel::shutdown() {
	if (!_object) return;
	_clear_rings();
	_object->_outlet = nullptr;
}

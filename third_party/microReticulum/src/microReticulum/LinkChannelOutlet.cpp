/*
 * LinkChannelOutlet.cpp - see LinkChannelOutlet.h.
 *
 * The receipts here are the Link's own packet receipts, so reliability comes
 * from Reticulum's existing proof machinery rather than from anything this
 * file adds. That is why the vendor fixes to PacketReceipt::validate_link_proof
 * and to the destination proof strategy are prerequisites, not polish: without
 * them a receipt stays SENT for ever and every channel packet is retransmitted
 * until the retry budget runs out.
 */

#include "LinkChannelOutlet.h"
#include "Log.h"

using namespace RNS;
using namespace RNS::Utilities;

bool LinkChannelOutlet::send(const Bytes& raw, Packet& packet_out) {
	if (!_link) {
		ERROR("LinkChannelOutlet::send with no link");
		return false;
	}

	if (_link.status() != Type::Link::ACTIVE) {
		/*
		 * The reference returns an unsent packet here and Channel raises
		 * ME_LINK_NOT_READY. Returning false is the same outcome, caught one
		 * frame earlier and with the link's state in the log.
		 */
		DEBUGF("LinkChannelOutlet::send while link is not active (%d)", (int)_link.status());
		return false;
	}

	Packet packet(_link, raw);
	packet.context(Type::Packet::CHANNEL);

	/*
	 * receipt_send() rather than send(): send() discards the receipt, and the
	 * receipt is the whole of this outlet's reliability.
	 */
	const PacketReceipt receipt = packet.receipt_send();

	if (!receipt) {
		ERROR("LinkChannelOutlet::send produced no receipt");
		return false;
	}

	packet_out = packet;

	return true;
}

bool LinkChannelOutlet::resend(Packet& packet) {
	if (!packet) {
		return false;
	}

	return packet.resend();
}

uint16_t LinkChannelOutlet::mdu() const {
	if (!_link) return 0;
	/* Link has get_mdu() rather than a mdu member; it is ACTIVE-gated. */
	return const_cast<Link&>(_link).get_mdu();
}

double LinkChannelOutlet::rtt() const {
	if (!_link) return 0.0;
	return _link.rtt();
}

bool LinkChannelOutlet::is_usable() const {
	if (!_link) return false;

	/*
	 * The reference's is_usable() returns True unconditionally, with a TODO
	 * saying the link-status version had problems. Sending over a link that
	 * is not ACTIVE throws here (Packet::receipt_send), so this port answers
	 * the question honestly instead of reproducing the TODO.
	 */
	return _link.status() == Type::Link::ACTIVE;
}

Type::PacketReceipt::Status LinkChannelOutlet::get_packet_state(const Packet& packet) const {
	if (!packet) return Type::PacketReceipt::FAILED;

	const PacketReceipt& receipt = packet.receipt();
	if (!receipt) return Type::PacketReceipt::FAILED;

	return receipt.status();
}

void LinkChannelOutlet::set_delivered_callback(const Packet& packet, std::function<void()> cb) {
	if (!packet) return;

	const PacketReceipt& receipt = packet.receipt();
	if (!receipt) return;

	/*
	 * The getter is const; the handler setters are not. The receipt is a
	 * handle onto shared state, so const_cast here changes the shared object
	 * and not a copy -- which is what the caller wants.
	 */
	PacketReceipt& mutable_receipt = const_cast<PacketReceipt&>(receipt);

	if (!cb) {
		mutable_receipt.set_delivery_handler(nullptr);
		return;
	}

	mutable_receipt.set_delivery_handler([cb](const PacketReceipt&) {
		cb();
	});
}

void LinkChannelOutlet::set_timeout_callback(const Packet& packet, std::function<void()> cb, double timeout) {
	if (!packet) return;

	const PacketReceipt& receipt = packet.receipt();
	if (!receipt) return;

	PacketReceipt& mutable_receipt = const_cast<PacketReceipt&>(receipt);

	if (!cb) {
		mutable_receipt.set_timeout_handler(nullptr);
		return;
	}

	mutable_receipt.set_timeout_handler([cb](const PacketReceipt&) {
		cb();
	});

	/*
	 * The reference keeps its timeout as a float and Channel computes a
	 * fractional one. microReticulum's PacketReceipt::set_timeout takes an
	 * int16_t, which truncates anything below a second to zero and fires
	 * every timeout immediately; Packet.h is widened to double for this
	 * port. See THIRD-PARTY.md for that vendor patch.
	 */
	mutable_receipt.set_timeout(timeout);
}

void LinkChannelOutlet::retune_timeout(const Packet& packet, double timeout) {
	if (!packet) return;

	const PacketReceipt& receipt = packet.receipt();
	if (!receipt) return;

	const_cast<PacketReceipt&>(receipt).set_timeout(timeout);
}

void LinkChannelOutlet::timed_out() {
	if (!_link) return;

	ERROR("Channel gave up on a link, tearing it down");
	_link.teardown();
}

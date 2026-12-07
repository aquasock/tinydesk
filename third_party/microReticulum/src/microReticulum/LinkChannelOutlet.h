/*
 * LinkChannelOutlet.h - the ChannelOutlet that carries a Channel over a Link.
 *
 * This is the concrete adapter the reference calls LinkChannelOutlet
 * (RNS/Channel.py, MIT). It is separate from Channel.h because Channel must
 * be usable without a Link -- the sequencing can then be tested with a stub
 * outlet -- and because Link.h has no need to know what a Link carries.
 *
 * Each call maps to the reference's own one-for-one:
 *
 *   send()      Packet(link, raw, context=CHANNEL).send()
 *   resend()    packet.resend()
 *   mdu()       link.mdu()
 *   rtt()       link.rtt()
 *   state       packet.receipt.get_status()
 *   timed_out() link.teardown()
 */
#ifndef TWATCH_RNS_LINK_CHANNEL_OUTLET_H
#define TWATCH_RNS_LINK_CHANNEL_OUTLET_H

#include "Channel.h"
#include "Link.h"
#include "Packet.h"

#ifdef __cplusplus
namespace RNS {

class LinkChannelOutlet : public ChannelOutlet {
public:
	LinkChannelOutlet() {}
	explicit LinkChannelOutlet(const Link& link) : _link(link) {}

	void link(const Link& link) { _link = link; }
	inline const Link& link() const { return _link; }

public:
	bool send(const Bytes& raw, Packet& packet_out) override;
	bool resend(Packet& packet) override;
	uint16_t mdu() const override;
	double rtt() const override;
	bool is_usable() const override;
	Type::PacketReceipt::Status get_packet_state(const Packet& packet) const override;
	void set_delivered_callback(const Packet& packet, std::function<void()> cb) override;
	void set_timeout_callback(const Packet& packet, std::function<void()> cb, double timeout) override;
	void retune_timeout(const Packet& packet, double timeout) override;
	void timed_out() override;

private:
	Link _link = {Type::NONE};
};

} // namespace RNS
#endif // __cplusplus

#endif // TWATCH_RNS_LINK_CHANNEL_OUTLET_H

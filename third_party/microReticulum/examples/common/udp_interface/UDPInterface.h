#pragma once

#include <microReticulum/Interface.h>
#include <microReticulum/Bytes.h>
#include <microReticulum/Type.h>

#ifdef ARDUINO
#include <WiFi.h>
#include <WiFiUdp.h>
//#include <AsyncUDP.h>
#else
#include <netinet/in.h>
#endif

#include <stdint.h>

#ifndef DEFAULT_UDP_PORT
#define DEFAULT_UDP_PORT		4242
#endif
// Separate local/remote ports are useful for point-to-point loopback on a
// single host where broadcast doesn't reach the other process; default to
// the common DEFAULT_UDP_PORT for backward compatibility.
#ifndef DEFAULT_UDP_LOCAL_PORT
#define DEFAULT_UDP_LOCAL_PORT		DEFAULT_UDP_PORT
#endif
#ifndef DEFAULT_UDP_REMOTE_PORT
#define DEFAULT_UDP_REMOTE_PORT		DEFAULT_UDP_PORT
#endif
#ifndef DEFAULT_UDP_LOCAL_HOST
#define DEFAULT_UDP_LOCAL_HOST	"0.0.0.0"
#endif
#ifndef DEFAULT_UDP_REMOTE_HOST
#define DEFAULT_UDP_REMOTE_HOST	"255.255.255.255"
#endif

class UDPInterface : public RNS::InterfaceImpl {

public:
	static const uint32_t BITRATE_GUESS = 10*1000*1000;

	//z def get_address_for_if(name):
	//z def get_broadcast_for_if(name):

public:
	//p def __init__(self, owner, name, device=None, bindip=None, bindport=None, forwardip=None, forwardport=None):
	UDPInterface(const char* name = "UDPInterface");
	virtual ~UDPInterface();

	//bool start(const char* wifi_ssid, const char* wifi_password, int port = DEFAULT_UDP_PORT, const char* local_host = nullptr);
	virtual bool start();
	virtual void stop();
	virtual void loop();

	/*
	 * Where this interface sends. The default is the broadcast address
	 * (DEFAULT_UDP_REMOTE_HOST), which is what Reticulum assumes and what
	 * upstream does. On a network whose AP does not flood client broadcasts,
	 * a unicast peer is the only way to be heard -- measured on the T-Watch
	 * Ultra, where announces reached the wired side intermittently and never
	 * while a plain socket was listening. Called before start().
	 */
	void forward_host(const char* host)
	{
		if (host && host[0]) _remote_host = host;
	}

	/*
	 * The peer's UDP port. Defaults to 4242, which is Reticulum's convention
	 * and what a board using stock settings expects. A host running several
	 * boards needs each on its own port, because one interface forwards to one
	 * address:port and only one socket can own a port.
	 */
	void forward_port(int port)
	{
		if (port > 0 && port < 65536) _remote_port = port;
	}

	virtual inline std::string toString() const { return "UDPInterface[" + _name + "/" + _local_host + ":" + std::to_string(_local_port) + "]"; }
	//virtual inline std::string toString() const { return "UDPInterface[" + name() + "]"; }

protected:
	virtual bool send_outgoing(const RNS::Bytes& data);
	void on_incoming(const RNS::Bytes& data);

private:
	//uint8_t buffer[Type::Reticulum::MTU] = {0};
	RNS::Bytes _buffer;

	// WiFi network name and password
	std::string _wifi_ssid;
	std::string _wifi_password;

	// IP address to send UDP data to.
	// it can be ip address of the server or 
	// broadcast
	std::string _local_host = DEFAULT_UDP_LOCAL_HOST;
	int _local_port = DEFAULT_UDP_LOCAL_PORT;
	std::string _remote_host = DEFAULT_UDP_REMOTE_HOST;
	int _remote_port = DEFAULT_UDP_REMOTE_PORT;

	// create UDP instance
#ifdef ARDUINO
	WiFiUDP udp;
	//AsyncUDP udp;
#else
	int _socket = -1;
	in_addr_t _local_address = INADDR_ANY;
	in_addr_t _remote_address = INADDR_NONE;
#endif

};

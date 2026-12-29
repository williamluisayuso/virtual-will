#pragma once
// Private to src/net: which frames may pass between the guest and the network.
//
// Everything is refused unless it is known to be fine:
//   - ARP, and IPv4 to public internet addresses
//   - DHCP, name lookups and ping at the virtual gateway and name server
//   - answers from forwarded ports; those connections come from the gateway address
// This PC, its local network and all other special address ranges are refused.
// IPv6 is not offered to the guest at all.
#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

namespace vw::net {

// IPv4 addresses in host byte order.
constexpr uint32_t ip(unsigned a, unsigned b, unsigned c, unsigned d) {
    return a << 24 | b << 16 | c << 8 | d;
}
inline constexpr uint32_t kNetwork = ip(10, 0, 2, 0), kNetmask = ip(255, 255, 255, 0);
inline constexpr uint32_t kGateway = ip(10, 0, 2, 2), kNameServer = ip(10, 0, 2, 3);
inline constexpr uint32_t kGuest = ip(10, 0, 2, 15);

struct Range { uint32_t address; unsigned prefix; };

class Firewall {
public:
    enum class Verdict { Allow, Drop, Reject };   // Reject: tell the guest it is refused

    // The addresses and subnets this PC is on, public ones included.
    void set_local(std::vector<Range> local) { local_ = std::move(local); }

    // Guest TCP ports that programs on this PC may connect to.
    void set_forwarded(std::vector<uint16_t> ports) { forwarded_ = std::move(ports); }

    Verdict from_guest(const uint8_t* frame, size_t len) const;
    bool to_guest(const uint8_t* frame, size_t len) const;

    bool is_internet(uint32_t address) const;

private:
    std::vector<Range> local_;
    std::vector<uint16_t> forwarded_;
};

// ICMP "administratively prohibited" answer to a rejected frame, so programs in
// the guest fail at once instead of waiting for a timeout.
std::vector<uint8_t> make_rejection(const uint8_t* frame, size_t len);

}  // namespace vw::net

#include "firewall.h"

#include <algorithm>
#include <cstring>

namespace vw::net {
namespace {

constexpr size_t kEthernet = 14, kMinIp = 20;
constexpr uint8_t kIcmp = 1, kTcp = 6, kUdp = 17;
constexpr uint8_t kSyn = 0x02, kAck = 0x10;

uint16_t be16(const uint8_t* p) { return uint16_t(p[0] << 8 | p[1]); }
uint32_t be32(const uint8_t* p) { return uint32_t(be16(p)) << 16 | be16(p + 2); }
void put16(uint8_t* p, uint16_t v) { p[0] = uint8_t(v >> 8); p[1] = uint8_t(v); }
void put32(uint8_t* p, uint32_t v) { put16(p, uint16_t(v >> 16)); put16(p + 2, uint16_t(v)); }

bool inside(uint32_t a, Range r) {
    return r.prefix == 0 || (a ^ r.address) >> (32 - r.prefix) == 0;
}

// Everything IANA lists as not globally reachable, and multicast.
constexpr Range kSpecial[] = {
    {ip(0, 0, 0, 0), 8},       {ip(10, 0, 0, 0), 8},     {ip(100, 64, 0, 0), 10},
    {ip(127, 0, 0, 0), 8},     {ip(169, 254, 0, 0), 16}, {ip(172, 16, 0, 0), 12},
    {ip(192, 0, 0, 0), 24},    {ip(192, 0, 2, 0), 24},   {ip(192, 88, 99, 0), 24},
    {ip(192, 168, 0, 0), 16},  {ip(198, 18, 0, 0), 15},  {ip(198, 51, 100, 0), 24},
    {ip(203, 0, 113, 0), 24},  {ip(224, 0, 0, 0), 4},    {ip(240, 0, 0, 0), 4},
};

struct Packet {
    uint32_t source, destination;
    uint8_t protocol;
    bool first;                  // not a later fragment
    size_t header;               // IP header length
    std::optional<uint16_t> port;   // destination port, if this packet shows it
    // Source port of a whole TCP packet that does not ask for a new connection.
    std::optional<uint16_t> answer_from;
};

std::optional<Packet> parse_ipv4(const uint8_t* f, size_t len) {
    if (len < kEthernet + kMinIp || be16(f + 12) != 0x0800) return std::nullopt;
    const uint8_t* p = f + kEthernet;
    const size_t room = len - kEthernet, header = size_t(p[0] & 15) * 4, total = be16(p + 2);
    if (p[0] >> 4 != 4 || header < kMinIp || header > total || total > room) return std::nullopt;
    Packet k{be32(p + 12), be32(p + 16), p[9], (be16(p + 6) & 0x1FFF) == 0, header, {}, {}};
    if (k.first && (k.protocol == kTcp || k.protocol == kUdp) && total >= header + 4)
        k.port = be16(p + header + 2);
    const bool whole = (be16(p + 6) & 0x3FFF) == 0;
    if (whole && k.protocol == kTcp && total >= header + 20) {
        const uint8_t flags = p[header + 13];
        if (!(flags & kSyn) || (flags & kAck)) k.answer_from = be16(p + header);
    }
    return k;
}

uint16_t checksum(const uint8_t* p, size_t len) {
    uint32_t sum = 0;
    for (size_t i = 0; i + 1 < len; i += 2) sum += be16(p + i);
    if (len & 1) sum += uint32_t(p[len - 1]) << 8;
    while (sum >> 16) sum = (sum & 0xFFFF) + (sum >> 16);
    return uint16_t(~sum);
}

}  // namespace

bool Firewall::is_internet(uint32_t a) const {
    auto hit = [a](Range r) { return inside(a, r); };
    return std::none_of(std::begin(kSpecial), std::end(kSpecial), hit) &&
           std::none_of(local_.begin(), local_.end(), hit);
}

Firewall::Verdict Firewall::from_guest(const uint8_t* f, size_t len) const {
    if (len < kEthernet) return Verdict::Drop;
    if (be16(f + 12) == 0x0806) return Verdict::Allow;   // ARP never leaves this process
    const auto p = parse_ipv4(f, len);
    if (!p) return Verdict::Drop;
    const bool dhcp = p->protocol == kUdp && p->port == 67;
    if (p->destination == 0xFFFFFFFF) return dhcp ? Verdict::Allow : Verdict::Drop;
    // A later fragment shows no port, so the virtual hosts do not accept any.
    if (p->destination == kGateway && (dhcp || (p->protocol == kIcmp && p->first))) return Verdict::Allow;
    if (p->destination == kNameServer && p->port == 53) return Verdict::Allow;
    // Only the address we gave out may talk to anyone else.
    if (p->source != kGuest) return Verdict::Drop;
    // libslirp also ignores answers that belong to no connection.
    if (p->destination == kGateway && p->answer_from &&
        std::find(forwarded_.begin(), forwarded_.end(), *p->answer_from) != forwarded_.end())
        return Verdict::Allow;
    const bool known = p->protocol == kTcp || p->protocol == kUdp || p->protocol == kIcmp;
    if (known && is_internet(p->destination)) return Verdict::Allow;
    return p->first && p->protocol != kIcmp && p->destination >> 28 < 14 ? Verdict::Reject
                                                                         : Verdict::Drop;
}

// The other direction matters for UDP: while the guest has a port open, any
// machine that can reach this PC could send to it.
bool Firewall::to_guest(const uint8_t* f, size_t len) const {
    if (len < kEthernet) return false;
    if (be16(f + 12) == 0x0806) return true;
    const auto p = parse_ipv4(f, len);
    return p && (p->source == kGateway || p->source == kNameServer || is_internet(p->source));
}

std::vector<uint8_t> make_rejection(const uint8_t* f, size_t len) {
    const auto k = parse_ipv4(f, len);
    if (!k) return {};
    const uint8_t* p = f + kEthernet;
    const size_t quoted = std::min<size_t>(k->header + 8, be16(p + 2));
    std::vector<uint8_t> r(kEthernet + kMinIp + 8 + quoted);
    std::memcpy(&r[0], f + 6, 6);        // back to the sender...
    std::memcpy(&r[6], f, 6);            // ...from the address it wrote to
    put16(&r[12], 0x0800);
    uint8_t* q = &r[kEthernet];
    q[0] = 0x45;
    put16(q + 2, uint16_t(r.size() - kEthernet));
    q[8] = 64;
    q[9] = kIcmp;
    put32(q + 12, kGateway);
    put32(q + 16, k->source);
    put16(q + 10, checksum(q, kMinIp));
    uint8_t* icmp = q + kMinIp;
    icmp[0] = 3;                         // destination unreachable
    icmp[1] = 13;                        // communication administratively prohibited
    std::memcpy(icmp + 8, p, quoted);
    put16(icmp + 2, checksum(icmp, 8 + quoted));
    return r;
}

}  // namespace vw::net

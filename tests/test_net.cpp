// Unit tests for src/net. Nothing here sends anything to the internet: frames for
// the real libslirp only go to its own virtual gateway.
#include <winsock2.h>
#include <windows.h>

#include <atomic>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <random>
#include <vector>
#include "../src/net/firewall.h"
#include "check.h"
#include "vw/net.h"

using namespace vw;
using net::Firewall;
using net::ip;
using Bytes = std::vector<uint8_t>;
using V = Firewall::Verdict;

namespace {

constexpr uint8_t kIcmp = 1, kTcp = 6, kUdp = 17;

void put16(uint8_t* p, unsigned v) { p[0] = uint8_t(v >> 8); p[1] = uint8_t(v); }
void put32(uint8_t* p, uint32_t v) { put16(p, v >> 16); put16(p + 2, v & 0xFFFF); }
uint32_t get32(const uint8_t* p) { return uint32_t(p[0]) << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
unsigned sum16(const uint8_t* p, size_t n, unsigned s = 0) {
    for (size_t i = 0; i < n; ++i) s += i & 1 ? p[i] : unsigned(p[i]) << 8;
    while (s >> 16) s = (s & 0xFFFF) + (s >> 16);
    return s;
}

Bytes packet(uint32_t from, uint32_t to, uint8_t protocol, unsigned port, Bytes payload = Bytes(20), unsigned fragment = 0) {
    Bytes f(14 + 20 + 4 + payload.size());
    static constexpr uint8_t kMacs[12] = {0x52, 0x55, 10, 0, 2, 2, 0x52, 0x54, 0, 0x56, 0x57, 1};
    std::memcpy(&f[0], kMacs, 12);
    put16(&f[12], 0x0800);
    uint8_t* p = &f[14];
    p[0] = 0x45;
    put16(p + 2, unsigned(f.size() - 14));
    put16(p + 6, fragment);
    p[8] = 64;
    p[9] = protocol;
    put32(p + 12, from);
    put32(p + 16, to);
    put16(p + 10, 0xFFFF ^ sum16(p, 20));
    put16(p + 20, 40000);
    put16(p + 22, port);
    if (!payload.empty()) std::memcpy(p + 24, payload.data(), payload.size());
    return f;
}
V out(const Firewall& w, const Bytes& f) { return w.from_guest(f.data(), f.size()); }

void addresses() {
    Firewall w;
    w.set_local({{ip(81, 2, 69, 142), 24}, {ip(93, 184, 216, 34), 32}});
    // First and last address of every special range, and their neighbours outside it.
    const struct { uint32_t first, last; } ranges[] = {
        {ip(0, 0, 0, 0), ip(0, 255, 255, 255)}, {ip(10, 0, 0, 0), ip(10, 255, 255, 255)},
        {ip(100, 64, 0, 0), ip(100, 127, 255, 255)}, {ip(127, 0, 0, 0), ip(127, 255, 255, 255)},
        {ip(169, 254, 0, 0), ip(169, 254, 255, 255)}, {ip(172, 16, 0, 0), ip(172, 31, 255, 255)},
        {ip(192, 0, 0, 0), ip(192, 0, 0, 255)}, {ip(192, 168, 0, 0), ip(192, 168, 255, 255)},
        {ip(198, 18, 0, 0), ip(198, 19, 255, 255)}, {ip(224, 0, 0, 0), ip(255, 255, 255, 255)},
        {ip(81, 2, 69, 0), ip(81, 2, 69, 255)}, {ip(93, 184, 216, 34), ip(93, 184, 216, 34)},
    };
    for (auto r : ranges) {
        CHECK(!w.is_internet(r.first) && !w.is_internet(r.last) && !w.is_internet(r.first + (r.last - r.first) / 2));
        if (r.first) CHECK(w.is_internet(r.first - 1));
        if (r.last != 0xFFFFFFFF) CHECK(w.is_internet(r.last + 1));
    }
    CHECK(w.is_internet(ip(1, 1, 1, 1)) && w.is_internet(ip(8, 8, 8, 8)) && w.is_internet(ip(151, 101, 2, 132)));
}

void outgoing() {
    Firewall w;
    w.set_local({{ip(81, 2, 69, 142), 24}});
    const uint32_t me = net::kGuest, web = ip(151, 101, 2, 132);
    for (uint8_t proto : {kTcp, kUdp, kIcmp}) {
        CHECK(out(w, packet(me, web, proto, 443)) == V::Allow);
        for (uint32_t bad : {ip(192, 168, 1, 1), ip(10, 0, 0, 1), ip(127, 0, 0, 1), ip(172, 20, 0, 5),
                             ip(169, 254, 169, 254), ip(81, 2, 69, 1), ip(10, 0, 2, 99)})
            CHECK(out(w, packet(me, bad, proto, 80)) == (proto == kIcmp ? V::Drop : V::Reject));
        CHECK(out(w, packet(me, ip(224, 0, 0, 251), proto, 5353)) == V::Drop);
        CHECK(out(w, packet(ip(10, 0, 2, 16), web, proto, 443)) == V::Drop);   // forged sender
        CHECK(out(w, packet(ip(8, 8, 8, 8), web, proto, 443)) == V::Drop);
    }
    CHECK(out(w, packet(me, web, 47, 0)) == V::Reject);                        // GRE and others
    // The virtual hosts offer DHCP, names and ping only.
    CHECK(out(w, packet(0, 0xFFFFFFFF, kUdp, 67)) == V::Allow);
    CHECK(out(w, packet(0, 0xFFFFFFFF, kUdp, 137)) == V::Drop);
    CHECK(out(w, packet(me, net::kGateway, kUdp, 67)) == V::Allow);
    CHECK(out(w, packet(me, net::kGateway, kIcmp, 0)) == V::Allow);
    for (unsigned port : {22u, 53u, 69u, 80u, 445u, 3389u}) {
        CHECK(out(w, packet(me, net::kGateway, kTcp, port)) == V::Reject);
        CHECK(out(w, packet(me, net::kGateway, kUdp, port)) == V::Reject);
    }
    CHECK(out(w, packet(me, net::kNameServer, kUdp, 53)) == V::Allow);
    CHECK(out(w, packet(me, net::kNameServer, kTcp, 53)) == V::Allow);
    CHECK(out(w, packet(me, net::kNameServer, kTcp, 80)) == V::Reject);
    // A later fragment must not slip through by looking like it has a good port.
    CHECK(out(w, packet(me, net::kNameServer, kUdp, 53, Bytes(20), 1)) == V::Drop);
    CHECK(out(w, packet(me, net::kGateway, kUdp, 67, Bytes(20), 1)) == V::Drop);
    CHECK(out(w, packet(me, ip(192, 168, 1, 1), kUdp, 53, Bytes(20), 1)) == V::Drop);
    // Other protocols and malformed packets.
    Bytes f = packet(me, web, kTcp, 443);
    for (unsigned type : {0x86DDu, 0x8100u, 0x88F8u, 0u}) {
        put16(&f[12], type);
        CHECK(out(w, f) == V::Drop);
    }
    put16(&f[12], 0x0806);
    CHECK(out(w, f) == V::Allow);
    const Bytes good = packet(me, web, kTcp, 443);
    for (size_t n = 0; n < 34; ++n) CHECK(w.from_guest(good.data(), n) == V::Drop);
    for (uint8_t first : {0x44, 0x4F, 0x65, 0x05}) {   // header length or version wrong
        f = packet(me, web, kTcp, 443, Bytes(4));
        f[14] = first;
        CHECK(out(w, f) == V::Drop);
    }
    f = good;
    put16(&f[16], 1400);                               // longer than the frame
    CHECK(out(w, f) == V::Drop);
    f = good;
    put16(&f[16], 19);
    CHECK(out(w, f) == V::Drop);
}

void incoming() {
    Firewall w;
    w.set_local({{ip(81, 2, 69, 142), 24}});
    auto in = [&](uint32_t from) {
        Bytes f = packet(from, net::kGuest, kUdp, 40000);
        return w.to_guest(f.data(), f.size());
    };
    CHECK(in(ip(1, 1, 1, 1)) && in(net::kGateway) && in(net::kNameServer));
    CHECK(!in(ip(192, 168, 1, 20)) && !in(ip(127, 0, 0, 1)) && !in(ip(81, 2, 69, 7)) && !in(ip(10, 0, 2, 9)));
}

void rejection() {
    const Bytes bad = packet(net::kGuest, ip(192, 168, 1, 1), kTcp, 80);
    const Bytes r = net::make_rejection(bad.data(), bad.size());
    CHECK(r.size() == 14 + 20 + 8 + 28);
    CHECK(!std::memcmp(&r[0], &bad[6], 6) && !std::memcmp(&r[6], &bad[0], 6));
    CHECK(sum16(&r[14], 20) == 0xFFFF && sum16(&r[34], r.size() - 34) == 0xFFFF);
    CHECK(r[34] == 3 && r[35] == 13 && get32(&r[30]) == net::kGuest && get32(&r[26]) == net::kGateway);
    CHECK(!std::memcmp(&r[42], &bad[14], 28));
    CHECK(net::make_rejection(bad.data(), 30).empty());
}

struct Inbox {
    std::mutex m;
    std::condition_variable cv;
    std::vector<Bytes> frames;
    void add(const uint8_t* f, size_t n) {
        std::lock_guard l(m);
        frames.emplace_back(f, f + n);
        cv.notify_all();
    }
    template <class P> bool wait(P match, int ms = 3000) {
        std::unique_lock l(m);
        return cv.wait_for(l, std::chrono::milliseconds(ms), [&] {
            for (auto& f : frames) if (match(f)) return true;
            return false;
        });
    }
    void clear() { std::lock_guard l(m); frames.clear(); }
};

Bytes dhcp_discover() {
    Bytes b(300);
    b[0] = 1; b[1] = 1; b[2] = 6;
    put32(&b[4], 0x12345678);
    static constexpr uint8_t kMac[6] = {0x52, 0x54, 0, 0x56, 0x57, 1};
    std::memcpy(&b[28], kMac, 6);
    put32(&b[236], 0x63825363);
    b[240] = 53; b[241] = 1; b[242] = 1; b[243] = 255;
    Bytes udp(4 + b.size());                           // UDP length and checksum (none)
    put16(&udp[0], unsigned(8 + b.size()));
    std::memcpy(&udp[4], b.data(), b.size());
    Bytes f = packet(0, 0xFFFFFFFF, kUdp, 67, udp);
    put16(&f[34], 68);
    std::memset(&f[0], 0xFF, 6);
    return f;
}
bool is_offer(const Bytes& f) {
    return f.size() > 14 + 28 + 240 && f[23] == kUdp && get32(&f[14 + 28 + 16]) == net::kGuest;
}

// A server on this PC, to prove the guest cannot reach it.
struct Listener {
    SOCKET s = socket(AF_INET, SOCK_STREAM, 0);
    unsigned port = 0;
    Listener() {
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        int n = sizeof a;
        CHECK(bind(s, reinterpret_cast<sockaddr*>(&a), n) == 0 && listen(s, 4) == 0);
        getsockname(s, reinterpret_cast<sockaddr*>(&a), &n);
        port = ntohs(a.sin_port);
    }
    ~Listener() { closesocket(s); }
    bool contacted(int ms) {
        fd_set r;
        FD_ZERO(&r);
        FD_SET(s, &r);
        timeval t{0, ms * 1000};
        return select(0, &r, nullptr, nullptr, &t) > 0;
    }
};

void user_net() {
    auto n = UserNet::create();
    Inbox in;
    const Bytes ask = dhcp_discover();
    n->transmit(ask.data(), ask.size());               // before start: ignored
    n->stop();
    for (int round = 0; round < 3; ++round) {          // can be started again
        n->start([&](const uint8_t* f, size_t len) { in.add(f, len); });
        n->transmit(ask.data(), ask.size());
        CHECK(in.wait(is_offer));
        in.clear();
        Listener here;
        for (uint32_t target : {net::kGateway, ip(127, 0, 0, 1)}) {
            Bytes tcp(16);
            tcp[8] = 0x50; tcp[9] = 2;                 // SYN
            put16(&tcp[10], 8192);
            const Bytes syn = packet(net::kGuest, target, kTcp, here.port, tcp);
            n->transmit(syn.data(), syn.size());
        }
        CHECK(in.wait([](const Bytes& f) { return f.size() > 35 && f[23] == kIcmp && f[34] == 3 && f[35] == 13; }));
        CHECK(!here.contacted(200));
        n->stop();
        n->stop();
        in.clear();
    }
    CHECK(in.frames.empty());
}

void user_net_fuzz() {
    auto n = UserNet::create();
    Inbox in;
    n->start([&](const uint8_t* f, size_t len) { in.add(f, len); });
    std::mt19937 rng(77);
    const Bytes ask = dhcp_discover();
    for (int i = 0; i < 60000; ++i) {
        Bytes f = ask;
        switch (rng() % 4) {
        case 0:                                        // damaged DHCP
            for (int k = 0; k < 6; ++k) f[42 + rng() % (f.size() - 42)] = uint8_t(rng());
            f.resize(42 + rng() % (f.size() - 42));
            break;
        case 1:                                        // damaged ARP
            f.resize(14 + rng() % 40);
            for (auto& b : f) b = uint8_t(rng());
            put16(&f[12], 0x0806);
            break;
        case 2:                                        // odd ping to the gateway, fragments included
            f = packet(net::kGuest, net::kGateway, kIcmp, rng(), Bytes(rng() % 1400), rng() % 2 ? 0x2000 : 0);
            f[34] = uint8_t(rng() % 2 ? 8 : rng());
            break;
        case 3:                                        // damaged IP header, virtual gateway only
            for (int k = 0; k < 3; ++k) f[14 + rng() % 12] = uint8_t(rng());
            break;
        }
        n->transmit(f.data(), f.size());
        if (i % 256 == 0) Sleep(1);
    }
    in.clear();
    bool alive = false;
    for (int i = 0; i < 20 && !alive; ++i) {
        n->transmit(ask.data(), ask.size());
        alive = in.wait([](const Bytes& f) { return f[23] == kUdp; }, 200);
    }
    CHECK(alive);
    n->stop();
}

}  // namespace

int main() {
    addresses();
    outgoing();
    incoming();
    rejection();
    user_net();
    user_net_fuzz();
    return check_summary("net");
}

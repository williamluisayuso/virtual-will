// Unit tests for src/io: 16550A serial port and virtio-blk.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#include "check.h"
#include "vw/bus.h"
#include "vw/io.h"
#include "vw/layout.h"
#include "vw/memory.h"

using namespace vw;
namespace fs = std::filesystem;

namespace {

class FakeIrq : public IrqLines {
public:
    void set_irq(unsigned gsi, bool level) override {
        std::lock_guard lock(m_);
        if (gsi >= 24) { bad_ = true; return; }
        if (level && !level_[gsi]) ++edges_[gsi];
        level_[gsi] = level;
    }
    bool level(unsigned g) { std::lock_guard l(m_); return level_[g]; }
    int edges(unsigned g) { std::lock_guard l(m_); return edges_[g]; }
    // Edges since the previous call.
    int take(unsigned g) { std::lock_guard l(m_); int n = edges_[g] - taken_[g]; taken_[g] = edges_[g]; return n; }
    bool bad() { std::lock_guard l(m_); return bad_; }
private:
    std::mutex m_;
    bool level_[24]{}, bad_ = false;
    int edges_[24]{}, taken_[24]{};
};

class FakeSink : public CharSink {
public:
    void put(const uint8_t* d, size_t n) override {
        std::unique_lock l(m_);
        entered_ = true;
        cv_.notify_all();
        cv_.wait(l, [&] { return !blocked_; });
        s_.append(reinterpret_cast<const char*>(d), n);
        cv_.notify_all();
        if (throws_) throw std::runtime_error("sink");
    }
    bool wait_for(const std::string& want) {
        std::unique_lock l(m_);
        cv_.wait_for(l, std::chrono::seconds(10), [&] { return s_.size() >= want.size(); });
        return s_ == want;
    }
    void block(bool b) { std::lock_guard l(m_); blocked_ = b; entered_ = false; cv_.notify_all(); }
    bool wait_entered() {
        std::unique_lock l(m_);
        return cv_.wait_for(l, std::chrono::seconds(10), [&] { return entered_; });
    }
    void set_throws(bool t) { std::lock_guard l(m_); throws_ = t; }
    std::string text() { std::lock_guard l(m_); return s_; }
private:
    std::mutex m_;
    std::condition_variable cv_;
    std::string s_;
    bool blocked_ = false, entered_ = false, throws_ = false;
};

// ---------------------------------------------------------------- serial

constexpr unsigned kCom = layout::kGsiCom1;

struct SerialRig {
    FakeIrq irq;
    FakeSink sink;
    Bus bus;
    std::unique_ptr<Serial> uart = Serial::create(irq, sink);
    SerialRig() { uart->attach(bus); }
    uint8_t in(unsigned r) { return uint8_t(bus.pio_read(uint16_t(layout::kCom1 + r), 1)); }
    void out(unsigned r, unsigned v) { bus.pio_write(uint16_t(layout::kCom1 + r), 1, v); }
    void rx(const std::string& s) { uart->receive(reinterpret_cast<const uint8_t*>(s.data()), s.size()); }
};

void serial_linux_detection() {   // the steps of autoconfig() in Linux's 8250_port.c
    SerialRig s;
    s.out(1, 0);
    CHECK(s.in(1) == 0);
    s.out(1, 0x0F);
    CHECK((s.in(1) & 0x0F) == 0x0F);
    s.out(1, 0xFF);
    CHECK(s.in(1) == 0x0F);            // no UUE bit, so not an XScale
    s.out(1, 0);
    s.out(4, 0x10 | 0x0A);             // loopback, OUT2 | RTS
    CHECK((s.in(6) & 0xF0) == 0x90);
    s.out(4, 0);
    CHECK((s.in(6) & 0xF0) == 0xB0);
    s.out(3, 0xBF);
    s.out(2, 0);
    s.out(3, 0);
    s.out(2, 1);
    CHECK((s.in(2) >> 6) == 3);        // 16550A
    s.out(3, 0x80);
    CHECK(s.in(2) != 0);               // no EFR
    s.out(3, 0);
    s.out(2, 0x21);
    CHECK((s.in(2) >> 5) == 6);        // no 64-byte FIFO, so not a 16750
    s.out(2, 0);
    CHECK((s.in(2) >> 6) == 0);
}

void serial_registers() {
    SerialRig s;
    s.out(7, 0x5A);
    CHECK(s.in(7) == 0x5A);
    s.out(3, 0x83);
    s.out(0, 0x34);
    s.out(1, 0x12);
    CHECK(s.in(0) == 0x34 && s.in(1) == 0x12);
    CHECK(s.bus.pio_read(layout::kCom1, 2) == 0x1234);
    s.out(3, 0x03);
    CHECK(s.in(1) == 0 && s.in(3) == 0x03);
    CHECK(s.in(5) == 0x60);
    s.out(5, 0xFF);
    s.out(6, 0xFF);
    CHECK(s.in(5) == 0x60);
    s.out(4, 0xFF);
    CHECK(s.in(4) == 0x1F);
    CHECK(s.sink.text().empty());
}

void serial_output() {
    std::string want;
    SerialRig s;
    for (int i = 0; i < 5000; ++i) {
        CHECK(s.in(5) & 0x20);
        s.out(0, 'a' + i % 26);
        want += char('a' + i % 26);
    }
    CHECK(s.sink.wait_for(want));
    // A sink that throws must not end the writer.
    s.sink.set_throws(true);
    s.out(0, 'X');
    CHECK(s.sink.wait_for(want += 'X'));
    s.out(0, 'Y');
    CHECK(s.sink.wait_for(want += 'Y'));
    s.sink.set_throws(false);
    s.out(0, 'Z');
    s.uart.reset();                    // the destructor delivers what is left
    CHECK(s.sink.text() == want + 'Z');
}

void serial_blocked_sink() {
    SerialRig s;
    s.out(4, 0x08);
    s.out(1, 0x02);
    s.sink.block(true);
    std::string want = "!";
    s.out(0, '!');
    CHECK(s.sink.wait_entered());
    size_t n = 0;
    while ((s.in(5) & 0x20) && n < 1000000) {   // send in bursts of a FIFO, as Linux does
        for (int i = 0; i < 16; ++i, ++n) {
            s.out(0, 'a' + n % 26);
            want += char('a' + n % 26);
        }
    }
    CHECK(n >= 65536 && n < 1000000);  // bounded, and the vCPU never blocked
    CHECK(!s.irq.level(kCom));
    CHECK((s.in(2) & 0x0F) == 1);
    s.irq.take(kCom);
    s.sink.block(false);
    CHECK(s.sink.wait_for(want));      // nothing sent under THRE was lost
    CHECK(s.irq.take(kCom) == 1);      // THRE came back and interrupted
    CHECK((s.in(2) & 0x0F) == 2);
}

void serial_thre_interrupt() {
    SerialRig s;
    s.out(4, 0x08);
    s.out(1, 0x02);
    CHECK(s.irq.level(kCom) && s.irq.take(kCom) == 1);
    CHECK(s.in(2) == 0x02);            // reports and clears
    CHECK(!s.irq.level(kCom));
    CHECK(s.in(2) == 0x01);
    s.out(0, 'x');
    CHECK(s.irq.level(kCom) && s.irq.take(kCom) == 1);
    s.out(0, 'y');                     // each write makes a new edge
    CHECK(s.irq.level(kCom) && s.irq.take(kCom) == 1);
    CHECK(s.in(2) == 0x02 && s.in(2) == 0x01);
    s.out(1, 0x02);                    // no transition, no new interrupt
    CHECK(s.in(2) == 0x01);
    s.out(1, 0);
    s.out(1, 0x02);                    // Linux's THRE bug test needs this one
    CHECK(s.irq.take(kCom) == 1);
    CHECK(s.in(2) == 0x02);
    s.out(0, 'z');
    s.out(1, 0);
    CHECK(!s.irq.level(kCom) && s.in(2) == 0x01);
}

void serial_receive() {
    SerialRig s;
    s.out(2, 0x81);                    // FIFO on, trigger 8
    s.out(4, 0x08);
    s.out(1, 0x01);
    s.rx("abc");
    CHECK(s.irq.take(kCom) == 1);
    CHECK(s.in(2) == 0xCC);            // below trigger: character timeout
    CHECK(s.in(2) == 0xCC);            // not cleared by reading IIR
    s.rx("defgh");
    CHECK(s.in(2) == 0xC4);
    CHECK(s.in(5) == 0x61);
    CHECK(s.in(0) == 'a');
    CHECK(s.irq.level(kCom) && s.irq.take(kCom) == 1);   // more data: fresh edge
    std::string got;
    while (s.in(5) & 1) got += char(s.in(0));
    CHECK(got == "bcdefgh");
    CHECK(!s.irq.level(kCom) && s.in(2) == 0xC1 && s.in(5) == 0x60);

    // More than the FIFO holds waits in the host queue.
    std::string big;
    for (int i = 0; i < 1000; ++i) big += char('A' + i % 50);
    s.rx(big);
    got.clear();
    while (s.in(5) & 1) got += char(s.in(0));
    CHECK(got == big);

    // One byte per interrupt, without looping, must still drain everything.
    for (unsigned fcr : {0x00u, 0x01u, 0xC1u}) {
        s.out(2, fcr);
        s.irq.take(kCom);
        s.rx(big);
        got.clear();
        while (s.irq.take(kCom) > 0) got += char(s.in(0));
        CHECK(got == big);
    }

    // FIFO clear drops what the FIFO holds, not what is still on the line.
    s.out(2, 0x01);
    s.rx("0123456789abcdefREST");
    s.irq.take(kCom);
    s.out(2, 0x03);
    CHECK(s.irq.take(kCom) == 1);
    got.clear();
    while (s.in(5) & 1) got += char(s.in(0));
    CHECK(got == "REST");
}

void serial_priority_and_overrun() {
    SerialRig s;
    s.out(2, 0x01);
    s.out(4, 0x08);
    s.out(1, 0x0F);
    // Host queue bound: 64 KiB plus the FIFO, newest dropped, overrun reported.
    std::string flood(100000, 'q');
    flood[0] = 'F';
    s.rx(flood);
    s.out(4, 0x18);                    // loopback on and off: modem deltas
    s.out(4, 0x08);
    CHECK((s.in(2) & 0x0F) == 0x06);   // line status first
    CHECK(s.in(5) & 0x02);
    CHECK(!(s.in(5) & 0x02));
    CHECK((s.in(2) & 0x0F) == 0x04);   // then data
    size_t n = 0;
    CHECK(s.in(0) == 'F');
    for (++n; s.in(5) & 1; ++n) s.in(0);
    CHECK(n == 65536 + 16);
    CHECK((s.in(2) & 0x0F) == 0x02);   // then THRE
    CHECK((s.in(2) & 0x0F) == 0x00);   // then modem status
    CHECK((s.in(6) & 0x0F) != 0);
    CHECK((s.in(6) & 0x0F) == 0);
    CHECK((s.in(2) & 0x0F) == 0x01);
    CHECK(!s.irq.level(kCom));
}

void serial_loopback_and_out2() {
    SerialRig s;
    s.out(2, 0x01);
    s.out(1, 0x01);
    s.rx("k");
    CHECK(!s.irq.level(kCom));         // OUT2 off: line disconnected
    CHECK((s.in(2) & 0x0F) == 0x04);   // but the cause is visible to polling
    s.out(4, 0x08);
    CHECK(s.irq.level(kCom));
    CHECK(s.in(0) == 'k');

    s.out(4, 0x18);
    s.in(6);
    s.rx("host");                      // held back during loopback
    CHECK(!(s.in(5) & 1));
    for (int i = 0; i < 17; ++i) s.out(0, '0' + i);
    CHECK(!s.irq.level(kCom));
    CHECK((s.in(5) & 0x03) == 0x03);   // the 17th overran
    for (int i = 0; i < 16; ++i) CHECK(s.in(0) == '0' + i);
    s.out(4, 0x1C);                    // OUT1 -> RI rising: no TERI
    CHECK(s.in(6) == 0xC0);
    s.out(4, 0x1B);                    // RI falls, CTS and DSR rise
    CHECK(s.in(6) == (0xB0 | 0x07));
    s.out(4, 0x08);
    std::string got;
    while (s.in(5) & 1) got += char(s.in(0));
    CHECK(got == "host");
    s.uart.reset();
    CHECK(s.sink.text().empty());      // loopback output stays inside
}

void serial_threads() {
    SerialRig s;
    s.out(2, 0x81);
    s.out(4, 0x08);
    s.out(1, 0x03);
    constexpr int kThreads = 4, kEach = 10000;
    std::vector<std::thread> ts;
    for (int t = 0; t < kThreads; ++t)
        ts.emplace_back([&, t] {
            for (int i = 0; i < kEach; ++i) {   // 40000 bytes in all fit the queue
                uint8_t b = uint8_t(t << 6 | (i & 63));
                s.uart->receive(&b, 1);
            }
        });
    // Interrupt-driven guest: reads only after an edge, so a lost edge hangs it.
    int count[kThreads]{}, total = 0;
    bool ordered = true;
    std::string sent;
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (total < kThreads * kEach && std::chrono::steady_clock::now() < deadline) {
        if (!s.irq.take(kCom)) {
            std::this_thread::yield();
            continue;
        }
        while (!(s.in(2) & 1)) {
            while (s.in(5) & 1) {
                uint8_t b = s.in(0);
                ordered &= (b & 63) == (count[b >> 6]++ & 63);
                ++total;
            }
            if (sent.size() < 20000) {
                s.out(0, 'o');
                sent += 'o';
            }
        }
    }
    for (auto& t : ts) t.join();
    CHECK(total == kThreads * kEach);
    CHECK(ordered);
    CHECK(s.sink.wait_for(sent));
}

void serial_fuzz() {
    std::mt19937 rng(1234);
    SerialRig s;
    std::atomic<bool> stop{false};
    std::thread t([&] {
        uint8_t buf[300]{};
        while (!stop) {
            s.uart->receive(buf, sizeof buf);
            std::this_thread::yield();
        }
    });
    for (int i = 0; i < 200000; ++i) {
        unsigned r = rng() % 8, size = 1u << (rng() % 3);
        if (rng() % 2) s.bus.pio_read(uint16_t(layout::kCom1 + r), size);
        else s.bus.pio_write(uint16_t(layout::kCom1 + r), size, rng());
    }
    stop = true;
    t.join();
    // Still a working UART afterwards.
    s.out(3, 0x03);
    s.out(4, 0x08);
    s.out(1, 0);
    s.out(2, 0x03);
    while (s.in(5) & 1) s.in(0);
    s.rx("z");
    CHECK(s.in(0) == 'z');
    CHECK(!s.irq.bad());
}

// ---------------------------------------------------------------- virtio

constexpr unsigned kVio = layout::kGsiVirtio;
constexpr uint64_t kRam = 16ull << 20;
constexpr uint64_t kSectors = 256;

struct TempImage {
    fs::path path;
    std::string utf8;
    std::vector<uint8_t> content;
    explicit TempImage(const std::u8string& name, size_t size = kSectors * 512) {
        fs::create_directories("build/tmp");
        path = fs::path(u8"build/tmp") / name;
        auto u = path.u8string();
        utf8.assign(u.begin(), u.end());
        std::mt19937 rng(7);
        content.resize(size);
        for (auto& b : content) b = uint8_t(rng());
        std::ofstream(path, std::ios::binary).write(reinterpret_cast<char*>(content.data()), std::streamsize(size));
    }
    ~TempImage() {
        std::error_code e;
        fs::remove(path, e);
        if (e) std::printf("could not delete a temporary image\n");
    }
    std::vector<uint8_t> on_disk() const {
        std::ifstream f(path, std::ios::binary);
        return {std::istreambuf_iterator<char>(f), {}};
    }
};

struct D { uint64_t addr; uint32_t len; uint16_t flags, next; };
constexpr uint16_t NEXT = 1, WRITE = 2, INDIRECT = 4;

struct Rig {   // device plus a minimal driver
    static constexpr uint64_t kDesc = 0x10000, kAvail = 0x12000, kUsed = 0x13000,
                              kHdr = 0x14000, kStat = 0x15000, kBuf = 0x100000;
    GuestMemory mem{kRam};
    FakeIrq irq;
    Bus bus;
    std::unique_ptr<VirtioBlk> dev;
    uint32_t num = 256;
    uint16_t avail_idx = 0;

    explicit Rig(const TempImage& img, bool ro = false) {
        dev = VirtioBlk::create(mem, irq, img.utf8, ro);
        dev->attach(bus);
    }
    uint32_t rd(uint64_t o) { return uint32_t(bus.mmio_read(layout::kVirtioBlkBase + o, 4)); }
    void wr(uint64_t o, uint32_t v) { bus.mmio_write(layout::kVirtioBlkBase + o, 4, v); }
    uint64_t offered() {
        wr(0x14, 0);
        uint64_t f = rd(0x10);
        wr(0x14, 1);
        return f | uint64_t(rd(0x10)) << 32;
    }
    bool negotiate(uint64_t f) {
        wr(0x70, 0);
        wr(0x70, 1);
        wr(0x70, 3);
        wr(0x24, 0);
        wr(0x20, uint32_t(f));
        wr(0x24, 1);
        wr(0x20, uint32_t(f >> 32));
        wr(0x70, 11);
        return rd(0x70) & 8;
    }
    void set_queue(uint32_t n, uint64_t d, uint64_t a, uint64_t u) {
        wr(0x30, 0);
        wr(0x38, n);
        wr(0x80, uint32_t(d)); wr(0x84, uint32_t(d >> 32));
        wr(0x90, uint32_t(a)); wr(0x94, uint32_t(a >> 32));
        wr(0xA0, uint32_t(u)); wr(0xA4, uint32_t(u >> 32));
        wr(0x44, 1);
    }
    void init(uint32_t n = 256) {
        num = n;
        avail_idx = 0;
        std::memset(mem.translate(kDesc, 0x8000), 0, 0x8000);
        CHECK(negotiate(1ull << 32));
        set_queue(n, kDesc, kAvail, kUsed);
        CHECK(rd(0x44) == 1);
        wr(0x70, 15);
        CHECK(rd(0x70) == 15);
        irq.take(kVio);
    }
    void desc(unsigned i, uint64_t addr, uint32_t len, unsigned flags = 0, unsigned next = 0) {
        mem.store(kDesc + 16 * i, D{addr, len, uint16_t(flags), uint16_t(next)});
    }
    void header(uint32_t type, uint64_t sector, uint64_t at = kHdr) {
        mem.store(at, type);
        mem.store(at + 4, uint32_t(0));
        mem.store(at + 8, sector);
    }
    void push(uint16_t head) {
        mem.store(kAvail + 4 + 2 * (avail_idx % num), head);
        mem.store(kAvail + 2, ++avail_idx);
    }
    void kick() { wr(0x50, 0); }
    uint16_t used_idx() { uint16_t v = 0; mem.load(kUsed + 2, v); return v; }
    uint32_t used_id(unsigned i) { uint32_t v = 0; mem.load(kUsed + 4 + 8 * (i % num), v); return v; }
    uint32_t used_len(unsigned i) { uint32_t v = 0; mem.load(kUsed + 8 + 8 * (i % num), v); return v; }
    uint8_t stat() { uint8_t v = 0; mem.load(kStat, v); return v; }
    void clear_stat() { mem.store(kStat, uint8_t(0xEE)); }
    void ack() { wr(0x64, rd(0x60)); }
    bool broken() { return rd(0x70) & 0x40; }

    // Header, one data buffer, status. Returns the status byte, 0xEE if untouched.
    uint8_t request(uint32_t type, uint64_t sector, uint32_t len, bool device_writes, uint64_t buf = kBuf) {
        header(type, sector);
        clear_stat();
        desc(0, kHdr, 16, NEXT, 1);
        desc(1, buf, len, NEXT | (device_writes ? WRITE : 0), 2);
        desc(2, kStat, 1, WRITE);
        push(0);
        kick();
        return stat();
    }
};

void virtio_identity() {
    TempImage img(u8"vw_io_id.img");
    CHECK(Rig(img, true).offered() & (1u << 5));        // RO, closed again before the next open
    Rig r(img);
    CHECK(r.rd(0) == 0x74726976 && r.rd(4) == 2 && r.rd(8) == 2);
    CHECK(r.offered() == ((1ull << 32) | (1u << 9) | (1u << 6) | (1u << 2) | (1u << 1)));
    r.wr(0x14, 2);
    CHECK(r.rd(0x10) == 0);
    r.wr(0x30, 0);
    CHECK(r.rd(0x34) == 256);
    r.wr(0x30, 1);
    CHECK(r.rd(0x34) == 0 && r.rd(0x44) == 0);
    CHECK(r.bus.mmio_read(layout::kVirtioBlkBase + 0x100, 8) == kSectors);
    CHECK(r.rd(0x100) == kSectors && r.rd(0x104) == 0);
    CHECK(r.rd(0x10C) == 126 && r.rd(0x114) == 512);
    CHECK(r.bus.mmio_read(layout::kVirtioBlkBase + 0x101, 1) == (kSectors >> 8));
    CHECK(r.rd(0xFC) == 0);
    CHECK(r.bus.mmio_read(layout::kVirtioBlkBase + 0xFFF, 1) == 0);
    r.wr(0x100, 0xFFFFFFFF);
    CHECK(r.rd(0x100) == kSectors);
    CHECK(r.bus.mmio_read(layout::kVirtioBlkBase + 1, 2) == 0);
}

void virtio_negotiation() {
    TempImage img(u8"vw_io_neg.img");
    Rig r(img);
    CHECK(!r.negotiate(1u << 9));                       // no VERSION_1
    r.wr(0x70, 15);
    CHECK(!(r.rd(0x70) & 4));                           // so no DRIVER_OK either
    CHECK(!r.negotiate((1ull << 32) | (1u << 28)));     // not offered
    CHECK(!r.negotiate((1ull << 32) | (1u << 5)));      // RO not offered here
    CHECK(r.negotiate(r.offered()));
    r.wr(0x24, 1);
    r.wr(0x20, 0);                                      // too late to change
    r.wr(0x70, 15);
    CHECK(r.rd(0x70) == 15);
    r.wr(0x70, 1);                                      // bits cannot be cleared...
    CHECK(r.rd(0x70) == 15);
    r.wr(0x70, 0);                                      // ...except by reset
    CHECK(r.rd(0x70) == 0);
    r.init();
    CHECK(r.request(0, 0, 512, true) == 0);
    CHECK(r.irq.level(kVio) && r.rd(0x60) == 1);
    r.wr(0x70, 0);
    CHECK(!r.irq.level(kVio) && r.rd(0x60) == 0 && r.rd(0x44) == 0 && r.rd(0x70) == 0);
    r.init();                                           // usable again after reset
    CHECK(r.request(0, 0, 512, true) == 0 && r.used_idx() == 1);
}

void virtio_round_trip() {
    TempImage img(u8"vw_io_r\u00fc\u4e16.img");         // non-ASCII path
    {
        Rig r(img);
        r.init(8);
        std::vector<uint8_t> expect = img.content;
        std::mt19937 rng(99);
        for (int i = 0; i < 300; ++i) {                 // wraps an 8-entry ring many times
            uint32_t n = 1 + rng() % 16;
            uint64_t sector = rng() % (kSectors - n + 1);
            uint32_t len = n * 512;
            uint8_t* buf = r.mem.translate(Rig::kBuf, len);
            if (rng() % 2) {
                for (uint32_t k = 0; k < len; ++k) buf[k] = uint8_t(rng());
                std::memcpy(expect.data() + sector * 512, buf, len);
                CHECK(r.request(1, sector, len, false) == 0);
                CHECK(r.used_len(i) == 1);
            } else {
                std::memset(buf, 0, len);
                CHECK(r.request(0, sector, len, true) == 0);
                CHECK(!std::memcmp(buf, expect.data() + sector * 512, len));
                CHECK(r.used_len(i) == len + 1);
            }
            CHECK(r.used_idx() == uint16_t(i + 1) && r.used_id(i) == 0);
        }
        r.header(4, 0);
        r.clear_stat();
        r.desc(0, Rig::kHdr, 16, NEXT, 1);
        r.desc(1, Rig::kStat, 1, WRITE);
        r.push(0);
        r.kick();
        CHECK(r.stat() == 0);
        CHECK(img.on_disk() == expect);                 // visible while still open

        std::memset(r.mem.translate(Rig::kBuf, 64), 0xAA, 64);
        CHECK(r.request(8, 0, 20, true) == 0);
        CHECK(!std::strcmp(reinterpret_cast<char*>(r.mem.translate(Rig::kBuf, 20)), "virtual-will-disk0"));
        CHECK(*r.mem.translate(Rig::kBuf + 20, 1) == 0xAA);
        CHECK(r.request(77, 0, 512, true) == 2);        // unsupported
        CHECK(!r.broken());
        img.content = expect;
    }
    CHECK(img.on_disk() == img.content);
}

void virtio_framing() {   // VERSION_1 lets the driver split things anywhere
    TempImage img(u8"vw_io_frame.img");
    Rig r(img);
    r.init();
    r.header(0, 3);
    r.clear_stat();
    r.desc(5, Rig::kHdr, 7, NEXT, 9);
    r.desc(9, Rig::kHdr + 7, 9, NEXT, 200);
    r.desc(200, Rig::kBuf, 100, NEXT | WRITE, 1);
    r.desc(1, 0, 0, NEXT | WRITE, 2);                   // empty descriptor
    r.desc(2, Rig::kBuf + 0x5000, 412 + 512, NEXT | WRITE, 3);
    r.desc(3, Rig::kStat, 1, WRITE);
    r.push(5);
    r.kick();
    CHECK(r.stat() == 0 && r.used_id(0) == 5 && r.used_len(0) == 1025);
    CHECK(!std::memcmp(r.mem.translate(Rig::kBuf, 100), &img.content[3 * 512], 100));
    CHECK(!std::memcmp(r.mem.translate(Rig::kBuf + 0x5000, 924), &img.content[3 * 512 + 100], 924));

    // Status in the same descriptor as the data.
    r.header(0, 7);
    r.desc(0, Rig::kHdr, 16, NEXT, 1);
    r.desc(1, Rig::kBuf, 513, WRITE);
    *r.mem.translate(Rig::kBuf + 512, 1) = 0xEE;
    r.push(0);
    r.kick();
    CHECK(*r.mem.translate(Rig::kBuf + 512, 1) == 0);
    CHECK(!std::memcmp(r.mem.translate(Rig::kBuf, 512), &img.content[7 * 512], 512));
}

void virtio_interrupts() {
    TempImage img(u8"vw_io_irq.img");
    Rig r(img);
    r.init();
    CHECK(r.request(0, 0, 512, true) == 0);
    CHECK(r.irq.level(kVio) && r.irq.take(kVio) == 1);
    CHECK(r.rd(0x60) == 1);
    r.wr(0x64, 1);
    CHECK(!r.irq.level(kVio) && r.rd(0x60) == 0);

    // Completion between the driver's read and its acknowledgement.
    r.request(0, 0, 512, true);
    CHECK(r.irq.take(kVio) == 1);
    uint32_t seen = r.rd(0x60);
    r.request(0, 1, 512, true);
    r.wr(0x64, seen);
    CHECK(r.irq.level(kVio) && r.irq.take(kVio) == 1);  // fresh edge
    CHECK(r.rd(0x60) == 1);
    r.ack();
    CHECK(!r.irq.level(kVio) && r.irq.take(kVio) == 0);

    // A driver that acknowledges blindly still ends up quiet.
    r.request(0, 0, 512, true);
    r.wr(0x64, 3);
    r.wr(0x64, 3);
    CHECK(!r.irq.level(kVio));
    r.irq.take(kVio);

    r.mem.store(Rig::kAvail, uint16_t(1));              // NO_INTERRUPT
    uint16_t before = r.used_idx();
    CHECK(r.request(0, 0, 512, true) == 0 && r.used_idx() == uint16_t(before + 1));
    CHECK(r.irq.take(kVio) == 0 && r.rd(0x60) == 0);
    r.mem.store(Rig::kAvail, uint16_t(0));

    // Several requests under one notify.
    r.push(0);
    r.push(0);
    r.push(0);
    r.kick();
    CHECK(r.used_idx() == uint16_t(before + 4) && r.irq.take(kVio) == 1);
}

void virtio_read_only() {
    TempImage img(u8"vw_io_ro.img");
    Rig r(img, true);
    r.init();
    CHECK(r.request(1, 0, 512, false) == 1);
    CHECK(r.request(0, 0, 512, true) == 0);
    CHECK(!std::memcmp(r.mem.translate(Rig::kBuf, 512), img.content.data(), 512));
    CHECK(r.request(4, 0, 512, false) == 0);
    CHECK(img.on_disk() == img.content);
}

void virtio_open_errors() {
    FakeIrq irq;
    GuestMemory mem(kRam);
    auto open = [&](const std::string& p, bool ro = false) { return VirtioBlk::create(mem, irq, p, ro); };
    CHECK_THROWS(open("build/tmp/vw_io_does_not_exist.img"));
    CHECK_THROWS(open(""));
    CHECK_THROWS(open("build/tmp"));
    CHECK_THROWS(open("NUL"));
    CHECK_THROWS(open("bad\xFFutf8"));
    TempImage empty(u8"vw_io_empty.img", 0), odd(u8"vw_io_odd.img", 513), ok(u8"vw_io_ok.img", 512);
    CHECK_THROWS(open(empty.utf8));
    CHECK_THROWS(open(odd.utf8));
    CHECK_THROWS(open(ok.utf8 + std::string("\0x", 2)));
    auto a = open(ok.utf8);
    CHECK_THROWS(open(ok.utf8));                        // writes are not shared
    CHECK_THROWS(open(ok.utf8, true));
    a.reset();
    auto b = open(ok.utf8, true);
    auto c = open(ok.utf8, true);                       // readers can share
    CHECK(b && c);
}

void virtio_bad_requests() {   // well-formed chains: an error status, device keeps going
    TempImage img(u8"vw_io_bad.img");
    Rig r(img);
    r.init();
    auto rejects = [&](uint32_t type, uint64_t sector, uint32_t len, bool w, uint64_t buf = Rig::kBuf) {
        uint16_t before = r.used_idx();
        uint8_t s = r.request(type, sector, len, w, buf);
        return s == 1 && r.used_idx() == uint16_t(before + 1) && !r.broken();
    };
    for (uint32_t type : {0u, 1u}) {
        bool w = type == 0;
        CHECK(rejects(type, kSectors, 512, w));
        CHECK(rejects(type, kSectors - 1, 1024, w));
        CHECK(rejects(type, ~0ull, 512, w));
        CHECK(rejects(type, ~0ull / 512 + 1, 512, w));  // sector * 512 wraps to 0
        CHECK(rejects(type, 1ull << 55, 512, w));
        CHECK(rejects(type, 0, 100, w));
        CHECK(rejects(type, 0, 0, w));
        CHECK(rejects(type, 0, 0xFFFFFE00u, w));
        CHECK(rejects(type, 0, 512, !w));               // wrong direction
        CHECK(rejects(type, 0, 512, w, kRam));
        CHECK(rejects(type, 0, 512, w, kRam - 256));
        CHECK(rejects(type, 0, 512, w, ~0ull - 100));
        CHECK(rejects(type, 0, 512, w, 0xD0000000));
    }
    // One bad segment: the good one before it must not reach the disk.
    r.header(1, 0);
    r.clear_stat();
    r.desc(0, Rig::kHdr, 16, NEXT, 1);
    r.desc(1, Rig::kBuf, 512, NEXT, 2);
    r.desc(2, kRam + 4096, 512, NEXT, 3);
    r.desc(3, Rig::kStat, 1, WRITE);
    r.push(0);
    r.kick();
    CHECK(r.stat() == 1);
    // Short header, and a header outside RAM.
    for (D h : {D{Rig::kHdr, 8, NEXT, 1}, D{kRam - 8, 16, NEXT, 1}, D{~0ull - 7, 16, NEXT, 1}}) {
        r.clear_stat();
        r.mem.store(Rig::kDesc, h);
        r.desc(1, Rig::kStat, 1, WRITE);
        r.push(0);
        r.kick();
        CHECK(r.stat() == 1);
    }
    CHECK(rejects(8, 0, 0, true));                      // GET_ID without a buffer
    CHECK(!r.broken());
    CHECK(img.on_disk() == img.content);
    CHECK(r.request(0, 0, 512, true) == 0);
}

void virtio_broken_rings() {   // malformed structure: DEVICE_NEEDS_RESET
    TempImage img(u8"vw_io_ring.img");
    Rig r(img);
    auto breaks = [&](const std::function<void()>& setup, uint32_t n = 256) {
        r.init(n);
        r.header(0, 0);
        r.clear_stat();
        setup();
        r.kick();
        bool ok = r.broken() && r.used_idx() == 0 && (r.rd(0x60) & 2) && r.irq.take(kVio) == 1;
        r.kick();                                       // stays stopped
        return ok && r.used_idx() == 0;
    };
    const uint64_t H = Rig::kHdr, B = Rig::kBuf, S = Rig::kStat;
    CHECK(breaks([&] { r.desc(0, H, 16, NEXT, 0); r.push(0); }));                 // self loop
    CHECK(breaks([&] { r.desc(0, H, 16, NEXT, 1); r.desc(1, B, 512, NEXT | WRITE, 2);
                       r.desc(2, B, 512, NEXT | WRITE, 1); r.push(0); }));        // longer loop
    CHECK(breaks([&] { r.push(256); }));
    CHECK(breaks([&] { r.push(0xFFFF); }));
    CHECK(breaks([&] { r.push(8); }, 8));                                         // beyond a small queue
    CHECK(breaks([&] { r.desc(0, H, 16, NEXT, 256); r.push(0); }));
    CHECK(breaks([&] { r.mem.store(Rig::kAvail + 2, uint16_t(257)); }));          // index too far ahead
    CHECK(breaks([&] { r.mem.store(Rig::kAvail + 2, uint16_t(0xFFFF)); }));
    CHECK(breaks([&] { r.desc(0, H, 16); r.push(0); }));                          // no status buffer
    CHECK(breaks([&] { r.desc(0, H, 16, NEXT, 1); r.desc(1, S, 0, WRITE); r.push(0); }));
    CHECK(breaks([&] { r.desc(0, H, 16, NEXT, 1); r.desc(1, kRam, 1, WRITE); r.push(0); }));
    CHECK(breaks([&] { r.desc(0, H, 16, NEXT, 1); r.desc(1, ~0ull, 5, WRITE); r.push(0); }));
    CHECK(breaks([&] { r.desc(0, S, 1, NEXT | WRITE, 1); r.desc(1, H, 16); r.push(0); }));  // order
    CHECK(breaks([&] { r.desc(0, H, 16, INDIRECT); r.push(0); }));

    // Good requests before the bad one still complete.
    r.init();
    r.header(0, 0);
    r.desc(0, H, 16, NEXT, 1);
    r.desc(1, B, 512, NEXT | WRITE, 2);
    r.desc(2, S, 1, WRITE);
    r.push(0);
    r.push(999);
    r.kick();
    CHECK(r.used_idx() == 1 && r.broken() && r.rd(0x60) == 3);

    // The longest legal chain works.
    r.init(8);
    r.header(0, 0);
    r.clear_stat();
    r.desc(0, H, 16, NEXT, 1);
    for (unsigned i = 1; i < 7; ++i) r.desc(i, B + i * 0x1000, 512, NEXT | WRITE, i + 1);
    r.desc(7, S, 1, WRITE);
    r.push(0);
    r.kick();
    CHECK(r.stat() == 0 && !r.broken());
    CHECK(!std::memcmp(r.mem.translate(B + 0x6000, 512), &img.content[5 * 512], 512));

    // Queue configuration the device must refuse.
    struct Q { uint32_t n; uint64_t d, a, u; };
    const uint64_t Dt = Rig::kDesc, A = Rig::kAvail, U = Rig::kUsed;
    for (Q q : {Q{0, Dt, A, U}, Q{3, Dt, A, U}, Q{512, Dt, A, U}, Q{0x80000000u, Dt, A, U},
                Q{256, Dt + 8, A, U}, Q{256, Dt, A + 1, U}, Q{256, Dt, A, U + 2},
                Q{256, kRam, A, U}, Q{256, kRam - 16, A, U}, Q{256, Dt, kRam - 2, U},
                Q{256, Dt, A, kRam - 4}, Q{256, ~0xFull, A, U}, Q{256, Dt, ~1ull, U},
                Q{256, Dt, A, ~3ull}, Q{256, Dt, A, 1ull << 40}}) {
        r.negotiate(1ull << 32);
        r.set_queue(q.n, q.d, q.a, q.u);
        CHECK(r.rd(0x44) == 0 && r.broken());
        r.irq.take(kVio);
        r.wr(0x70, 15);
        CHECK(r.irq.take(kVio) == 1);                   // reported once DRIVER_OK allows it
        r.kick();
    }

    // Notify too early, or for a queue that does not exist.
    r.wr(0x70, 0);
    r.kick();
    r.wr(0x44, 1);
    CHECK(r.rd(0x44) == 0);
    r.negotiate(1ull << 32);
    r.kick();
    r.wr(0x70, 15);
    r.kick();
    CHECK(r.rd(0x70) == 15);
    r.init();
    r.push(0);
    r.wr(0x50, 1);
    r.wr(0x50, 0xFFFF0000);
    CHECK(r.used_idx() == 0 && !r.broken());
    // A live queue cannot be moved.
    r.wr(0x80, uint32_t(kRam));
    r.wr(0x38, 3);
    r.header(0, 0);
    r.desc(0, H, 16, NEXT, 1);
    r.desc(1, B, 512, NEXT | WRITE, 2);
    r.desc(2, S, 1, WRITE);
    r.kick();
    CHECK(r.used_idx() == 1 && !r.broken());
}

void virtio_self_modifying() {   // reads that land on the rings and descriptors
    TempImage img(u8"vw_io_self.img");
    Rig r(img);
    for (uint64_t target : {Rig::kAvail, Rig::kUsed, Rig::kDesc, Rig::kHdr}) {
        r.init();
        r.header(0, 0);
        r.desc(0, Rig::kHdr, 16, NEXT, 1);
        r.desc(1, target, 4096, NEXT | WRITE, 2);
        r.desc(2, Rig::kStat, 1, WRITE);
        r.push(0);
        r.kick();                                       // must return
        CHECK(r.stat() == 0 && r.used_idx() == 1);
        r.kick();
    }
    CHECK(img.on_disk() == img.content);
}

void virtio_fuzz() {
    std::mt19937_64 rng(0xC0FFEE);
    TempImage rw(u8"vw_io_fuzz.img"), ro(u8"vw_io_fuzz_ro.img");
    int completed = 0, broken = 0;
    for (bool read_only : {false, true}) {
        Rig r(read_only ? ro : rw, read_only);
        auto odd_addr = [&]() -> uint64_t {
            switch (rng() % 8) {
            case 0: return rng();
            case 1: return kRam - rng() % 1024;
            case 2: return ~0ull - rng() % 1024;
            case 3: return Rig::kDesc + rng() % 0x6000;
            default: return Rig::kBuf + rng() % 0x10000;
            }
        };
        auto odd_len = [&]() -> uint32_t {
            switch (rng() % 8) {
            case 0: return uint32_t(rng());
            case 1: return 0;
            case 2: return uint32_t(rng() % 1024);
            default: return uint32_t(512 * (1 + rng() % 8));
            }
        };
        for (int i = 0; i < 15000; ++i) {
            uint32_t n = 1u << (rng() % 9);
            r.num = n;
            r.avail_idx = 0;
            std::memset(r.mem.translate(Rig::kDesc, 0x6000), 0, 0x6000);
            r.negotiate(1ull << 32);
            if (rng() % 16 == 0) r.set_queue(uint32_t(rng() % 600), odd_addr(), odd_addr(), odd_addr());
            else r.set_queue(n, Rig::kDesc, Rig::kAvail, Rig::kUsed);
            r.wr(0x70, 15);
            for (int q = 0; q < 4; ++q) {
                static constexpr uint32_t kTypes[] = {0, 0, 1, 1, 4, 8, 2, 0xFFFFFFFF};
                r.header(kTypes[rng() % 8], rng() % 8 ? rng() % (kSectors + 8) : rng(), Rig::kHdr + 16 * q);
                unsigned head = unsigned(rng() % n), at = head;
                unsigned len = 1 + unsigned(rng() % 6);
                for (unsigned k = 0; k <= len; ++k) {
                    unsigned next = rng() % 32 ? (at + 1) % n : unsigned(rng());
                    unsigned flags = (k < len ? NEXT : 0) | (k && (k == len || rng() % 2) ? WRITE : 0);
                    if (rng() % 64 == 0) flags = unsigned(rng());
                    if (k == 0 && rng() % 16) r.desc(at, Rig::kHdr + 16 * q, 16, flags, next);
                    else if (k == len && rng() % 16) r.desc(at, Rig::kStat, 1, flags, next);
                    else r.desc(at, odd_addr(), odd_len(), flags, next);
                    at = next % n;
                }
                r.push(uint16_t(rng() % 32 ? head : rng()));
                if (rng() % 64 == 0) r.mem.store(Rig::kAvail + 2, uint16_t(rng()));
                if (rng() % 2) r.kick();
                if (rng() % 4 == 0) r.ack();
            }
            r.kick();
            broken += r.broken();
            completed += r.used_idx() != 0;
            // Arbitrary register traffic, any offset and width.
            for (int k = 0; k < 8; ++k) {
                uint64_t gpa = layout::kVirtioBlkBase + (rng() % 4 ? (rng() % 0x48) * 4 : rng() % 0x1000);
                unsigned size = 1u << (rng() % 4);
                if (rng() % 2) r.bus.mmio_read(gpa, size);
                else r.bus.mmio_write(gpa, size, rng() % 2 ? rng() % 16 : rng());
            }
        }
        r.init();                                       // recovers after a reset
        CHECK(r.request(0, 0, 512, true) == 0);
        CHECK(!r.irq.bad());
    }
    CHECK(completed > 1000 && broken > 1000);           // both kinds of path were reached
    CHECK(fs::file_size(rw.path) == rw.content.size());
    CHECK(rw.on_disk() != rw.content);                  // writes really happened
    CHECK(ro.on_disk() == ro.content);
}

// ---------------------------------------------------------------- virtio-net

constexpr unsigned kNetGsi = layout::kGsiVirtioNet;

class FakeWire : public FrameSink {
public:
    void transmit(const uint8_t* f, size_t n) override {
        std::lock_guard l(m_);
        frames_.emplace_back(f, f + n);
    }
    std::vector<std::vector<uint8_t>> take() { std::lock_guard l(m_); return std::exchange(frames_, {}); }
private:
    std::mutex m_;
    std::vector<std::vector<uint8_t>> frames_;
};

struct NetRig {
    // Queue q has its rings at kRings + q * 0x8000 and buffers of 2 KiB from kBufs.
    static constexpr uint64_t kRings = 0x10000, kBufs = 0x100000;
    GuestMemory mem{kRam};
    FakeIrq irq;
    FakeWire wire;
    Bus bus;
    std::unique_ptr<VirtioNet> dev = VirtioNet::create(mem, irq, wire);
    uint16_t idx[2]{};
    uint32_t num = 64;

    NetRig() { dev->attach(bus); }
    static uint64_t ring(int q) { return kRings + unsigned(q) * 0x8000; }
    uint32_t rd(uint64_t o) { return uint32_t(bus.mmio_read(layout::kVirtioNetBase + o, 4)); }
    void wr(uint64_t o, uint32_t v) { bus.mmio_write(layout::kVirtioNetBase + o, 4, v); }
    void init(uint32_t n = 64) {
        num = n;
        idx[0] = idx[1] = 0;
        std::memset(mem.translate(kRings, 0x10000), 0, 0x10000);
        wr(0x70, 0); wr(0x70, 3);
        wr(0x24, 0); wr(0x20, 1u << 5);
        wr(0x24, 1); wr(0x20, 1);
        wr(0x70, 11);
        for (int q : {0, 1}) {
            wr(0x30, uint32_t(q)); wr(0x38, n);
            wr(0x80, uint32_t(ring(q)));
            wr(0x90, uint32_t(ring(q) + 0x2000));
            wr(0xA0, uint32_t(ring(q) + 0x4000));
            wr(0x44, 1);
        }
        wr(0x70, 15);
        CHECK(rd(0x70) == 15);
        irq.take(kNetGsi);
    }
    void desc(int q, unsigned i, uint64_t a, uint32_t len, unsigned flags = 0, unsigned next = 0) {
        mem.store(ring(q) + 16 * i, D{a, len, uint16_t(flags), uint16_t(next)});
    }
    void push(int q, unsigned head) {
        mem.store(ring(q) + 0x2004 + 2 * (idx[q] % num), uint16_t(head));
        mem.store(ring(q) + 0x2002, ++idx[q]);
    }
    void kick(int q) { wr(0x50, uint32_t(q)); }
    uint16_t used(int q) { uint16_t v = 0; mem.load(ring(q) + 0x4002, v); return v; }
    uint32_t used_len(int q, unsigned i) { uint32_t v = 0; mem.load(ring(q) + 0x4008 + 8 * (i % num), v); return v; }
    void ack() { wr(0x64, rd(0x60)); }
    bool broken() { return rd(0x70) & 0x40; }
    void give_rx(unsigned i, uint32_t len = 2048) {
        desc(0, i, kBufs + 2048 * i, len, WRITE);
        push(0, i);
    }
    void send(const std::vector<uint8_t>& f) {
        const uint64_t at = kBufs + 0x80000;
        std::memset(mem.translate(at, 12), 0, 12);
        mem.write(at + 12, f.data(), f.size());
        desc(1, 0, at, uint32_t(12 + f.size()));
        push(1, 0);
        kick(1);
    }
};

std::vector<uint8_t> make_frame(size_t n, unsigned seed) {
    std::mt19937 rng(seed);
    std::vector<uint8_t> f(n);
    for (auto& b : f) b = uint8_t(rng());
    return f;
}

void net_identity() {
    NetRig r;
    CHECK(r.rd(0) == 0x74726976 && r.rd(4) == 2 && r.rd(8) == 1);
    r.wr(0x14, 0);
    CHECK(r.rd(0x10) == 1u << 5);
    r.wr(0x14, 1);
    CHECK(r.rd(0x10) == 1);
    CHECK((r.rd(0x100) & 3) == 2);                      // unicast, locally administered
    for (uint32_t q : {0u, 1u, 2u}) {
        r.wr(0x30, q);
        CHECK(r.rd(0x34) == (q < 2 ? 256u : 0u));
    }
}

void net_transmit() {
    NetRig r;
    r.init();
    for (size_t n : {14, 60, 1514}) {
        auto f = make_frame(n, unsigned(n));
        r.send(f);
        auto got = r.wire.take();
        CHECK(got.size() == 1 && got[0] == f);
        CHECK(r.irq.take(kNetGsi) == 1);
        r.ack();
    }
    for (size_t n : {0, 13, 1515, 1900}) {              // impossible frames: completed, not sent
        const uint16_t before = r.used(1);
        r.send(make_frame(n, 1));
        CHECK(r.wire.take().empty() && r.used(1) == uint16_t(before + 1) && !r.broken());
    }
    // Header and frame split across odd boundaries.
    auto f = make_frame(200, 5);
    const uint64_t a = NetRig::kBufs;
    std::memset(r.mem.translate(a, 12), 0, 12);
    r.mem.write(a + 12, f.data(), 3);
    r.mem.write(a + 0x1000, f.data() + 3, 197);
    r.desc(1, 0, a, 7, NEXT, 1);
    r.desc(1, 1, a + 7, 8, NEXT, 2);
    r.desc(1, 2, a + 0x1000, 197);
    r.push(1, 0);
    r.kick(1);
    auto got = r.wire.take();
    CHECK(got.size() == 1 && got[0] == f);
    // Outside RAM: dropped, not sent.
    r.desc(1, 0, kRam - 20, 100);
    r.push(1, 0);
    r.kick(1);
    CHECK(r.wire.take().empty() && !r.broken());
}

void net_receive() {
    NetRig r;
    auto f = make_frame(1514, 3);
    r.dev->receive(f.data(), f.size());                 // driver not ready: dropped
    r.init();
    r.give_rx(0);
    r.kick(0);
    CHECK(r.used(0) == 0);
    r.dev->receive(f.data(), f.size());
    CHECK(r.used(0) == 1 && r.used_len(0, 0) == 1526 && r.irq.take(kNetGsi) == 1);
    const uint8_t* p = r.mem.translate(NetRig::kBufs, 1526);
    CHECK(p[0] == 0 && p[1] == 0 && p[10] == 1 && p[11] == 0 && !std::memcmp(p + 12, f.data(), 1514));
    r.ack();
    r.dev->receive(f.data(), 13);                       // impossible sizes
    std::vector<uint8_t> big(1515);
    r.dev->receive(big.data(), big.size());
    // Frames wait, in order, until buffers arrive; the wait is bounded.
    for (unsigned i = 0; i < 1100; ++i) {
        auto g = make_frame(60, i);
        r.dev->receive(g.data(), g.size());
    }
    CHECK(r.used(0) == 1);
    unsigned got = 0;
    for (unsigned round = 0; round < 40; ++round) {
        for (unsigned i = 0; i < 32; ++i) r.give_rx(i);
        r.kick(0);
        while (got + 1 < r.used(0)) {
            auto want = make_frame(60, got);
            CHECK(!std::memcmp(r.mem.translate(NetRig::kBufs + 2048 * (got % 32) + 12, 60), want.data(), 60));
            ++got;
        }
    }
    CHECK(got == 1024);
    // Buffers too small for the frame, or outside RAM, are the driver's fault.
    r.init();
    r.give_rx(0, 100);
    r.dev->receive(f.data(), f.size());
    CHECK(r.broken() && r.used(0) == 0);
    r.init();
    r.desc(0, 0, kRam - 100, 2048, WRITE);
    r.push(0, 0);
    r.dev->receive(f.data(), f.size());
    CHECK(r.broken());
    r.init();
    CHECK(!r.broken());
}

void net_threads() {   // both directions at once, as with a real guest and network
    NetRig r;
    r.init(256);
    constexpr unsigned kFrames = 20000;
    std::atomic<bool> done{false};
    std::thread network([&] {
        for (unsigned i = 0; i < kFrames; ++i) {
            uint8_t f[60] = {};
            std::memcpy(f + 14, &i, 4);
            r.dev->receive(f, sizeof f);
            if (i % 64 == 0) std::this_thread::yield();
        }
        done = true;
    });
    for (unsigned i = 0; i < 128; ++i) r.give_rx(i);
    unsigned seen = 0, sent = 0;
    int64_t last = -1;
    bool ordered = true;
    auto drain = [&] {
        while (uint16_t(seen) != r.used(0)) {
            uint32_t v = 0, id = 0;
            r.mem.load(NetRig::ring(0) + 0x4004 + 8 * (seen % 256), id);
            r.mem.load(NetRig::kBufs + 2048 * id + 12 + 14, v);
            ordered = ordered && v > last;
            last = v;
            r.give_rx(id);
            ++seen;
        }
    };
    while (!done) {
        drain();
        r.kick(0);
        r.send(make_frame(60, sent++));
        r.ack();
    }
    network.join();
    for (int i = 0; i < 20; ++i) { r.kick(0); drain(); }
    CHECK(ordered && seen > 100 && !r.broken() && !r.irq.bad());
    CHECK(r.wire.take().size() == sent);
}

void net_fuzz() {
    std::mt19937_64 rng(0xBADCAB1E);
    NetRig r;
    int broken = 0, sent = 0;
    auto addr = [&]() -> uint64_t {
        switch (rng() % 8) {
        case 0: return rng();
        case 1: return kRam - rng() % 2048;
        case 2: return NetRig::kRings + rng() % 0x10000;   // the rings themselves
        default: return NetRig::kBufs + rng() % 0x40000;
        }
    };
    for (int i = 0; i < 20000; ++i) {
        r.init(1u << (rng() % 9));
        for (int k = 0; k < 6; ++k) {
            const int q = int(rng() % 2);
            const unsigned head = unsigned(rng() % r.num), parts = 1 + unsigned(rng() % 4);
            for (unsigned c = 0, at = head; c < parts; ++c) {
                const unsigned next = rng() % 32 ? (at + 1) % r.num : unsigned(rng());
                unsigned flags = (c + 1 < parts ? NEXT : 0) | (q == 0 ? WRITE : 0);
                if (rng() % 32 == 0) flags = unsigned(rng());
                r.desc(q, at, addr(), rng() % 8 ? uint32_t(rng() % 2048) : uint32_t(rng()), flags, next);
                at = next % r.num;
            }
            r.push(q, rng() % 32 ? head : unsigned(rng()));
            if (rng() % 64 == 0) r.mem.store(NetRig::ring(q) + 0x2002, uint16_t(rng()));
            r.kick(rng() % 16 ? q : int(rng()));
            uint8_t f[1514] = {};
            r.dev->receive(f, rng() % 1600 > 1514 ? 0 : rng() % 1515);
        }
        broken += r.broken();
        for (auto& f : r.wire.take()) {
            ++sent;
            CHECK(f.size() >= 14 && f.size() <= 1514);
        }
        for (int k = 0; k < 4; ++k)
            r.bus.mmio_write(layout::kVirtioNetBase + (rng() % 0x48) * 4, 1u << (rng() % 4), rng() % 2 ? rng() % 16 : rng());
    }
    CHECK(broken > 1000 && sent > 1000 && !r.irq.bad());
    r.init();
    auto f = make_frame(60, 9);
    r.send(f);
    auto got = r.wire.take();
    CHECK(got.size() == 1 && got[0] == f);              // recovers after a reset
}

void virtio_threads() {   // several CPUs use the disk at once, as a real driver would
    TempImage img(u8"vw_io_threads.img");
    Rig r(img);
    r.init(256);
    std::mutex driver;   // Linux also guards its queue, but not the interrupt side
    std::atomic<bool> stop{false}, good{true};
    std::vector<std::thread> cpus;
    for (int i = 0; i < 2; ++i)
        cpus.emplace_back([&] {
            while (!stop) {
                r.ack();
                if (r.rd(0x70) != 15 || r.rd(0x100) == 0) good = false;
            }
        });
    for (unsigned t = 0; t < 3; ++t)
        cpus.emplace_back([&, t] {
            for (uint32_t i = 0; i < 4000; ++i) {
                std::lock_guard lock(driver);
                const uint64_t sector = t * 2 + i % 2, buf = Rig::kBuf + t * 0x1000;
                const uint32_t v = t << 24 | i;
                uint32_t back = 0;
                r.mem.store(buf, v);
                if (r.request(1, sector, 512, false, buf) != 0) good = false;
                r.mem.store(buf, 0u);
                if (r.request(0, sector, 512, true, buf) != 0) good = false;
                r.mem.load(buf, back);
                if (back != v) good = false;
            }
        });
    for (size_t i = 2; i < cpus.size(); ++i) cpus[i].join();
    stop = true;
    cpus[0].join();
    cpus[1].join();
    CHECK(good && r.used_idx() == 24000 && !r.broken() && !r.irq.bad());
}

// ---------------------------------------------------------------- virtio-gpu and input

struct FakeScreen : Screen {
    uint32_t w = 0, h = 0, modes = 0, updates = 0;
    std::vector<uint32_t> pixels, pointer;
    uint32_t hot_x = 0, hot_y = 0;
    bool bad = false;
    void set_mode(uint32_t nw, uint32_t nh) override { ++modes; w = nw; h = nh; pixels.assign(size_t(w) * h, 0); }
    void update(uint32_t x, uint32_t y, uint32_t cw, uint32_t ch, const uint32_t* p, size_t stride) override {
        ++updates;
        if (!cw || !ch || x > w || cw > w - x || y > h || ch > h - y) { bad = true; return; }
        for (uint32_t r = 0; r < ch; ++r) std::memcpy(&pixels[size_t(y + r) * w + x], p + r * stride, cw * 4);
    }
    void set_pointer(const uint32_t* p, uint32_t x, uint32_t y) override {
        if (p) pointer.assign(p, p + 4096); else pointer.clear();
        hot_x = x; hot_y = y;
        if (x > 63 || y > 63) bad = true;
    }
};

// A driver for any virtio device with up to four queues.
struct DevRig {
    static constexpr uint64_t kRings = 0x10000, kReq = 0x30000, kResp = 0x40000, kPixels = 0x100000;
    const uint64_t base;
    const unsigned gsi;
    GuestMemory mem{kRam};
    FakeIrq irq;
    Bus bus;
    uint16_t idx[4]{};
    uint32_t num = 64;
    const int queues;

    DevRig(uint64_t b, unsigned g, int q = 2) : base(b), gsi(g), queues(q) {}
    static uint64_t ring(int q) { return kRings + unsigned(q) * 0x8000; }
    uint32_t rd(uint64_t o, unsigned size = 4) { return uint32_t(bus.mmio_read(base + o, size)); }
    void wr(uint64_t o, uint32_t v, unsigned size = 4) { bus.mmio_write(base + o, size, v); }
    void init(uint32_t n = 64) {
        num = n;
        for (uint16_t& i : idx) i = 0;
        std::memset(mem.translate(kRings, 0x20000), 0, 0x20000);
        wr(0x70, 0); wr(0x70, 3);
        wr(0x24, 1); wr(0x20, 1);
        wr(0x70, 11);
        for (int q = 0; q < queues; ++q) {
            wr(0x30, uint32_t(q)); wr(0x38, n);
            wr(0x80, uint32_t(ring(q)));
            wr(0x90, uint32_t(ring(q) + 0x2000));
            wr(0xA0, uint32_t(ring(q) + 0x4000));
            wr(0x44, 1);
        }
        wr(0x70, 15);
        CHECK(rd(0x70) == 15);
        irq.take(gsi);
    }
    void desc(int q, unsigned i, uint64_t a, uint32_t len, unsigned flags = 0, unsigned next = 0) {
        mem.store(ring(q) + 16 * i, D{a, len, uint16_t(flags), uint16_t(next)});
    }
    void push(int q, unsigned head) {
        mem.store(ring(q) + 0x2004 + 2 * (idx[q] % num), uint16_t(head));
        mem.store(ring(q) + 0x2002, ++idx[q]);
    }
    void kick(int q) { wr(0x50, uint32_t(q)); }
    uint16_t used(int q) { uint16_t v = 0; mem.load(ring(q) + 0x4002, v); return v; }
    bool broken() { return rd(0x70) & 0x40; }
};

struct GpuRig : DevRig {
    FakeScreen screen;
    std::unique_ptr<VirtioGpu> dev = VirtioGpu::create(mem, irq, screen);
    GpuRig() : DevRig(layout::kVirtioGpuBase, layout::kGsiVirtioGpu) { dev->attach(bus); init(); }

    // Sends a command and returns the type of the answer.
    uint32_t cmd(int q, uint32_t type, std::vector<uint32_t> body, uint32_t room = 512, uint32_t flags = 0) {
        std::vector<uint32_t> c{type, flags, 0x89ABCDEF, 0x1234567, 7, 0};
        c.insert(c.end(), body.begin(), body.end());
        mem.write(kReq, c.data(), c.size() * 4);
        std::memset(mem.translate(kResp, 512), 0xEE, 512);
        desc(q, 0, kReq, uint32_t(c.size() * 4), NEXT, 1);
        desc(q, 1, kResp, room, WRITE);
        const uint16_t before = used(q);
        push(q, 0);
        kick(q);
        CHECK(used(q) == uint16_t(before + 1));
        uint32_t t = 0;
        mem.load(kResp, t);
        return t;
    }
    uint32_t create(uint32_t id, uint32_t w, uint32_t h, uint32_t format = 2) { return cmd(0, 0x101, {id, format, w, h}); }
    uint32_t attach(uint32_t id, uint64_t gpa, uint32_t len) { return cmd(0, 0x106, {id, 1, uint32_t(gpa), 0, len, 0}); }
    uint32_t transfer(uint32_t id, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint64_t off) {
        return cmd(0, 0x105, {x, y, w, h, uint32_t(off), uint32_t(off >> 32), id, 0});
    }
    uint32_t flush(uint32_t id, uint32_t x, uint32_t y, uint32_t w, uint32_t h) { return cmd(0, 0x104, {x, y, w, h, id, 0}); }
    uint32_t scanout(uint32_t id, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t n = 0) { return cmd(0, 0x103, {x, y, w, h, n, id}); }
};

constexpr uint32_t kOk = 0x1100, kErrUnspec = 0x1200, kErrMem = 0x1201, kErrScan = 0x1202, kErrRes = 0x1203, kErrParam = 0x1205;

void gpu_basics() {
    GpuRig r;
    CHECK(r.rd(8) == 16 && r.rd(0x108) == 1 && r.rd(0x10C) == 0);
    CHECK(r.cmd(0, 0x100, {}) == 0x1101);
    uint32_t info[12];
    r.mem.read(DevRig::kResp + 24, info, sizeof info);
    CHECK(info[2] == layout::kScreenWidth && info[3] == layout::kScreenHeight && info[4] == 1 && info[10] == 0);
    // Fences come back, and only if asked for.
    CHECK(r.cmd(0, 0x104, {0, 0, 0, 0, 9, 0}, 512, 1) == kErrRes);
    uint32_t h[6];
    r.mem.read(DevRig::kResp, h, sizeof h);
    CHECK(h[1] == 1 && h[2] == 0x89ABCDEF && h[3] == 0x1234567 && h[4] == 7);
    r.cmd(0, 0x100, {});
    r.mem.read(DevRig::kResp, h, sizeof h);
    CHECK(h[1] == 0 && h[2] == 0);
    for (uint32_t t : {0u, 0x108u, 0x109u, 0x10Au, 0x200u, 0x207u, 0x300u, 0xFFFFFFFFu}) CHECK(r.cmd(0, t, {}) == kErrUnspec);
    // An answer that does not fit, and a command that is cut short.
    r.cmd(0, 0x100, {}, 23);
    CHECK(!r.broken());
    CHECK(r.cmd(0, 0x101, {1, 2, 4}) == kErrUnspec);
}

void gpu_picture() {
    GpuRig r;
    constexpr uint32_t W = 300, H = 200;
    std::vector<uint32_t> image(W * H);
    for (uint32_t i = 0; i < W * H; ++i) image[i] = i * 2654435761u;
    r.mem.write(DevRig::kPixels, image.data(), image.size() * 4);
    CHECK(r.create(1, W, H) == kOk && r.create(1, W, H) == kErrRes);
    CHECK(r.transfer(1, 0, 0, W, H, 0) == kErrParam);              // no memory attached yet
    // Backing in odd pieces, out of order in memory.
    const uint32_t a = 40001, b = 7, c = W * H * 4 - a - b;
    r.mem.write(0x200000, reinterpret_cast<uint8_t*>(image.data()) + a, b);
    CHECK(r.cmd(0, 0x106, {1, 4, uint32_t(DevRig::kPixels), 0, a, 0, 0x200000, 0, b, 0, 0x5000, 0, 0, 0,
                           uint32_t(DevRig::kPixels + a + b), 0, c, 0}) == kOk);
    CHECK(r.attach(1, DevRig::kPixels, 4096) == kErrUnspec);       // already has some
    CHECK(r.scanout(1, 0, 0, W, H) == kOk && r.screen.w == W && r.screen.h == H);
    CHECK(r.transfer(1, 0, 0, W, H, 0) == kOk && r.flush(1, 0, 0, W, H) == kOk);
    CHECK(r.screen.pixels == image);
    // A part of the picture changes nothing else.
    std::vector<uint32_t> want = image;
    for (uint32_t y = 50; y < 60; ++y) for (uint32_t x = 11; x < 200; ++x) want[y * W + x] = 0x11223344;
    r.mem.write(DevRig::kPixels, want.data(), a);                  // rows 50-59 reach into later pieces
    r.mem.write(DevRig::kPixels + a + b, reinterpret_cast<uint8_t*>(want.data()) + a + b, c);
    r.mem.write(0x200000, reinterpret_cast<uint8_t*>(want.data()) + a, b);
    CHECK(r.transfer(1, 11, 50, 189, 10, (50 * W + 11) * 4) == kOk);
    CHECK(r.screen.pixels == image);                               // not before the flush
    CHECK(r.flush(1, 11, 50, 189, 10) == kOk && r.screen.pixels == want);
    // Showing a corner only.
    CHECK(r.scanout(1, 100, 60, 64, 32) == kOk && r.screen.w == 64 && r.screen.h == 32);
    bool same = true;
    for (uint32_t y = 0; y < 32; ++y) for (uint32_t x = 0; x < 64; ++x) same &= r.screen.pixels[y * 64 + x] == want[(y + 60) * W + x + 100];
    CHECK(same);
    CHECK(r.flush(1, 0, 0, W, H) == kOk && r.flush(1, 0, 0, 50, 50) == kOk && !r.screen.bad);
    // Limits of every command.
    CHECK(r.scanout(1, 0, 0, W + 1, H) == kErrParam && r.scanout(1, W, 0, 1, 1) == kErrParam && r.scanout(1, 0, 0, 0, 5) == kErrParam);
    CHECK(r.scanout(1, 0xFFFFFFFF, 0, 2, 2) == kErrParam && r.scanout(1, 0, 0, 4, 4, 1) == kErrScan && r.scanout(5, 0, 0, 4, 4) == kErrRes);
    CHECK(r.transfer(1, 0, 0, W, H, 1) == kErrParam && r.transfer(1, 0, 0, W, H, ~0ull) == kErrParam);
    CHECK(r.transfer(1, 0, H - 1, W, 1, (W * H - W) * 4) == kOk && r.transfer(1, 0, H - 1, W, 2, 0) == kErrParam);
    CHECK(r.flush(1, 1, 0, W, H) == kErrParam && r.flush(1, 0, 0xFFFFFFFF, 1, 1) == kErrParam);
    CHECK(r.create(0, 4, 4) == kErrRes && r.create(2, 0, 4) == kErrParam && r.create(2, 4097, 1) == kErrParam && r.create(2, 4, 4, 67) == kErrParam);
    CHECK(r.create(2, 16, 16) == kOk && r.attach(2, kRam - 100, 1024) == kErrParam && r.attach(2, 0xFFFFFFFF000, 1024) == kErrParam);
    CHECK(r.cmd(0, 0x106, {2, 1000}) == kErrParam);
    // Memory is bounded.
    CHECK(r.create(3, 4096, 4096) == kOk && r.create(4, 4096, 4096) == kErrMem);
    CHECK(r.cmd(0, 0x102, {3, 0}) == kOk && r.create(4, 4096, 4095) == kOk);
    for (uint32_t i = 0; i < 1100; ++i) r.create(100 + i, 1, 1);
    CHECK(r.create(5000, 1, 1) == kErrMem);
    // Removing the picture that is shown switches the screen off; so does a reset.
    CHECK(r.cmd(0, 0x102, {1, 0}) == kOk && r.screen.w == 0);
    CHECK(r.scanout(2, 0, 0, 16, 16) == kOk && r.screen.w == 16);
    r.init();
    CHECK(r.screen.w == 0 && r.create(1, 4, 4) == kOk);
    CHECK(!r.screen.bad);
}

void gpu_pointer() {
    GpuRig r;
    std::vector<uint32_t> p(4096);
    for (uint32_t i = 0; i < 4096; ++i) p[i] = i * 7919;
    r.mem.write(DevRig::kPixels, p.data(), 16384);
    CHECK(r.create(1, 64, 64, 1) == kOk && r.attach(1, DevRig::kPixels, 16384) == kOk && r.transfer(1, 0, 0, 64, 64, 0) == kOk);
    CHECK(r.cmd(1, 0x300, {0, 5, 5, 0, 1, 3, 4, 0}) == kOk && r.screen.pointer == p && r.screen.hot_x == 3 && r.screen.hot_y == 4);
    CHECK(r.cmd(1, 0x300, {0, 5, 5, 0, 1, 64, 0xFFFFFFFF, 0}) == kOk && r.screen.hot_x == 63 && r.screen.hot_y == 63);
    CHECK(r.cmd(1, 0x301, {0, 9, 9, 0, 0, 0, 0, 0}) == kOk && !r.screen.pointer.empty());
    CHECK(r.create(2, 63, 64) == kOk && r.cmd(1, 0x300, {0, 0, 0, 0, 2, 0, 0, 0}) == kErrParam);
    CHECK(r.cmd(1, 0x300, {0, 0, 0, 0, 0, 0, 0, 0}) == kOk && r.screen.pointer.empty());
}

void gpu_fuzz() {
    std::mt19937_64 rng(0x6B0);
    GpuRig r;
    unsigned good = 0, failed = 0;
    for (int i = 0; i < 300000; ++i) {
        auto small = [&]() -> uint32_t { return rng() % 16 ? uint32_t(rng() % 70) : uint32_t(rng()); };
        static constexpr uint32_t kTypes[] = {0x100, 0x101, 0x101, 0x102, 0x103, 0x103, 0x104, 0x104, 0x105, 0x105, 0x106, 0x106, 0x107, 0x300, 0x301};
        const uint32_t type = rng() % 64 ? kTypes[rng() % std::size(kTypes)] : uint32_t(rng());
        const uint32_t id = uint32_t(rng() % 6);
        std::vector<uint32_t> b;
        switch (type) {
        case 0x101: b = {id, 1 + uint32_t(rng() % 2), rng() % 2 ? 64 : small(), rng() % 2 ? 64 : small()}; break;
        case 0x103: b = {small() / 8, small() / 8, small(), small(), rng() % 32 == 0, id}; break;
        case 0x104: b = {small() / 8, small() / 8, small(), small(), id, 0}; break;
        case 0x105: b = {small() / 8, small() / 8, small(), small(), rng() % 4 ? 0 : uint32_t(rng() % 20000), rng() % 64 == 0, id, 0}; break;
        case 0x106: {
            const uint32_t n = uint32_t(rng() % 5);
            b = {id, rng() % 32 ? n : uint32_t(rng())};
            for (uint32_t k = 0; k < n; ++k)
                b.insert(b.end(), {uint32_t(rng() % 16 ? rng() % kRam : rng()), rng() % 64 == 0, small() * 256, 0});
            break;
        }
        default: b = {id, small(), small(), 0, id, small(), small(), 0};
        }
        if (rng() % 32 == 0) b.resize(rng() % (b.size() + 1));
        const uint32_t t = r.cmd(type >= 0x300 && type < 0x400, type, b, rng() % 64 ? 512 : uint32_t(rng() % 30 + 1));
        good += t == kOk;
        if (rng() % 256 == 0) {   // broken rings
            r.desc(0, 0, rng(), uint32_t(rng()), unsigned(rng() % 8), unsigned(rng()));
            r.push(0, unsigned(rng() % 70));
            r.kick(0);
            failed += r.broken();
            r.init(1u << (1 + rng() % 7));
        }
    }
    CHECK(good > 50000 && failed > 100 && r.screen.updates > 1000 && !r.screen.bad && !r.irq.bad());
    r.init();
    CHECK(r.create(1, 4, 4) == kOk);
}

struct InputRig : DevRig {
    std::unique_ptr<VirtioInput> dev;
    explicit InputRig(VirtioInput::Kind k)
        : DevRig(k == VirtioInput::Kind::Keyboard ? layout::kKeyboardBase : layout::kTabletBase,
                 k == VirtioInput::Kind::Keyboard ? layout::kGsiKeyboard : layout::kGsiTablet),
          dev(VirtioInput::create(mem, irq, k)) { dev->attach(bus); }
    std::vector<uint8_t> config(uint32_t select, uint32_t sub) {
        wr(0x100, select, 1);
        wr(0x101, sub, 1);
        std::vector<uint8_t> v(rd(0x102, 1));
        for (size_t i = 0; i < v.size(); ++i) v[i] = uint8_t(rd(0x108 + i, 1));
        return v;
    }
    void give(unsigned i, uint32_t len = 8) { desc(0, i, kPixels + 8 * i, len, WRITE); push(0, i); }
    std::vector<InputEvent> take(uint16_t& seen) {
        std::vector<InputEvent> out;
        while (seen != used(0)) {
            uint32_t id = 0;
            mem.load(ring(0) + 0x4004 + 8 * (seen++ % num), id);
            InputEvent e{};
            mem.load(kPixels + 8 * id, e);
            out.push_back(e);
            give(id);
        }
        return out;
    }
};
bool same(const std::vector<InputEvent>& a, std::vector<InputEvent> b) {
    return a.size() == b.size() && !std::memcmp(a.data(), b.data(), a.size() * 8);
}

void input_config() {
    InputRig k(VirtioInput::Kind::Keyboard), t(VirtioInput::Kind::Tablet);
    CHECK(k.rd(8) == 18 && t.rd(8) == 18);
    auto name = k.config(1, 0);
    CHECK(std::string(name.begin(), name.end()) == "Virtual Will Keyboard");
    CHECK(k.config(3, 0).size() == 8 && k.config(0x11, 1).size() == 32 && k.config(0x11, 0x14).size() == 1);
    CHECK(k.config(0x11, 3).empty() && k.config(0x12, 0).empty() && k.config(2, 0).empty() && k.config(0x10, 0).empty());
    auto buttons = t.config(0x11, 1);
    CHECK(buttons.size() == 35 && buttons[34] == 0x1F && buttons[0] == 0);
    CHECK(t.config(0x11, 3) == std::vector<uint8_t>{3} && t.config(0x11, 2) == (std::vector<uint8_t>{0x40, 1}));
    auto axis = t.config(0x12, 1);
    CHECK(axis.size() == 20 && axis[4] == 0xFF && axis[5] == 0x7F && t.config(0x12, 2).empty());
    for (unsigned s = 0; s < 256; ++s) for (unsigned u = 0; u < 256; u += 5) k.config(s, u), t.config(s, u);
    k.wr(0x100, 0xFFFFFFFF); k.wr(0x1FC, 0xFFFFFFFF); k.wr(0xFFE, 0xFFFF, 2);   // odd writes
    CHECK(k.rd(0x102, 1) == 0);
}

void input_events() {
    InputRig r(VirtioInput::Kind::Tablet);
    const InputEvent press{1, 0x110, 1}, x1{3, 0, 5}, y1{3, 1, 6}, x2{3, 0, 7}, y2{3, 1, 8}, syn{0, 0, 0};
    r.dev->send(&press, 1);                       // nobody listens yet
    r.init();
    uint16_t seen = 0;
    CHECK(r.take(seen).empty());
    for (unsigned i = 0; i < 8; ++i) r.give(i);
    r.dev->send(&press, 1);
    CHECK(r.irq.take(r.gsi) == 1);
    CHECK(same(r.take(seen), {press, syn}));
    // Movements that wait are replaced by newer ones, but never cross a click.
    r.init();
    seen = 0;
    const InputEvent a[] = {x1, y1}, b[] = {x2, y2};
    r.dev->send(a, 2); r.dev->send(b, 2); r.dev->send(&press, 1); r.dev->send(a, 2); r.dev->send(b, 2);
    for (unsigned i = 0; i < 32; ++i) r.give(i);
    r.kick(0);
    CHECK(same(r.take(seen), {x2, y2, syn, press, syn, x2, y2, syn}));
    // A report that is half delivered stays whole.
    r.init();
    seen = 0;
    r.give(0);
    r.dev->send(a, 2); r.dev->send(b, 2);
    std::vector<InputEvent> got;
    for (int i = 0; i < 6; ++i) { auto g = r.take(seen); got.insert(got.end(), g.begin(), g.end()); r.kick(0); }
    CHECK(same(got, {x1, y1, syn, x2, y2, syn}));
    // Bounded when the guest hangs, and bad buffers fail the device.
    r.init();
    for (int i = 0; i < 100000; ++i) r.dev->send(&press, 1);
    r.give(0, 4);
    r.kick(0);
    CHECK(r.broken());
    r.init();
    r.desc(1, 0, DevRig::kReq, 8);                // keyboard lights
    r.push(1, 0);
    r.kick(1);
    CHECK(r.used(1) == 1 && !r.broken());
    r.dev->send(nullptr, 0);
}

// ---------------------------------------------------------------- virtio-snd

struct FakeOut : SoundOut {
    int wakes = 0;
    void wake() override { ++wakes; }
};

struct SoundRig : DevRig {
    static constexpr uint32_t OK = 0x8000, BAD = 0x8001, UNSUPPORTED = 0x8002, ERR = 0x8003;
    enum : uint32_t { INFO = 0x100, PARAMS, PREPARE, RELEASE, START, STOP };
    FakeOut out;
    bool ready = true;
    std::unique_ptr<VirtioSnd> dev = VirtioSnd::create(mem, irq, out);
    SoundRig() : DevRig(layout::kSoundBase, layout::kGsiSound, 4) { dev->attach(bus); init(); }

    // Sends a control request and returns the status of the answer.
    uint32_t cmd(std::vector<uint32_t> body, uint32_t room = 512) {
        mem.write(kReq, body.data(), body.size() * 4);
        std::memset(mem.translate(kResp, 512), 0xEE, 512);
        desc(0, 0, kReq, uint32_t(body.size() * 4), NEXT, 1);
        desc(0, 1, kResp, room, WRITE);
        push(0, 0);
        kick(0);
        uint32_t t = 0;
        mem.load(kResp, t);
        if (body[0] == START && t == 0xEEEEEEEE && ready) {   // answered when the speaker is
            int16_t none[2];
            dev->pull(none, 0, 0);
            mem.load(kResp, t);
        }
        return t;
    }
    // format 5: 16 bits; rate 7: 48 kHz
    uint32_t params(uint32_t buffer = 7680, uint32_t period = 1920, uint32_t channels = 2, uint32_t format = 5,
                    uint32_t rate = 7, uint32_t features = 0) {
        return cmd({PARAMS, 0, buffer, period, features, channels | format << 8 | rate << 16});
    }
    void play() { CHECK(params() == OK && cmd({PREPARE, 0}) == OK && cmd({START, 0}) == OK); }

    // Buffer i holds the given samples, with its status in a place of its own.
    uint64_t status_at(unsigned i) const { return kResp + 0x1000 + 8 * i; }
    void give(unsigned i, const std::vector<int16_t>& samples, uint32_t stream = 0, int q = 2) {
        const uint64_t at = kPixels + 0x4000 * i;
        mem.store(at, stream);
        mem.write(at + 4, samples.data(), samples.size() * 2);
        mem.store(status_at(i), ~0ull);
        desc(q, 3 * i, at, 4, NEXT, 3 * i + 1);
        desc(q, 3 * i + 1, at + 4, uint32_t(samples.size() * 2), NEXT, 3 * i + 2);
        desc(q, 3 * i + 2, status_at(i), 8, WRITE);
        push(q, 3 * i);
        kick(q);
    }
    uint32_t status(unsigned i) { uint32_t v = 0; mem.load(status_at(i), v); return v; }
    uint32_t latency(unsigned i) { uint32_t v = 0; mem.load(status_at(i) + 4, v); return v; }
    std::vector<int16_t> pull(size_t frames, bool& playing, size_t queued = 0) {
        std::vector<int16_t> v(frames * 2 + 2, 0x7777);
        playing = dev->pull(v.data(), frames, queued);
        CHECK(v[frames * 2] == 0x7777 && v[frames * 2 + 1] == 0x7777);
        v.resize(frames * 2);
        return v;
    }
};

std::vector<int16_t> ramp(int from, size_t samples) {
    std::vector<int16_t> v(samples);
    for (size_t i = 0; i < samples; ++i) v[i] = int16_t(from + int(i));
    return v;
}

void sound_control() {
    SoundRig r;
    CHECK(r.rd(0x08) == 25);
    CHECK(r.rd(0x100) == 0 && r.rd(0x104) == 1 && r.rd(0x108) == 0);   // one stream only
    CHECK(r.cmd({r.INFO, 0, 1, 32}) == r.OK);
    CHECK(r.irq.take(layout::kGsiSound) == 1);
    uint64_t formats = 0, rates = 0;
    uint32_t shape = 0;
    r.mem.load(r.kResp + 12, formats);
    r.mem.load(r.kResp + 20, rates);
    r.mem.load(r.kResp + 28, shape);
    CHECK(formats == 1 << 5 && rates == 1 << 7 && shape == 0x020200);   // an output, two channels
    for (const std::vector<uint32_t>& bad : std::vector<std::vector<uint32_t>>{
             {r.INFO, 0, 2, 32}, {r.INFO, 1, 1, 32}, {r.INFO, 0, 1, 31}, {r.INFO, 0, 0xFFFFFFFF, 32}, {r.INFO}, {r.INFO, 0},
             {r.PREPARE, 1}, {r.PREPARE}, {r.PARAMS, 0, 7680, 1920}})
        CHECK(r.cmd(bad) == r.BAD);
    CHECK(r.cmd({r.INFO, 0, 1, 32}, 35) == r.BAD);   // no room for the answer
    for (uint32_t code : {0u, 1u, 2u, 0x106u, 0x200u, 0xFFFFFFFFu}) CHECK(r.cmd({code, 0, 1, 32}) == r.UNSUPPORTED);

    for (uint32_t c : {r.PREPARE, r.START, r.STOP, r.RELEASE}) CHECK(r.cmd({c, 0}) == r.ERR);   // no parameters yet
    CHECK(r.params(7680, 1920, 1) == r.UNSUPPORTED && r.params(7680, 1920, 2, 6) == r.UNSUPPORTED);
    CHECK(r.params(7680, 1920, 2, 5, 6) == r.UNSUPPORTED && r.params(7680, 1920, 2, 5, 7, 1) == r.UNSUPPORTED);
    CHECK(r.params(0, 1920) == r.BAD && r.params(7680, 0) == r.BAD && r.params(7680, 1919) == r.BAD);
    CHECK(r.params(7681, 1920) == r.BAD && r.params(0x80000000, 0x40000000) == r.BAD);
    CHECK(r.cmd({r.PREPARE, 0}) == r.ERR);

    CHECK(r.params() == r.OK);
    CHECK(r.cmd({r.START, 0}) == r.ERR);
    CHECK(r.cmd({r.PREPARE, 0}) == r.OK && r.cmd({r.PREPARE, 0}) == r.OK);
    CHECK(r.out.wakes == 0);
    CHECK(r.cmd({r.START, 0}) == r.OK && r.out.wakes == 1);
    for (uint32_t c : {r.START, r.PREPARE, r.RELEASE}) CHECK(r.cmd({c, 0}) == r.ERR);
    CHECK(r.params() == r.ERR);
    CHECK(r.cmd({r.STOP, 0}) == r.OK && r.cmd({r.STOP, 0}) == r.ERR);
    CHECK(r.cmd({r.START, 0}) == r.OK && r.out.wakes == 2);   // a pause and then on
    CHECK(r.cmd({r.STOP, 0}) == r.OK && r.cmd({r.RELEASE, 0}) == r.OK);
    CHECK(r.cmd({r.PREPARE, 0}) == r.OK);                     // the parameters are still there

    // The answer to a start waits for the speaker, or for the next request.
    r.ready = false;
    uint16_t answers = r.used(0);
    CHECK(r.cmd({r.START, 0}) == 0xEEEEEEEE && r.used(0) == answers);
    bool playing = false;
    r.pull(1, playing);
    CHECK(playing && r.used(0) == ++answers && r.cmd({r.STOP, 0}) == r.OK && ++answers);
    CHECK(r.cmd({r.START, 0}) == 0xEEEEEEEE && r.used(0) == answers);
    CHECK(r.cmd({r.STOP, 0}) == r.OK && r.used(0) == (answers += 2));
    // Two requests at once: a start and a stop.
    r.mem.store(r.kReq, uint64_t(r.START));
    r.mem.store(r.kReq + 16, uint64_t(r.STOP));
    for (unsigned i : {0u, 1u}) {
        r.desc(0, 2 * i, r.kReq + 16 * i, 8, NEXT, 2 * i + 1);
        r.desc(0, 2 * i + 1, r.kResp + 16 * i, 8, WRITE);
        r.push(0, 2 * i);
    }
    r.kick(0);
    CHECK(r.used(0) == answers);
    r.pull(1, playing);
    CHECK(!playing && r.used(0) == (answers += 2));
    CHECK(r.cmd({r.START, 0}) == 0xEEEEEEEE);
    r.init();                                                 // forgets the start as well
    r.pull(1, playing);
    CHECK(!playing && r.used(0) == 0);
    r.ready = true;
    CHECK(r.cmd({r.PREPARE, 0}) == r.ERR);                    // a reset forgets them
    CHECK(!r.broken() && !r.irq.bad());
}

void sound_playing() {
    SoundRig r;
    bool playing = true;
    CHECK(r.pull(10, playing) == std::vector<int16_t>(20) && !playing);
    CHECK(r.params() == r.OK && r.cmd({r.PREPARE, 0}) == r.OK);
    r.give(0, ramp(1, 200));       // Linux hands over sound before it starts
    r.give(1, ramp(201, 200));
    CHECK(r.pull(10, playing) == std::vector<int16_t>(20) && !playing && r.used(2) == 0);
    CHECK(r.cmd({r.START, 0}) == r.OK);
    CHECK(r.rd(0x60) == 1);
    r.wr(0x64, 1);
    r.irq.take(layout::kGsiSound);
    CHECK(r.pull(60, playing) == ramp(1, 120) && playing && r.used(2) == 0);
    CHECK(r.irq.take(layout::kGsiSound) == 0);
    CHECK(r.pull(60, playing, 1000) == ramp(121, 120) && r.used(2) == 1);   // across two buffers
    CHECK(r.irq.take(layout::kGsiSound) == 1);
    CHECK(r.status(0) == r.OK && r.latency(0) == 1060 * 4 && r.status(1) == 0xFFFFFFFF);
    CHECK(r.cmd({r.STOP, 0}) == r.OK);
    CHECK(r.pull(10, playing) == std::vector<int16_t>(20) && !playing && r.used(2) == 1);   // paused
    CHECK(r.cmd({r.START, 0}) == r.OK);
    std::vector<int16_t> rest = ramp(241, 160);
    rest.resize(200);              // then silence, because Linux is late
    CHECK(r.pull(100, playing) == rest && playing && r.used(2) == 2);
    CHECK(r.pull(5, playing) == std::vector<int16_t>(10) && playing);

    // A release returns everything that still waits, before it is answered.
    for (unsigned i = 0; i < 4; ++i) r.give(i, ramp(1, 200));
    CHECK(r.cmd({r.STOP, 0}) == r.OK && r.used(2) == 2);
    CHECK(r.cmd({r.RELEASE, 0}) == r.OK && r.used(2) == 6 && r.status(3) == r.OK);
    CHECK(r.cmd({r.PREPARE, 0}) == r.OK && r.cmd({r.START, 0}) == r.OK);
    CHECK(r.pull(5, playing) == std::vector<int16_t>(10) && playing);
    r.give(0, ramp(1, 200));
    r.init();                      // a reset drops it
    CHECK(r.pull(5, playing) == std::vector<int16_t>(10) && !playing && !r.broken());

    // The guest's memory is copied at once, so changing it later changes nothing.
    r.play();
    r.give(0, ramp(1, 20));
    r.mem.store(r.kPixels + 4, uint64_t(0));
    CHECK(r.pull(10, playing) == ramp(1, 20));
}

void sound_bad_data() {
    SoundRig r;
    r.give(0, ramp(1, 20));        // not prepared
    CHECK(r.used(2) == 1 && r.status(0) == r.ERR && !r.broken());
    r.play();
    r.give(0, ramp(1, 20), 1);     // no such stream
    r.give(1, ramp(1, 21));        // half a frame
    r.give(2, {});
    CHECK(r.used(2) == 4 && r.status(0) == r.ERR && r.status(1) == r.ERR && r.status(2) == r.ERR);
    r.give(3, ramp(1, 20), 0, 3);  // recording does not exist
    CHECK(r.used(3) == 1 && r.status(3) == r.ERR);

    // No more than 1 MiB waits at a time.
    for (unsigned i = 0; i < 6; ++i) {
        r.desc(2, 3 * i, r.kPixels, 4, NEXT, 3 * i + 1);
        r.desc(2, 3 * i + 1, 0x200000, 256 << 10, NEXT, 3 * i + 2);
        r.desc(2, 3 * i + 2, r.status_at(i), 8, WRITE);
        r.mem.store(r.kPixels, 0u);
        r.push(2, 3 * i);
    }
    r.kick(2);
    CHECK(r.used(2) == 6 && !r.broken());
    bool playing;
    for (int i = 0; i < 4; ++i) r.pull(65536, playing);
    CHECK(r.used(2) == 10 && !r.broken());

    for (int kind = 0; kind < 5; ++kind) {
        r.init();
        r.play();
        r.mem.store(r.kPixels, 0u);
        const uint64_t outside = kRam;
        r.desc(2, 0, r.kPixels, kind == 0 ? 3 : 4, NEXT, 1);
        r.desc(2, 1, kind == 1 ? outside : r.kPixels, 40, NEXT, 2);
        r.desc(2, 2, kind == 2 ? outside : kind == 3 ? ~0ull - 3 : r.kResp, kind == 4 ? 7 : 8, WRITE);
        if (kind == 0) r.desc(2, 0, r.kPixels, 3, NEXT, 2);
        r.push(2, 0);
        r.kick(2);
        r.pull(100, playing);      // a bad place for the status shows only now
        CHECK(r.broken());
    }
    r.init();
    r.play();
    CHECK(!r.broken());
}

void sound_fuzz() {
    std::mt19937_64 rng(0x50D);
    SoundRig r;
    unsigned good = 0, failed = 0, played = 0;
    std::atomic<bool> stop{false};
    std::thread speaker([&] {      // as in real life, this runs at the same time
        int16_t buffer[960];
        while (!stop) played += r.dev->pull(buffer, 480, 0);
    });
    for (int i = 0; i < 200000; ++i) {
        const uint32_t code = rng() % 32 ? 0x100 + uint32_t(rng() % 7) : uint32_t(rng());
        std::vector<uint32_t> b{code, rng() % 32 == 0, 7680, 1920, 0, 2 | 5 << 8 | 7 << 16};
        if (rng() % 8 == 0) b[1 + rng() % 5] = uint32_t(rng());
        if (rng() % 32 == 0) b.erase(b.begin() + 1 + long(rng() % 5), b.end());
        good += r.cmd(b, rng() % 64 ? 512 : uint32_t(rng() % 60)) == r.OK;
        if (rng() % 4 == 0) {
            const unsigned n = unsigned(rng() % 20);
            r.give(n, ramp(0, 2 * (rng() % 1000) + (rng() % 32 == 0)), rng() % 32 == 0, 2 + (rng() % 16 == 0));
        }
        if (rng() % 256 == 0) {    // broken rings
            const int q = int(rng() % 4);
            r.desc(q, 0, rng() % 2 ? rng() : rng() % kRam, uint32_t(rng()), unsigned(rng() % 8), unsigned(rng()));
            r.push(q, unsigned(rng() % 70));
            r.kick(q);
        }
        if (r.broken()) {
            ++failed;
            r.init();
        }
    }
    stop = true;
    speaker.join();
    CHECK(good > 20000 && failed > 100 && played > 100 && !r.irq.bad());
    r.init();
    r.play();
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const struct { const char* name; void (*fn)(); } tests[] = {
        {"serial_linux_detection", serial_linux_detection}, {"serial_registers", serial_registers},
        {"serial_output", serial_output}, {"serial_blocked_sink", serial_blocked_sink},
        {"serial_thre_interrupt", serial_thre_interrupt}, {"serial_receive", serial_receive},
        {"serial_priority_and_overrun", serial_priority_and_overrun},
        {"serial_loopback_and_out2", serial_loopback_and_out2}, {"serial_threads", serial_threads},
        {"serial_fuzz", serial_fuzz}, {"virtio_identity", virtio_identity},
        {"virtio_negotiation", virtio_negotiation}, {"virtio_round_trip", virtio_round_trip},
        {"virtio_framing", virtio_framing}, {"virtio_interrupts", virtio_interrupts},
        {"virtio_read_only", virtio_read_only}, {"virtio_open_errors", virtio_open_errors},
        {"virtio_bad_requests", virtio_bad_requests}, {"virtio_broken_rings", virtio_broken_rings},
        {"virtio_self_modifying", virtio_self_modifying}, {"virtio_fuzz", virtio_fuzz},
        {"net_identity", net_identity}, {"net_transmit", net_transmit}, {"net_receive", net_receive},
        {"net_threads", net_threads}, {"net_fuzz", net_fuzz},
        {"virtio_threads", virtio_threads}, {"gpu_basics", gpu_basics}, {"gpu_picture", gpu_picture}, {"gpu_pointer", gpu_pointer}, {"gpu_fuzz", gpu_fuzz},
        {"input_config", input_config}, {"input_events", input_events},
        {"sound_control", sound_control}, {"sound_playing", sound_playing}, {"sound_bad_data", sound_bad_data},
        {"sound_fuzz", sound_fuzz},
    };
    for (auto& t : tests) {
        auto start = std::chrono::steady_clock::now();
        try {
            t.fn();
        } catch (const std::exception& e) {
            std::printf("exception: %s\n", e.what());
            CHECK(!"unexpected exception");
        }
        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start);
        std::printf("  %-28s %lld ms\n", t.name, static_cast<long long>(ms.count()));
    }
    return check_summary("test_io");
}

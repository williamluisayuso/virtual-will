#include <algorithm>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <random>
#include <string>
#include <vector>

#include "check.h"
#include "vw/boot.h"
#include "vw/layout.h"

using namespace vw;
namespace fs = std::filesystem;
using Bytes = std::vector<uint8_t>;

namespace {

constexpr uint64_t MiB = 1ull << 20;

fs::path u8path(const std::string& s) { return fs::path(std::u8string(s.begin(), s.end())); }

// A file under build/tmp that is deleted when the test leaves scope.
struct TempFile {
    std::string path;
    explicit TempFile(const Bytes& data, const std::string& name = "image") {
        static const unsigned tag = std::random_device{}();
        static int n = 0;
        path = "build/tmp/boot_" + std::to_string(tag) + "_" + std::to_string(n++) + "_" + name;
        write(data);
    }
    void write(const Bytes& data) {
        std::ofstream f(u8path(path), std::ios::binary | std::ios::trunc);
        f.write(reinterpret_cast<const char*>(data.data()), std::streamsize(data.size()));
        f.close();
        if (!f) throw std::logic_error("cannot write test file");
    }
    ~TempFile() { std::error_code ec; fs::remove(u8path(path), ec); }
};

template <class T> void put(Bytes& b, size_t off, T v) { std::memcpy(&b.at(off + sizeof v - 1) - (sizeof v - 1), &v, sizeof v); }
template <class T> T at(GuestMemory& m, uint64_t gpa) {
    T v{};
    CHECK(m.load(gpa, v));
    return v;
}
template <class T> T zp(GuestMemory& m, uint64_t off) { return at<T>(m, layout::kBootParams + off); }

constexpr size_t kSects = 3, kSetup = (kSects + 1) * 512, kBody = 40000;

// A valid protocol 2.15 kernel, relocatable, runtime window 16..24 MiB.
Bytes make_kernel(uint16_t version = 0x20F, size_t body = kBody) {
    Bytes k(kSetup + body);
    for (size_t i = 0; i < 0x1F1; ++i) k[i] = 0xCC;   // must not reach the zero page
    for (size_t i = 0x26C; i < kSetup; ++i) k[i] = 0xDD;
    for (size_t i = 0; i < body; ++i) k[kSetup + i] = uint8_t(i * 7 + (i >> 8));
    put<uint8_t>(k, 0x1F1, kSects);
    put<uint16_t>(k, 0x1F2, 1);
    put<uint32_t>(k, 0x1F4, uint32_t((body + 15) / 16));
    put<uint16_t>(k, 0x1FE, 0xAA55);
    k[0x200] = 0xEB;
    k[0x201] = 0x26C - 0x202;
    std::memcpy(&k[0x202], "HdrS", 4);
    put<uint16_t>(k, 0x206, version);
    k[0x211] = 0x01 | 0x02 | 0x40;
    put<uint32_t>(k, 0x214, 0x100000);
    put<uint32_t>(k, 0x218, 0x11111111);      // junk a loader must overwrite
    put<uint32_t>(k, 0x21C, 0x22222222);
    put<uint32_t>(k, 0x22C, 0x7FFFFFFF);
    put<uint32_t>(k, 0x230, 0x200000);
    k[0x234] = 1;
    k[0x235] = 21;
    put<uint16_t>(k, 0x236, 0x7F);
    put<uint32_t>(k, 0x238, 2047);
    put<uint32_t>(k, 0x23C, 9);
    put<uint64_t>(k, 0x240, 0x3333);
    put<uint32_t>(k, 0x248, 100);
    put<uint32_t>(k, 0x24C, 1000);
    put<uint64_t>(k, 0x250, 0x4444);
    put<uint64_t>(k, 0x258, 16 * MiB);
    put<uint32_t>(k, 0x260, uint32_t(8 * MiB));
    put<uint32_t>(k, 0x264, 0x190);
    put<uint32_t>(k, 0x268, 0x5678);
    return k;
}

enum class Outcome { Ok, Rejected, Bad };

// Runs a loader; anything other than success or runtime_error is Bad.
Outcome attempt(const std::function<void()>& f, std::string* message = nullptr) {
    try {
        f();
        return Outcome::Ok;
    } catch (const std::runtime_error& e) {
        if (message) *message = e.what();
        return Outcome::Rejected;
    } catch (...) {
        return Outcome::Bad;
    }
}

Outcome try_kernel(const Bytes& k, uint64_t ram = 32 * MiB, const std::string& cmdline = "") {
    TempFile f(k);
    GuestMemory mem(ram);
    std::string msg;
    const Outcome o = attempt([&] { load_linux(mem, f.path, "", cmdline); }, &msg);
    if (o == Outcome::Rejected) CHECK(!msg.empty());
    return o;
}
// Applies one change to a valid kernel and expects rejection naming the file.
template <class T> bool rejects(size_t off, T v, uint16_t version = 0x20F) {
    Bytes k = make_kernel(version);
    put(k, off, v);
    TempFile f(k);
    GuestMemory mem(32 * MiB);
    std::string msg;
    return attempt([&] { load_linux(mem, f.path, "", ""); }, &msg) == Outcome::Rejected &&
           msg.find(f.path) != std::string::npos;
}
template <class T> bool accepts(size_t off, T v, uint16_t version = 0x20F) {
    Bytes k = make_kernel(version);
    put(k, off, v);
    return try_kernel(k) == Outcome::Ok;
}

void check_gdt(GuestMemory& m, const CpuEntry& e) {
    CHECK(e.gdt_base == layout::kGdt && e.gdt_limit == 31);
    CHECK(e.cs == 0x10 && e.ds == 0x18);
    CHECK(at<uint64_t>(m, layout::kGdt) == 0);
    for (uint16_t sel : {e.cs, e.ds}) {
        const auto d = at<uint64_t>(m, layout::kGdt + sel);
        const uint64_t base = ((d >> 16) & 0xFFFFFF) | ((d >> 56) << 24);
        const uint64_t limit = (d & 0xFFFF) | ((d >> 48) & 0xF) << 16;
        CHECK(base == 0 && limit == 0xFFFFF);
        CHECK(((d >> 52) & 0xF) == 0xC);                      // 4 KiB granularity, 32-bit
        CHECK(((d >> 40) & 0xF0) == 0x90);                    // present, ring 0, code/data
        CHECK(((d >> 40) & 0xA) == (sel == e.cs ? 0xAu : 2u)); // execute/read, read/write
    }
}

void check_e820(GuestMemory& m) {
    CHECK(zp<uint8_t>(m, 0x1E8) == 3);
    const uint64_t want[3][3] = {
        {0, 0x9FC00, 1}, {0x9FC00, 0x100000 - 0x9FC00, 2}, {MiB, m.size() - MiB, 1}};
    for (size_t i = 0; i < 3; ++i) {
        CHECK(zp<uint64_t>(m, 0x2D0 + 20 * i) == want[i][0]);
        CHECK(zp<uint64_t>(m, 0x2D8 + 20 * i) == want[i][1]);
        CHECK(zp<uint32_t>(m, 0x2E0 + 20 * i) == want[i][2]);
    }
}

void test_linux_valid() {
    const Bytes k = make_kernel();
    TempFile f(k, "kern\xC3\xA9l-\xE6\xBC\xA2");   // non-ASCII file name
    Bytes rd(10000);
    for (size_t i = 0; i < rd.size(); ++i) rd[i] = uint8_t(i * 13 + 1);
    TempFile r(rd, "initrd");
    GuestMemory m(64 * MiB);
    std::memset(m.translate(layout::kBootParams, 4096), 0xEE, 4096);   // must be cleared
    const std::string cmd = "console=ttyS0 quiet";
    const CpuEntry e = load_linux(m, f.path, r.path, cmd);

    CHECK(e.eip == 0x100000 && e.esi == layout::kBootParams && e.ebx == 0);
    CHECK(e.esp == layout::kBootStack);
    check_gdt(m, e);
    check_e820(m);
    CHECK(std::memcmp(m.translate(MiB, kBody), &k[kSetup], kBody) == 0);
    CHECK(at<uint8_t>(m, MiB + kBody) == 0);
    CHECK(std::memcmp(m.translate(layout::kCmdline, cmd.size() + 1), cmd.c_str(), cmd.size() + 1) == 0);

    // Fields the loader owns.
    CHECK(zp<uint64_t>(m, 0x070) == layout::kAcpiTables);
    CHECK(zp<uint16_t>(m, 0x1FA) == 0xFFFF);
    CHECK(zp<uint8_t>(m, 0x210) == 0xFF);
    CHECK(zp<uint8_t>(m, 0x211) == 0x81);
    CHECK(zp<uint32_t>(m, 0x214) == 0x100000);
    CHECK(zp<uint16_t>(m, 0x224) == 0xDE00);
    CHECK(zp<uint16_t>(m, 0x226) == 0);
    CHECK(zp<uint32_t>(m, 0x228) == layout::kCmdline);
    CHECK(zp<uint32_t>(m, 0x23C) == 0);
    CHECK(zp<uint64_t>(m, 0x240) == 0);
    CHECK(zp<uint64_t>(m, 0x250) == 0);
    const auto rd_at = zp<uint32_t>(m, 0x218);
    CHECK(rd_at == 64 * MiB - 12288);             // highest page-aligned position
    CHECK(zp<uint32_t>(m, 0x21C) == rd.size());
    CHECK(std::memcmp(m.translate(rd_at, rd.size()), rd.data(), rd.size()) == 0);

    // Every other byte is zero, or equal to the file inside the setup header.
    const std::pair<size_t, size_t> written[] = {
        {0x070, 8}, {0x1E8, 1}, {0x1FA, 2}, {0x210, 2}, {0x214, 4}, {0x218, 8}, {0x224, 8},
        {0x23C, 12}, {0x250, 8}, {0x2D0, 60}};
    bool rest_ok = true;
    for (size_t i = 0; i < 4096; ++i) {
        bool skip = false;
        for (auto [o, n] : written) skip |= i >= o && i < o + n;
        if (skip) continue;
        const uint8_t want = i >= 0x1F1 && i < 0x26C ? k[i] : 0;
        rest_ok &= zp<uint8_t>(m, i) == want;
    }
    CHECK(rest_ok);
}

void test_linux_header() {
    CHECK(try_kernel(make_kernel()) == Outcome::Ok);
    CHECK(rejects<uint16_t>(0x1FE, 0xAA54));
    CHECK(rejects<uint8_t>(0x202, 'h'));
    CHECK(rejects<uint16_t>(0x206, 0x205));
    CHECK(rejects<uint16_t>(0x206, 0));
    CHECK(rejects<uint8_t>(0x211, 0x80));         // not LOADED_HIGH
    CHECK(rejects<uint8_t>(0x200, 0xE9));
    CHECK(rejects<uint8_t>(0x201, 0x69));         // ends inside the last 2.15 field
    CHECK(rejects<uint8_t>(0x201, 0x80));         // backwards jump
    CHECK(rejects<uint8_t>(0x1F1, 255));          // setup larger than the file
    CHECK(rejects<uint32_t>(0x1F4, 0));
    CHECK(rejects<uint32_t>(0x1F4, kBody / 16 + 1));
    CHECK(rejects<uint32_t>(0x1F4, 0xFFFFFFFF));
    CHECK(accepts<uint32_t>(0x1F4, kBody / 16 - 4));   // trailing signature
    CHECK(rejects<uint32_t>(0x248, 0xFFFFFFFF));
    CHECK(rejects<uint32_t>(0x24C, 0xFFFFFFFF));
    CHECK(rejects<uint32_t>(0x24C, kBody - 100 + 1));
    CHECK(accepts<uint32_t>(0x24C, kBody - 100));
    CHECK(rejects<uint32_t>(0x230, 0));
    CHECK(rejects<uint32_t>(0x230, 0x300000));
    CHECK(rejects<uint32_t>(0x260, 0));

    // Versions: later fields are ignored where the protocol lacks them.
    for (uint16_t v = 0x206; v <= 0x20F; ++v) {
        TempFile f(make_kernel(v));
        GuestMemory m(32 * MiB);
        CHECK(attempt([&] { load_linux(m, f.path, "", ""); }) == Outcome::Ok);
        CHECK(zp<uint64_t>(m, 0x070) == (v >= 0x20E ? layout::kAcpiTables : 0));
        CHECK(zp<uint32_t>(m, 0x218) == 0 && zp<uint32_t>(m, 0x21C) == 0);
    }
    CHECK(accepts<uint32_t>(0x24C, 0xFFFFFFFF, 0x207));
    CHECK(accepts<uint32_t>(0x260, 0xFFFFFFFF, 0x209));
    {   // a 2.06 header may be shorter; bytes after its end are not copied
        Bytes k = make_kernel(0x206);
        k[0x201] = 0x23C - 0x202;
        TempFile f(k);
        GuestMemory m(32 * MiB);
        load_linux(m, f.path, "", "");
        CHECK(zp<uint32_t>(m, 0x238) == 2047 && zp<uint32_t>(m, 0x23C) == 0 && zp<uint32_t>(m, 0x264) == 0);
        put<uint16_t>(k, 0x206, 0x207);
        CHECK(try_kernel(k) == Outcome::Rejected);
    }
    {   // setup_sects 0 means 4
        Bytes k(5 * 512 + 4096);
        const Bytes good = make_kernel();
        std::copy(good.begin(), good.begin() + 1024, k.begin());
        k[0x1F1] = 0;
        put<uint32_t>(k, 0x1F4, 256);
        k[5 * 512] = 0x5A;
        TempFile f(k);
        GuestMemory m(32 * MiB);
        load_linux(m, f.path, "", "");
        CHECK(at<uint8_t>(m, MiB) == 0x5A);
    }
}

void test_linux_sizes() {
    const Bytes good = make_kernel();
    for (size_t n : {size_t(0), size_t(1), size_t(0x1F1), size_t(0x202), size_t(1023), size_t(1024),
                     kSetup - 1, kSetup, kSetup + 1, good.size() - 16})
        CHECK(try_kernel(Bytes(good.begin(), good.begin() + ptrdiff_t(n))) == Outcome::Rejected);

    // Runtime window is 16..24 MiB: exactly enough RAM works, one page less does not.
    CHECK(try_kernel(good, 24 * MiB) == Outcome::Ok);
    CHECK(try_kernel(good, 24 * MiB - 4096) == Outcome::Rejected);
    CHECK(try_kernel(good, 16 * MiB) == Outcome::Rejected);
    CHECK(try_kernel(good, 1 * MiB) == Outcome::Rejected);
    CHECK(try_kernel(good, 4096) == Outcome::Rejected);
    CHECK(rejects<uint32_t>(0x260, 0xFFFFFFFF));
    CHECK(rejects<uint64_t>(0x258, ~0ull));
    CHECK(rejects<uint64_t>(0x258, ~0ull - 8 * MiB + 1));   // pref + init_size wraps to 0
    CHECK(rejects<uint32_t>(0x230, 0x80000000));            // window moves to 2 GiB
    {   // pref 17 MiB: alignment pushes a relocatable window to 18..26 MiB
        Bytes k = make_kernel();
        put<uint64_t>(k, 0x258, 17 * MiB);
        CHECK(try_kernel(k, 26 * MiB) == Outcome::Ok);
        CHECK(try_kernel(k, 26 * MiB - 4096) == Outcome::Rejected);
        k[0x234] = 0;                                       // fixed: 17..25 MiB
        CHECK(try_kernel(k, 25 * MiB) == Outcome::Ok);
        CHECK(try_kernel(k, 25 * MiB - 4096) == Outcome::Rejected);
    }
    // 2.06 has no init_size, so only the file itself has to fit.
    CHECK(try_kernel(make_kernel(0x206, MiB), 2 * MiB) == Outcome::Ok);              // exact fit
    CHECK(try_kernel(make_kernel(0x206, MiB + 1), 2 * MiB) == Outcome::Rejected);

    CHECK(try_kernel(good, 32 * MiB, std::string(2047, 'x')) == Outcome::Ok);
    CHECK(try_kernel(good, 32 * MiB, std::string(2048, 'x')) == Outcome::Rejected);
    CHECK(try_kernel(good, 32 * MiB, std::string("a\0b", 3)) == Outcome::Rejected);
    {   // a huge cmdline_size must not let the text run into reserved memory
        Bytes k = make_kernel();
        put<uint32_t>(k, 0x238, 0xFFFFFFFF);
        const size_t room = 0x9FC00 - layout::kCmdline - 1;
        CHECK(try_kernel(k, 32 * MiB, std::string(room, 'x')) == Outcome::Ok);
        CHECK(try_kernel(k, 32 * MiB, std::string(room + 1, 'x')) == Outcome::Rejected);
    }

    GuestMemory m(32 * MiB);
    std::string msg;
    const std::string missing = "build/tmp/no-such-kernel";
    CHECK(attempt([&] { load_linux(m, missing, "", ""); }, &msg) == Outcome::Rejected);
    CHECK(msg.find(missing) != std::string::npos);
    CHECK(attempt([&] { load_linux(m, "build/tmp", "", ""); }) == Outcome::Rejected);
    CHECK(attempt([&] { load_linux(m, "bad\xFF\xFEname", "", ""); }) == Outcome::Rejected);
    CHECK(attempt([&] { load_linux(m, "", "", ""); }) == Outcome::Rejected);
}

void test_initrd() {
    TempFile k(make_kernel());
    GuestMemory m(32 * MiB);
    auto load = [&](size_t size, std::string* msg = nullptr) {
        TempFile r(Bytes(size, 0x77), "initrd");
        const Outcome o = attempt([&] { load_linux(m, k.path, r.path, ""); }, msg);
        if (msg && o == Outcome::Rejected) CHECK(msg->find(r.path) != std::string::npos);
        return o;
    };
    std::string msg;
    CHECK(load(8 * MiB) == Outcome::Ok);            // exactly fills 24..32 MiB
    CHECK(zp<uint32_t>(m, 0x218) == 24 * MiB);
    CHECK(load(8 * MiB + 1, &msg) == Outcome::Rejected);
    CHECK(load(33 * MiB, &msg) == Outcome::Rejected);
    CHECK(load(0, &msg) == Outcome::Rejected);
    CHECK(load(1) == Outcome::Ok);
    CHECK(zp<uint32_t>(m, 0x218) == 32 * MiB - 4096 && zp<uint32_t>(m, 0x21C) == 1);
    CHECK(attempt([&] { load_linux(m, k.path, "build/tmp/no-such-initrd", ""); }) == Outcome::Rejected);

    // The last byte may sit exactly at initrd_addr_max.
    Bytes low = make_kernel();
    put<uint32_t>(low, 0x22C, uint32_t(28 * MiB - 1));
    k.write(low);
    CHECK(load(4096) == Outcome::Ok);
    CHECK(zp<uint32_t>(m, 0x218) == 28 * MiB - 4096);
    put<uint32_t>(low, 0x22C, uint32_t(28 * MiB - 2));
    k.write(low);
    CHECK(load(4096) == Outcome::Ok);
    CHECK(zp<uint32_t>(m, 0x218) == 28 * MiB - 8192);
    put<uint32_t>(low, 0x22C, 0);
    k.write(low);
    CHECK(load(1) == Outcome::Rejected);
    put<uint32_t>(low, 0x22C, 0xFFFFFFFF);          // must not wrap
    k.write(low);
    CHECK(load(1) == Outcome::Ok);
}

void test_flat() {
    GuestMemory m(2 * MiB);
    Bytes img(5000);
    for (size_t i = 0; i < img.size(); ++i) img[i] = uint8_t(i * 3 + 1);
    TempFile f(img);
    const CpuEntry e = load_flat(m, f.path);
    CHECK(e.eip == layout::kKernelLoad && e.ebx == 2 * MiB && e.esp == layout::kBootStack && e.esi == 0);
    check_gdt(m, e);
    CHECK(std::memcmp(m.translate(MiB, img.size()), img.data(), img.size()) == 0);
    f.write(Bytes(MiB, 1));
    CHECK(attempt([&] { load_flat(m, f.path); }) == Outcome::Ok);
    f.write(Bytes(MiB + 1, 1));
    std::string msg;
    CHECK(attempt([&] { load_flat(m, f.path); }, &msg) == Outcome::Rejected);
    CHECK(msg.find(f.path) != std::string::npos);
    f.write({});
    CHECK(attempt([&] { load_flat(m, f.path); }) == Outcome::Rejected);
    GuestMemory tiny(MiB);
    f.write({0xF4});
    CHECK(attempt([&] { load_flat(tiny, f.path); }) == Outcome::Rejected);
}

void test_fuzz() {
    std::mt19937 rng(0x5657494C);
    GuestMemory m(32 * MiB);
    const Bytes good = make_kernel(0x20F, 4096);
    TempFile f(good), r(Bytes(5000, 1), "initrd");
    int ok = 0, rejected = 0, bad = 0;
    for (int i = 0; i < 3000; ++i) {
        Bytes k = good;
        // Few changes, so that many cases get past the first checks.
        for (unsigned n = 1 + rng() % 4; n; --n) {
            const size_t off = 0x1F1 + rng() % (0x26C - 0x1F1);
            const uint8_t edge[] = {0x00, 0x01, 0x7F, 0x80, 0xFF, uint8_t(rng())};
            k[off] = edge[rng() % 6];
        }
        if (rng() % 8 == 0) k.resize(rng() % k.size());
        f.write(k);
        CpuEntry e;
        switch (attempt([&] { e = load_linux(m, f.path, r.path, "console=ttyS0"); })) {
        case Outcome::Ok: {
            ++ok;
            const uint64_t at0 = zp<uint32_t>(m, 0x218), len = zp<uint32_t>(m, 0x21C);
            if (e.eip != MiB || len != 5000 || at0 % 4096 || at0 < MiB + 4096 || at0 + len > m.size()) ++bad;
            break;
        }
        case Outcome::Rejected: ++rejected; break;
        case Outcome::Bad: ++bad; break;
        }
    }
    std::printf("boot fuzz: %d accepted, %d rejected\n", ok, rejected);
    CHECK(bad == 0);
    CHECK(ok > 100 && rejected > 100);
}

// --- ACPI: an independent reader; it shares no code with the writer. ---

bool sums_to_zero(GuestMemory& m, uint64_t gpa, uint64_t len) {
    uint8_t s = 0;
    for (uint64_t i = 0; i < len; ++i) s = uint8_t(s + at<uint8_t>(m, gpa + i));
    return s == 0;
}

// Checks header, checksum and placement, then returns the table's bytes.
Bytes read_table(GuestMemory& m, uint64_t gpa, const char* sig) {
    const auto len = at<uint32_t>(m, gpa + 4);
    CHECK(gpa >= 0xE0000 && gpa + len <= 0x100000 && len >= 36);
    if (gpa < 0xE0000 || gpa + len > 0x100000 || len < 36) return Bytes(4096);
    CHECK(sums_to_zero(m, gpa, len));
    Bytes t(len);
    m.read(gpa, t.data(), len);
    CHECK(std::memcmp(t.data(), sig, 4) == 0);
    CHECK(std::memcmp(&t[10], "VWILL ", 6) == 0);
    return t;
}
template <class T> T f(const Bytes& t, size_t off) {
    T v{};
    CHECK(off + sizeof v <= t.size());
    if (off + sizeof v <= t.size()) std::memcpy(&v, &t[off], sizeof v);
    return v;
}

// Tiny AML parser for the objects we expect. Throws on anything else.
struct Aml {
    const Bytes& b;
    size_t pos;
    std::map<std::string, std::vector<uint64_t>> ints;   // integer or package values
    std::map<std::string, Bytes> buffers;
    std::vector<std::string> devices;

    uint8_t next() {
        if (pos >= b.size()) throw std::logic_error("AML ends early");
        return b[pos++];
    }
    size_t package_end(size_t outer) {
        const size_t start = pos;
        const uint8_t lead = next();
        size_t len = lead & 0x3F;
        const unsigned extra = lead >> 6;
        if (extra) {
            if (lead & 0x30) throw std::logic_error("reserved PkgLength bits");
            len = lead & 0x0F;
            for (unsigned i = 0; i < extra; ++i) len += size_t(next()) << (4 + 8 * i);
        }
        if (start + len > outer || start + len < pos) throw std::logic_error("PkgLength out of range");
        return start + len;
    }
    std::string name(const std::string& scope) {
        std::string s = scope;
        if (b.at(pos) == '\\') { ++pos; s = "\\"; }
        for (int i = 0; i < 4; ++i) {
            const char c = char(next());
            const bool ok = c == '_' || (c >= 'A' && c <= 'Z') || (i && c >= '0' && c <= '9');
            if (!ok) throw std::logic_error("bad NameSeg");
            s += c;
        }
        return s + ".";
    }
    uint64_t integer(uint8_t op) {
        if (op <= 1) return op;
        const int n = op == 0x0A ? 1 : op == 0x0B ? 2 : op == 0x0C ? 4 : 0;
        if (!n) throw std::logic_error("integer expected");
        uint64_t v = 0;
        for (int i = 0; i < n; ++i) v |= uint64_t(next()) << (8 * i);
        return v;
    }
    void terms(size_t end, const std::string& scope) {
        while (pos < end) {
            const uint8_t op = next();
            if (op == 0x08) {
                const std::string n = name(scope);
                const uint8_t v = next();
                if (v == 0x12) {
                    const size_t e = package_end(end);
                    const unsigned count = next();
                    while (pos < e) { const uint8_t o = next(); ints[n].push_back(integer(o)); }
                    if (ints[n].size() != count) throw std::logic_error("package count");
                } else if (v == 0x11) {
                    const size_t e = package_end(end);
                    const uint8_t o = next();
                    const uint64_t size = integer(o);
                    while (pos < e) buffers[n].push_back(next());
                    if (buffers[n].size() != size) throw std::logic_error("buffer size");
                } else {
                    ints[n].push_back(integer(v));
                }
            } else if (op == 0x10) {
                const size_t e = package_end(end);
                terms(e, name(scope));
            } else if (op == 0x5B && next() == 0x82) {
                const size_t e = package_end(end);
                const std::string n = name(scope);
                devices.push_back(n);
                terms(e, n);
            } else {
                throw std::logic_error("unexpected opcode");
            }
        }
        if (pos != end) throw std::logic_error("term overruns its package");
    }
};

void check_dsdt(const Bytes& t) {
    CHECK(t[8] == 2);
    Aml aml{t, 36, {}, {}, {}};
    bool parsed = true;
    try { aml.terms(t.size(), "\\"); } catch (const std::exception& e) {
        std::printf("AML: %s\n", e.what());
        parsed = false;
    }
    CHECK(parsed);
    CHECK((aml.ints["\\_S5_."] == std::vector<uint64_t>{5, 5, 0, 0}));
    CHECK((aml.devices == std::vector<std::string>{"\\_SB_.COM1."}));
    // EISA ID: three 5-bit letters and four hex digits, stored big-endian.
    CHECK(aml.ints["\\_SB_.COM1._HID."].size() == 1);
    const auto le = uint32_t(aml.ints["\\_SB_.COM1._HID."].at(0));
    const uint32_t id = __builtin_bswap32(le);
    std::string text;
    for (int s : {26, 21, 16}) text += char('@' + ((id >> s) & 31));
    char digits[5];
    std::snprintf(digits, sizeof digits, "%04X", unsigned(id & 0xFFFF));
    CHECK(text + digits == "PNP0501");
    // Resources: I/O descriptor, IRQ descriptor (edge, high, exclusive), end tag.
    const Bytes want = {0x47, 1, 0xF8, 3, 0xF8, 3, 1, 8, 0x22, 0x10, 0, 0x79, 0};
    CHECK(aml.buffers["\\_SB_.COM1._CRS."] == want);
    // Known-good encoding of \_S5, worked out by hand from the ACPI grammar.
    const Bytes s5 = {0x08, '\\', '_', 'S', '5', '_', 0x12, 0x08, 0x04, 0x0A, 5, 0x0A, 5, 0, 0};
    CHECK(std::equal(s5.begin(), s5.end(), t.begin() + 36));
}

void check_gas(const Bytes& t, size_t off, uint32_t legacy, uint8_t bits, uint8_t access) {
    CHECK(t[off] == 1 && t[off + 1] == bits && t[off + 2] == 0 && t[off + 3] == access);
    CHECK(f<uint64_t>(t, off + 4) == legacy);
}

void test_acpi() {
    GuestMemory m(16 * MiB);
    std::memset(m.translate(0xDF000, 0x22000), 0xEE, 0x22000);
    write_acpi_tables(m, 4);
    CHECK(at<uint8_t>(m, 0xDFFFF) == 0xEE && at<uint8_t>(m, 0x100000) == 0xEE);

    const uint64_t rsdp = layout::kAcpiTables;
    CHECK(rsdp % 16 == 0 && std::memcmp(m.translate(rsdp, 8), "RSD PTR ", 8) == 0);
    CHECK(at<uint8_t>(m, rsdp + 15) == 2 && at<uint32_t>(m, rsdp + 20) == 36);
    CHECK(sums_to_zero(m, rsdp, 20) && sums_to_zero(m, rsdp, 36));
    const Bytes rsdt = read_table(m, at<uint32_t>(m, rsdp + 16), "RSDT");
    const Bytes xsdt = read_table(m, at<uint64_t>(m, rsdp + 24), "XSDT");
    CHECK(rsdt.size() == 36 + 2 * 4 && xsdt.size() == 36 + 2 * 8);
    CHECK(f<uint32_t>(rsdt, 36) == f<uint64_t>(xsdt, 36));
    CHECK(f<uint32_t>(rsdt, 40) == f<uint64_t>(xsdt, 44));

    const Bytes fadt = read_table(m, f<uint64_t>(xsdt, 36), "FACP");
    CHECK(fadt.size() == 276 && fadt[8] == 6);
    const auto facs = f<uint32_t>(fadt, 36), dsdt = f<uint32_t>(fadt, 40);
    CHECK(f<uint64_t>(fadt, 132) == facs && f<uint64_t>(fadt, 140) == dsdt);
    CHECK(facs % 64 == 0 && facs >= 0xE0000 && facs + 64 <= 0x100000);
    CHECK(std::memcmp(m.translate(facs, 4), "FACS", 4) == 0 && at<uint32_t>(m, facs + 4) == 64);
    CHECK(f<uint16_t>(fadt, 46) == 9);
    CHECK(f<uint32_t>(fadt, 48) == 0 && fadt[52] == 0 && fadt[53] == 0);
    CHECK(f<uint32_t>(fadt, 56) == 0x600 && f<uint32_t>(fadt, 64) == 0x604 && f<uint32_t>(fadt, 76) == 0x608);
    CHECK(fadt[88] == 4 && fadt[89] == 2 && fadt[91] == 4);
    for (size_t off : {60, 68, 72, 80, 84}) CHECK(f<uint32_t>(fadt, off) == 0);   // absent blocks
    CHECK(fadt[90] == 0 && fadt[92] == 0 && fadt[93] == 0);
    CHECK(f<uint16_t>(fadt, 96) > 100 && f<uint16_t>(fadt, 98) > 1000);
    CHECK(f<uint16_t>(fadt, 109) == 0x0005);
    CHECK(f<uint32_t>(fadt, 112) == 0x175);
    check_gas(fadt, 148, f<uint32_t>(fadt, 56), 32, 2);
    check_gas(fadt, 172, f<uint32_t>(fadt, 64), 16, 2);
    check_gas(fadt, 208, f<uint32_t>(fadt, 76), 32, 3);
    for (size_t off : {116, 160, 184, 196, 220, 232, 244, 256})
        CHECK(std::all_of(&fadt[off], &fadt[off] + 12, [](uint8_t b) { return b == 0; }));

    check_dsdt(read_table(m, dsdt, "DSDT"));

    const Bytes madt = read_table(m, f<uint64_t>(xsdt, 44), "APIC");
    CHECK(f<uint32_t>(madt, 36) == 0xFEE00000 && f<uint32_t>(madt, 40) == 1);
    int cpus = 0, ioapics = 0, overrides = 0;
    size_t p = 44;
    while (p + 2 <= madt.size() && madt[p + 1] >= 2) {
        if (madt[p] == 0) {
            ++cpus;
            CHECK(madt[p + 1] == 8 && madt[p + 3] == cpus - 1 && f<uint32_t>(madt, p + 4) == 1);
        } else if (madt[p] == 1) {
            ++ioapics;
            CHECK(madt[p + 1] == 12 && madt[p + 2] == layout::kIoApicId && layout::kIoApicId >= layout::kMaxCpus);
            CHECK(f<uint32_t>(madt, p + 4) == 0xFEC00000 && f<uint32_t>(madt, p + 8) == 0);
        } else if (madt[p] == 2) {
            ++overrides;
            CHECK(madt[p + 1] == 10 && madt[p + 2] == 0);
            const auto gsi = f<uint32_t>(madt, p + 4);
            const auto flags = f<uint16_t>(madt, p + 8);
            CHECK((madt[p + 3] == 0 && gsi == 2 && flags == 0x5) || (madt[p + 3] == 9 && gsi == 9 && flags == 0xD));
        } else {
            CHECK(!"unexpected MADT entry");
        }
        p += madt[p + 1];
    }
    CHECK(p == madt.size() && cpus == 4 && ioapics == 1 && overrides == 2);

    GuestMemory small(MiB - 4096);
    CHECK(attempt([&] { write_acpi_tables(small); }) == Outcome::Rejected);
}

}  // namespace

int main() {
    test_linux_valid();
    test_linux_header();
    test_linux_sizes();
    test_initrd();
    test_flat();
    test_fuzz();
    test_acpi();
    return check_summary("boot");
}

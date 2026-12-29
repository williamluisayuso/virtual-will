// Linux bzImage (32-bit boot protocol) and flat image loaders.
// Reference: Documentation/arch/x86/boot.rst and zero-page.rst.
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <vector>

#include "vw/boot.h"
#include "vw/layout.h"

namespace vw {
namespace {

constexpr uint64_t kPage = 4096;
constexpr uint64_t kLowRamEnd = 0x9FC00;   // conventional memory below the EBDA area
constexpr uint64_t kHighRam = 0x100000;

[[noreturn]] void fail(const std::string& file, const std::string& why) {
    throw std::runtime_error(file + ": " + why);
}

// An image file whose size was checked once. Later reads must deliver exactly
// the bytes that size promised, so a file changing underneath us is an error.
class ImageFile {
public:
    ImageFile(const std::string& path, uint64_t max_size) : name_(path) {
        std::filesystem::path p;
        try {
            p = std::filesystem::path(std::u8string(path.begin(), path.end()));
        } catch (const std::exception&) {
            fail(name_, "file name is not valid UTF-8");
        }
        // Rejects directories and devices, on which a read could block forever.
        std::error_code ec;
        if (!std::filesystem::is_regular_file(p, ec)) fail(name_, "not found or not a regular file");
        size_ = std::filesystem::file_size(p, ec);
        if (ec) fail(name_, "cannot determine file size");
        if (size_ == 0) fail(name_, "file is empty");
        if (size_ > max_size) fail(name_, "file is too large for guest memory");
        in_.open(p, std::ios::binary);
        if (!in_) fail(name_, "cannot open file");
    }
    uint64_t size() const { return size_; }

    void read(uint64_t offset, uint8_t* dst, uint64_t len) {
        in_.seekg(static_cast<std::streamoff>(offset));
        while (len) {
            // The Windows CRT cannot read 2 GiB or more in one call.
            const auto chunk = static_cast<std::streamsize>(std::min<uint64_t>(len, 16u << 20));
            if (!in_.read(reinterpret_cast<char*>(dst), chunk)) fail(name_, "error reading file");
            dst += chunk;
            len -= static_cast<uint64_t>(chunk);
        }
    }

private:
    std::string name_;
    std::ifstream in_;
    uint64_t size_ = 0;
};

// Destination in guest RAM; callers have already checked the range against RAM.
uint8_t* ram(GuestMemory& mem, uint64_t gpa, uint64_t len) {
    uint8_t* p = mem.translate(gpa, len);
    if (!p) throw std::runtime_error("boot data does not fit in guest memory");
    return p;
}

void require_high_ram(const GuestMemory& mem) {
    if (mem.size() <= layout::kKernelLoad)
        throw std::runtime_error("guest memory is too small; more than 1 MiB is needed");
}

CpuEntry make_entry(GuestMemory& mem) {
    // Selectors 0x10 and 0x18 as Linux expects: flat 4 GiB, 32-bit, ring 0,
    // with the accessed bits already set.
    const uint64_t gdt[4] = {0, 0, 0x00CF9B000000FFFFull, 0x00CF93000000FFFFull};
    std::memcpy(ram(mem, layout::kGdt, sizeof gdt), gdt, sizeof gdt);
    CpuEntry e;
    e.eip = static_cast<uint32_t>(layout::kKernelLoad);
    e.esp = static_cast<uint32_t>(layout::kBootStack);
    e.gdt_base = layout::kGdt;
    e.gdt_limit = sizeof gdt - 1;
    return e;
}

// Little-endian field access within the boot sector / zero page. The setup
// header has the same offsets in both, so one set of constants serves both.
using Page = std::vector<uint8_t>;
template <class T> T get(const Page& p, size_t off) {
    T v;
    std::memcpy(&v, p.data() + off, sizeof v);
    return v;
}
template <class T> void put(Page& p, size_t off, T v) { std::memcpy(p.data() + off, &v, sizeof v); }

enum : size_t {
    // zero page only
    kAcpiRsdpAddr = 0x070, kE820Count = 0x1E8, kE820Table = 0x2D0,
    // setup header
    kHeaderStart = 0x1F1, kSetupSects = 0x1F1, kSysSize = 0x1F4, kVidMode = 0x1FA,
    kBootFlag = 0x1FE, kJump = 0x200, kMagic = 0x202, kVersion = 0x206,
    kTypeOfLoader = 0x210, kLoadFlags = 0x211, kCode32Start = 0x214,
    kRamdiskImage = 0x218, kRamdiskSize = 0x21C, kHeapEndPtr = 0x224,
    kExtLoaderVer = 0x226, kExtLoaderType = 0x227, kCmdLinePtr = 0x228,
    kInitrdAddrMax = 0x22C, kKernelAlignment = 0x230, kRelocatable = 0x234,
    kCmdlineSize = 0x238, kSubarch = 0x23C, kSubarchData = 0x240,
    kPayloadOffset = 0x248, kPayloadLength = 0x24C, kSetupData = 0x250,
    kPrefAddress = 0x258, kInitSize = 0x260,
};
enum : uint8_t { kLoadedHigh = 0x01, kKaslrFlag = 0x02, kKeepSegments = 0x40, kCanUseHeap = 0x80 };

// First byte after the last header field that each protocol version defines.
size_t min_header_end(uint16_t version) {
    if (version >= 0x20F) return 0x26C;
    if (version >= 0x20B) return 0x268;
    if (version >= 0x20A) return 0x264;
    if (version >= 0x209) return 0x258;
    if (version >= 0x208) return 0x250;
    if (version >= 0x207) return 0x248;
    return 0x23C;
}

void add_e820(Page& zp, uint64_t base, uint64_t len, uint32_t type) {
    const size_t at = kE820Table + size_t(zp[kE820Count]++) * 20;
    put(zp, at, base);
    put(zp, at + 8, len);
    put(zp, at + 16, type);
}

}  // namespace

CpuEntry load_linux(GuestMemory& mem, const std::string& kernel,
                    const std::string& initrd, const std::string& cmdline) {
    require_high_ram(mem);
    ImageFile file(kernel, mem.size());
    if (file.size() < 1024) fail(kernel, "too small to be a Linux bzImage");
    Page boot(1024);   // private copy: every check and use below sees the same bytes
    file.read(0, boot.data(), boot.size());

    // --- Setup header ---
    if (get<uint16_t>(boot, kBootFlag) != 0xAA55 || std::memcmp(&boot[kMagic], "HdrS", 4) != 0)
        fail(kernel, "not a Linux bzImage (boot signature missing)");
    const auto version = get<uint16_t>(boot, kVersion);
    if (version < 0x206) fail(kernel, "boot protocol is older than 2.06; use a newer kernel");
    // The header ends where its leading short jump lands. The displacement is
    // signed, which also keeps the end below the next zero-page field (0x290).
    const size_t header_end = kMagic + boot[kJump + 1];
    if (boot[kJump] != 0xEB || boot[kJump + 1] > 0x7F || header_end < min_header_end(version))
        fail(kernel, "setup header is corrupted");
    if (!(boot[kLoadFlags] & kLoadedHigh)) fail(kernel, "zImage kernels are not supported; use a bzImage");

    // --- Protected-mode image ---
    const uint64_t setup_sects = boot[kSetupSects] ? boot[kSetupSects] : 4;
    const uint64_t setup_size = (setup_sects + 1) * 512;
    if (setup_size >= file.size()) fail(kernel, "file is truncated (setup code incomplete)");
    const uint64_t image_size = file.size() - setup_size;
    // syssize is in 16-byte units, rounded up. Extra bytes after it are allowed:
    // signed kernels carry their signature there.
    const uint64_t sys_bytes = uint64_t(get<uint32_t>(boot, kSysSize)) * 16;
    if (sys_bytes == 0) fail(kernel, "setup header is corrupted (kernel size is zero)");
    if (sys_bytes > image_size + 15) fail(kernel, "file is truncated (kernel code incomplete)");
    if (version >= 0x208) {
        const uint64_t payload_end = uint64_t(get<uint32_t>(boot, kPayloadOffset)) +
                                     get<uint32_t>(boot, kPayloadLength);
        if (payload_end > image_size) fail(kernel, "compressed payload lies outside the file");
    }
    const uint64_t load = layout::kKernelLoad;
    if (image_size > mem.size() - load) fail(kernel, "kernel does not fit in guest memory");
    uint64_t kernel_end = load + image_size;

    // The kernel moves itself to runtime_start and needs init_size bytes there
    // before it reads the memory map, so that window must be free RAM.
    const bool relocatable = boot[kRelocatable] != 0;
    const uint64_t align = get<uint32_t>(boot, kKernelAlignment);
    if (relocatable && (align == 0 || (align & (align - 1))))
        fail(kernel, "setup header is corrupted (kernel alignment)");
    if (version >= 0x20A) {
        const auto pref = get<uint64_t>(boot, kPrefAddress);
        const uint64_t init_size = get<uint32_t>(boot, kInitSize);
        if (init_size == 0) fail(kernel, "setup header is corrupted (init_size is zero)");
        // Checking pref first keeps the sums below far from overflow.
        if (pref > mem.size()) fail(kernel, "guest memory is too small for this kernel");
        uint64_t start = pref;
        if (relocatable) start = (std::max(pref, load) + align - 1) & ~(align - 1);
        if (start + init_size > mem.size())
            fail(kernel, "guest memory is too small for this kernel; it needs at least " +
                             std::to_string((start + init_size + (1u << 20) - 1) >> 20) + " MiB");
        kernel_end = std::max(kernel_end, start + init_size);
    }

    // --- Command line ---
    const uint64_t cmdline_room = kLowRamEnd - layout::kCmdline - 1;
    const uint64_t cmdline_max = std::min<uint64_t>(get<uint32_t>(boot, kCmdlineSize), cmdline_room);
    if (cmdline.size() > cmdline_max)
        throw std::runtime_error("kernel command line is too long: " + kernel + " accepts at most " +
                                 std::to_string(cmdline_max) + " bytes");
    if (cmdline.find('\0') != std::string::npos)
        throw std::runtime_error("kernel command line contains a zero byte");

    // --- Initrd: as high as possible, page aligned, clear of the kernel ---
    uint64_t initrd_at = 0, initrd_size = 0;
    if (!initrd.empty()) {
        ImageFile rd(initrd, mem.size());
        initrd_size = rd.size();
        // initrd_addr_max is the last usable byte, not the end.
        const uint64_t limit = std::min<uint64_t>(mem.size(), uint64_t(get<uint32_t>(boot, kInitrdAddrMax)) + 1);
        if (initrd_size > limit || ((limit - initrd_size) & ~(kPage - 1)) < kernel_end)
            fail(initrd, "initrd does not fit in guest memory next to the kernel");
        initrd_at = (limit - initrd_size) & ~(kPage - 1);
        rd.read(0, ram(mem, initrd_at, initrd_size), initrd_size);
    }

    file.read(setup_size, ram(mem, load, image_size), image_size);
    std::memcpy(ram(mem, layout::kCmdline, cmdline.size() + 1), cmdline.c_str(), cmdline.size() + 1);

    // --- Zero page: all zero except the setup header and what we fill in ---
    Page zp(kPage);
    std::copy(boot.begin() + kHeaderStart, boot.begin() + header_end, zp.begin() + kHeaderStart);
    put<uint16_t>(zp, kVidMode, 0xFFFF);          // "normal"
    zp[kTypeOfLoader] = 0xFF;                     // no assigned loader ID
    zp[kExtLoaderVer] = zp[kExtLoaderType] = 0;
    // KEEP_SEGMENTS off: the kernel may reload segments from our GDT.
    zp[kLoadFlags] = uint8_t((zp[kLoadFlags] & ~(kKeepSegments | kKaslrFlag)) | kCanUseHeap);
    put<uint16_t>(zp, kHeapEndPtr, 0xE000 - 0x200);   // heap ends at zero page + 0xE000
    put(zp, kCode32Start, uint32_t(load));
    put(zp, kRamdiskImage, uint32_t(initrd_at));
    put(zp, kRamdiskSize, uint32_t(initrd_size));
    put(zp, kCmdLinePtr, uint32_t(layout::kCmdline));
    // Loader-owned fields: never pass on pointers that came from the file.
    if (version >= 0x207) {
        put<uint32_t>(zp, kSubarch, 0);           // standard PC
        put<uint64_t>(zp, kSubarchData, 0);
    }
    if (version >= 0x209) put<uint64_t>(zp, kSetupData, 0);
    if (version >= 0x20E) put(zp, kAcpiRsdpAddr, layout::kAcpiTables);
    add_e820(zp, 0, kLowRamEnd, 1);
    add_e820(zp, kLowRamEnd, kHighRam - kLowRamEnd, 2);
    add_e820(zp, kHighRam, mem.size() - kHighRam, 1);
    std::memcpy(ram(mem, layout::kBootParams, zp.size()), zp.data(), zp.size());

    CpuEntry e = make_entry(mem);
    e.esi = static_cast<uint32_t>(layout::kBootParams);
    return e;   // EBX stays 0; the core zeroes EBP and EDI
}

CpuEntry load_flat(GuestMemory& mem, const std::string& image) {
    require_high_ram(mem);
    ImageFile file(image, mem.size() - layout::kKernelLoad);
    file.read(0, ram(mem, layout::kKernelLoad, file.size()), file.size());
    CpuEntry e = make_entry(mem);
    e.ebx = static_cast<uint32_t>(mem.size());   // kMaxRam is below 4 GiB
    return e;
}

}  // namespace vw

// ACPI tables describing the fixed machine in layout.h.
#include <concepts>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string_view>
#include <vector>

#include "vw/boot.h"
#include "vw/layout.h"

namespace vw {
namespace {

using Bytes = std::vector<uint8_t>;

template <std::integral T> void append(Bytes& b, T v) {
    for (size_t i = 0; i < sizeof v; ++i) b.push_back(uint8_t(uint64_t(v) >> (8 * i)));
}
template <std::integral T> void put(Bytes& b, size_t off, T v) {
    for (size_t i = 0; i < sizeof v; ++i) b.at(off + i) = uint8_t(uint64_t(v) >> (8 * i));
}
void append(Bytes& b, std::string_view s) { b.insert(b.end(), s.begin(), s.end()); }
void append(Bytes& b, const Bytes& s) { b.insert(b.end(), s.begin(), s.end()); }

// Value that makes the bytes [0, len) sum to zero.
uint8_t checksum(const Bytes& b, size_t len) {
    uint8_t sum = 0;
    for (size_t i = 0; i < len; ++i) sum = uint8_t(sum + b[i]);
    return uint8_t(-sum);
}

Bytes table(std::string_view signature, uint8_t revision) {
    Bytes t;
    append(t, signature);
    append(t, uint32_t(0));    // length, set by finish()
    append(t, revision);
    append(t, uint8_t(0));     // checksum, set by finish()
    append(t, "VWILL ");
    append(t, "VIRTWILL");
    append(t, uint32_t(1));    // OEM revision
    append(t, "VWIL");         // creator
    append(t, uint32_t(1));
    return t;
}
Bytes finish(Bytes t) {
    put(t, 4, uint32_t(t.size()));
    t[9] = checksum(t, t.size());
    return t;
}

// --- AML ---

// PkgLength counts its own bytes: one byte holds up to 63, otherwise the lead
// byte carries the low 4 bits and the number of following bytes.
Bytes with_pkg_length(const Bytes& body) {
    Bytes out;
    if (body.size() + 1 < 64) {
        out.push_back(uint8_t(body.size() + 1));
    } else {
        unsigned extra = 1;
        while (body.size() + 1 + extra >= (size_t(1) << (4 + 8 * extra))) ++extra;
        const size_t len = body.size() + 1 + extra;
        out.push_back(uint8_t(extra << 6 | (len & 0xF)));
        for (unsigned i = 0; i < extra; ++i) out.push_back(uint8_t(len >> (4 + 8 * i)));
    }
    append(out, body);
    return out;
}
Bytes aml_byte(uint8_t v) { return {0x0A, v}; }
Bytes aml_name(std::string_view name, const Bytes& value) {
    Bytes b{0x08};
    append(b, name);
    append(b, value);
    return b;
}

Bytes make_dsdt() {
    // Name (\_S5, Package () {5, 5, 0, 0}): SLP_TYP for PM1a and PM1b, reserved.
    Bytes types{4};
    append(types, aml_byte(layout::kS5SleepType));
    append(types, aml_byte(layout::kS5SleepType));
    append(types, Bytes{0x00, 0x00});                      // ZeroOp twice
    Bytes s5{0x12};
    append(s5, with_pkg_length(types));

    // COM1 resources: IO (Decode16, 0x3F8, 0x3F8, 1, 8), IRQNoFlags () {4}.
    Bytes res{0x47, 0x01};
    append(res, layout::kCom1);
    append(res, layout::kCom1);
    append(res, Bytes{0x01, 0x08, 0x22});
    append(res, uint16_t(1u << layout::kGsiCom1));
    append(res, Bytes{0x79, 0x00});                        // end tag, checksum unused
    Bytes sized = aml_byte(uint8_t(res.size()));
    append(sized, res);
    Bytes crs{0x11};
    append(crs, with_pkg_length(sized));

    Bytes com1;
    append(com1, "COM1");
    append(com1, aml_name("_HID", {0x0C, 0x41, 0xD0, 0x05, 0x01}));   // EisaId ("PNP0501")
    append(com1, aml_name("_UID", {0x01}));                           // OneOp
    append(com1, aml_name("_CRS", crs));
    Bytes scope;
    append(scope, "\\_SB_");
    append(scope, Bytes{0x5B, 0x82});                      // DeviceOp
    append(scope, with_pkg_length(com1));

    Bytes t = table("DSDT", 2);
    append(t, aml_name("\\_S5_", s5));
    t.push_back(0x10);                                     // ScopeOp
    append(t, with_pkg_length(scope));
    return finish(t);
}

// Generic Address Structure for an I/O port block.
void put_gas(Bytes& t, size_t off, uint16_t port, uint8_t bits, uint8_t access) {
    t[off] = 1;                 // system I/O
    t[off + 1] = bits;
    t[off + 3] = access;        // 2 = word, 3 = dword
    put(t, off + 4, uint64_t(port));
}

Bytes make_fadt(uint32_t facs, uint32_t dsdt) {
    Bytes t = table("FACP", 6);
    t.resize(276);              // everything not set below is zero, meaning absent
    put(t, 36, facs);
    put(t, 40, dsdt);
    put(t, 46, uint16_t(layout::kGsiSci));
    // SMI_CMD (48) stays 0: the machine is always in ACPI mode.
    put(t, 56, uint32_t(layout::kPm1aEvt));
    put(t, 64, uint32_t(layout::kPm1aCnt));
    put(t, 76, uint32_t(layout::kPmTimer));
    t[88] = 4;                  // PM1_EVT_LEN
    t[89] = 2;                  // PM1_CNT_LEN
    t[91] = 4;                  // PM_TMR_LEN
    put(t, 96, uint16_t(101));  // C2 latency above 100 and
    put(t, 98, uint16_t(1001)); // C3 latency above 1000 mean "not supported"
    // Boot flags: LEGACY_DEVICES (COM1) and VGA Not Present. The 8042 bit is
    // clear (none), and so is "CMOS RTC Not Present" (there is one).
    put(t, 109, uint16_t(1 << 0 | 1 << 2));
    // WBINVD, PROC_C1 (HLT), no fixed power or sleep button (the bits mean "not
    // a fixed button"), RTC wake not in fixed registers, 32-bit PM timer.
    put(t, 112, uint32_t(1 << 0 | 1 << 2 | 1 << 4 | 1 << 5 | 1 << 6 | 1 << 8));
    put(t, 132, uint64_t(facs));
    put(t, 140, uint64_t(dsdt));
    put_gas(t, 148, layout::kPm1aEvt, 32, 2);
    put_gas(t, 172, layout::kPm1aCnt, 16, 2);
    put_gas(t, 208, layout::kPmTimer, 32, 3);
    return finish(t);
}

Bytes make_facs() {
    Bytes t;                    // has no standard header and no checksum
    append(t, "FACS");
    append(t, uint32_t(64));
    t.resize(64);
    t[32] = 2;                  // version
    return t;
}

Bytes make_madt(unsigned cpus) {
    Bytes t = table("APIC", 5);
    append(t, uint32_t(layout::kLocalApicBase));
    append(t, uint32_t(1));     // PCAT_COMPAT: an 8259 pair exists and must be masked
    for (unsigned i = 0; i < cpus; ++i) {
        append(t, Bytes{0, 8, uint8_t(i), uint8_t(i)});    // CPU: UID, APIC ID
        append(t, uint32_t(1));                            // enabled
    }
    append(t, Bytes{1, 12, layout::kIoApicId, 0});
    append(t, uint32_t(layout::kIoApicBase));
    append(t, uint32_t(0));                                // first GSI
    append(t, Bytes{2, 10, 0, 0});                         // ISA IRQ 0 -> GSI 2
    append(t, uint32_t(layout::kGsiPit));
    append(t, uint16_t(0x5));                              // edge, active high
    append(t, Bytes{2, 10, 0, uint8_t(layout::kGsiSci)});  // SCI, identity mapped
    append(t, uint32_t(layout::kGsiSci));
    append(t, uint16_t(0xD));                              // level, active high
    return finish(t);
}

}  // namespace

void write_acpi_tables(GuestMemory& mem, unsigned cpus) {
    constexpr uint64_t kEnd = 0x100000;
    uint8_t* area = mem.translate(layout::kAcpiTables, kEnd - layout::kAcpiTables);
    if (!area) throw std::runtime_error("guest memory is too small for the ACPI tables");
    std::memset(area, 0, kEnd - layout::kAcpiTables);

    uint64_t next = layout::kAcpiTables + 64;   // the RSDP comes first
    auto place = [&](const Bytes& t) {
        const uint64_t at = next;
        if (t.size() > kEnd - at || !mem.write(at, t.data(), t.size()))
            throw std::runtime_error("ACPI tables do not fit in their memory area");
        next = (at + t.size() + 63) & ~uint64_t(63);   // the FACS needs 64-byte alignment
        return uint32_t(at);
    };
    const uint32_t facs = place(make_facs());
    const uint32_t dsdt = place(make_dsdt());
    const uint32_t fadt = place(make_fadt(facs, dsdt));
    const uint32_t madt = place(make_madt(cpus));

    Bytes rsdt = table("RSDT", 1), xsdt = table("XSDT", 1);
    for (uint32_t t : {fadt, madt}) {
        append(rsdt, t);
        append(xsdt, uint64_t(t));
    }
    const uint32_t rsdt_at = place(finish(rsdt));
    const uint32_t xsdt_at = place(finish(xsdt));

    Bytes rsdp;
    append(rsdp, "RSD PTR ");
    rsdp.push_back(0);
    append(rsdp, "VWILL ");
    rsdp.push_back(2);          // revision
    append(rsdp, rsdt_at);
    append(rsdp, uint32_t(36));
    append(rsdp, uint64_t(xsdt_at));
    append(rsdp, uint32_t(0));  // extended checksum and reserved
    rsdp[8] = checksum(rsdp, 20);    // ACPI 1.0 part first; the other covers it
    rsdp[32] = checksum(rsdp, 36);
    mem.write(layout::kAcpiTables, rsdp.data(), rsdp.size());
}

}  // namespace vw

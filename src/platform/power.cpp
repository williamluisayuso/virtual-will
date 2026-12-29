#include "legacy_devices.h"
#include "vw/layout.h"

namespace vw::platform {
namespace {

constexpr uint64_t kPmTimerHz = 3579545;
constexpr uint16_t kSciEn = 1, kSlpEn = 1 << 13;
constexpr uint16_t kGblRls = 1 << 2;
// Timer, global lock, power button, sleep button and RTC.
constexpr uint16_t kPm1Events = 0x0721;

}  // namespace

void Pm1::attach(Bus& bus) {
    bus.add_pio(layout::kPm1aEvt, 4, this);
    bus.add_pio(layout::kPm1aCnt, 2, this);
}

uint8_t Pm1::read8(uint16_t port) {
    const unsigned shift = (port & 1) * 8;
    switch (port & ~1) {
        // Nothing here raises a fixed event, so the status is always clear.
        case layout::kPm1aEvt: return 0;
        case layout::kPm1aEvt + 2: return uint8_t(enable_ >> shift);
        default: return uint8_t((control_ | kSciEn) >> shift);  // always in ACPI mode
    }
}

void Pm1::write8(uint16_t port, uint8_t v) {
    const unsigned shift = (port & 1) * 8;
    auto merge = [&](uint16_t old) {
        return uint16_t((old & ~(0xFF << shift)) | v << shift);
    };
    if (port < layout::kPm1aEvt + 2) return;  // write 1 to clear, already clear
    if (port < layout::kPm1aCnt) {
        enable_ = merge(enable_) & kPm1Events;
        return;
    }
    const uint16_t c = merge(control_);
    control_ = c & ~(kSlpEn | kGblRls);  // both are write-only
    // SLP_EN and SLP_TYP share the high byte, so byte writes work too.
    if ((c & kSlpEn) && (c >> 10 & 7) == layout::kS5SleepType) ctl_.request_stop(0);
}

void PmTimer::attach(Bus& bus) { bus.add_pio(layout::kPmTimer, 4, this); }

uint32_t PmTimer::pio_read(uint16_t port, unsigned) {
    // Sampled once, so the bytes of one access belong together.
    return uint32_t(clock_.ticks(kPmTimerHz)) >> ((port & 3) * 8);
}

void ResetPorts::attach(Bus& bus) {
    bus.add_pio(0x60, 1, this);
    bus.add_pio(0x64, 1, this);
    // One byte only: dword accesses at 0xCF8 are PCI configuration probes.
    bus.add_pio(0xCF9, 1, this);
    bus.add_pio(layout::kDebugExit, 4, this);  // guests may use a 32-bit write
}

uint8_t ResetPorts::read8(uint16_t port) {
    // 0x60 and 0x64 float high like a missing keyboard controller. Linux gives
    // up after a bounded number of reads and reports that there is none.
    return port == 0xCF9 ? cf9_ : 0xFF;
}

void ResetPorts::write8(uint16_t port, uint8_t v) {
    // There is no reboot yet, so a reset ends the VM.
    if (port == 0x64) {
        if (v == 0xFE) ctl_.request_stop(0);  // pulse the CPU reset line
    } else if (port == 0xCF9) {
        cf9_ = v & 0x0A;                      // reset type; the trigger reads as 0
        if (v & 0x04) ctl_.request_stop(0);
    } else if (port == layout::kDebugExit) {
        ctl_.request_stop(v);
    }
}

}  // namespace vw::platform

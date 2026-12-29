// MC146818 clock and CMOS memory.
//
// The clock always shows the host's UTC time; guest writes to it are ignored.
// Periodic, alarm and update interrupts are not implemented: their enable bits
// in status B can be set but IRQ 8 never fires. Status C still reports the
// update-ended flag for guests that poll it.
#include <algorithm>
#include "legacy_devices.h"

namespace vw::platform {
namespace {

enum : uint8_t {
    kSeconds = 0, kMinutes = 2, kHours = 4, kWeekday = 6, kDay = 7, kMonth = 8, kYear = 9,
    kStatusA = 0x0A, kStatusB = 0x0B, kStatusC = 0x0C, kStatusD = 0x0D, kCentury = 0x32,
};
constexpr uint8_t kSet = 0x80, kBinary = 0x04, k24Hour = 0x02;  // status B
constexpr uint64_t kSecond = 10'000'000;                        // FILETIME units

uint64_t host_time() {
    FILETIME ft;
    GetSystemTimePreciseAsFileTime(&ft);
    return uint64_t(ft.dwHighDateTime) << 32 | ft.dwLowDateTime;
}

}  // namespace

Rtc::Rtc(uint64_t ram_size) : flags_read_second_(host_time() / kSecond) {
    ram_[kStatusA] = 0x26;  // 32768 Hz time base, 1024 Hz periodic rate
    ram_[kStatusB] = k24Hour;
    auto put16 = [&](unsigned at, uint64_t v) {
        v = std::min<uint64_t>(v, 0xFFFF);
        ram_[at] = uint8_t(v);
        ram_[at + 1] = uint8_t(v >> 8);
    };
    auto above = [&](uint64_t limit) { return ram_size > limit ? ram_size - limit : 0; };
    put16(0x15, 640);                       // base memory, KiB
    put16(0x17, above(1ull << 20) >> 10);   // extended memory, KiB
    put16(0x30, above(1ull << 20) >> 10);
    put16(0x34, above(16ull << 20) >> 16);  // above 16 MiB, 64 KiB units
}

void Rtc::attach(Bus& bus) { bus.add_pio(0x70, 2, this); }

uint8_t Rtc::read8(uint16_t port) {
    return port == 0x70 ? 0xFF : read_cmos();  // the index port is write-only
}

void Rtc::write8(uint16_t port, uint8_t v) {
    if (port == 0x70) {
        index_ = v & 0x7F;  // bit 7 masks NMI, which this machine never raises
        return;
    }
    switch (index_) {
        case kSeconds: case kMinutes: case kHours: case kWeekday: case kDay:
        case kMonth: case kYear: case kCentury: case kStatusC: case kStatusD:
            return;
        case kStatusA:
            v &= 0x7F;  // update-in-progress is read-only
            break;
    }
    ram_[index_] = v;
}

uint8_t Rtc::encode(unsigned v) const {
    return uint8_t(ram_[kStatusB] & kBinary ? v : v / 10 << 4 | v % 10);
}

uint8_t Rtc::read_cmos() {
    const uint64_t t = host_time();
    const FILETIME ft{DWORD(t), DWORD(t >> 32)};
    SYSTEMTIME now{};
    FileTimeToSystemTime(&ft, &now);
    switch (index_) {
        case kSeconds: return encode(now.wSecond);
        case kMinutes: return encode(now.wMinute);
        case kHours: {
            if (ram_[kStatusB] & k24Hour) return encode(now.wHour);
            const unsigned h = now.wHour % 12;
            return uint8_t(encode(h ? h : 12) | (now.wHour >= 12 ? 0x80 : 0));
        }
        case kWeekday: return encode(now.wDayOfWeek + 1u);
        case kDay: return encode(now.wDay);
        case kMonth: return encode(now.wMonth);
        case kYear: return encode(now.wYear % 100u);
        case kCentury: return encode(now.wYear / 100u);
        case kStatusA: {
            // Set for the last 2 ms of each second, as on hardware. Being driven
            // by time, it ends both a wait for "set" and a wait for "clear".
            const bool updating = !(ram_[kStatusB] & kSet) && t % kSecond >= kSecond - 20'000;
            return uint8_t(ram_[kStatusA] | (updating ? 0x80 : 0));
        }
        case kStatusC: {  // reading clears the flag
            const bool ended = t / kSecond != flags_read_second_;
            flags_read_second_ = t / kSecond;
            return ended ? 0x10 : 0;
        }
        case kStatusD: return 0x80;  // battery good
        default: return ram_[index_];
    }
}

}  // namespace vw::platform

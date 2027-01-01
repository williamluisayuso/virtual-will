#pragma once
// Fixed machine layout. Every component uses these constants.
#include <cstdint>

namespace vw::layout {

inline constexpr uint64_t kMinRam        = 16ull << 20;
inline constexpr uint64_t kMaxRam        = 3ull << 30;    // keeps RAM below MMIO

// MMIO
inline constexpr uint64_t kVirtioBlkBase = 0xD0000000;    // one 4 KiB page
inline constexpr uint64_t kVirtioNetBase = 0xD0001000;    // the next page
inline constexpr uint64_t kVirtioGpuBase = 0xD0002000;
inline constexpr uint64_t kKeyboardBase  = 0xD0003000;
inline constexpr uint64_t kTabletBase    = 0xD0004000;
inline constexpr uint64_t kSoundBase     = 0xD0005000;
inline constexpr uint64_t kVirtioSize    = 0x1000;
inline constexpr uint64_t kIoApicBase    = 0xFEC00000;
inline constexpr uint64_t kIoApicSize    = 0x1000;
inline constexpr uint64_t kLocalApicBase = 0xFEE00000;    // emulated by Windows

// Global system interrupts (IOAPIC pins). ISA IRQ0 is routed to GSI 2.
inline constexpr unsigned kGsiPit    = 2;
inline constexpr unsigned kGsiCom1   = 4;
inline constexpr unsigned kGsiVirtio = 5;    // edge-triggered, active high
inline constexpr unsigned kGsiVirtioNet = 6; // likewise
inline constexpr unsigned kGsiVirtioGpu = 7;
inline constexpr unsigned kGsiKeyboard = 10;
inline constexpr unsigned kGsiTablet  = 11;
inline constexpr unsigned kGsiSound   = 12;
inline constexpr unsigned kGsiRtc    = 8;
inline constexpr unsigned kGsiSci    = 9;    // level-triggered, active high
inline constexpr unsigned kIoApicPins = 24;
inline constexpr uint8_t  kIoApicId   = 8;    // CPUs have 0 to 7
inline constexpr unsigned kMaxCpus    = 8;

// Size of the virtual screen in pixels.
inline constexpr uint32_t kScreenWidth = 1280, kScreenHeight = 800;

// I/O ports
inline constexpr uint16_t kCom1       = 0x3F8;
inline constexpr uint16_t kDebugExit  = 0xF4;  // write v: VM exits with code v & 0xFF
inline constexpr uint16_t kPm1aEvt    = 0x600; // 4 bytes: status(2), enable(2)
inline constexpr uint16_t kPm1aCnt    = 0x604; // 2 bytes
inline constexpr uint16_t kPmTimer    = 0x608; // 4 bytes, 3.579545 MHz, 32-bit
inline constexpr uint8_t  kS5SleepType = 5;    // PM1a_CNT SLP_TYP for power off

// Low guest memory used by loaders
inline constexpr uint64_t kGdt        = 0x500;
inline constexpr uint64_t kBootParams = 0x7000;   // Linux zero page
inline constexpr uint64_t kBootStack  = 0x7000;   // initial ESP, grows down
inline constexpr uint64_t kCmdline    = 0x20000;
inline constexpr uint64_t kAcpiTables = 0xE0000;  // RSDP here, up to 0xFFFFF
inline constexpr uint64_t kKernelLoad = 0x100000;

}  // namespace vw::layout

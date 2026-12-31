#pragma once
// The Linux input event codes that Virtual Will uses.
#include <cstdint>

namespace vw::evdev {

inline constexpr uint16_t kSyn = 0, kKey = 1, kRel = 2, kAbs = 3, kLed = 0x11, kRep = 0x14;   // types

inline constexpr uint16_t kRelHWheel = 6, kRelWheel = 8;
inline constexpr uint16_t kAbsX = 0, kAbsY = 1;
inline constexpr int32_t kAbsMax = 32767;   // tablet positions run from 0 to this
inline constexpr uint16_t kLastKey = 248;
inline constexpr uint16_t kKeyPower = 116;
inline constexpr uint16_t kButtonLeft = 0x110, kButtonRight = 0x111, kButtonMiddle = 0x112,
                          kButtonSide = 0x113, kButtonExtra = 0x114;

}  // namespace vw::evdev

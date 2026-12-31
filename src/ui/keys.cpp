#include "keys.h"

namespace vw::ui {

uint16_t linux_key(WPARAM vk, LPARAM lparam) {
    // Windows swaps the extended flag of these two.
    if (vk == VK_PAUSE) return 119;
    if (vk == VK_NUMLOCK) return 69;
    const unsigned scan = unsigned(lparam >> 16) & 0xFF;
    if (!(lparam & (1 << 24))) {
        // Linux numbered its keys after these scan codes.
        if (scan >= 1 && scan <= 0x53) return uint16_t(scan);
        switch (scan) {
        case 0x54: return 99;    // Alt+Print Screen
        case 0x56: return 86;    // the key beside left Shift, < and >
        case 0x57: return 87;    // F11
        case 0x58: return 88;    // F12
        case 0x70: return 93;    // Japanese keys
        case 0x73: return 89;
        case 0x79: return 92;
        case 0x7B: return 94;
        case 0x7D: return 124;
        case 0x7E: return 121;   // Brazilian keypad
        }
        if (scan >= 0x64 && scan <= 0x6E) return uint16_t(183 + scan - 0x64);   // F13 to F23
        return 0;
    }
    switch (scan) {
    case 0x10: return 165;   // previous track
    case 0x19: return 163;   // next track
    case 0x1C: return 96;    // keypad Enter
    case 0x1D: return 97;    // right Ctrl
    case 0x20: return 113;   // mute
    case 0x22: return 164;   // play
    case 0x24: return 166;   // stop
    case 0x2E: return 114;   // volume down
    case 0x30: return 115;   // volume up
    case 0x35: return 98;    // keypad /
    case 0x36: return 54;    // right Shift
    case 0x37: return 99;    // Print Screen
    case 0x38: return 100;   // AltGr
    case 0x47: return 102;   // Home
    case 0x48: return 103;   // up
    case 0x49: return 104;   // Page Up
    case 0x4B: return 105;   // left
    case 0x4D: return 106;   // right
    case 0x4F: return 107;   // End
    case 0x50: return 108;   // down
    case 0x51: return 109;   // Page Down
    case 0x52: return 110;   // Insert
    case 0x53: return 111;   // Delete
    case 0x5B: return 125;   // Windows keys
    case 0x5C: return 126;
    case 0x5D: return 127;   // menu
    default: return 0;
    }
}

}  // namespace vw::ui

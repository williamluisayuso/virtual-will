#pragma once
// Private to src/ui: Windows key messages to Linux key codes. The guest applies
// its own keyboard layout, so only the position of a key matters.
#include <windows.h>
#include <cstdint>

namespace vw::ui {

// wParam and lParam of a WM_(SYS)KEYDOWN or KEYUP message. 0: no such key.
uint16_t linux_key(WPARAM vk, LPARAM lparam);

}  // namespace vw::ui

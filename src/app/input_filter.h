#pragma once
// Private to src/app: the pure logic behind interactive keyboard input.
#include <cstddef>
#include <cstdint>
#include <vector>

namespace vw::detail {

// Recognizes Ctrl+A X (quit) and Ctrl+A Ctrl+A (one Ctrl+A). Ctrl+A followed by
// anything else passes both through, so no typing is lost.
class EscapeFilter {
public:
    // Appends what the guest should receive to out. Returns true on quit;
    // the rest of the input is then dropped.
    bool feed(const uint8_t* data, size_t len, std::vector<uint8_t>& out) {
        for (size_t i = 0; i < len; ++i) {
            uint8_t c = data[i];
            if (!pending_) {
                if (c == kCtrlA) pending_ = true;
                else out.push_back(c);
                continue;
            }
            pending_ = false;
            if (c == 'x' || c == 'X') return true;
            out.push_back(kCtrlA);
            if (c != kCtrlA) out.push_back(c);
        }
        return false;
    }

private:
    static constexpr uint8_t kCtrlA = 0x01;
    bool pending_ = false;   // a Ctrl+A is waiting for the next key
};

// UTF-16 to UTF-8, one unit at a time: the console delivers a surrogate pair as
// two key events. Unpaired surrogates become U+FFFD.
class Utf8Encoder {
public:
    void feed(char16_t unit, std::vector<uint8_t>& out) {
        if (unit >= 0xDC00 && unit <= 0xDFFF) {
            uint32_t cp = high_ ? 0x10000 + ((uint32_t(high_) - 0xD800) << 10) + (unit - 0xDC00)
                                : kReplacement;
            high_ = 0;
            encode(cp, out);
            return;
        }
        if (high_) encode(kReplacement, out);
        high_ = 0;
        if (unit >= 0xD800 && unit <= 0xDBFF) high_ = unit;
        else encode(unit, out);
    }

private:
    static constexpr uint32_t kReplacement = 0xFFFD;
    static void encode(uint32_t cp, std::vector<uint8_t>& out) {
        auto tail = [&](int shift) { out.push_back(uint8_t(0x80 | ((cp >> shift) & 0x3F))); };
        if (cp < 0x80) {
            out.push_back(uint8_t(cp));
        } else if (cp < 0x800) {
            out.push_back(uint8_t(0xC0 | (cp >> 6)));
            tail(0);
        } else if (cp < 0x10000) {
            out.push_back(uint8_t(0xE0 | (cp >> 12)));
            tail(6);
            tail(0);
        } else {
            out.push_back(uint8_t(0xF0 | (cp >> 18)));
            tail(12);
            tail(6);
            tail(0);
        }
    }
    char16_t high_ = 0;
};

}  // namespace vw::detail

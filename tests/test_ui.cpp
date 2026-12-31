// Unit tests for src/ui, with a window that is never shown.
#include <windows.h>

#include <atomic>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>
#include "../src/ui/keys.h"
#include "check.h"
#include "vw/evdev.h"
#include "vw/layout.h"
#include "vw/ui.h"

using namespace vw;
using namespace vw::evdev;

namespace {

struct Inbox {
    std::mutex m;
    std::vector<InputEvent> keys, tablet;
    std::atomic<int> quits{0};
    Window::Handlers handlers() {
        return {[this](const InputEvent* e, size_t n) { std::lock_guard l(m); keys.insert(keys.end(), e, e + n); },
                [this](const InputEvent* e, size_t n) { std::lock_guard l(m); tablet.insert(tablet.end(), e, e + n); },
                [this] { ++quits; }};
    }
};
bool same(const std::vector<InputEvent>& a, const std::vector<InputEvent>& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (a[i].type != b[i].type || a[i].code != b[i].code || a[i].value != b[i].value) return false;
    return true;
}

HWND find() {
    HWND h = nullptr;
    while ((h = FindWindowExW(nullptr, h, L"VirtualWillScreen", nullptr))) {
        DWORD pid = 0;
        GetWindowThreadProcessId(h, &pid);
        if (pid == GetCurrentProcessId()) return h;
    }
    return nullptr;
}
LPARAM key_param(unsigned scan, bool ext, bool down) {
    return LPARAM(1 | scan << 16 | unsigned(ext) << 24 | (down ? 0u : 0xC0000000u));
}
LPARAM at(int x, int y) { return MAKELPARAM(x, y); }

std::vector<uint32_t> grab(HWND h, int& w, int& height) {
    RECT r;
    GetClientRect(h, &r);
    w = r.right, height = r.bottom;
    BITMAPINFO info{};
    info.bmiHeader = {sizeof(BITMAPINFOHEADER), w, -height, 1, 32, BI_RGB, 0, 0, 0, 0, 0};
    void* bits = nullptr;
    HDC dc = CreateCompatibleDC(nullptr);
    HBITMAP b = CreateDIBSection(nullptr, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
    HGDIOBJ old = SelectObject(dc, b);
    SendMessageW(h, WM_PRINTCLIENT, WPARAM(dc), PRF_CLIENT);
    GdiFlush();
    auto* p = static_cast<uint32_t*>(bits);
    std::vector<uint32_t> out(p, p + size_t(w) * size_t(height));
    SelectObject(dc, old);
    DeleteObject(b);
    DeleteDC(dc);
    return out;
}

void key_table() {
    // Every ordinary key keeps its number, and no two keys share one.
    std::vector<int> seen(256);
    for (unsigned scan = 0; scan < 256; ++scan)
        for (bool ext : {false, true}) {
            const uint16_t c = ui::linux_key(0xFF, key_param(scan, ext, true));
            CHECK(c <= kLastKey);
            if (c && !(scan == 0x54 && !ext) && !(scan == 0x36 && ext)) ++seen[c];
            if (!ext && scan && scan <= 0x53) CHECK(c == scan);
        }
    seen[69] += ui::linux_key(VK_NUMLOCK, key_param(0x45, true, true)) == 69 ? 0 : 9;
    CHECK(ui::linux_key(VK_PAUSE, key_param(0x45, false, true)) == 119);
    for (int n : seen) CHECK(n <= 1);
    CHECK(ui::linux_key(0xFF, key_param(0x56, false, true)) == 86);    // < > on Spanish keyboards
    CHECK(ui::linux_key(0xFF, key_param(0x27, false, true)) == 39);    // the N with a tilde
    CHECK(ui::linux_key(VK_MENU, key_param(0x38, true, true)) == 100); // AltGr
}

void input() {
    auto w = Window::create(false);
    HWND h = find();
    CHECK(h != nullptr);
    if (!h) return;
    Inbox in;
    SendMessageW(h, WM_KEYDOWN, 'A', key_param(30, false, true));      // nobody is connected
    SendMessageW(h, WM_KILLFOCUS, 0, 0);
    w->connect(in.handlers());
    auto key = [&](unsigned scan, bool ext, bool down, WPARAM vk = 0xFF, UINT m = 0) {
        SendMessageW(h, m ? m : down ? WM_KEYDOWN : WM_KEYUP, vk, key_param(scan, ext, down));
    };
    auto keys = [&](std::vector<InputEvent> want) {
        std::lock_guard l(in.m);
        CHECK(same(std::exchange(in.keys, {}), want));
    };
    key(30, false, true); key(30, false, true); key(30, false, false); key(30, false, false);
    keys({{kKey, 30, 1}, {kKey, 30, 0}});                              // Windows' own repeats are dropped
    key(62, false, true, VK_F4, WM_SYSKEYDOWN); key(62, false, false, VK_F4, WM_SYSKEYUP);
    keys({{kKey, 62, 1}, {kKey, 62, 0}});                              // Alt+F4 belongs to the guest
    CHECK(IsWindow(h));
    key(0x37, true, false, VK_SNAPSHOT);
    keys({{kKey, 99, 1}, {kKey, 99, 0}});
    key(42, false, true); key(29, false, true);
    SendMessageW(h, WM_KILLFOCUS, 0, 0);
    keys({{kKey, 42, 1}, {kKey, 29, 1}, {kKey, 29, 0}, {kKey, 42, 0}});   // nothing stays pressed
    key(29, false, true, VK_CONTROL); key(29, false, false, VK_CONTROL);
    keys({{kKey, 29, 1}, {kKey, 29, 0}});                              // a real Ctrl

    auto tablet = [&](std::vector<InputEvent> want) {
        std::lock_guard l(in.m);
        CHECK(same(std::exchange(in.tablet, {}), want));
    };
    SendMessageW(h, WM_MOUSEMOVE, 0, at(5, 5));
    tablet({});                                                        // no picture yet
    w->set_mode(layout::kScreenWidth, layout::kScreenHeight);
    RECT r;
    GetClientRect(h, &r);
    auto ax = [](int v) { return InputEvent{kAbs, kAbsX, v}; };
    auto ay = [](int v) { return InputEvent{kAbs, kAbsY, v}; };
    if (r.right == int(layout::kScreenWidth) && r.bottom == int(layout::kScreenHeight)) {
        SendMessageW(h, WM_MOUSEMOVE, 0, at(0, 0));
        SendMessageW(h, WM_MOUSEMOVE, 0, at(1279, 799));
        SendMessageW(h, WM_LBUTTONDOWN, 0, at(-50, 5000));             // dragged outside: clamped
        SendMessageW(h, WM_LBUTTONUP, 0, at(0, 0));
        const int x0 = 12, y0 = 20, x1 = 32755, y1 = 32747;            // the middle of the corner pixels
        tablet({ax(x0), ay(y0), ax(x1), ay(y1), ax(x0), ay(y1), {kKey, kButtonLeft, 1}, ax(x0), ay(y0),
                {kKey, kButtonLeft, 0}});
        // Every pixel can be reached exactly: Linux computes value * width / 32768.
        bool exact = true;
        for (int x = 0; x < 1280; ++x) SendMessageW(h, WM_MOUSEMOVE, 0, at(x, 400));
        {
            std::lock_guard l(in.m);
            exact = in.tablet.size() == 2560;
            for (int x = 0; exact && x < 1280; ++x) exact &= in.tablet[size_t(x) * 2].value * 1280 / 32768 == x;
            in.tablet.clear();
        }
        CHECK(exact);
    }
    SendMessageW(h, WM_MOUSEWHEEL, MAKEWPARAM(0, 60), 0);
    tablet({});
    SendMessageW(h, WM_MOUSEWHEEL, MAKEWPARAM(0, 60), 0);
    SendMessageW(h, WM_MOUSEWHEEL, MAKEWPARAM(0, WORD(-240)), 0);
    tablet({{kRel, kRelWheel, 1}, {kRel, kRelWheel, -2}});

    // The first close asks the guest to switch off.
    SendMessageW(h, WM_CLOSE, 0, 0);
    keys({{kKey, kKeyPower, 1}, {kKey, kKeyPower, 0}});
    wchar_t title[100];
    GetWindowTextW(h, title, 100);
    CHECK(std::wstring(title).find(L"shutting down") != std::wstring::npos && in.quits == 0 && IsWindow(h));
    w->disconnect();
    w->disconnect();
    SendMessageW(h, WM_KEYDOWN, 'A', key_param(30, false, true));
    keys({});
    w.reset();
    CHECK(!IsWindow(h));
}

void picture() {
    auto w = Window::create(false);
    HWND h = find();
    int cw = 0, ch = 0;
    for (uint32_t p : grab(h, cw, ch)) if (p & 0xFFFFFF) { CHECK(false); break; }   // black at first
    const uint32_t W = uint32_t(cw), H = uint32_t(ch);
    std::vector<uint32_t> image(size_t(W) * H);
    for (size_t i = 0; i < image.size(); ++i) image[i] = uint32_t(i * 2654435761u);
    w->set_mode(W, H);
    w->update(0, 0, W, H, image.data(), W);
    auto equal = [&](const std::vector<uint32_t>& a, const std::vector<uint32_t>& b) {
        if (a.size() != b.size()) return false;
        for (size_t i = 0; i < a.size(); ++i) if ((a[i] ^ b[i]) & 0xFFFFFF) return false;
        return true;
    };
    CHECK(equal(grab(h, cw, ch), image));
    const uint32_t patch[6] = {0xFF0000, 0x00FF00, 0, 0x0000FF, 0xFFFFFF, 0};
    w->update(10, 20, 2, 2, patch, 3);
    image[20 * W + 10] = 0xFF0000, image[20 * W + 11] = 0x00FF00, image[21 * W + 10] = 0x0000FF, image[21 * W + 11] = 0xFFFFFF;
    CHECK(equal(grab(h, cw, ch), image));
    // Another shape is scaled, in proportion, with black around it.
    w->set_mode(100, 400);
    const std::vector<uint32_t> red(100 * 400, 0xFF0000);
    w->update(0, 0, 100, 400, red.data(), 100);
    auto g = grab(h, cw, ch);
    CHECK((g[size_t(ch / 2) * W + W / 2] & 0xFFFFFF) == 0xFF0000 && (g[size_t(ch / 2) * W + 5] & 0xFFFFFF) == 0);
    std::vector<uint32_t> pointer(4096, 0x80402010);
    w->set_pointer(pointer.data(), 3, 3);
    w->set_pointer(nullptr, 0, 0);
    w->set_mode(0, 0);
    g = grab(h, cw, ch);
    CHECK((g[size_t(ch / 2) * W + W / 2] & 0xFFFFFF) == 0);
}

// What is really on show, after ordinary painting, when the devices' thread knows
// nothing about display scaling. Needs a display scaled to more than 100% to mean much.
void scaling() {
    auto w = Window::create(false);
    HWND h = find();
    SetWindowPos(h, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    RECT r;
    GetClientRect(h, &r);
    const uint32_t W = uint32_t(r.right), H = uint32_t(r.bottom);
    printf("  display scale %u%%\n", GetDpiForWindow(h) * 100 / 96);
    auto wrong = [&](uint32_t colour) {
        Sleep(300);
        HDC dc = GetDC(h);
        int bad = 0;
        for (uint32_t i = 0; i < 20; ++i)
            for (uint32_t j = 0; j < 20; ++j)
                bad += GetPixel(dc, int((W - 1) * i / 19), int((H - 1) * j / 19)) != COLORREF(colour);
        ReleaseDC(h, dc);
        return bad;
    };
    auto from_device = [&](auto f) {
        std::thread([&] { SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_UNAWARE); f(); }).join();
    };
    from_device([&] { w->set_mode(W, H); });
    CHECK(wrong(0) == 0);
    const std::vector<uint32_t> green(size_t(W) * H, 0x00FF00), white(size_t(W) * H, 0xFFFFFF);
    from_device([&] { w->update(0, 0, W, H, green.data(), W); });
    CHECK(wrong(0x00FF00) == 0);
    // The far corner alone, as when the clock changes.
    from_device([&] { w->update(W - 40, H - 30, 40, 30, white.data(), W); });
    CHECK(wrong(0x00FF00) == 1);
}

void threads() {   // a guest that draws while the user resizes, types and closes
    for (int round = 0; round < 5; ++round) {
        auto w = Window::create(false);
        HWND h = find();
        Inbox in;
        std::atomic<bool> stop{false};
        std::thread guest([&] {
            std::vector<uint32_t> p(640 * 480, 0x123456);
            for (int i = 0; !stop; ++i) {
                if (i % 50 == 0) w->set_mode(i % 100 ? 640 : 320, i % 100 ? 480 : 480);
                w->update(uint32_t(i % 100), uint32_t(i % 200), 200, 200, p.data(), 640);
                if (i % 20 == 0) w->set_pointer(i % 40 ? p.data() : nullptr, 1, 1);
            }
        });
        for (int i = 0; i < 150; ++i) {
            if (i % 10 == 0) i % 20 ? w->disconnect() : w->connect(in.handlers());
            SetWindowPos(h, nullptr, 0, 0, 200 + i * 5, 900 - i * 5, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
            PostMessageW(h, i % 2 ? WM_KEYDOWN : WM_KEYUP, 0xFF, key_param(30, false, i % 2));
            PostMessageW(h, WM_MOUSEMOVE, 0, at(i, i));
            int a, b;
            if (i % 25 == 0) grab(h, a, b);
        }
        stop = true;
        guest.join();
        w->disconnect();
    }
    CHECK(find() == nullptr);
}

}  // namespace

int main() {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    key_table();
    input();
    picture();
    scaling();
    threads();
    return check_summary("ui");
}

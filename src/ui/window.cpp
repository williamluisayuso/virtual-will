// The guest's screen in a window of its own, with keyboard and mouse.
//
// The window lives on its own thread, because Windows delivers messages to the
// thread that created it. Devices call the Screen functions from the vCPU thread.
#include "vw/ui.h"

#include <windows.h>
#include <windowsx.h>

#include <algorithm>
#include <cstring>
#include <future>
#include <mutex>
#include <set>
#include <stdexcept>
#include <thread>
#include <vector>

#include "keys.h"
#include "vw/evdev.h"
#include "vw/layout.h"

namespace vw {
namespace {

using namespace evdev;

constexpr wchar_t kClass[] = L"VirtualWillScreen";
constexpr wchar_t kTitle[] = L"Virtual Will";
constexpr wchar_t kClosingTitle[] = L"Virtual Will - shutting down...";
constexpr UINT kPointerChanged = WM_APP, kQuit = WM_APP + 1, kConnected = WM_APP + 2;
constexpr int kPointerSide = 64;

class HostWindow final : public Window {
public:
    explicit HostWindow(bool visible) {
        std::promise<bool> ready;
        auto created = ready.get_future();
        thread_ = std::thread([this, visible, p = std::move(ready)]() mutable { run(visible, p); });
        if (!created.get()) {
            thread_.join();
            throw std::runtime_error("cannot open a window for the guest's screen");
        }
    }
    ~HostWindow() override {
        disconnect();
        PostMessageW(window_, kQuit, 0, 0);
        thread_.join();
    }

    void connect(Handlers h) override {
        {
            std::lock_guard lock(handler_mutex_);
            handlers_ = std::move(h);
        }
        PostMessageW(window_, kConnected, 0, 0);
    }
    void disconnect() override {
        std::lock_guard lock(handler_mutex_);
        handlers_ = {};
    }

    void set_mode(uint32_t w, uint32_t h) override {
        {
            std::lock_guard lock(screen_mutex_);
            width_ = int(w);
            height_ = int(h);
            pixels_.assign(size_t(w) * h, 0);
        }
        redraw(nullptr);
    }

    void update(uint32_t x, uint32_t y, uint32_t w, uint32_t h, const uint32_t* src, size_t stride) override {
        RECT dirty;
        {
            std::lock_guard lock(screen_mutex_);
            for (uint32_t row = 0; row < h; ++row)
                std::memcpy(&pixels_[size_t(y + row) * size_t(width_) + x], src + row * stride, w * 4);
            const RECT v = view_;
            if (v.right - v.left == width_ && v.bottom - v.top == height_)
                dirty = {v.left + LONG(x), v.top + LONG(y), v.left + LONG(x + w), v.top + LONG(y + h)};
            else
                dirty = v;   // scaled: neighbouring pixels blend, so redraw it all
        }
        redraw(&dirty);
    }

    void set_pointer(const uint32_t* pixels, uint32_t hot_x, uint32_t hot_y) override {
        {
            std::lock_guard lock(screen_mutex_);
            if (pixels) pointer_.assign(pixels, pixels + kPointerSide * kPointerSide);
            else pointer_.clear();
            hot_x_ = hot_x;
            hot_y_ = hot_y;
        }
        PostMessageW(window_, kPointerChanged, 0, 0);
    }

private:
    // For any thread. Windows converts the area if the calling thread is not
    // aware of display scaling, and part of the window would never be painted.
    void redraw(const RECT* area) {
        const auto before = SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
        InvalidateRect(window_, area, FALSE);
        SetThreadDpiAwarenessContext(before);
    }

    void run(bool visible, std::promise<bool>& ready) {
        // One screen pixel per guest pixel, whatever scaling Windows uses.
        SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
        WNDCLASSW c{};
        c.lpfnWndProc = &HostWindow::entry;
        c.hInstance = GetModuleHandleW(nullptr);
        c.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
        c.lpszClassName = kClass;
        RegisterClassW(&c);   // fails harmlessly if a previous window did it

        const DWORD style = WS_OVERLAPPEDWINDOW;
        RECT r{0, 0, LONG(layout::kScreenWidth), LONG(layout::kScreenHeight)};
        AdjustWindowRectExForDpi(&r, style, FALSE, 0, GetDpiForSystem());
        RECT work{};
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
        const int w = std::min(r.right - r.left, work.right - work.left);
        const int h = std::min(r.bottom - r.top, work.bottom - work.top);
        window_ = CreateWindowExW(0, kClass, kTitle, style, work.left + (work.right - work.left - w) / 2,
                                  work.top + (work.bottom - work.top - h) / 2, w, h, nullptr, nullptr,
                                  c.hInstance, this);
        if (!window_) return ready.set_value(false);
        RECT inside{};   // Windows reports the size only once the window is shown
        GetClientRect(window_, &inside);
        client_ = {inside.right, inside.bottom};
        arrow_ = LoadCursorW(nullptr, IDC_ARROW);
        cursor_ = arrow_;
        ready.set_value(true);
        if (visible) {
            ShowWindow(window_, SW_SHOW);
            SetForegroundWindow(window_);
        }
        MSG m;
        while (GetMessageW(&m, nullptr, 0, 0) > 0) DispatchMessageW(&m);   // no WM_CHAR needed
        if (own_cursor_) DestroyCursor(own_cursor_);
    }

    static LRESULT CALLBACK entry(HWND w, UINT m, WPARAM wp, LPARAM lp) {
        if (m == WM_NCCREATE)
            SetWindowLongPtrW(w, GWLP_USERDATA,
                              LONG_PTR(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams));
        auto* self = reinterpret_cast<HostWindow*>(GetWindowLongPtrW(w, GWLP_USERDATA));
        return self ? self->handle(w, m, wp, lp) : DefWindowProcW(w, m, wp, lp);
    }

    LRESULT handle(HWND w, UINT m, WPARAM wp, LPARAM lp) {
        switch (m) {
        case WM_SIZE: {
            std::lock_guard lock(screen_mutex_);
            client_ = {LOWORD(lp), HIWORD(lp)};
            InvalidateRect(w, nullptr, FALSE);
            return 0;
        }
        case WM_ERASEBKGND: return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps;
            paint(BeginPaint(w, &ps));   // clipped to what changed
            EndPaint(w, &ps);
            return 0;
        }
        case WM_PRINTCLIENT: paint(HDC(wp)); return 0;   // a picture of the window

        case WM_KEYDOWN: case WM_SYSKEYDOWN: case WM_KEYUP: case WM_SYSKEYUP:
            key(w, m, wp, lp);
            return 0;   // Alt combinations go to the guest, not to a menu
        case WM_SYSCOMMAND:
            if ((wp & 0xFFF0) == SC_KEYMENU) return 0;
            break;
        case WM_KILLFOCUS: release_all(); return 0;

        case WM_MOUSEMOVE: move(lp); return 0;
        case WM_LBUTTONDOWN: button(w, lp, kButtonLeft, true); return 0;
        case WM_LBUTTONUP: button(w, lp, kButtonLeft, false); return 0;
        case WM_RBUTTONDOWN: button(w, lp, kButtonRight, true); return 0;
        case WM_RBUTTONUP: button(w, lp, kButtonRight, false); return 0;
        case WM_MBUTTONDOWN: button(w, lp, kButtonMiddle, true); return 0;
        case WM_MBUTTONUP: button(w, lp, kButtonMiddle, false); return 0;
        case WM_XBUTTONDOWN: case WM_XBUTTONUP:
            button(w, lp, HIWORD(wp) == XBUTTON1 ? kButtonSide : kButtonExtra, m == WM_XBUTTONDOWN);
            return TRUE;
        case WM_CAPTURECHANGED: release_buttons(); return 0;
        case WM_MOUSEWHEEL: wheel(kRelWheel, wheel_, GET_WHEEL_DELTA_WPARAM(wp)); return 0;
        case WM_MOUSEHWHEEL: wheel(kRelHWheel, hwheel_, GET_WHEEL_DELTA_WPARAM(wp)); return 0;

        case WM_SETCURSOR:
            if (LOWORD(lp) != HTCLIENT) break;
            SetCursor(cursor_);
            return TRUE;
        case kPointerChanged: make_cursor(w); return 0;

        case WM_CLOSE: close(w); return 0;
        case kConnected:   // a new or restarted guest
            closing_ = false;
            SetWindowTextW(w, kTitle);
            return 0;
        case kQuit: DestroyWindow(w); return 0;
        case WM_DESTROY: PostQuitMessage(0); return 0;
        }
        return DefWindowProcW(w, m, wp, lp);
    }

    // --- screen ---

    // Where the picture goes: as large as fits, in proportion, centred.
    RECT fit() const {   // screen_mutex_ held
        if (!width_ || !height_ || !client_.x || !client_.y) return {};
        LONG w = client_.x, h = LONG(int64_t(client_.x) * height_ / width_);
        if (h > client_.y) h = client_.y, w = LONG(int64_t(client_.y) * width_ / height_);
        // Exact size if it is only just too large or small to matter.
        if (client_.x >= width_ && client_.y >= height_ && client_.x < width_ * 5 / 4 && client_.y < height_ * 5 / 4)
            w = width_, h = height_;
        const LONG x = (client_.x - w) / 2, y = (client_.y - h) / 2;
        return {x, y, x + w, y + h};
    }

    void paint(HDC dc) {
        std::lock_guard lock(screen_mutex_);
        view_ = fit();
        const RECT v = view_, all{0, 0, client_.x, client_.y};
        const HBRUSH black = HBRUSH(GetStockObject(BLACK_BRUSH));
        if (IsRectEmpty(&v)) {
            FillRect(dc, &all, black);
        } else {
            BITMAPINFO info{};
            info.bmiHeader.biSize = sizeof info.bmiHeader;
            info.bmiHeader.biWidth = width_;
            info.bmiHeader.biHeight = -height_;   // top row first
            info.bmiHeader.biPlanes = 1;
            info.bmiHeader.biBitCount = 32;
            const int vw = v.right - v.left, vh = v.bottom - v.top;
            if (vw == width_ && vh == height_) {
                SetDIBitsToDevice(dc, v.left, v.top, DWORD(vw), DWORD(vh), 0, 0, 0, UINT(vh), pixels_.data(),
                                  &info, DIB_RGB_COLORS);
            } else {
                SetStretchBltMode(dc, HALFTONE);
                SetBrushOrgEx(dc, 0, 0, nullptr);
                StretchDIBits(dc, v.left, v.top, vw, vh, 0, 0, width_, height_, pixels_.data(), &info,
                              DIB_RGB_COLORS, SRCCOPY);
            }
            ExcludeClipRect(dc, v.left, v.top, v.right, v.bottom);
            FillRect(dc, &all, black);
        }
    }

    void make_cursor(HWND w) {
        HCURSOR made = nullptr;
        {
            std::lock_guard lock(screen_mutex_);
            if (!pointer_.empty()) {
                BITMAPINFO info{};
                info.bmiHeader.biSize = sizeof info.bmiHeader;
                info.bmiHeader.biWidth = kPointerSide;
                info.bmiHeader.biHeight = -kPointerSide;
                info.bmiHeader.biPlanes = 1;
                info.bmiHeader.biBitCount = 32;
                void* bits = nullptr;
                HBITMAP colour = CreateDIBSection(nullptr, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
                // All ones: what is transparent leaves the background alone.
                const std::vector<uint8_t> ones(kPointerSide * kPointerSide / 8, 0xFF);
                HBITMAP mask = CreateBitmap(kPointerSide, kPointerSide, 1, 1, ones.data());
                if (colour && mask) {
                    auto* out = static_cast<uint32_t*>(bits);
                    for (uint32_t p : pointer_) {   // Windows wants colours without alpha applied
                        const uint32_t a = p >> 24;
                        auto part = [&](int s) { return a ? std::min<uint32_t>((p >> s & 0xFF) * 255 / a, 255) << s : 0; };
                        *out++ = a << 24 | part(16) | part(8) | part(0);
                    }
                    ICONINFO icon{FALSE, hot_x_, hot_y_, mask, colour};
                    made = CreateIconIndirect(&icon);
                }
                if (colour) DeleteObject(colour);
                if (mask) DeleteObject(mask);
            }
        }
        cursor_ = made;   // null: no pointer
        POINT p;
        RECT r;
        if (GetCursorPos(&p) && WindowFromPoint(p) == w && GetClientRect(w, &r) && ScreenToClient(w, &p) && PtInRect(&r, p))
            SetCursor(cursor_);
        if (own_cursor_) DestroyCursor(own_cursor_);
        own_cursor_ = made;
    }

    // --- input ---

    void send(bool keyboard, std::initializer_list<InputEvent> events) {
        std::lock_guard lock(handler_mutex_);
        const auto& h = keyboard ? handlers_.keyboard : handlers_.tablet;
        if (h) h(events.begin(), events.size());
    }

    // Windows invents a left Ctrl before every AltGr. The guest must not see it,
    // or AltGr+2 would be Ctrl+@.
    static bool invented_ctrl(HWND w, WPARAM vk, LPARAM lp) {
        if (vk != VK_CONTROL || (lp & (1 << 24))) return false;
        const LONG now = GetMessageTime();
        MSG next;
        return PeekMessageW(&next, w, WM_KEYFIRST, WM_KEYLAST, PM_NOREMOVE) && next.wParam == VK_MENU &&
               (next.lParam & (1 << 24)) && LONG(next.time) == now;
    }

    void key(HWND w, UINT m, WPARAM vk, LPARAM lp) {
        const bool down = m == WM_KEYDOWN || m == WM_SYSKEYDOWN;
        const uint16_t code = ui::linux_key(vk, lp);
        if (!code || invented_ctrl(w, vk, lp)) return;
        if (down) {
            if (!keys_.insert(code).second) return;   // Linux repeats held keys itself
        } else if (!keys_.erase(code)) {
            // Windows reports only the release of Print Screen.
            if (code != 99) return;
            send(true, {{kKey, code, 1}});
        }
        send(true, {{kKey, code, down}});
    }

    // Keys and buttons that go up while another program is active are never reported.
    void release_all() {
        for (uint16_t k : keys_) send(true, {{kKey, k, 0}});
        keys_.clear();
        release_buttons();
    }
    void release_buttons() {
        for (uint16_t b : buttons_) send(false, {{kKey, b, 0}});
        buttons_.clear();
    }

    void move(LPARAM lp) {
        RECT v;
        {
            std::lock_guard lock(screen_mutex_);
            v = fit();
        }
        if (IsRectEmpty(&v)) return;
        auto scale = [](LONG p, LONG from, LONG to) {
            // The middle of the pixel, so that Linux rounds to the same one.
            const int64_t size = to - from, pixel = std::clamp<int64_t>(p - from, 0, size - 1);
            return int32_t((2 * pixel + 1) * (kAbsMax + 1) / (2 * size));
        };
        send(false, {{kAbs, kAbsX, scale(GET_X_LPARAM(lp), v.left, v.right)},
                     {kAbs, kAbsY, scale(GET_Y_LPARAM(lp), v.top, v.bottom)}});
    }

    void button(HWND w, LPARAM lp, uint16_t code, bool down) {
        move(lp);
        if (down) {
            buttons_.insert(code);
            SetCapture(w);   // so that a drag can leave the window
        } else if (!buttons_.erase(code)) {
            return;
        }
        send(false, {{kKey, code, down}});
        if (buttons_.empty() && GetCapture() == w) ReleaseCapture();
    }

    void wheel(uint16_t code, int& sum, int delta) {
        sum += delta;   // fine wheels send parts of a step
        const int steps = sum / WHEEL_DELTA;
        sum -= steps * WHEEL_DELTA;
        if (steps) send(false, {{kRel, code, steps}});
    }

    // --- closing ---

    void close(HWND w) {
        if (!closing_) {
            closing_ = true;
            SetWindowTextW(w, kClosingTitle);
            send(true, {{kKey, kKeyPower, 1}});
            send(true, {{kKey, kKeyPower, 0}});
            return;
        }
        if (asking_) return;
        asking_ = true;
        const int answer = MessageBoxW(w, L"Linux has not switched off yet.\n\nSwitch it off by force? "
                                          L"Anything that is not saved will be lost.",
                                       kTitle, MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2);
        asking_ = false;
        if (answer != IDYES) return;
        std::lock_guard lock(handler_mutex_);
        if (handlers_.quit) handlers_.quit();
    }

    std::thread thread_;
    HWND window_ = nullptr;        // set before the constructor returns

    std::mutex handler_mutex_;     // held while a handler runs
    Handlers handlers_;

    std::mutex screen_mutex_;      // guards the next group
    int width_ = 0, height_ = 0;   // the guest's mode
    std::vector<uint32_t> pixels_;
    std::vector<uint32_t> pointer_;
    DWORD hot_x_ = 0, hot_y_ = 0;
    POINT client_{};               // size of the inside of the window
    RECT view_{};                  // where the picture was last painted

    // Window thread only.
    HCURSOR arrow_ = nullptr, cursor_ = nullptr, own_cursor_ = nullptr;
    std::set<uint16_t> keys_, buttons_;   // held down
    int wheel_ = 0, hwheel_ = 0;
    bool closing_ = false, asking_ = false;
};

}  // namespace

std::unique_ptr<Window> Window::create(bool visible) { return std::make_unique<HostWindow>(visible); }

}  // namespace vw

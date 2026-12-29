// Host terminal: guest serial output to stdout, stdin to the guest.
//
// Input runs on its own thread, which can be stuck in a blocking read when the
// VM ends. A console read never blocks: the thread waits for input or a stop
// event. A pipe or file read is cancelled with CancelSynchronousIo.
#include <windows.h>
#include <process.h>

#include <algorithm>
#include <atomic>
#include <mutex>
#include <stdexcept>
#include <utility>

#include "input_filter.h"
#include "vw/app.h"

namespace vw {
namespace {

class Handle {
public:
    explicit Handle(HANDLE h = nullptr) : h_(h) {}
    ~Handle() { if (h_) CloseHandle(h_); }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    HANDLE get() const { return h_; }
private:
    HANDLE h_;
};

// Everything the input thread touches. Shared, so that a thread that has to be
// abandoned in an uncancellable read never sees a destroyed Console.
struct InputState {
    HANDLE in = nullptr;
    bool interactive = false;
    Handle stop_event{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    std::atomic<bool> stopping{false};
    std::mutex callback_mutex;   // held while a callback runs
    std::function<void(const uint8_t*, size_t)> on_input;
    std::function<void()> on_quit;

    void request_stop() {
        stopping = true;
        SetEvent(stop_event.get());
    }
    // Returns false once stopping. After stop_input no callback can start.
    bool deliver(const uint8_t* data, size_t len) {
        std::lock_guard lock(callback_mutex);
        if (stopping) return false;
        if (len) on_input(data, len);
        return true;
    }
    void quit() {
        std::lock_guard lock(callback_mutex);
        if (!stopping) on_quit();
    }
};

// Set on an input thread, so stop_input can tell it is being called by a callback.
thread_local InputState* t_input = nullptr;

// The character a key event produces, if any.
bool key_char(const INPUT_RECORD& r, char16_t& ch) {
    if (r.EventType != KEY_EVENT) return false;
    const KEY_EVENT_RECORD& k = r.Event.KeyEvent;
    ch = char16_t(k.uChar.UnicodeChar);
    if (!k.bKeyDown) return k.wVirtualKeyCode == VK_MENU && ch != 0;   // end of an Alt+number code
    if (ch != 0) return true;
    // Ctrl+Space and Ctrl+2 type a real NUL; other zeros are keys without a character.
    const DWORD ctrl = LEFT_CTRL_PRESSED | RIGHT_CTRL_PRESSED;
    const DWORD alt = LEFT_ALT_PRESSED | RIGHT_ALT_PRESSED;
    return (k.dwControlKeyState & ctrl) && !(k.dwControlKeyState & alt) &&
           (k.wVirtualKeyCode == VK_SPACE || k.wVirtualKeyCode == '2');
}

void read_console(InputState& s) {
    detail::Utf8Encoder encoder;
    detail::EscapeFilter escape;
    std::vector<uint8_t> typed, to_guest;
    INPUT_RECORD records[128];
    const HANDLE waits[] = {s.stop_event.get(), s.in};
    while (!s.stopping) {
        if (WaitForMultipleObjects(2, waits, FALSE, INFINITE) != WAIT_OBJECT_0 + 1) return;
        // Raw events rather than ReadFile: the handle is also signalled by events
        // without characters (key up, focus), on which ReadFile would block.
        DWORD available = 0, count = 0;
        if (!GetNumberOfConsoleInputEvents(s.in, &available)) return;
        if (available == 0) continue;
        if (!ReadConsoleInputW(s.in, records, DWORD(std::size(records)), &count)) return;
        typed.clear();
        to_guest.clear();
        for (DWORD i = 0; i < count; ++i) {
            char16_t ch;
            if (!key_char(records[i], ch)) continue;
            int repeat = std::max<int>(1, records[i].Event.KeyEvent.wRepeatCount);
            while (repeat--) encoder.feed(ch, typed);
        }
        bool quit = escape.feed(typed.data(), typed.size(), to_guest);
        if (!s.deliver(to_guest.data(), to_guest.size())) return;
        if (quit) return s.quit();
    }
}

void read_stream(InputState& s) {
    uint8_t buffer[4096];
    const bool pipe = GetFileType(s.in) == FILE_TYPE_PIPE;
    while (!s.stopping) {
        DWORD count = 0;
        if (!ReadFile(s.in, buffer, sizeof buffer, &count, nullptr)) {
            if (GetLastError() == ERROR_OPERATION_ABORTED) continue;   // stopping, normally
            return;                                                    // EOF or broken pipe
        }
        // On a pipe, zero bytes is an empty write; anywhere else it is EOF.
        if (count == 0 && !pipe) return;
        if (!s.deliver(buffer, count)) return;
    }
}

unsigned __stdcall input_thread(void* arg) {
    std::unique_ptr<std::shared_ptr<InputState>> owned(static_cast<std::shared_ptr<InputState>*>(arg));
    InputState& s = **owned;
    t_input = &s;
    try {
        if (s.interactive) read_console(s);
        else read_stream(s);
    } catch (...) {
        // Out of memory, in practice. Losing input beats killing the VM.
    }
    t_input = nullptr;
    return 0;
}

HANDLE std_handle(DWORD which) {
    HANDLE h = GetStdHandle(which);
    return h == INVALID_HANDLE_VALUE ? nullptr : h;   // null: no such stream
}

class HostConsole final : public Console {
public:
    HostConsole() : in_(std_handle(STD_INPUT_HANDLE)), out_(std_handle(STD_OUTPUT_HANDLE)) {
        in_console_ = in_ && GetConsoleMode(in_, &in_mode_);
        out_console_ = out_ && GetConsoleMode(out_, &out_mode_);
        if (in_console_) {
            // Raw: Ctrl+C arrives as a character, arrow keys as VT sequences.
            DWORD raw = in_mode_ & ~DWORD(ENABLE_LINE_INPUT | ENABLE_ECHO_INPUT |
                                          ENABLE_PROCESSED_INPUT | ENABLE_MOUSE_INPUT |
                                          ENABLE_WINDOW_INPUT);
            if (!SetConsoleMode(in_, raw | ENABLE_VIRTUAL_TERMINAL_INPUT)) SetConsoleMode(in_, raw);
        }
        if (out_console_) {
            // Input needs no code page: it is read as UTF-16.
            code_page_ = GetConsoleOutputCP();
            SetConsoleOutputCP(CP_UTF8);
            SetConsoleMode(out_, out_mode_ | ENABLE_PROCESSED_OUTPUT | ENABLE_WRAP_AT_EOL_OUTPUT |
                                     ENABLE_VIRTUAL_TERMINAL_PROCESSING);
        }
    }

    ~HostConsole() override {
        stop_input();
        if (out_console_) {
            // The guest may have left colours on or the cursor hidden.
            static const uint8_t reset[] = "\x1b[0m\x1b[?25h";
            DWORD mode = 0;
            if (GetConsoleMode(out_, &mode) && (mode & ENABLE_VIRTUAL_TERMINAL_PROCESSING))
                put(reset, sizeof reset - 1);
            SetConsoleMode(out_, out_mode_);
            if (code_page_) SetConsoleOutputCP(code_page_);
        }
        if (in_console_) SetConsoleMode(in_, in_mode_);
    }

    void put(const uint8_t* data, size_t len) override {
        std::lock_guard lock(out_mutex_);
        while (len && out_ && !out_broken_) {
            DWORD written = 0;
            DWORD chunk = DWORD(std::min<size_t>(len, 1u << 16));
            // Whoever read our output has gone. Drop it from now on; the VM keeps running.
            if (!WriteFile(out_, data, chunk, &written, nullptr) || written == 0) {
                out_broken_ = true;
                return;
            }
            data += written;
            len -= written;
        }
    }

    void start_input(std::function<void(const uint8_t*, size_t)> on_input,
                     std::function<void()> on_quit) override {
        std::lock_guard lock(thread_mutex_);
        if (state_) throw std::logic_error("console input is already started");
        auto state = std::make_shared<InputState>();
        if (!state->stop_event.get()) throw std::runtime_error("could not create the console stop event");
        state->in = in_;
        state->interactive = in_console_;
        state->on_input = std::move(on_input);
        state->on_quit = std::move(on_quit);
        if (!in_) return;   // no stdin at all is the same as EOF
        auto arg = std::make_unique<std::shared_ptr<InputState>>(state);
        auto handle = reinterpret_cast<HANDLE>(_beginthreadex(nullptr, 0, input_thread, arg.get(), 0, nullptr));
        if (!handle) throw std::runtime_error("could not start the console input thread");
        arg.release();   // the thread owns it now
        state_ = std::move(state);
        thread_ = handle;
    }

    void stop_input() override {
        if (t_input) {
            // Called from a callback. A thread cannot join itself; it exits when the
            // callback returns, and a later call or the destructor joins it.
            t_input->request_stop();
            return;
        }
        std::lock_guard lock(thread_mutex_);
        if (!state_) return;
        state_->request_stop();
        // Retry, because a cancel only affects a read already in progress. Give up
        // after a while: a read queued behind another process using the same pipe
        // cannot be cancelled, and quitting must still work.
        bool joined = false;
        for (int i = 0; i < 200 && !joined; ++i) {
            CancelSynchronousIo(thread_);
            joined = WaitForSingleObject(thread_, 10) == WAIT_OBJECT_0;
        }
        // An abandoned thread may be inside a callback now, but can start no more.
        if (!joined) std::lock_guard wait(state_->callback_mutex);
        CloseHandle(thread_);
        thread_ = nullptr;
        state_.reset();
    }

private:
    HANDLE in_, out_;            // borrowed from the process
    bool in_console_ = false, out_console_ = false;
    DWORD in_mode_ = 0, out_mode_ = 0;
    UINT code_page_ = 0;
    std::mutex out_mutex_;       // guards out_broken_ and keeps writes whole
    bool out_broken_ = false;
    std::mutex thread_mutex_;    // guards state_ and thread_
    std::shared_ptr<InputState> state_;
    HANDLE thread_ = nullptr;
};

}  // namespace

std::unique_ptr<Console> Console::create() { return std::make_unique<HostConsole>(); }

}  // namespace vw

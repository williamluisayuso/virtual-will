// Tests for src/app. The interactive part runs in a child process with its own
// hidden console, so it neither needs nor disturbs the terminal running the tests.
#include <windows.h>

#include <atomic>
#include <chrono>
#include <functional>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "../src/app/input_filter.h"
#include "check.h"
#include "vw/app.h"
#include "vw/layout.h"

using namespace vw;
using Args = std::vector<std::string>;

namespace {

// ---- Command line ----

// The error must mention every given fragment, so that messages stay specific.
bool rejects(const Args& args, const std::vector<std::string>& fragments) {
    try {
        parse_args(args);
    } catch (const std::invalid_argument& e) {
        std::string what = e.what();
        for (auto& f : fragments) {
            if (what.find(f) == std::string::npos) {
                std::printf("  message was: %s\n", what.c_str());
                return false;
            }
        }
        return true;
    }
    return false;
}

void test_valid_args() {
    Config c = parse_args({"--flat", "a.bin"});
    CHECK(c.action == Config::Action::Run && c.flat == "a.bin" && c.kernel.empty());
    CHECK(c.ram_bytes == 256ull << 20 && c.cmdline == "console=ttyS0" && !c.disk_read_only);

    c = parse_args({"--kernel=k", "--initrd", "i", "--cmdline=a=b c", "--disk=d", "--read-only",
                    "--memory", "1G"});
    CHECK(c.kernel == "k" && c.initrd == "i" && c.cmdline == "a=b c" && c.disk == "d");
    CHECK(c.disk_read_only && c.ram_bytes == 1ull << 30);

    CHECK(parse_args({"--kernel", "k", "--cmdline", ""}).cmdline.empty());
    CHECK(parse_args({"--kernel", "k", "--cmdline="}).cmdline.empty());
    CHECK(parse_args({"--kernel", "k", "--cmdline=--x"}).cmdline == "--x");
    CHECK(parse_args({"--flat", "-odd-name"}).flat == "-odd-name");
    CHECK(parse_args({"--flat", "caf\xC3\xA9.bin"}).flat == "caf\xC3\xA9.bin");
}

void test_cpus() {
    CHECK(parse_args({"--flat", "f"}).cpus == 1 && parse_args({"--flat", "f", "--cpus", "4"}).cpus == 4);
    CHECK(parse_args({"--flat", "f", "--cpus=1"}).cpus == 1 && parse_args({"--flat", "f", "--cpus", "8"}).cpus == 8);
    for (const char* s : {"0", "9", "12", "-1", "x", "2 ", "04", "1.5"})
        CHECK(rejects({"--flat", "f", "--cpus", s}, {"--cpus", s, "1 to 8"}));
}
void test_memory() {
    auto mem = [](const char* s) { return parse_args({"--flat", "f", "--memory", s}).ram_bytes; };
    CHECK(mem("512") == 512ull << 20);
    CHECK(mem("512M") == 512ull << 20);
    CHECK(mem("512m") == 512ull << 20);
    CHECK(mem("2g") == 2ull << 30);
    CHECK(mem("16") == layout::kMinRam);
    CHECK(mem("3G") == layout::kMaxRam);
    CHECK(mem("3072") == layout::kMaxRam);
    CHECK(mem("0000000000000000000000000064") == 64ull << 20);
    for (const char* s : {"0", "15", "15M", "3073", "4G", "17179869184G", "18446744073709551616",
                          "18446744073709551632M", "99999999999999999999999999999999"})
        CHECK(rejects({"--flat", "f", "--memory", s}, {"--memory", s, "out of range", "16M", "3G"}));
    for (const char* s : {"M", "G", "abc", "-5", "+64", "1.5G", "64 ", " 64", "64K", "64MB", "0x40", "1GG"})
        CHECK(rejects({"--flat", "f", "--memory", s}, {"--memory", s, "not a valid size"}));
}

void test_bad_args() {
    CHECK(rejects({}, {"no guest", "--kernel", "--flat"}));
    CHECK(rejects({"--memory", "64"}, {"no guest"}));
    CHECK(rejects({"--kernel", "k", "--flat", "f"}, {"--kernel", "--flat", "together"}));
    CHECK(rejects({"--wat"}, {"unknown option", "'--wat'"}));
    CHECK(rejects({"--wat=1"}, {"unknown option", "'--wat'"}));
    CHECK(rejects({"-x"}, {"unknown option", "'-x'"}));
    CHECK(rejects({"--Kernel", "k"}, {"unknown option"}));
    CHECK(rejects({"guest.bin"}, {"unexpected argument", "guest.bin", "--flat"}));
    CHECK(rejects({""}, {"unexpected argument"}));
    CHECK(rejects({"-"}, {"unexpected argument"}));
    for (const char* o : {"--kernel", "--flat", "--initrd", "--cmdline", "--disk", "--memory"}) {
        CHECK(rejects({o}, {o, "needs a value"}));
        CHECK(rejects({o, "--read-only"}, {o, "needs a value", "--read-only"}));
        CHECK(rejects({o, "64", o, "64"}, {o, "more than once"}));
        CHECK(rejects({o, "64", std::string(o) + "=64"}, {o, "more than once"}));
        if (std::string(o) != "--cmdline") {
            CHECK(rejects({std::string(o) + "="}, {o, "empty"}));
            CHECK(rejects({o, ""}, {o, "empty"}));
        }
    }
    CHECK(rejects({"--flat", "f", "--disk", "d", "--read-only", "--read-only"}, {"--read-only", "more than once"}));
    CHECK(!parse_args({"--flat", "f"}).net && parse_args({"--flat", "f", "--net"}).net);
    CHECK(!parse_args({"--flat", "f", "--net"}).disk_read_only);
    CHECK(rejects({"--flat", "f", "--net", "--net"}, {"--net", "more than once"}));
    CHECK(parse_args({"--flat", "f", "--no-reboot"}).no_reboot && !parse_args({"--flat", "f", "--net"}).no_reboot);
    CHECK(parse_args({"--flat", "f", "--sound"}).sound && !parse_args({"--flat", "f", "--display"}).sound);
    CHECK_THROWS(parse_args({"--flat", "f", "--sound=1"}));
    CHECK(parse_args({"--flat", "f", "--display"}).display && !parse_args({"--flat", "f", "--no-reboot"}).display);
    CHECK(rejects({"--flat", "f", "--net=yes"}, {"--net", "does not take a value"}));
    CHECK(rejects({"--flat", "f", "--read-only=yes"}, {"--read-only", "does not take a value"}));
    auto fwd = parse_args({"--flat", "f", "--net", "--forward", "8080", "--forward=2222:22", "--forward", "65535:1"}).forwards;
    CHECK(fwd.size() == 3 && fwd[0].host == 8080 && fwd[0].guest == 8080 && fwd[1].host == 2222 &&
          fwd[1].guest == 22 && fwd[2].host == 65535 && fwd[2].guest == 1);
    for (const char* bad : {"0", "65536", "x", ":", "80:", ":80", "80:0", "-1", "+80", " 80", "1:2:3", "99999999999", "0.0.0.0:80"})
        CHECK(rejects({"--flat", "f", "--net", std::string("--forward=") + bad}, {"--forward", bad}));
    CHECK(rejects({"--flat", "f", "--net", "--forward", "80", "--forward", "80:81"}, {"80", "more than once"}));
    CHECK(rejects({"--flat", "f", "--net", "--forward"}, {"--forward", "needs a value"}));
    CHECK(rejects({"--flat", "f", "--forward", "80"}, {"--forward", "--net"}));
    CHECK(rejects({"--help=x"}, {"--help", "does not take a value"}));
    CHECK(rejects({"--flat", "f", "--initrd", "i"}, {"--initrd", "--kernel"}));
    CHECK(rejects({"--flat", "f", "--cmdline", "c"}, {"--cmdline", "--kernel"}));
    CHECK(rejects({"--flat", "f", "--read-only"}, {"--read-only", "--disk"}));
}

void test_help_and_version() {
    CHECK(parse_args({"--help"}).action == Config::Action::Help);
    CHECK(parse_args({"-h"}).action == Config::Action::Help);
    CHECK(parse_args({"--version"}).action == Config::Action::Version);
    CHECK(parse_args({"-V"}).action == Config::Action::Version);
    CHECK(parse_args({"--wat", "--memory", "junk", "--help"}).action == Config::Action::Help);
    CHECK(parse_args({"--kernel", "--help"}).action == Config::Action::Help);
    CHECK(parse_args({"--kernel", "k", "--flat", "f", "--version"}).action == Config::Action::Version);

    std::string help = help_text();
    for (const char* s : {"--kernel", "--flat", "--initrd", "--cmdline", "--disk", "--read-only",
                          "--memory", "--forward", "--no-reboot", "--display", "--sound", "--cpus", "--help", "--version", "Examples", "Ctrl+A X"})
        CHECK(help.find(s) != std::string::npos);
    CHECK(help.back() == '\n');
    CHECK(version_text() == "Virtual Will 0.7.0");
}

// ---- Input filters ----

std::string escape_feed(detail::EscapeFilter& f, const std::string& in, bool* quit = nullptr) {
    std::vector<uint8_t> out;
    bool q = f.feed(reinterpret_cast<const uint8_t*>(in.data()), in.size(), out);
    if (quit) *quit = q;
    return {out.begin(), out.end()};
}

void test_escape_filter() {
    bool quit = false;
    { detail::EscapeFilter f; CHECK(escape_feed(f, "axXb\x03\x1b[A", &quit) == "axXb\x03\x1b[A" && !quit); }
    { detail::EscapeFilter f; CHECK(escape_feed(f, "ab\x01xcd", &quit) == "ab" && quit); }
    { detail::EscapeFilter f; CHECK(escape_feed(f, "\x01X", &quit).empty() && quit); }
    { detail::EscapeFilter f; CHECK(escape_feed(f, "\x01\x01x", &quit) == "\x01x" && !quit); }
    { detail::EscapeFilter f; CHECK(escape_feed(f, "\x01\x01\x01x", &quit) == "\x01" && quit); }
    { detail::EscapeFilter f; CHECK(escape_feed(f, "\x01k", &quit) == "\x01k" && !quit); }
    {   // the sequence may be split across reads
        detail::EscapeFilter f;
        CHECK(escape_feed(f, "a\x01", &quit) == "a" && !quit);
        CHECK(escape_feed(f, "", &quit).empty() && !quit);
        CHECK(escape_feed(f, "x", &quit).empty() && quit);
    }
}

void test_utf8_encoder() {
    auto encode = [](std::u16string s) {
        detail::Utf8Encoder e;
        std::vector<uint8_t> out;
        for (char16_t c : s) e.feed(c, out);
        return std::string(out.begin(), out.end());
    };
    CHECK(encode(std::u16string(1, u'\0') + u"A\x7F") == std::string("\0A\x7F", 3));
    CHECK(encode(u"\u00E9\u07FF\u0800\u20AC\uFFFF") == "\xC3\xA9\xDF\xBF\xE0\xA0\x80\xE2\x82\xAC\xEF\xBF\xBF");
    CHECK(encode(u"\U0001F600\U0010FFFF") == "\xF0\x9F\x98\x80\xF4\x8F\xBF\xBF");
    const std::string bad = "\xEF\xBF\xBD";
    CHECK(encode({char16_t(0xDC00)}) == bad);
    CHECK(encode({char16_t(0xD800), u'a'}) == bad + "a");
    CHECK(encode({char16_t(0xD83D), char16_t(0xD83D), char16_t(0xDE00)}) == bad + "\xF0\x9F\x98\x80");
}

// ---- Console, redirected ----

bool eventually(const std::function<bool()>& done, int ms = 5000) {
    for (int i = 0; i < ms / 5; ++i) {
        if (done()) return true;
        Sleep(5);
    }
    return done();
}
long long ms_taken(const std::function<void()>& f) {
    auto t0 = std::chrono::steady_clock::now();
    f();
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
}

struct Received {   // collects callbacks from the input thread
    std::mutex m;
    std::string data;
    std::atomic<int> quits{0};
    auto on_input() {
        return [this](const uint8_t* p, size_t n) {
            std::lock_guard l(m);
            data.append(reinterpret_cast<const char*>(p), n);
        };
    }
    std::string get() { std::lock_guard l(m); return data; }
};

struct Pipe {
    HANDLE r = nullptr, w = nullptr;
    Pipe() { CreatePipe(&r, &w, nullptr, 1 << 16); }
    ~Pipe() { close_r(); close_w(); }
    void close_r() { if (r) CloseHandle(std::exchange(r, nullptr)); }
    void close_w() { if (w) CloseHandle(std::exchange(w, nullptr)); }
    void send(const std::string& s) { DWORD n; WriteFile(w, s.data(), DWORD(s.size()), &n, nullptr); }
};

// Points the process's standard handles elsewhere for one test.
struct StdHandles {
    HANDLE in = GetStdHandle(STD_INPUT_HANDLE), out = GetStdHandle(STD_OUTPUT_HANDLE);
    StdHandles(HANDLE i, HANDLE o) { SetStdHandle(STD_INPUT_HANDLE, i); SetStdHandle(STD_OUTPUT_HANDLE, o); }
    ~StdHandles() { SetStdHandle(STD_INPUT_HANDLE, in); SetStdHandle(STD_OUTPUT_HANDLE, out); }
};

std::string all_bytes() {
    std::string s;
    for (int i = 0; i < 256; ++i) s += char(i);
    return s + "\n\r\n\x1a\x01x";   // CR/LF, Ctrl+Z and the escape must survive untouched
}

void put(Console& c, const std::string& s) { c.put(reinterpret_cast<const uint8_t*>(s.data()), s.size()); }

void test_pipes() {
    Pipe in, out;
    StdHandles std_handles(in.r, out.w);
    Received got;
    auto console = Console::create();
    console->start_input(got.on_input(), [&] { ++got.quits; });
    CHECK_THROWS(console->start_input(got.on_input(), [] {}));

    in.send(all_bytes());
    CHECK(eventually([&] { return got.get() == all_bytes(); }));
    in.send("");            // an empty write is not EOF
    in.send("more");
    CHECK(eventually([&] { return got.get() == all_bytes() + "more"; }));

    put(*console, all_bytes());
    put(*console, "");
    char buf[1024];
    DWORD n = 0;
    ReadFile(out.r, buf, sizeof buf, &n, nullptr);
    CHECK(std::string(buf, n) == all_bytes());

    // The input thread is blocked in ReadFile now.
    Sleep(50);
    CHECK(ms_taken([&] { console->stop_input(); }) < 1000);
    console->stop_input();
    in.send("late");
    Sleep(50);
    CHECK(got.get() == all_bytes() + "more");
    CHECK(got.quits == 0);

    // Input can be started again, and the unread byte is still there.
    console->start_input(got.on_input(), [&] { ++got.quits; });
    CHECK(eventually([&] { return got.get() == all_bytes() + "morelate"; }));
    in.close_w();           // EOF: input ends, but the VM must not be told to quit
    Sleep(50);
    CHECK(got.quits == 0);
    CHECK(ms_taken([&] { console.reset(); }) < 1000);
}

// Stops at every stage of thread start-up, where a single cancel would be lost.
void test_stop_race() {
    Pipe in, out;
    StdHandles std_handles(in.r, out.w);
    auto console = Console::create();
    long long worst = 0;
    for (int i = 0; i < 200; ++i) {
        console->start_input([](const uint8_t*, size_t) {}, [] {});
        if (i % 4) SwitchToThread();
        worst = std::max(worst, ms_taken([&] { console->stop_input(); }));
    }
    CHECK(worst < 1000);
}

// Another reader holds the pipe, so our read cannot be cancelled.
void test_uncancellable_read() {
    Pipe in, out;
    StdHandles std_handles(in.r, out.w);
    std::thread other([&] { char c; DWORD n; ReadFile(in.r, &c, 1, &n, nullptr); });
    Sleep(50);
    Received got;
    auto console = Console::create();
    console->start_input(got.on_input(), [] {});
    Sleep(50);
    CHECK(ms_taken([&] { console->stop_input(); }) < 10000);
    console.reset();
    in.send("ab");          // releases both readers; ours must stay silent
    other.join();
    Sleep(50);
    CHECK(got.get().empty());
}

void test_stop_from_callback() {
    Pipe in, out;
    StdHandles std_handles(in.r, out.w);
    std::atomic<int> calls{0};
    auto console = Console::create();
    console->start_input([&](const uint8_t*, size_t) { ++calls; console->stop_input(); }, [] {});
    in.send("a");
    CHECK(eventually([&] { return calls == 1; }));
    in.send("b");
    Sleep(50);
    CHECK(calls == 1);
    CHECK(ms_taken([&] { console->stop_input(); }) < 1000);
}

void test_broken_output() {
    Pipe in, out;
    StdHandles std_handles(in.r, out.w);
    auto console = Console::create();
    out.close_r();
    CHECK(ms_taken([&] { for (int i = 0; i < 100000; ++i) put(*console, "x"); }) < 2000);
}

void test_files_and_missing_handles() {
    wchar_t dir[MAX_PATH], path[MAX_PATH];
    CHECK(GetTempPathW(MAX_PATH, dir) && GetTempFileNameW(dir, L"vw", 0, path));
    HANDLE f = CreateFileW(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
    CHECK(f != INVALID_HANDLE_VALUE);
    std::string big;
    while (big.size() < 20000) big += all_bytes();
    {
        StdHandles std_handles(nullptr, f);
        auto console = Console::create();
        Received got;
        console->start_input(got.on_input(), [&] { ++got.quits; });   // no stdin: no input, no quit
        put(*console, big);
        CHECK(ms_taken([&] { console.reset(); }) < 1000);
        CHECK(got.get().empty() && got.quits == 0);
    }
    CHECK(GetFileSize(f, nullptr) == big.size());
    SetFilePointer(f, 0, nullptr, FILE_BEGIN);
    {
        StdHandles std_handles(f, nullptr);
        auto console = Console::create();
        Received got;
        console->start_input(got.on_input(), [&] { ++got.quits; });
        put(*console, "nowhere");
        CHECK(eventually([&] { return got.get() == big; }));
        Sleep(20);
        CHECK(got.quits == 0);
    }
    CloseHandle(f);
}

// ---- Console, interactive (runs in the child process) ----

void type_keys(HANDLE in, const std::u16string& text) {
    for (char16_t c : text) {
        INPUT_RECORD r[2]{};
        r[0].EventType = r[1].EventType = KEY_EVENT;
        r[0].Event.KeyEvent.bKeyDown = TRUE;
        r[0].Event.KeyEvent.wRepeatCount = r[1].Event.KeyEvent.wRepeatCount = 1;
        r[0].Event.KeyEvent.uChar.UnicodeChar = r[1].Event.KeyEvent.uChar.UnicodeChar = wchar_t(c);
        DWORD n;
        WriteConsoleInputW(in, r, 2, &n);
    }
}

int console_child() {
    HANDLE in = CreateFileW(L"CONIN$", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                            nullptr, OPEN_EXISTING, 0, nullptr);
    HANDLE out = CreateFileW(L"CONOUT$", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                             nullptr, OPEN_EXISTING, 0, nullptr);
    CHECK(in != INVALID_HANDLE_VALUE && out != INVALID_HANDLE_VALUE);
    StdHandles std_handles(in, out);
    SetConsoleOutputCP(437);
    DWORD in_before = 0, out_before = 0, mode = 0;
    CHECK(GetConsoleMode(in, &in_before) && GetConsoleMode(out, &out_before));

    Received got;
    auto console = Console::create();
    CHECK(GetConsoleMode(in, &mode));
    CHECK(!(mode & (ENABLE_LINE_INPUT | ENABLE_ECHO_INPUT | ENABLE_PROCESSED_INPUT)));
    CHECK(mode & ENABLE_VIRTUAL_TERMINAL_INPUT);
    CHECK(GetConsoleMode(out, &mode) && (mode & ENABLE_VIRTUAL_TERMINAL_PROCESSING));
    CHECK(GetConsoleOutputCP() == CP_UTF8);

    // Output one byte at a time, as a guest's UART sends it: UTF-8 and VT colour.
    for (char c : std::string("\x1b[2J\x1b[H\x1b[31mcaf\xC3\xA9\x1b[0m!\nline2")) put(*console, std::string(1, c));
    wchar_t screen[6]{};
    DWORD n = 0;
    CHECK(ReadConsoleOutputCharacterW(out, screen, 5, {0, 0}, &n) && std::wstring(screen) == L"caf\u00E9!");
    wchar_t line2[6]{};
    CHECK(ReadConsoleOutputCharacterW(out, line2, 5, {0, 1}, &n) && std::wstring(line2) == L"line2");

    // on_quit stops input from the input thread; the main thread then stops it too.
    console->start_input(got.on_input(), [&] { ++got.quits; console->stop_input(); });
    type_keys(in, u"hi\r\x03\u00E9\U0001F600");
    const std::string typed = "hi\r\x03\xC3\xA9\xF0\x9F\x98\x80";
    CHECK(eventually([&] { return got.get() == typed; }));

    // Events without characters wake the thread but must not trap it in a read.
    INPUT_RECORD focus{};
    focus.EventType = FOCUS_EVENT;
    WriteConsoleInputW(in, &focus, 1, &n);
    Sleep(50);
    CHECK(ms_taken([&] { console->stop_input(); }) < 1000);

    console->start_input(got.on_input(), [&] { ++got.quits; console->stop_input(); });
    type_keys(in, u"\x01\x01");
    CHECK(eventually([&] { return got.get() == typed + "\x01"; }));
    CHECK(got.quits == 0);
    type_keys(in, u"z\x01xdropped");
    CHECK(eventually([&] { return got.quits == 1; }));
    CHECK(ms_taken([&] { console->stop_input(); }) < 1000);
    CHECK(got.get() == typed + "\x01z" && got.quits == 1);

    console.reset();
    CHECK(GetConsoleMode(in, &mode) && mode == in_before);
    CHECK(GetConsoleMode(out, &mode) && mode == out_before);
    CHECK(GetConsoleOutputCP() == 437);
    return check_summary("app console child");
}

void test_interactive() {
    std::fflush(stdout);
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring cmd = L"\"" + std::wstring(exe) + L"\" --console-child";
    STARTUPINFOW si{};
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;   // the child reports through our stdout
    si.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
    si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
    SetHandleInformation(si.hStdOutput, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
    PROCESS_INFORMATION pi{};
    bool started = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW,
                                  nullptr, nullptr, &si, &pi);
    CHECK(started);
    if (!started) return;
    DWORD code = 1;
    if (WaitForSingleObject(pi.hProcess, 60000) != WAIT_OBJECT_0) TerminateProcess(pi.hProcess, 99);
    WaitForSingleObject(pi.hProcess, 5000);
    GetExitCodeProcess(pi.hProcess, &code);
    CHECK(code == 0);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
}

}  // namespace

int main(int argc, char** argv) {
    if (argc > 1 && std::string(argv[1]) == "--console-child") return console_child();
    test_valid_args();
    test_cpus();
    test_memory();
    test_bad_args();
    test_help_and_version();
    test_escape_filter();
    test_utf8_encoder();
    test_pipes();
    test_stop_race();
    test_uncancellable_read();
    test_stop_from_callback();
    test_broken_output();
    test_files_and_missing_handles();
    test_interactive();
    return check_summary("app");
}

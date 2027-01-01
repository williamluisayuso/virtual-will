#pragma once
// Command line and host console. Component: src/app.
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>
#include "vw/interfaces.h"

namespace vw {

struct Config {
    enum class Action { Run, Help, Version } action = Action::Run;
    std::string kernel;     // --kernel <bzImage>   exactly one of kernel / flat
    std::string flat;       // --flat <raw image>
    std::string initrd;     // --initrd <file>      only with --kernel
    std::string cmdline = "console=ttyS0";  // --cmdline <text>, only with --kernel
    std::string disk;       // --disk <raw image>
    bool disk_read_only = false;            // --read-only, only with --disk
    bool net = false;       // --net
    std::vector<PortForward> forwards;      // --forward <port>[:<guest port>], only with --net
    bool display = false;   // --display
    bool sound = false;     // --sound
    unsigned cpus = 1;      // --cpus <n>
    bool no_reboot = false; // --no-reboot
    uint64_t ram_bytes = 256ull << 20;      // --memory <n>[M|G], bare n = MiB
};

// args excludes the program name, UTF-8. Throws std::invalid_argument with a
// message fit to show the user. Enforces layout::kMinRam/kMaxRam.
Config parse_args(const std::vector<std::string>& args);
std::string help_text();
std::string version_text();   // such as "Virtual Will 0.7.0"

// Host terminal. Raw VT mode when interactive; plain when redirected. The
// destructor restores the terminal. Ctrl+A then X calls on_quit; Ctrl+A twice
// sends one Ctrl+A; Ctrl+C goes to the guest.
class Console : public CharSink {
public:
    static std::unique_ptr<Console> create();
    virtual void start_input(std::function<void(const uint8_t*, size_t)> on_input,
                             std::function<void()> on_quit) = 0;
    virtual void stop_input() = 0;   // idempotent; joins; must not hang on a blocked read
};

}  // namespace vw

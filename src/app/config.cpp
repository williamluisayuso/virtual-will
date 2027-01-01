// Command-line parsing and the texts for --help and --version.
#include "vw/app.h"

#include <algorithm>
#include <optional>
#include <set>
#include <stdexcept>
#include <string_view>

#include "vw/layout.h"

namespace vw {
namespace {

[[noreturn]] void fail(const std::string& message) { throw std::invalid_argument(message); }

std::string quoted(std::string_view s) { return "'" + std::string(s) + "'"; }

uint64_t parse_memory(const std::string& text) {
    std::string_view digits = text;
    uint64_t unit = 1ull << 20;
    if (!digits.empty()) {
        char last = digits.back();
        if (last == 'G' || last == 'g') unit = 1ull << 30;
        if (last == 'G' || last == 'g' || last == 'M' || last == 'm') digits.remove_suffix(1);
    }
    if (digits.empty() || digits.find_first_not_of("0123456789") != digits.npos)
        fail("--memory: " + quoted(text) +
             " is not a valid size; use a whole number like 512, 512M or 2G");
    // Every accepted size is far below this cap, so saturating there cannot overflow.
    constexpr uint64_t kCap = 1u << 20;
    uint64_t n = 0;
    for (char c : digits) n = std::min<uint64_t>(n * 10 + uint64_t(c - '0'), kCap);
    uint64_t bytes = n * unit;
    if (bytes < layout::kMinRam || bytes > layout::kMaxRam)
        fail("--memory: " + quoted(text) + " is out of range; choose from " +
             std::to_string(layout::kMinRam >> 20) + "M to " +
             std::to_string(layout::kMaxRam >> 30) + "G");
    return bytes;
}

uint16_t parse_port(std::string_view digits, const std::string& all) {
    unsigned n = 0;
    if (digits.size() <= 5 && digits.find_first_not_of("0123456789") == digits.npos)
        for (char c : digits) n = n * 10 + unsigned(c - '0');
    if (n < 1 || n > 65535)
        fail("--forward: " + quoted(all) + " is not valid; use a port from 1 to 65535, like 8080, or "
             "<port on this PC>:<port in the guest>, like 8080:80");
    return uint16_t(n);
}

unsigned parse_cpus(const std::string& text) {
    if (text.size() != 1 || text[0] < '1' || text[0] > char('0' + layout::kMaxCpus))
        fail("--cpus: " + quoted(text) + " is not valid; use a number from 1 to " + std::to_string(layout::kMaxCpus));
    return unsigned(text[0] - '0');
}

PortForward parse_forward(const std::string& text) {
    const size_t colon = text.find(':');
    const std::string_view all = text;
    const uint16_t host = parse_port(all.substr(0, colon), text);
    return {host, colon == text.npos ? host : parse_port(all.substr(colon + 1), text)};
}

bool is_help(std::string_view a) { return a == "--help" || a == "-h"; }
bool is_version(std::string_view a) { return a == "--version" || a == "-V"; }

}  // namespace

Config parse_args(const std::vector<std::string>& args) {
    Config cfg;
    // Someone asking for help should get it even if the rest is wrong.
    for (const std::string& a : args) {
        if (!is_help(a) && !is_version(a)) continue;
        cfg.action = is_help(a) ? Config::Action::Help : Config::Action::Version;
        return cfg;
    }

    std::set<std::string> seen;
    for (size_t i = 0; i < args.size(); ++i) {
        const std::string& arg = args[i];
        if (arg.size() < 2 || arg[0] != '-')
            fail("unexpected argument " + quoted(arg) +
                 "; to start a guest, use --kernel <file> or --flat <file>");

        size_t eq = arg.find('=');
        std::string name = arg.substr(0, eq);
        std::optional<std::string> inline_value;
        if (eq != std::string::npos) inline_value = arg.substr(eq + 1);

        const bool is_flag = name == "--read-only" || name == "--net" || name == "--no-reboot" || name == "--display" ||
                             name == "--sound" || is_help(name) || is_version(name);
        const bool takes_value = name == "--kernel" || name == "--flat" || name == "--initrd" ||
                                 name == "--cmdline" || name == "--disk" || name == "--memory" ||
                                 name == "--forward" || name == "--cpus";
        if (!is_flag && !takes_value) fail("unknown option " + quoted(name));
        if (is_flag && inline_value) fail(name + " does not take a value");
        if (!seen.insert(name).second && name != "--forward") fail(name + " was given more than once");
        if (is_flag) {
            bool& flag = name == "--net" ? cfg.net : name == "--no-reboot" ? cfg.no_reboot
                       : name == "--display" ? cfg.display : name == "--sound" ? cfg.sound
                       : cfg.disk_read_only;   // no other flag gets here
            flag = true;
            continue;
        }

        std::string value;
        if (inline_value) {
            value = *inline_value;
        } else {
            if (i + 1 == args.size()) fail(name + " needs a value");
            value = args[++i];
            if (value.starts_with("--"))   // almost certainly a forgotten value
                fail(name + " needs a value, but " + quoted(value) +
                     " follows it; if that is the value, write " + name + "=" + value);
        }
        // An empty kernel command line is legitimate; an empty path or size is not.
        if (value.empty() && name != "--cmdline") fail(name + " needs a value that is not empty");

        if (name == "--kernel") cfg.kernel = value;
        else if (name == "--flat") cfg.flat = value;
        else if (name == "--initrd") cfg.initrd = value;
        else if (name == "--cmdline") cfg.cmdline = value;
        else if (name == "--disk") cfg.disk = value;
        else if (name == "--forward") {
            const PortForward f = parse_forward(value);
            for (PortForward other : cfg.forwards)
                if (other.host == f.host)
                    fail("--forward: port " + std::to_string(f.host) + " on this PC was given more than once");
            cfg.forwards.push_back(f);
        }
        else if (name == "--cpus") cfg.cpus = parse_cpus(value);
        else cfg.ram_bytes = parse_memory(value);
    }

    const bool kernel = seen.count("--kernel"), flat = seen.count("--flat");
    if (kernel && flat) fail("--kernel and --flat cannot be used together; choose one guest");
    if (!kernel && !flat)
        fail("no guest was given; use --kernel <bzImage> for Linux or --flat <file> for a raw image");
    for (const char* name : {"--initrd", "--cmdline"})
        if (!kernel && seen.count(name)) fail(std::string(name) + " only works with --kernel");
    if (cfg.disk_read_only && cfg.disk.empty()) fail("--read-only only works with --disk");
    if (!cfg.forwards.empty() && !cfg.net) fail("--forward only works with --net");
    return cfg;
}

std::string help_text() {
    return R"(Virtual Will runs a small virtual machine in this terminal.

Usage:
  virtual-will --kernel <bzImage> [options]   start Linux
  virtual-will --flat <file> [options]        start a raw test image

Options:
  --initrd <file>    initial RAM disk (with --kernel)
  --cmdline <text>   kernel command line (with --kernel; default: console=ttyS0)
  --disk <file>      raw disk image, a multiple of 512 bytes
  --read-only        do not let the guest change the disk (with --disk)
  --net              internet access; this PC and its local network stay blocked
  --forward <port>   open http://localhost:<port> on this PC to reach that port in
                     the guest; 8080:80 uses different ports; can be repeated
                     (with --net; other computers cannot connect)
  --memory <size>    guest RAM, such as 512M or 2G; 16M to 3G (default: 256M)
  --cpus <n>         processor cores, 1 to 8 (default: 1)
  --display          a screen, keyboard and mouse in a window
  --sound            play the guest's sound on this PC; it cannot use the microphone
  --no-reboot        close when the guest reboots, instead of starting it again
  -h, --help         show this help
  -V, --version      show the version

Examples:
  virtual-will --flat bin\guests\hello.bin
  virtual-will --kernel bzImage --initrd initrd.img --memory 1G
  virtual-will --kernel bzImage --disk root.img --cmdline "console=ttyS0 root=/dev/vda"

Keys:
  Ctrl+A X        quit
  Ctrl+A Ctrl+A   send Ctrl+A to the guest
  Ctrl+C goes to the guest. If Ctrl+A X does nothing, use Windows Terminal:
  the shortcut needs a real Windows console.
)";
}

std::string version_text() { return "Virtual Will 0.7.0"; }

}  // namespace vw

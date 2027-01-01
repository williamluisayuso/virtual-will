// Wires the components into one virtual machine and runs it.
#include <windows.h>
#include <intrin.h>

#include <cstdio>
#include <exception>
#include <stdexcept>
#include <string>
#include <vector>

#include "vw/app.h"
#include "vw/audio.h"
#include "vw/boot.h"
#include "vw/hypervisor.h"
#include "vw/io.h"
#include "vw/layout.h"
#include "vw/net.h"
#include "vw/platform.h"
#include "vw/ui.h"

namespace {

constexpr int kUsageError = 2;
constexpr int kVmFailure = 125;   // a VM failure, as opposed to a guest exit code

std::string to_utf8(const wchar_t* w) {
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 0) throw std::runtime_error("could not read the command line");
    std::string s(size_t(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), n, nullptr, nullptr);
    s.pop_back();   // terminating NUL
    return s;
}

// The time-stamp counters of real cores can be tens of cycles (some 20 ns) apart.
// Linux then rejects them and uses a clock that takes a VM exit to read. So tell it
// to accept them, if this processor promises that they all run at the same rate.
bool counters_agree() {
    int r[4];
    __cpuid(r, 0x80000000);
    if (unsigned(r[0]) < 0x80000007) return false;
    __cpuid(r, 0x80000007);
    return r[3] & 1 << 8;   // invariant TSC
}

// One power-on, from a blank machine to a power-off, reset or crash. Building
// everything anew means that nothing of the previous run can leak into the next.
vw::RunResult run_once(const vw::Config& cfg, vw::Console& console, vw::Window* window) {
    using namespace vw;
    // Declaration order matters: later objects hold references to earlier ones.
    GuestMemory mem(cfg.ram_bytes);
    Bus bus;
    auto hv = Hypervisor::create(mem, bus, cfg.cpus);
    auto ioapic = IoApic::create(*hv);
    auto platform = LegacyPlatform::create(*ioapic, *hv, cfg.ram_bytes);
    std::unique_ptr<VirtioBlk> disk;
    if (!cfg.disk.empty())
        disk = VirtioBlk::create(mem, *ioapic, cfg.disk, cfg.disk_read_only);

    std::unique_ptr<UserNet> net;
    std::unique_ptr<VirtioNet> card;
    if (cfg.net) {
        net = UserNet::create();
        card = VirtioNet::create(mem, *ioapic, *net);
    }

    std::unique_ptr<VirtioGpu> gpu;
    std::unique_ptr<VirtioInput> keyboard, tablet;
    if (window) {
        window->set_mode(0, 0);   // nothing of the previous run
        gpu = VirtioGpu::create(mem, *ioapic, *window);
        keyboard = VirtioInput::create(mem, *ioapic, VirtioInput::Kind::Keyboard);
        tablet = VirtioInput::create(mem, *ioapic, VirtioInput::Kind::Tablet);
    }

    std::unique_ptr<Speaker> speaker;
    std::unique_ptr<VirtioSnd> sound;
    if (cfg.sound) {
        speaker = Speaker::create();
        sound = VirtioSnd::create(mem, *ioapic, *speaker);
    }

    CpuEntry entry;
    if (!cfg.kernel.empty()) {
        std::string cmdline = cfg.cmdline;
        // There is no PCI bus, so Linux learns about these from its command line.
        auto add_device = [&](uint64_t base, unsigned gsi) {
            char dev[64];
            std::snprintf(dev, sizeof dev, " virtio_mmio.device=4K@0x%llx:%u",
                          static_cast<unsigned long long>(base), gsi);
            cmdline += dev;
        };
        if (disk) add_device(layout::kVirtioBlkBase, layout::kGsiVirtio);
        if (card) add_device(layout::kVirtioNetBase, layout::kGsiVirtioNet);
        if (window) {
            add_device(layout::kVirtioGpuBase, layout::kGsiVirtioGpu);
            add_device(layout::kKeyboardBase, layout::kGsiKeyboard);
            add_device(layout::kTabletBase, layout::kGsiTablet);
        }
        if (sound) {
            add_device(layout::kSoundBase, layout::kGsiSound);
            // Speakers can take longer to wake up than the one second that Linux waits.
            cmdline += " virtio_snd.msg_timeout_ms=5000";
        }
        if (cfg.cpus > 1 && counters_agree() && cmdline.find("tsc=") == cmdline.npos)
            cmdline += " tsc=reliable";
        entry = load_linux(mem, cfg.kernel, cfg.initrd, cmdline);
    } else {
        entry = load_flat(mem, cfg.flat);
    }
    write_acpi_tables(mem, cfg.cpus);

    auto serial = Serial::create(*ioapic, console);
    ioapic->attach(bus);
    platform->attach(bus);
    serial->attach(bus);
    if (disk) disk->attach(bus);
    if (card) card->attach(bus);
    if (window) {
        gpu->attach(bus);
        keyboard->attach(bus);
        tablet->attach(bus);
    }
    if (sound) sound->attach(bus);
    hv->set_eoi_listener(ioapic.get());
    hv->set_entry(entry);

    // If anything below throws, stops the threads that use the objects above.
    struct Stopper {
        UserNet* net;
        Console& console;
        Window* window;
        Speaker* speaker;
        ~Stopper() {
            console.stop_input();
            if (window) window->disconnect();
            if (speaker) speaker->stop();
            if (net) net->stop();
        }
    } stopper{net.get(), console, window, speaker.get()};
    platform->start();
    if (speaker) speaker->start(*sound);
    if (net) {
        auto deliver = [&](const uint8_t* f, size_t len) { card->receive(f, len); };
        for (PortForward f : net->start(deliver, cfg.forwards))
            std::fprintf(stderr, "warning: port %u is in use by another program or reserved, so it does not "
                                 "lead to the guest; try --forward <another port>:%u\r\n", f.host, f.guest);
    }
    console.start_input(
        [&](const uint8_t* data, size_t len) { serial->receive(data, len); },
        [&] { hv->request_stop(0); });

    if (window)
        window->connect({[&](const InputEvent* e, size_t n) { keyboard->send(e, n); },
                         [&](const InputEvent* e, size_t n) { tablet->send(e, n); },
                         [&] { hv->request_stop(0); }});

    RunResult result = hv->run();

    // Silence every other thread before anything is torn down.
    console.stop_input();
    if (window) window->disconnect();
    if (speaker) speaker->stop();
    platform->stop();
    if (net) net->stop();
    return result;     // the serial port delivers its pending output as it goes
}

int run_vm(const vw::Config& cfg) {
    using namespace vw;
    // Kept across reboots, so that nothing flickers.
    auto console = Console::create();
    auto window = cfg.display ? Window::create() : nullptr;
    RunResult result;
    do result = run_once(cfg, *console, window.get());
    while (result.kind == RunResult::Kind::Reset && !cfg.no_reboot);
    window.reset();
    console.reset();   // restore the terminal before printing diagnostics

    switch (result.kind) {
        case RunResult::Kind::Stopped:
        case RunResult::Kind::Reset:
            return result.exit_code;
        case RunResult::Kind::TripleFault:
            std::fprintf(stderr, "\nvirtual-will: the guest crashed (triple fault)\n%s\n",
                         result.detail.c_str());
            return kVmFailure;
        case RunResult::Kind::Error:
            break;
    }
    std::fprintf(stderr, "\nvirtual-will: the VM stopped unexpectedly\n%s\n",
                 result.detail.c_str());
    return kVmFailure;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    vw::Config cfg;
    try {
        std::vector<std::string> args;
        for (int i = 1; i < argc; ++i) args.push_back(to_utf8(argv[i]));
        cfg = vw::parse_args(args);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "virtual-will: %s\nRun virtual-will --help for usage.\n", e.what());
        return kUsageError;
    }
    try {
        switch (cfg.action) {
            case vw::Config::Action::Help:
                std::fputs(vw::help_text().c_str(), stdout);
                return 0;
            case vw::Config::Action::Version:
                std::printf("%s\n", vw::version_text().c_str());
                return 0;
            case vw::Config::Action::Run:
                break;
        }
        return run_vm(cfg);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "virtual-will: %s\n", e.what());
        return kVmFailure;
    }
}

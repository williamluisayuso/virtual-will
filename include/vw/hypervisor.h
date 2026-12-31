#pragma once
// Owns the WHP partition and its vCPUs. Component: src/core.
#include <cstdint>
#include <memory>
#include <string>
#include "vw/bus.h"
#include "vw/interfaces.h"
#include "vw/memory.h"

namespace vw {

// Initial CPU state: 32-bit protected mode, paging off, interrupts off, flat
// 4 GiB segments. The loader has already written the matching GDT to memory.
struct CpuEntry {
    uint32_t eip = 0;
    uint32_t esp = 0;
    uint32_t ebx = 0;
    uint32_t esi = 0;
    uint64_t gdt_base = 0;
    uint16_t gdt_limit = 0;
    uint16_t cs = 0x10;
    uint16_t ds = 0x18;     // also es, ss, fs, gs
};

struct RunResult {
    enum class Kind { Stopped, Reset, TripleFault, Error } kind = Kind::Error;
    int exit_code = 1;      // from request_stop when Stopped
    std::string detail;     // readable reason plus register dump on failure
};

class Hypervisor : public ApicSink, public VmControl {
public:
    // Throws std::runtime_error with a helpful message (for example, how to turn
    // on "Windows Hypervisor Platform") if the partition cannot be created.
    static std::unique_ptr<Hypervisor> create(GuestMemory& mem, Bus& bus, unsigned cpus = 1);
    virtual void set_eoi_listener(EoiListener* l) = 0;   // before run()
    virtual void set_entry(const CpuEntry& e) = 0;       // before run(); for the first vCPU
    virtual RunResult run() = 0;    // blocks the caller, which becomes the first vCPU's thread
};

}  // namespace vw

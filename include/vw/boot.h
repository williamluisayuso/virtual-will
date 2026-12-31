#pragma once
// Guest image loading and ACPI tables. Component: src/boot.
#include <string>
#include "vw/hypervisor.h"
#include "vw/memory.h"

namespace vw {

// All throw std::runtime_error on bad or oversized input. Paths are UTF-8.

// Linux bzImage through the 32-bit boot protocol. initrd may be empty.
CpuEntry load_linux(GuestMemory& mem, const std::string& kernel,
                    const std::string& initrd, const std::string& cmdline);

// Raw binary at kKernelLoad, entered at its first byte with EBX = RAM bytes.
CpuEntry load_flat(GuestMemory& mem, const std::string& image);

// RSDP, XSDT, FADT, DSDT (with \_S5) and MADT at layout::kAcpiTables.
void write_acpi_tables(GuestMemory& mem, unsigned cpus = 1);

}  // namespace vw

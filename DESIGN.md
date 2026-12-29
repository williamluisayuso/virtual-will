# Virtual Will: design

A small type-2 hypervisor for Windows on x86-64. Windows Hypervisor Platform (WHP)
runs guest code on the real CPU; Virtual Will supplies memory, devices, boot and UI.

## Version 0.4 scope
One vCPU, up to 3 GiB RAM, serial console, one virtio disk, one virtio network card
with outgoing internet access and TCP ports forwarded from this PC, and two guest types: flat test images and Linux
bzImage. Not in scope: graphics, connections from other computers, IPv6, USB, PCI, SMP,
snapshots, BIOS/UEFI.

## Components
| Directory | Responsibility | Interface |
|---|---|---|
| src/core | WHP partition, vCPU loop, instruction emulation, guest RAM | hypervisor.h, memory.h |
| src/platform | IOAPIC, PIC, PIT, RTC, power, reset | platform.h |
| src/io | 16550A serial, virtio-blk, virtio-net | io.h |
| src/net | User-mode network (libslirp) and its firewall | net.h |
| src/boot | Linux and flat loaders, ACPI tables | boot.h |
| src/app | Command line, host console | app.h |
| src/vm | Wires everything together, `wmain` | - |
| guests | Bare-metal test guests | - |

## Rules
1. The guest is untrusted. Its addresses go through GuestMemory::translate; its
   lengths, indices and register values are range-checked. It must never crash,
   hang or corrupt the host process.
2. Copy guest structures to host memory once, then validate the copy (no double fetch).
3. include/vw is the contract. Components depend only on it, not on each other.
4. Device state touched by more than one thread is guarded by a mutex. See the
   locking note in interfaces.h.
5. C++20, namespace vw, RAII for handles, warnings are errors.
6. Every frame passes src/net/firewall.h in both directions. It allows what is known
   to be fine and refuses the rest; keep it that way.
7. The local APIC is emulated by Windows in xAPIC mode; HLT is handled there too.

# Virtual Will: design

A small type-2 hypervisor for Windows on x86-64. Windows Hypervisor Platform (WHP)
runs guest code on the real CPU; Virtual Will supplies memory, devices, boot and UI.

## Version 0.7 scope
One to eight vCPUs, up to 3 GiB RAM, serial console, one virtio disk, one virtio network card
with outgoing internet access and TCP ports forwarded from this PC, and two guest types: flat test images and Linux
bzImage. A window can show a
virtio 2D screen with a keyboard and an absolute mouse, and a virtio sound card plays through Windows. Not in scope: 3D, recording sound, shared
clipboard, connections from other computers, IPv6, USB, PCI,
snapshots, BIOS/UEFI.

## Components
| Directory | Responsibility | Interface |
|---|---|---|
| src/core | WHP partition, vCPU loop, instruction emulation, guest RAM | hypervisor.h, memory.h |
| src/platform | IOAPIC, PIC, PIT, RTC, power, reset | platform.h |
| src/io | 16550A serial, virtio-blk, virtio-net, virtio-gpu (2D), virtio-input, virtio-snd | io.h |
| src/ui | The window: shows the screen, sends keys and mouse | ui.h |
| src/audio | Plays the guest's sound through Windows | audio.h |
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
7. The guest only ever hands pixels to the window. It gets keys and mouse positions
   only while they belong to that window, and nothing else from Windows.
8. Every vCPU has its own thread in WHvRunVirtualProcessor and its own emulator. Any of
   them may call any device at any time, so every device has a lock. All vCPUs stop together:
   set Machine::stop, then cancel each one.
9. The local APIC is emulated by Windows in xAPIC mode; HLT is handled there too.
10. Sound is pulled: whenever Windows has played 10 ms, the speaker's thread asks the card
   for the next 10 ms. The card answers Linux's "start" only when the speaker is ready, and the
   speaker keeps time by itself if Windows gets stuck, because Linux reports an error after
   0.2 s without progress. The guest must never get sound from this PC.

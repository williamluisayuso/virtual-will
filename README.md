# Virtual Will

A small hypervisor for Windows. It runs a guest directly on your CPU through the
Windows Hypervisor Platform, with a text console and an optional virtual disk.

## Requirements
- 64-bit Windows 10 or 11 with "Windows Hypervisor Platform" turned on
- To build: MSYS2 with the UCRT64 GCC toolchain and `make`, installed in `C:\msys64`

## Build and test
From Git Bash or an MSYS2 shell, in this folder:

    /c/msys64/usr/bin/make all guests    # bin/virtual-will.exe and bin/guests/*.bin
    /c/msys64/usr/bin/make test          # unit tests

## Run
In PowerShell, in this folder:

    .\bin\virtual-will.exe --flat bin\guests\hello.bin
    .\bin\virtual-will.exe --flat bin\guests\selftest.bin
    .\bin\virtual-will.exe --help

Press Ctrl+A, then X, to quit. The program returns the guest's exit code, 2 for
wrong usage, or 125 if the VM itself fails or the guest crashes.

| Guest | What it does |
|---|---|
| hello | Prints a greeting |
| selftest | Checks the CPU, memory, timers, ACPI and disk from inside the VM |
| echo | Repeats what you type; `q` powers off |
| triplefault | Crashes on purpose, to show the error report |

With `--disk`, a guest can change the image file. Use a copy, or `--read-only`.

## Linux
Alpine Linux 3.25.1 boots to a login prompt and a working shell. First get
`alpine-virt-3.25.1-x86_64.iso` from alpinelinux.org, put it in `images`, and extract
its `boot/vmlinuz-virt` and `boot/initramfs-virt` into `images/alpine`. Then create
a permanent disk (needs Python, works offline) and start it:

    python tools\install_linux.py
    .\boot-linux.cmd

Log in as `root` (no password; set one with `passwd`) and type `poweroff` to finish.
Always finish that way: Ctrl+A X is like pulling the plug.

Everything is stored in `images/linux-disk.img`. To back it up, copy that file while
the VM is off. It can grow to 4 GB; choose another size with `--size`. There is no
network yet. `.\boot-linux.cmd live` starts a temporary system that forgets everything.

End-to-end tests: `python tests/linux_boot.py basic` (or `disk`, `reboot`,
`installed`, `repeat 5`).

## Status
Version 0.1: one CPU, up to 3 GB of RAM, text console, one disk. Tested on an AMD
CPU only. A reboot from inside the guest ends the VM. See [DESIGN.md](DESIGN.md).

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
Alpine Linux 3.25.1 boots to a login prompt and a working shell:

    .\boot-linux.cmd

Log in as `root` (no password) and type `poweroff` to finish. Alpine runs from
memory here, so files you create are lost at power-off. There is no network.

The script needs `images/alpine-virt-3.25.1-x86_64.iso` from alpinelinux.org, with
`boot/vmlinuz-virt` and `boot/initramfs-virt` extracted into `images/alpine`.
End-to-end tests: `python tests/linux_boot.py basic` (or `disk`, `reboot`, `repeat 5`).

## Status
Version 0.1: one CPU, up to 3 GB of RAM, text console, one disk. Tested on an AMD
CPU only. A reboot from inside the guest ends the VM. See [DESIGN.md](DESIGN.md).

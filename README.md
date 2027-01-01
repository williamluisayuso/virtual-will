# Virtual Will

A small hypervisor for Windows. It runs a guest directly on your CPU through the
Windows Hypervisor Platform, with a text console and an optional virtual disk.

## Requirements
- 64-bit Windows 10 or 11 with "Windows Hypervisor Platform" turned on
- To build: MSYS2 with the UCRT64 GCC toolchain and `make`, installed in `C:\msys64`
- To build: `sh tools/get_libslirp.sh` once. It downloads libslirp, GLib, PCRE2 and
  libffi (7 MB) from MSYS2, checks their signatures and unpacks them in `third_party`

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

Log in as `root` (no password; set one with `passwd`) and type `poweroff` to finish,
or `reboot` to restart.
Always finish that way: Ctrl+A X is like pulling the plug.

Everything is stored in `images/linux-disk.img`. To back it up, copy that file while
the VM is off. It can grow to 4 GB; choose another size with `--size`. `.\boot-linux.cmd live`
starts a temporary system that forgets everything.

### Internet
Linux connects by itself, so `apk add python3` or `wget` just work.
`.\boot-linux.cmd offline` starts without a network card. If your disk was made with
version 0.1, run `python tools\install_linux.py --enable-network` once; it makes a
backup first.

- Linux cannot reach this PC or its local network, only the internet. Names are
  looked up through Windows.
- Other computers cannot connect to Linux. IPv4 only.
- Websites see the traffic as coming from this PC.

### Open a website that runs in Linux
Port 8080 in Linux opens at http://localhost:8080 on this PC, and only there. In Linux:

    apk add python3
    mkdir -p site && echo "Hello from Linux" > site/index.html
    python3 -m http.server 8080 --directory site

For another port, use for example `.\boot-linux.cmd --forward 8080:80`: first the port
on this PC, then the one in Linux. Repeat `--forward` for more ports. The server in
Linux must listen on all addresses (`0.0.0.0`), not only on its own `127.0.0.1`.
Very small servers can stall if 16 or more connections arrive at once.

### A graphical desktop
The Xfce desktop with Firefox, in a window of its own. Create it once (it downloads
packages from Alpine's servers and needs about 1.2 GB), then start it:

    python tools\install_linux.py --desktop
    .\boot-linux.cmd desktop

A desktop that was made before version 0.7 has no sound yet. Shut it down and run
`python tools\install_linux.py --enable-sound` once; it makes a backup first.

It has its own disk, `images/desktop-disk.img`, so the text system stays as it is. It uses
2 GB of memory and 4 processor cores; `--memory 1G` works for light use, and `--cpus 2`
leaves more of the PC to Windows. The user is called `user`, without a
password, and `doas` runs a command as root: `doas apk add gimp`.

- Closing the window shuts Linux down, but programs do not ask about unsaved work first.
  Closing it again offers to switch off by force.
- The mouse moves in and out of the window freely. The window can be resized; the
  picture is scaled.
- The keyboard layout and time zone are copied from Windows during installation.
- Sound plays through whatever Windows uses, such as speakers or headphones. Linux has a
  volume button at the top right, and Windows' volume mixer lists Virtual Will. The first sound after
  a quiet moment can start half a second late. Linux cannot use the microphone.
- There is no 3D or shared clipboard, and the processor draws everything.

End-to-end tests: `python tests/linux_boot.py basic` (or `disk`, `reboot`,
`installed`, `net`, `cpus`, `window`, `sound`, `desktop`, `repeat 5`). Set `VW_EXE` to test another copy of the program.

## Status
Version 0.7: up to 8 CPUs, up to 3 GB of RAM, text console, screen, sound, one disk, internet. Tested on an AMD
CPU only. See [DESIGN.md](DESIGN.md).

"""Create a permanent Alpine Linux disk for Virtual Will. Works offline, except for the desktop.

usage: python tools/install_linux.py [--size GB] [--output FILE]
       python tools/install_linux.py --desktop           (downloads a graphical desktop)
       python tools/install_linux.py --enable-network    (for a disk made before 0.2)
       python tools/install_linux.py --enable-sound      (for a desktop made before 0.7)

Needs bin/virtual-will.exe and the Alpine files in images/ (see README.md).
Never overwrites an existing disk.
"""
import argparse, ctypes, os, re, subprocess, sys, tempfile, threading

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
IMAGES = os.path.join(ROOT, "images")
ISO = os.path.join(IMAGES, "alpine-virt-3.25.1-x86_64.iso")
BOOT = os.path.join(IMAGES, "alpine", "boot")
VM = os.environ.get("VW_EXE") or os.path.join(ROOT, "bin", "virtual-will.exe")
BSDTAR = os.path.join(os.environ["SystemRoot"], "System32", "tar.exe")   # reads ISO files


def cpio(entries):
    """A 'newc' archive, the format Linux unpacks into its initial file system."""
    out = bytearray()
    for inode, (name, mode, data) in enumerate(entries + [("TRAILER!!!", 0, b"")], 1):
        raw = name.encode() + b"\0"
        fields = (inode, mode, 0, 0, 1, 0, len(data), 0, 0, 0, 0, len(raw), 0)
        out += b"070701" + b"".join(b"%08X" % f for f in fields) + raw
        out += b"\0" * (-len(out) % 4) + data
        out += b"\0" * (-len(out) % 4)
    return bytes(out)


def read(*path):
    with open(os.path.join(*path), "rb") as f:
        return f.read()


def write_initrd(work, scripts, files=()):
    """Alpine's own initramfs followed by ours in /vw; Linux unpacks both."""
    entries = [("vw", 0o040755, b""), ("vw/apks", 0o040755, b""), ("vw/apks/x86_64", 0o040755, b"")]
    entries += [(f"vw/{n}", 0o100755, read(ROOT, "tools", n).replace(b"\r\n", b"\n")) for n in scripts]
    entries += [(name, 0o100644, read(path)) for name, path in files]
    base = read(BOOT, "initramfs-virt")
    path = os.path.join(work, "initrd")
    with open(path, "wb") as f:
        f.write(base + b"\0" * (-len(base) % 4) + cpio(entries))
    return path


def run_helper(initrd, script, disk, options="", net=False, timeout=300):
    """Boots a temporary VM that runs one of our scripts on the disk. Returns (ok, log)."""
    vm = subprocess.Popen(
        [VM, "--kernel", os.path.join(BOOT, "vmlinuz-virt"), "--initrd", initrd,
         "--disk", disk, "--memory", "1G", "--no-reboot",
         "--cmdline", f"console=ttyS0,115200 quiet panic=1 rdinit=/vw/{script} {options}".strip()]
        + ["--net"] * net,
        stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    timer = threading.Timer(timeout, vm.kill)
    timer.start()
    log = ""
    try:
        for line in vm.stdout:
            line = line.decode("utf-8", "replace").replace("\r", "")
            log += line
            if line.startswith("VW: "):
                print(line[4:].strip(), flush=True)
        vm.wait()
    finally:
        if not timer.is_alive():
            log += "\ntimed out"
        timer.cancel()
        vm.kill()   # only if we were interrupted
    return "\nVW-INSTALL-OK\n" in "\n" + log, log[-4000:]


def make_sparse(path, size):
    """A new file that only takes up the space Linux really uses."""
    with open(path, "xb"):
        pass
    subprocess.run(["fsutil", "sparse", "setflag", path], stdout=subprocess.DEVNULL)
    # Not truncate(): on Windows, Python would fill the whole file with zeros.
    with open(path, "r+b") as f:
        f.seek(size - 1)
        f.write(b"\0")


def windows_keyboard():
    """The X11 name of the keyboard layout in use, or "us"."""
    language = ctypes.windll.user32.GetKeyboardLayout(0) & 0xFFFF
    exact = {0x0809: "gb", 0x0416: "br", 0x080A: "latam", 0x0807: "ch", 0x100C: "ch", 0x080C: "be", 0x0813: "be"}
    primary = {0x07: "de", 0x0A: "es", 0x0C: "fr", 0x10: "it", 0x16: "pt", 0x13: "nl", 0x15: "pl", 0x1D: "se",
               0x06: "dk", 0x14: "no", 0x0B: "fi", 0x03: "es"}
    # Spanish in the Americas mostly uses the Latin American keyboard.
    if language & 0x3FF == 0x0A and language not in (0x040A, 0x0C0A):
        return "latam"
    return exact.get(language) or primary.get(language & 0x3FF, "us")


def windows_timezone():
    """Such as Europe/Madrid, or UTC if Windows cannot say."""
    try:
        name, error = ctypes.create_unicode_buffer(128), ctypes.c_int(0)
        ctypes.WinDLL("icu").ucal_getDefaultTimeZone(name, 128, ctypes.byref(error))
        return name.value if error.value <= 0 and re.fullmatch(r"[A-Za-z0-9_+/-]+", name.value) else "UTC"
    except OSError:
        return "UTC"


def install(output, size_gb, network, desktop):
    if os.path.exists(output):
        sys.exit(f"{output} already exists. Move or rename it first; it may hold your files.")
    partial = output + ".partial"
    if os.path.exists(partial):
        os.remove(partial)   # left by an interrupted run of this program
    with tempfile.TemporaryDirectory(prefix="vw-install-") as work:
        print("Preparing the installer")
        subprocess.run([BSDTAR, "-xf", ISO, "-C", work, "apks", "boot/modloop-virt"], check=True)
        packages = os.path.join(work, "apks", "x86_64")
        files = [(f"vw/apks/x86_64/{n}", os.path.join(packages, n)) for n in sorted(os.listdir(packages))]
        files.append(("vw/modloop", os.path.join(work, "boot", "modloop-virt")))
        initrd = write_initrd(work, ["install.sh", "network.sh"], files)
        make_sparse(partial, size_gb << 30)
        ok, log = run_helper(initrd, "install.sh", partial, "" if network else "vw_no_network")
        if ok and desktop:
            initrd = write_initrd(work, ["desktop.sh", "sound.sh"])
            options = f"vw_keyboard={windows_keyboard()} vw_timezone={windows_timezone()}"
            ok, log = run_helper(initrd, "desktop.sh", partial, options, net=True, timeout=1800)
        if not ok:
            os.remove(partial)
            sys.exit(log + "\nInstallation failed; nothing was changed.")
    os.rename(partial, output)   # fails rather than overwrites on Windows
    how = "boot-linux.cmd desktop" if desktop else "boot-linux.cmd and log in as root"
    print(f"Done: {output}\nStart it with {how}.")


def change(disk, scripts, net, done):
    """Runs the first script on an existing disk, after making a backup."""
    if not os.path.exists(disk):
        sys.exit(f"{disk} does not exist.")
    backup = os.path.splitext(disk)[0] + "-backup.img"
    if os.path.exists(backup):
        sys.exit(f"{backup} already exists. Move or rename it first.")
    try:
        source = open(disk, "r+b")   # refused while a VM is using the disk
    except PermissionError:
        sys.exit("The disk is in use. Shut Linux down with 'poweroff' first.")
    with source:
        print(f"Saving a backup: {backup}")
        size = os.path.getsize(disk)
        make_sparse(backup, size)
        with open(backup, "r+b") as target:
            for at in range(0, size, 1 << 20):
                block = source.read(1 << 20)
                if block.count(0) != len(block):   # leave empty areas empty
                    target.seek(at)
                    target.write(block)
    with tempfile.TemporaryDirectory(prefix="vw-install-") as work:
        ok, log = run_helper(write_initrd(work, scripts), scripts[0], disk, net=net, timeout=900)
    if not ok:
        sys.exit(log + f"\nThis did not work. Your files are safe in {backup}")
    print(f"Done: {done}. Delete the backup once you are happy with it.")


def main():
    p = argparse.ArgumentParser(description="Create a permanent Alpine Linux disk.")
    p.add_argument("--size", type=int, help="disk size in GB, 1 to 64 (default 4, or 16 with --desktop)")
    p.add_argument("--output", help="the disk file (default images/linux-disk.img or images/desktop-disk.img)")
    p.add_argument("--desktop", action="store_true",
                   help="add the Xfce desktop and Firefox; downloads them from Alpine's servers")
    p.add_argument("--no-network", action="store_true", help="install without network settings")
    p.add_argument("--enable-network", action="store_true",
                   help="back up an existing disk and turn on networking in it")
    p.add_argument("--enable-sound", action="store_true",
                   help="back up an existing desktop disk and add sound to it; needs internet")
    args = p.parse_args()
    if args.desktop + args.no_network + args.enable_network + args.enable_sound > 1:
        p.error("choose only one of --desktop, --no-network, --enable-network and --enable-sound")
    size = args.size if args.size is not None else 16 if args.desktop else 4
    if not (3 if args.desktop else 1) <= size <= 64:
        p.error("--size must be from 1 to 64, and at least 3 with --desktop")
    output = os.path.abspath(args.output or os.path.join(IMAGES, "desktop-disk.img" if args.desktop or args.enable_sound else "linux-disk.img"))
    for needed in (VM, ISO, os.path.join(BOOT, "vmlinuz-virt"), os.path.join(BOOT, "initramfs-virt")):
        if not os.path.exists(needed):
            sys.exit(f"missing: {needed}\nSee README.md for how to get it.")
    if args.enable_network:
        change(output, ["enable_network.sh", "network.sh"], False, "Linux will connect at the next start")
    elif args.enable_sound:
        change(output, ["enable_sound.sh", "sound.sh"], True, "the desktop has sound from the next start")
    else:
        install(output, size, not args.no_network, args.desktop)


if __name__ == "__main__":
    main()

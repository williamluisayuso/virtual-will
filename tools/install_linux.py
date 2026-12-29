"""Create a permanent Alpine Linux disk for Virtual Will. Works offline.

usage: python tools/install_linux.py [--size GB] [--output FILE]
       python tools/install_linux.py --enable-network    (for a disk made before 0.2)

Needs bin/virtual-will.exe and the Alpine files in images/ (see README.md).
Never overwrites an existing disk.
"""
import argparse, os, subprocess, sys, tarfile, tempfile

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


def run_helper(initrd, script, disk, options=""):
    """Boots a temporary VM that runs one of our scripts on the disk. Returns (ok, log)."""
    try:
        vm = subprocess.run(
            [VM, "--kernel", os.path.join(BOOT, "vmlinuz-virt"), "--initrd", initrd,
             "--disk", disk, "--memory", "1G", "--no-reboot",
             "--cmdline", f"console=ttyS0,115200 quiet panic=1 rdinit=/vw/{script} {options}".strip()],
            stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=300)
        log = vm.stdout.decode("utf-8", "replace").replace("\r", "")
    except subprocess.TimeoutExpired as e:
        log = (e.stdout or b"").decode("utf-8", "replace") + "\ntimed out"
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


def install(output, size_gb, network):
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
        if not ok:
            os.remove(partial)
            sys.exit(log + "\nInstallation failed; nothing was changed.")
    os.rename(partial, output)   # fails rather than overwrites on Windows
    print(f"Done: {output}\nStart it with boot-linux.cmd and log in as root.")


def enable_network(disk):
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
        ok, log = run_helper(write_initrd(work, ["enable_network.sh", "network.sh"]), "enable_network.sh", disk)
    if not ok:
        sys.exit(log + f"\nThis did not work. Your files are safe in {backup}")
    print("Done: Linux will connect at the next start. Delete the backup once you are happy with it.")


def main():
    p = argparse.ArgumentParser(description="Create a permanent Alpine Linux disk.")
    p.add_argument("--size", type=int, default=4, help="disk size in GB, 1 to 64 (default 4)")
    p.add_argument("--output", default=os.path.join(IMAGES, "linux-disk.img"), help="the disk file")
    p.add_argument("--no-network", action="store_true", help="install without network settings")
    p.add_argument("--enable-network", action="store_true",
                   help="back up an existing disk and turn on networking in it")
    args = p.parse_args()
    if not 1 <= args.size <= 64:
        p.error("--size must be from 1 to 64")
    for needed in (VM, ISO, os.path.join(BOOT, "vmlinuz-virt"), os.path.join(BOOT, "initramfs-virt")):
        if not os.path.exists(needed):
            sys.exit(f"missing: {needed}\nSee README.md for how to get it.")
    if args.enable_network:
        enable_network(os.path.abspath(args.output))
    else:
        install(os.path.abspath(args.output), args.size, not args.no_network)


if __name__ == "__main__":
    main()

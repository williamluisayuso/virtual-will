"""Create a permanent Alpine Linux disk for Virtual Will. Works offline.

usage: python tools/install_linux.py [--size GB] [--output FILE]

Needs bin/virtual-will.exe and the Alpine files in images/ (see README.md).
Never overwrites an existing disk.
"""
import argparse, os, subprocess, sys, tarfile, tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
IMAGES = os.path.join(ROOT, "images")
ISO = os.path.join(IMAGES, "alpine-virt-3.25.1-x86_64.iso")
BOOT = os.path.join(IMAGES, "alpine", "boot")
VM = os.path.join(ROOT, "bin", "virtual-will.exe")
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


def build_initrd(work):
    """Alpine's own initramfs followed by ours; Linux unpacks both."""
    subprocess.run([BSDTAR, "-xf", ISO, "-C", work, "apks", "boot/modloop-virt"], check=True)
    entries = [("vw", 0o040755, b""), ("vw/apks", 0o040755, b""), ("vw/apks/x86_64", 0o040755, b"")]
    packages = os.path.join(work, "apks", "x86_64")
    for name in sorted(os.listdir(packages)):
        with open(os.path.join(packages, name), "rb") as f:
            entries.append((f"vw/apks/x86_64/{name}", 0o100644, f.read()))
    with open(os.path.join(work, "boot", "modloop-virt"), "rb") as f:
        entries.append(("vw/modloop", 0o100644, f.read()))
    with open(os.path.join(ROOT, "tools", "install.sh"), "rb") as f:
        entries.append(("vw/install.sh", 0o100755, f.read().replace(b"\r\n", b"\n")))
    path = os.path.join(work, "initrd")
    with open(os.path.join(BOOT, "initramfs-virt"), "rb") as f:
        base = f.read()
    with open(path, "wb") as f:
        f.write(base + b"\0" * (-len(base) % 4) + cpio(entries))
    return path


def main():
    p = argparse.ArgumentParser(description="Create a permanent Alpine Linux disk.")
    p.add_argument("--size", type=int, default=4, help="disk size in GB, 1 to 64 (default 4)")
    p.add_argument("--output", default=os.path.join(IMAGES, "linux-disk.img"))
    args = p.parse_args()
    if not 1 <= args.size <= 64:
        p.error("--size must be from 1 to 64")
    for needed in (VM, ISO, os.path.join(BOOT, "vmlinuz-virt"), os.path.join(BOOT, "initramfs-virt")):
        if not os.path.exists(needed):
            sys.exit(f"missing: {needed}\nSee README.md for how to get it.")
    output, partial = os.path.abspath(args.output), os.path.abspath(args.output) + ".partial"
    if os.path.exists(output):
        sys.exit(f"{output} already exists. Move or rename it first; it may hold your files.")

    with tempfile.TemporaryDirectory(prefix="vw-install-") as work:
        print("Preparing the installer")
        initrd = build_initrd(work)
        with open(partial, "wb"):
            pass
        # Sparse: the file only takes up the space Linux really uses.
        subprocess.run(["fsutil", "sparse", "setflag", partial], stdout=subprocess.DEVNULL)
        # Not truncate(): on Windows, Python would fill the whole file with zeros.
        with open(partial, "r+b") as f:
            f.seek((args.size << 30) - 1)
            f.write(b"\0")
        try:
            vm = subprocess.run(
                [VM, "--kernel", os.path.join(BOOT, "vmlinuz-virt"), "--initrd", initrd,
                 "--disk", partial, "--memory", "1G",
                 "--cmdline", "console=ttyS0,115200 quiet panic=1 rdinit=/vw/install.sh"],
                stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=300)
            log = vm.stdout.decode("utf-8", "replace").replace("\r", "")
        except subprocess.TimeoutExpired as e:
            log = (e.stdout or b"").decode("utf-8", "replace") + "\ntimed out"
        if "\nVW-INSTALL-OK\n" not in log:
            os.remove(partial)   # our own unfinished file
            sys.exit(log[-4000:] + "\nInstallation failed; nothing was changed.")
    os.rename(partial, output)   # fails rather than overwrites on Windows
    print(f"Done: {output}\nStart it with boot-linux.cmd and log in as root.")


if __name__ == "__main__":
    main()

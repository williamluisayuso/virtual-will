"""End-to-end test: boot Alpine Linux in Virtual Will and use it over the serial port.

usage: python tests/linux_boot.py basic|disk|reboot|repeat [count]
Needs the Alpine image and extracted boot files in images/ (see README.md).
"""
import hashlib, os, re, shutil, subprocess, sys, tempfile, threading, time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
ISO = os.path.join(ROOT, "images", "alpine-virt-3.25.1-x86_64.iso")
BOOT = os.path.join(ROOT, "images", "alpine", "boot")


class VM:
    def __init__(self, disk=ISO, read_only=True, memory="512M"):
        cmd = [os.path.join(ROOT, "bin", "virtual-will.exe"),
               "--kernel", os.path.join(BOOT, "vmlinuz-virt"),
               "--initrd", os.path.join(BOOT, "initramfs-virt"),
               "--memory", memory, "--disk", disk,
               "--cmdline", "console=ttyS0,115200 modules=loop,squashfs,virtio_blk"]
        if read_only:
            cmd.append("--read-only")
        self.p = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                  stderr=subprocess.STDOUT)
        self.out, self.pos, self.cond, self.eof = "", 0, threading.Condition(), False
        threading.Thread(target=self._pump, daemon=True).start()

    def _pump(self):
        while data := self.p.stdout.read1(65536):
            with self.cond:
                self.out += data.decode("utf-8", "replace").replace("\r", "")
                self.cond.notify_all()
        with self.cond:
            self.eof = True
            self.cond.notify_all()

    def expect(self, pattern, timeout=60):
        end, rx = time.monotonic() + timeout, re.compile(pattern)
        with self.cond:
            while not (m := rx.search(self.out, self.pos)):
                left = end - time.monotonic()
                if left <= 0 or self.eof:
                    raise AssertionError(f"no {pattern!r}; last output:\n{self.out[-2500:]}")
                self.cond.wait(left)
            self.pos = m.end()
            return m

    def send(self, text):
        self.p.stdin.write(text.encode())
        self.p.stdin.flush()

    def login(self):
        self.expect(r"localhost login: ")
        self.send("root\n")
        self.expect(r"localhost:~# ")

    def run(self, command, timeout=60):
        """Runs a shell command; returns (exit status, output)."""
        # The marker is split so that the echoed command line cannot match it.
        self.send(f"{command}; echo END'MARK' $?\n")
        self.expect(r"END'MARK' \$\?\n", timeout)
        start = self.pos
        m = self.expect(r"ENDMARK (\d+)\n", timeout)
        return int(m[1]), self.out[start:m.start()].strip()

    def finish(self, command, timeout=30):
        self.send(command + "\n")
        code = self.p.wait(timeout)
        assert code == 0, f"exit code {code} after {command}\n{self.out[-1500:]}"

    def kill(self):
        if self.p.poll() is None:
            self.p.kill()   # only ever the VM this test started


def session(body, **kw):
    vm = VM(**kw)
    try:
        t = time.monotonic()
        vm.login()
        print(f"login after {time.monotonic() - t:.1f} s")
        body(vm)
    finally:
        vm.kill()


def basic(vm):
    for c in ("uname -a", "free -m", "cat /sys/devices/system/clocksource/clocksource0/current_clocksource",
              "lsblk 2>/dev/null || cat /proc/partitions", "cat /proc/interrupts", "date -u"):
        status, out = vm.run(c)
        print(f"$ {c}\n{out}")
        assert status == 0, c
    guest = int(vm.run("date +%s")[1])
    assert abs(guest - time.time()) <= 2, "guest clock is wrong"
    # Host and guest must agree on how long 10 seconds is.
    t = time.monotonic()
    assert vm.run("sleep 10")[0] == 0
    took = time.monotonic() - t
    print(f"guest 'sleep 10' took {took:.2f} s on the host")
    assert 9.8 < took < 10.6, "guest time runs at the wrong speed"
    # CPU, memory and pipes under load; the answer is checked on the host.
    want = hashlib.sha256(bytes(100 << 20)).hexdigest()
    assert vm.run("head -c 104857600 /dev/zero | sha256sum")[1].split()[0] == want
    # A long burst through the serial port must arrive complete and in order.
    lines = vm.run("seq 1 20000")[1].split("\n")
    assert lines == [str(i) for i in range(1, 20001)], "serial output was damaged"
    bad = vm.run(r"dmesg | grep -iE 'firmware bug|call trace|oops|i/o error|soft lockup|rcu.*stall|nobody cared|TSC.*unstable'")[1]
    assert not bad, "kernel problems:\n" + bad
    vm.finish("poweroff")
    print("PASS basic, clean power-off")


def disk():
    size, extra = os.path.getsize(ISO), 64 << 20
    folder = tempfile.mkdtemp(dir=os.path.join(ROOT, "build", "tmp"))
    try:
        image = os.path.join(folder, "disk.img")
        shutil.copyfile(ISO, image)
        with open(image, "r+b") as f:
            f.truncate(size + extra)
        first = size // 512

        def write(vm):
            status, out = vm.run("L=$(losetup -f); losetup -o %d $L /dev/vda && "
                                 "head -c 33554432 /dev/urandom > /tmp/d && sha256sum < /tmp/d && "
                                 "dd if=/tmp/d of=$L bs=1M conv=fsync 2>&1 && sync" % (first * 512))
            print(out)
            assert status == 0
            vm.digest = re.search(r"[0-9a-f]{64}", out)[0]
            write.digest = vm.digest
            vm.finish("poweroff")

        def read(vm):
            status, out = vm.run(f"dd if=/dev/vda bs=512 skip={first} count=65536 2>/dev/null | sha256sum")
            assert status == 0 and out.split()[0] == write.digest, "data lost after reboot: " + out
            vm.finish("poweroff")

        session(write, disk=image, read_only=False)
        with open(image, "rb") as f:
            original = hashlib.sha256(f.read(size)).hexdigest()
            assert hashlib.sha256(f.read(32 << 20)).hexdigest() == write.digest, "host sees other data"
        with open(ISO, "rb") as f:
            assert hashlib.sha256(f.read()).hexdigest() == original, "write landed outside its area"
        session(read, disk=image, read_only=False)
        print("PASS disk: 32 MiB written, seen by the host, and read back after a second boot")
    finally:
        shutil.rmtree(folder)


if __name__ == "__main__":
    what = sys.argv[1]
    if what == "basic":
        session(basic)
    elif what == "disk":
        disk()
    elif what == "reboot":
        session(lambda vm: vm.finish("reboot"))
        print("PASS reboot ends the VM cleanly")
    elif what == "repeat":
        for _ in range(int(sys.argv[2])):
            session(lambda vm: vm.finish("poweroff"))
        print(f"PASS {sys.argv[2]} boots")
    else:
        sys.exit(__doc__)

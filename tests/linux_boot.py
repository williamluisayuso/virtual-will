"""End-to-end test: boot Alpine Linux in Virtual Will and use it over the serial port.

usage: python tests/linux_boot.py basic|disk|reboot|installed|net|cpus|window|sound|desktop|repeat [count]
Needs the Alpine image and extracted boot files in images/ (see README.md).
"""
import array, concurrent.futures, hashlib, math, os, re, shutil, socket, struct, subprocess, sys, tempfile, threading, time, urllib.request

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
ISO = os.path.join(ROOT, "images", "alpine-virt-3.25.1-x86_64.iso")
BOOT = os.path.join(ROOT, "images", "alpine", "boot")

PROMPT = r"[\w-]+:~# "


def remove(folder):
    """Virus scanners can hold a just-closed image open for a moment."""
    for _ in range(20):
        shutil.rmtree(folder, ignore_errors=True)
        if not os.path.exists(folder):
            return
        time.sleep(0.5)
    print("could not remove", folder)


class VM:
    def __init__(self, disk=ISO, read_only=True, memory="512M", installed=False, net=False, forwards=(), extra=()):
        root = " root=/dev/vda rootfstype=ext4" if installed else ""
        cmd = [os.environ.get("VW_EXE") or os.path.join(ROOT, "bin", "virtual-will.exe"),
               "--kernel", os.path.join(BOOT, "vmlinuz-virt"),
               "--initrd", os.path.join(BOOT, "initramfs-virt"),
               "--memory", memory, "--disk", disk,
               "--cmdline", "console=ttyS0,115200 modules=loop,squashfs,virtio_blk" + root]
        if read_only:
            cmd.append("--read-only")
        if net:
            cmd.append("--net")
        for f in forwards:
            cmd += ["--forward", f]
        cmd += extra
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
        self.expect(r"(localhost|virtual-will) login: ")
        self.send("root\n")
        self.expect(PROMPT)
        # Wide enough that the shell never wraps a command line we look for.
        self.send("stty cols 1000\n")
        self.expect(PROMPT)

    def run(self, command, timeout=60):
        """Runs a shell command; returns (exit status, output)."""
        # The marker is split so that the echoed command line cannot match it.
        self.send(f"{command}; echo END'MARK' $?\n")
        self.expect(r"END'MARK' \$\?\n", timeout)
        start = self.pos
        m = self.expect(r"ENDMARK (\d+)\n", timeout)
        result = int(m[1]), self.out[start:m.start()].strip()
        # Text typed before the prompt is back would be echoed twice.
        self.expect(PROMPT, timeout)
        return result

    def finish(self, command, timeout=30):
        self.send(command + "\n")
        code = self.p.wait(timeout)
        assert code == 0, f"exit code {code} after {command}\n{self.out[-1500:]}"

    def kill(self):
        if self.p.poll() is None:
            self.p.kill()   # only ever the VM this test started
            self.p.wait()   # so that its disk image is closed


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
    bad = vm.run(r"dmesg | grep -iE 'firmware bug|call trace|oops:|i/o error|soft lockup|rcu.*stall|nobody cared|TSC.*unstable'")[1]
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
        remove(folder)


def installed():
    """The permanent system keeps files, settings and accounts, even after a power cut."""
    folder = tempfile.mkdtemp(dir=os.path.join(ROOT, "build", "tmp"))
    try:
        image = os.path.join(folder, "linux.img")
        install = [sys.executable, os.path.join(ROOT, "tools", "install_linux.py"),
                   "--size", "1", "--output", image]
        subprocess.run(install, check=True)
        assert subprocess.run(install, capture_output=True).returncode != 0, "overwrote a disk"
        options = dict(disk=image, read_only=False, installed=True)

        def ok(vm, command):
            status, out = vm.run(command)
            assert status == 0, f"{command}: {out}"
            return out

        def healthy(vm):
            assert ok(vm, "findmnt -no FSTYPE / 2>/dev/null || awk '$2==\"/\"{t=$3} END{print t}' /proc/mounts") == "ext4"
            bad = vm.run(r"dmesg | grep -iE 'ext4-fs error|i/o error|call trace|oops:|nobody cared'")[1]
            assert not bad, bad
            crashed = vm.run("rc-status --crashed")[1]
            assert not crashed, "services failed: " + crashed

        def first(vm):
            healthy(vm)
            print(ok(vm, "df -h /"))
            first.sum = ok(vm, "head -c 50000000 /dev/urandom > /root/data && sha256sum < /root/data")
            ok(vm, "echo 'remember me' > /root/note && adduser -D tester && modprobe tun")
            vm.finish("poweroff")

        def second(vm):
            healthy(vm)
            assert ok(vm, "sha256sum < /root/data") == first.sum, "file changed"
            assert ok(vm, "cat /root/note; id -un tester") == "remember me\ntester"
            ok(vm, "echo saved > /root/before-cut && sync")
            vm.send("dd if=/dev/zero of=/root/junk bs=1M count=200\n")
            time.sleep(0.3)   # cut the power while Linux is writing

        def third(vm):
            healthy(vm)
            out = ok(vm, "cat /root/before-cut")
            assert out == "saved", f"synced file reads {out!r}; again: {vm.run('od -c /root/before-cut; dmesg | tail -5')}"
            assert ok(vm, "sha256sum < /root/data") == first.sum, "file changed"
            vm.finish("poweroff")

        for body in (first, second, third):
            session(body, **options)
        print("PASS installed: everything survived a power-off and a power cut")
    finally:
        remove(folder)


def reachable(address, port):
    try:
        socket.create_connection((address, port), 2).close()
        return True
    except OSError:
        return False


def network():
    """Internet works; this PC and its network do not; the upgrade keeps files. Needs internet."""
    url = "https://dl-cdn.alpinelinux.org/alpine/v3.25/releases/x86_64/" + os.path.basename(ISO)
    with open(ISO, "rb") as f:
        want = hashlib.sha256(f.read()).hexdigest()
    # Real targets, each proven reachable from Windows first: our own server on
    # this PC, Windows file sharing on its LAN address, and the router.
    server = socket.create_server(("127.0.0.1", 0))
    probe = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    probe.connect(("192.0.2.1", 9))   # sends nothing; only picks the LAN address
    lan = probe.getsockname()[0]
    routes = subprocess.run(["route", "print", "-4", "0.0.0.0"], capture_output=True).stdout.decode("ascii", "replace")
    router = re.search(r"0\.0\.0\.0\s+0\.0\.0\.0\s+([\d.]+)", routes)
    targets = [("10.0.2.2", server.getsockname()[1]), ("127.0.0.1", server.getsockname()[1])]
    candidates = [(lan, p) for p in (445, 135)] + ([(router[1], p) for p in (53, 80, 443)] if router else [])
    found = [t for t in candidates if reachable(*t)]
    print(f"local targets open from Windows: {len(found)} (this PC: {sum(t[0] == lan for t in found)})")
    targets += found

    with socket.create_server(("127.0.0.1", 0)) as a, socket.create_server(("127.0.0.1", 0)) as b:
        web, up = a.getsockname()[1], b.getsockname()[1]   # two free ports
    folder = tempfile.mkdtemp(dir=os.path.join(ROOT, "build", "tmp"))
    try:
        image = os.path.join(folder, "linux.img")
        tool = [sys.executable, os.path.join(ROOT, "tools", "install_linux.py"), "--output", image]
        subprocess.run(tool + ["--size", "1", "--no-network"], check=True, stdout=subprocess.DEVNULL)
        options = dict(disk=image, read_only=False, installed=True)

        def ok(vm, command, timeout=60):
            status, out = vm.run(command, timeout)
            assert status == 0, f"{command}: {out}"
            return out

        def healthy(vm):
            assert not vm.run("rc-status --crashed")[1]
            bad = vm.run("dmesg | grep -iE 'virtio_net.*(error|fail)|call trace|nobody cared|netdev watchdog'")[1]
            assert not bad, bad

        def before(vm):
            ok(vm, "echo mine > /root/note")
            vm.finish("poweroff")

        def online(vm):
            assert ok(vm, "cat /root/note") == "mine", "the upgrade lost a file"
            ok(vm, "ip -4 addr show eth0 | grep -q 10.0.2.15")
            ok(vm, "apk update && apk add curl", 90)
            print(ok(vm, "curl --version | head -1"))
            t = time.monotonic()
            got = ok(vm, f"curl -fsS {url} | sha256sum", 100).split()[0]
            took = time.monotonic() - t
            assert got == want, "a large download was damaged"
            print(f"68 MiB download: correct, {os.path.getsize(ISO) * 8 / took / 1e6:.0f} Mbit/s")
            ok(vm, "for i in $(seq 30); do curl -fsS -m 30 -o /dev/null https://dl-cdn.alpinelinux.org/alpine/MIRRORS.txt & p=\"$p $!\"; done; "
                   "for x in $p; do wait $x || exit_bad=1; done; [ -z \"$exit_bad\" ]")
            for address, port in targets:
                t = time.monotonic()
                status, _ = vm.run(f"nc -w 8 {address} {port} </dev/null")
                assert status != 0, "the guest reached a local service"
                # The guest's own 127.0.0.1 never leaves the VM; the rest is refused quickly.
                assert time.monotonic() - t < 4, "refused too slowly"
            server.settimeout(0.2)
            try:
                server.accept()
                raise AssertionError("the guest reached this PC")
            except TimeoutError:
                pass
            print(f"blocked: all {len(targets)} local targets")
            # A website in Linux, seen from Windows and only from here.
            ok(vm, "apk add -q busybox-extras && mkdir /root/www && echo hello from linux > /root/www/index.html && "
                   "head -c 30000000 /dev/urandom > /root/www/big && httpd -p 80 -h /root/www", 60)
            big = ok(vm, "sha256sum /root/www/big").split()[0]
            site = f"http://127.0.0.1:{web}/"

            def fetch(path):
                with urllib.request.urlopen(site + path, timeout=30) as r:
                    return r.read()

            assert fetch("index.html") == b"hello from linux\n"
            t = time.monotonic()
            assert hashlib.sha256(fetch("big")).hexdigest() == big, "a file from the guest was damaged"
            print(f"30 MB from Linux to Windows: correct, {240 / (time.monotonic() - t):.0f} Mbit/s")
            # Six at once, like a browser.
            with concurrent.futures.ThreadPoolExecutor(6) as pool:
                pages = list(pool.map(fetch, ["index.html"] * 200))
            assert pages == [b"hello from linux\n"] * 200
            ok(vm, "(nc -l -p 81 > /root/up &) ; sleep 0.5")
            data = os.urandom(20_000_000)
            with socket.create_connection(("127.0.0.1", up), 10) as s:
                s.sendall(data)
                s.shutdown(socket.SHUT_WR)
                s.settimeout(30)
                s.recv(1)   # returns when the guest has read everything
            assert ok(vm, "sha256sum < /root/up").split()[0] == hashlib.sha256(data).hexdigest()
            assert not reachable(lan, web), "the website is open to the local network"
            # The forwarded port is no way back into this PC.
            ok(vm, "killall httpd; sleep 1")
            here = server.getsockname()[1]
            assert vm.run(f"curl -sS -m 5 --local-port 80 http://10.0.2.2:{here}/")[0] != 0
            try:
                server.accept()
                raise AssertionError("the guest reached this PC")
            except TimeoutError:
                pass
            print("website in Linux: opens from this PC only")
            # Lose the connection in the middle of a download, then resume it.
            ok(vm, f"(curl -sS --limit-rate 4M -m 6 -o /root/iso {url}; true) & sleep 2; ip link set eth0 down; sleep 1; wait; "
                   "ls -l /root/iso; rc-service networking restart >/dev/null 2>&1", 40)
            ok(vm, f"curl -fsS -C - -o /root/iso {url}", 100)
            assert ok(vm, "sha256sum < /root/iso").split()[0] == want, "resumed download is damaged"
            healthy(vm)
            # Shut down while data is still arriving.
            vm.send(f"curl -s -o /dev/null {url} &\n")
            time.sleep(0.5)
            vm.finish("poweroff")

        def offline(vm):
            healthy(vm)
            assert vm.run("ip link show eth0")[0] != 0
            ok(vm, "ping -c 1 127.0.0.1 && curl --version")   # the package was kept
            vm.finish("poweroff")

        session(before, **options)
        def digest(path):
            with open(path, "rb") as f:
                return hashlib.file_digest(f, "sha256").digest()

        original = digest(image)
        subprocess.run(tool + ["--enable-network"], check=True, stdout=subprocess.DEVNULL)
        assert digest(os.path.join(folder, "linux-backup.img")) == original, "the backup differs"
        session(online, net=True, forwards=(f"{web}:80", f"{up}:81"), **options)
        session(offline, **options)
        print("PASS net")
    finally:
        server.close()
        remove(folder)


def process_use(pid):
    """(handles, threads, memory in MiB) of a process, from Windows."""
    out = subprocess.run(["powershell", "-NoProfile", "-Command",
                          f"$p = Get-Process -Id {pid}; \"$($p.HandleCount) $($p.Threads.Count) $($p.PrivateMemorySize64)\""],
                         capture_output=True, text=True, check=True).stdout.split()
    return int(out[0]), int(out[1]), int(out[2]) >> 20


def reboot():
    """Reboots restart Linux in the same process, keep the disk, and leak nothing."""
    with socket.create_server(("127.0.0.1", 0)) as s:
        port = s.getsockname()[1]
    folder = tempfile.mkdtemp(dir=os.path.join(ROOT, "build", "tmp"))
    try:
        image = os.path.join(folder, "linux.img")
        subprocess.run([sys.executable, os.path.join(ROOT, "tools", "install_linux.py"), "--size", "1",
                        "--output", image], check=True, stdout=subprocess.DEVNULL)
        rounds, use = 8, []

        def ok(vm, command):
            status, out = vm.run(command)
            assert status == 0, f"{command}: {out}"
            return out

        def body(vm):
            ids = set()
            for i in range(rounds):
                if i:
                    # Every other time without a shutdown, like a reset button.
                    vm.send("sync; reboot -f\n" if i % 2 else "reboot\n")
                    vm.login()
                    assert ok(vm, "cat /root/count") == str(i - 1), "the disk lost a change"
                ids.add(ok(vm, "cat /proc/sys/kernel/random/boot_id"))
                assert float(ok(vm, "cut -d' ' -f1 /proc/uptime")) < 30
                assert abs(int(ok(vm, "date +%s")) - time.time()) <= 2, "the clock is wrong"
                ok(vm, "ip -4 addr show eth0 | grep -q 10.0.2.15")
                ok(vm, "ping -c 1 -W 3 10.0.2.2")
                bad = vm.run(r"rc-status --crashed; dmesg | grep -iE 'ext4-fs error|i/o error|call trace|oops:|nobody cared'")[1]
                assert not bad, bad
                vm.send("echo page | nc -l -p 8080\n")
                time.sleep(0.5)
                with socket.create_connection(("127.0.0.1", port), 5) as s:
                    s.shutdown(socket.SHUT_WR)
                    assert s.recv(100) == b"page\n", "the forwarded port is dead after a reboot"
                vm.expect(PROMPT)
                ok(vm, f"echo {i} > /root/count")
                use.append(process_use(vm.p.pid))
            assert len(ids) == rounds, "Linux did not really restart"
            vm.finish("poweroff")

        session(body, disk=image, read_only=False, installed=True, net=True, forwards=(f"{port}:8080",))
        print("handles, threads, MiB after each start:", *use)
        assert use[-1][0] <= use[1][0] + 10 and use[-1][1] <= use[1][1] + 3 and use[-1][2] <= use[1][2] + 64, "a reboot leaks"

        session(lambda vm: vm.finish("reboot"), disk=image, read_only=False, installed=True, extra=["--no-reboot"])
        print(f"PASS reboot: {rounds} starts in one window")
    finally:
        remove(folder)


def cpus():
    """Four CPUs: every byte survives when all of them write, restart and stop at once."""
    folder = tempfile.mkdtemp(dir=os.path.join(ROOT, "build", "tmp"))
    # Each CPU has its own writer; a fifth load keeps the network and serial port busy.
    busy = ("mkdir -p /root/w; for c in 0 1 2 3; do (while :; do taskset -c $c dd if=/dev/urandom of=/root/w/$c "
            "bs=64k count=64 conv=fsync 2>/dev/null; done) & done; (while :; do ping -c 1 -W 1 10.0.2.2; done) >/dev/null 2>&1 & true")
    try:
        image = os.path.join(folder, "linux.img")
        subprocess.run([sys.executable, os.path.join(ROOT, "tools", "install_linux.py"), "--size", "1",
                        "--output", image], check=True, stdout=subprocess.DEVNULL)

        def ok(vm, command, timeout=60):
            status, out = vm.run(command, timeout)
            assert status == 0, f"{command}: {out}"
            return out

        def healthy(vm):
            assert ok(vm, "nproc") == "4"
            assert ok(vm, "cat /sys/devices/system/clocksource/clocksource0/current_clocksource") in ("tsc", "tsc-early")
            assert abs(int(ok(vm, "date +%s")) - time.time()) <= 2, "the clock is wrong"
            bad = vm.run(r"dmesg | grep -iE 'ext4-fs error|i/o error|call trace|oops:|nobody cared|lockup|unstable|rcu.*stall|not responding|marking tsc'")[1]
            assert not bad, bad

        check = ("for i in 0 1 2 3 4 5; do (sha256sum < /root/f$i | cut -c1-64 | cmp - /root/s$i || touch /tmp/bad) & done; "
                 "wait; [ ! -e /tmp/bad ]")

        def body(vm):
            healthy(vm)
            for c in (1, 2, 3):   # off and on again
                ok(vm, f"echo 0 > /sys/devices/system/cpu/cpu{c}/online && [ $(nproc) = 3 ] && "
                       f"echo 1 > /sys/devices/system/cpu/cpu{c}/online && [ $(nproc) = 4 ]")
            ok(vm, "for i in 0 1 2 3 4 5; do (head -c 40000000 /dev/urandom | tee /root/f$i | sha256sum | cut -c1-64 > /root/s$i) & done; wait; sync; "
                   "echo 3 > /proc/sys/vm/drop_caches")
            ok(vm, check)
            for i in range(6):
                vm.run(busy)
                time.sleep(1.5)
                vm.send("reboot -f\n" if i % 2 else "reboot\n")
                vm.login()
                healthy(vm)
                ok(vm, check)
            vm.run(busy)
            time.sleep(1)
            vm.finish("poweroff")

        def after(vm):   # that shutdown must leave perfect files and a perfect file system
            healthy(vm)
            ok(vm, check)
            out = ok(vm, "sync; echo u > /proc/sysrq-trigger; sleep 2; e2fsck -fn /dev/vda 2>&1")
            assert "Pass 5" in out, out
            vm.finish("poweroff -f")

        for step in (body, after):
            session(step, disk=image, read_only=False, installed=True, net=True, extra=["--cpus", "4"])
        print("PASS cpus: 240 MB checked after each of 6 restarts with every CPU busy")
    finally:
        remove(folder)


def window_test():
    """The screen shows exactly what Linux drew; typing, rebooting and closing work."""
    import window

    def same_picture(vm, w):
        # Linux's own copy of the screen, by way of a checksum of each 4th of it.
        # The unused byte of every pixel is dropped on both sides.
        time.sleep(1)
        assert vm.run("[ $(cat /sys/class/graphics/fb0/stride) = 5120 ]")[0] == 0
        width, height, data = w.grab(really=True)
        assert (width, height) == (1280, 800)
        part = len(data) // 4
        for i in range(4):
            got = bytearray(data[i * part:(i + 1) * part])
            got[3::4] = bytes(part // 4)
            want = vm.run(f"dd if=/tmp/fb bs={part} skip={i} count=1 2>/dev/null | sha256sum")[1].split()[0]
            assert hashlib.sha256(got).hexdigest() == want, f"the window differs from the screen in quarter {i}"

    def body(vm):
        w = window.Window(vm.p.pid)
        w.type("root\n")
        time.sleep(1.5)
        keys = "abcdefghijklmnopqrstuvwxyz ABCDEFGHIJKLMNOPQRSTUVWXYZ 0123456789 !@#%^&*()_+-=[]{};:,.<>/?|~`"
        w.type(f"echo '{keys}' > /tmp/typed; clear\n")
        time.sleep(2)
        assert vm.run("cat /tmp/typed")[1] == keys, "typing went wrong: " + vm.run("cat /tmp/typed")[1]
        # A picture with every byte value, written by Linux and compared here.
        w.show(True)   # before drawing, so that only ordinary painting is seen
        vm.run("echo 0 > /sys/class/graphics/fbcon/cursor_blink; chvt 2; sleep 1")
        vm.run("for i in $(seq 0 255); do printf \"\\\\$(printf %03o $i)\\\\$(printf %03o $(((i * 7 + 3) % 256)))\\\\$(printf %03o $((255 - i)))\\\\000\"; done > /tmp/row; "
               "while [ $(wc -c < /tmp/row) -lt 4096000 ]; do cat /tmp/row /tmp/row /tmp/row > /tmp/r2; mv /tmp/r2 /tmp/row; done; "
               "head -c 4096000 /tmp/row > /tmp/fb; cat /tmp/fb > /dev/fb0")
        same_picture(vm, w)
        w.show(False)
        handle = w.h
        vm.send("reboot\n")
        vm.login()
        w = window.Window(vm.p.pid)
        assert w.h == handle, "the window was replaced"
        bad = vm.run(r"dmesg | grep -iE 'virtio_gpu.*error|response 0x12|call trace|nobody cared'")[1]
        assert not bad, bad
        # Linux that ignores the power key can be switched off by force.
        vm.run("killall acpid; rc-service acpid stop")
        w.close()
        time.sleep(1)
        assert "shutting down" in w.title() and vm.p.poll() is None
        w.close()
        window.answer(vm.p.pid, yes=False)
        time.sleep(0.5)
        assert vm.p.poll() is None
        w.close()
        window.answer(vm.p.pid, yes=True)
        assert vm.p.wait(10) == 0

    session(body, extra=["--display"])
    print("PASS window: exact picture, typing, reboot and closing")


class Listener:
    """Records what Windows plays from a VM, for a number of seconds."""

    def __init__(self, vm, seconds):
        self.file = os.path.join(ROOT, "build", "tmp", f"heard-{vm.p.pid}.raw")
        self.p = subprocess.Popen([os.path.join(ROOT, "bin", "listen.exe"), str(vm.p.pid), str(seconds), self.file],
                                  stdout=subprocess.PIPE, text=True)
        line = self.p.stdout.readline().strip()
        assert line == "listening", line

    def result(self):
        """The samples of the left side."""
        assert self.p.wait(60) == 0
        sound = array.array("h")
        with open(self.file, "rb") as f:
            sound.frombytes(f.read())
        os.remove(self.file)
        assert all(abs(a - b) <= 2 for a, b in zip(sound[0::2], sound[1::2])), "left and right differ"
        return sound[0::2]


def check_tone(heard, seconds, period=48):
    """A steady tone of one length without gaps, clicks or silence inside."""
    loud = [i for i, v in enumerate(heard) if abs(v) > 20]
    assert loud, "nothing was heard"
    first, last = loud[0], loud[-1]
    length = (last - first) / 48000
    peak = max(abs(v) for v in heard[first:last])
    # A clean tone repeats itself exactly, whatever Windows' volume for it is.
    bad = [i for i in range(first + 2 * period, last - period) if abs(heard[i] - heard[i - period]) > max(3, peak // 20)]
    print(f"heard {length:.3f} s of {seconds} s, peak {peak}, {len(bad)} wrong samples")
    assert not bad, f"clicks or gaps, the first after {(bad[0] - first) / 48000:.3f} s"
    assert abs(length - seconds) < 0.01


def make_tone(vm, seconds):
    """Writes /tmp/tone: 1000 Hz, rather quiet, 16-bit stereo at 48 kHz."""
    wave = [round(600 * math.sin(2 * math.pi * i / 48)) for i in range(48)]
    octal = "".join("\\%03o" % b for v in wave for b in struct.pack("<hh", v, v))
    vm.run("rm -f /tmp/period")
    for part in range(0, len(octal), 400):   # in pieces, as a terminal line has a limit
        vm.run(f"printf '{octal[part:part + 400]}' >> /tmp/period")
    out = vm.run(f"yes /tmp/period | head -n {1000 * seconds} | xargs cat > /tmp/tone; chmod a+r /tmp/tone; wc -c < /tmp/tone")[1]
    assert out == str(192000 * seconds), out


def sound():
    """Needs internet, for the program that plays. The tone is a quiet one."""
    def body(vm):
        vm.run("setup-interfaces -a < /dev/null; ifup eth0; "
               "echo https://dl-cdn.alpinelinux.org/alpine/v3.25/main > /etc/apk/repositories")
        status, out = vm.run("apk add -q --no-progress alsa-utils && modprobe virtio_snd && sleep 1 && aplay -l", 120)
        print(out[-300:])
        assert status == 0 and "card 0" in out
        assert vm.run("cat /sys/module/virtio_snd/parameters/msg_timeout_ms")[1] == "5000"
        assert vm.run("arecord -l 2>&1 | grep -c card")[1] == "0", "there is a microphone"
        play = "aplay -q -D hw:0,0 -t raw -f S16_LE -r 48000 -c 2"
        make_tone(vm, 5)
        for cpu_load in (False, True):
            if cpu_load:
                vm.run("for i in 1 2; do sha256sum /dev/zero & done")
            ear = Listener(vm, 9)
            t = time.monotonic()
            status, out = vm.run(f"{play} /tmp/tone 2>&1")
            assert status == 0, (status, out, vm.run("dmesg | tail -n 5")[1])
            print(f"played in {time.monotonic() - t:.2f} s" + ", with two busy programs" * cpu_load)
            check_tone(ear.result(), 5)
        vm.run("killall sha256sum")
        # Programs that stop in the middle, over and over.
        make_tone(vm, 1)
        assert vm.run(f"for i in $(seq 10); do timeout -s KILL 0.3 {play} /tmp/tone; done; {play} /tmp/tone", 60)[0] == 0
        bad = vm.run(r"dmesg | grep -v 'ommand line' | grep -iE 'snd|call trace|nobody cared'")[1]
        assert not bad, bad
        # Reboot while it plays.
        vm.send(f"(while true; do {play} /tmp/tone; done) > /dev/null 2>&1 &\n")
        time.sleep(1.5)
        vm.send("reboot\n")
        vm.login()
        vm.finish("poweroff")

    session(body, net=True, extra=["--sound", "--cpus", "2"])
    print("PASS sound: exact, without gaps, under load, and no microphone")


def desktop():
    """Installs the desktop from scratch and uses it. Needs internet; takes some minutes."""
    import window
    folder = tempfile.mkdtemp(dir=os.path.join(ROOT, "build", "tmp"))
    try:
        image = os.path.join(folder, "desktop.img")
        subprocess.run([sys.executable, os.path.join(ROOT, "tools", "install_linux.py"), "--desktop",
                        "--output", image], check=True)

        def body(vm):
            w = window.Window(vm.p.pid)
            assert vm.run("for i in $(seq 60); do pgrep -x xfdesktop && break; sleep 0.5; done", 40)[1], "no desktop"
            time.sleep(5)
            crashed = vm.run("rc-status --crashed")[1]
            assert not crashed, crashed
            assert vm.run("su user -c 'doas id -un'")[1] == "root"
            w.click(568, 776)   # the terminal in the dock
            opened = vm.run("for i in $(seq 40); do pgrep -P $(pgrep -x xfce4-terminal || echo 0) && break; sleep 0.5; done", 40)[1]
            time.sleep(2)
            w.save(os.path.join(ROOT, "build", "tmp", "desktop-click.png"))
            assert opened, "the click did not open a terminal; see build/tmp/desktop-click.png"
            w.type("mkdir typed\n")
            time.sleep(1)
            w.save(os.path.join(ROOT, "build", "tmp", "desktop.png"))
            assert vm.run("rmdir /home/user/typed")[0] == 0, "typing did not work; see build/tmp/desktop.png"
            make_tone(vm, 3)
            ear = Listener(vm, 7)
            status, out = vm.run("su user -c 'XDG_RUNTIME_DIR=/run/user/1000 pacat --raw --rate=48000 --format=s16le "
                                 "--channels=2 /tmp/tone' 2>&1")
            assert status == 0, out
            check_tone(ear.result(), 3)
            w.click(1158, 13)   # the volume button
            time.sleep(1)
            w.save(os.path.join(ROOT, "build", "tmp", "desktop-volume.png"))
            w.click(1158, 13)
            w.click(664, 776)   # Firefox in the dock
            browser = vm.run("for i in $(seq 40); do pgrep -f firefox-esr && break; sleep 0.5; done", 40)[1]
            time.sleep(8)
            w.save(os.path.join(ROOT, "build", "tmp", "desktop-firefox.png"))
            assert browser, "Firefox did not open; see build/tmp/desktop-firefox.png"
            t = time.monotonic()
            w.close()
            assert vm.p.wait(40) == 0
            print(f"closing the window: off after {time.monotonic() - t:.1f} s")

        for _ in range(2):   # the second start finds a disk that was shut down properly
            session(body, disk=image, read_only=False, installed=True, net=True, memory="2G", extra=["--display", "--sound", "--cpus", "4"])
        print("PASS desktop")
    finally:
        remove(folder)


if __name__ == "__main__":
    what = sys.argv[1]
    if what == "basic":
        session(basic)
    elif what == "disk":
        disk()
    elif what == "installed":
        installed()
    elif what == "net":
        network()
    elif what == "cpus":
        cpus()
    elif what == "window":
        window_test()
    elif what == "sound":
        sound()
    elif what == "desktop":
        desktop()
    elif what == "reboot":
        reboot()
    elif what == "repeat":
        for _ in range(int(sys.argv[2])):
            session(lambda vm: vm.finish("poweroff"))
        print(f"PASS {sys.argv[2]} boots")
    else:
        sys.exit(__doc__)

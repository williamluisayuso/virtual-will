"""Looks at and types into the Virtual Will window of a process, for the tests."""
import ctypes as C, ctypes.wintypes as W, struct, time, zlib

user, gdi = C.WinDLL("user32", use_last_error=True), C.WinDLL("gdi32")
user.SetProcessDpiAwarenessContext.argtypes = [C.c_void_p]
user.SetProcessDpiAwarenessContext(C.c_void_p(-4))
for f, r, a in ((user.FindWindowExW, W.HWND, [W.HWND, W.HWND, W.LPCWSTR, W.LPCWSTR]),
                (user.GetWindowThreadProcessId, W.DWORD, [W.HWND, C.c_void_p]),
                (user.PostMessageW, W.BOOL, [W.HWND, W.UINT, W.WPARAM, W.LPARAM]),
                (user.GetDC, W.HDC, [W.HWND]), (user.ReleaseDC, C.c_int, [W.HWND, W.HDC]),
                (user.PrintWindow, W.BOOL, [W.HWND, W.HDC, W.UINT]),
                (user.GetClientRect, W.BOOL, [W.HWND, C.c_void_p]),
                (user.GetWindowTextW, C.c_int, [W.HWND, W.LPWSTR, C.c_int]),
                (user.SetWindowPos, W.BOOL, [W.HWND, W.HWND] + [C.c_int] * 4 + [W.UINT]),
                (gdi.CreateCompatibleDC, W.HDC, [W.HDC]), (gdi.DeleteDC, W.BOOL, [W.HDC]),
                (gdi.CreateDIBSection, W.HBITMAP, [W.HDC, C.c_void_p, W.UINT, C.c_void_p, W.HANDLE, W.DWORD]),
                (gdi.SelectObject, W.HGDIOBJ, [W.HDC, W.HGDIOBJ]), (gdi.DeleteObject, W.BOOL, [W.HGDIOBJ])):
    f.restype, f.argtypes = r, a

gdi.BitBlt.argtypes = [W.HDC] + [C.c_int] * 4 + [W.HDC, C.c_int, C.c_int, W.DWORD]
user.GetDlgItem.restype, user.GetDlgItem.argtypes = W.HWND, [W.HWND, C.c_int]

KEYDOWN, KEYUP, MOVE, LDOWN, LUP, RDOWN, RUP, WHEEL, CLOSE = 0x100, 0x101, 0x200, 0x201, 0x202, 0x204, 0x205, 0x20A, 0x10
# US layout: character to (scan code, shift).
SCAN = {}
for row, first in (("1234567890-=", 2), ("qwertyuiop[]", 16), ("asdfghjkl;'`", 30), ("\\zxcvbnm,./", 43)):
    for i, c in enumerate(row):
        SCAN[c] = (first + i, False)
for a, b in zip("!@#$%^&*()_+QWERTYUIOP{}ASDFGHJKL:\"~|ZXCVBNM<>?", "1234567890-=qwertyuiop[]asdfghjkl;'`\\zxcvbnm,./"):
    SCAN[a] = (SCAN[b][0], True)
SCAN.update({" ": (57, False), "\n": (28, False), "\t": (15, False)})


class Window:
    def __init__(self, pid, timeout=10):
        end = time.monotonic() + timeout
        while time.monotonic() < end:
            h = None
            while h := user.FindWindowExW(None, h, "VirtualWillScreen", None):
                owner = W.DWORD()
                user.GetWindowThreadProcessId(h, C.byref(owner))
                if owner.value == pid:
                    self.h = h
                    # Off the screen, so that the real mouse does not take part.
                    # 0x15: keep the size, order and active window.
                    user.SetWindowPos(h, None, -5000, 100, 0, 0, 0x15)
                    time.sleep(0.2)
                    return
            time.sleep(0.05)
        raise AssertionError("no window appeared")

    def size(self):
        r = W.RECT()
        user.GetClientRect(self.h, C.byref(r))
        return r.right, r.bottom

    def title(self):
        b = C.create_unicode_buffer(200)
        user.GetWindowTextW(self.h, b, 200)
        return b.value

    def show(self, on):
        """Puts the window in front, or off the screen where the real mouse is not in the way."""
        x, y, order = (0, 0, -1) if on else (-5000, 100, -2)
        user.SetWindowPos(self.h, W.HWND(order), x, y, 0, 0, 0x11)
        time.sleep(0.2)

    def grab(self, really=False):
        """(width, height, bytes) of the inside: blue, green, red, unused per pixel.
        Asks for a fresh picture; really=True copies what is on show, see show()."""
        w, h = self.size()
        info = struct.pack("<IiiHHIIiiII", 40, w, -h, 1, 32, 0, 0, 0, 0, 0, 0)
        screen = user.GetDC(None)
        dc, bits = gdi.CreateCompatibleDC(screen), C.c_void_p()
        bmp = gdi.CreateDIBSection(dc, info, 0, C.byref(bits), None, 0)
        old = gdi.SelectObject(dc, bmp)
        if really:
            own = user.GetDC(self.h)
            assert gdi.BitBlt(dc, 0, 0, w, h, own, 0, 0, 0xCC0020)
            user.ReleaseDC(self.h, own)
        else:
            assert user.PrintWindow(self.h, dc, 3)
        gdi.GdiFlush()
        data = C.string_at(bits, w * h * 4)
        gdi.SelectObject(dc, old), gdi.DeleteObject(bmp), gdi.DeleteDC(dc), user.ReleaseDC(None, screen)
        return w, h, data

    def save(self, path):
        w, h, d = self.grab()
        rgb = bytearray(w * h * 3)
        rgb[0::3], rgb[1::3], rgb[2::3] = d[2::4], d[1::4], d[0::4]
        raw = b"".join(b"\0" + rgb[y * w * 3:(y + 1) * w * 3] for y in range(h))
        chunk = lambda t, x: struct.pack(">I", len(x)) + t + x + struct.pack(">I", zlib.crc32(t + x))
        with open(path, "wb") as f:
            f.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)) +
                    chunk(b"IDAT", zlib.compress(bytes(raw), 3)) + chunk(b"IEND", b""))

    def post(self, message, wparam=0, lparam=0):
        assert user.PostMessageW(self.h, message, wparam, lparam)

    def key(self, scan, down, extended=False, vk=0xFF):
        self.post(KEYDOWN if down else KEYUP, vk, 1 | scan << 16 | extended << 24 | (0 if down else 0xC0000000))

    def press(self, scan, extended=False):
        self.key(scan, True, extended)
        self.key(scan, False, extended)

    def type(self, text):
        for c in text:
            scan, shift = SCAN[c]
            if shift:
                self.key(42, True)
            self.press(scan)
            if shift:
                self.key(42, False)
            time.sleep(0.01)

    def mouse(self, x, y, message=MOVE, wparam=0):
        self.post(message, wparam, y << 16 | x)

    def click(self, x, y, right=False):
        self.mouse(x, y)
        time.sleep(0.05)
        self.mouse(x, y, RDOWN if right else LDOWN)
        self.mouse(x, y, RUP if right else LUP)

    def close(self):
        self.post(CLOSE)


def answer(pid, yes, timeout=5):
    """Presses a button of the question that a window of this process asks."""
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        h = None
        while h := user.FindWindowExW(None, h, "#32770", None):
            owner = W.DWORD()
            user.GetWindowThreadProcessId(h, C.byref(owner))
            if owner.value == pid and user.GetDlgItem(h, 6 if yes else 7):
                time.sleep(0.2)
                user.PostMessageW(h, 0x111, 6 if yes else 7, 0)
                return
        time.sleep(0.05)
    raise AssertionError("no question appeared")

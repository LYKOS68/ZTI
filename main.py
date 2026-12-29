"""Local JSON-lines Windows tool bridge. Python 3.10+, standard library only."""
import argparse
import base64
import concurrent.futures
import ctypes as C
from ctypes import wintypes as W
import json
import os
from pathlib import Path
import re
import struct
import sys
import threading
import time
import unittest
import uuid
import wave

MAX_JOBS = 32
MAX_LINE = 65536
MAX_TEXT = 32768
TOOLS = {
    "mouse": ["move", "click"], "keyboard": ["type", "key"],
    "screen": ["capture"], "window_detect": ["list", "find"],
    "window_focus": ["activate"], "process": ["open", "close"],
    "filesystem": ["read", "write_new", "stat"],
    "clipboard": ["read", "write"], "audio": ["record"],
    "ipc": ["ping", "status", "cancel"],
}


class Cancelled(Exception):
    pass


def require(condition, message):
    if not condition:
        raise ValueError(message)


def check_cancel(event):
    if event.is_set():
        raise Cancelled("Cancellation requested; earlier side effects may remain")


def integer(value, low, high, name):
    require(type(value) is int and low <= value <= high, name + " out of range")
    return value


def string(value, name, maximum=MAX_TEXT):
    require(isinstance(value, str) and len(value) <= maximum and "\x00" not in value,
            name + " must be a bounded string without NUL")
    return value


def workspace_path(root, value):
    name = string(value, "path", 1024)
    require(name and not Path(name).is_absolute(), "Use a workspace-relative path")
    path = (root / name).resolve()
    require(path.is_relative_to(root) and path != root, "Path outside workspace")
    return path


def parse_request(line):
    require(len(line) <= MAX_LINE, "Request too large")
    obj = json.loads(line)
    require(isinstance(obj, dict), "Request must be an object")
    require(set(obj) <= {"id", "tool", "action", "args"}, "Unexpected request field")
    rid = obj.get("id")
    require(isinstance(rid, str) and re.fullmatch(r"[a-zA-Z0-9_.-]{1,64}", rid),
            "Invalid request id")
    tool, action = obj.get("tool"), obj.get("action")
    require(isinstance(tool, str) and tool in TOOLS and action in TOOLS[tool],
            "Unknown tool/action")
    args = obj.get("args", {})
    require(isinstance(args, dict), "args must be an object")
    return rid, tool, action, args


def result(verified, **values):
    return {"status": "verified" if verified else "unverified", **values}


ULONG_PTR = C.c_size_t
LRESULT = C.c_ssize_t
HANDLE = W.HANDLE
HWND = W.HWND
UINT = W.UINT
DWORD = W.DWORD
BOOL = W.BOOL
LONG = W.LONG


class MOUSEINPUT(C.Structure):
    _fields_ = [("dx", LONG), ("dy", LONG), ("mouseData", DWORD),
                ("dwFlags", DWORD), ("time", DWORD), ("dwExtraInfo", ULONG_PTR)]


class KEYBDINPUT(C.Structure):
    _fields_ = [("wVk", W.WORD), ("wScan", W.WORD), ("dwFlags", DWORD),
                ("time", DWORD), ("dwExtraInfo", ULONG_PTR)]


class HARDWAREINPUT(C.Structure):
    _fields_ = [("uMsg", DWORD), ("wParamL", W.WORD), ("wParamH", W.WORD)]


class INPUTUNION(C.Union):
    _fields_ = [("mi", MOUSEINPUT), ("ki", KEYBDINPUT), ("hi", HARDWAREINPUT)]


class INPUT(C.Structure):
    _anonymous_ = ("u",)
    _fields_ = [("type", DWORD), ("u", INPUTUNION)]


class BITMAPINFOHEADER(C.Structure):
    _fields_ = [("size", DWORD), ("width", LONG), ("height", LONG),
                ("planes", W.WORD), ("bits", W.WORD), ("compression", DWORD),
                ("sizeImage", DWORD), ("xppm", LONG), ("yppm", LONG),
                ("clrUsed", DWORD), ("clrImportant", DWORD)]


class PROCESS_MEMORY_COUNTERS(C.Structure):
    _fields_ = [("cb", DWORD), ("PageFaultCount", DWORD)] + [
        (name, C.c_size_t) for name in (
            "PeakWorkingSetSize", "WorkingSetSize", "QuotaPeakPagedPoolUsage",
            "QuotaPagedPoolUsage", "QuotaPeakNonPagedPoolUsage",
            "QuotaNonPagedPoolUsage", "PagefileUsage", "PeakPagefileUsage")]


class SHELLEXECUTEINFO(C.Structure):
    _fields_ = [("cbSize", DWORD), ("fMask", DWORD),
                ("hwnd", HWND), ("lpVerb", W.LPCWSTR), ("lpFile", W.LPCWSTR),
                ("lpParameters", W.LPCWSTR), ("lpDirectory", W.LPCWSTR),
                ("nShow", C.c_int), ("hInstApp", HANDLE), ("lpIDList", C.c_void_p),
                ("lpClass", W.LPCWSTR), ("hkeyClass", HANDLE),
                ("dwHotKey", DWORD), ("hIcon", HANDLE), ("hProcess", HANDLE)]


class WAVEFORMATEX(C.Structure):
    _pack_ = 1
    _fields_ = [("wFormatTag", W.WORD), ("nChannels", W.WORD),
                ("nSamplesPerSec", DWORD), ("nAvgBytesPerSec", DWORD),
                ("nBlockAlign", W.WORD), ("wBitsPerSample", W.WORD), ("cbSize", W.WORD)]


class WAVEHDR(C.Structure):
    _fields_ = [("lpData", C.c_void_p), ("dwBufferLength", DWORD),
                ("dwBytesRecorded", DWORD), ("dwUser", ULONG_PTR),
                ("dwFlags", DWORD), ("dwLoops", DWORD), ("lpNext", C.c_void_p),
                ("reserved", ULONG_PTR)]


class Win:
    def __init__(self, root):
        require(os.name == "nt", "Windows required for native tools")
        self.root = root
        self.u = C.WinDLL("user32", use_last_error=True)
        self.k = C.WinDLL("kernel32", use_last_error=True)
        self.g = C.WinDLL("gdi32", use_last_error=True)
        self.s = C.WinDLL("shell32", use_last_error=True)
        self.p = C.WinDLL("psapi", use_last_error=True)
        self.a = C.WinDLL("winmm", use_last_error=True)
        self.enum_cb = C.WINFUNCTYPE(BOOL, HWND, W.LPARAM)
        self.bind(self.u, "EnumWindows", BOOL, self.enum_cb, W.LPARAM)
        self.bind(self.u, "EnumChildWindows", BOOL, HWND, self.enum_cb, W.LPARAM)
        self.bind(self.u, "IsWindow", BOOL, HWND)
        self.bind(self.u, "IsWindowVisible", BOOL, HWND)
        self.bind(self.u, "IsWindowEnabled", BOOL, HWND)
        self.bind(self.u, "IsChild", BOOL, HWND, HWND)
        self.bind(self.u, "CreateWindowExW", HWND, DWORD, W.LPCWSTR, W.LPCWSTR, DWORD,
                  C.c_int, C.c_int, C.c_int, C.c_int, HWND, HANDLE, HANDLE, C.c_void_p)
        self.bind(self.u, "DestroyWindow", BOOL, HWND)
        self.bind(self.k, "GetModuleHandleW", HANDLE, W.LPCWSTR)
        self.bind(self.u, "GetWindowTextW", C.c_int, HWND, W.LPWSTR, C.c_int)
        self.bind(self.u, "GetClassNameW", C.c_int, HWND, W.LPWSTR, C.c_int)
        self.bind(self.u, "GetWindowRect", BOOL, HWND, C.POINTER(W.RECT))
        self.bind(self.u, "GetWindowThreadProcessId", DWORD, HWND, C.POINTER(DWORD))
        self.bind(self.u, "GetForegroundWindow", HWND)
        self.bind(self.u, "SetForegroundWindow", BOOL, HWND)
        self.bind(self.u, "ShowWindow", BOOL, HWND, C.c_int)
        self.bind(self.u, "IsIconic", BOOL, HWND)
        self.bind(self.u, "SetCursorPos", BOOL, C.c_int, C.c_int)
        self.bind(self.u, "GetCursorPos", BOOL, C.POINTER(W.POINT))
        self.bind(self.u, "WindowFromPoint", HWND, W.POINT)
        self.bind(self.u, "GetAncestor", HWND, HWND, UINT)
        self.bind(self.u, "SendInput", UINT, UINT, C.POINTER(INPUT), C.c_int)
        self.bind(self.u, "PostMessageW", BOOL, HWND, UINT, W.WPARAM, W.LPARAM)
        self.bind(self.u, "SendMessageTimeoutW", LRESULT, HWND, UINT, W.WPARAM,
                  W.LPARAM, UINT, UINT, C.POINTER(ULONG_PTR))
        self.bind(self.u, "GetSystemMetrics", C.c_int, C.c_int)
        self.bind(self.u, "GetDC", HANDLE, HWND)
        self.bind(self.u, "ReleaseDC", C.c_int, HWND, HANDLE)
        self.bind(self.g, "CreateCompatibleDC", HANDLE, HANDLE)
        self.bind(self.g, "CreateDIBSection", HANDLE, HANDLE, C.POINTER(BITMAPINFOHEADER),
                  UINT, C.POINTER(C.c_void_p), HANDLE, DWORD)
        self.bind(self.g, "SelectObject", HANDLE, HANDLE, HANDLE)
        self.bind(self.g, "BitBlt", BOOL, HANDLE, C.c_int, C.c_int, C.c_int, C.c_int,
                  HANDLE, C.c_int, C.c_int, DWORD)
        self.bind(self.g, "DeleteObject", BOOL, HANDLE)
        self.bind(self.g, "DeleteDC", BOOL, HANDLE)
        self.bind(self.u, "OpenClipboard", BOOL, HWND)
        self.bind(self.u, "CloseClipboard", BOOL)
        self.bind(self.u, "EmptyClipboard", BOOL)
        self.bind(self.u, "GetClipboardData", HANDLE, UINT)
        self.bind(self.u, "SetClipboardData", HANDLE, UINT, HANDLE)
        self.bind(self.k, "GlobalAlloc", HANDLE, UINT, C.c_size_t)
        self.bind(self.k, "GlobalLock", C.c_void_p, HANDLE)
        self.bind(self.k, "GlobalUnlock", BOOL, HANDLE)
        self.bind(self.k, "GlobalSize", C.c_size_t, HANDLE)
        self.bind(self.k, "GlobalFree", HANDLE, HANDLE)
        self.bind(self.k, "GetCurrentProcess", HANDLE)
        self.bind(self.k, "CloseHandle", BOOL, HANDLE)
        self.bind(self.k, "GetProcessId", DWORD, HANDLE)
        self.bind(self.k, "WaitForSingleObject", DWORD, HANDLE, DWORD)
        self.bind(self.p, "GetProcessMemoryInfo", BOOL, HANDLE,
                  C.POINTER(PROCESS_MEMORY_COUNTERS), DWORD)
        self.bind(self.s, "ShellExecuteExW", BOOL, C.POINTER(SHELLEXECUTEINFO))
        self.bind(self.a, "waveInOpen", UINT, C.POINTER(HANDLE), UINT,
                  C.POINTER(WAVEFORMATEX), ULONG_PTR, ULONG_PTR, DWORD)
        for name in ("waveInPrepareHeader", "waveInAddBuffer", "waveInUnprepareHeader"):
            self.bind(self.a, name, UINT, HANDLE, C.POINTER(WAVEHDR), UINT)
        for name in ("waveInStart", "waveInReset", "waveInClose"):
            self.bind(self.a, name, UINT, HANDLE)
        # Match cursor and screenshot coordinate spaces on a DPI-aware thread.
        try:
            self.bind(self.u, "SetProcessDpiAwarenessContext", BOOL, HANDLE)
            self.dpi_per_monitor = bool(self.u.SetProcessDpiAwarenessContext(HANDLE(-4)))
        except AttributeError:
            self.dpi_per_monitor = False

    @staticmethod
    def bind(dll, name, restype, *args):
        f = getattr(dll, name)
        f.restype, f.argtypes = restype, list(args)

    @staticmethod
    def wincheck(value, name):
        if not value:
            code = C.get_last_error()
            raise OSError(code, name + " failed")
        return value

    def memory(self):
        counters = PROCESS_MEMORY_COUNTERS()
        counters.cb = C.sizeof(counters)
        if self.p.GetProcessMemoryInfo(self.k.GetCurrentProcess(), C.byref(counters), counters.cb):
            return int(counters.WorkingSetSize)
        return None

    def hwnd(self, args):
        h = integer(args.get("hwnd"), 1, (1 << (8 * C.sizeof(HWND))) - 1, "hwnd")
        require(self.u.IsWindow(h), "Window does not exist")
        return h

    def pid(self, h):
        pid = DWORD()
        self.wincheck(self.u.GetWindowThreadProcessId(h, C.byref(pid)), "GetWindowThreadProcessId")
        return pid.value

    def info(self, h):
        title, cls = C.create_unicode_buffer(1024), C.create_unicode_buffer(256)
        self.u.GetWindowTextW(h, title, len(title))
        self.u.GetClassNameW(h, cls, len(cls))
        r = W.RECT()
        self.wincheck(self.u.GetWindowRect(h, C.byref(r)), "GetWindowRect")
        return dict(hwnd=int(h), title=title.value, class_name=cls.value, pid=self.pid(h),
                    rect=[r.left, r.top, r.right, r.bottom], visible=bool(self.u.IsWindowVisible(h)),
                    enabled=bool(self.u.IsWindowEnabled(h)))

    def windows(self, parent=None):
        handles = []
        @self.enum_cb
        def callback(h, _):
            if len(handles) >= 512:
                return False
            if self.u.IsWindowVisible(h):
                handles.append(h)
            return True
        if parent:
            self.u.EnumChildWindows(parent, callback, 0)
        else:
            self.u.EnumWindows(callback, 0)
        rows = []
        for h in handles:
            try:
                rows.append(self.info(h))
            except OSError:
                continue  # Window may disappear during enumeration.
        return rows

    def window_detect(self, action, args, event):
        parent = self.hwnd(args) if "hwnd" in args else None
        rows = self.windows(parent)
        if action == "find":
            title = string(args.get("title", ""), "title", 1024).casefold()
            cls = string(args.get("class_name", ""), "class_name", 256).casefold()
            pid = args.get("pid")
            if pid is not None:
                integer(pid, 1, 0xffffffff, "pid")
            require(title or cls or pid, "Provide title, class_name or pid")
            rows = [r for r in rows if (not title or title in r["title"].casefold())
                    and (not cls or cls == r["class_name"].casefold())
                    and (pid is None or pid == r["pid"])]
        return result(True, matches=rows, count=len(rows), enumeration_limit=512)

    def poll(self, predicate, event, seconds=2.0):
        end = time.monotonic() + seconds
        while True:
            check_cancel(event)
            if predicate():
                return True
            if time.monotonic() >= end:
                return False
            event.wait(0.04)

    def window_focus(self, action, args, event):
        h = self.hwnd(args)
        pid = self.pid(h)
        if self.u.IsIconic(h):
            self.u.ShowWindow(h, 9)  # SW_RESTORE
        check_cancel(event)
        accepted = bool(self.u.SetForegroundWindow(h))
        verified = self.poll(lambda: self.u.GetForegroundWindow() == h and
                             self.u.IsWindow(h) and self.pid(h) == pid, event)
        return result(verified, hwnd=h, pid=pid, api_accepted=accepted,
                      foreground=int(self.u.GetForegroundWindow() or 0))

    def cursor(self):
        p = W.POINT()
        self.wincheck(self.u.GetCursorPos(C.byref(p)), "GetCursorPos")
        return p

    def send(self, items):
        buf = (INPUT * len(items))(*items)
        n = self.u.SendInput(len(items), buf, C.sizeof(INPUT))
        if n != len(items):
            raise OSError(C.get_last_error(), f"SendInput inserted {n}/{len(items)}; partial effect possible")
        return n

    def observe_text(self, h):
        buffer = C.create_unicode_buffer(4096)
        answer = ULONG_PTR()
        self.wincheck(self.u.SendMessageTimeoutW(h, 0x000D, len(buffer), C.addressof(buffer),
                                               0x0002, 500, C.byref(answer)), "WM_GETTEXT")
        return buffer.value

    def validate_expectation(self, args, h):
        expect = args.get("expect")
        if expect is None:
            return None
        require(isinstance(expect, dict) and set(expect) == {"hwnd", "text"},
                "expect must contain hwnd and text")
        target = self.hwnd(expect)
        require(self.pid(target) == self.pid(h), "Postcondition must refer to the target process")
        expected = string(expect["text"], "expected text", 4095)
        old = self.observe_text(target)
        require(old != expected, "Expected text is already present; cannot establish a changed state")
        return target, expected

    def expectation(self, plan, event):
        if plan is None:
            return False, "Application outcome requires a separate observation"
        target, expected = plan
        verified = self.poll(lambda: self.observe_text(target) == expected, event)
        return verified, "Exact control text matched" if verified else "Expected control text not observed"

    def mouse(self, action, args, event):
        x = integer(args.get("x"), -32768, 32767, "x")
        y = integer(args.get("y"), -32768, 32767, "y")
        left, top, width, height = (self.u.GetSystemMetrics(i) for i in (76, 77, 78, 79))
        require(left <= x < left + width and top <= y < top + height, "Outside virtual screen")
        check_cancel(event)
        self.wincheck(self.u.SetCursorPos(x, y), "SetCursorPos")
        p = self.cursor()
        hit = self.u.WindowFromPoint(p)
        if action == "move":
            return result((p.x, p.y) == (x, y), x=p.x, y=p.y, hit_hwnd=int(hit or 0))
        h = self.hwnd(args)
        require(hit and (hit == h or self.u.IsChild(h, hit)),
                "Point is not inside the authorized target window")
        require(self.u.GetForegroundWindow() == self.u.GetAncestor(h, 2), "Target is not foreground")
        require((p.x, p.y) == (x, y), "Cursor did not reach target")
        check_cancel(event)
        down, up = {"left": (2, 4), "right": (8, 16)}.get(args.get("button", "left"), (0, 0))
        require(down, "Unknown mouse button")
        plan = self.validate_expectation(args, h)
        n = self.send([INPUT(type=0, mi=MOUSEINPUT(0, 0, 0, flag, 0, 0)) for flag in (down, up)])
        verified, reason = self.expectation(plan, event)
        return result(verified, inserted=n, hit_hwnd=int(hit), reason=reason)

    def keyboard(self, action, args, event):
        h = self.hwnd(args)
        require(self.u.GetForegroundWindow() == self.u.GetAncestor(h, 2), "Target is not foreground")
        if action == "type":
            text = string(args.get("text"), "text", 4096)
            units = struct.unpack("<" + "H" * (len(text.encode("utf-16-le")) // 2), text.encode("utf-16-le"))
            items = [INPUT(type=1, ki=KEYBDINPUT(0, u, flag, 0, 0)) for u in units for flag in (4, 6)]
        else:
            vk = integer(args.get("vk"), 1, 254, "vk")
            items = [INPUT(type=1, ki=KEYBDINPUT(vk, 0, flag, 0, 0)) for flag in (0, 2)]
        check_cancel(event)
        plan = self.validate_expectation(args, h)
        n = self.send(items) if items else 0
        verified, reason = self.expectation(plan, event)
        return result(verified, inserted=n, reason=reason)

    def screen(self, action, args, event):
        x, y, w, h = (self.u.GetSystemMetrics(i) for i in (76, 77, 78, 79))
        require(0 < w * h <= 16_000_000, "Screen exceeds capture limit")
        path = workspace_path(self.root, args.get("path", f"screen-{uuid.uuid4().hex}.bmp"))
        require(path.suffix.lower() == ".bmp", "Expected .bmp path")
        dc = self.wincheck(self.u.GetDC(None), "GetDC")
        mem = bitmap = old = None
        try:
            mem = self.wincheck(self.g.CreateCompatibleDC(dc), "CreateCompatibleDC")
            info = BITMAPINFOHEADER(40, w, -h, 1, 32, 0, w*h*4, 0, 0, 0, 0)
            ptr = C.c_void_p()
            bitmap = self.wincheck(self.g.CreateDIBSection(dc, C.byref(info), 0, C.byref(ptr), None, 0), "CreateDIBSection")
            old = self.wincheck(self.g.SelectObject(mem, bitmap), "SelectObject")
            self.wincheck(self.g.BitBlt(mem, 0, 0, w, h, dc, x, y, 0x40CC0020), "BitBlt")
            pixels = C.string_at(ptr, w*h*4)
        finally:
            if old and mem:
                self.g.SelectObject(mem, old)
            if bitmap:
                self.g.DeleteObject(bitmap)
            if mem:
                self.g.DeleteDC(mem)
            self.u.ReleaseDC(None, dc)
        check_cancel(event)
        data = struct.pack("<2sIHHI", b"BM", 54+len(pixels), 0, 0, 54) + bytes(info) + pixels
        with path.open("xb") as f:
            f.write(data)
        return result(path.read_bytes() == data, path=str(path), origin=[x,y], width=w, height=h,
                      bytes=len(data), dpi_per_monitor=self.dpi_per_monitor)

    def process(self, action, args, event):
        if action == "close":
            h = self.hwnd(args)
            pid = self.pid(h)
            check_cancel(event)
            self.wincheck(self.u.PostMessageW(h, 0x0010, 0, 0), "PostMessageW(WM_CLOSE)")
            gone = self.poll(lambda: not self.u.IsWindow(h) or self.pid(h) != pid, event, 5)
            return result(gone, hwnd=h, pid=pid, window_closed=gone,
                          reason="Normal close only; unsaved-data dialog may remain" if not gone else "Window gone; process exit not asserted")
        target = string(args.get("path"), "path", 1024)
        require(target and not target.lower().startswith(("http:", "https:", "file:")), "Local program or file only")
        # No shell command string or arbitrary arguments are accepted.
        if target != "notepad.exe":
            p = Path(target)
            require(p.is_absolute() and p.exists(), "Use an existing absolute local path or notepad.exe")
        else:
            target = str(Path(os.environ["SystemRoot"]) / "System32" / "notepad.exe")
        check_cancel(event)
        info = SHELLEXECUTEINFO()
        info.cbSize = C.sizeof(info)
        info.fMask = 0x00000040 | 0x00000400  # NOCLOSEPROCESS | FLAG_NO_UI
        info.lpVerb = "open"
        info.lpFile = target
        info.nShow = 1
        self.wincheck(self.s.ShellExecuteExW(C.byref(info)), "ShellExecuteExW")
        pid = None
        try:
            if info.hProcess:
                pid = self.k.GetProcessId(info.hProcess) or None
                alive = self.k.WaitForSingleObject(info.hProcess, 0) == 258
            else:
                alive = False
        finally:
            if info.hProcess:
                self.k.CloseHandle(info.hProcess)
        return result(False, launch_accepted=True, pid=pid, process_running=alive,
                      reason="Shell handoff accepted; use window_detect to verify target UI")

    def filesystem(self, action, args, event):
        p = workspace_path(self.root, args.get("path"))
        check_cancel(event)
        if action == "stat":
            st = p.stat()
            return result(True, path=str(p), bytes=st.st_size, is_file=p.is_file())
        if action == "read":
            require(p.is_file(), "Regular file required")
            with p.open("rb") as f:
                data = f.read(131073)
            require(len(data) <= 131072, "File exceeds read limit")
            return result(True, path=str(p), bytes=len(data), base64=base64.b64encode(data).decode("ascii"))
        data = string(args.get("text"), "text").encode("utf-8")
        with p.open("xb") as f:
            f.write(data)
        return result(p.read_bytes() == data, path=str(p), bytes=len(data))

    def clipboard(self, action, args, event):
        # A non-null owner HWND is needed for writing after EmptyClipboard.
        owner = None
        if action == "write":
            owner = self.wincheck(self.u.CreateWindowExW(0, "STATIC", "", 0, 0, 0, 0, 0,
                                  None, None, self.k.GetModuleHandleW(None), None), "CreateWindowExW")
        opened = False
        try:
            self.wincheck(self.u.OpenClipboard(owner), "OpenClipboard")
            opened = True
            check_cancel(event)
            if action == "write":
                text = string(args.get("text"), "text")
                raw = (text + "\0").encode("utf-16-le")
                obj = self.wincheck(self.k.GlobalAlloc(2, len(raw)), "GlobalAlloc")
                try:
                    ptr = self.wincheck(self.k.GlobalLock(obj), "GlobalLock")
                    try:
                        C.memmove(ptr, raw, len(raw))
                    finally:
                        self.k.GlobalUnlock(obj)
                    self.wincheck(self.u.EmptyClipboard(), "EmptyClipboard")
                    self.wincheck(self.u.SetClipboardData(13, obj), "SetClipboardData")
                    obj = None  # Ownership transferred to Windows.
                finally:
                    if obj:
                        self.k.GlobalFree(obj)
            h = self.wincheck(self.u.GetClipboardData(13), "GetClipboardData(CF_UNICODETEXT)")
            size = self.k.GlobalSize(h)
            require(0 < size <= 262144, "Clipboard content exceeds limit")
            ptr = self.wincheck(self.k.GlobalLock(h), "GlobalLock")
            try:
                raw = C.string_at(ptr, size - size % 2)
                decoded = raw.decode("utf-16-le", errors="replace").split("\0", 1)[0]
            finally:
                self.k.GlobalUnlock(h)
            return result(action == "read" or decoded == text, text=decoded)
        finally:
            if opened:
                self.u.CloseClipboard()
            if owner:
                self.u.DestroyWindow(owner)

    def audio(self, action, args, event):
        duration = integer(args.get("seconds", 3), 1, 10, "seconds")
        path = workspace_path(self.root, args.get("path", f"mic-{uuid.uuid4().hex}.wav"))
        require(path.suffix.lower() == ".wav" and not path.exists(), "New .wav path required")
        # Native WinMM PCM microphone capture, not WASAPI loopback.
        fmt = WAVEFORMATEX(1, 1, 16000, 32000, 2, 16, 0)
        buf = C.create_string_buffer(duration * 32000)
        hdr = WAVEHDR(C.addressof(buf), len(buf), 0, 0, 0, 0, None, 0)
        handle = HANDLE()
        def mm(code, name):
            if code:
                raise OSError(int(code), name + " failed (MMRESULT)")
        check_cancel(event)
        mm(self.a.waveInOpen(C.byref(handle), 0xffffffff, C.byref(fmt), 0, 0, 0), "waveInOpen")
        prepared = False
        try:
            mm(self.a.waveInPrepareHeader(handle, C.byref(hdr), C.sizeof(hdr)), "waveInPrepareHeader")
            prepared = True
            mm(self.a.waveInAddBuffer(handle, C.byref(hdr), C.sizeof(hdr)), "waveInAddBuffer")
            mm(self.a.waveInStart(handle), "waveInStart")
            done = self.poll(lambda: bool(hdr.dwFlags & 1), event, duration + 2)
            require(done, "Microphone buffer timed out")
        finally:
            self.a.waveInReset(handle)
            if prepared:
                self.a.waveInUnprepareHeader(handle, C.byref(hdr), C.sizeof(hdr))
            self.a.waveInClose(handle)
        check_cancel(event)
        raw = bytes(buf[:hdr.dwBytesRecorded])
        require(len(raw) > 0 and len(raw) % 2 == 0, "Invalid captured PCM buffer")
        with path.open("xb") as f:
            with wave.open(f, "wb") as out:
                out.setparams((1, 2, 16000, 0, "NONE", "not compressed"))
                out.writeframes(raw)
        with wave.open(str(path), "rb") as recorded:
            verified = recorded.getnframes() == len(raw)//2 and recorded.readframes(len(raw)//2) == raw
        return result(verified, path=str(path), frames=len(raw)//2, sample_rate=16000,
                      source="default microphone", audible_content_verified=False)


class Bridge:
    def __init__(self, win, output, log):
        self.win, self.output, self.log = win, output, log
        self.lock = threading.RLock()
        self.jobs = {}
        self.desktop = concurrent.futures.ThreadPoolExecutor(max_workers=1)
        self.other = concurrent.futures.ThreadPoolExecutor(max_workers=2)

    def emit(self, obj):
        with self.lock:
            self.output.write(json.dumps(obj, ensure_ascii=True) + "\n")
            self.output.flush()

    def audit(self, obj):
        # No request arguments, captured content, paths or clipboard text in logs.
        entry = {k: obj.get(k) for k in ("id", "tool", "action", "status", "elapsed_ms", "working_set_before_bytes", "working_set_after_bytes", "error_code", "model_calls", "queue_ms")}
        entry["utc"] = time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())
        with self.lock:
            self.log.write(json.dumps(entry) + "\n")
            self.log.flush()

    def execute(self, rid, tool, action, args, event, queued_at):
        start = time.perf_counter_ns()
        before = self.win.memory()
        try:
            check_cancel(event)
            value = getattr(self.win, tool)(action, args, event)
        except Cancelled as exc:
            value = {"status": "cancelled", "error": str(exc)}
        except Exception as exc:
            value = {"status": "failed", "error": str(exc), "error_code": getattr(exc, "winerror", None) or getattr(exc, "errno", None)}
        obj = {"id": rid, "event": "result", "tool": tool, "action": action,
               **value, "elapsed_ms": (time.perf_counter_ns()-start)/1e6,
               "working_set_before_bytes": before, "working_set_after_bytes": self.win.memory(),
               "model_calls": 0, "queue_ms": (start-queued_at)/1e6}
        try:
            self.audit(obj)
        except OSError as exc:
            obj["audit_error"] = str(exc)
        with self.lock:
            self.jobs.pop(rid, None)
            self.emit(obj)

    def submit(self, rid, tool, action, args):
        with self.lock:
            require(rid not in self.jobs, "Request id already active")
            if tool == "ipc":
                target = args.get("target")
                if action == "cancel":
                    require(isinstance(target, str) and target in self.jobs, "Unknown active job")
                    self.jobs[target].set()
                obj = {"id": rid, "event": "result", "tool": tool, "action": action,
                       **result(True, active=list(self.jobs), cancel_requested=target if action == "cancel" else None),
                       "model_calls": 0}
                self.audit(obj)
                self.emit(obj)
                return
            require(len(self.jobs) < MAX_JOBS, "Queue full")
            event = threading.Event()
            self.jobs[rid] = event
            self.emit({"id": rid, "event": "accepted", "tool": tool, "action": action})
            pool = self.other if tool in ("audio", "filesystem") else self.desktop
            pool.submit(self.execute, rid, tool, action, args, event, time.perf_counter_ns())

    def close(self):
        with self.lock:
            for event in self.jobs.values():
                event.set()
        self.desktop.shutdown(wait=True)
        self.other.shutdown(wait=True)


def serve(root):
    win = Win(root)
    with (root / "operations.jsonl").open("a", encoding="utf-8", newline="\n") as log:
        bridge = Bridge(win, sys.stdout, log)
        bridge.emit({"event": "ready", "protocol": 1, "tools": TOOLS, "workspace": str(root)})
        try:
            for line in sys.stdin:
                rid = None
                try:
                    rid, tool, action, args = parse_request(line)
                    bridge.submit(rid, tool, action, args)
                except (ValueError, TypeError) as exc:
                    bridge.emit({"id": rid, "event": "rejected", "status": "failed", "error": str(exc)})
        finally:
            bridge.close()


def self_test():
    class ProtocolTests(unittest.TestCase):
        def test_valid(self):
            self.assertEqual(parse_request('{"id":"a","tool":"ipc","action":"ping"}'), ("a","ipc","ping",{}))
        def test_invalid(self):
            for value in ('[]', '{"id":"a","tool":"x","action":"ping"}',
                          '{"id":"bad id","tool":"ipc","action":"ping"}',
                          '{"id":"a","tool":"ipc","action":"ping","args":[]}'):
                with self.assertRaises((ValueError, TypeError)):
                    parse_request(value)
        def test_cancel(self):
            event = threading.Event()
            event.set()
            with self.assertRaises(Cancelled):
                check_cancel(event)
        def test_workspace(self):
            import tempfile
            with tempfile.TemporaryDirectory() as d:
                p = Path(d).resolve()
                self.assertEqual(workspace_path(p, "test.txt"), p / "test.txt")
                with self.assertRaises(ValueError):
                    workspace_path(p, "../outside")
        def test_async_protocol(self):
            import io
            started = threading.Event()
            class Stub:
                def memory(self):
                    return None
                def audio(self, action, args, event):
                    started.set()
                    event.wait(1)
                    check_cancel(event)
                    return result(False)
            output, audit = io.StringIO(), io.StringIO()
            bridge = Bridge(Stub(), output, audit)
            try:
                bridge.submit("audio1", "audio", "record", {})
                self.assertTrue(started.wait(1))
                bridge.submit("ping1", "ipc", "ping", {})
                bridge.submit("cancel1", "ipc", "cancel", {"target":"audio1"})
            finally:
                bridge.close()
            rows = [json.loads(line) for line in output.getvalue().splitlines()]
            self.assertEqual(rows[0]["event"], "accepted")
            self.assertEqual(rows[1]["id"], "ping1")
            self.assertEqual(next(r for r in rows if r["id"] == "audio1" and r["event"] == "result")["status"], "cancelled")
        def test_status(self):
            self.assertEqual(result(False)["status"], "unverified")
            self.assertEqual(result(True)["status"], "verified")
    return unittest.TextTestRunner(verbosity=2).run(unittest.defaultTestLoader.loadTestsFromTestCase(ProtocolTests)).wasSuccessful()


def windows_smoke(root):
    """No user window is closed: require a new, unambiguous Notepad HWND."""
    win = Win(root)
    event = threading.Event()
    start = time.perf_counter_ns()
    before = win.memory()
    old = {r["hwnd"] for r in win.windows()}
    require(not any("notepad" in r["class_name"].casefold() for r in win.windows()),
            "Close existing Notepad windows yourself before the smoke test")
    launched = win.process("open", {"path": "notepad.exe"}, event)
    def candidates():
        return [r for r in win.windows() if r["hwnd"] not in old
                and "notepad" in r["class_name"].casefold()
                and launched["pid"] is not None and r["pid"] == launched["pid"]]
    found = win.poll(lambda: len(candidates()) == 1, event, 8)
    rows = candidates()
    require(found and len(rows) == 1, "No unique new Notepad window; no window closed")
    row = rows[0]
    # Reject shell handoffs to a separate process instead of guessing.
    require(win.pid(row["hwnd"]) == row["pid"], "Window identity changed")
    closed = win.process("close", {"hwnd": row["hwnd"]}, event)
    proof = {"test": "notepad_open_find_close", "launch": launched, "observed": row,
             "close": closed, "ok": closed["status"] == "verified",
             "elapsed_ms": (time.perf_counter_ns()-start)/1e6,
             "working_set_before_bytes": before, "working_set_after_bytes": win.memory(),
             "model_calls": 0}
    print(json.dumps(proof, ensure_ascii=True), flush=True)
    with (root / "smoke.jsonl").open("a", encoding="utf-8", newline="\n") as f:
        f.write(json.dumps(proof, ensure_ascii=True) + "\n")
    return 0 if proof["ok"] else 1


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--workspace", type=Path)
    parser.add_argument("--self-test", action="store_true")
    parser.add_argument("--windows-smoke", action="store_true")
    args = parser.parse_args()
    if args.self_test:
        return 0 if self_test() else 1
    if os.name != "nt":
        parser.error("Live execution requires Windows")
    if args.workspace is None:
        parser.error("--workspace is required; choose a dedicated local directory")
    root = args.workspace.resolve()
    root.mkdir(parents=True, exist_ok=True)
    if args.windows_smoke:
        return windows_smoke(root)
    serve(root)
    return 0


if __name__ == "__main__":
    sys.exit(main())

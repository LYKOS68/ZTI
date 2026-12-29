"""Local JSON-lines Windows tool bridge. Python 3.10+, standard library only."""
import argparse
import base64
import concurrent.futures
import ctypes as C
from ctypes import wintypes as W
import json
import hashlib
import math
import queue
import tempfile
import subprocess
from dataclasses import dataclass, field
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
MAX_SLOTS = 256
MAX_GEN = 0xffffffff
SLEEP, WAKE, UPDATED, CLEAN = 1, 2, 4, 8
RESERVED = {"operations.jsonl", "state.json", ".zti.lock", "smoke.jsonl"}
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
    require(path.relative_to(root).parts[0].casefold() not in RESERVED and
            not path.name.casefold().startswith(("operations.jsonl.", ".zti-")), "Reserved bridge path")
    return path


def parse_request(line):
    require(len(line) <= MAX_LINE, "Request too large")
    obj = json.loads(line, object_pairs_hook=unique_pairs, parse_constant=reject_constant)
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


def unique_pairs(items):
    result = {}
    for key, value in items:
        require(key not in result, "Duplicate JSON field")
        result[key] = value
    return result


def reject_constant(value):
    raise ValueError("Non-finite JSON number")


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
        self.bind(self.u, "GetClipboardSequenceNumber", DWORD)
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
        self.bind(self.g, "CreateCompatibleBitmap", HANDLE, HANDLE, C.c_int, C.c_int)
        self.bind(self.g, "GetDIBits", C.c_int, HANDLE, HANDLE, UINT, UINT,
                  C.c_void_p, C.c_void_p, UINT)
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
        if "pid" in args:
            require(self.pid(h) == integer(args["pid"], 1, 0xffffffff, "pid"), "Window process identity changed")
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

    def capture(self, tool, action, args):
        state = {}
        if tool in ("mouse", "keyboard", "window_focus", "window_detect", "process"):
            state["foreground"] = int(self.u.GetForegroundWindow() or 0)
            if "hwnd" in args:
                h = self.hwnd({"hwnd":args["hwnd"]} if tool=="window_detect" else args)
                state["target"] = {"hwnd": h, "pid": self.pid(h)}
            if tool == "mouse":
                point = self.cursor()
                state["cursor"] = [point.x, point.y]
            if tool == "process" and action == "open":
                state["window_count"] = len(self.windows())
        elif tool == "screen":
            state["geometry"] = [self.u.GetSystemMetrics(i) for i in (76, 77, 78, 79)]
        elif tool == "clipboard":
            state["sequence"] = int(self.u.GetClipboardSequenceNumber())
        if tool in ("filesystem", "screen", "audio") and "path" in args:
            path = workspace_path(self.root, args["path"])
            state["file_exists"] = path.exists()
            if state["file_exists"]:
                state["file_size"] = path.stat().st_size
        return state

    def window_detect(self, action, args, event):
        parent = self.hwnd({"hwnd":args["hwnd"]}) if "hwnd" in args else None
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
        return target, expected, self.pid(target)

    def expectation(self, plan, event):
        if plan is None:
            return False, "Application outcome requires a separate observation"
        target, expected, pid = plan
        verified = self.poll(lambda: self.u.IsWindow(target) and self.pid(target) == pid and self.observe_text(target) == expected, event)
        return verified, "Exact control text matched" if verified else "Expected control text not observed"

    def mouse(self, action, args, event):
        x = integer(args.get("x"), -32768, 32767, "x")
        y = integer(args.get("y"), -32768, 32767, "y")
        left, top, width, height = (self.u.GetSystemMetrics(i) for i in (76, 77, 78, 79))
        require(left <= x < left + width and top <= y < top + height, "Outside virtual screen")
        check_cancel(event)
        h = None
        plan = None
        if action == "click":
            h = self.hwnd(args)
            hit = self.u.WindowFromPoint(W.POINT(x, y))
            require(hit and (hit == h or self.u.IsChild(h, hit)),
                    "Point is not inside the authorized target window")
            require(self.u.GetForegroundWindow() == self.u.GetAncestor(h, 2), "Target is not foreground")
            down, up = {"left": (2, 4), "right": (8, 16)}.get(args.get("button", "left"), (0, 0))
            require(down, "Unknown mouse button")
            plan = self.validate_expectation(args, h)
        self.wincheck(self.u.SetCursorPos(x, y), "SetCursorPos")
        p = self.cursor()
        hit = self.u.WindowFromPoint(p)
        if action == "move":
            return result((p.x, p.y) == (x, y), x=p.x, y=p.y, hit_hwnd=int(hit or 0))
        require(self.u.IsWindow(h) and ("pid" not in args or self.pid(h) == args["pid"]), "Target identity changed")
        require(hit and (hit == h or self.u.IsChild(h, hit)), "Target changed after cursor move")
        require(self.u.GetForegroundWindow() == self.u.GetAncestor(h, 2), "Target lost foreground")
        require((p.x, p.y) == (x, y), "Cursor did not reach target")
        check_cancel(event)
        n = self.send([INPUT(type=0, mi=MOUSEINPUT(0, 0, 0, flag, 0, 0)) for flag in (down, up)])
        verified, reason = self.expectation(plan, event)
        return result(verified, inserted=n, hit_hwnd=int(hit), reason=reason)

    def keyboard(self, action, args, event):
        h = self.hwnd(args)
        require(self.u.GetForegroundWindow() == self.u.GetAncestor(h, 2), "Target is not foreground")
        if action == "type":
            text = string(args.get("text"), "text", 4096)
            require(text, "Empty keyboard text")
            units = struct.unpack("<" + "H" * (len(text.encode("utf-16-le")) // 2), text.encode("utf-16-le"))
            items = [INPUT(type=1, ki=KEYBDINPUT(0, u, flag, 0, 0)) for u in units for flag in (4, 6)]
        else:
            vk = integer(args.get("vk"), 1, 254, "vk")
            items = [INPUT(type=1, ki=KEYBDINPUT(vk, 0, flag, 0, 0)) for flag in (0, 2)]
        check_cancel(event)
        plan = self.validate_expectation(args, h)
        require(self.u.IsWindow(h) and ("pid" not in args or self.pid(h) == args["pid"]) and
                self.u.GetForegroundWindow() == self.u.GetAncestor(h, 2), "Target lost foreground or identity")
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
            bitmap = self.wincheck(self.g.CreateCompatibleBitmap(dc, w, h), "CreateCompatibleBitmap")
            old = self.wincheck(self.g.SelectObject(mem, bitmap), "SelectObject")
            self.wincheck(self.g.BitBlt(mem, 0, 0, w, h, dc, x, y, 0x40CC0020), "BitBlt")
            # GetDIBits requires the bitmap not to be selected into a DC.
            self.wincheck(self.g.SelectObject(mem, old), "SelectObject(restore)")
            old = None
            # BITMAPINFO has room for a color table even though 32bpp BI_RGB has none.
            bmi = C.create_string_buffer(40 + 256 * 4)
            C.memmove(bmi, C.byref(info), 40)
            buf = C.create_string_buffer(w*h*4)
            lines = self.g.GetDIBits(dc, bitmap, 0, h, buf, bmi, 0)
            require(lines == h, "GetDIBits returned incomplete frame")
            pixels = buf.raw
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
        digest = atomic_save(path, data, replace=False)
        return result(True, path=str(path), origin=[x,y], width=w, height=h,
                      bytes=len(data), sha256=digest, dpi_per_monitor=self.dpi_per_monitor)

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
        old_handles = {r["hwnd"] for r in self.windows()}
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
        rows = []
        if pid:
            def observe():
                nonlocal rows
                rows = [r for r in self.windows() if r["pid"] == pid and r["hwnd"] not in old_handles]
                return len(rows) == 1
            self.poll(observe, event, 2)
        return result(len(rows) == 1, launch_accepted=True, pid=pid, process_running=alive,
                      observed_window=rows[0] if len(rows) == 1 else None,
                      reason="New process window observed" if len(rows) == 1 else
                             "Shell handoff accepted; use window_detect to verify target UI")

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
        digest = atomic_save(p, data, replace=False)
        return result(True, path=str(p), bytes=len(data), sha256=digest)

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
            return result(action == "read" or decoded == text, text=decoded,
                          sequence=int(self.u.GetClipboardSequenceNumber()))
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
        import io
        buf = io.BytesIO()
        with wave.open(buf, "wb") as out:
            out.setparams((1, 2, 16000, 0, "NONE", "not compressed"))
            out.writeframes(raw)
        digest = atomic_save(path, buf.getvalue(), replace=False)
        with wave.open(str(path), "rb") as recorded:
            verified = recorded.getnframes() == len(raw)//2 and recorded.readframes(len(raw)//2) == raw
        return result(verified, path=str(path), frames=len(raw)//2, sample_rate=16000,
                      source="default microphone", audible_content_verified=False, sha256=digest)


# ZTI2 Main.go:242-319, 513-570, 1276-1460; E1-E4 and run01 LOCK_ORDER.md.
# Opcode phase authority and operation authority are independent: no caller
# may choose a phase, forge a generation, or widen the startup capability.
PHASES = (0, 5, 10, 15)
PHASE_MASK = sum(1 << op for op in PHASES)
OPERATIONS = tuple((tool, action) for tool, actions in TOOLS.items() for action in actions)
OP_INDEX = {pair: i for i, pair in enumerate(OPERATIONS)}
DEFAULT_ALLOW = {"ipc.ping", "ipc.status", "ipc.cancel", "window_detect.list", "window_detect.find"}


def canonical(value):
    return json.dumps(value, sort_keys=True, ensure_ascii=True, separators=(",", ":"), allow_nan=False).encode("ascii")


def sha256(data):
    return hashlib.sha256(data).hexdigest()


def atomic_save(path, data, replace):
    """E2: same-directory temp, fsync, publish, and read the actual file back."""
    fd, name = tempfile.mkstemp(prefix=".zti-", dir=path.parent)
    try:
        with os.fdopen(fd, "wb") as stream:
            stream.write(data)
            stream.flush()
            os.fsync(stream.fileno())
        if replace:
            os.replace(name, path)
        elif os.name == "nt":
            os.rename(name, path)  # On Windows, fails if the destination exists.
        else:
            os.link(name, path)  # Atomic no-overwrite publication.
        actual = path.read_bytes()
        require(actual == data, "Published bytes differ from input")
        return sha256(actual)
    finally:
        try:
            os.unlink(name)
        except FileNotFoundError:
            pass


def capability_mask(names):
    if names == ["all"]:
        return (1 << len(OPERATIONS)) - 1
    choices = {".".join(p): i for i, p in enumerate(OPERATIONS)}
    require(all(n in choices for n in names), "Unknown capability")
    return sum(1 << choices[n] for n in set(names))


def validate_args(tool, action, original):
    """Explicit context and source-bound arguments, analogous to prompt gate.
    The input is data, never evaluated as Python or a shell command."""
    fields = {
        ("mouse", "move"): ("x y", ""),
        ("mouse", "click"): ("x y hwnd", "pid button expect"),
        ("keyboard", "type"): ("hwnd text", "pid expect"),
        ("keyboard", "key"): ("hwnd vk", "pid expect"),
        ("screen", "capture"): ("", "path"),
        ("window_detect", "list"): ("", "hwnd pid"),
        ("window_detect", "find"): ("", "hwnd pid title class_name"),
        ("window_focus", "activate"): ("hwnd", "pid"),
        ("process", "open"): ("path", ""),
        ("process", "close"): ("hwnd", "pid"),
        ("filesystem", "read"): ("path", ""),
        ("filesystem", "stat"): ("path", ""),
        ("filesystem", "write_new"): ("path text", ""),
        ("clipboard", "read"): ("", ""),
        ("clipboard", "write"): ("text", ""),
        ("audio", "record"): ("", "path seconds"),
        ("ipc", "ping"): ("", ""),
        ("ipc", "status"): ("", ""),
        ("ipc", "cancel"): ("target", ""),
    }
    require((tool, action) in fields and isinstance(original, dict), "Unknown action or invalid args")
    required, optional = (set(x.split()) for x in fields[(tool, action)])
    require(required <= original.keys() <= required | optional, "Missing or unexpected argument")
    args = dict(original)
    for k in ("hwnd", "pid", "x", "y", "vk", "seconds"):
        if k in args:
            lo, hi = {"hwnd": (1, (1 << (8 * C.sizeof(HWND))) - 1), "pid": (1, 0xffffffff),
                      "x": (-32768, 32767), "y": (-32768, 32767), "vk": (1, 254), "seconds": (1, 10)}[k]
            integer(args[k], lo, hi, k)
    for k in ("path", "text", "title", "class_name", "target", "button"):
        if k in args:
            string(args[k], k, {"path": 1024, "title": 1024, "class_name": 256, "target": 64,
                                "button": 8}.get(k, 4096 if tool == "keyboard" else MAX_TEXT))
    if "button" in args:
        require(args["button"] in ("left", "right"), "Unknown mouse button")
    if tool == "window_detect" and action == "find":
        require(any(args.get(k) for k in ("title", "class_name", "pid")), "Missing window selector")
    if "expect" in args:
        ex = args["expect"]
        require(isinstance(ex, dict) and set(ex) == {"hwnd", "text"}, "Invalid expected observation")
        integer(ex["hwnd"], 1, (1 << (8 * C.sizeof(HWND))) - 1, "expect.hwnd")
        string(ex["text"], "expect.text", 4095)
    if tool == "screen":
        args.setdefault("path", f"screen-{uuid.uuid4().hex}.bmp")
    if tool == "audio":
        args.setdefault("path", f"mic-{uuid.uuid4().hex}.wav")
    return args


@dataclass
class Slot:
    generation: int = 0
    active: bool = False
    status: int = SLEEP
    tick: int = 0
    caps: int = PHASE_MASK
    bits: list = field(default_factory=list)
    event: threading.Event = field(default_factory=threading.Event)

    def valid(self):
        return self.status in (SLEEP, WAKE, UPDATED, CLEAN) and self.tick >= 0 and self.generation > 0

    def phase(self, opcode, bit):
        require(self.active and self.valid(), "Invalid state")
        require(type(opcode) is int and 0 <= opcode < 16 and self.caps & (1 << opcode), "Opcode denied")
        require(len(self.bits) < 4 and opcode == PHASES[len(self.bits)], "Phase ordering violated")
        require(bit in (0, 1) and all(self.bits), "Previous phase denied")
        self.bits.append(bit)
        if bit == 0:
            self.status = CLEAN


class Registry:
    """Only the bridge owner mutates slots; dictionary is exact ID lookup."""
    def __init__(self):
        self.slots = [Slot() for _ in range(MAX_SLOTS)]
        self.free = list(reversed(range(MAX_SLOTS)))
        self.ids = {}
        self.tick = 0

    def allocate(self, rid):
        require(rid not in self.ids and self.free, "Duplicate request or registry full")
        i = self.free.pop()
        generation = self.slots[i].generation + 1
        self.tick += 1
        self.slots[i] = Slot(generation=generation, active=True, status=WAKE, tick=self.tick)
        handle = (i, generation)
        self.ids[rid] = handle
        return handle

    def lookup(self, handle):
        i, g = handle
        require(0 <= i < MAX_SLOTS and g > 0, "Invalid handle")
        slot = self.slots[i]
        require(slot.active and slot.generation == g, "Stale handle")
        return slot

    def release(self, rid, handle):
        slot = self.lookup(handle)
        require(self.ids.get(rid) == handle, "IPC correlation mismatch")
        slot.active = False
        del self.ids[rid]
        if slot.generation < MAX_GEN:
            self.free.append(handle[0])


class Journal:
    """E4: append, fsync and SHA-256 chain; never replay an unfinished action."""
    def __init__(self, path):
        self.path = path
        self.seq, self.last, self.pending, self.tick = 0, "0"*64, set(), 0
        self.last_completed = None
        if path.exists():
            with path.open("rb") as stream:
                for line in stream:
                    require(len(line) <= 65536 and line.endswith(b"\n"), "Truncated or oversized journal row")
                    row = json.loads(line, object_pairs_hook=unique_pairs, parse_constant=reject_constant)
                    require(isinstance(row, dict), "Invalid journal record")
                    digest = row.pop("hash", None)
                    require(row.get("seq") == self.seq+1 and row.get("previous") == self.last
                            and digest == sha256(canonical(row)), "Journal hash/sequence mismatch")
                    self.seq, self.last = row["seq"], digest
                    self.track(row)
        self.stream = path.open("ab", buffering=0)

    def track(self, row):
        self.tick = max(self.tick, row.get("tick", 0))
        key = row.get("operation")
        if row.get("event") == "intent":
            require(key not in self.pending, "Duplicate intent")
            self.pending.add(key)
        elif row.get("event") == "result" and key:
            if key in self.pending:
                self.pending.remove(key)
            self.last_completed = {"seq": self.seq, "hash": self.last, "tick": row.get("tick"),
                                   "state": row.get("state"), "gate": row.get("gate"),
                                   "postcheck": row.get("postcheck")}

    def append(self, row):
        record = {**row, "seq": self.seq+1, "previous": self.last}
        record["hash"] = sha256(canonical(record))
        data = canonical(record) + b"\n"
        require(len(data) <= 65536, "Journal record too large")
        offset = self.stream.tell()
        require(self.stream.write(data) == len(data), "Partial journal write")
        os.fsync(self.stream.fileno())
        with self.path.open("rb") as check:
            check.seek(offset)
            require(check.read(len(data)) == data, "Journal readback mismatch")
        self.seq, self.last = record["seq"], record["hash"]
        self.track(record)
        return self.last

    def close(self):
        self.stream.close()


class WorkspaceLease:
    """One local bridge process per workspace; kernel releases lock on exit."""
    def __init__(self, root):
        self.stream = (root / ".zti.lock").open("a+b")

    def __enter__(self):
        try:
            self.stream.seek(0, 2)
            if not self.stream.tell():
                self.stream.write(b"0")
                self.stream.flush()
            self.stream.seek(0)
            if os.name == "nt":
                import msvcrt
                msvcrt.locking(self.stream.fileno(), msvcrt.LK_NBLCK, 1)
            else:
                import fcntl
                fcntl.flock(self.stream, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BaseException:
            self.stream.close()
            raise
        return self

    def __exit__(self, *_):
        self.stream.close()


class Bridge:
    """Owner thread serializes registry, audit and result correlation.
    Desktop workers execute in one lane; file/audio work uses a second lane."""
    def __init__(self, win, output, journal, mask, root):
        self.win, self.output, self.journal, self.mask, self.root = win, output, journal, mask, root
        self.owner = queue.Queue(maxsize=MAX_JOBS*3)
        self.registry = Registry()
        self.registry.tick = journal.tick
        self.desktop = concurrent.futures.ThreadPoolExecutor(max_workers=1)
        self.other = concurrent.futures.ThreadPoolExecutor(max_workers=2)
        self.broken = False
        self.journal_failed = False
        if journal.pending:
            # There is no automatic replay of ambiguous external effects.
            self.broken = True
        if journal.last_completed:
            try:
                cp = json.loads((root / "state.json").read_bytes(), object_pairs_hook=unique_pairs,
                                parse_constant=reject_constant)
                last = journal.last_completed
                require(cp.get("journal_seq") == last["seq"] and cp.get("journal_hash") == last["hash"]
                        and cp.get("operation_tick") == last["tick"] and cp.get("state") == last["state"]
                        and cp.get("gate") == last["gate"] and cp.get("postcheck") == last["postcheck"]
                        and cp.get("state") in (UPDATED, CLEAN) and type(cp.get("tick")) is int
                        and cp["tick"] >= last["tick"] and type(cp.get("elapsed_ms")) in (int, float)
                        and math.isfinite(cp["elapsed_ms"]) and cp["elapsed_ms"] >= 0,
                        "Checkpoint differs from journal")
                self.registry.tick = max(self.registry.tick, cp["tick"])
            except (OSError, ValueError, TypeError, AttributeError):
                self.broken = True
        elif (root / "state.json").exists():
            self.broken = True
        self.thread = threading.Thread(target=self.owner_loop, name="zti-owner")
        self.thread.start()

    def emit(self, obj):
        self.output.write(json.dumps(obj, ensure_ascii=True, allow_nan=False) + "\n")
        self.output.flush()

    def call_owner(self, fn, *args):
        reply = concurrent.futures.Future()
        self.owner.put((fn, args, reply))
        return reply.result()

    def owner_loop(self):
        while True:
            item = self.owner.get()
            if item is None:
                return
            fn, args, reply = item
            try:
                reply.set_result(fn(*args))
            except BaseException as exc:
                reply.set_exception(exc)

    def audit(self, obj):
        # Record metadata, never request text, screen/audio data, or clipboard contents.
        keys = ("id", "event", "operation", "tool", "action", "status", "elapsed_ms",
                "working_set_before_bytes", "working_set_after_bytes", "error_code", "model_calls",
                "queue_ms", "handle", "tick", "phase_bits", "gate", "pre_state", "state",
                "timing_ns", "sha256", "error_type", "postcheck")
        entry = {k: obj[k] for k in keys if k in obj}
        entry["utc"] = time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())
        try:
            require(not self.journal_failed, "Journal write disabled after failure")
            return self.journal.append(entry)
        except Exception:
            self.broken = True
            self.journal_failed = True
            raise

    def admit(self, rid, tool, action, args):
        require(not self.broken or tool == "ipc", "Journal unavailable or unfinished intent; execution disabled")
        require(rid not in self.registry.ids, "Request id already active")
        index = OP_INDEX.get((tool, action))
        require(index is not None and self.mask & (1 << index), "Capability denied")
        begin = time.perf_counter_ns()
        args = validate_args(tool, action, args)
        if tool == "ipc":
            target = args.get("target")
            if action == "cancel":
                require(target in self.registry.ids, "Unknown active job")
                self.registry.lookup(self.registry.ids[target]).event.set()
            obj = {"id": rid, "event": "result", "tool": tool, "action": action,
                   **result(True, active=list(self.registry.ids),
                            cancel_requested=target if action == "cancel" else None,
                            execution_disabled=self.broken, unfinished_intents=len(self.journal.pending)),
                   "model_calls": 0, "elapsed_ms": (time.perf_counter_ns()-begin)/1e6}
            try:
                self.audit(obj)
            except Exception as exc:
                obj["audit_error"] = str(exc)
            self.emit(obj)
            return
        require(len(self.registry.ids) < MAX_JOBS, "Queue full")
        h = self.registry.allocate(rid)
        slot = self.registry.lookup(h)
        token = uuid.uuid4().hex
        meta = {"id": rid, "operation": token, "tool": tool, "action": action,
                "handle": list(h), "tick": slot.tick}
        self.emit({**meta, "event": "accepted"})
        pool = self.other if tool in ("audio", "filesystem") else self.desktop
        pool.submit(self.execute, meta, h, args, slot.event, time.perf_counter_ns())

    def gate(self, meta, h, observed, event):
        slot = self.registry.lookup(h)
        check_cancel(event)
        require(not self.broken and not slot.bits and isinstance(observed, dict), "Gate denied")
        slot.phase(0, 1)  # Actual Z0 captured by the worker.
        slot.phase(5, 1)  # Validated typed operation candidate.
        slot.phase(10, 1) # Known dispatcher, granted capability and pre-state.
        # A durable intent is the last operation before allowing native side effects.
        self.audit({**meta, "event": "intent", "status": "executing", "pre_state": observed,
                    "phase_bits": [*slot.bits, 1], "gate": 1})
        slot.phase(15, 1)
        return True

    def execute(self, meta, h, args, event, queued_at):
        start = time.perf_counter_ns()
        before = None
        timing = {}
        gate = 0
        try:
            before = self.win.memory()
            check_cancel(event)
            t = time.perf_counter_ns()
            observed = self.win.capture(meta["tool"], meta["action"], args)
            if "target" in observed and meta["tool"] != "window_detect":
                args["pid"] = observed["target"]["pid"]
            timing["capture"] = time.perf_counter_ns()-t
            t = time.perf_counter_ns()
            self.call_owner(self.gate, meta, h, observed, event)
            gate = 1
            timing["gate"] = time.perf_counter_ns()-t
            check_cancel(event)
            t = time.perf_counter_ns()
            value = getattr(self.win, meta["tool"])(meta["action"], args, event)
            timing["native_with_readback"] = time.perf_counter_ns()-t
            require(value.get("status") in ("verified", "unverified"), "Invalid native response")
        except Cancelled as exc:
            value = {"status": "cancelled", "error": str(exc), "error_type": type(exc).__name__}
        except Exception as exc:
            value = {"status": "failed", "error": str(exc), "error_type": type(exc).__name__,
                     "error_code": getattr(exc, "winerror", None) or getattr(exc, "errno", None)}
        try:
            after = self.win.memory()
        except Exception:
            after = None
        obj = {**meta, "event": "result", **value, "gate": gate,
               "postcheck": int(value["status"] == "verified"),
               "elapsed_ms": (time.perf_counter_ns()-start)/1e6,
               "working_set_before_bytes": before, "working_set_after_bytes": after,
               "model_calls": 0, "queue_ms": (start-queued_at)/1e6, "timing_ns": timing}
        self.call_owner(self.finish, obj, h)

    def finish(self, obj, h):
        slot = self.registry.lookup(h)
        if not slot.bits:
            slot.phase(0, 0)
        elif len(slot.bits) == 3:
            slot.phase(15, 0)
        slot.status = UPDATED if obj["status"] == "verified" else CLEAN
        require(slot.valid(), "Post-state inconsistent")
        obj["phase_bits"], obj["state"] = list(slot.bits), slot.status
        # CLEAN describes the bridge state, not rollback of earlier Windows effects.
        try:
            t = time.perf_counter_ns()
            digest = self.audit(obj)
            obj["timing_ns"]["journal_readback"] = time.perf_counter_ns()-t
            checkpoint = {"tick": self.registry.tick, "operation_tick": slot.tick, "state": slot.status,
                          "gate": obj["gate"], "postcheck": obj["postcheck"],
                          "journal_seq": self.journal.seq, "journal_hash": digest,
                          "elapsed_ms": obj["elapsed_ms"], "model_calls": 0}
            t = time.perf_counter_ns()
            obj["checkpoint_sha256"] = atomic_save(self.root / "state.json", canonical(checkpoint)+b"\n", replace=True)
            obj["timing_ns"]["checkpoint_readback"] = time.perf_counter_ns()-t
        except Exception as exc:
            self.broken = True
            obj["native_status"] = obj["status"]
            obj["status"] = "failed"
            obj["audit_error"] = str(exc)
        self.registry.release(obj["id"], h)
        self.emit(obj)

    def reject(self, rid, error):
        obj = {"id": rid, "event": "rejected", "status": "failed",
               "error": str(error), "error_type": type(error).__name__, "model_calls": 0}
        try:
            self.audit(obj)
        except Exception as exc:
            obj["audit_error"] = str(exc)
        self.emit(obj)

    def submit(self, rid, tool, action, args):
        return self.call_owner(self.admit, rid, tool, action, args)

    def close(self):
        def cancel_all():
            for handle in self.registry.ids.values():
                self.registry.lookup(handle).event.set()
        self.call_owner(cancel_all)
        self.desktop.shutdown(wait=True)
        self.other.shutdown(wait=True)
        self.owner.put(None)
        self.thread.join()


def serve(root, mask):
    win = Win(root)
    with WorkspaceLease(root):
        journal = Journal(root / "operations.jsonl")
        bridge = Bridge(win, sys.stdout, journal, mask, root)
        try:
            bridge.call_owner(bridge.emit, {"event": "ready", "protocol": 2, "tools": TOOLS,
                "workspace": str(root), "pid": os.getpid(),
                "capabilities": [".".join(pair) for i, pair in enumerate(OPERATIONS) if mask & (1 << i)],
                "unfinished_intents": len(journal.pending), "execution_disabled": bridge.broken})
            while True:
                line = sys.stdin.readline(MAX_LINE+1)
                if not line:
                    break
                rid = None
                try:
                    if len(line) > MAX_LINE:
                        # Discard remainder, never interpret its tail as a new request.
                        while line and not line.endswith("\n"):
                            line = sys.stdin.readline(MAX_LINE+1)
                        raise ValueError("Request too large")
                    rid, tool, action, args = parse_request(line)
                    bridge.submit(rid, tool, action, args)
                except (ValueError, TypeError, OSError) as exc:
                    bridge.call_owner(bridge.reject, rid, exc)
        finally:
            bridge.close()
            journal.close()


def recover_journal(root):
    """Explicit operator acknowledgement, preserves old bytes; never replays."""
    with WorkspaceLease(root):
        path = root / "operations.jsonl"
        require(path.is_file(), "No journal to archive")
        data = path.read_bytes()
        backup = root / ("operations.jsonl." + uuid.uuid4().hex + ".bak")
        digest = atomic_save(backup, data, replace=False)
        state = root / "state.json"
        if state.exists():
            atomic_save(root / (backup.name + ".state.bak"), state.read_bytes(), replace=False)
            state.unlink()
        path.unlink()
        print(json.dumps({"archived": str(backup), "sha256": digest, "replayed": 0}))
    return 0


class ResultChannel:
    """Collect JSONL for local tests, not a second production protocol."""
    def __init__(self):
        self.rows = queue.Queue()

    def write(self, text):
        self.rows.put(json.loads(text))

    def flush(self):
        pass

    def wait(self, rid, timeout=15):
        end = time.monotonic()+timeout
        while True:
            row = self.rows.get(timeout=max(0.001, end-time.monotonic()))
            if row.get("id") == rid and row.get("event") in ("result", "rejected"):
                return row


class PortableProbe:
    """Test-only backend. No Windows methods are represented as native proof."""
    def __init__(self):
        self.calls = 0
        self.started = threading.Event()

    def memory(self):
        return None

    def capture(self, tool, action, args):
        return {"test_only": True}

    def mouse(self, action, args, event):
        self.calls += 1
        check_cancel(event)
        return result(True, simulated=True)

    def audio(self, action, args, event):
        self.calls += 1
        self.started.set()
        event.wait(2)
        check_cancel(event)
        return result(False, simulated=True)


def self_test():
    class ProtocolTests(unittest.TestCase):
        def setUp(self):
            self.tmp = tempfile.TemporaryDirectory()
            self.root = Path(self.tmp.name).resolve()

        def tearDown(self):
            self.tmp.cleanup()

        def test_valid(self):
            self.assertEqual(parse_request('{"id":"a","tool":"ipc","action":"ping"}'), ("a","ipc","ping",{}))

        def test_invalid(self):
            for value in ('[]', '{"id":"a","tool":"x","action":"ping"}',
                          '{"id":"bad id","tool":"ipc","action":"ping"}',
                          '{"id":"a","id":"b","tool":"ipc","action":"ping"}',
                          '{"id":"a","tool":"ipc","action":"ping","args":{"x":NaN}}'):
                with self.assertRaises((ValueError, TypeError)):
                    parse_request(value)

        def test_workspace(self):
            self.assertEqual(workspace_path(self.root, "test.txt"), self.root / "test.txt")
            for path in ("../outside", "operations.jsonl", "state.json", ".zti.lock"):
                with self.assertRaises(ValueError):
                    workspace_path(self.root, path)

        def test_capability_gate(self):
            probe, out = PortableProbe(), ResultChannel()
            journal = Journal(self.root / "operations.jsonl")
            b = Bridge(probe, out, journal, capability_mask(["ipc.ping"]), self.root)
            try:
                with self.assertRaises(ValueError):
                    b.submit("x", "mouse", "move", {"x":1,"y":1})
                self.assertEqual(probe.calls, 0)
                b.submit("p", "ipc", "ping", {})
                self.assertEqual(out.wait("p")["status"], "verified")
            finally:
                b.close()
                journal.close()

        def test_generation_and_phase_order(self):
            reg = Registry()
            h = reg.allocate("x")
            slot = reg.lookup(h)
            with self.assertRaises(ValueError):
                slot.phase(15, 1)
            with self.assertRaises(ValueError):
                slot.phase(16, 1)
            for op in PHASES:
                slot.phase(op, 1)
            self.assertEqual(slot.bits, [1,1,1,1])
            reg.release("x", h)
            next_h = reg.allocate("x")
            self.assertEqual(h[0], next_h[0])
            self.assertGreater(next_h[1], h[1])
            with self.assertRaises(ValueError):
                reg.lookup(h)
            reg.lookup(next_h).caps = 0
            with self.assertRaises(ValueError):
                reg.lookup(next_h).phase(0, 1)

        def test_registry_capacity(self):
            reg = Registry()
            handles = [reg.allocate(str(i)) for i in range(MAX_SLOTS)]
            with self.assertRaises(ValueError):
                reg.allocate("overflow")
            slot = reg.lookup(handles[0])
            slot.status = WAKE | UPDATED
            with self.assertRaises(ValueError):
                slot.phase(0, 1)
            slot.status = WAKE
            reg.release("0", handles[0])
            self.assertNotEqual(reg.allocate("new"), handles[0])

        def test_gate_and_persist(self):
            probe, out = PortableProbe(), ResultChannel()
            journal = Journal(self.root / "operations.jsonl")
            b = Bridge(probe, out, journal, capability_mask(["all"]), self.root)
            try:
                with self.assertRaises(ValueError):
                    b.submit("bad", "mouse", "move", {"x":1})
                self.assertEqual(probe.calls, 0)
                b.submit("good", "mouse", "move", {"x":1,"y":1})
                row = out.wait("good")
                self.assertEqual(row["phase_bits"], [1,1,1,1])
                self.assertEqual(row["postcheck"], 1)
                self.assertEqual(probe.calls, 1)
                checkpoint = json.loads((self.root / "state.json").read_bytes())
                self.assertEqual(checkpoint["journal_hash"], journal.last)
                self.assertEqual(checkpoint["state"], UPDATED)
            finally:
                b.close()
                journal.close()
            reopened = Journal(self.root / "operations.jsonl")
            self.assertEqual(reopened.seq, 2)
            self.assertFalse(reopened.pending)
            reopened.close()

        def test_restart_checkpoint(self):
            p = self.root / "operations.jsonl"
            journal = Journal(p)
            probe, out = PortableProbe(), ResultChannel()
            b = Bridge(probe, out, journal, capability_mask(["all"]), self.root)
            b.submit("a", "mouse", "move", {"x":1,"y":1})
            self.assertEqual(out.wait("a")["status"], "verified")
            b.close()
            journal.close()
            journal = Journal(p)
            b = Bridge(probe, out, journal, capability_mask(["all"]), self.root)
            try:
                self.assertFalse(b.broken)
                b.submit("b", "mouse", "move", {"x":1,"y":1})
                self.assertEqual(out.wait("b")["tick"], 2)
            finally:
                b.close()
                journal.close()
            (self.root / "state.json").write_text("{}")
            journal = Journal(p)
            b = Bridge(probe, out, journal, capability_mask(["all"]), self.root)
            try:
                self.assertTrue(b.broken)
                with self.assertRaises(ValueError):
                    b.submit("c", "mouse", "move", {"x":1,"y":1})
            finally:
                b.close()
                journal.close()

        def test_async_cancel(self):
            probe, out = PortableProbe(), ResultChannel()
            journal = Journal(self.root / "operations.jsonl")
            b = Bridge(probe, out, journal, capability_mask(["all"]), self.root)
            try:
                b.submit("a", "audio", "record", {})
                self.assertTrue(probe.started.wait(2))
                b.submit("p", "ipc", "ping", {})
                # Wait consumes accepted; audio remains blocked until cancellation.
                self.assertEqual(out.wait("p")["status"], "verified")
                b.submit("c", "ipc", "cancel", {"target":"a"})
                self.assertEqual(out.wait("a")["status"], "cancelled")
            finally:
                b.close()
                journal.close()

        def test_atomic_no_overwrite(self):
            p = self.root / "data"
            self.assertEqual(atomic_save(p, b"a", False), sha256(b"a"))
            with self.assertRaises(FileExistsError):
                atomic_save(p, b"b", False)
            self.assertEqual(p.read_bytes(), b"a")
            atomic_save(p, b"b", True)
            self.assertEqual(p.read_bytes(), b"b")

        def test_corrupt_log(self):
            p = self.root / "operations.jsonl"
            journal = Journal(p)
            journal.append({"event":"intent","operation":"a"})
            journal.close()
            journal = Journal(p)
            self.assertEqual(journal.pending, {"a"})
            journal.close()
            p.write_bytes(p.read_bytes().replace(b"intent", b"result"))
            with self.assertRaises(ValueError):
                Journal(p)

        def test_journal_failure_veto(self):
            probe, out = PortableProbe(), ResultChannel()
            journal = Journal(self.root / "operations.jsonl")
            journal.close()
            b = Bridge(probe, out, journal, capability_mask(["all"]), self.root)
            try:
                b.submit("a", "mouse", "move", {"x":1,"y":1})
                row = out.wait("a")
                self.assertEqual(row["status"], "failed")
                self.assertEqual(probe.calls, 0)
            finally:
                b.close()

        def test_process_ipc(self):
            # Real separate process and correlated response, test-only backend.
            proc = subprocess.Popen([sys.executable, __file__, "--ipc-probe-child"],
                                    stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                    stderr=subprocess.PIPE, text=True)
            data = '{"id":"one","tool":"ipc","action":"ping"}\n{"id":"two","tool":"ipc","action":"ping"}\n'
            try:
                out, stderr = proc.communicate(data, timeout=10)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.communicate()
                self.fail("Child IPC timeout")
            rows = [json.loads(row) for row in out.splitlines()]
            self.assertEqual(proc.returncode, 0, stderr)
            self.assertEqual([x["id"] for x in rows], ["one","two"])
            self.assertTrue(all(x["pid"] == proc.pid != os.getpid() for x in rows))

    return unittest.TextTestRunner(verbosity=2).run(
        unittest.defaultTestLoader.loadTestsFromTestCase(ProtocolTests)).wasSuccessful()


def ipc_probe_child():
    """Only ping is implemented; no native side effects; used by self-test."""
    for line in sys.stdin:
        rid, tool, action, args = parse_request(line)
        require((tool, action) == ("ipc", "ping") and not args, "Probe supports ping only")
        print(json.dumps({"id": rid, "pid": os.getpid(), "test_only": True}), flush=True)
    return 0


def windows_smoke(root):
    """Use production dispatcher for open/find/close; never close existing windows."""
    win = Win(root)
    with WorkspaceLease(root):
        journal = Journal(root / "operations.jsonl")
        channel = ResultChannel()
        bridge = Bridge(win, channel, journal, capability_mask(["all"]), root)
        prefix = uuid.uuid4().hex[:12]
        event = threading.Event()
        start = time.perf_counter_ns()
        try:
            require(not bridge.broken, "Journal requires operator review")
            require(not any("notepad" in r["class_name"].casefold() for r in win.windows()),
                    "Close existing Notepad windows yourself before the smoke test")
            old = {r["hwnd"] for r in win.windows()}
            def run(step, tool, action, args):
                rid = prefix + "-" + step
                bridge.submit(rid, tool, action, args)
                return channel.wait(rid)
            opened = run("open", "process", "open", {"path":"notepad.exe"})
            require(opened.get("pid"), "No process identity; no window closed")
            pid = opened["pid"]
            def candidates():
                return [r for r in win.windows() if r["hwnd"] not in old and r["pid"] == pid
                        and "notepad" in r["class_name"].casefold()]
            require(win.poll(lambda: len(candidates()) == 1, event, 8), "No unique target window")
            found = run("find", "window_detect", "find", {"pid":pid})
            rows = [r for r in found.get("matches", []) if r["hwnd"] not in old
                    and "notepad" in r["class_name"].casefold()]
            require(len(rows) == 1, "No unique new Notepad window; no window closed")
            closed = run("close", "process", "close", {"hwnd":rows[0]["hwnd"], "pid":pid})
            proof = {"test":"notepad_open_find_close", "ok":closed["status"]=="verified",
                     "open":opened, "find":found, "close":closed,
                     "elapsed_ms":(time.perf_counter_ns()-start)/1e6, "model_calls":0}
        except Exception as exc:
            proof = {"test":"notepad_open_find_close", "ok":False, "error":str(exc),
                     "elapsed_ms":(time.perf_counter_ns()-start)/1e6, "model_calls":0}
        finally:
            bridge.close()
            journal.close()
        print(json.dumps(proof, ensure_ascii=True), flush=True)
        with (root / "smoke.jsonl").open("a", encoding="utf-8", newline="\n") as f:
            f.write(json.dumps(proof, ensure_ascii=True) + "\n")
            f.flush()
            os.fsync(f.fileno())
        return 0 if proof["ok"] else 1


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--workspace", type=Path)
    parser.add_argument("--allow", default=None, help="Comma-separated operation capabilities, or all")
    modes = parser.add_mutually_exclusive_group()
    modes.add_argument("--self-test", action="store_true")
    modes.add_argument("--windows-smoke", action="store_true")
    modes.add_argument("--recover-log", action="store_true")
    modes.add_argument("--ipc-probe-child", action="store_true", help=argparse.SUPPRESS)
    args = parser.parse_args()
    if args.self_test:
        return 0 if self_test() else 1
    if args.ipc_probe_child:
        return ipc_probe_child()
    if args.workspace is None:
        parser.error("--workspace is required; choose a dedicated local directory")
    root = args.workspace.resolve()
    root.mkdir(parents=True, exist_ok=True)
    if args.recover_log:
        return recover_journal(root)
    if os.name != "nt":
        parser.error("Live execution requires Windows")
    if args.windows_smoke:
        return windows_smoke(root)
    names = args.allow.split(",") if args.allow else list(DEFAULT_ALLOW)
    serve(root, capability_mask(names))
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (OSError, ValueError, RuntimeError) as exc:
        print(f"ZTI: {exc}", file=sys.stderr)
        sys.exit(1)

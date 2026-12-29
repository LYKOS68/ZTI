"""Model-independent async adapter for Windows tool executables.

The JARVIS call pipeline must import this module and expose its tool schema;
no private JARVIS protocol is assumed. The call stays responsive while child
processes execute. Python 3.10+, standard library.
"""
import argparse
import asyncio
import hashlib
import json
import os
from pathlib import Path
import tempfile
import time
import uuid

TOOLS = {
    "mouse": ("move", "click"), "keyboard": ("type", "key"),
    "screen": ("capture",), "window_detect": ("list", "find"),
    "window_focus": ("activate",), "process": ("open", "close"),
    "filesystem": ("read", "stat", "write_new"),
    "clipboard": ("read", "write"), "audio": ("record",), "ipc": ("ping",),
}
DESKTOP = {"mouse", "keyboard", "screen", "window_detect", "window_focus", "process", "clipboard"}


class WindowsTools:
    def __init__(self, bin_dir, workspace, *, allowed=None, max_pending=16, timeout=30):
        self.bin_dir = Path(bin_dir).resolve()
        self.workspace = Path(workspace).resolve()
        self.workspace.mkdir(parents=True, exist_ok=True)
        self.allowed = frozenset(allowed if allowed is not None else {
            ("ipc", "ping"), ("window_detect", "list"), ("window_detect", "find")
        })
        if any(t not in TOOLS or a not in TOOLS[t] for t, a in self.allowed):
            raise ValueError("Invalid allowed operation")
        if not 1 <= max_pending <= 32 or timeout <= 0:
            raise ValueError("Invalid limits")
        self.max_pending, self.timeout = max_pending, timeout
        self.desktop = asyncio.Lock()
        self.other = asyncio.Semaphore(2)
        self.active = set()

    async def call(self, tool, action, args=None, *, request_id=None):
        """One JSON request -> one correlated result. No shell is used."""
        rid = request_id or uuid.uuid4().hex
        if (tool, action) not in self.allowed:
            return {"id": rid, "status": "failed", "error": "capability denied"}
        if not isinstance(rid, str) or not 1 <= len(rid) <= 64 or any(
            c not in "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.-" for c in rid
        ):
            return {"id": rid, "status": "failed", "error": "invalid request id"}
        if rid in self.active or len(self.active) >= self.max_pending:
            return {"id": rid, "status": "failed", "error": "duplicate active ID or queue full"}
        if args is None:
            args = {}
        if not isinstance(args, dict):
            return {"id": rid, "status": "failed", "error": "args must be an object"}
        try:
            payload = json.dumps({"id": rid, "tool": tool, "action": action, "args": args},
                                 allow_nan=False, ensure_ascii=True).encode("ascii")
        except (TypeError, ValueError):
            return {"id": rid, "status": "failed", "error": "invalid JSON arguments"}
        if len(payload) > 65536:
            return {"id": rid, "status": "failed", "error": "request too large"}
        self.active.add(rid)
        started = time.perf_counter_ns()
        try:
            if tool == "ipc":
                return await self._execute(tool, action, rid, payload, started)
            lane = self.desktop if tool in DESKTOP else self.other
            async with lane:
                return await self._execute(tool, action, rid, payload, started)
        finally:
            self.active.discard(rid)

    async def _execute(self, tool, action, rid, payload, started):
        proc = None
        dispatch = time.perf_counter_ns()
        try:
            exe = self.bin_dir / f"zti-{tool}.exe"
            proc = await asyncio.create_subprocess_exec(
                str(exe), "--workspace", str(self.workspace),
                stdin=asyncio.subprocess.PIPE, stdout=asyncio.subprocess.PIPE,
                stderr=asyncio.subprocess.PIPE,
            )
            out, _ = await asyncio.wait_for(proc.communicate(payload), self.timeout)
            if len(out) > 2_000_000:
                raise ValueError("response exceeds bound")
            result = json.loads(out)
            if not isinstance(result, dict) or result.get("id") != rid or result.get("tool") != tool                     or result.get("action") != action or result.get("status") not in {"verified", "unverified", "failed"}:
                raise ValueError("correlation or protocol failure")
            if proc.returncode != 0 and result["status"] != "failed":
                raise ValueError("process exit disagrees with response")
            result["adapter_queue_ms"] = (dispatch-started)/1e6
            result["adapter_total_ms"] = (time.perf_counter_ns()-started)/1e6
            return result
        except (asyncio.TimeoutError, asyncio.CancelledError) as exc:
            if proc is not None and proc.returncode is None:
                try:
                    proc.kill()
                except ProcessLookupError:
                    pass
                await proc.communicate()
            if isinstance(exc, asyncio.CancelledError):
                raise
            return {"id": rid, "status": "failed", "error": "child timeout; outcome may be unknown"}
        except (OSError, ValueError) as exc:
            return {"id": rid, "status": "failed", "error": str(exc),
                    "outcome_may_be_unknown": proc is not None}

    async def laptop(self, tool, action, args=None):
        """Drop-in candidate for a Python laptop tool, not Moritz's private API."""
        return await self.call(tool, action, args)


def require(r, expected="verified"):
    if r.get("status") != expected:
        raise RuntimeError(f"{r.get('tool')}:{r.get('action')}: {r.get('status')}: {r.get('error', '')}")
    return r


async def native_smoke(bin_dir, workspace, desktop=False, audio=False, clipboard=False):
    """Noninteractive default, opt-in test desktop and microphone/clipboard."""
    allowed = {(t, a) for t, actions in TOOLS.items() for a in actions}
    bridge = WindowsTools(bin_dir, workspace, allowed=allowed)
    tag = uuid.uuid4().hex
    rows = []
    href = None
    async def run(t, a, args=None, expected="verified"):
        r = await bridge.call(t, a, args)
        rows.append({k: v for k, v in r.items() if k != "data"})
        if expected is not None:
            require(r, expected)
        if r.get("operation") and r.get("audit_sha256"):
            audit = bridge.workspace / "go-audit" / (r["operation"] + ".result.json")
            if hashlib.sha256(audit.read_bytes()).hexdigest() != r["audit_sha256"]:
                raise RuntimeError("native audit hash mismatch")
        if r.get("working_set_before_bytes") is None or r.get("working_set_after_bytes") is None:
            raise RuntimeError("native RAM measurement unavailable")
        return r.get("data") or {}
    try:
        p = await run("ipc", "ping")
        if p.get("pid") == os.getpid():
            raise RuntimeError("expected separate native process")
        name = f"smoke-{tag}.txt"
        data = await run("filesystem", "write_new", {"path":name,"text":"ZTI native proof"})
        if data["sha256"] != hashlib.sha256(b"ZTI native proof").hexdigest():
            raise RuntimeError("file hash mismatch")
        await run("filesystem", "read", {"path":name})
        await run("filesystem", "stat", {"path":name})
        if desktop:
            fixture = str((bridge.bin_dir / "zti-smoke-fixture.exe").resolve())
            opened = await run("process", "open", {"path":fixture})
            window = opened["observed_window"]
            href = {"hwnd":window["hwnd"],"pid":window["pid"]}
            found = await run("window_detect", "find", {"pid":href["pid"],"class_name":"Edit"})
            matches = [w for w in found["matches"] if w["hwnd"] == href["hwnd"]]
            if len(matches) != 1:
                raise RuntimeError("fixture identity not unique")
            await run("window_focus", "activate", href)
            l,t,r,b = matches[0]["rect"]
            point = {"x":(l+r)//2,"y":(t+b)//2}
            await run("mouse", "move", point)
            # Input insertion is NOT a verified application postcondition.
            await run("mouse", "click", {**href,**point}, "unverified")
            await run("keyboard", "type", {**href,"text":"ZTI native proof",
                      "expect":{"hwnd":href["hwnd"],"text":"ZTI native proof"}})
            await run("screen", "capture", {"path":f"screen-{tag}.bmp"})
            await run("process", "close", href)
            href = None
        if clipboard:
            # Read-only: never overwrite the user's clipboard. Content excluded from proof.
            await run("clipboard", "read")
        if audio:
            await run("audio", "record", {"seconds":1,"path":f"mic-{tag}.wav"})
        ok, error = True, None
    except Exception as exc:
        ok, error = False, str(exc)
    finally:
        if href:
            await bridge.call("process", "close", href)
    proof = {"ok":ok,"error":error,"desktop":desktop,"audio":audio,
             "clipboard_read":clipboard,"results":rows}
    out = bridge.workspace / f"native-smoke-{tag}.json"
    out.write_text(json.dumps(proof, indent=2), encoding="utf-8")
    print(json.dumps(proof, indent=2))
    print(f"Evidence: {out}")
    return 0 if ok else 1


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--bin", type=Path, default=Path(__file__).parent / "bin")
    parser.add_argument("--workspace", type=Path, default=Path(tempfile.gettempdir()) / "zti-native-smoke")
    parser.add_argument("--smoke", action="store_true", required=True)
    parser.add_argument("--desktop", action="store_true", help="opens private fixture, moves mouse, types, captures screen")
    parser.add_argument("--audio", action="store_true", help="records one second of default microphone")
    parser.add_argument("--clipboard", action="store_true", help="reads current Unicode clipboard")
    args = parser.parse_args()
    return asyncio.run(native_smoke(args.bin,args.workspace,args.desktop,args.audio,args.clipboard))


if __name__ == "__main__":
    raise SystemExit(main())

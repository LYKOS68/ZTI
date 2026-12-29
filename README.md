# ZTI — Windows tool bridge

One executable Python source file (`main.py`, Python 3.10+, standard library).
No API keys, model dependency, server, or imported reference scripts. The
calling voice assistant remains responsible for conversation, visual planning,
permission to perform consequential actions and external model calls. The
bridge is an ordinary non-elevated Windows process in the interactive desktop
session; it is not a kernel driver or security sandbox.

## Run on Windows

```powershell
python main.py --self-test
python main.py --workspace "$env:TEMP\zti-win32-probe" --windows-smoke
python main.py --workspace "$env:TEMP\zti-win32-probe" --allow all
```

Start the last command as a persistent child process with redirected stdin,
stdout, stderr. Keep stdin open during the call. JSONL protocol version 2:
one JSON object per line, an accepted event for queued work, followed by one
correlated result. IPC ping/status/cancel are separate control messages, not
desktop clicks. Each active ID must be unique. EOF cancels outstanding jobs
cooperatively and shuts down the worker lanes. No automatic replay.
By default only window enumeration/find and IPC are allowed; use `--allow`
with a comma-separated list such as
`ipc.ping,ipc.status,ipc.cancel,process.open,process.close,window_detect.find`.
`--allow all` gives the local operator all listed actions; use intentionally.

## Tool contract

| Tool | Action | Args |
|---|---|---|
| mouse | move | x, y |
| mouse | click | x, y, hwnd; optional pid, button (left/right), expect |
| keyboard | type | hwnd, text; optional pid, expect |
| keyboard | key | hwnd, vk (virtual key); optional pid, expect |
| screen | capture | optional path (.bmp, workspace-relative) |
| window_detect | list | optional hwnd parent |
| window_detect | find | optional hwnd parent; title substring, class_name or pid (at least one selector) |
| window_focus | activate | hwnd; optional pid |
| process | open | path (existing absolute local file/program or notepad.exe) |
| process | close | hwnd; optional pid (normal WM_CLOSE only) |
| filesystem | read, stat | relative path |
| filesystem | write_new | relative path, text |
| clipboard | read | none |
| clipboard | write | text (replaces current clipboard) |
| audio | record | seconds (1–10), optional relative .wav path |
| ipc | ping, status | none |
| ipc | cancel | target (active request ID) |

Example stdin lines:

```json
{"id":"a","tool":"process","action":"open","args":{"path":"notepad.exe"}}
{"id":"b","tool":"window_detect","action":"find","args":{"title":"Notepad"}}
{"id":"c","tool":"ipc","action":"status"}
```

Use the observed HWND and PID rather than guesses. Coordinates are physical
virtual-screen pixels when DPI awareness succeeds. Child-window enumeration
provides Win32 titles, class, rect and PID, not full UI Automation or OCR.
For a click or typed input, optionally supply an exact changed control-text
postcondition (`"expect":{"hwnd":123,"text":"expected"}`); the control must belong
to the target process. Without a postcondition, input delivery is
`unverified`, even when SendInput reports success. Windows foreground rules,
UIPI, protected desktops and custom-drawn controls may prevent action or
observation. App launch can hand off to another process; verified only when a
unique new window of the returned PID is observed; otherwise inspect separately.
Audio uses WinMM default microphone PCM capture, not system/FL Studio loopback.
A screenshot can contain private information; no upload is performed.
File reads/writes are bounded and workspace-relative, new files only; use a
trusted workspace without concurrent untrusted filesystem modification
(path checks are not a security sandbox).

## Integrated reference mechanisms

- **MyOS:** native Windows equivalents of user32 SendInput, cursor, foreground,
  enumeration/window text, clipboard; GDI GetDC, CreateCompatibleDC,
  CreateCompatibleBitmap, BitBlt, GetDIBits; ShellExecuteExW, PostMessageW,
  WaitForSingleObject, GetProcessMemoryInfo. MyOS is a Linux Win32
  implementation; its internal C globals/locks are not copied as Windows
  internals.
- **ZTI2 Main.go 242–319, 513–570, 1276–1460:** one-hot state, opcode
  0/5/10/15, generation-tagged slot registry (256 slots), fixed operation
  dispatch mapping, per-operation permission bitmask plus phase bitset,
  single owner thread. Prompt gate is adapted to typed request arguments and
  explicit source/target fields; no model invocation exists.
- **run01:** exact ID dictionary lookup with stale-handle check; bounded jobs
  (32), separate serialized desktop and parallel non-desktop worker lanes;
  bounded predicate wait and cancellation, local process boundary via stdio.
  The portable IPC smoke spawns a real subprocess of the same main.py and
  checks PID and request correlation. No private MyOS transport, kernel queue,
  native window-manager implementation or kernel capability is emulated.
- **E1–E4 / LOCK_ORDER:** read Z0, typed operation candidate, validation,
  durable intent before gate opening, native call and actual readback, commit
  or clean logical state. E2 uses same-directory temp + fsync + atomic publish
  + SHA-256 readback. E4 journal chains records and detects truncated/tampered
  rows; E1 validates checkpoint against the last completion on reopening.
  CLEAN means no verified logical commit; it does not undo Windows effects.

## Measurements and recovery

`operations.jsonl`: sequence, previous SHA-256, hash, input-independent
operation ID, phase bits, gate, observed pre-state metadata, status,
postcheck, queue/elapsed timing, bridge working set before/after in bytes,
model_calls (always 0), error type/code. No command bodies, clipboard text,
screenshots or audio in the audit. `state.json` is the atomic last completion
checkpoint, with current tick, operation tick and journal hash. Result events
also include stage timings for capture, gate, native call with readback, journal
and checkpoint; the latter two cannot be included in the already committed
journal record. This measures the bridge, not MyOS compositor frame times,
Windows kernel RAM or external model latency. The chain is corruption detection,
not a keyed signature or an adversarial security boundary.

Only one bridge per workspace (OS file lock). If the journal is corrupt, the
checkpoint disagrees, or an unfinished intent is found, the bridge refuses new
native actions; never assume the external action did not occur. Review the
workspace and explicitly acknowledge by archiving the previous log:

```powershell
python main.py --workspace "$env:TEMP\zti-win32-probe" --recover-log
```

This preserves old journal bytes and checkpoint (if present) as unique .bak
files, then starts fresh on the next launch. A v1 unchained log also requires
this step or a fresh workspace.

## Verification

`--self-test`: portable tests cover strict decoding, capability denial,
preflight validation, generation reuse, phase order, registry capacity,
asynchrony, cancellation, real subprocess IPC, write/readback, journal
tampering, fail-closed persistence and checkpoint restart. Test backend is
explicitly simulated; no Windows behavior claimed.

`--windows-smoke`: uses production bridge to open Notepad, find an unambiguous
new window belonging to that PID, and close it normally, with readback and
measurements in `operations.jsonl` and `smoke.jsonl`. Close existing Notepad
windows before running. Modern Notepad shell handoff may fail the identity
check safely; no unrelated window is closed. Native tests have not been run
in the Linux authoring environment. No live JARVIS/FENRIR client is included.

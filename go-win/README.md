# ZTI Windows executable tools

Go standard library, Windows 64-bit, native Win32. The original root
`main.py` remains intact as an independent Python implementation. The shared
Go package `winbridge` is the code used by every executable and is also
importable by FENRIR (no Python dependency in the Go tool process).

## Build and validate

On an interactive Windows PC with Go 1.22+ and Python 3.10+:

```powershell
cd go-win
.\build.ps1
python jarvis_adapter.py --smoke
python jarvis_adapter.py --smoke --desktop
# Optional, explicit microphone recording and read-only clipboard test:
python jarvis_adapter.py --smoke --desktop --audio --clipboard
```

Ten independently callable `bin/zti-*.exe` tool executables are built from the
same source with a build-time tool binding (capability). A separate disposable
`zti-smoke-fixture.exe` is for testing only. `build-manifest.json` contains
actual binary sizes and SHA-256 values. The native smoke emits measured RAM,
latency, outcome and audit hash. The default tests filesystem and separate
process IPC, not desktop. Desktop tests launch a disposable Win32 edit
window; focus can be denied by Windows, and any test failure stays a failure.
Click alone is deliberately "unverified"; typed text must be read back
exactly from the fixture. Screen capture saves a BMP locally; audio recording
uses the default microphone, not FL Studio loopback. Clipboard test is
read-only and requires available Unicode text. No private JARVIS protocol is
assumed or included.

## Executables

Each reads exactly one JSON request from stdin (EOF delimits input), returns
one JSON result to stdout, and exits. Stderr is diagnostic only. Required
`--workspace` identifies a dedicated local directory. Capabilities are
bound by executable; e.g. `zti-ipc.exe` cannot launch a process. Input is never
passed to a shell. Use only a trusted local caller and workspace; this is
not an OS security sandbox. Desktop operations share a named Windows mutex
in the current interactive session. A timeout or crash can leave unknown
external effects; do not replay automatically.

```powershell
'{"id":"a","tool":"ipc","action":"ping","args":{}}' | .\bin\zti-ipc.exe --workspace "$env:TEMP\zti-native-smoke"
```

Tool names/actions: mouse move/click; keyboard type/key; screen capture;
window_detect list/find; window_focus activate; process open/close;
filesystem read/stat/write_new; clipboard read/write; audio record;
ipc ping. The actual field names are declared in `winbridge/bridge.go`.
See the root README for compatible argument meanings; IPC status/cancel
are not implemented inside these one-shot executable processes. The adapter
limits active requests and serializes desktop actions; its caller can cancel
an asyncio task, but cannot undo an already delivered native action.

A result has gate, phase_bits, postcheck, elapsed_ms, stage_ns,
working_set_before_bytes, working_set_after_bytes, model_calls (0),
operation, audit_sha256 and status. An unverified SendInput delivery or
ShellExecute handoff is not reported as verified. Each admitted operation
writes an immutable intent before execution and a result referencing the
intent SHA-256 in `go-audit/`. Logs exclude content and arguments; intent
without result requires operator review. No automatic replay. These are
per-operation proof records, not the root Python bridge's global journal.
The RAM value is the current executable working set; the Python adapter
also reports queue and total latency including subprocess startup.

## Python/JARVIS integration

Use the module in the caller's existing asyncio event loop. Replace only the
Windows backend of the assistant, not speech, TTS or models:

```python
from jarvis_adapter import WindowsTools

windows = WindowsTools(
    bin_dir=r"C:\path\to\ZTI\go-win\bin",
    workspace=r"C:\path\to\zti-workspace",
    allowed={
        ("process", "open"), ("process", "close"),
        ("window_detect", "find"), ("window_focus", "activate"),
        ("mouse", "move"), ("mouse", "click"),
        ("keyboard", "type"), ("ipc", "ping"),
    },
)

async def laptop(tool, action, args):
    return await windows.laptop(tool, action, args)
```

Register that callable as an asynchronous tool in the real voice
orchestrator. Decide its allowed operations locally; require separate
human approval before payments, publication or destructive actions. Tool
data is not a trusted instruction source. The adapter tests use mocked
subprocess responses; native smoke requires actual Windows. For Go clients,
import `winbridge`, instantiate `NewSystem()`, then invoke
`Run(workspace, boundTool, request, system)` with explicit capability.

References: MyOS user32/gdi32/kernel32/psapi, ZTI run01 operation and process
contracts and ZTI2 opcode/gate, E1–E4 pre-state and readback. The standalone
Go contract has been adapted to stateless one-shot calls; it does not pretend
to implement the full MyOS kernel or the root Python job registry. No code
from the actual private JARVIS listener was available.

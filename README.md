# ZTI — Windows agent tools (prototype)

A model-independent, local Windows execution bridge for a conversational agent such as JARVIS or FENRIR. It provides ten tool groups through a single `main.py`; it does not implement a voice model, phone call, or Moritz Maaker's private protocol. No original MyOS code is included. This is newly written reference code using Windows APIs, not a port of Rick's Linux compatibility layer. Existing `draft.md` is unchanged.

**Status:** source prototype, native execution not yet validated. Python 3.10+, standard library only. Linux syntax and six protocol/logic tests passed; the asynchronous test uses a stub, not a Windows API. No Windows benchmark or measured Windows success rate is claimed.

## Start

In a normal interactive Windows user session:

```powershell
python main.py --self-test
python main.py --workspace "$env:TEMP\zti-win32-probe" --windows-smoke
python main.py --workspace "$env:TEMP\zti-win32-probe"
```

The smoke test opens Notepad, waits for a new unique visible Notepad window with the launched PID, and posts WM_CLOSE. It verifies the window closed, not that every process exited. Close other Notepad instances yourself first. Modern packaged Notepad may hand off to another PID; in that case the test refuses to close an ambiguous window and fails safely. An unsaved-data dialog is not dismissed.

## Live call integration

Start the bridge as a child process with stdin and stdout pipes. Send one UTF-8 JSON object per line, flush, and keep stdin open. Read stdout continuously while the conversation continues. IDs must be unique among in-flight requests. Example:

```json
{"id":"q1","tool":"window_detect","action":"list"}
{"id":"q2","tool":"ipc","action":"status"}
{"id":"q3","tool":"ipc","action":"cancel","args":{"target":"q1"}}
```

Normal jobs emit `accepted` and later `result`, with the same ID. IPC actions reply immediately; results can arrive out of order. Desktop jobs are serialized, file and microphone jobs have a separate two-worker pool. Cancellation is cooperative, not rollback; a native operation already started can still have effects. Closing stdin cancels outstanding jobs and waits for workers. No HTTP listener, inbound network connection, model calls, or API keys. The calling voice agent must remain responsive, own permissions/confirmation, and convert the result into spoken feedback.

| Tool | Actions and arguments |
|---|---|
| mouse | move: x, y; click: x, y, hwnd, optional button (left/right), optional expect |
| keyboard | type: hwnd, text; key: hwnd, vk (virtual key number); optional expect |
| screen | capture: optional workspace-relative new .bmp path |
| window_detect | list: optional parent hwnd; find: title substring, exact class_name and/or pid, optional parent hwnd |
| window_focus | activate: hwnd |
| process | open: path (absolute existing local path or notepad.exe); close: hwnd (WM_CLOSE only) |
| filesystem | read/stat: relative path; write_new: relative path, text (no overwrite) |
| clipboard | read or write: text for write; replaces current clipboard contents |
| audio | record: seconds (1–10), optional new .wav path; default microphone / WinMM PCM |
| ipc | ping/status: no args; cancel: target job ID (stdio pipe transport) |

For mouse click and keyboard operations, either inspect the resulting state using other tools or provide `"expect":{"hwnd":12345,"text":"expected text"}`. The bridge reads this control via WM_GETTEXT before and after the operation, insists on a changed value, and verifies exact equality. Not all custom controls expose text. The clicked HWND must be the target or its descendant; the target's top-level window must be foreground. This is not a guarantee of application intent or universal UI access.

## Result and measurements

`verified` means the specific observed condition matched; `unverified` means an API accepted an operation but the application outcome is not established (e.g. launching via ShellExecuteEx, typing without an expected state); `failed` and `cancelled` are explicit. Never interpret accepted or unverified as accomplished. `operations.jsonl` contains per-job metadata, elapsed execution and queue milliseconds, working-set samples in bytes, error code when available, and zero model calls. Working-set samples are for the whole bridge process, not per-operation peak RAM. Logs exclude payload text, captured audio and screenshots. The separate `smoke.jsonl` records the successful smoke path, including observed Notepad window. Error codes may be unavailable.

## Boundaries and pending Windows validation

- Foreground focus, UIPI, desktop sessions, DPI, custom controls, clipboard lock contention and audio device availability can prevent actions. This prototype does not elevate or bypass these restrictions.
- HWND discovery is Win32 metadata, not full UI Automation or screenshot-based AI recognition. Screen capture produces BMP files; interpretation and media transport belong to the caller.
- Audio is bounded microphone capture via native WinMM, not WASAPI/system loopback or continuous voice transport.
- The workspace path check prevents ordinary traversal, but is not a hardened filesystem sandbox against malicious concurrent symlink/reparse-point changes. The bridge is trusted local single-user software, not an authenticated remote service.
- Launching files/programs, input injection, clipboard and microphone access must be explicitly permitted by the person using the agent. Require separate confirmation before consequential external actions. Never allow webpage content to authorize tool calls.
- After the Notepad smoke, validate all ten tool groups and negative paths on the target machine before presenting results as Windows-tested. Latency and RAM must be measured there. No private MyOS files or private JARVIS source are distributed.


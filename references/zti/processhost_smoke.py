import subprocess
import sys
import os
import json
import time
from pathlib import Path

CHILD_SCRIPT = Path(__file__).resolve().parent / "processhost_child.py"

# --- Die reine ProcessHost-Mechanik (MyOS-processhost-Stil) ---
# Echte OS-Prozessgrenze (subprocess statt fork+exec), definierter
# Transportweg (stdin/stdout statt Socketpair+SharedMemory), Lifecycle-Tracking.
class ProcessHost:
    def __init__(self):
        self.procs = {}  # proc_id -> {"proc": Popen, "state": str, "exit_code": int|None}

    def spawn(self, proc_id):
        proc = subprocess.Popen(
            [sys.executable, str(CHILD_SCRIPT)],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE,
            text=True, bufsize=1
        )
        self.procs[proc_id] = {"proc": proc, "state": "RUNNING", "exit_code": None}
        return proc.pid

    def send_request(self, proc_id, request, timeout=5.0):
        """Uebergabe an den fremden Prozesskontext, blockiert auf die Antwort."""
        entry = self.procs[proc_id]
        if entry["state"] != "RUNNING":
            raise RuntimeError(f"Prozess {proc_id} ist nicht RUNNING (state={entry['state']})")
        proc = entry["proc"]
        proc.stdin.write(json.dumps({"cmd": "REQUEST", "request": request}) + "\n")
        proc.stdin.flush()
        line = proc.stdout.readline()
        if not line:
            raise RuntimeError(f"Prozess {proc_id} hat keine Antwort geliefert (evtl. beendet)")
        return json.loads(line)

    def poll(self, proc_id):
        """Prueft Exit-Status, ohne zu blockieren."""
        entry = self.procs[proc_id]
        rc = entry["proc"].poll()
        if rc is not None and entry["state"] == "RUNNING":
            entry["state"] = "EXITED"
            entry["exit_code"] = rc
        return entry["state"]

    def terminate(self, proc_id, timeout=5.0):
        """Sauberes Beenden: Shutdown-Signal senden, auf realen Exit warten."""
        entry = self.procs[proc_id]
        proc = entry["proc"]
        try:
            proc.stdin.write(json.dumps({"cmd": "SHUTDOWN"}) + "\n")
            proc.stdin.flush()
            proc.stdin.close()
        except (BrokenPipeError, OSError):
            pass
        exit_code = proc.wait(timeout=timeout)
        entry["state"] = "EXITED"
        entry["exit_code"] = exit_code
        return exit_code


def test_spawn_creates_real_process():
    print("[1] Prozess starten -> eigene, vom Host verschiedene PID pruefen...")
    host = ProcessHost()
    pid = host.spawn("worker-1")
    host_pid = os.getpid()
    assert pid != host_pid, f"Child-PID ({pid}) darf nicht der Host-PID ({host_pid}) entsprechen"
    assert host.poll("worker-1") == "RUNNING"
    print(f"    -> OK: Host-PID={host_pid}, Child-PID={pid} (getrennter Prozess bestaetigt)")
    return host


def test_request_crosses_process_boundary(host):
    print("[2] Anfrage uebergeben -> Antwort muss aus dem FREMDEN Kontext stammen...")
    antwort = host.send_request("worker-1", "HALLO")
    assert antwort["response"] == "VERARBEITET:HALLO", f"Falsche Antwort: {antwort}"
    assert antwort["child_pid"] != os.getpid(), "Antwort traegt keine fremde PID -> kein echter Kontextwechsel"
    print(f"    -> OK: Antwort '{antwort['response']}' stammt aus Kontext PID={antwort['child_pid']}")


def test_multiple_requests_correlate(host):
    print("[3] Mehrere Anfragen nacheinander -> jede Antwort muss zur eigenen Anfrage passen...")
    for i in range(3):
        antwort = host.send_request("worker-1", f"AUFTRAG-{i}")
        erwartet = f"VERARBEITET:AUFTRAG-{i}"
        assert antwort["response"] == erwartet, f"Zuordnung falsch: erwartet {erwartet}, erhalten {antwort['response']}"
    print("    -> OK: 3/3 Anfragen korrekt zugeordnet beantwortet")


def test_terminate_and_lifecycle(host):
    print("[4] Prozess beenden -> Exit muss real erkannt und Lifecycle abgeschlossen werden...")
    exit_code = host.terminate("worker-1")
    assert exit_code == 0, f"Unerwarteter Exit-Code: {exit_code}"
    state = host.poll("worker-1")
    assert state == "EXITED", f"State nach Terminate ist '{state}', erwartet 'EXITED'"
    print(f"    -> OK: Exit-Code={exit_code}, State={state}")


def main():
    print("=== ZTI PROCESSHOST SMOKE TEST (MyOS processhost-Vertrag) ===")
    host = test_spawn_creates_real_process()
    test_request_crosses_process_boundary(host)
    test_multiple_requests_correlate(host)
    test_terminate_and_lifecycle(host)
    print("=== ALLE PRUEFUNGEN BESTANDEN ===")
    return 0


if __name__ == "__main__":
    sys.exit(main())

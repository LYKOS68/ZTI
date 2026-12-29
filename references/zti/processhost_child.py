import sys
import os
import json

# Der Child-Prozess: eigener Adressraum, eigene PID, kein geteilter In-Process-Zustand
# mit dem Host. Kommunikation ausschliesslich ueber stdin/stdout (definierte Grenze).
def main():
    for line in sys.stdin:
        line = line.strip()
        if not line:
            continue
        req = json.loads(line)
        if req.get("cmd") == "SHUTDOWN":
            break
        # Beweis der echten Prozessgrenze: die Antwort enthaelt die eigene PID,
        # die zwingend von der Host-PID verschieden ist.
        antwort = {
            "response": f"VERARBEITET:{req.get('request')}",
            "child_pid": os.getpid()
        }
        sys.stdout.write(json.dumps(antwort) + "\n")
        sys.stdout.flush()
    return 0


if __name__ == "__main__":
    sys.exit(main())

import sys
import traceback
from object_manager import ObjectManager, InvalidHandleError

def run_proof():
    print("[1] Initialisiere Kern-ObjectManager...")
    manager = ObjectManager()

    print("[2] Zustand registrieren -> opakes Ticket erzeugen...")
    initial_state = {"status": "WAKE", "payload": "SEKRET_DATEN"}
    handle = manager.register(initial_state)
    print(f"    -> Ticket erhalten: {handle}")

    print("[3] Ticket pruefen -> gueltigen Zustand referenzieren...")
    data = manager.read(handle)
    assert data["payload"] == "SEKRET_DATEN", "Fehler: Daten nicht korrekt gelesen!"
    print("    -> Daten erfolgreich und sicher gelesen.")

    print("[4] Referenz halten (Simulation eines zweiten Aufrufers)...")
    manager.add_ref(handle)
    print("    -> RefCount erhoeht.")

    print("[5] Erste Referenz freigeben (sollte Zustand erhalten)...")
    manager.deref(handle)
    # Beweis, dass es noch da ist:
    manager.read(handle)
    print("    -> Erste Referenz weg, Objekt lebt noch.")

    print("[6] Letzte Referenz freigeben -> bei null Zustand vollstaendig zerstoeren...")
    manager.deref(handle)
    print("    -> Objekt zerstoert.")

    print("[7] BEWEIS: Altes Ticket erneut verwenden -> Zugriff muss hart fehlschlagen...")
    try:
        manager.read(handle)
        # Wenn wir hier ankommen, hat die Mechanik versagt!
        print("[FAIL] Mechanik gebrochen! Das alte Ticket wurde akzeptiert.")
        sys.exit(1)
    except InvalidHandleError as e:
        print(f"    -> [SUCCESS] Zugriff hart blockiert: {e}")
        
    print("\n=== MYOS STACK 1 IN ZTI ERFOLGREICH BEWIESEN ===")
    return 0

if __name__ == "__main__":
    sys.exit(run_proof())

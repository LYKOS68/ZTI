import sys

# --- ZTI-II-Kanon (01_spezifikationen/ZTI.yaml) auf Index-Dispatch (Fall 5) angewendet ---
# Kette: Z -> BIT(z_t) -> T -> BIT(t_i) -> I -> BIT(i_ii) -> II -> BIT(ii_commit) -> COMMIT
# Jedes BIT ist eine EIGENE, unabhaengige 3+1-Schranke (nicht ein einzelnes Gate am Ende
# wie in abcd_dispatch_smoke.py). Bei 0: sofortiger DROP, die Folgestation laeuft NICHT.
#
# Stationsdeutung (aus ZTI.yaml woertlich uebernommen):
#   Z  = SUBSTRAT   "Aktualer Speicherwert im Register"      -> hier: roher Input
#   T  = KINESIS    "Deterministischer Uebergang Z_alt->Z_neu" -> hier: Bounds-Berechnung
#   I  = EIDOS      "Datentyp, Schema und Praedikat assert(P)" -> hier: Handler-Schema-Check
#   II = DOPPEL_WAECHTER "Kohaesion + Reibungs-/Fehlerveto"    -> hier: Callable+Payload-Veto
#   COMMIT = ZUSTANDSBINDUNG, Bedingung: alle 4 Zwischen-Bits == 1

class DispatchTable:
    def __init__(self, size):
        self._table = [None] * size
        self._size = size

    def register(self, index, handler):
        self._table[index] = handler

    def get(self, index):
        return self._table[index]


aufrufe = []

def on_key_down(payload):
    aufrufe.append(("KEY_DOWN", payload))

def on_mouse_move(payload):
    aufrufe.append(("MOUSE_MOVE", payload))


MSG_KEY_DOWN, MSG_MOUSE_MOVE, MSG_UNUSED = 0, 1, 2
MSG_COUNT = 3


class ZTIIKette:
    def __init__(self):
        self.table = DispatchTable(MSG_COUNT)
        self.table.register(MSG_KEY_DOWN, on_key_down)
        self.table.register(MSG_MOUSE_MOVE, on_mouse_move)
        # MSG_UNUSED bleibt bewusst ohne Handler (fuer bit_i_ii=0-Fall)
        self.state = {"data": None, "status": "SLEEP", "tick": 0,
                       "bits": {}, "letzte_station": None}

    def _z(self, raw_input):
        """Z: Substrat lesen. Faellt auf 0, wenn kein realer/valider Speicherwert vorhanden."""
        index = raw_input.get("index")
        gueltig = isinstance(index, int)
        return index, (1 if gueltig else 0)

    def _t(self, index):
        """T: Kinesis - deterministischer Uebergang. Hier: Bounds-Berechnung Z_alt->Z_neu."""
        bounds_ok = 0 <= index < self.table._size
        return bounds_ok, (1 if bounds_ok else 0)

    def _i(self, index):
        """I: Eidos - Datentyp/Schema-Praedikat. Hier: existiert ein Handler-Schema fuer index?"""
        handler = self.table.get(index)
        return handler, (1 if handler is not None else 0)

    def _ii(self, handler, payload):
        """II: Doppel-Waechter - Kohaesion (callable) + Reibungsveto (Payload darf nicht None sein)."""
        kohaerent = callable(handler) and payload is not None
        return (1 if kohaerent else 0)

    def step(self, raw_input):
        self.state["tick"] += 1
        payload = raw_input.get("payload")
        bits = {"bit_z_t": None, "bit_t_i": None, "bit_i_ii": None, "bit_ii_commit": None}

        # --- Z -> BIT(z_t) ---
        index, bit_z_t = self._z(raw_input)
        bits["bit_z_t"] = bit_z_t
        if bit_z_t == 0:
            self._drop(bits, "Z")
            return bits, self.state

        # --- T -> BIT(t_i) ---
        bounds_ok, bit_t_i = self._t(index)
        bits["bit_t_i"] = bit_t_i
        if bit_t_i == 0:
            self._drop(bits, "T")
            return bits, self.state

        # --- I -> BIT(i_ii) ---
        handler, bit_i_ii = self._i(index)
        bits["bit_i_ii"] = bit_i_ii
        if bit_i_ii == 0:
            self._drop(bits, "I")
            return bits, self.state

        # --- II -> BIT(ii_commit) ---
        bit_ii_commit = self._ii(handler, payload)
        bits["bit_ii_commit"] = bit_ii_commit
        if bit_ii_commit == 0:
            self._drop(bits, "II")
            return bits, self.state

        # --- COMMIT: alle 4 Bits == 1 ---
        handler(payload)
        self.state["data"] = {"index": index, "payload": payload}
        self.state["status"] = "UPDATED"
        self.state["letzte_station"] = "COMMIT"
        self.state["bits"] = bits
        return bits, self.state

    def _drop(self, bits, station):
        self.state["status"] = "CLEAN"
        self.state["data"] = None
        self.state["letzte_station"] = station
        self.state["bits"] = bits


def test_alle_vier_bits_eins_commit():
    print("[1] Gueltiger Index, Handler vorhanden, Payload vorhanden -> alle 4 Bits=1, COMMIT/UPDATED...")
    aufrufe.clear()
    k = ZTIIKette()
    bits, state = k.step({"index": MSG_KEY_DOWN, "payload": "A"})
    assert bits == {"bit_z_t": 1, "bit_t_i": 1, "bit_i_ii": 1, "bit_ii_commit": 1}, bits
    assert state["status"] == "UPDATED"
    assert state["letzte_station"] == "COMMIT"
    assert aufrufe == [("KEY_DOWN", "A")], f"Handler nicht/falsch aufgerufen: {aufrufe}"
    print(f"    -> OK: {bits}, STATUS=UPDATED, Handler aufgerufen: {aufrufe}")


def test_bit_z_t_null_sofort_drop():
    print("[2] Kein/kein Integer-Index (Z korrupt) -> bit_z_t=0, SOFORTIGER DROP, T laeuft NICHT...")
    aufrufe.clear()
    k = ZTIIKette()
    bits, state = k.step({"index": "nicht-ganzzahl", "payload": "x"})
    assert bits["bit_z_t"] == 0, bits
    assert bits["bit_t_i"] is None, f"T haette NICHT laufen duerfen, bit_t_i={bits['bit_t_i']}"
    assert state["status"] == "CLEAN"
    assert state["letzte_station"] == "Z"
    assert aufrufe == []
    print(f"    -> OK: bit_z_t=0, T/I/II liefen nicht (alle None), STATUS=CLEAN, abgebrochen bei Z")


def test_bit_t_i_null_t_lief_i_nicht():
    print("[3] Index out-of-bounds -> bit_z_t=1 (Z ok), bit_t_i=0, I laeuft NICHT...")
    aufrufe.clear()
    k = ZTIIKette()
    bits, state = k.step({"index": 99, "payload": "x"})
    assert bits["bit_z_t"] == 1, "Z haette PASS sein muessen (99 ist ein gueltiger int)"
    assert bits["bit_t_i"] == 0, bits
    assert bits["bit_i_ii"] is None, f"I haette NICHT laufen duerfen, bit_i_ii={bits['bit_i_ii']}"
    assert state["status"] == "CLEAN"
    assert state["letzte_station"] == "T"
    assert aufrufe == []
    print(f"    -> OK: bit_z_t=1, bit_t_i=0, I/II liefen nicht, STATUS=CLEAN, abgebrochen bei T")


def test_bit_i_ii_null_i_lief_ii_nicht():
    print("[4] Gueltiger Index OHNE registrierten Handler -> bit_t_i=1, bit_i_ii=0, II laeuft NICHT...")
    aufrufe.clear()
    k = ZTIIKette()
    bits, state = k.step({"index": MSG_UNUSED, "payload": "x"})
    assert bits["bit_z_t"] == 1 and bits["bit_t_i"] == 1, "Z und T haetten PASS sein muessen"
    assert bits["bit_i_ii"] == 0, bits
    assert bits["bit_ii_commit"] is None, f"II haette NICHT laufen duerfen, bit_ii_commit={bits['bit_ii_commit']}"
    assert state["status"] == "CLEAN"
    assert state["letzte_station"] == "I"
    assert aufrufe == []
    print(f"    -> OK: bit_z_t=1, bit_t_i=1, bit_i_ii=0, II lief nicht, STATUS=CLEAN, abgebrochen bei I")


def test_bit_ii_commit_null_reset_kein_commit():
    print("[5] Gueltiger Index+Handler, aber Payload=None (Reibungsveto) -> bit_ii_commit=0, RESET/CLEAN, KEIN COMMIT...")
    aufrufe.clear()
    k = ZTIIKette()
    bits, state = k.step({"index": MSG_KEY_DOWN, "payload": None})
    assert bits["bit_z_t"] == 1 and bits["bit_t_i"] == 1 and bits["bit_i_ii"] == 1
    assert bits["bit_ii_commit"] == 0, bits
    assert state["status"] == "CLEAN", "RESET haette STATUS=CLEAN erzwingen muessen"
    assert state["letzte_station"] == "II"
    assert aufrufe == [], "Handler haette bei Veto NICHT aufgerufen werden duerfen"
    print(f"    -> OK: erste 3 Bits=1, bit_ii_commit=0, RESET/CLEAN, Handler NICHT aufgerufen: {aufrufe}")


def test_deterministische_wiederholung():
    print("[6] Fuenf identische vollstaendige Durchlaeufe -> immer alle 4 Bits=1, immer COMMIT...")
    aufrufe.clear()
    k = ZTIIKette()
    for i in range(5):
        bits, state = k.step({"index": MSG_MOUSE_MOVE, "payload": (i, i)})
        assert bits == {"bit_z_t": 1, "bit_t_i": 1, "bit_i_ii": 1, "bit_ii_commit": 1}
        assert state["status"] == "UPDATED"
    assert aufrufe == [("MOUSE_MOVE", (i, i)) for i in range(5)]
    assert k.state["tick"] == 5
    print(f"    -> OK: 5/5 deterministisch alle 4 Bits=1, COMMIT, tick={k.state['tick']}")


def main():
    print("=== ZTI-II KETTEN-TEST: Index-Dispatch (Z->BIT->T->BIT->I->BIT->II->BIT->COMMIT, MyOS main.c/message.h) ===")
    test_alle_vier_bits_eins_commit()
    test_bit_z_t_null_sofort_drop()
    test_bit_t_i_null_t_lief_i_nicht()
    test_bit_i_ii_null_i_lief_ii_nicht()
    test_bit_ii_commit_null_reset_kein_commit()
    test_deterministische_wiederholung()
    print("=== ALLE PRUEFUNGEN BESTANDEN ===")
    return 0


if __name__ == "__main__":
    sys.exit(main())

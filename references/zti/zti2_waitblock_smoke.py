import sys

# --- ZTI-II-Kanon (ZTI.yaml) auf MyOS WaitBlock-Vertrag (minimal_waitblock.py) ---
# Z=Substrat(Input wohlgeformt), T=Kinesis(Kommando gueltig + Transition ausgefuehrt),
# I=Eidos(Ziel erreicht), II=Doppel-Waechter(echte Transition, kein Spurious-Wakeup-Veto),
# COMMIT=Bindung.

class WaitState:
    def __init__(self):
        self.status = "SLEEP"


GUELTIGE_STATUS = {"SLEEP", "WAKE", "RUNNING", "CLEAN"}
GUELTIGE_KOMMANDOS = {"SET", "SIGNAL_ONLY"}


class ZTIIKette:
    def __init__(self):
        self.ws = WaitState()
        self.state = {"data": None, "status": "SLEEP", "tick": 0, "bits": {}, "letzte_station": None}

    def _z(self, raw_input):
        """Substrat: target_status muss ein gueltiger String-Status sein."""
        ts = raw_input.get("target_status")
        ok = isinstance(ts, str) and ts in GUELTIGE_STATUS
        return (1 if ok else 0)

    def _t(self, raw_input):
        """Kinesis: Kommando muss bekannt sein; fuehrt bei SET die reale Transition aus."""
        kommando = raw_input.get("kommando")
        if kommando not in GUELTIGE_KOMMANDOS:
            return 0, False
        if kommando == "SET":
            neuer_status = raw_input.get("new_status")
            if neuer_status not in GUELTIGE_STATUS:
                return 0, False
            self.ws.status = neuer_status
            return 1, True
        return 1, False  # SIGNAL_ONLY: gueltiges Kommando, aber keine Transition

    def _i(self, target_status):
        """Eidos: ist der aktuelle Zustand gleich dem Zielzustand?"""
        return (1 if self.ws.status == target_status else 0)

    def _ii(self, transition_erfolgt):
        """Doppel-Waechter: Reibungsveto gegen Spurious Wakeup - nur ECHTE Transition bindet,
        auch wenn der Zustand zufaellig schon passt."""
        return (1 if transition_erfolgt else 0)

    def step(self, raw_input):
        self.state["tick"] += 1
        target_status = raw_input.get("target_status")
        bits = {"bit_z_t": None, "bit_t_i": None, "bit_i_ii": None, "bit_ii_commit": None}

        bits["bit_z_t"] = self._z(raw_input)
        if bits["bit_z_t"] == 0:
            return self._drop(bits, "Z")

        bit_t_i, transition_erfolgt = self._t(raw_input)
        bits["bit_t_i"] = bit_t_i
        if bits["bit_t_i"] == 0:
            return self._drop(bits, "T")

        bits["bit_i_ii"] = self._i(target_status)
        if bits["bit_i_ii"] == 0:
            return self._drop(bits, "I")

        bits["bit_ii_commit"] = self._ii(transition_erfolgt)
        if bits["bit_ii_commit"] == 0:
            return self._drop(bits, "II")

        self.state["data"] = {"target_status": target_status, "status": self.ws.status}
        self.state["status"] = "UPDATED"
        self.state["letzte_station"] = "COMMIT"
        self.state["bits"] = bits
        return bits, self.state

    def _drop(self, bits, station):
        self.state["status"] = "CLEAN"
        self.state["data"] = None
        self.state["letzte_station"] = station
        self.state["bits"] = bits
        return bits, self.state


def test_alle_vier_bits_eins_commit():
    print("[1] Wohlgeformt, gueltiges SET, Ziel erreicht, echte Transition -> alle 4 Bits=1, COMMIT...")
    k = ZTIIKette()
    bits, state = k.step({"kommando": "SET", "target_status": "WAKE", "new_status": "WAKE"})
    assert bits == {"bit_z_t": 1, "bit_t_i": 1, "bit_i_ii": 1, "bit_ii_commit": 1}, bits
    assert state["status"] == "UPDATED"
    print(f"    -> OK: {bits}")


def test_bit_z_t_null():
    print("[2] target_status ungueltig (Z korrupt) -> bit_z_t=0, sofortiger DROP...")
    k = ZTIIKette()
    bits, state = k.step({"kommando": "SET", "target_status": "UNBEKANNT", "new_status": "WAKE"})
    assert bits["bit_z_t"] == 0 and bits["bit_t_i"] is None
    assert state["status"] == "CLEAN" and state["letzte_station"] == "Z"
    print(f"    -> OK: bit_z_t=0, STATUS=CLEAN")


def test_bit_t_i_null_unbekanntes_kommando():
    print("[3] Unbekanntes Kommando -> Z ok, bit_t_i=0, I laeuft nicht...")
    k = ZTIIKette()
    bits, state = k.step({"kommando": "FORCE", "target_status": "WAKE"})
    assert bits["bit_z_t"] == 1 and bits["bit_t_i"] == 0 and bits["bit_i_ii"] is None
    assert state["status"] == "CLEAN" and state["letzte_station"] == "T"
    print(f"    -> OK: bit_t_i=0, STATUS=CLEAN")


def test_bit_i_ii_null_falsches_ziel():
    print("[4] SET auf anderen Status als target_status -> Z/T ok, bit_i_ii=0, II laeuft nicht...")
    k = ZTIIKette()
    bits, state = k.step({"kommando": "SET", "target_status": "WAKE", "new_status": "RUNNING"})
    assert bits["bit_z_t"] == 1 and bits["bit_t_i"] == 1 and bits["bit_i_ii"] == 0
    assert bits["bit_ii_commit"] is None
    assert state["status"] == "CLEAN" and state["letzte_station"] == "I"
    print(f"    -> OK: bit_i_ii=0, STATUS=CLEAN")


def test_bit_ii_commit_null_spurious_wakeup():
    print("[5] SIGNAL_ONLY (Spurious Wakeup), Zustand zufaellig bereits Ziel -> erste 3 Bits=1, bit_ii_commit=0, RESET...")
    k = ZTIIKette()
    k.ws.status = "WAKE"  # bereits im Zielzustand, aber KEIN SET in diesem Schritt
    bits, state = k.step({"kommando": "SIGNAL_ONLY", "target_status": "WAKE"})
    assert bits["bit_z_t"] == 1 and bits["bit_t_i"] == 1 and bits["bit_i_ii"] == 1
    assert bits["bit_ii_commit"] == 0
    assert state["status"] == "CLEAN" and state["letzte_station"] == "II"
    print(f"    -> OK: bit_ii_commit=0 (Spurious-Wakeup-Veto), RESET/CLEAN, kein COMMIT")


def test_deterministische_wiederholung():
    print("[6] Fuenf unterschiedliche gueltige SETs -> immer alle 4 Bits=1...")
    for i, status in enumerate(["WAKE", "RUNNING", "CLEAN", "SLEEP", "WAKE"]):
        k = ZTIIKette()
        bits, state = k.step({"kommando": "SET", "target_status": status, "new_status": status})
        assert bits == {"bit_z_t": 1, "bit_t_i": 1, "bit_i_ii": 1, "bit_ii_commit": 1}
    print(f"    -> OK: 5/5 deterministisch alle 4 Bits=1")


def main():
    print("=== ZTI-II KETTEN-TEST: WaitBlock (minimal_waitblock.py-Vertrag ueber ZTI.yaml) ===")
    test_alle_vier_bits_eins_commit()
    test_bit_z_t_null()
    test_bit_t_i_null_unbekanntes_kommando()
    test_bit_i_ii_null_falsches_ziel()
    test_bit_ii_commit_null_spurious_wakeup()
    test_deterministische_wiederholung()
    print("=== ALLE PRUEFUNGEN BESTANDEN ===")
    return 0


if __name__ == "__main__":
    sys.exit(main())

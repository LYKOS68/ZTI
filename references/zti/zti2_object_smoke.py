import sys

# --- ZTI-II-Kanon (ZTI.yaml) auf MyOS myobject.c-Vertrag: REGISTER-Operation ---
# Z=Substrat(Input wohlgeformt), T=Kinesis(Registry-Kapazitaet), I=Eidos(Daten-Schema),
# II=Doppel-Waechter(Dedupe-Veto), COMMIT=Bindung. Jedes BIT unabhaengig, DROP bei 0.

class Registry:
    def __init__(self, max_slots=3):
        self._slots = {}
        self._next = 1
        self._max = max_slots

    def register(self, data):
        slot = self._next
        self._next += 1
        self._slots[slot] = data
        return f"OBJ-{slot}-1"


class ZTIIKette:
    def __init__(self, max_slots=3):
        self.registry = Registry(max_slots=max_slots)
        self.state = {"data": None, "status": "SLEEP", "tick": 0, "bits": {}, "letzte_station": None}

    def _z(self, raw_input):
        ok = raw_input.get("kommando") == "REGISTER" and "arg" in raw_input
        return (1 if ok else 0)

    def _t(self):
        """Kinesis: Registry-Kapazitaet - deterministischer Uebergang nur moeglich, wenn Platz frei."""
        ok = len(self.registry._slots) < self.registry._max
        return (1 if ok else 0)

    def _i(self, arg):
        """Eidos: Daten-Schema - arg muss ein nicht-leerer String sein."""
        ok = isinstance(arg, str) and len(arg) > 0
        return (1 if ok else 0)

    def _ii(self, arg):
        """Doppel-Waechter: Dedupe-Veto - dieselben Nutzdaten duerfen nicht doppelt gebunden werden."""
        ok = arg not in self.registry._slots.values()
        return (1 if ok else 0)

    def step(self, raw_input):
        self.state["tick"] += 1
        arg = raw_input.get("arg")
        bits = {"bit_z_t": None, "bit_t_i": None, "bit_i_ii": None, "bit_ii_commit": None}

        bits["bit_z_t"] = self._z(raw_input)
        if bits["bit_z_t"] == 0:
            return self._drop(bits, "Z")

        bits["bit_t_i"] = self._t()
        if bits["bit_t_i"] == 0:
            return self._drop(bits, "T")

        bits["bit_i_ii"] = self._i(arg)
        if bits["bit_i_ii"] == 0:
            return self._drop(bits, "I")

        bits["bit_ii_commit"] = self._ii(arg)
        if bits["bit_ii_commit"] == 0:
            return self._drop(bits, "II")

        handle = self.registry.register(arg)
        self.state["data"] = {"handle": handle, "arg": arg}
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
    print("[1] Wohlgeformt, Platz frei, gueltige Daten, keine Dopplung -> alle 4 Bits=1, COMMIT...")
    k = ZTIIKette()
    bits, state = k.step({"kommando": "REGISTER", "arg": "nutzdaten-A"})
    assert bits == {"bit_z_t": 1, "bit_t_i": 1, "bit_i_ii": 1, "bit_ii_commit": 1}, bits
    assert state["status"] == "UPDATED" and state["data"]["handle"] == "OBJ-1-1"
    print(f"    -> OK: {bits}, Handle={state['data']['handle']}")


def test_bit_z_t_null():
    print("[2] Falsches Kommando (Z korrupt) -> bit_z_t=0, sofortiger DROP...")
    k = ZTIIKette()
    bits, state = k.step({"kommando": "DELETE", "arg": "x"})
    assert bits["bit_z_t"] == 0 and bits["bit_t_i"] is None
    assert state["status"] == "CLEAN" and state["letzte_station"] == "Z"
    print(f"    -> OK: bit_z_t=0, T/I/II liefen nicht, STATUS=CLEAN")


def test_bit_t_i_null_registry_voll():
    print("[3] Registry voll (max_slots=1) -> Z ok, bit_t_i=0, I laeuft nicht...")
    k = ZTIIKette(max_slots=1)
    k.step({"kommando": "REGISTER", "arg": "erster"})
    bits, state = k.step({"kommando": "REGISTER", "arg": "zweiter"})
    assert bits["bit_z_t"] == 1 and bits["bit_t_i"] == 0 and bits["bit_i_ii"] is None
    assert state["status"] == "CLEAN" and state["letzte_station"] == "T"
    print(f"    -> OK: bit_z_t=1, bit_t_i=0, I/II liefen nicht, STATUS=CLEAN")


def test_bit_i_ii_null_ungueltige_daten():
    print("[4] Leerer String als Daten (Schema verletzt) -> Z/T ok, bit_i_ii=0, II laeuft nicht...")
    k = ZTIIKette()
    bits, state = k.step({"kommando": "REGISTER", "arg": ""})
    assert bits["bit_z_t"] == 1 and bits["bit_t_i"] == 1 and bits["bit_i_ii"] == 0
    assert bits["bit_ii_commit"] is None
    assert state["status"] == "CLEAN" and state["letzte_station"] == "I"
    print(f"    -> OK: bit_i_ii=0 (leerer String), II lief nicht, STATUS=CLEAN")


def test_bit_ii_commit_null_dopplung():
    print("[5] Identische Daten bereits registriert (Dedupe-Veto) -> erste 3 Bits=1, bit_ii_commit=0, RESET...")
    k = ZTIIKette()
    k.step({"kommando": "REGISTER", "arg": "dupliziert"})
    bits, state = k.step({"kommando": "REGISTER", "arg": "dupliziert"})
    assert bits["bit_z_t"] == 1 and bits["bit_t_i"] == 1 and bits["bit_i_ii"] == 1
    assert bits["bit_ii_commit"] == 0
    assert state["status"] == "CLEAN" and state["letzte_station"] == "II"
    print(f"    -> OK: bit_ii_commit=0 (Dedupe-Veto), RESET/CLEAN, kein COMMIT")


def test_deterministische_wiederholung():
    print("[6] Fuenf unterschiedliche gueltige REGISTER -> immer alle 4 Bits=1...")
    k = ZTIIKette(max_slots=10)
    for i in range(5):
        bits, state = k.step({"kommando": "REGISTER", "arg": f"d{i}"})
        assert bits == {"bit_z_t": 1, "bit_t_i": 1, "bit_i_ii": 1, "bit_ii_commit": 1}
    assert k.state["tick"] == 5
    print(f"    -> OK: 5/5 deterministisch alle 4 Bits=1, tick={k.state['tick']}")


def main():
    print("=== ZTI-II KETTEN-TEST: Object/REGISTER (MyOS myobject.c ueber ZTI.yaml) ===")
    test_alle_vier_bits_eins_commit()
    test_bit_z_t_null()
    test_bit_t_i_null_registry_voll()
    test_bit_i_ii_null_ungueltige_daten()
    test_bit_ii_commit_null_dopplung()
    test_deterministische_wiederholung()
    print("=== ALLE PRUEFUNGEN BESTANDEN ===")
    return 0


if __name__ == "__main__":
    sys.exit(main())

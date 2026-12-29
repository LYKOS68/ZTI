import sys

# --- ZTI-II-Kanon (ZTI.yaml) auf MyOS myqueue.c-Vertrag: POST-Operation ---
# Z=Substrat(Input wohlgeformt), T=Kinesis(Kapazitaet), I=Eidos(Daten-Schema),
# II=Doppel-Waechter(Dedupe-Veto), COMMIT=Bindung.

class LaneQueue:
    def __init__(self, maxsize=2):
        self._messages = []
        self._maxsize = maxsize


class ZTIIKette:
    def __init__(self, maxsize=2):
        self.queue = LaneQueue(maxsize=maxsize)
        self.state = {"data": None, "status": "SLEEP", "tick": 0, "bits": {}, "letzte_station": None}

    def _z(self, raw_input):
        ok = isinstance(raw_input.get("lane"), int)
        return (1 if ok else 0)

    def _t(self):
        """Kinesis: Kapazitaet - deterministischer Uebergang nur moeglich, wenn Platz frei."""
        return (1 if len(self.queue._messages) < self.queue._maxsize else 0)

    def _i(self, data):
        """Eidos: Daten-Schema - data darf nicht None sein."""
        return (1 if data is not None else 0)

    def _ii(self, data, lane):
        """Doppel-Waechter: Dedupe-Veto - (lane, data) darf nicht bereits in der Queue liegen."""
        ok = not any(m["lane"] == lane and m["data"] == data for m in self.queue._messages)
        return (1 if ok else 0)

    def step(self, raw_input):
        self.state["tick"] += 1
        lane = raw_input.get("lane")
        data = raw_input.get("data")
        bits = {"bit_z_t": None, "bit_t_i": None, "bit_i_ii": None, "bit_ii_commit": None}

        bits["bit_z_t"] = self._z(raw_input)
        if bits["bit_z_t"] == 0:
            return self._drop(bits, "Z")

        bits["bit_t_i"] = self._t()
        if bits["bit_t_i"] == 0:
            return self._drop(bits, "T")

        bits["bit_i_ii"] = self._i(data)
        if bits["bit_i_ii"] == 0:
            return self._drop(bits, "I")

        bits["bit_ii_commit"] = self._ii(data, lane)
        if bits["bit_ii_commit"] == 0:
            return self._drop(bits, "II")

        self.queue._messages.append({"lane": lane, "data": data})
        self.state["data"] = {"lane": lane, "data": data}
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
    print("[1] Wohlgeformt, Platz frei, Daten vorhanden, keine Dopplung -> alle 4 Bits=1, COMMIT...")
    k = ZTIIKette()
    bits, state = k.step({"lane": 1, "data": "A"})
    assert bits == {"bit_z_t": 1, "bit_t_i": 1, "bit_i_ii": 1, "bit_ii_commit": 1}, bits
    assert state["status"] == "UPDATED"
    print(f"    -> OK: {bits}")


def test_bit_z_t_null():
    print("[2] Lane ist kein Integer (Z korrupt) -> bit_z_t=0, sofortiger DROP...")
    k = ZTIIKette()
    bits, state = k.step({"lane": "eins", "data": "x"})
    assert bits["bit_z_t"] == 0 and bits["bit_t_i"] is None
    assert state["status"] == "CLEAN" and state["letzte_station"] == "Z"
    print(f"    -> OK: bit_z_t=0, STATUS=CLEAN")


def test_bit_t_i_null_queue_voll():
    print("[3] Queue voll (maxsize=1) -> Z ok, bit_t_i=0, I laeuft nicht...")
    k = ZTIIKette(maxsize=1)
    k.step({"lane": 1, "data": "erster"})
    bits, state = k.step({"lane": 1, "data": "zweiter"})
    assert bits["bit_z_t"] == 1 and bits["bit_t_i"] == 0 and bits["bit_i_ii"] is None
    assert state["status"] == "CLEAN" and state["letzte_station"] == "T"
    print(f"    -> OK: bit_t_i=0, I/II liefen nicht, STATUS=CLEAN")


def test_bit_i_ii_null_keine_daten():
    print("[4] data=None (Schema verletzt) -> Z/T ok, bit_i_ii=0, II laeuft nicht...")
    k = ZTIIKette()
    bits, state = k.step({"lane": 1, "data": None})
    assert bits["bit_z_t"] == 1 and bits["bit_t_i"] == 1 and bits["bit_i_ii"] == 0
    assert bits["bit_ii_commit"] is None
    assert state["status"] == "CLEAN" and state["letzte_station"] == "I"
    print(f"    -> OK: bit_i_ii=0, STATUS=CLEAN")


def test_bit_ii_commit_null_dopplung():
    print("[5] (lane, data) bereits vorhanden (Dedupe-Veto) -> erste 3 Bits=1, bit_ii_commit=0, RESET...")
    k = ZTIIKette(maxsize=5)
    k.step({"lane": 3, "data": "dupliziert"})
    bits, state = k.step({"lane": 3, "data": "dupliziert"})
    assert bits["bit_z_t"] == 1 and bits["bit_t_i"] == 1 and bits["bit_i_ii"] == 1
    assert bits["bit_ii_commit"] == 0
    assert state["status"] == "CLEAN" and state["letzte_station"] == "II"
    print(f"    -> OK: bit_ii_commit=0 (Dedupe), RESET/CLEAN")


def test_deterministische_wiederholung():
    print("[6] Fuenf unterschiedliche gueltige POSTs -> immer alle 4 Bits=1...")
    k = ZTIIKette(maxsize=10)
    for i in range(5):
        bits, state = k.step({"lane": i, "data": f"d{i}"})
        assert bits == {"bit_z_t": 1, "bit_t_i": 1, "bit_i_ii": 1, "bit_ii_commit": 1}
    assert k.state["tick"] == 5
    print(f"    -> OK: 5/5 deterministisch alle 4 Bits=1, tick={k.state['tick']}")


def main():
    print("=== ZTI-II KETTEN-TEST: Queue/POST (MyOS myqueue.c ueber ZTI.yaml) ===")
    test_alle_vier_bits_eins_commit()
    test_bit_z_t_null()
    test_bit_t_i_null_queue_voll()
    test_bit_i_ii_null_keine_daten()
    test_bit_ii_commit_null_dopplung()
    test_deterministische_wiederholung()
    print("=== ALLE PRUEFUNGEN BESTANDEN ===")
    return 0


if __name__ == "__main__":
    sys.exit(main())

import sys

# --- ZTI-II-Kanon (ZTI.yaml) auf MyOS ipc.c::find_proc_unlocked-Vertrag ---
# Z=Substrat(Input wohlgeformt), T=Kinesis(Bucket nicht leer), I=Eidos(Kette enthaelt ID),
# II=Doppel-Waechter(valid-Flag des gefundenen Objekts), COMMIT=Bindung.

class IPCHashLookup:
    def __init__(self, bucket_count=8):
        self._buckets = [[] for _ in range(bucket_count)]
        self._bucket_count = bucket_count

    def _hash_bucket(self, target_id):
        return target_id % self._bucket_count

    def register(self, target_id, obj, valid=True):
        self._buckets[self._hash_bucket(target_id)].append((target_id, obj, valid))


class ZTIIKette:
    def __init__(self, bucket_count=8):
        self.table = IPCHashLookup(bucket_count=bucket_count)
        self.state = {"data": None, "status": "SLEEP", "tick": 0, "bits": {}, "letzte_station": None}

    def _z(self, raw_input):
        ok = isinstance(raw_input.get("target_id"), int)
        return (1 if ok else 0)

    def _t(self, target_id):
        """Kinesis: Bucket nicht leer - deterministischer Fast-Path-Uebergang, keine Kette ohne Eintraege."""
        bucket = self.table._buckets[self.table._hash_bucket(target_id)]
        return (1 if len(bucket) > 0 else 0)

    def _i(self, target_id):
        """Eidos: Kette durchlaufen - existiert ein Eintrag mit exakt dieser ID?"""
        bucket = self.table._buckets[self.table._hash_bucket(target_id)]
        for tid, obj, valid in bucket:
            if tid == target_id:
                return (obj, valid), 1
        return None, 0

    def _ii(self, valid):
        """Doppel-Waechter: valid-Flag - Objekt gefunden, aber evtl. bereits invalidiert (proc->valid)."""
        return (1 if valid else 0)

    def step(self, raw_input):
        self.state["tick"] += 1
        target_id = raw_input.get("target_id")
        bits = {"bit_z_t": None, "bit_t_i": None, "bit_i_ii": None, "bit_ii_commit": None}

        bits["bit_z_t"] = self._z(raw_input)
        if bits["bit_z_t"] == 0:
            return self._drop(bits, "Z")

        bits["bit_t_i"] = self._t(target_id)
        if bits["bit_t_i"] == 0:
            return self._drop(bits, "T")

        gefunden, bits["bit_i_ii"] = self._i(target_id)
        if bits["bit_i_ii"] == 0:
            return self._drop(bits, "I")
        obj, valid = gefunden

        bits["bit_ii_commit"] = self._ii(valid)
        if bits["bit_ii_commit"] == 0:
            return self._drop(bits, "II")

        self.state["data"] = {"target_id": target_id, "objekt": obj}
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
    print("[1] Wohlgeformt, Bucket nicht leer, ID gefunden, valid=True -> alle 4 Bits=1, COMMIT...")
    k = ZTIIKette()
    k.table.register(42, {"name": "ALPHA-PROC"}, valid=True)
    bits, state = k.step({"target_id": 42})
    assert bits == {"bit_z_t": 1, "bit_t_i": 1, "bit_i_ii": 1, "bit_ii_commit": 1}, bits
    assert state["status"] == "UPDATED" and state["data"]["objekt"]["name"] == "ALPHA-PROC"
    print(f"    -> OK: {bits}, Objekt={state['data']['objekt']}")


def test_bit_z_t_null():
    print("[2] target_id kein Integer (Z korrupt) -> bit_z_t=0, sofortiger DROP...")
    k = ZTIIKette()
    bits, state = k.step({"target_id": "42"})
    assert bits["bit_z_t"] == 0 and bits["bit_t_i"] is None
    assert state["status"] == "CLEAN" and state["letzte_station"] == "Z"
    print(f"    -> OK: bit_z_t=0, STATUS=CLEAN")


def test_bit_t_i_null_bucket_leer():
    print("[3] Bucket komplett leer (kein einziger Eintrag) -> Z ok, bit_t_i=0, I laeuft nicht...")
    k = ZTIIKette()
    bits, state = k.step({"target_id": 5})  # nichts registriert
    assert bits["bit_z_t"] == 1 and bits["bit_t_i"] == 0 and bits["bit_i_ii"] is None
    assert state["status"] == "CLEAN" and state["letzte_station"] == "T"
    print(f"    -> OK: bit_t_i=0 (Bucket leer), STATUS=CLEAN")


def test_bit_i_ii_null_id_nicht_in_kette():
    print("[4] Bucket nicht leer, aber ID nicht in der Kette (Kollision, falsche ID) -> bit_i_ii=0, II laeuft nicht...")
    k = ZTIIKette(bucket_count=4)
    assert k.table._hash_bucket(5) == k.table._hash_bucket(9)
    k.table.register(5, {"id": 5})
    bits, state = k.step({"target_id": 9})  # gleicher Bucket, aber ID 9 nie registriert
    assert bits["bit_z_t"] == 1 and bits["bit_t_i"] == 1 and bits["bit_i_ii"] == 0
    assert bits["bit_ii_commit"] is None
    assert state["status"] == "CLEAN" and state["letzte_station"] == "I"
    print(f"    -> OK: bit_i_ii=0 (ID nicht in Kette trotz Kollision), STATUS=CLEAN")


def test_bit_ii_commit_null_invalid_veto():
    print("[5] ID gefunden, aber valid=False (Objekt invalidiert) -> erste 3 Bits=1, bit_ii_commit=0, RESET...")
    k = ZTIIKette()
    k.table.register(7, {"name": "veraltet"}, valid=False)
    bits, state = k.step({"target_id": 7})
    assert bits["bit_z_t"] == 1 and bits["bit_t_i"] == 1 and bits["bit_i_ii"] == 1
    assert bits["bit_ii_commit"] == 0
    assert state["status"] == "CLEAN" and state["letzte_station"] == "II"
    print(f"    -> OK: bit_ii_commit=0 (valid=False), RESET/CLEAN, keine Bindung")


def test_deterministische_wiederholung():
    print("[6] Fuenf identische Lookups derselben gueltigen ID -> immer alle 4 Bits=1...")
    k = ZTIIKette()
    k.table.register(3, {"name": "stabil"}, valid=True)
    for _ in range(5):
        bits, state = k.step({"target_id": 3})
        assert bits == {"bit_z_t": 1, "bit_t_i": 1, "bit_i_ii": 1, "bit_ii_commit": 1}
    assert k.state["tick"] == 5
    print(f"    -> OK: 5/5 deterministisch alle 4 Bits=1, tick={k.state['tick']}")


def main():
    print("=== ZTI-II KETTEN-TEST: IPC-Hash-Lookup (MyOS ipc.c::find_proc_unlocked ueber ZTI.yaml) ===")
    test_alle_vier_bits_eins_commit()
    test_bit_z_t_null()
    test_bit_t_i_null_bucket_leer()
    test_bit_i_ii_null_id_nicht_in_kette()
    test_bit_ii_commit_null_invalid_veto()
    test_deterministische_wiederholung()
    print("=== ALLE PRUEFUNGEN BESTANDEN ===")
    return 0


if __name__ == "__main__":
    sys.exit(main())

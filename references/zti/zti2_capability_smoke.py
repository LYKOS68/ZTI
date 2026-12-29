import sys
import os
import tempfile
import shutil

# --- ZTI-II-Kanon (ZTI.yaml) auf MyOS capability.c-Vertrag: READ-Operation ---
# Z=Substrat(Input wohlgeformt), T=Kinesis(Flag-Check), I=Eidos(Pfadgrenze),
# II=Doppel-Waechter(Traversal-Veto), COMMIT=echter Dateizugriff.

CAP_FS_READ = 1
CAP_FS_WRITE = 2


class CapabilityToken:
    def __init__(self, name, flags, allowed_paths):
        self.name = name
        self.flags = flags
        self.allowed_paths = allowed_paths


class ZTIIKette:
    def __init__(self, cap_token: CapabilityToken):
        self.cap = cap_token
        self.state = {"data": None, "status": "SLEEP", "tick": 0, "bits": {}, "letzte_station": None}

    def _z(self, raw_input):
        ok = raw_input.get("op") == "READ" and isinstance(raw_input.get("path"), str)
        return (1 if ok else 0)

    def _t(self):
        """Kinesis: Flag-Check - deterministischer Uebergang nur moeglich, wenn Capability-Flag gesetzt."""
        return (1 if (self.cap.flags & CAP_FS_READ) else 0)

    def _i(self, path):
        """Eidos: Pfadgrenze - Praefix-Match mit Wortgrenze gegen allowed_paths (1:1 capability.c)."""
        for allowed in self.cap.allowed_paths:
            if not allowed:
                continue
            if path.startswith(allowed) and (len(path) == len(allowed) or path[len(allowed)] in ("/", os.sep)):
                return 1
        return 0

    def _ii(self, path):
        """Doppel-Waechter: Traversal-Veto - Pfad darf keine '..'-Segmente enthalten (Reibung ueber die reine Grenzpruefung hinaus)."""
        segmente = path.replace("\\", "/").split("/")
        ok = ".." not in segmente
        return (1 if ok else 0)

    def step(self, raw_input):
        self.state["tick"] += 1
        path = raw_input.get("path")
        bits = {"bit_z_t": None, "bit_t_i": None, "bit_i_ii": None, "bit_ii_commit": None}

        bits["bit_z_t"] = self._z(raw_input)
        if bits["bit_z_t"] == 0:
            return self._drop(bits, "Z")

        bits["bit_t_i"] = self._t()
        if bits["bit_t_i"] == 0:
            return self._drop(bits, "T")

        bits["bit_i_ii"] = self._i(path)
        if bits["bit_i_ii"] == 0:
            return self._drop(bits, "I")

        bits["bit_ii_commit"] = self._ii(path)
        if bits["bit_ii_commit"] == 0:
            return self._drop(bits, "II")

        with open(path, "r", encoding="utf-8") as f:
            inhalt = f.read()
        self.state["data"] = {"path": path, "inhalt": inhalt}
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


def setup_sandbox():
    root = tempfile.mkdtemp(prefix="zti2_cap_")
    erlaubt_dir = os.path.join(root, "erlaubt")
    os.makedirs(erlaubt_dir)
    return root, erlaubt_dir


def test_alle_vier_bits_eins_commit():
    print("[1] Wohlgeformt, Flag gesetzt, Pfad erlaubt, kein Traversal -> alle 4 Bits=1, echter Read...")
    root, erlaubt_dir = setup_sandbox()
    try:
        pfad = os.path.join(erlaubt_dir, "daten.txt")
        with open(pfad, "w", encoding="utf-8") as f:
            f.write("echte nutzdaten")
        cap = CapabilityToken("w1", CAP_FS_READ, [erlaubt_dir])
        k = ZTIIKette(cap)
        bits, state = k.step({"op": "READ", "path": pfad})
        assert bits == {"bit_z_t": 1, "bit_t_i": 1, "bit_i_ii": 1, "bit_ii_commit": 1}, bits
        assert state["status"] == "UPDATED" and state["data"]["inhalt"] == "echte nutzdaten"
        print(f"    -> OK: {bits}, real gelesen: '{state['data']['inhalt']}'")
    finally:
        shutil.rmtree(root)


def test_bit_z_t_null():
    print("[2] op != READ (Z korrupt) -> bit_z_t=0, sofortiger DROP...")
    root, erlaubt_dir = setup_sandbox()
    try:
        cap = CapabilityToken("w1", CAP_FS_READ, [erlaubt_dir])
        k = ZTIIKette(cap)
        bits, state = k.step({"op": "DELETE", "path": os.path.join(erlaubt_dir, "x.txt")})
        assert bits["bit_z_t"] == 0 and bits["bit_t_i"] is None
        assert state["status"] == "CLEAN" and state["letzte_station"] == "Z"
        print(f"    -> OK: bit_z_t=0, STATUS=CLEAN")
    finally:
        shutil.rmtree(root)


def test_bit_t_i_null_kein_flag():
    print("[3] Token ohne CAP_FS_READ-Flag -> Z ok, bit_t_i=0, I laeuft nicht...")
    root, erlaubt_dir = setup_sandbox()
    try:
        pfad = os.path.join(erlaubt_dir, "x.txt")
        with open(pfad, "w", encoding="utf-8") as f:
            f.write("x")
        cap = CapabilityToken("w1", CAP_FS_WRITE, [erlaubt_dir])  # kein READ-Flag
        k = ZTIIKette(cap)
        bits, state = k.step({"op": "READ", "path": pfad})
        assert bits["bit_z_t"] == 1 and bits["bit_t_i"] == 0 and bits["bit_i_ii"] is None
        assert state["status"] == "CLEAN" and state["letzte_station"] == "T"
        print(f"    -> OK: bit_t_i=0 (kein Flag), STATUS=CLEAN")
    finally:
        shutil.rmtree(root)


def test_bit_i_ii_null_pfad_ausserhalb():
    print("[4] Pfad ausserhalb der Grenze -> Z/T ok, bit_i_ii=0, II laeuft nicht...")
    root, erlaubt_dir = setup_sandbox()
    try:
        cap = CapabilityToken("w1", CAP_FS_READ, [erlaubt_dir])
        k = ZTIIKette(cap)
        bits, state = k.step({"op": "READ", "path": os.path.join(root, "ausserhalb.txt")})
        assert bits["bit_z_t"] == 1 and bits["bit_t_i"] == 1 and bits["bit_i_ii"] == 0
        assert bits["bit_ii_commit"] is None
        assert state["status"] == "CLEAN" and state["letzte_station"] == "I"
        print(f"    -> OK: bit_i_ii=0 (Pfadgrenze), STATUS=CLEAN")
    finally:
        shutil.rmtree(root)


def test_bit_ii_commit_null_traversal_veto():
    print("[5] Pfad innerhalb der Grenze, aber mit '..'-Traversal -> erste 3 Bits=1, bit_ii_commit=0, RESET...")
    root, erlaubt_dir = setup_sandbox()
    try:
        boesartig = os.path.join(erlaubt_dir, "..", "erlaubt", "x.txt")
        cap = CapabilityToken("w1", CAP_FS_READ, [erlaubt_dir])
        k = ZTIIKette(cap)
        bits, state = k.step({"op": "READ", "path": boesartig})
        assert bits["bit_z_t"] == 1 and bits["bit_t_i"] == 1 and bits["bit_i_ii"] == 1
        assert bits["bit_ii_commit"] == 0
        assert state["status"] == "CLEAN" and state["letzte_station"] == "II"
        print(f"    -> OK: bit_ii_commit=0 (Traversal-Veto), RESET/CLEAN, kein Zugriff")
    finally:
        shutil.rmtree(root)


def test_deterministische_wiederholung():
    print("[6] Fuenf identische erlaubte READs -> immer alle 4 Bits=1...")
    root, erlaubt_dir = setup_sandbox()
    try:
        pfad = os.path.join(erlaubt_dir, "stabil.txt")
        with open(pfad, "w", encoding="utf-8") as f:
            f.write("stabil")
        cap = CapabilityToken("w1", CAP_FS_READ, [erlaubt_dir])
        k = ZTIIKette(cap)
        for _ in range(5):
            bits, state = k.step({"op": "READ", "path": pfad})
            assert bits == {"bit_z_t": 1, "bit_t_i": 1, "bit_i_ii": 1, "bit_ii_commit": 1}
        assert k.state["tick"] == 5
        print(f"    -> OK: 5/5 deterministisch alle 4 Bits=1, tick={k.state['tick']}")
    finally:
        shutil.rmtree(root)


def main():
    print("=== ZTI-II KETTEN-TEST: Capability/READ (MyOS capability.c ueber ZTI.yaml, real FS) ===")
    test_alle_vier_bits_eins_commit()
    test_bit_z_t_null()
    test_bit_t_i_null_kein_flag()
    test_bit_i_ii_null_pfad_ausserhalb()
    test_bit_ii_commit_null_traversal_veto()
    test_deterministische_wiederholung()
    print("=== ALLE PRUEFUNGEN BESTANDEN ===")
    return 0


if __name__ == "__main__":
    sys.exit(main())

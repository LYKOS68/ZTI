class InvalidHandleError(Exception):
    pass

class ObjectManager:
    def __init__(self):
        # The internal slots array (using a dictionary with integer keys as the slot array)
        self._slots = {}
        # We need a generation array to track generations for each slot, even if empty
        self._generations = {}
        self._next_slot = 1

    def _decode_handle(self, handle: str) -> tuple[int, int]:
        """Zerlegt das opake Handle in Slot und Generation."""
        try:
            parts = handle.split('-')
            if len(parts) != 3 or parts[0] != "OBJ":
                raise ValueError()
            slot = int(parts[1])
            generation = int(parts[2])
            return slot, generation
        except ValueError:
            raise InvalidHandleError(f"Malformed handle: {handle}")

    def _verify_handle_locked(self, slot: int, generation: int) -> None:
        """Prueft, ob der Slot belegt ist und die Generation exakt uebereinstimmt."""
        if slot not in self._slots:
            raise InvalidHandleError(f"Handle refers to an empty or destroyed slot: {slot}")
        
        expected_generation = self._generations.get(slot, 0)
        if expected_generation != generation:
            raise InvalidHandleError(
                f"Stale handle! Generation mismatch (Expected: {expected_generation}, Got: {generation})"
            )

    def register(self, data: any) -> str:
        """Zustand registrieren -> opakes Ticket erzeugen."""
        slot = self._next_slot
        self._next_slot += 1
        
        # Generation initialisieren oder inkrementieren (falls Slot recycled wuerde)
        if slot not in self._generations:
            self._generations[slot] = 1
        else:
            self._generations[slot] += 1
            
        generation = self._generations[slot]
        
        # Zustand einkapseln (inklusive Metadaten wie ref_count)
        self._slots[slot] = {
            "data": data,
            "ref_count": 1
        }
        
        return f"OBJ-{slot}-{generation}"

    def read(self, handle: str) -> any:
        """Ticket bei jedem Zugriff pruefen -> gueltigen Zustand zurueckgeben."""
        slot, generation = self._decode_handle(handle)
        self._verify_handle_locked(slot, generation)
        
        return self._slots[slot]["data"]

    def write(self, handle: str, data: any) -> None:
        """Ticket bei jedem Zugriff pruefen -> gueltigen Zustand referenzieren und ueberschreiben."""
        slot, generation = self._decode_handle(handle)
        self._verify_handle_locked(slot, generation)
        
        self._slots[slot]["data"] = data

    def add_ref(self, handle: str) -> None:
        """Referenz halten (ref_count ++)."""
        slot, generation = self._decode_handle(handle)
        self._verify_handle_locked(slot, generation)
        
        self._slots[slot]["ref_count"] += 1

    def deref(self, handle: str) -> None:
        """Referenz freigeben -> bei Null Zustand vollstaendig zerstoeren -> altes Ticket ablehnen."""
        slot, generation = self._decode_handle(handle)
        self._verify_handle_locked(slot, generation)
        
        self._slots[slot]["ref_count"] -= 1
        
        if self._slots[slot]["ref_count"] == 0:
            # Bei null Zustand vollstaendig zerstoeren
            # Die Generation bleibt in _generations erhalten, damit alte Handles sicher fehlschlagen!
            del self._slots[slot]

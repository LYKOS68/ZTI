# LOCK_ORDER — ZTI-Zugriffsordnung

Die Ordnung beschreibt keine Betriebssystem-Threads. Sie bindet die logische Reihenfolge
von Zustand, Transformation, Information und Syncpunkt. Ein späterer Baustein darf keinen
früheren Zustand stillschweigend voraussetzen.

## Reihenfolge

```text
Z0: Zustand erfassen
  ↓
T:  genau eine Transformation ausführen
  ↓
I:  Ergebnis und Herkunft sichtbar machen
  ↓
S:  Gate/Invariante prüfen
  ↓
Δ:  nur bei Freigabe schreiben oder validiert zurücksetzen
  ↓
Z1: Endzustand zurücklesen
```

## Bindende Regeln

1. Kein Schreiben ohne erfassten Z0.
2. Kein Modellaufruf ohne explizit gebauten Kontext.
3. Kein Write-back ohne S-Gate.
4. Kein Erfolg ohne Readback oder messbaren Z1.
5. Ein beschädigter Zustand ist nicht „kein Zustand“.
6. Ein S-Gate entscheidet; Integration und Interferenz sind Wirkungen innerhalb von S.
7. Pro Schritt wird nur eine fachliche Änderung eingeführt.

## Direkte Belege im Quellstand

Pfade in diesem Abschnitt sind relativ zu `historical_backup/` (dort liegt der Quellstand).

| Regel | Beleg |
|---|---|
| Z0/Z1 messen | `src/05_zti-runner/zti_runner.py:capture_zustand` |
| atomar schreiben und zurücklesen | `src/02_pipeline-tools/pipeline.py:schreibe_atomar` |
| begrenzten Kontext bauen | `src/03_kern-engine/engine.py:holen`, `bauen` |
| Gate vor Write-back | `src/03_kern-engine/engine.py:rueckschreibung` |
| validierte Rückkopplung | `src/04_chrono-loop/loop.py:CharlieGuard` |

## Smoke-Prüfung

Der portable Prüfpfad ist:

```text
python3 historical_backup/src/smoke.py
```

Hardwaretests bleiben ausdrücklich außerhalb dieses Smoke-Pfads.

## Versiegelter Stand (2026-09-19)

Abweichungserkennung: neu berechnen, mit diesen Werten vergleichen:
`python3 historical_backup/experimente/entry.py regel-check`. Die Pfade unten sind relativ zu `historical_backup/`.

```text
8011a451  src/02_pipeline-tools/pipeline.py
3e6f333e  src/02_pipeline-tools/plan.py      (lies_text per Import, keine Dublette)
7aea80d0  src/03_kern-engine/engine.py
a01019c0  src/04_chrono-loop/loop.py
488d111e  src/05_zti-runner/zti_runner.py
091e9f10  experimente/h-sync/root_kernel.py  (Root-Kernel P1-P3, exit 0)
d17b6cd7  src/03_kern-engine/model_controller.py  (Slice 1, exit 0)
8fa0e828  src/03_kern-engine/test_model_controller.py  (Slice 1, exit 0)
```

Präfixe (gekürzt, je erste 8 Hex-Zeichen von sha256 über die Datei).
Geltung: prüfbarer Code; HW-gated Nachweise (Board) und Sätze/Übungen
(Lemma, jinvariant) sind per Definition ausgenommen.

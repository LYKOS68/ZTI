# ZTI – Entwurf (Draft, append-only)

> Regel: Dieses Dokument wird nur erweitert (append-only), jeweils nachdem wir einen Punkt gemeinsam geklärt haben.

---

## Sitzung 2026-12-05 – Ausgangslage & Plan

### 1. Ausgangspunkt & Idee hinter ZTI
- ZTI ist Romans persönliches Konzept: ein Grundmuster, das sich in verschiedensten Bereichen und Abläufen wiederfinden lässt.
- Über die Jahre ist daraus viel Code entstanden; da Weiterentwicklung und Verbreitung sonst eigenes Budget erfordern würden, wird ZTI bewusst als **Open-Source-Projekt** bereitgestellt.

### 2. Geplantes Vorgehen (Planung vor Umsetzung)
- Zuerst Planungsphase abschließen, bevor neuer Code entsteht.
- Danach zunächst eine einzige, saubere `main.go` bauen und sie so weit ausbauen, bis weitere Codedateien wirklich notwendig werden.

### 3. Veröffentlichung, Skool & Zielgruppen-Strategie
- Veröffentlichung über Beiträge in **Skool**-Gruppen mit Verweis auf das fertige öffentliche Git-Repository.
- Vor dem Code-Ausbau pro Zielgruppe konkrete **Anwendungsfälle** sammeln und vorbereiten, und die `main` danach gezielt so bauen, dass sie alle diese Fälle abdeckt.
- Weitere Überlegung (noch in Prüfung): dieselben Funktionen nacheinander in **3 Programmiersprachen** als gleichwertige `main`-Dateien bereitzustellen – inklusive eines **kurzen Prompts**, mit dem Nutzer ihrer eigenen KI/ihrem Agenten zeigen können, wie sie passende Mechaniken und Funktionen einfach in ihre eigenen Projekte übernehmen.

### 4. Noch offen für die weitere Besprechung
- Welche konkreten Skool-Gruppen / Zielgruppen und welche ersten Anwendungsfälle nehmen wir als Erstes auf?
- Welche 3 Programmiersprachen sollen es ggf. werden (Go + 2 weitere)?
- Welche Open-Source-Lizenz soll später ins Repo (z. B. MIT oder Apache-2.0)?

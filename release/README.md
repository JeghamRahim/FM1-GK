# Groove Keystone firmware for the M-VAVE FM-1

Built from this branch (`gk-sd`).

| File | What it is |
|---|---|
| `GK-16LANES.fwsc` | The normal build. Drum kits come from the sample bank the GK app sends (SEND KIT SAMPLES: two kits of 16 sounds). |
| `GK-Workbench.html` | M-VAVE's Workbench page with the GK firmware inside: open it in Chrome to play, edit projects and update the FM-1 over USB. |
| `GK-16LANES-SD.fwsc` | The same with the m-card's microSD: kits, bass sample sets and songs come from the card. It ignores the bank the GK app sends; with no kit on the card the drums are synthesized and cost much more CPU. |

Flash with M-Flasher, e.g. `M-Flasher firmware --restart GK-16LANES.fwsc`. The sample bank and the songs on the unit
stay in place.

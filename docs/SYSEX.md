# Groove Keystone — pattern transfer over MIDI SysEx (format v1)

This is how the Groove Keystone (GK) app sends patterns to a Groove Keystone firmware on the M-VAVE FM-1 (and to another copy of the app).
It works over USB MIDI and over Bluetooth LE MIDI.
The stock FM-1 firmware does not implement it.

## Message frame

```
F0  7D  44 41  01  <cmd> <body …>  <ck>  F7
│   │   │      │    └────────────┘  │
│   │   │      │      checked part  └ checksum = (sum of cmd + body bytes) & 0x7F
│   │   │      └ format version (1)
│   │   └ app ID "DA" (kept from the app's old name, Drums Assistant)
│   └ manufacturer ID 0x7D = non-commercial / development use
└ SysEx start                                     F7 = SysEx end
```

Every byte between `F0` and `F7` is 7-bit (0x00–0x7F).
Multi-byte numbers are big-endian, 7 bits per byte (`hi<<7 | lo`).

## Shared values

| Field | Values |
|---|---|
| scene | 0 = SCENE 1, 1 = SCENE 2 |
| slot | 0 INTRO 1 · 1 INTRO 2 · 2 VAR 1 · 3 VAR 2 · 4 VAR 3 · 5 VAR 4 · 6 FILL 1 · 7 FILL 2 · 8 FILL 3 · 9 FILL 4 · 10 OUTRO 1 · 11 OUTRO 2 |
| grid | 0 = 1/16 (16 steps/bar) · 1 = 1/16T (24 steps/bar) · 2 = 1/8T (12 steps/bar) |
| bars | 1–4 → pattern length = bars × steps/bar (max 96 steps) |
| drum lane | the standard kit's 8 lanes: 0 kick (GM 36) · 1 snare (38) · 2 closed hat (42) · 3 open hat (46) · 4 floor tom (43) · 5 high tom (50) · 6 crash (49) · 7 ride (51). GK firmware from before the standard kit had 16 lanes (kick snare chh ohh clap ltom htom crash kick2 snare2 rim phh mtom ride shaker cowbell); its songs are converted by role, the other sounds dropped |

## cmd 0x01 — PATTERN DUMP (app → device, or device → app)

```
01  scene  slot  grid  bars
    nH_hi nH_lo                       number of drum hits (14-bit)
    nH × [ lane  step  v2 v1 v0 ]     drum hit, 5 bytes each
    nB_hi nB_lo                       number of bass notes (14-bit)
    nB × [ step  note  flags  len  vel ]  bass note, 5 bytes each
```

### Drum hit value

`v = v2<<14 | v1<<7 | v0`. It is the same bit layout the sequencer uses internally:

| bits | meaning |
|---|---|
| 0 | on (always 1 in a dump) |
| 1 | accent |
| 2 | FX throw (send this hit fully to an FX slot) |
| 3–4 | FX slot for the throw (0–3) |
| 5–11 | gate length in steps (0 = natural length of the sound) |
| 12–18 | velocity 1–127 (0 = legacy: accent ? 127 : 92) |

### Bass note fields

| field | meaning |
|---|---|
| step | 0 … length−1 |
| note | MIDI note number |
| flags | bit0 accent, bit1 slide into the next note |
| len | length in steps, 1–127 (clamped to the pattern end) |
| vel | velocity 1–127 (0 = legacy: accent ? 127 : 95) |

One note per step (the bass is monophonic).
The receiver replaces the whole slot: steps not in the dump are empty.

**Size:** 16 bytes of overhead + 5 bytes per drum hit and per bass note. A busy 1-bar groove is about 200 bytes; 4 bars are about 300–600 bytes.

## cmd 0x02 — PATTERN REQUEST

`02 scene slot`
The receiver answers with a PATTERN DUMP of that slot (the GK firmware answers with PART messages, see cmd 04).

## cmd 0x03 — ACK

`03 scene slot status`
The receiver of a dump sends this back after handling it.

| status | meaning |
|---|---|
| 0 | stored |
| 1 | checksum error |
| 2 | bad data (header out of range or length mismatch) |
| 4 | no room: the FM-1's song would not fit its Flash image (GK firmware; the slot is kept) |

## cmd 0x04 — PATTERN PART (multi-part dump)

`04 scene slot part total data…`

A dump whose whole message would be longer than 1000 bytes is sent as several PART messages instead of one cmd 01.

- `data` is a piece of the cmd-01 body **after** the command byte (it starts with `scene slot res bars …`).
  The app uses pieces of at most 100 bytes.
- `part` counts from 0; `total` is the number of parts (1–127).
- Each PART is a complete message with its own checksum.
- The receiver joins the pieces in order. After the last one it handles the result exactly like a cmd-01 dump and sends one ACK.
- A part out of order, for a different slot, or too large for the buffer cancels the transfer: ACK status 2.
- A dump of more than 127 parts is not possible; 4 bars of a dense groove are about 2700 bytes (27 parts).

The GK firmware **always** answers a PATTERN REQUEST with PART messages (at most 112 bytes each), because its MIDI output queue takes at most 128 bytes per message.

## cmd 0x05 — SOUND (app → GK firmware)

`05 bass kit [reverb delay drive] [drumRev drumDly bassRev bassDly] [chorus chorusMix]`

- `bass`: index in the web app's BASS_PRESETS list (0–29: 0–7 the disco file's, 8–15 the guitars, 16–23 GM, 24–29 plucked), or 127 to keep the FM-1's sound (the app sends 127 for a user ★ bass).
- `kit`: the kit's fixed number (`wire` in the web app's KITS list): 0 STANDARD · 8 808 ENGINE · 9 909 ENGINE, or 127 to keep. The numbers of removed kits (1 ROCK, 2 EDM, 3 DISCO, 4 TECHNO, 5 FUNK, 6 LO-FI, 7 USER KIT) play as STANDARD; the firmware reports the kit it plays.
- `reverb`, `delay`, `drive` (optional): indices in the web app's REVERB, DELAY and DIST preset lists, or 127 to keep (the app sends 127 for an FX that is off or was edited). The FM-1 has no chorus.
- `drumRev drumDly bassRev bassDly` (optional): reverb and delay sends, 0–15. For the drums the app sends its loudest lane send.
- `chorus` (optional): 0 = chorus off, 1… = the web app's CHORUS preset + 1, 127 = keep (edited chorus).
- `chorusMix` (optional): 0–100, the chorus return × the loudest chorus send, or 127 = keep. The FM-1 has one chorus on its master bus, so this mix stands in for the per-track sends.
- The app sends it before the patterns each time it sends a slot or a scene.
- The firmware answers `03 127 127 status` (0 set, 2 out of range).

The GK firmware sends the same message back when asked with cmd 0A.

The FM-1 rebuilds these sounds on its own engines (see `firmware/GK-FIRMWARE.md`), so they are close to the web app, not identical.

## cmd 0x0B — FULL SETTINGS (app → GK firmware)

`0B kit bass countHi countLo value…`

Every sound setting of the song, so the FM-1 sounds like the web app, not only like its presets.

- `kit`: the kit's `wire` number (as in cmd 05). `bass`: BASS_PRESETS index, or 127 for a user ★ bass. Both are labels; the sound comes from the values.
- `count` (14 bits): how many values follow. Each `value` is a 21-bit signed integer in 3 bytes, high first (`v = b0<<14 | b1<<7 | b2`, minus 2²¹ if bit 20 is set): the setting × its scale.
- The values come in one fixed order, kept the same in `gke_fields()` (`app/gke.c`) and `gkFields()` (`groove-keystone.html`). Today there are 266:

| # | values | (scale) |
|---|---|---|
| 4 | bpm (100), swing (10⁴), master (10⁴), bass gate (10⁴) | |
| 2 × 31 | drum track, then bass track: level, pan (10⁴); 5 EQ bands (low shelf, 2 peaks, high shelf, high cut): freq (10), gain (1000), Q (1000), 24 dB slope (0/1, high cut only); compressor: on, threshold dB (1000), ratio (1000), attack s, release s (10⁵); LFO: shape (sine tri saw square), dest (CUTOFF PITCH VOLUME PAN), rate Hz, depth (10⁴) | |
| 4 | bass sends: reverb, delay, chorus, dist (10⁴) | |
| 8 × 16 (or 16 × 16) | each lane: sound (index in the kit's list), level, pan, 4 sends (10⁴); envelope attack, decay, tone (10⁴), pitch st (1000); compressor (as above) | |
| 32 | bass synth: engine (0 the old MODEL D, played as disco; 1 acid, 2 fm, 3 gtr, 4 disco; DISCO uses l1 saw, l2 pulse, pw1 its width, sub, msus FM level, ratio, index, mdec FM decay, cut, res, env, fdec, envmod punch semitones, decay punch time, glide, drive), osc1/osc2/sub/acid waves (sine tri saw square pulse noise), osc1 oct, osc2 oct, osc2 semi, sub oct; l1, l2, det (1000), sub, noise, cut (10), res, env (10), fdec, glide, drive, pw1, pw2, pwmRate, pwmDepth, envmod (10), decay, accent, ratio, index, mdec, msus, tone (10); others 10⁴ | |
| 4 | bass envelope a, d, s, r (10⁵) | |
| 4 × 8 | reverb, delay, chorus, dist: on, IR (hall plate room gate; reverb only), preset (255 = edited), p0 p1 p2 (10⁴), predelay s (10⁵), tone Hz (10) | |

- Each value is clamped to the web app's knob range. A shorter list leaves the rest unchanged; extra values are ignored, so either side can grow the list at the end.
- The firmware applies the values, saves them with the song and answers `03 127 123 status` (0 set, 2 bad length or kit).
- The app sends it right after cmd 05, before the patterns.

## cmd 0x0E — FULL SETTINGS PART (older app → GK firmware, 16 old lanes)

`0E part total data…`: a cmd-0B body (without the command byte) cut in parts of at most 100 data bytes, `part` from 0. The firmware joins them and applies them as cmd 0B once part `total − 1` arrives; one ACK `03 127 123 status` at the end, status 2 if a part comes out of order. Apps from before the standard kit used it for 16 lanes (394 values); the firmware converts those by role. Today's settings (266 values, 8 lanes) fit one 0B message.

## cmd 0x0C / 0x0D — FULL SETTINGS REQUEST / PART

`0C` asks the GK firmware for its settings (the 8 lanes, 266 values; `0C 16` gets the same). It answers with parts `0D part total data…` (at most 100 data bytes each, `part` from 0). Joined in order, `data` is a cmd-0B body without the command byte. Older GK firmware does not answer.

## Song slots (GK firmware)

The GK firmware keeps 8 whole songs in Flash besides the working song: both scenes, every sound setting (cmd 0B) and a name.

| cmd | body | direction | answer |
|---|---|---|---|
| 0x06 NAME | up to 15 ASCII characters | app → FM-1 | `03 127 124 0`. Names the working song (stored in upper case). |
| 0x07 SONG SAVE | `slot` (0–7) | app → FM-1 | `03 127 126 status`. Saves the working song to that slot. |
| 0x08 SONG LOAD | `slot` (0–7) | app → FM-1 | `03 127 125 status`. Loads that slot into the working song; an empty slot starts a new, empty song. |
| 0x09 SONG LIST | (none) | app → FM-1 | Nine messages `09 slot used name…` for slots 0–7, then `09 127 current name…` for the working song (`current` = the slot it was last loaded from or saved to, 127 = none). |
| 0x0A SOUND REQUEST | (none) | app → FM-1 | A cmd-05 SOUND message with the FM-1's current choices (127 where it has none). |

Song status values: 0 done · 2 bad slot or unreadable slot · 3 the FM-1 is playing (stop first) · 4 Flash error (for example a sample bank that fills GK's space).

**Send a song** (web app SEND … TO SLOT n): `06 name`, then cmd 05, cmd 0B and the 12 patterns of each scene (as SEND SCENE does), then `07 n`.
**Get a song** (GET SLOT n): `08 n`, `09`, `0A`, `0C`, then a PATTERN REQUEST (cmd 02) for each of the 24 slots.

## Transport notes

- **USB MIDI:** send the whole message at once.
  The app sends one pattern every 25 ms when it sends a scene (12 messages).
- **BLE MIDI:** the message is split over packets of at most 20 bytes, as the BLE-MIDI spec describes:
  - The first packet is `header, timestamp, F0, data…`.
  - Continuation packets are `header, data…`.
  - The last packet ends with `timestamp, F7`.
  - The receiver collects the 7-bit bytes until `F7`, skipping any byte with the top bit set (those are timestamps).
- **Browsers:** Web MIDI only allows SysEx once the user grants permission (Chrome asks on the first send, or when RECEIVE is switched on).

## Firmware checklist (device side)

1. Collect SysEx bytes from USB MIDI and BLE MIDI into a buffer of at least 1 KB.
2. On `F7`, check the header `7D 44 41 01` and the checksum.
3. For cmd 01:
   - check that scene, slot, grid and bars are in range and that the byte count matches nH and nB;
   - write the pattern to that slot in RAM;
   - mark the song dirty, so it is saved to flash;
   - reply `03 scene slot 00`.
4. For cmd 04, join the parts in order, then handle the result as in step 3.
5. For cmd 02, reply with a dump of that slot (in parts when it is longer than the output limit).
6. Show `RECEIVED SC1 VAR 1` on the screen for about one second.

## GK firmware (fm1_open fork) — what it does with a dump

The firmware in `firmware/fm1_open` (branch `gk`) implements this protocol; see `firmware/GK-FIRMWARE.md`.

- It accepts SysEx frames of up to 1024 bytes. Longer patterns must use cmd 04 (the app does this on its own).
- It plays 1/16 (1–4 bars), 1/16T (1–2 bars) and 1/8T (1, 2 or 4 bars) natively, and a cmd 02 dump reports the grid. Other triplet lengths are accepted and moved to the nearest sixteenth (the screen shows `TRIPLETS MOVED TO 1/16`).
- Drums get one velocity per step: the highest velocity of the hits on that step, or 127 when one of them is accented.
- Slide is played as a legato tie into the next note.

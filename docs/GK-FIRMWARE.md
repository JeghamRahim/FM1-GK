# Groove Keystone firmware for the M-VAVE FM-1

This is a fork of M-VAVE's open firmware ([m-vave/fm1_open](https://github.com/m-vave/fm1_open), tag V14), on the
branch `gk-sd`. Only the board support comes from M-VAVE (buttons, knobs, keys, screen, MIDI, Flash and audio output,
through the binary SDK): the audio engine (`app/gke.c`), the sequencer and every page are GK's own, built from the
Groove Keystone web app. The FM-1's original instruments, the DX7 voice library, the 8 tracks and the official pages
are not used. Patterns and settings come from the web app over USB or BLE MIDI (see `SYSEX.md`) and are kept in Flash.

> **Status (December 2026):** GK runs on the FM-1 and is played daily on one. It builds with the JieLi toolchain (on a
> Mac through Wine) and passes every SDK check (RAM, heap, BLE, USB, the 1 MiB layout). A busy song (8 drum lanes,
> bass, reverb) peaks at about 78% of the audio block with no overruns (**Measure the CPU** below). The SD build
> (`-Sd`) reads kits, bass samples and songs from the m-card's microSD. Back up before flashing.

## Files

| File | What it is |
|---|---|
| `app/gke.c`, `app/gke.h` | The audio engine: drum voices (samples, 808 / 909 synthesis), the bass voices, the track strips (EQ, compressor, LFO, filter), the FX and the limiter, the sequencer clock |
| `app/gke_presets.inc` | The web app's kits and 40 bass presets (`node tools/gke_presets.mjs` regenerates it) |
| `app/gk.c`, `app/gk.h` | Songs and patterns, the pads' rules, the song image in Flash, SysEx from and to the web app, the pages' values and knobs |
| `app/screen.c` | Every GK page and the LEDs; boots into the pads page |
| `app/transfer.c` | GK SysEx frames (`F0 7D 44 41 …`) go to GK first |
| `app/board/` | The board layer: audio out, panel, LCD, the boot-loop guard, the microSD card and the bass sample sets (`bass_sd.c`) |
| `tests/gk`, `tests/sd`, `tests/bass` | Host tests (`sh tests/gk/run.sh` …): songs and conversions, the card, the web app's SysEx, the engine's sound against a reference |
| `tools/Build-Mac.ps1`, `tools/gkprof/` | The Mac build through Wine; the CPU profiler |

## Using GK on the device

The FM-1 starts on the GK pads page. **HOME** steps through the pads, the bass keyboard, the drum page, the MIXER and
DRUM GROUP + BASS; **hold HOME for 0.8 s** on any page to come back to the pads.

White keys 01–16 are the pads, in rows of four, as in the web app:

| Keys | Pads |
|---|---|
| 01 02 03 04 | INTRO 1, INTRO 2, OUTRO 1, OUTRO 2 |
| 05 06 07 08 | VAR 1–4 |
| 09 10 11 12 | FILL 1–4 |
| 13 14 15 16 | MUTE BASS, MUTE DRUMS, SCENE 1, SCENE 2 |

- **Stopped:** a pad starts that slot (a VAR pad also becomes the active variation). **PLAY** starts the active variation, or stops.
- **Playing:** pads are queued and change at the end of the pattern. An intro goes on to VAR 1, a fill returns to the active variation, and an outro ends with a stop. A scene pad switches scene at the end of the pattern.
- **Knobs:** SELECT = tempo, ALGORITHM = drum kit, PRESETS = bass preset, K1 = drum level, K2 = bass level, K3 = the selected track's sound (drum kit or bass preset), K4 = swing. OCT does nothing on the pads page.
- **Header:** under the slot name, `DR 01 STANDARD` and `BS 16 USER BASS`: each preset's number and name. The selected track (the one K3 changes) has an amber `DR` / `BS` label. Turning ALGORITHM selects the drums, turning PRESETS the bass.
- **Pad colours:** each kind of pad has a coloured outline, and fills with that colour while it plays: INTRO pink, OUTRO violet, VAR green, FILL orange, MUTE yellow (filled while muted), SCENE blue (filled for the current scene).

### Sounds

The web app's kits and 40 bass presets play on GK's own engine, built from the web app's audio code:

| Web app | On the FM-1 |
|---|---|
| STANDARD (sampled) | The sample bank the web app sends (SEND KIT SAMPLES, below), or a kit on the microSD card (SD build) |
| 808 ENGINE, 909 ENGINE | Synthesized live, as in the web app |
| DISCO presets | The disco bass of fm1_disco_bass.c. The bass list is 22 DISCO presets: the file's 8 (80S BOOGIE SLAP … FRENCH HOUSE SUB), the 8 General MIDI basses (GM ACOUSTIC … GM SYNTH 2) and 6 plucked electric-bass styles (MOTOWN THUMB … ROCK PICK). The MODEL D, ACID and FM presets are gone: a song that used one gets the nearest of the 8, and USER sounds of those engines are deleted. The guitar presets stay only as the SD card basses' base sounds |
| Bass guitars (GTR) | A plucked-string model per preset (the recorded guitar samples don't fit), or the bass sample sets on the card (SD build) |
| Removed kits ROCK, EDM, DISCO, TECHNO, FUNK, LO-FI, USER KIT | Gone from the web app and the FM-1. An older song that used one loads with STANDARD |

ALGORITHM steps through STANDARD, 808 ENGINE, 909 ENGINE and the user kits. Sending a slot or scene from the web app also sends its kit and bass preset. The choice is saved with the song (by the web app's kit number, so older saves still load).

### Sampled kits

One kit of 8 sounds in the standard layout: kick, snare, closed hat, open hat, floor tom, high tom, crash, ride (GM notes 36, 38, 42, 46, 43, 50, 49, 51). The drum page's 16 keys are the layout mirrored for both hands, bottom row first: 1-4 kick, closed hat, closed hat, kick; 5-8 snare, open hat, open hat, snare; 9-12 floor tom, high tom, high tom, floor tom; 13-16 crash, ride, ride, crash.

Only the kick and snare have a lane compressor (besides the drum bus and the bass). Only the kick, snare, the two toms and the bass send to the reverb; its return is mono, the same on both sides, at the end of the chain. Only the bass goes through the chorus.

On the web app's MIDI page, **SEND KIT SAMPLES** sends the STANDARD kit's 8 sounds to the FM-1 sample bank (or the kit you built with the KIT BUILDER). It needs GK firmware with the standard kit.

- It needs USB MIDI (BLE is too slow) and SysEx permission.
- The sounds are converted to 32 kHz mono and encoded with M-VAVE's SEA5 codec (ported from fm1_open, bit-exact).
- The kit has the 208 KB GK leaves for samples to itself: each sound is kept up to kick 0.9 s, snare 0.9 s, closed hat 0.45 s, open hat 1.6 s, floor tom 1.3 s, high tom 1.1 s, crash 3.2 s, ride 2.4 s, fading out at its end; if they don't fit, all lengths shrink together until they do.
- The bank is version 2 (a 1024-byte header with 32 entries, one group of 8). A bank from older GK firmware (16 pads, or 4 kits of 8) is read by role until you resend.
- Card kits (GK/DRUMS/*.GKK, from the KIT BUILDER or tools/kits/gkkit.c) are 8 pads too; 16-pad ones are read by role.
- Old songs, sequences and presets are converted by role: kick, snare, hats, toms, crash and ride keep their hits and settings; clap, second kick and snare, rim, pedal hat, mid tom, shaker and cowbell are dropped.
- The open hat is cut by the closed hat. The bank replaces any samples loaded with the M-VAVE workbench.

### SEQ page (step grid)

Press **SEQ** on the GK page to see and edit a slot as a grid. It opens on the slot that is playing. Press SEQ again to switch between the drum grid and the bass piano roll; press HOME to go back to the pads. The Workbench page's **Step sequencer** button opens this page too.

- **Drums:** all 8 lanes are rows (KK SN CH OH CP LT HT CR), one bar of steps across. Each lane has its own colour, for its name and its steps: KK red, SN orange, CH yellow, OH lime, CP cyan, LT blue, HT violet, CR magenta. Soft hits (under 70) are dimmer, accents (110 or more) have a white top edge. The chosen lane has an amber bar beside its name.
- **Bass:** turn ALGORITHM past CR, or turn PRESETS, to get a piano roll: one octave of rows with note names, and notes drawn as bars as long as they last.
- The title shows the slot, the grid and which bar is shown. The green mark under the grid is the playhead. The cyan line shows which steps the keys edit.

| Control | Does |
|---|---|
| White keys 01–16 | Toggle the steps under the cyan line: a hit on the chosen lane, or a note at the chosen pitch. Key LEDs show the steps that are on. |
| OCT − / OCT + | Move the keys to the previous / next steps. The keys cover 16 steps at 1/16 and 12 steps on the other grids. |
| SELECT (knob) | The scene: SC1 / SC2, same slot |
| ALGORITHM | Drum lane, then BASS |
| PRESETS | Bass pitch (C1–C5) |
| K1 | Velocity for new steps, and of the last step you pressed |
| K2 | Grid: 1/16, 1/16T, 1/8T, ALLTRIPLETS (see **Triplets**) |
| K3 | Bars: 1–4 |
| K4 | The slot, in the pads' order: INTRO 1, INTRO 2, OUTRO 1, OUTRO 2, VAR 1–4, FILL 1–4 (ENV / LFO also step through all 24) |

**PLAY** on the SEQ page starts the scene and slot you are editing; PLAY again stops. **On the SEQ page the slot loops:** an intro, fill or outro repeats like a variation (no going on to VAR 1, back to the variation, or stopping). Leave with HOME and the normal rules apply again from the end of the pattern. While stopped, the header shows that scene and slot, so it changes as you turn SELECT and K4; while playing it shows what is playing. **While playing**, choosing another scene or slot (SELECT, K4, ENV / LFO) queues it: it starts at the end of the pattern (the header shows NEXT …) and then loops. Only the last choice is kept; choosing the slot that is playing cancels it.

**Copy and paste (also between songs).** Outside cursor mode, **tap EDIT** to copy the slot you are editing (the whole slot: drums, bass, bars and grid; `COPIED SC1 VAR 1`). Tap again within 3 s to copy only the **drums** (`COPIED SC1 VAR 1 DRUMS`), a third time for only the **bass**, a fourth for the whole slot again. Choose another scene / slot, or load another song on the SONG page, then **hold EDIT for 0.6 s** to paste over the slot shown (`PASTED INTO SC2 FILL 1`). The copy stays until the FM-1 is switched off, so you can paste it into several slots or songs. A whole slot replaces everything in that slot. Drums or bass alone replace only that part and keep the slot's other part, bars and grid: a shorter copy repeats to fill the slot (a 1-bar drum part fills all 4 bars), a longer one is cut at the slot's end; a paste that would not fit in the song's memory is refused (`SONG MEMORY FULL`). Only the notes are copied: the pasted slot plays with the destination song's kit, bass and FX.

Edits play at once and are saved like any other change.

**Cursor mode.** Press **SEL** to put a cursor (an amber frame) on the grid. The first time, it starts on the first note: the earliest step, and the top row if several notes start there (the top-left cell if the pattern is empty). After that it comes back where you left it, also after leaving the SEQ page (until the FM-1 is switched off). Press SEL again to leave.

| Control | In cursor mode |
|---|---|
| K1 | Move the cursor left / right (the view follows across bars) |
| K2 | Move the cursor down (clockwise) / up: drum lanes, or bass pitch |
| EDIT | Add a hit or note under the cursor, or delete the one there (on a note's tail too) |
| K3 | Bass note shorter / longer (drum hits have no length); new notes then take that length |
| K4 | Nudge the note one step left / right; the cursor follows. It won't move onto another note or past the pattern's ends. |

New notes use the velocity set in normal mode (K1) and the bass length set last with K3 in cursor mode (2 steps at first). The bass plays one note per step, so adding a note where another note starts replaces it. White keys, OCT, SELECT, ALGORITHM and PRESETS work as in normal mode.

### Triplets

A pattern can mix straight and triplet notes. The grid (K2) only decides which steps the keys and the cursor edit; changing it moves no notes.

| Grid | Steps per bar | Does |
|---|---|---|
| 1/16 | 16 | Edit on sixteenths |
| 1/16T | 24 | Edit on sixteenth triplets |
| 1/8T | 12 | Edit on eighth triplets |
| ALLTRIPLETS | 24 | The old way: the whole pattern plays as 1/16T. Every straight 16th that is not on a triplet (the 2nd and 4th sixteenth of each beat) plays on the next 1/16T. Edit on 1/16T. |

So to add triplets to a straight groove, turn K2 to 1/16T, add the notes, and turn back to 1/16 if you like: the straight notes stay where they were. Notes that are not on the current grid show as thin **green** marks where they play (bass notes as green bars, as long as they last). To edit them, turn K2 to their grid.

ALLTRIPLETS changes nothing stored: turn K2 back to another grid and the straight notes play straight again. On ALLTRIPLETS a step holds both the triplet and the 16th that plays there, so pressing it removes both.

Every grid plays 1–4 bars. The engine plays the notes at the song tempo (48 ticks per bar). Swing delays the straight offbeat 16ths only, so triplet notes are never swung, and an ALLTRIPLETS pattern has no swing.

### Song slots

Besides the working song (always saved), the FM-1 keeps **8 song slots**, like the web app's song library. Each holds a whole song: both scenes, kit and bass, all FX, the master bus and a name.

Press **SAVE** on the GK page to open the SONG page:

- **PRESETS** chooses a slot (1–8); the slot the working song came from is highlighted.
- **SAVE** saves the working song to the chosen slot. Replacing a different song asks first: press SAVE again within 3 s.
- **EDIT**, then **EDIT** again, loads the chosen slot. Loading an empty slot starts a new, empty song that keeps the current sounds and FX.
- **Song name:** K1–K4 edit the working song's name (up to 16 letters) right on the page: **K1** moves the cursor (an amber mark under the letter), **K2** changes that letter (space, A–Z, 0–9, `-`), **K3** deletes it, **K4** inserts a space there. The name changes at once and is saved with the working song; SAVE puts it in a slot with the song.
- Saving and loading need the FM-1 stopped. **HOME** or **FX** leaves the page.

In the web app, the MIDI page has **FM-1 SONG SLOTS**: REFRESH reads the FM-1's list, **SEND … TO SLOT n** copies the web app's current song (name, both scenes, sounds, FX) into a slot, and **GET SLOT n FROM FM-1** replaces the web app's current song with that slot (save it in SONGS afterwards to keep it). The mix levels and tempo stay the web app's.

### User presets (USER 1–8)

Besides the factory sounds, the FM-1 keeps **8 user drum kits** and **8 user bass sounds** in their own 4 KiB of flash. They come after the factory lists: ALGORITHM, the kit list (home page 3) and K3 step on from 909 ENGINE to `U1`…`U8`; PRESETS, the bass list (home page 4) and K3 step on from the last bass preset to the user ones. Empty slots are skipped. The header shows a user sound as `U3 NAME`.

- **Saving:** on the kit list or bass list, press **SAVE**. The save view opens on the current user slot (or the first empty one) with the current sound's name. **K3** chooses the slot, **K1** moves the cursor, **K2** changes the letter, **K4** deletes it. **SAVE** stores it (`SAVED AS USER 2`); replacing a used slot asks first (press SAVE again within 3 s). **HOME** cancels.
- A user kit holds its base kit and all 8 lanes (sound, level, pan, FX sends, envelope, pitch, tone, compressor). A user bass holds its base preset, the whole synth, its envelope and gate. Track EQ, compressor, LFO and FX stay with the song.
- Factory presets never change, so songs and the web app always find them by number. To keep an edited sound, save it as a USER slot.
- A song remembers that it used a user sound: loading it chooses that slot again, with the song's own copy of the settings. If the slot was emptied or replaced, the song still plays its own copy.
- Saving needs the FM-1 stopped (`STOP FIRST, THEN SAVE`) and a sample bank of 208 KB at most (`NO SAVE: SAMPLE BANK TOO BIG`).

### FX pages

The effect pages come in two blocks. **FX** holds the effects: REVERB, REVERB 2, CHORUS, DIST. **SEL** (outside the SEQ
page, where it is the cursor) holds the tracks' EQs and compressors: DRUM EQ LOW, DRUM EQ HIGH, DRUM HI CUT, DRUM COMP,
BASS EQ LOW, BASS EQ HIGH, BASS HI CUT, BASS COMP. The sends are not on these pages: the drum lanes' reverb and drive
sends are on the MIXER, the bass's chorus and drive sends on DRUM GROUP + BASS (and the bass's reverb and drive sends
also on REVERB's and DIST's K4).

- Press FX or SEL on the pads page to open its block at its first page; press the same button again (or HOME) to go back
  to the pads; the other button switches to the other block.
- Inside a block, **turn SELECT** to move through its pages, one per detent, stopping at its first and last page (OCT
  +/− also step them); **turn ALGORITHM** to jump to the next / previous effect's first page. On these pages SELECT moves
  the page instead of setting the tempo.
- The pages fill the screen in red-on-charcoal (no song / scene header): a title band with the page name in large type
  (the same size on every page, the ENV, LFO and list pages included; a TOM FLOOR lane shows as TOM FL), then the page's
  four knobs in an outlined panel, each with an arc to its value, its name in its own colour (K1 blue, K2 cyan, K3 green,
  K4 teal; grey when unused) and its value large in white. **Each effect has its own colour** for the title band, the
  line under it and the box edges: REVERB violet, CHORUS green, DIST red-orange, the EQ pages yellow, the COMP pages pink.
  On the pages with no picture (CHORUS, DIST) the box is compact and the next page's box shows below it in grey, so the
  pages slide like a list.
- The FX **RETURN** works like a mixer's return fader, in dB: 0.5 dB steps from 0 dB down to −24 dB, 1 dB steps down to
  −60 dB, then −INF; a new song starts every return at −12 dB. Turning it switches the effect on.

| Page | K1 | K2 | K3 | K4 |
|---|---|---|---|---|
| REVERB | DECAY 0.4–6 s | PRE-DELAY OFF–100 ms | TYPE (HALL, PLATE, ROOM, GATE) | RETURN |
| REVERB 2 | BASS (low decay ×0.5–×2) | TREBLE | MOD 0–100 % | DIFFUSION 0–100 % |
| CHORUS | RATE | DEPTH | RETURN | — |
| DIST | DRIVE | TONE | RETURN | BASS SEND |
| EQ LOW (drums / bass) | LOW FREQ | LOW | LM FREQ | LO MID |
| EQ HIGH | HM FREQ | HI MID | HI FREQ | HIGH |
| HI CUT | the high cut | its slope (12 or 24 dB) | — | — |
| COMP | INPUT | RATIO (OFF, 4:1, 8:1, 12:1, 20:1, ALL) | ATTACK 100 µs–2 ms | RELEASE 50 ms–1.1 s |

- **The reverb pages** look like a studio rack reverb: a red LED readout (the decay time, the type and the pre-delay), a
  decay graph (the pre-delay dotted, then the MID decay, with a slight waver when modulation is on, and the LOW and HIGH
  decays in their own colours; GATE is flat and then stops), and four round dials. MOD makes the delay lines inside the
  reverb drift slowly, each at its own rate, which smooths metallic ringing and gives a lush, chorused tail; DIFFUSION
  sets how quickly the echoes blur into a dense wash. Each type brings its own character when chosen: HALL moving,
  dense, with long lows (MOD 50 %, DIFFUSION 70 %, BASS ×1.3); PLATE very dense and bright (30 %, 90 %, ×1.0); ROOM drier
  and tighter, with early reflections (20 %, 45 %, ×0.8); GATE still (0 %, 80 %, ×1.0). The presets (PRESETS knob) set
  decay, pre-delay and type as in the web app; turning a knob makes the preset CUSTOM. Only the kick, snare, the two
  toms and the bass send to the reverb; its return is mono. The web app's reverb has no modulation, diffusion or bass
  setting, so the FM-1's sounds smoother and wider.
- **Chorus** is the bass's only (two delay taps swept in opposite directions, left and right).
- **The COMP page** is drawn like a FET compressor: a gain-reduction meter with a needle on a cream face (0 dB on the
  right, 20 dB on the left, red from 10 dB; `GR -4.5dB` beside the preset name), and four round dials. K1 INPUT is how
  hard the signal is driven in (INPUT 27dB is a threshold of −27 dB). **All the GK compressors are FET style** (the drum
  and bass tracks and the kick and snare lanes; the master limiter stays clean): the web app's curve (soft knee, peak
  detection, automatic make-up gain), then a FET stage that adds grit as it pulls down. **ALL** is every ratio at once:
  20:1 with a hard knee, a faster attack and much more grit. The presets are GLUE (4:1), PUNCH (8:1), SMASH (ALL), LIMIT
  (20:1). On DRUM COMP, OCT + / − pick the drum track's compressor or the kick's or snare's (COMP KICK, COMP SNARE).
- **The EQ pages** go band by band, frequency then gain, and draw the EQ's frequency response (20 Hz–20 kHz, ±15 dB,
  computed from the filters the engine runs) with a dot for each band in its knob's colour and a tick for the high cut.
  A gain dial lights from the top (0 dB) to the right for a boost and to the left for a cut.
- **The master:** after the tracks and FX a clean limiter (GLOBAL > MASTER: on / off and its ceiling) keeps the mix from
  clipping. There is no master EQ or compressor.
- Turning a knob makes the page show CUSTOM. All FX settings are saved with the song. Sending from the web app also sends
  its FX presets and send levels.
- **Keys on the other pages:** the white keys play the pads only on the pads page. On every other GK page (except SEQ, where they edit steps) the keys play the sound the page is about: the **bass** on the EDIT pages, ENV with the bass chosen, LFO, BASS SENDS / EQ / COMP, the kit and bass preset lists with K4 on BASS, TRACKS with BASS chosen and the BASS ARP page (all 27 keys, chromatic from C2, moved by OCT on TRACKS and the lists, mono: the last key held plays, and letting it go goes back to a key still held; with the arpeggiator on, the held keys are its notes); the **drums** everywhere else (white keys 1–8 the 8 lanes, 9–16 the same lanes accented). The key LEDs show the pads only on the pads page.
- The header reads `GK SC 1 / VAR 1`: the scene (blinking to a queued scene) and the playing slot, amber while playing, with the tempo on the right. Below it, large, the drum kit (DR) and the bass preset (BS), on the HOME pages only (pads, TRACKS, the kit and bass lists); a queued slot shows as `NEXT …` in the bass line's place. The other pages (FX, SEQ, SONG, ENV, LFO, EDIT, GLOBAL, ARP) leave those lines out: under the top line they show only a thin progress bar (amber while playing), with `NEXT …` before it when a slot is queued, and the page itself moves up into the freed space; its hint lines stay at the bottom. On the pages with four knob tiles (GLOBAL, ARP; the REVERB, EQ and COMP pages have round dials instead) the tiles take the extra room: taller, with the values in large type (a value too long for it stays medium); a knob the page doesn't use shows an empty tile.
- Patterns are saved to Flash 1.5 s after a change, while stopped. The header shows `SAVING`, or `NO SAV` if the sample bank uses GK's space.

**Sending patterns:** in the web app, open the MIDI page, choose the FM-1 as output and press SEND (one slot or the whole scene). The FM-1 shows `RECEIVED SC1 VAR 1`. Switch RECEIVE on and use REQUEST to copy a slot back.

### GLOBAL pages (GLO)

Press **GLO** on the GK page to step through the 6 GLOBAL pages (MASTER, MIDI IN, MIDI OUT, SYNC, BLUETOOTH, CPU) and then back to the pads; OCT +/- steps them, HOME goes to the pads. They are device settings: MASTER level and swing belong to the song, everything else stays the same when you load a song slot. The GK settings are saved with the working song (1.5 s after a change, while stopped); Bluetooth, the clock and MIDI Thru are the FM-1's own settings and are saved by it.

| Page | K1 | K2 | K3 | K4 |
|---|---|---|---|---|
| 1 MASTER | Master level (song) | Swing (song) | Limiter ON/OFF | Limiter ceiling −12…0 dB (−8) |
| 2 MIDI IN | Drum channel (10) or OFF | Bass channel (1) or OFF | Drum notes: GM or lanes on C1…G1 (36–43) | Velocity: ON or FIXED (100) |
| 3 MIDI OUT | Drum channel (10) | Bass channel (1) | Notes out: OFF / DRUMS / BASS / BOTH | MIDI Thru: OFF or from DIN / USB / BT |
| 4 SYNC | Clock INT / EXT | Clock from AUTO / USB / BT / DIN (sets EXT) | Clock out ON/OFF (with Start/Stop) | Start/Stop in (internal clock) |
| 5 BLUETOOTH | Bluetooth ON/OFF | BT audio ON/OFF | BLE MIDI role: DEVICE or HOST | HOST: the found device |
| 6 CPU | LOAD now (shown) | PEAK since the reset (shown) | GLITCHES since the reset (shown) | Turn: RESET the peak and glitches |

- **MIDI in:** drum notes on the drum channel play the lanes (GM: 36 BD, 38 SD, 42 CH, 46 OH, 39 CLAP, 41 TOM, 48 HI TOM, 49 CRASH), notes on the bass channel play the bass (mono, last note wins, legato). Incoming notes are not sent back out.
- **MIDI out:** the sequencer's (and the pads') drum hits and bass notes go out on the output ports, drums with the same note map as MIDI IN (50 ms notes).
- **EXT clock:** the sequencer follows incoming MIDI clock pulse by pulse; Start / Continue / Stop come from the clock source. The header shows `EXT` and the followed tempo; SYNC shows `FOLLOWING 120.1 BPM` or `WAITING FOR MIDI CLOCK`. With INT and START IN on, MIDI Start/Stop still start and stop GK.
- **Clock out** sends 24 ppq clock, Start and Stop while GK runs on its internal clock.
- **CPU:** how much of each audio block the GK engine needs: drums, bass, arpeggiator, sequencer and FX, the whole audio interrupt. A block is 128 samples (2.9 ms), and the sound must be ready before the next one, so 100 % is the limit. The bar is green, amber from 60 %, red from 85 %, with a white mark at the peak. LOAD is the average of the last 0.3 s; PEAK the busiest single block since the reset; GLITCHES counts blocks that came out late (heard as clicks). Watch it with your heaviest song playing, every FX on. The simulator shows `--` (it has no audio deadline to measure). The control task (screen, Bluetooth, USB) runs in the time the audio leaves free, so it is not in the number.
- **Bluetooth HOST:** with K3 on HOST, SAVE scans for BLE MIDI devices (15 s), K4 picks one (its name shows under the status), SAVE connects; SAVE again disconnects. In DEVICE mode the FM-1 advertises and a computer or phone connects to it.

### Bass arpeggiator (ARP)

GK's bass has its own arpeggiator. The notes you hold, on the keys or over MIDI on the bass input channel, play one after another at the arp's rate.

- **Tap ARP** to turn it on or off (the ARP light shows it is on). **Hold ARP** to open the BASS ARP page; hold it again, or press HOME, to go back to the pads.
- On the BASS ARP page the keys play the bass, so you can try settings while you hold a chord. On the other pages, the keys reach the arpeggiator where they play the bass (see **Keys on the other pages** above).

| Control | Does |
|---|---|
| K1 RATE | 1/4, 1/8, 1/8T, 1/16, 1/16T, 1/32 |
| K2 DIRECTION | UP, DOWN, UP-DN, RANDOM, PLAYED (the order you pressed the keys) |
| K3 OCTAVES | 1–4: the notes repeat that many octaves up |
| K4 GATE | 25%, 50%, 75% of a step, or LEGATO (each note runs into the next) |
| ALGORITHM | HOLD on (turn right) / off (left): the chord keeps playing after you let go; the next key you press starts a new chord |

- While the song plays, the arp's notes fall on the song's grid, so a 1/8T or 1/16T arp is in time with the drums from the first note. Stopped, it starts on the first key.
- While the arp holds notes, the pattern's bass rests: the arp takes the bass. It comes back when you let go (or turn HOLD or the arp off).
- Played arp notes go out as MIDI like the pattern's bass (GLOBAL > MIDI OUT > NOTES OUT).
- The settings are device settings: they are saved with the GLOBAL ones, not with a song.

### Live recording (REC)

Press **REC** on any GK page to open the LIVE REC page; press REC again to go back to the pads. What you play on the keys goes into the slot that is playing, at the playhead, while the song plays.

- **PLAY** starts (with the count-in, if CLICK has one) and stops. Recording only happens while the song plays.
- **ALGORITHM** picks a lane: 1–8, then BASS, shown in the lane's colour. It also decides what the keys play. On a drum lane, the 16 white keys are the pads (1–8 the lanes, 9–16 the same lanes accented), and every lane you hit is recorded. On BASS, the keys are the chromatic bass keyboard. A held bass key becomes a note as long as you held it, rounded to the grid.
- **SAVE** clears the chosen lane (or the bass) of the slot.
- **HOME** undoes the last pass: the slot goes back to how it was before the loop came round. With nothing to undo, HOME goes back to the pads.
- **PRESETS** sets the click level: OFF, or −30 to 0 dB (default −12 dB). The click is dry to the output: no FX, not compressed, never recorded, never sent as MIDI. It follows the tempo and an external clock.
- The boxes show the beat (1 lit red on the bar's first beat). During a count-in they count down 4 3 2 1.

| Control | Does |
|---|---|
| K1 QUANTIZE | OFF (nearest step), 1/16, 1/16T, 1/8, 1/8T, GRID (the slot's own grid; default) |
| K2 VELOCITY | PLAYED (keys 1–8 at 100, 9–16 at 127), FIXED 100, FIXED 127 |
| K3 MODE | OVERDUB adds to what is there. REPLACE adds, and once you play the first note it wipes the chosen lane wherever the playhead passes (what you play stays). LANE records only the chosen lane; the others are heard but not written |
| K4 CLICK | OFF, REC (while this page is open), ALWAYS (whenever the song plays), REC+1BAR / REC+2BAR (REC, plus that much count-in after PLAY) |

- A hit played just before a step goes onto that step and is not played a second time when the sequencer reaches it.
- One bass voice: a recorded note clears the bass notes that start under it.
- The count-in does not run when following an external clock: the song starts on the clock as usual.
- The settings, including the click level, are device settings, saved with the GLOBAL ones.

### Workbench menus

In the FM1 Workbench (the browser simulator), the menus at the top of **Play & edit** follow GK:

- **Song slot** lists the 8 GK song slots (`(empty)` for an unused one). Choosing one, or ← Previous / Next →, loads it after a confirmation (an empty slot starts a new song); stop playback first. The current song's name shows as the project name.
- **Track** chooses DRUMS or BASS, and **Sound** lists that track's sounds: the drum kits (STANDARD, 808 ENGINE, 909 ENGINE and the user kits) or the 40 bass presets. Choosing one changes the sound at once, as ALGORITHM / PRESETS do on the device; turning those knobs updates the menus too.
- **Import MIDI file** (below More editing) takes bars of a Standard MIDI File into GK slots, as the web app's IMPORT MIDI FILE does. **Choose .mid file…**, then pick the **bass part** and/or **drum part** (the bass is guessed from the GM bass programs or the lowest part, the drums from channel 10), **from bar** / **to bar**, the **grid** (1/16, 1/16T, 1/8T), **bars per slot** (1, 2 or 4), **shift** in 1/16ths (set from the drums so the kick lands on beat 1), **bass octave**, the **scene** and the **first slot** (later bars go into the next slots, in INTRO 1 … OUTRO 2 order), and the **tempo**.
  - **▶ Preview (loop)** plays the chosen bars over and over, on the FM-1's current kit and bass, exactly as they will be imported (on the grid, one bass note at a time), at the tempo shown. Changing a setting restarts it; the bar playing is shown under the buttons. It turns the sound on if needed.
  - **Import** writes the slots (stop playback first). With **Set the song tempo** the song takes the tempo shown. A part left at none, or empty in those bars, keeps the slot's own part (repeated or cut to the new length, as a part paste). `SONG MEMORY FULL` stops the import at that slot.
  - General MIDI drum notes go to the 8 lanes (kick 35/36, snare 37/38/40, closed hat 42/44/51/53/59, open hat 46, clap 39/54, low tom 41/43/45, high tom 47/48/50, crash 49/52/55/57). Bars are counted as 4/4.

## Build on an M1 Mac

The flashable package (`.fwsc`) needs the **JieLi Windows toolchain 2.5.3**, which only runs on Windows. On an M1 Mac use a Windows 11 ARM virtual machine (Parallels, or UTM, which is free). Windows 11 ARM runs the x64 toolchain through emulation.

1. Install Windows 11 ARM in Parallels or UTM, then copy the folder `firmware/fm1_open` into it (a shared folder works; a local copy such as `C:\gk\fm1_open` builds faster).
2. In Windows, download the 2.5.3 installer from JieLi (the link is in `fm1_open/README.md`) and install it to `C:\JL`.
   The build checks every toolchain file. `C:\JL\pi32\bin\clang.exe` must have the SHA-256 `d4bc97cf421c1ccc373dd8924ce88720ff7457b3f1478d15df4aeda6ae923bce`.
3. Open PowerShell in the `fm1_open` folder and build the firmware for your own unit:

   ~~~powershell
   ./sdk/Build.ps1 -FirmwareOnly -Toolchain 'C:\JL\pi32'
   ~~~

   The result is `build\dx7\generated\FM1_OFFICIAL_OPEN.fwsc`.
4. To build a package you will give to others, first publish your source (see GPL below), then:

   ~~~powershell
   $env:FM1_SOURCE_URL = 'https://github.com/<you>/fm1_open/archive/<commit>.zip'
   $env:FM1_PI32_TOOLCHAIN = 'C:\JL\pi32'
   .\build.bat --package
   ~~~

**Flashable package on the Mac, through Wine** (no Windows needed): this is how the current package was built.

1. Get the toolchain without running its installer: download JieLi 2.5.3 (`https://jl-update.oss-cn-shenzhen.aliyuncs.com/2.5.3.exe`) and unpack it with `innoextract` (`brew install innoextract`) into `~/.cache/gk-tools/jl253`. The pi32 folder is then `~/.cache/gk-tools/jl253/C$/JL/pi32`.
2. Get Wine: Homebrew's `wine-stable` cask is disabled (Gatekeeper), so take WineHQ's macOS build from github.com/Gcenx/macOS_Wine_builds (`wine-devel-…-osx64.tar.xz`) and unpack it into `~/.cache/gk-tools/wine`.
3. Build (about 5 minutes; every SDK and toolchain check of `sdk/Build.ps1` still runs):

   ~~~bash
   cd firmware/fm1_open
   export WINEPREFIX=~/.cache/gk-tools/wineprefix
   export FM1_WINE=~/.cache/gk-tools/wine/"Wine Devel.app"/Contents/Resources/wine/bin/wine
   pwsh -NoProfile -File tools/Build-Mac.ps1 -Toolchain ~/.cache/gk-tools/jl253/'C$'/JL/pi32
   ~~~

   The result is `build/dx7/generated/FM1_OFFICIAL_OPEN.fwsc`; a copy is kept in `firmware/release/`.

**Browser preview on the Mac** (no Windows needed; this is how GK was tested):

~~~bash
export FM1_WASI_SDK=~/.cache/gk-tools/wasi-sdk-27.0-arm64-macos
cd "firmware/fm1_open" && pwsh -NoProfile -File tools/Build-Web.ps1 -LocalPreview
~~~

Open `build/preview/index.html` through a local web server, for example the GK launcher at `http://localhost:8765/firmware/fm1_open/build/preview/index.html`.

## Measure the CPU

`tools/gkprof/gkprof.swift` reads the engine's own timer over USB MIDI: the slowest audio block of each 2 s, split by
stage (setup, DRUMS, bass+click, COMP: the drum lanes' pan, compressors and sends, STRIPS: the drum and bass tracks'
filter, EQ, compressor, level and pan, FX, out: the limiter), as a share of the block's 2.9 ms.

```
swiftc -O -o gkprof tools/gkprof/gkprof.swift
./gkprof watch 30          # play a song meanwhile
./gkprof 1 2 4             # each stage switched off in turn (GKE_BYPASS_*): what it costs
```

On the host, `tests/gk/engine_render.c` renders 24 s of every part of the engine; `GKE_REF=old/gke.c sh tests/gk/run.sh`
renders the same with an older engine and checks the two sound the same (difference under -80 dB). Host timings don't
show the FM-1's costs (there a RAM access costs as much as a float operation), so a change is kept only if `gkprof`
shows it saves on the unit.

### Measured on the FM-1 (2026-12-09, `gkprof busy 30`: 8 drum lanes + bass, reverb on, worst block of each 2 s)

| build | peak total | DRUMS | STRIPS | FX | overruns in 30 s |
|---|---|---|---|---|---|
| before (one pass per sample, stereo voices) | 88.6% | 29.2 | 24.3 | 19.5 | 1 within 6 s |
| drum voices mono, pan/comp/sends per lane | ~86% | ~27.5 | 24.3 | 19.4 | 1 |
| + track strips stage by stage over the block | **78.4%** | 27.5 | **16.6** | 19.4 | 0 |

Note: audio code must not copy whole filter or compressor structs into locals. The compiler does that with paired
(8-byte) loads/stores, and a `struct bq` is 28 bytes, so every other EQ band is not 8-byte aligned: on the FM-1 that
version crashed on the first rendered block (the boot-loop guard caught it). `eq_block` reads the fields one by one
through `volatile` instead.

## Flash it

**With M-Flasher (macOS):** M-Flasher's command-line tool is inside the app. The unit first needs download mode, which
`build/ab/sk send` asks for over USB MIDI; then, within about 30 s:

~~~bash
/Applications/M-Flasher.app/Contents/MacOS/M-Flasher firmware --restart --yes release/GK-STANDARD.fwsc
~~~

M-Flasher saves a backup of the Flash before writing and checks every write (CRC32); after the restart the screen shows
`GK / GROOVE KEYSTONE`, then the pads page.

**With the GK Workbench page:** the hosted M-VAVE Workbench only flashes its own firmware, so use
`release/GK-Workbench.html` (built with `tools/Build-Mac.ps1 ... -Package -SourceUrl <https URL>`, which has the GK
firmware inside). Open it in Chrome from a local web server, go to **Device update**, connect the FM-1 over USB, tick
the backup box and click **Start update** (coming from M-VAVE's V15, enable the force flash under **Recovery & force
update**). Keep the FM-1 powered and connected during the write.

**What stays:** GK's user area is 184 KiB smaller than M-VAVE's, so the firmware fits: the sample bank moves, so
**after the first update send the kit samples again** (SEND KIT SAMPLES, 208 KB at most). The GK working song, the 8
song slots and the user presets sit at the end of the user area, which doesn't move, so they stay across GK updates.
M-VAVE's projects, sample banks and DX7 voices are not used by GK: back them up before the first flash if you want them
back later.

**Going back:** M-VAVE's Workbench can return the unit to the original V15 firmware at any time.

## GPL

fm1_open is GPLv3 with a linking exception for M-VAVE's binary SDK. Flashing your own build is fine. If you **share** a GK `.fwsc`, you must also make the matching source available (your changes, licences and build scripts) under GPLv3, which is why `--package` asks for `FM1_SOURCE_URL`.

## Known limitations

- The web app has one grid per pattern. A pattern that mixes straight and triplet notes goes to the web app on its own grid, with the other notes moved to the nearest step there (patterns on one grid go exactly).
- A song holds about 500 steps with notes in all (its Flash image is 4 KB, of which about 1.8 KB holds the sounds and settings). A drum step costs 4 bytes whatever the number of lanes hit on it, a bass note 6, both 7: about 550 drum steps, or about 350 bass notes. An edit or a received pattern that would not fit is refused, and the SEQ page shows `SONG MEMORY FULL: NOT ADDED`.
- One drum velocity per step (the highest, or 127 if any hit is accented).
- Slide plays as a legato tie, not a pitch glide.
- The sample bank limit is 208 KB (M-VAVE's firmware: 436 KB). GK takes 44 KiB for the working song, the 8 song slots and the user presets, and 184 KiB of the user area for its larger firmware.
- **Flash writes:** the sampled kit plays straight from Flash. While the FM-1 writes Flash (saving a song, a preset, the sample bank), the audio is silent for those few milliseconds. The guitar basses' lowest note is A#0.
- Bass sounds are close to the web app, not identical. The plucked-string guitars are a model, not the web app's recordings.
- Some settings exist only on the FM-1 and are not sent from or to the web app: the drum lanes' SUSTAIN, RELEASE and tone shelves, the bass FILTER, the reverb's character (MOD, DIFFUSION, BASS). They are saved with the song on the FM-1; a song sent from the web app keeps the FM-1's.
- The GLOBAL Bluetooth host mode and live recording were tested in the browser simulator first; in the browser preview, hits land a little late because of the browser's audio buffer. The song is not saved while it plays: a take is saved once you stop.

## GK engine (from scratch, no M-VAVE engine)

The FM-1 plays no M-VAVE engine, track or sequencer (since commit 586fb84).
`app/gke.c` is a new audio engine built from the web app's audio code (playDrum, the
Disco/Acid/FM voices, scheduleStep/barEnd, makeTrack, buildAudio). The framework only supplies
the buttons, knobs, keys, screen, MIDI, Flash and audio output.

- **Drums:** the standard kit's 8 lanes. STANDARD plays the sample bank sent by the web app;
  808/909 ENGINE kits are synthesized live. Each lane has level, pan, attack, decay, tone and
  pitch and its FX sends; the kick and snare have their own compressor, and only they and the
  toms send to the (mono) reverb.
- **Bass:** the 22 DISCO presets of the web app, and the guitar voice for the SD card's basses. DISCO is the voice of fm1_disco_bass.c (a
  PolyBLEP saw and pulse, a sub one octave down, a 2-operator FM snap, a 2-pole state variable lowpass with its envelope,
  a pitch punch, glide, a cubic soft clip); it replaced the heavier Model D style voice. The guitar basses use a
  plucked-string model because the recorded guitar samples are not on the FM-1. Each guitar
  preset has its own string character, so they no longer sound alike: FINGER BASS round and
  warm; PICK BASS bright with a pick click; SLAP BASS a thumb thump and a pop; SLAP BASS 2 a
  harder pop, shorter; FRETLESS soft and long; UPRIGHT woody, short, deep; MUTED PICK palm
  muted; USER BASS the web app's default string. Harder hits are brighter.
- **Tracks:** drums and bass each have a 4-band EQ, high cut, compressor, LFO, pan and level.
- **FX:** reverb, chorus (bass only) and distortion as sends. A master limiter follows them. (The engine keeps a delay for old
  songs' settings, but no page reaches it.)
- **Sequencer:** 48 ticks per bar; notes on any 1/16 or 1/16T position (32 cells per bar, mixed freely), the ALLTRIPLETS play mode, swing on the straight offbeat 16ths, and the web app's pad rules.
- **Screen:** GK pages only. SELECT sets the tempo, except on the FX pages, where SELECT (and OCT + / −) move
  to the next / previous page of the block (FX: reverb, reverb 2, chorus, drive; SEL: the EQs and
  compressors; each button opens its block and goes back to the pads); ALGORITHM jumps to the next / previous
  effect's first page; on DRUM COMP, OCT + / − choose the track or a drum lane.
- **HOME** steps through the pads, the bass keyboard, the drum page, the **MIXER** and **DRUM GROUP + BASS**, then back to
  the pads. SELECT is the tempo; ALGORITHM the drum kit and PRESETS the bass preset (not on the MIXER).
- **Bass keyboard** (HOME 2nd press, the whole screen): the bass sound, level and pan at the top, then a live scope of the
  bass as it leaves its strip (20 ms, held still on a rising zero crossing, scaled to its peak), then the 27 keys,
  F1 to G3 at OCT 0.
- **MIXER** (HOME 4th press, the whole screen: no song / scene header or progress bar, as on DRUM GROUP + BASS): the 8 drum
  lanes on 2 pages of 4 strips (KK SN CH OH, then FT HT CR RD, in their colours; the hint line shows 1/2 or 2/2). Each
  strip shows its lane, a fader with its level (0-100) in large type, and three knobs: PAN, REV (the
  reverb send; dim, `--`, on the hats and cymbals, which have none) and DRV (the drive send). The selected strip is
  framed in amber, and a strip's name lights as it plays.
  **SELECT** moves between the lanes (on past the 4th to the other page), **K1** sets the volume, **K2** the pan,
  **K3** the reverb send, **K4** the drive send. A drum key plays its lane and selects it.
- **DRUM GROUP + BASS** (HOME 5th press): two large faders, DRUM GROUP (the whole drum track, after its lanes) and BASS, each
  with its volume (no pan); the bass also shows its CHORUS and DRIVE sends as knobs. A name lights as its track plays.
  **SELECT** picks the track, **K1** sets its volume; with BASS selected **K2** sets the chorus send, **K3** the drive.
  With BASS selected the keys play the bass, with DRUM GROUP the drums.
- **Turning ALGORITHM or PRESETS** pops up the drum kit list or the bass preset list over the
  whole screen (no song / scene header), in red-on-charcoal with large type: a dark red title band
  with the list's name and the position (`4/6`), then 9 rows, the sound playing boxed in white with its number in
  orange. It closes by itself after 2.5 s with no control touched (keys included), or at once on
  HOME; it stays while its save view (SAVE) is open. In the list K3 moves through it too (the sound
  changes at once).
  K4 chooses what the keys play there, DRUMS (left) or BASS (right), without changing a preset;
  the drum kit list starts on DRUMS and the bass preset list on BASS. The hint line shows it.
- **OCT ▲/▼ on TRACKS and the two lists** transposes the bass keyboard one
  octave at a time, −2 to +2 from F1 (OCT lights show which way); the hint line shows `OCT +1` etc. It
  applies wherever the keys play the bass. Held bass keys are let go when it changes.
- The TRACKS view: the DRUMS and BASS tracks with
  their kit / bass preset, a level meter (the track's peak as it reaches the master: green, amber
  from −12 dB, red from −3 dB), level, pan and mute; a track's light flashes when it plays.
  K4 picks the track, K1 level, K2 pan, K3 kit / bass preset. (The reverb sends are on the MIXER.)
  From the SEQ, FX or SONG pages, HOME goes back to the pads.
- **ENV** opens the ENV page: a drum lane's ADSR, ATTACK, DECAY, SUSTAIN and RELEASE on K1-K4 (`ENV 1 KICK 1/2`), or
  the bass envelope's ATTACK, DECAY, SUSTAIN and RELEASE. A drum lane has a second page (`2/2`) with its PITCH (K1) and
  its TONE as three filters, each knob picking its frequency: K2 LOW −4 (a −4 dB low shelf, OFF at the left, then 30 Hz
  to 1 kHz), K3 BELL +4 (a +4 dB bell one octave wide, 50 Hz to 10 kHz, OFF at the right), K4 HIGH −4 (a −4 dB high shelf,
  1 to 16 kHz, OFF at the right). The shelves are saved with the song in their own block (older firmware skips it). SELECT walks every lane's two pages in turn (KICK 1/2, KICK 2/2, SNARE 1/2 … RIDE 2/2), then the BASS envelope. A drum hit's
  DECAY falls to its SUSTAIN level (0 %, as before: the hit decays away; NATURAL: the whole sound), and its RELEASE
  starts when the hit's key is let go, its MIDI note ends, or (from the sequencer) its step ends: 5 ms to 2.5 s, or
  NATURAL (no fade: the sound plays on, as before). The sustain level shapes the sampled kits; the 808 and 909
  engines keep their own decay and take the release. SUSTAIN and RELEASE are saved with the song in their own block
  (older firmware skips it; an older song starts at 0 % and NATURAL, so it sounds as it did); the web app doesn't have
  them. PRESETS steps through drum lanes 1-8; ALGORITHM right goes to the BASS
  envelope, left back to the lane you were on. The bass engines' own filter
  envelopes (DISCO's ENV AMT / ENV DECAY, FM decay and punch, ACID's ENVMOD and DECAY, FM's modulator envelope) stay on the EDIT pages.
- **LFO** opens the LFO pages, for the **bass only** (the drums' LFO no longer moves anything, so the drums
  stay steady); SELECT or PRESETS switch between two pages, the FILTER first:
  - **FILTER**: an analogue-style filter on the bass track, after the synth: a 4-pole transistor ladder (Moog
    style) whose input and resonance feedback go through tanh, so driving it saturates warmly and high resonance
    rounds off instead of clipping; near 100 % it sings. **K1 CUTOFF** 20 Hz-18 kHz, **K2 RESONANCE**, **K3
    TYPE** (OFF, LP24, LP12, BP, HP; OFF by default, so existing sounds don't change), **K4 DRIVE**. With the
    LFO's DEST on CUTOFF the LFO moves it too. It costs about 5 % more engine time while it is on. It is saved
    with the song in its own block (older firmware skips it; an older song starts with it OFF); the web app
    doesn't have it.
  - **LFO BASS** (the web app's single LFO): K1 RATE, K2 DEPTH, K3 SHAPE (drawn as a small picture of the
    wave, two cycles of sine, triangle, saw or square) and K4 DEST (CUTOFF, PITCH, VOLUME, PAN).
  Both pages fill the screen like the FX pages (no song / scene header): a red title band in the FX
  pages' large type (`ENV 1 BD`, `ENV BASS`, `LFO BASS`, `FILTER`), the target (DRUM LANE, BASS ENVELOPE …)
  on charcoal, and K1-K4 as InfeKt knobs in an outlined box, each in its colour (a drum lane's
  PITCH, on its second page, lit from the middle). On ENV the title band, its letters, the line under it and the box edge take
  the lane's colour from the SEQ page (the bass: amber); LFO stays red / orange. On these pages SELECT chooses the target instead of setting the tempo.
  Pressing ENV / LFO again, or HOME, returns to the pads. (On the SEQ page ENV / LFO choose the slot.)
- **EDIT** opens the bass SYNTH pages for the current engine: DISCO has 5 (OSC: SAW, PULSE, WIDTH, SUB; FM: FM LEVEL,
  RATIO, FM AMT, FM DECAY; FILTER: CUTOFF, RESO, ENV AMT, ENV DECAY; PUNCH: PUNCH, PUNCH DEC, GLIDE, DRIVE; OUTPUT: LEVEL,
  PAN, GATE), ACID 2 (FILTER/ENV, WAVE/ACCENT), FM 2 (MODULATOR, TONE/DRIVE),
  GUITAR 1 (TONE/LEVEL). **SELECT** steps through them, stopping at the first and last; EDIT steps to the
  next page, then back to the pads; HOME returns to the pads. On these pages SELECT doesn't set the tempo.
  They fill the screen in the InfeKt style of the FX pages (no song / scene header): the page name in the red
  title band, the engine (DISCO, ACID, FM, GUITAR) and the bass preset under it, then K1-K4 as knobs in a
  compact orange-outlined box, each in its colour, and below it the next page's box in grey with its name on the
  top edge (the last page has none). A +/- setting (OSC2 DETUNE, an octave, the GUITAR's PAN) lights from the
  middle. A wave setting (WAVE 1 / 2, SUB WAVE, the ACID WAVE, and the LFO page's SHAPE) shows the wave's
  shape, two cycles of it, instead of its name: sine, triangle, saw, square, a narrow pulse, or noise. Labels
  are shortened to fit the knobs (WAVE 1, OCT 1, SEMI 2, DETUNE 2, LEVEL 1, WIDTH 1 …). On the
  SEQ and SONG pages EDIT keeps its own role.
- **SEQ** opens the step editor; SEQ again switches between the drum grid and the bass piano
  roll (it remembers the drum lane). ENV / LFO choose the previous / next slot to edit.
  On the bass roll, OCT + / − transpose the selected note (under the cursor, or the last one
  entered) a semitone; with no note selected, and on the drum grid, OCT pages the steps.
- **Storage:** song images are "GKS6": name, every sound setting (the 266 `gke_fields` values,
  as int32), then tagged blocks that older firmware skips (GLOB, USRP, RVB1, FLT1, MDC1, SDN1, DEN1, TON1: the global
  settings, the user sounds in use, the reverb's character, the bass filter, the old MOOG filter contour (unused now), the card's kit and bass set,
  the drums' sustain and release, their tone shelves), and the patterns as lists of used cells. They must fit 2 sectors;
  edits that would not fit are refused. The firmware still reads GKS1–GKS5 images; songs from the 16-lane firmware are
  converted by role.
- **Full settings over SysEx:** cmd 0B sets every sound setting from the web app; cmd 0C reads
  them back (answered in 0D parts). See `SYSEX.md`.
- **Presets:** `node tools/gke_presets.mjs` regenerates `app/gke_presets.inc` from the web app.

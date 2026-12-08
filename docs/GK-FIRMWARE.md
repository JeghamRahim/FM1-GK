# Groove Keystone firmware for the M-VAVE FM-1

This is a fork of M-VAVE's official open firmware ([m-vave/fm1_open](https://github.com/m-vave/fm1_open), tag V14), kept in `firmware/fm1_open` on the branch `gk`.
It keeps every official page and adds a **GK performance page**: 2 scenes × 12 slots (INTRO 1–2, VAR 1–4, FILL 1–4, OUTRO 1–2), played from the 16 white keys with the same rules as the web app.
Patterns come from the Groove Keystone web app over USB or BLE MIDI (see `SYSEX.md`) and are kept in Flash.

> **Status (December 2026):** GK runs on a real FM-1. The firmware builds with the JieLi toolchain (on a Mac, through Wine) and passes every SDK check (RAM, heap, BLE, USB, the 1 MiB layout). With the drum samples sent from the web app (SEND KIT SAMPLES) a typical song uses about 65% of the FM-1's audio time. The SD-card build (`-Sd`) is built and tested in the simulator; on the unit it needs kits on the card. Back up before flashing (M-Flasher saves a backup each time). Parts of the file list below date from earlier versions.

## What changed (files)

| File | Change |
|---|---|
| `app/gk.c`, `app/gk.h` | New: the pattern store, the arrangement, the pads, the SysEx receiver and the Flash save; tracks 2–7 set Off |
| `app/gk_master.c`, `app/gk_master.h`, `app/audio_output.c` | New: chorus, master EQ and compressor on the final stereo mix |
| `app/screen.c` | Boots into the GK page; HOME held 0.8 s returns to it; the GK screen and LEDs; the SEQ page (drum grid and bass piano roll) |
| `app/transfer.c` | GK SysEx frames (`F0 7D 44 41 …`) go to GK first; the sample limit is reported smaller |
| `app/instrument.h`, `app/samples.c` | 44 KiB reserved for GK just below the DX7 library: 8 KiB for the working song (two 4 KiB copies), 32 KiB for 8 song slots, 4 KiB for the user presets |
| `tools/Build-Web.ps1` | The browser preview builds on macOS too |
| `sdk/Simulator.js` | Test hook `FM1SimDebug` (simulator only) |

## Using GK on the device

The FM-1 starts on the GK page. **HOME** opens the official pages; **hold HOME for 0.8 s** on any page to come back. On the official overview page (tracks 1 and 8), ALGORITHM and PRESETS still choose the GK drum kit and bass (the screen shows `GK KIT: …` / `GK BASS: …`), instead of the sound engine and the factory presets. Factory presets stay reachable from the preset browser (HOME on the overview).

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
- **Header:** under the slot name, `DR 04 LO-FI` and `BS 16 USER BASS`: each preset's number and name, in a size between the small and large fonts. The selected track (the one K3 changes) has an amber `DR` / `BS` label. Turning ALGORITHM selects the drums, turning PRESETS the bass; K4 on the TRACKS view selects too.
- **Pad colours:** each kind of pad has a coloured outline, and fills with that colour while it plays: INTRO pink, OUTRO violet, VAR green, FILL orange, MUTE yellow (filled while muted), SCENE blue (filled for the current scene).

### Sounds

The web app's 40 bass presets and 6 kits are rebuilt on the FM-1's own engines (`tools/gk_sounds.mjs` turns the web app's settings into `app/gk_sounds.inc`; run it again after changing the presets):

| Web app | FM-1 engine |
|---|---|
| ACID presets | 303 (same kind of synth) |
| FM presets, SUB BASS, SHOW ME LOVE | DX7, as a 2-operator patch |
| Other MOOG presets | 303, tuned from cutoff, resonance, envelope, decay, drive and glide |
| Bass guitars (GTR) | Pluck |
| Sampled kits POP, EDM, FUNK, LO-FI | The FM-1 sampler, once their samples are sent (below); until then the 808 engine, tuned from the kit |
| Removed kits ROCK, DISCO, TECHNO, USER KIT | Gone from the web app and the FM-1. An older song that used one loads with the closest kept kit: ROCK and USER KIT → POP, DISCO → FUNK, TECHNO → EDM |
| 808 ENGINE, 909 ENGINE | 808 engine (909 is a brighter 808) |

ALGORITHM steps through POP, EDM, FUNK, LO-FI, 808 ENGINE and 909 ENGINE. Sending a slot or scene from the web app also sends its kit and bass preset. The choice is saved with the patterns (by the web app's kit number, so older saves still load).

### Sampled kits

On the web app's MIDI page, **SEND ALL KIT SAMPLES** sends all 4 sampled kits (POP, EDM, FUNK, LO-FI) to the FM-1 sample bank in one go, 8 lane sounds each (kick, snare, closed hat, open hat, clap, low tom, high tom, crash; the sound each lane uses in the current kit, or the same kind of sound in the others). After that, ALGORITHM switches between the 4 kits instantly, with no computer.

- It needs USB MIDI (BLE is too slow) and SysEx permission. It takes about 35 seconds (about 310 KB).
- The sounds are converted to 32 kHz mono and encoded with M-VAVE's SEA5 codec (ported from fm1_open, bit-exact).
- To fit 4 kits in the 208 KB GK leaves for samples (the web app learns the limit from the FM-1), each sound is shortened, fading out over its last quarter: kick 0.5 s, snare 0.4 s, closed hat 0.15 s, open hat 0.5 s, clap 0.35 s, low tom 0.5 s, high tom 0.45 s, crash 1 s (about 3.9 s of sound, 75–90 KB per kit). If they still don't fit, all lengths shrink until they do: with 208 KB, 4 kits get about 60% of those lengths.
- The bank uses a GK layout (version 2: a 1024-byte header with 32 entries, 4 groups of 8). The FM-1 binds the group of the chosen kit to the sampler's 8 pads. M-VAVE single-kit banks (version 1) still work.
- The FM-1 knows which kits its bank holds from the sample names ("FUNK KICK" …). A sampled kit whose samples are not on the FM-1 plays on the 808 engine, and the screen shows `(808)` after its name.
- The open hat is cut by the closed hat. The bank replaces any samples loaded with the M-VAVE workbench.

### SEQ page (step grid)

Press **SEQ** on the GK page to see and edit a slot as a grid. It opens on the slot that is playing. Press SEQ again to switch between the drum grid and the bass piano roll; press HOME to go back to the pads. The official step editor of track 1 (bass) or track 8 (drums), from SEQ on the official pages or the workbench's **Step sequencer** button, opens this page too.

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

The effect pages come in two blocks. **FX** holds the reverb, delay, chorus and drive: REVERB, REVERB 2, REVERB SND 1-3, DELAY, its SND 1-3, CHORUS, its SND 1-3, DIST, its SND 1-3. **SEL** (outside the SEQ page, where it is the cursor) holds the EQs and compressors: DRUM EQ LOW, DRUM EQ HIGH, DRUM HI CUT, DRUM COMP, BASS EQ LOW, BASS EQ HIGH, BASS HI CUT, BASS COMP. Press FX or SEL on the GK page to open its block at its first page; press the same button again (or HOME) to go back to the pads; the other button switches to the other block. Inside a block, **turn SELECT** to move through its pages, one per detent, both ways, stopping at its first and last page (OCT +/- also step them); **turn ALGORITHM** to jump to the first page of the next / previous effect in the block (FX: REVERB → DELAY → CHORUS → DIST; SEL: DRUM EQ LOW → DRUM COMP → BASS EQ LOW → BASS COMP), from any of its pages, sends included. On these pages SELECT moves the page instead of setting the tempo. The FX and SEL pages fill the screen in red-on-charcoal (no song / scene header or progress bar): a dark red title band with the page name in large type, the same size on every page (no page number; long names are shortened to fit: `REVERB SND 1`, `DRUM EQ LOW`, `BASS EQ HIGH`, `COMP KICK`), then the page on charcoal, its four knobs in an orange-outlined panel: each knob with an arc to its value and its name in its own colour (K1 blue, K2 cyan, K3 green, K4 teal; grey when unused) and its value large in white (DELAY, CHORUS, DIST and the SENDS pages included). On the pages with no picture (DELAY, CHORUS, DIST and the SENDS pages) the boxes are compact, so the screen holds two: the page's knobs in colour (the preset name above them, or on SENDS the FX return), and under them the next page's box in grey, its name on the top edge, its knobs and values greyed (empty rings when the next page has a picture: DRUM EQ LOW after DIST SND 3). Turning SELECT moves the grey box up and lights it, and the page after it comes in grey below, so the pages slide like a list. DIST SND 3, the last page of the FX block, has no grey box; the hint line stays at the bottom. **Each effect has its own main colour** for the title band (a dark shade), its letters (a light shade), the line under it and the box edges: REVERB violet, DELAY cyan, CHORUS green, DIST red-orange, the EQ pages yellow, the COMP pages pink; an effect's SENDS pages take its colour. The header comes back when you leave the FX pages. On SENDS 1, K1-K4 are knobs (labelled BD, SD, CH, OH …, 0–100) for the sends of drum lanes 1-4 to that FX; on SENDS 2, lanes 5-8; on SENDS 3, K1 is the bass send (BASS) and K4 the FX return (RETURN), K2 and K3 unused (turning it switches the FX on). The FX return works like a mixer's return fader, in dB: 0.5 dB steps from 0 dB down to -24 dB, 1 dB steps down to -60 dB, then -INF; a new song starts every return at -12 dB (FX presets still bring their own return level). The level shows in dB beside the bar, on the FX settings page (K3 RETURN) too. The COMP page is drawn like a FET compressor: a gain-reduction meter with a needle on a cream face (0 dB on the right, 20 dB on the left, red from 10 dB; `GR -4.5dB` beside the preset name), and the four knobs as round dials with an arc to their value: **K1 INPUT** (how hard the signal is driven in: INPUT 27dB is a threshold of -27 dB; turning it up compresses more), **K2 RATIO** (OFF, 4:1, 8:1, 12:1, 20:1, ALL), **K3 ATTACK** (100 us to 2 ms) and **K4 RELEASE** (50 ms to 1.1 s). The needle redraws on its own, in half-dB steps, so the page doesn't flicker while it moves. **All the GK compressors are FET style** (the drum and bass tracks and the 8 lanes; the master limiter stays clean): the web app's curve (soft knee, peak detection, automatic make-up gain), then a FET stage that adds grit as it pulls down, from clean at 0 dB to its full drive at 18 dB of reduction. **ALL** is every ratio at once: 20:1 with a hard knee, attack twice as fast and much more grit. The presets are FET settings too: GLUE (4:1), PUNCH (8:1), SMASH (ALL), LIMIT (20:1). An older song keeps its ratio and times (a 3:1 ratio shows as 3.0:1, a 5 ms attack as 5ms) until K2–K4 turn; new songs start at 4:1 with an 800 us attack. The web app keeps its clean compressor, so the FM-1's compression sounds punchier than the web app's. On DRUM COMP, OCT + / − pick the drum track's compressor or one lane's (COMP KICK … COMP CRASH). The EQ pages go band by band, frequency then gain: DRUMS / BASS EQ LOWS has K1 LOW FREQ, K2 LOW, K3 LM FREQ (low-mid), K4 LO MID; EQ HIGHS has K1 HM FREQ (high-mid), K2 HI MID, K3 HI FREQ, K4 HIGH; EQ HI CUT has K1 the high cut and K2 its slope (12 or 24 dB). They draw the EQ's frequency response (20 Hz…20 kHz across, ±15 dB, computed from the same filters the engine runs), with a dot for each band in its knob's colour and a tick for the high cut, and below it the knobs as round dials, like the COMP and REVERB pages: a frequency dial goes from the band's lowest to its highest frequency, and a gain dial lights from the top (0 dB) to the right for a boost and to the left for a cut. **HOME** on an FX page goes straight back to the pads. On the FX pages the keys play the drums (the BASS SENDS, EQ and COMP pages: the bass), see **Keys on the other pages** below. FX on the official pages, and the workbench's **Track effects** button, also open the GK FX pages (GK sets the FX engines for tracks 1 and 8).

| Page | PRESETS knob | K1 | K2 | K3 | K4 |
|---|---|---|---|---|---|
| 1 REVERB | 10 presets (DRUM ROOM … GATED 80s) | Size | Return | Drum send | Bass send |
| 2 DELAY | 8 presets (SLAPBACK … LONG 1/2) | Time (synced) | Feedback | Drum send | Bass send |
| 3 CHORUS | OFF + the web app's 5 (SUBTLE … FAST VIBE) | Rate 0.05–5 Hz | Depth (±6 ms) | Mix (OFF … 100%) | Delay 5–25 ms |
| 4 DRIVE | 6 presets (WARM … LO-FI) | Bass drive | Bass drive type | Drum drive | Drum dist type |
| 5 MASTER EQ | 9 EQ presets (FLAT, WARM, BRIGHT, LOUD, MID PUNCH, BASS BOOST, DARK, LO-FI, TELEPHONE) | Low shelf ±12 dB | Low-mid ±12 dB | High-mid ±12 dB | High shelf (8 kHz) ±12 dB |
| 6 EQ FREQ | the same EQ presets | Low 40–400 Hz | Low-mid 100 Hz–1 kHz | High-mid 1–10 kHz | High cut 2–20 kHz or OFF |
| 7 MASTER COMP | 5 presets (OFF, GLUE, PUNCH, SMASH, LIMIT) | Threshold −40…0 dB | Ratio OFF, 1.5:1 … 20:1 | Attack 0.1–200 ms | Release 20 ms–1.5 s |

- **The reverb pages** look like a studio rack reverb: a red LED readout (the decay time in seconds, the type and the pre-delay), a decay graph (the pre-delay as a dotted line, then the MID decay, with a slight waver when modulation is on, and the LOW and HIGH decays in their own colours; GATE is flat and then stops), and four round dials. **REVERB** (FX 1/17): **K1 DECAY** (0.4 to 6 s; GATE about 0.3 s), **K2 PRE-DELAY** (OFF to 100 ms, so the dry hit stays clear), **K3 TYPE** (HALL, PLATE, ROOM with early reflections, GATE) and **K4 RETURN** (in dB, switches the reverb on). **REVERB 2** (FX 2/17): **K1 BASS** (how long the lows ring next to the mids, x0.5 to x2.0), **K2 TREBLE** (how much high end stays in the tail; turning it down darkens it), **K3 MOD** (0–100 %: the delay lines inside the reverb drift slowly, each at its own rate, which smooths metallic ringing and gives the lush, chorused tail of classic studio hall reverbs) and **K4 DIFFUSION** (0–100 %: how quickly the echoes blur into a dense wash; low values let single echoes through). Each type brings its own character when chosen: HALL moving, dense, with long lows (MOD 50 %, DIFFUSION 70 %, BASS x1.3); PLATE very dense and bright (30 %, 90 %, x1.0); ROOM drier and tighter (20 %, 45 %, x0.8); GATE still (0 %, 80 %, x1.0). The reverb presets set decay, pre-delay and type as in the web app (DRUM ROOM 4 ms … CATHEDRAL 50 ms); turning any knob makes the preset CUSTOM. Everything is saved with the song (the character in its own song block, which older firmware skips). The reverb's bass send is on REVERB SENDS 3 (K1). The web app's reverb has no modulation, diffusion or bass setting, so the FM-1's reverb sounds smoother and wider than the web app's.
- **Chorus** works like the web app's (two delay taps around 18 ms, swept in opposite directions, left and right), but it sits on the master bus, so it affects bass and drums together; MIX sets how much. Sending from the web app sets MIX from its chorus return and its loudest chorus send.
- **Master EQ and compressor** are GK's own, on the FM-1's final stereo mix (both tracks together, before the volume knob, USB and Bluetooth audio). They work on every page, including the official ones. The compressor adds automatic make-up gain (half its reduction at 0 dBFS); the COMP page shows the gain reduction as a meter. With FLAT and OFF they are switched off and use no processing time.
- The web app's EQ and compressors are per track, so they are not sent to the FM-1; set the master bus on the FM-1.
- Reverb, delay and drive are the FM-1's own effects: one reverb and one delay, which **share one return level**, plus drive inside the 303 bass and the 808 kick, snare and clap. Bass drive only works when the bass preset uses the 303.
- The web app's 1/4D and 1/2 delays become 1/4, the longest synced time.
- Turning a knob makes the page show CUSTOM. All FX settings are saved with the patterns and come back after a restart.
- Sending from the web app also sends its reverb, delay, chorus and dist presets and its reverb/delay send levels.
- **Keys on the other pages:** the white keys play the pads only on the pads page. On every other GK page (except SEQ, where they edit steps) the keys play the sound the page is about: the **bass** on the EDIT pages, ENV with the bass chosen, LFO, BASS SENDS / EQ / COMP, the kit and bass preset lists with K4 on BASS, TRACKS with BASS chosen and the BASS ARP page (all 27 keys, chromatic from C2, moved by OCT on TRACKS and the lists, mono: the last key held plays, and letting it go goes back to a key still held; with the arpeggiator on, the held keys are its notes); the **drums** everywhere else (white keys 1–8 the 8 lanes, 9–16 the same lanes accented). The key LEDs show the pads only on the pads page.
- On the pads page the keys don't play notes. Bass plays on track 1 and drums on track 8 (MIDI channel 10).
- **Only 2 tracks run.** GK sets tracks 2–7 to **Off** (the official track setting), which frees their sound engines, voices and processing time. This is saved, and the official pages (track list, mixer, track selection) only show tracks 1 and 8. Tracks 1 and 8 can't be set Off. To get all 8 tracks back, flash the official V15 firmware.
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
- **Track** chooses DRUMS or BASS, and **Sound** lists that track's sounds: the 6 drum kits or the 40 bass presets. Choosing one changes the sound at once, as ALGORITHM / PRESETS do on the device; turning those knobs updates the menus too.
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

## Flash it

1. The hosted M-VAVE workbench only flashes its own bundled firmware (it has no file picker). Use the GK workbench page instead, which has the GK firmware inside: `firmware/release/GK-Workbench.html`, built with `tools/Build-Mac.ps1 ... -Package -SourceUrl <https URL>` (the URL is only the GPL source link shown on the page). Open it in Chrome from a local server (for example `http://localhost:8765/firmware/release/GK-Workbench.html` with `python3 -m http.server 8765` run in the Groove Keystone folder), go to **Device update** and connect the FM-1 over USB.
2. **Back up** projects, DX7 voices and samples first. GK's user area is 184 KiB smaller than M-VAVE's so the firmware fits: the sample bank and the official projects move, so **after the update send the samples again** (208 KB at most) and expect the official projects to start empty. The GK working song, the 8 song slots, the user presets, the DX7 banks and the tuning sit at the end of the user area, which doesn't move, so they stay.
3. Tick the backup box. Coming from M-VAVE's own firmware (FM-1_015 / V15), open **Recovery & force update** and enable the force flash (migrate from other firmware). Click **Start update** and keep the FM-1 powered and connected during the write.
4. After the restart the screen shows `GK / GROOVE KEYSTONE`, then the GK page.

**Going back:** the workbench can return the unit to the original M-VAVE V15 at any time.

## GPL

fm1_open is GPLv3 with a linking exception for M-VAVE's binary SDK. Flashing your own build is fine. If you **share** a GK `.fwsc`, you must also make the matching source available (your changes, licences and build scripts) under GPLv3, which is why `--package` asks for `FM1_SOURCE_URL`.

## Known limitations (v1)

- The web app has one grid per pattern. A pattern that mixes straight and triplet notes goes to the web app on its own grid, with the other notes moved to the nearest step there (patterns on one grid go exactly).
- A song holds about 500 steps with notes in all (its Flash image is 4 KB, of which about 1.8 KB holds the sounds and settings). A drum step costs 4 bytes whatever the number of lanes hit on it, a bass note 6, both 7: about 550 drum steps, or about 350 bass notes. An edit or a received pattern that would not fit is refused, and the SEQ page shows `SONG MEMORY FULL: NOT ADDED`.
- One drum velocity per step (the highest, or 127 if any hit is accented).
- Slide plays as a legato tie, not a pitch glide.
- GK owns tracks 1 and 8: edits to those tracks on the official SEQ pages are overwritten by GK. Tracks 2–7 are Off. Loading a project or factory preset on the official pages doesn't change GK's sounds: GK puts its kit, bass and FX back on tracks 1 and 8 and switches tracks 2–7 Off again.
- The sample bank limit is 208 KB (the official firmware: 436 KB). GK takes 44 KiB for the working song, the 8 song slots and the user presets, and 184 KiB of the user area for its larger firmware (M-VAVE's SDK library alone is 375 KB of the 454 KB a firmware could have).
- **Memory on the FM-1:** the sampled kit plays straight from Flash. While the FM-1 writes Flash (saving a song, a preset, the sample bank), the audio is silent for those few milliseconds. The delay holds up to 0.93 s, and it pauses for a moment (losing its echoes) when a song is loaded. The guitar basses' lowest note is A#0.
- Bass sounds are close to the web app, not identical: the FM-1 has no Moog-style synth. The 4 sampled kits on the FM-1 use shortened sounds (about 0.15–1 s each) so that they all fit.
- The GLOBAL MIDI and Bluetooth settings are tested in the browser simulator only, not yet on a real FM-1.
- Live recording and the metronome are tested in the browser simulator only. The song is not saved while it plays: a take is saved once you stop. In the browser preview, hits land a little late because of the browser's audio buffer.
- Mixer levels and the web app's per-track EQ and compressors are not sent; the FM-1 has a master EQ and compressor instead. FX are approximated with the FM-1's reverb, delay and drive.

## GK engine (from scratch, no M-VAVE engine)

Since commit 586fb84 the FM-1 no longer plays any M-VAVE engine, track or sequencer.
`app/gke.c` is a new audio engine built from the web app's audio code (playDrum, the
Moog/Acid/FM voices, scheduleStep/barEnd, makeTrack, buildAudio). The framework only supplies
the buttons, knobs, keys, screen, MIDI, Flash and audio output.

- **Drums:** 8 lanes. Sampled kits (POP, EDM, FUNK, LO-FI) play the sample bank sent by the
  web app. 808/909 ENGINE kits are synthesized live. Each lane has level, pan, attack, decay,
  tone and pitch, plus 4 FX sends and its own compressor.
- **Bass:** Moog, Acid (303), FM and guitar voices, all 40 web presets. The guitar basses use a
  plucked-string model because the recorded guitar samples are not on the FM-1. Each guitar
  preset has its own string character, so they no longer sound alike: FINGER BASS round and
  warm; PICK BASS bright with a pick click; SLAP BASS a thumb thump and a pop; SLAP BASS 2 a
  harder pop, shorter; FRETLESS soft and long; UPRIGHT woody, short, deep; MUTED PICK palm
  muted; USER BASS the web app's default string. Harder hits are brighter.
- **Tracks:** drums and bass each have a 4-band EQ, high cut, compressor, LFO, pan and level.
- **FX:** reverb, delay, chorus and distortion as sends. A master limiter follows them.
- **Sequencer:** 48 ticks per bar; notes on any 1/16 or 1/16T position (32 cells per bar, mixed freely), the ALLTRIPLETS play mode, swing on the straight offbeat 16ths, and the web app's pad rules.
- **Screen:** GK pages only. SELECT sets the tempo, except on the FX pages, where SELECT (and OCT + / −) move
  to the next / previous page of the block (FX: reverb, delay, chorus, drive and their sends; SEL: the EQs and
  compressors; each button opens its block and goes back to the pads); ALGORITHM jumps to the next / previous
  effect's first page; on DRUM COMP, OCT + / − choose the track or a drum lane.
- **HOME** switches between the pads and the TRACKS view. On both, SELECT is the tempo,
  ALGORITHM the drum kit and PRESETS the bass preset.
- **Turning ALGORITHM or PRESETS** pops up the drum kit list or the bass preset list over the
  whole screen (no song / scene header), in red-on-charcoal with large type: a dark red title band
  with the list's name and the position (`4/6`), then 9 rows, the sound playing boxed in white with its number in
  orange. It closes by itself after 2.5 s with no control touched (keys included), or at once on
  HOME; it stays while its save view (SAVE) is open. In the list K3 moves through it too (the sound
  changes at once).
  K4 chooses what the keys play there, DRUMS (left) or BASS (right), without changing a preset;
  the drum kit list starts on DRUMS and the bass preset list on BASS. The hint line shows it.
- **OCT ▲/▼ on TRACKS and the two lists** transposes the bass keyboard one
  octave at a time, −2 to +2 (OCT lights show which way); the hint line shows `OCT +1` etc. It
  applies wherever the keys play the bass. Held bass keys are let go when it changes.
- The TRACKS view: the DRUMS and BASS tracks with
  their kit / bass preset, a level meter (the track's peak as it reaches the master: green, amber
  from −12 dB, red from −3 dB), level, pan and mute; a track's light flashes when it plays.
  K4 picks the track, K1 level, K2 pan, K3 kit / bass preset. (The reverb send is on the FX
  SENDS pages.)
  From the SEQ, FX or SONG pages, HOME goes back to the pads.
- **ENV** opens the ENV page (the web app's): a drum lane's ATTACK, DECAY, PITCH and TONE, or
  the bass envelope's ATTACK, DECAY, SUSTAIN and RELEASE on K1-K4. PRESETS steps through drum lanes 1-8; ALGORITHM right goes to the BASS
  envelope, left back to the lane you were on (SELECT also steps lane 1-8, BASS). The bass engines' own filter
  envelopes (MOOG's ENV and filter decay, ACID's ENVMOD and DECAY, FM's modulator envelope) stay on the EDIT pages.
- **LFO** opens the LFO pages, for the **bass only** (the drums' LFO no longer moves anything, so the drums
  stay steady); SELECT or PRESETS switch between two pages:
  - **LFO BASS** (the web app's single LFO): K1 RATE, K2 DEPTH, K3 SHAPE (drawn as a small picture of the
    wave, two cycles of sine, triangle, saw or square) and K4 DEST (CUTOFF, PITCH, VOLUME, PAN).
  - **FILTER**: an analogue-style filter on the bass track, after the synth: a 4-pole transistor ladder (Moog
    style) whose input and resonance feedback go through tanh, so driving it saturates warmly and high resonance
    rounds off instead of clipping; near 100 % it sings. **K1 CUTOFF** 20 Hz-18 kHz, **K2 RESONANCE**, **K3
    TYPE** (OFF, LP24, LP12, BP, HP; OFF by default, so existing sounds don't change), **K4 DRIVE**. With the
    LFO's DEST on CUTOFF the LFO moves it too. It costs about 5 % more engine time while it is on. It is saved
    with the song in its own block (older firmware skips it; an older song starts with it OFF); the web app
    doesn't have it.
  Both pages fill the screen like the FX pages (no song / scene header): a red title band in the FX
  pages' large type (`ENV 1 BD`, `ENV BASS`, `LFO BASS`, `FILTER`), the target (DRUM LANE, BASS ENVELOPE …)
  on charcoal, and K1-K4 as InfeKt knobs in an outlined box, each in its colour (a drum lane's
  PITCH lit from the middle). On ENV the title band, its letters, the line under it and the box edge take
  the lane's colour from the SEQ page (the bass: amber); LFO stays red / orange. On these pages SELECT chooses the target instead of setting the tempo.
  Pressing ENV / LFO again, or HOME, returns to the pads. (On the SEQ page ENV / LFO choose the slot.)
- **EDIT** opens the bass SYNTH pages for the current engine: MOOG has 6 (WAVES, TUNE,
  MIXER, PULSE, FILTER, DRIVE), ACID 2 (FILTER/ENV, WAVE/ACCENT), FM 2 (MODULATOR, TONE/DRIVE),
  GUITAR 1 (TONE/LEVEL). **SELECT** steps through them, stopping at the first and last; EDIT steps to the
  next page, then back to the pads; HOME returns to the pads. On these pages SELECT doesn't set the tempo.
  They fill the screen in the InfeKt style of the FX pages (no song / scene header): the page name in the red
  title band, the engine (MOOG, ACID, FM, GUITAR) and the bass preset under it, then K1-K4 as knobs in a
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
- **Storage:** song images are "GKS3": name, every sound setting (the 266 `gke_fields` values,
  as int32) and the patterns as lists of used cells. They must fit 2 sectors; edits that would
  not fit are refused. The firmware still reads "GKS2" and "GKS1" images (64-step patterns on
  one grid) and moves their notes onto cells exactly; older songs load with their presets.
- **Full settings over SysEx:** cmd 0B sets every sound setting from the web app; cmd 0C reads
  them back (answered in 0D parts). See `SYSEX.md`.
- **Presets:** `node tools/gke_presets.mjs` regenerates `app/gke_presets.inc` from the web app.

# Groove Keystone firmware for the M-VAVE FM-1

Built from this branch (`gk-sd`). One drum kit of 8 sounds in the standard layout (kick, snare, closed hat, open hat,
floor tom, high tom, crash, ride), plus the 808 and 909 engines.

| File | What it is |
|---|---|
| `GK-STANDARD.fwsc` | The normal build. The STANDARD kit plays the sample bank the GK app sends (SEND KIT SAMPLES: one kit of 8 sounds). |
| `GK-Workbench.html` | M-VAVE's Workbench page with the GK firmware inside: open it in Chrome to play, edit projects and update the FM-1 over USB. |
| `GK-STANDARD-SD.fwsc` | The same with the m-card's microSD: kits, bass sample sets and songs come from the card. It ignores the bank the GK app sends; with no kit on the card the drums are synthesized and cost much more CPU. |

CPU (2026-12-09): the drum voices render mono with pan, compressor and sends once per lane, and the track strips run
stage by stage over each block. A busy song (8 drum lanes, bass, reverb) peaks at 78% of the audio block instead of
89%, with no overruns; the sound is the same.

Pages (2026-12-09): the bass keyboard (HOME 2nd press) takes the whole screen, with a live scope of the bass above
a shorter keyboard starting on F1; the MIXER shows the 8 drum lanes and a new DRUM GROUP + BASS page (HOME 5th press)
has the two track faders, both full screen.

Drums (2026-12-09): each drum lane has an ADSR envelope (DECAY falls to SUSTAIN; RELEASE starts when the key, MIDI
note or sequencer step ends) and, on its second ENV page, PITCH and a three-band tone (a −4 dB low shelf, a +4 dB bell,
a −4 dB high shelf, each knob choosing its frequency). SELECT walks the lanes' two pages. The LFO button opens the bass
FILTER first. Every page's title is in the same type. Older songs sound as they did.

Flash with M-Flasher. On macOS its command is inside the app, and the unit first needs download mode (from the repo:
`./build/ab/sk send`, then within ~30 s
`/Applications/M-Flasher.app/Contents/MacOS/M-Flasher firmware --restart --yes release/GK-STANDARD.fwsc`). The sample bank and the songs on the unit
stay in place; songs from the 16-lane firmware are converted by role when loaded (clap, rim, shaker… dropped).
Resend the kit (SEND KIT SAMPLES) after flashing so each sound gets its full length.

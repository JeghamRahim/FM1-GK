# Groove Keystone firmware for the M-VAVE FM-1

English · [简体中文](README.zh-CN.md)

Groove Keystone (GK) turns the M-VAVE FM-1 into a drum-and-bass groovebox that plays the songs of the Groove Keystone
web app. It is a fork of M-VAVE's open firmware ([m-vave/fm1_open](https://github.com/m-vave/fm1_open), V14): the
board support (keys, knobs, screen, MIDI, Flash, audio out) comes from there, while the sound engine, sequencer and
pages are GK's own. The FM-1's original instruments (the DX7 library, the 8 tracks, the official pages) are not part
of this firmware.

## What it does

- **Drums:** one kit of 8 sounds in the standard layout (kick, snare, closed hat, open hat, floor tom, high tom, crash,
  ride), sampled (sent from the web app, or from the microSD card) or synthesized (808 and 909 engines). Each lane has
  level, pan, an ADSR envelope, pitch, a three-band tone (low shelf, bell, high shelf), its FX sends, and the kick and
  snare a compressor.
- **Bass:** the web app's 22 disco-engine presets (the disco file's 8, the 8 GM basses, 6 plucked electric styles) and
  the SD card's sampled basses, with an envelope, a resonant filter, an LFO and an arpeggiator.
- **Tracks and FX:** drum and bass tracks with EQ, high cut and FET-style compressors; reverb (hall, plate, room,
  gate), chorus and drive as sends; a master limiter.
- **Sequencer:** 2 scenes × 12 slots (intro, variations, fills, outro) played from the 16 white keys, with the web
  app's pad rules; a step grid and bass piano roll, triplets, swing, live recording with a click, copy and paste.
- **Songs:** a working song and 8 song slots in Flash, 8 user kits and 8 user basses; songs and settings travel to and
  from the web app over USB or Bluetooth MIDI (SysEx).
- **Pages:** pads, a bass keyboard with a live scope, a drum mixer, a group mixer, FX, EQ and compressor pages,
  envelope, LFO and filter pages, the synth's edit pages, global settings (MIDI, sync, Bluetooth, CPU meter).

The full guide is [docs/GK-FIRMWARE.md](docs/GK-FIRMWARE.md); the transfer format is [docs/SYSEX.md](docs/SYSEX.md).

## Flashing

Ready-made builds are in [release/](release/README.md): `GK-STANDARD.fwsc` (samples from the web app) and
`GK-STANDARD-SD.fwsc` (kits, bass samples and songs from the m-card's microSD). Flash them with M-Flasher, or open
`release/GK-Workbench.html` in Chrome and use **Device update**. Back up first; M-VAVE's Workbench can always put the
original V15 firmware back.

## Building

The firmware needs the **JieLi toolchain 2.5.3** (PI32v2 clang). It builds on Windows, or on a Mac through Wine with
`tools/Build-Mac.ps1`; see [Build](docs/GK-FIRMWARE.md#build-on-an-m1-mac) in the guide. Every build checks the
toolchain and the binary SDK against `sdk/manifest.json`. Host tests: `sh tests/gk/run.sh`, `sh tests/sd/run.sh`,
`sh tests/bass/run.sh`.

## License

The application code is [GPLv3 with the FM1 SDK linking exception](LICENSE.md). M-VAVE's device SDK is supplied as a
binary with separate terms. Keep the [SDK terms, third-party licences and contributor notices](THIRD_PARTY.md) when
distributing builds, and publish the matching source with any `.fwsc` you share.

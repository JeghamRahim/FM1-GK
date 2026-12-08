# Groove Keystone web app

`groove-keystone.html` is the Groove Keystone drum and bass app: it plays in the browser and sends songs, patterns
and drum kit samples to an FM-1 running the GK firmware (see `../docs/SYSEX.md` and `../docs/GK-FIRMWARE.md`).

Start it with `Start Groove Keystone.command` (macOS: serves this folder at http://localhost:8765 and opens Chrome),
or any local web server. Use Chrome or Edge: sending to the FM-1 needs Web MIDI with SysEx.

`samples/`: drums from the Sonic Pi sample library (CC0), basses from the FluidR3_GM SoundFont (CC BY 3.0), see
`samples/CREDITS.txt`.

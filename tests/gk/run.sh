#!/bin/sh
# Groove Keystone: the standard kit's 8 drum lanes, songs and files on the card, the web app's SysEx, kit files. Host tests.
#   tests/gk/run.sh            (Node, if installed, runs the web app's part: tests/gk/web.mjs)
set -e
cd "$(dirname "$0")/../.."
F="$PWD"; T="$F/tests/gk"; out="${TMPDIR:-/tmp}/gk_tests"; mkdir -p "$out"
html="$F/../../groove-keystone.html"
build() { cc -std=gnu11 -O1 -w -fsanitize=address -fno-omit-frame-pointer -DFM1_HOST_TEST=1 -DFM1_OPEN_WEB=1 '-DGKC="app/gk.c"' \
              -I. -Iapp -Isdk/include -Iapp/synth -I"$out" -o "$out/$1" "$T/$1.c" "$T/stubs.c" app/gke.c web/synth/sea_decode.c -lm; }
gunzip -c "$T/old_song.bin.gz" > "$out/old_song.bin"
for t in card_names card_lists card_files; do build $t; "$out/$t"; done
build old_song; "$out/old_song" "$out/old_song.bin"
# the kit files: gkkit (the standard kit's 8 sounds, a version 2 bank) and the web app's kit builder, as the firmware checks them
cc -O1 -DFM1_AUDIO_DATA= -Iapp -Isdk/include -o "$out/gkk_check" "$T/gkk_check.c" web/synth/sea_decode.c
cc -O2 -Isdk/include -Iapp -o "$out/gkkit" tools/kits/gkkit.c
python3 - "$out" <<'EOF'
import math, struct, sys, random
random.seed(1)
for i in range(8):
    n = int(32000 * (0.15 + 0.2 * i)); x = []
    for k in range(n):
        e = math.exp(-k / (n / 4)); v = math.sin(k * 2 * math.pi * (50 + 30 * i) / 32000) if i % 2 == 0 else random.uniform(-1, 1)
        x.append(int(v * e * 20000))
    d = struct.pack('<%dh' % n, *x)
    open('%s/s%d.wav' % (sys.argv[1], i), 'wb').write(b'RIFF' + struct.pack('<I', 36 + len(d)) + b'WAVEfmt ' + struct.pack('<IHHIIHH', 16, 1, 1, 32000, 64000, 2, 16) + b'data' + struct.pack('<I', len(d)) + d)
EOF
"$out/gkkit" "$out/K8.GKK" "TEST 8" $(for i in $(seq 0 7); do printf '%s ' "$out/s$i.wav"; done) >/dev/null
"$out/gkk_check" "$out/K8.GKK" > "$out/K8.txt"; tail -1 "$out/K8.txt"
test "$(grep -c '^pad' "$out/K8.txt")" = 8
python3 -c 'import sys,struct; assert struct.unpack("<I", open(sys.argv[1],"rb").read(8)[4:])[0] == 2' "$out/K8.GKK"
if command -v node >/dev/null 2>&1 && [ -f "$html" ]; then
    node "$T/web.mjs" "$html" "$out"
    "$out/gkk_check" "$out/web.gkk" > "$out/web.txt"; tail -1 "$out/web.txt"
    # the web app's SEA decoder (OPEN .GKK, AS ON FM-1) = the firmware's
    grep '^pad' "$out/web.txt" | awk '{print "pad", $2, $NF}' | diff - "$out/web.gkk.txt" && echo "web kit: its decode = the firmware's: ok"
    build web_sysex; "$out/web_sysex"
else
    echo "web app: skipped (needs Node and $html)"
fi
# the audio engine: 24 s rendered (the STANDARD kit with a made-up bank, 808, 909, bass, every effect); with
# GKE_REF=path/to/an/older/gke.c, the same rendered by that engine too and the two compared (a faster engine must sound
# the same: the difference under -80 dB)
eng() { cc -std=gnu11 -O2 -w -DFM1_HOST_TEST=1 -DFM1_OPEN_WEB=1 -I. -Iapp -Isdk/include -Iapp/synth -o "$out/$1" "$T/engine_render.c" "$T/stubs.c" "$2" web/synth/sea_decode.c -lm; }
eng engine_render app/gke.c; printf 'engine:'; "$out/engine_render" "$out/engine.raw"
if [ -n "${GKE_REF:-}" ]; then
    eng engine_ref "$GKE_REF"; "$out/engine_ref" "$out/engine_ref.raw" > /dev/null
    cc -O2 -o "$out/engine_diff" "$T/engine_diff.c" -lm; "$out/engine_diff" "$out/engine_ref.raw" "$out/engine.raw"
fi
# the boot-loop guard's download mode, in the last firmware built (tools/Build-Mac.ps1), if any
if [ -f build/dx7/sdk.elf ] && [ -f build/dx7/sdk.map ]; then python3 -I "$T/guard_check.py" build/dx7/sdk.elf build/dx7/sdk.map; fi
echo "gk: ok"

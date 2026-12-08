#!/bin/sh
# Groove Keystone: 16 drum lanes, songs and files on the card, the web app's SysEx, kit files. Host tests.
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
# the kit files: gkkit (16 sounds, and 8: lanes 9-16 silent) and the web app's kit builder, as the firmware checks them
cc -O1 -DFM1_AUDIO_DATA= -Iapp -Isdk/include -o "$out/gkk_check" "$T/gkk_check.c" web/synth/sea_decode.c
cc -O2 -Isdk/include -Iapp -o "$out/gkkit" tools/kits/gkkit.c
python3 - "$out" <<'EOF'
import math, struct, sys, random
random.seed(1)
for i in range(16):
    n = int(32000 * (0.15 + 0.2 * i)); x = []
    for k in range(n):
        e = math.exp(-k / (n / 4)); v = math.sin(k * 2 * math.pi * (50 + 30 * i) / 32000) if i % 2 == 0 else random.uniform(-1, 1)
        x.append(int(v * e * 20000))
    d = struct.pack('<%dh' % n, *x)
    open('%s/s%d.wav' % (sys.argv[1], i), 'wb').write(b'RIFF' + struct.pack('<I', 36 + len(d)) + b'WAVEfmt ' + struct.pack('<IHHIIHH', 16, 1, 1, 32000, 64000, 2, 16) + b'data' + struct.pack('<I', len(d)) + d)
EOF
"$out/gkkit" "$out/K16.GKK" "TEST 16" $(for i in $(seq 0 15); do printf '%s ' "$out/s$i.wav"; done) >/dev/null
"$out/gkk_check" "$out/K16.GKK" | tail -1
"$out/gkkit" "$out/K8.GKK" "TEST 8" $(for i in $(seq 0 7); do printf '%s ' "$out/s$i.wav"; done) >/dev/null
"$out/gkk_check" "$out/K8.GKK" > "$out/K8.txt"; tail -1 "$out/K8.txt"
test "$(grep -c '^pad' "$out/K8.txt")" = 8
if command -v node >/dev/null 2>&1 && [ -f "$html" ]; then
    node "$T/web.mjs" "$html" "$out"
    "$out/gkk_check" "$out/web.gkk" > "$out/web.txt"; tail -1 "$out/web.txt"
    # the web app's SEA decoder (OPEN .GKK, AS ON FM-1) = the firmware's
    grep '^pad' "$out/web.txt" | awk '{print "pad", $2, $NF}' | diff - "$out/web.gkk.txt" && echo "web kit: its decode = the firmware's: ok"
    build web_sysex; "$out/web_sysex"
else
    echo "web app: skipped (needs Node and $html)"
fi
# the boot-loop guard's download mode, in the last firmware built (tools/Build-Mac.ps1), if any
if [ -f build/dx7/sdk.elf ] && [ -f build/dx7/sdk.map ]; then python3 -I "$T/guard_check.py" build/dx7/sdk.elf build/dx7/sdk.map; fi
echo "gk: ok"

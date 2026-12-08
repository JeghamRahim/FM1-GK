#!/bin/sh
# Groove Keystone: the sampled guitar basses on the host (tests/bass/bass_test.c), against fm1-base's modelled card.
#   tests/bass/run.sh
set -e
cd "$(dirname "$0")/../.."
dir="${TMPDIR:-/tmp}/gk_bass_test"
mkdir -p "$dir"
cc -std=c99 -O2 -Wall -Isdk/include -Iapp -o "$dir/gkbass" tools/bass/gkbass.c
cc -std=c99 -O2 -Wall -Isdk/include -Iapp -o "$dir/gkkit" tools/kits/gkkit.c
cc -std=c99 -O1 -Wall -Wextra -Wno-unused-function -Wno-unused-parameter -Wno-sign-compare \
   -Isdk/include -Iapp -Iapp/board -Iapp/synth -Ithird_party/sd/tests -o "$dir/bass_test" tests/bass/bass_test.c web/synth/sea_decode.c -lm
"$dir/bass_test" "$dir/gkbass" "$dir" "$dir/gkkit"

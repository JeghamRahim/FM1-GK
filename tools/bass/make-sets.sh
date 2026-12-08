#!/bin/sh
# Groove Keystone: the guitar basses' sample sets for the m-card's card, GK/BASS/*.GKB (app/bass_smp.h), from the
# FluidR3_GM bass samples (CC BY 3.0, Frank Wen) the web app plays. macOS (afconvert).
#   tools/bass/make-sets.sh [SAMPLES_DIR] [OUT_DIR]
# defaults: ../../samples/bass (next to the firmware tree), build/sd/GK/BASS. Copy GK/ to the card's top level.
set -e
cd "$(dirname "$0")/../.."
src="${1:-../../samples/bass}"
out="${2:-build/sd/GK/BASS}"
tmp="${TMPDIR:-/tmp}/gkbass.$$"
mkdir -p "$out" "$tmp"
trap 'rm -rf "$tmp"' EXIT
cc -O2 -std=c99 -Wall -Isdk/include -Iapp -o "$tmp/gkbass" tools/bass/gkbass.c
set_of() {   # FILE NAME DIR
    args=""
    for n in C1:24 Eb1:27 Gb1:30 A1:33 C2:36 Eb2:39 Gb2:42 A2:45 C3:48 Eb3:51 Gb3:54 A3:57 C4:60; do
        name=${n%%:*}; midi=${n##*:}
        [ -f "$src/$3/$name.mp3" ] || continue
        afconvert -f WAVE -d LEI16@32000 -c 1 "$src/$3/$name.mp3" "$tmp/$3_$name.wav"
        args="$args $midi:$tmp/$3_$name.wav"
    done
    "$tmp/gkbass" "$out/$1.GKB" "$2" $args
}
set_of FINGER "FINGER BASS" electric_bass_finger
set_of PICK "PICK BASS" electric_bass_pick
set_of SLAP1 "SLAP BASS" slap_bass_1
set_of SLAP2 "SLAP BASS 2" slap_bass_2
set_of FRETLESS "FRETLESS" fretless_bass
set_of UPRIGHT "UPRIGHT" acoustic_bass

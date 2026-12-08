#!/bin/sh
# Groove Keystone: the recorded drum kits for the m-card's card, GK/DRUMS/*.GKK (app/samples.c), from the Sonic Pi
# drum samples (CC0) the web app plays: its POP, EDM, FUNK and LO-FI kits' kick, snare, closed hat, open hat,
# clap, low tom, high tom and crash. macOS (afconvert).
#   tools/kits/make-kits.sh [SAMPLES_DIR] [OUT_DIR]
# defaults: ../../samples/drums (next to the firmware tree), build/sd/GK/DRUMS. Copy GK/ to the card's top level.
set -e
cd "$(dirname "$0")/../.."
src="${1:-../../samples/drums}"
out="${2:-build/sd/GK/DRUMS}"
tmp="${TMPDIR:-/tmp}/gkkit.$$"
mkdir -p "$out" "$tmp"
# the card's other GK folders (app/bass_sd.h), made empty here so the card has the whole layout
for d in BASS SONGS PRESETS SEQS; do mkdir -p "$out/../$d"; done
trap 'rm -rf "$tmp"' EXIT
cc -O2 -std=c99 -Wall -Isdk/include -Iapp -o "$tmp/gkkit" tools/kits/gkkit.c
kit() {   # FILE NAME then 8 sounds, each NAME or RATE@NAME
    file=$1 name=$2; shift 2
    args=""
    for s in "$@"; do
        case $s in *@*) rate=${s%%@*}@ snd=${s#*@} ;; *) rate= snd=$s ;; esac
        [ -f "$tmp/$snd.wav" ] || afconvert -f WAVE -d LEI16@32000 -c 1 "$src/$snd.flac" "$tmp/$snd.wav"
        args="$args $rate$tmp/$snd.wav"
    done
    "$tmp/gkkit" "$out/$file.GKK" "$name" $args
}
kit POP POP drum_bass_hard drum_snare_hard drum_cymbal_closed drum_cymbal_open perc_snap drum_tom_lo_hard drum_tom_hi_hard drum_splash_hard
kit EDM EDM bd_haus sn_dolf hat_snap 1.1@drum_cymbal_open perc_snap2 0.8@elec_fuzz_tom 1.26@elec_fuzz_tom elec_cymbal
kit FUNK FUNK bd_jazz drum_snare_hard drum_cymbal_closed drum_cymbal_open perc_snap drum_tom_lo_soft drum_tom_hi_soft drum_cymbal_soft
kit LOFI LO-FI bd_boom sn_dub hat_snap drum_cymbal_open perc_snap 0.9@drum_tom_lo_soft 0.9@drum_tom_hi_soft drum_cymbal_soft

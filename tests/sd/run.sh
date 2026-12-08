#!/bin/sh
# Groove Keystone: the SD card glue on the host (tests/sd/gk_sd_test.c), against fm1-base's modelled card.
#   tests/sd/run.sh
set -e
cd "$(dirname "$0")/../.."
out="${TMPDIR:-/tmp}/gk_sd_test"
cc -std=c99 -O1 -Wall -Wextra -Wno-unused-function -Wno-unused-parameter -Wno-sign-compare \
   -Iapp/board -Ithird_party/sd/tests -o "$out" tests/sd/gk_sd_test.c
"$out"

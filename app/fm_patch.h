/* SPDX-License-Identifier: GPL-3.0-only WITH GPL-3.0-linking-exception */
#ifndef FM1_FM_PATCH_H
#define FM1_FM_PATCH_H
#include "engine.h"
enum { FM1_FM_PROGRAMS = 128 };
/* The engine's DX7 hooks: MIDI programs 0..127 (all INIT VOICE in Groove Keystone). */
FM1_DSP_CODE void groove_fm_program(uint8_t patch[156], unsigned program);
void groove_fm_library_init(void);
#endif

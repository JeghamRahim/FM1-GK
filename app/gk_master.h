/* SPDX-License-Identifier: GPL-3.0-only WITH GPL-3.0-linking-exception
 * Groove Keystone master bus: a stereo chorus, a 4-band EQ with high cut and a compressor on
 * the FM1's final stereo mix (the engine gives the APP no per-track audio).
 * The control task edits settings; the audio interrupt only reads a
 * published coefficient set, so no locks are needed. */
#ifndef FM1_GK_MASTER_H
#define FM1_GK_MASTER_H
#include <stdint.h>
#include "fm1.h"

enum { GK_EQ_BANDS = 4, GK_EQ_DB = 12, GK_FREQ_STEPS = 21, GK_RATIOS = 8, GK_TIMES = 12 };
struct gk_master {
    int8_t eq_db[GK_EQ_BANDS];     /* -12..+12 dB: low shelf, low-mid, high-mid, high shelf */
    uint8_t eq_f[GK_EQ_BANDS];     /* 0..20: frequency steps (1/6 octave) per band; band 3 = high cut, 20 = off */
    int8_t threshold;              /* -40..0 dB */
    uint8_t ratio;                 /* 0 = OFF, 1..7 = 1.5:1 .. 20:1 */
    uint8_t attack, release;       /* 0..11 time steps */
};
/* Stereo chorus (as the web app's): two delay taps around `delay` ms, swept
 * in opposite directions by a sine LFO, added to the dry mix. Runs first. */
struct gk_chorus {
    uint8_t rate;                  /* 1..100: LFO rate in 0.05 Hz steps */
    uint8_t depth;                 /* 0..100: sweep, % of +-6 ms */
    uint8_t mix;                   /* 0..100: wet level, 0 = off */
    uint8_t delay;                 /* 5..25 ms centre delay */
};
void gk_master_defaults(struct gk_master *m);
void gk_chorus_defaults(struct gk_chorus *c);
void gk_chorus_set(const struct gk_chorus *c);
void gk_chorus_get(struct gk_chorus *c);
/* Control task: clamp, compute coefficients and publish them to the audio. */
void gk_master_set(const struct gk_master *m);
void gk_master_get(struct gk_master *m);
/* Control task, often: hands a pending change to the audio. */
void gk_master_poll(void);
/* Display helpers. */
unsigned gk_master_freq_hz(unsigned band, unsigned step);
unsigned gk_master_ratio_x10(unsigned ratio);
unsigned gk_master_attack_ms10(unsigned step);   /* tenths of a millisecond */
unsigned gk_master_release_ms(unsigned step);
unsigned gk_master_reduction_db(void);            /* current gain reduction, dB */
/* Audio interrupt: process one block of FM1_BLOCK_WORDS Q23 samples in place. */
FM1_AUDIO_CODE void gk_master_process(int32_t *pcm);
#endif

/* SPDX-License-Identifier: GPL-3.0-only WITH GPL-3.0-linking-exception */
/* Groove Keystone host test (tests/gk/run.sh): the audio engine (app/gke.c) rendering 24 s, for checking that a faster
 * engine sounds the same. The STANDARD kit with a made-up sample bank (8 s), the 808 kit (8 s), the 909 kit (8 s), all
 * 8 lanes playing with their own pans, kick/snare compressors on, reverb, delay and drive sends, the drum and bass
 * strips' EQ and compressors on, the bass playing a line (DISCO, then P-FUNK RUBBER, then DISCO). Writes the output (int32 stereo, as the FM-1
 * gets it) to OUT and prints its RMS per 4 s; compare two engines' files with engine_diff.
 *   engine_render OUT.raw [BYPASS]   (BYPASS: GKE_BYPASS_* mask, a stage off to time the rest) */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <time.h>
#include "gke.h"
#define FM1_AUDIO_DATA
#include "gke_dqt.inc"
#include "../../web/synth/sea_encode.h"

static struct gk_pattern pats[GK_SCENES][GK_SLOTS];
static struct gke_sound snd;
static uint8_t *bank[GK_LANES]; static uint32_t bytes[GK_LANES], frames[GK_LANES];

static void make_bank(void)
{
    for (unsigned l = 0; l < GK_LANES; ++l) {   /* each lane: a tone or noise with a decay, 0.2-1.6 s */
        unsigned n = (unsigned)(44100 * (0.2 + 0.2 * l)); int16_t *x = malloc(n * 2); uint32_t s = 12345 + l;
        for (unsigned k = 0; k < n; ++k) {
            double e = exp(-(double)k / (n / 4.0)), v;
            if (l % 2 == 0) v = sin(k * 2 * M_PI * (55.0 * (l + 1)) / 44100.0);
            else { s = s * 1103515245u + 12345u; v = ((s >> 9) & 0xffff) / 32768.0 - 1.0; }
            x[k] = (int16_t)(v * e * 22000);
        }
        bank[l] = fm1_sea_encode(x, n, gke_dqt); frames[l] = n; bytes[l] = (n + 319) / 320 * 228; free(x);
    }
}
static void setup(unsigned kit, unsigned bass)
{
    gke_kit_load(&snd, kit);
    gke_bass_load(&snd, bass);
    for (unsigned l = 0; l < GK_LANES; ++l) {
        struct gke_lane *L = &snd.lane[l];
        L->pan = -0.7f + 0.2f * (float)l; L->level = 0.6f + 0.05f * (float)l;
        L->send[GKE_FX_REVERB] = 0.1f + 0.05f * (float)l;   /* (the dry lanes: the engine keeps them at 0) */
        L->send[GKE_FX_DELAY] = l == 1 || l == 5 ? 0.2f : 0;
        L->send[GKE_FX_DIST] = l == 0 ? 0.3f : 0;
        L->send[GKE_FX_CHORUS] = 0.2f;                        /* (the engine keeps every lane's at 0) */
        if (l < 2) L->comp = (struct gke_comp){1, -20, 6, 0.001f, 0.12f};
    }
    snd.drums.eq[0] = (struct gke_eq){100, 4, 0.7f, 0}; snd.drums.eq[2] = (struct gke_eq){2500, -3, 1.0f, 0};
    snd.drums.comp = (struct gke_comp){1, -14, 4, 0.003f, 0.12f};
    snd.bass.eq[1] = (struct gke_eq){400, 3, 1.0f, 0}; snd.bass.comp = (struct gke_comp){1, -16, 4, 0.002f, 0.1f};
    snd.bsend[GKE_FX_REVERB] = 0.1f; snd.bsend[GKE_FX_CHORUS] = 0.3f;
    for (unsigned f = 0; f < GKE_FX; ++f) { snd.fx[f].on = 1; if (snd.fx[f].p[2] < 0.2f) snd.fx[f].p[2] = 0.4f; }
    gke_publish(&snd);
}
int main(int argc, char **argv)
{
    if (argc < 2) { fprintf(stderr, "usage: engine_render OUT.raw [BYPASS]\n"); return 2; }
    if (argc > 2) gke_debug_bypass = (uint8_t)atoi(argv[2]);   /* GKE_BYPASS_*: a stage off, to see its share */
    FILE *o = fopen(argv[1], "wb"); if (!o) { perror(argv[1]); return 1; }
    make_bank();
    gke_init((const struct gk_pattern (*)[GK_SLOTS])pats);
    gke_defaults(&snd);
    gke_samples_bind((const uint8_t *const *)bank, bytes, frames);
    static const uint8_t line[8] = {36, 36, 48, 36, 43, 36, 46, 48};
    static int32_t out[FM1_BLOCK_FRAMES * 2];
    const unsigned blocks = 24U * 44100U / FM1_BLOCK_FRAMES, part = blocks / 3U, step = 44100U / 8U / FM1_BLOCK_FRAMES;   /* 16ths at 120 BPM */
    double sum = 0, ns = 0; unsigned n = 0;
    for (unsigned b = 0; b < blocks; ++b) {
        if (b % part == 0) setup(b / part, b / part == 1 ? 3U : 0U);   /* 3: P-FUNK RUBBER */
        if (b % step == 0) {
            unsigned s = b / step;
            if (s % 4 == 0) gke_drum_hit(0, 110);
            if (s % 8 == 4) gke_drum_hit(1, 100);
            gke_drum_hit(s % 4 == 2 ? 3U : 2U, 70U + 10U * (s % 3U));
            if (s % 16 == 14) { gke_drum_hit(4, 90); gke_drum_hit(5, 90); }
            if (s % 32 == 0) gke_drum_hit(6, 100);
            if (s % 2 == 1) gke_drum_hit(7, 60);
            if (s % 2 == 0) gke_bass_note(line[(s / 2) % 8], 100); else gke_bass_note(line[(s / 2) % 8], 0);
        }
        struct timespec t0, t1; clock_gettime(CLOCK_MONOTONIC, &t0);
        gke_render(out);
        clock_gettime(CLOCK_MONOTONIC, &t1); ns += (t1.tv_sec - t0.tv_sec) * 1e9 + (t1.tv_nsec - t0.tv_nsec);
        fwrite(out, sizeof out, 1, o);
        for (unsigned k = 0; k < FM1_BLOCK_FRAMES * 2; ++k) { double v = out[k] / 8388608.0; sum += v * v; }
        n += FM1_BLOCK_FRAMES * 2;
        if ((b + 1) % (blocks / 6U) == 0) { printf(" %.1f", 10 * log10(sum / n + 1e-20)); sum = 0; n = 0; }
    }
    printf(" dB RMS per 4 s; host %.2f us a block (2.9 ms each)\n", ns / blocks / 1000.0);
    fclose(o);
    return 0;
}

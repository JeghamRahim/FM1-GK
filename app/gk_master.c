/* SPDX-License-Identifier: GPL-3.0-only WITH GPL-3.0-linking-exception
 * Groove Keystone master EQ + compressor. See gk_master.h. */
#include "gk_master.h"
#include "fm1_block.h"
#include <string.h>

#define GK_PI 3.14159265358979f
#define GK_FS 44100.0f
#define GK_INLINE static inline __attribute__((always_inline))

/* ---------------------------------------------------------------- math
 * The FM1 C library has no libm. Small approximations, accurate enough
 * for filter design and dB conversion (errors well below 0.01 dB). */
GK_INLINE float gk_exp2(float x)
{
    if (x < -60.0f) x = -60.0f;
    if (x > 60.0f) x = 60.0f;
    int n = (int)(x + (x < 0 ? -0.5f : 0.5f));
    float a = (x - (float)n) * 0.6931471805599453f;
    float p = 1.0f + a * (1.0f + a * (0.5f + a * (1.0f / 6 + a * (1.0f / 24 + a * (1.0f / 120 + a / 720)))));
    union { uint32_t u; float f; } scale = {(uint32_t)(n + 127) << 23};
    return p * scale.f;
}
GK_INLINE float gk_log2(float x)
{
    if (x < 1e-30f) x = 1e-30f;
    union { float f; uint32_t u; } v = {x};
    int e = (int)(v.u >> 23) - 127; v.u = (v.u & 0x7fffffU) | 0x3f800000U;
    float m = v.f;
    if (m > 1.41421356f) { m *= 0.5f; ++e; }
    float z = (m - 1) / (m + 1), q = z * z;
    return (float)e + 2.8853900817779268f * z * (1 + q * (1.0f / 3 + q * (1.0f / 5 + q * (1.0f / 7 + q / 9))));
}
static FM1_AUDIO_CODE float gk_sin(float x)
{
    /* x in [0, pi]: fold to [-pi/2, pi/2], then a Taylor series. */
    if (x > GK_PI * 0.5f) x = GK_PI - x;
    float q = x * x;
    return x * (1.0f + q * (-1.0f / 6 + q * (1.0f / 120 + q * (-1.0f / 5040 + q * (1.0f / 362880)))));
}
static FM1_AUDIO_CODE float gk_cos(float x) { return x <= GK_PI * 0.5f ? gk_sin(GK_PI * 0.5f - x) : -gk_sin(x - GK_PI * 0.5f); }
static FM1_AUDIO_CODE float gk_sqrt(float x) { return x > 0 ? gk_exp2(0.5f * gk_log2(x)) : 0; }
#define DB_TO_LOG2 0.16609640474f   /* 1/6.0206: dB -> log2 of amplitude */

/* ------------------------------------------------------------- tables
 * FM1_AUDIO_DATA: audio code reads them while Flash may be programmed. */
static const FM1_AUDIO_DATA uint8_t ratio_x10[GK_RATIOS] = {10, 15, 20, 30, 40, 60, 100, 200};
static const FM1_AUDIO_DATA uint16_t attack_ms10[GK_TIMES] = {1, 3, 10, 20, 50, 100, 200, 300, 500, 800, 1200, 2000};
static const FM1_AUDIO_DATA uint16_t release_ms[GK_TIMES] = {20, 40, 60, 80, 120, 160, 250, 350, 500, 700, 1000, 1500};
/* Band frequencies: base * 2^(step/6). Band 3 is the high cut. */
static const FM1_AUDIO_DATA uint16_t band_base[GK_EQ_BANDS] = {40, 100, 1000, 2000};
enum { HIGH_SHELF_HZ = 8000 };
/* 2^(n/6) x 1000, so the control task needs no float. */
static const uint16_t sixth[6] = {1000, 1122, 1260, 1414, 1587, 1782};
unsigned gk_master_freq_hz(unsigned band, unsigned step)
{
    if (band >= GK_EQ_BANDS || step >= GK_FREQ_STEPS) return 0;
    return ((band_base[band] * sixth[step % 6] << (step / 6)) + 500) / 1000;
}
unsigned gk_master_ratio_x10(unsigned r) { return r < GK_RATIOS ? ratio_x10[r] : 10; }
unsigned gk_master_attack_ms10(unsigned s) { return s < GK_TIMES ? attack_ms10[s] : 0; }
unsigned gk_master_release_ms(unsigned s) { return s < GK_TIMES ? release_ms[s] : 0; }

/* ------------------------------------------------------------ control
 * The control task only copies integer settings. The audio interrupt
 * designs the filters itself when the settings change, so float math
 * stays in audio code (as with the 303). Two settings buffers: control
 * writes the one audio is not reading and flips only after audio has
 * picked up the previous flip. */
/* Defaults (also FLAT / OFF presets) from boot, before any record is loaded. */
#define GK_MASTER_DEFAULTS {{0, 0, 0, 0}, {6, 12, 8, GK_FREQ_STEPS - 1}, -12, 0, 4, 6}
static struct gk_master settings = GK_MASTER_DEFAULTS, shared[2] = {GK_MASTER_DEFAULTS, GK_MASTER_DEFAULTS};
static volatile unsigned live, seen;
static unsigned pending;
static volatile int reduction;

void gk_master_defaults(struct gk_master *m)
{
    static const struct gk_master defaults = GK_MASTER_DEFAULTS;
    *m = defaults;
}
void gk_master_poll(void)
{
    if (!pending || seen != live) return;
    unsigned next = live ^ 1U;
    shared[next] = settings;
    __asm__ volatile("" ::: "memory");
    live = next;
    pending = 0;
}
void gk_master_set(const struct gk_master *m)
{
    settings = *m;
    for (unsigned b = 0; b < GK_EQ_BANDS; ++b) {
        if (settings.eq_db[b] > GK_EQ_DB) settings.eq_db[b] = GK_EQ_DB;
        if (settings.eq_db[b] < -GK_EQ_DB) settings.eq_db[b] = -GK_EQ_DB;
        if (settings.eq_f[b] >= GK_FREQ_STEPS) settings.eq_f[b] = GK_FREQ_STEPS - 1;
    }
    if (settings.threshold > 0) settings.threshold = 0;
    if (settings.threshold < -40) settings.threshold = -40;
    if (settings.ratio >= GK_RATIOS) settings.ratio = GK_RATIOS - 1;
    if (settings.attack >= GK_TIMES) settings.attack = GK_TIMES - 1;
    if (settings.release >= GK_TIMES) settings.release = GK_TIMES - 1;
    pending = 1;
    gk_master_poll();
}
void gk_master_get(struct gk_master *m) { *m = settings; }
unsigned gk_master_reduction_db(void) { int r = reduction; return r > 0 ? (unsigned)r : 0; }

/* -------------------------------------------------------------- audio */
struct biquad { float b0, b1, b2, a1, a2; };
static struct biquad bands[GK_EQ_BANDS + 1];  /* 4 EQ bands + high cut */
static uint8_t on[GK_EQ_BANDS + 1], comp;
static float threshold, slope, makeup, attack, release;
static unsigned designed = ~0U;
static float z[GK_EQ_BANDS + 1][2][2];       /* TDF2 state per band and channel */
static float envelope = -120.0f, gain = 1.0f;

static FM1_AUDIO_CODE void design(struct biquad *q, unsigned kind, float hz, float db)
{
    /* RBJ cookbook. kind: 0 low shelf, 1 peak (Q 1), 2 high shelf, 3 low-pass (Q 0.707). */
    float w = 2.0f * GK_PI * hz / GK_FS, c = gk_cos(w), s = gk_sin(w);
    float A = gk_exp2(db / 40.0f * 3.321928f), b0, b1, b2, a0, a1, a2;
    if (kind == 1) {
        float al = s / 2.0f;
        b0 = 1 + al * A; b1 = -2 * c; b2 = 1 - al * A; a0 = 1 + al / A; a1 = -2 * c; a2 = 1 - al / A;
    } else if (kind == 3) {
        float al = s / (2.0f * 0.7071f);
        b0 = (1 - c) / 2; b1 = 1 - c; b2 = (1 - c) / 2; a0 = 1 + al; a1 = -2 * c; a2 = 1 - al;
    } else {
        float al = s / 2.0f * 1.41421356f, r = 2 * gk_sqrt(A) * al;
        if (kind == 0) {
            b0 = A * ((A + 1) - (A - 1) * c + r); b1 = 2 * A * ((A - 1) - (A + 1) * c); b2 = A * ((A + 1) - (A - 1) * c - r);
            a0 = (A + 1) + (A - 1) * c + r; a1 = -2 * ((A - 1) + (A + 1) * c); a2 = (A + 1) + (A - 1) * c - r;
        } else {
            b0 = A * ((A + 1) + (A - 1) * c + r); b1 = -2 * A * ((A - 1) + (A + 1) * c); b2 = A * ((A + 1) + (A - 1) * c - r);
            a0 = (A + 1) - (A - 1) * c + r; a1 = 2 * ((A - 1) - (A + 1) * c); a2 = (A + 1) - (A - 1) * c - r;
        }
    }
    q->b0 = b0 / a0; q->b1 = b1 / a0; q->b2 = b2 / a0; q->a1 = a1 / a0; q->a2 = a2 / a0;
}
static FM1_AUDIO_CODE void redesign(const struct gk_master *m)
{
    static const FM1_AUDIO_DATA uint8_t kinds[GK_EQ_BANDS] = {0, 1, 1, 2};
    for (unsigned b = 0; b <= GK_EQ_BANDS; ++b) {
        unsigned now = b < GK_EQ_BANDS ? m->eq_db[b] != 0 : m->eq_f[3] < GK_FREQ_STEPS - 1;
        if (now && !on[b]) z[b][0][0] = z[b][0][1] = z[b][1][0] = z[b][1][1] = 0;
        on[b] = (uint8_t)now;
        if (!now) continue;
        if (b == GK_EQ_BANDS) design(&bands[b], 3, (float)band_base[3] * gk_exp2((float)m->eq_f[3] / 6.0f), 0);
        else design(&bands[b], kinds[b], b == 3 ? (float)HIGH_SHELF_HZ : (float)band_base[b] * gk_exp2((float)m->eq_f[b] / 6.0f), (float)m->eq_db[b]);
    }
    comp = m->ratio > 0;
    float ratio = (float)ratio_x10[m->ratio] / 10.0f, block = (float)FM1_BLOCK_FRAMES / GK_FS;
    threshold = (float)m->threshold;
    slope = 1.0f - 1.0f / ratio;
    makeup = -threshold * slope * 0.5f;      /* auto makeup: half the reduction at 0 dBFS */
    attack = 1.0f - gk_exp2(-block / ((float)attack_ms10[m->attack] / 10000.0f) * 1.442695f);
    release = 1.0f - gk_exp2(-block / ((float)release_ms[m->release] / 1000.0f) * 1.442695f);
}
FM1_AUDIO_CODE void gk_master_process(int32_t *pcm)
{
    unsigned use = live;
    if (use != designed || seen != use) { redesign(&shared[use]); designed = use; seen = use; }
    unsigned any = comp;
    for (unsigned b = 0; b <= GK_EQ_BANDS; ++b) any |= on[b];
    if (!any && gain == 1.0f) { reduction = 0; return; }
    static float buffer[FM1_BLOCK_WORDS];
    float peak = 0;
    for (unsigned i = 0; i < FM1_BLOCK_WORDS; ++i) {
        float x = (float)pcm[i] * (1.0f / 8388608.0f);
        unsigned ch = i & 1U;
        for (unsigned b = 0; b <= GK_EQ_BANDS; ++b) {
            if (!on[b]) continue;
            const struct biquad *q = &bands[b];
            float *s = z[b][ch], y = q->b0 * x + s[0];
            s[0] = q->b1 * x - q->a1 * y + s[1];
            s[1] = q->b2 * x - q->a2 * y;
            x = y;
        }
        buffer[i] = x;
        float a = x < 0 ? -x : x;
        if (a > peak) peak = a;
    }
    /* Compressor: block peak detector, stereo-linked, 6 dB soft knee,
     * gain ramped across the block. */
    float target = 1.0f;
    if (comp) {
        float level = 6.0206f * gk_log2(peak);
        envelope += (level - envelope) * (level > envelope ? attack : release);
        float over = envelope - threshold, gr;
        if (over <= -3.0f) gr = 0;
        else if (over < 3.0f) gr = slope * (over + 3.0f) * (over + 3.0f) / 12.0f;
        else gr = slope * over;
        reduction = (int)(gr + 0.5f);
        target = gk_exp2((makeup - gr) * DB_TO_LOG2);
    } else { reduction = 0; envelope = -120.0f; }
    float step = (target - gain) / (float)FM1_BLOCK_FRAMES;
    for (unsigned i = 0; i < FM1_BLOCK_WORDS; i += 2) {
        gain += step;
        for (unsigned c = 0; c < 2; ++c) {
            float y = buffer[i + c] * gain * 8388608.0f;
            pcm[i + c] = y > 8388607.0f ? 8388607 : y < -8388608.0f ? -8388608 : (int32_t)y;
        }
    }
    gain = target;
}

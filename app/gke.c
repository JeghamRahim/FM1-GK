/* SPDX-License-Identifier: GPL-3.0-only WITH GPL-3.0-linking-exception
 * Groove Keystone engine. See gke.h. Every number below that shapes a sound
 * comes from groove-keystone.html; comments name the web app function. */
#include "gke.h"
#include "fm1_sea.h"
#include <string.h>
#ifndef FM1_OPEN_WEB
#include "fm1_device.h"
#define LOCK() uint32_t lock_state_ = fm1_device_irq_save()
#define UNLOCK() fm1_device_irq_restore(lock_state_)
#else
/* The same shape as the device's (a declaration), so the preview build catches what the device build would. */
#define LOCK() uint32_t lock_state_ = 0
#define UNLOCK() (void)lock_state_
#endif

#define FS 44100.0f
#define AC FM1_AUDIO_CODE
#define AD FM1_AUDIO_DATA
#define GI static inline __attribute__((always_inline))
/* The CPU's freed data-cache ways (28 KiB, the linker's cache_ram). The FM1 package
 * carries .cache_ram_data (copied there at boot), not a zero-filled section, so these
 * go in it as data; gke_init clears them as well. */
#ifndef FM1_OPEN_WEB
#define CACHE_RAM __attribute__((section(".app"), aligned(4)))
#else
#define CACHE_RAM
#endif
#define PI 3.14159265f
#define TAU 6.28318531f

#include "gke_presets.inc"
#include "gke_dqt.inc"

/* ------------------------------------------------------------------ math
 * No libm in audio code: small polynomial versions. */
GI float absf(float x) { return x < 0 ? -x : x; }
GI float minf(float a, float b) { return a < b ? a : b; }
GI float maxf(float a, float b) { return a > b ? a : b; }
GI float clampf(float x, float lo, float hi) { return x < lo ? lo : x > hi ? hi : x; }
GI float exp2f_(float x)
{
    if (x < -126.0f) return 0.0f;
    if (x > 126.0f) x = 126.0f;
    int n = (int)x; if ((float)n > x) --n;
    float a = (x - (float)n) * 0.69314718f;
    float p = 1.0f + a * (1.0f + a * (0.5f + a * (0.16666667f + a * (0.041666668f + a * 0.0083333338f))));
    union { uint32_t u; float f; } s = {(uint32_t)(n + 127) << 23};
    return p * s.f;
}
GI float expf_(float x) { return exp2f_(x * 1.44269504f); }
GI float log2f_(float x)
{
    if (x <= 1e-30f) return -100.0f;
    union { float f; uint32_t u; } v = {x};
    int e = (int)((v.u >> 23) & 255U) - 127;
    v.u = (v.u & 0x7fffffU) | 0x3f800000U;
    float m = v.f, z = (m - 1.0f) / (m + 1.0f), q = z * z;
    return (float)e + 2.88539008f * z * (1.0f + q * (0.33333333f + q * (0.2f + q * (0.14285714f + q * 0.11111111f))));
}
GI float db2lin(float db) { return exp2f_(db * 0.166096405f); }
GI float lin2db(float x) { return log2f_(x) * 6.02059991f; }
GI float sinf_(float x)
{
    float k = x * 0.159154943f;
    int n = (int)(k + (k >= 0 ? 0.5f : -0.5f));
    x -= (float)n * TAU;
    if (x > 1.57079633f) x = PI - x; else if (x < -1.57079633f) x = -PI - x;
    float x2 = x * x;
    return x * (1.0f + x2 * (-0.166666667f + x2 * (0.00833333310f + x2 * (-0.000198408741f + x2 * 2.75255616e-6f))));
}
GI float cosf_(float x) { return sinf_(x + 1.57079633f); }
GI float tanhf_(float x)
{
    if (x > 4.97f) return 1.0f;
    if (x < -4.97f) return -1.0f;
    float x2 = x * x;
    return x * (135135.0f + x2 * (17325.0f + x2 * (378.0f + x2))) / (135135.0f + x2 * (62370.0f + x2 * (3150.0f + x2 * 28.0f)));
}
GI float sqrtf_(float x)
{
    if (x <= 0) return 0;
    union { float f; uint32_t u; } v = {x};
    v.u = 0x1fbd1df5U + (v.u >> 1);
    float y = v.f;
    y = 0.5f * (y + x / y); y = 0.5f * (y + x / y);
    return y;
}
/* setTargetAtTime: per-sample approach factor for a time constant. */
GI float tc_coef(float tc) { return tc <= 0.00001f ? 1.0f : 1.0f - expf_(-1.0f / (tc * FS)); }
GI float decay_mul(float tc) { return tc <= 0.00001f ? 0.0f : expf_(-1.0f / (tc * FS)); }
GI float mtof(float m) { return 440.0f * exp2f_((m - 69.0f) / 12.0f); }
static uint32_t rng = 0x9e3779b9U;
GI float rnd(void) { rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5; return (float)(int32_t)rng * (1.0f / 2147483648.0f); }
GI float rnd01(void) { return (rnd() + 1.0f) * 0.5f; }

/* ------------------------------------------------------------- filters
 * Biquads with the Web Audio formulas. Web Audio's lowpass/highpass take Q in
 * dB; the web app's offline biq() (drum synthesis) takes a plain Q (LPR/HPR). */
struct bq { float b0, b1, b2, a1, a2, z1, z2; };
enum { BQ_OFF, BQ_LP, BQ_HP, BQ_BP, BQ_PEAK, BQ_LSHELF, BQ_HSHELF, BQ_LPR, BQ_HPR };
GI float bq_run(struct bq *f, float x)
{
    float y = f->b0 * x + f->z1;
    f->z1 = f->b1 * x - f->a1 * y + f->z2;
    f->z2 = f->b2 * x - f->a2 * y;
    return y;
}
static AC void bq_set(struct bq *f, unsigned type, float freq, float q, float gain, float rate)
{
    float b0 = 1, b1 = 0, b2 = 0, a0 = 1, a1 = 0, a2 = 0;
    freq = clampf(freq, 10.0f, rate * 0.4985f);
    float w = TAU * freq / rate, s = sinf_(w), c = cosf_(w);
    if (type == BQ_LP || type == BQ_HP || type == BQ_LPR || type == BQ_HPR) {
        float qq = type == BQ_LPR || type == BQ_HPR ? q : db2lin(q);
        float al = s / (2.0f * maxf(qq, 0.0001f));
        if (type == BQ_LP || type == BQ_LPR) { b0 = (1 - c) * 0.5f; b1 = 1 - c; b2 = b0; }
        else { b0 = (1 + c) * 0.5f; b1 = -(1 + c); b2 = b0; }
        a0 = 1 + al; a1 = -2 * c; a2 = 1 - al;
    } else if (type == BQ_BP) {
        float al = s / (2.0f * maxf(q, 0.0001f));
        b0 = al; b1 = 0; b2 = -al; a0 = 1 + al; a1 = -2 * c; a2 = 1 - al;
    } else if (type == BQ_PEAK) {
        float A = db2lin(gain * 0.5f), al = s / (2.0f * maxf(q, 0.0001f));
        b0 = 1 + al * A; b1 = -2 * c; b2 = 1 - al * A; a0 = 1 + al / A; a1 = -2 * c; a2 = 1 - al / A;
    } else if (type == BQ_LSHELF || type == BQ_HSHELF) {
        float A = db2lin(gain * 0.5f), al = s * 0.5f * 1.41421356f, k = 2.0f * sqrtf_(A) * al;
        if (type == BQ_LSHELF) {
            b0 = A * ((A + 1) - (A - 1) * c + k); b1 = 2 * A * ((A - 1) - (A + 1) * c); b2 = A * ((A + 1) - (A - 1) * c - k);
            a0 = (A + 1) + (A - 1) * c + k; a1 = -2 * ((A - 1) + (A + 1) * c); a2 = (A + 1) + (A - 1) * c - k;
        } else {
            b0 = A * ((A + 1) + (A - 1) * c + k); b1 = -2 * A * ((A - 1) + (A + 1) * c); b2 = A * ((A + 1) + (A - 1) * c - k);
            a0 = (A + 1) - (A - 1) * c + k; a1 = 2 * ((A - 1) - (A + 1) * c); a2 = (A + 1) - (A - 1) * c - k;
        }
    }
    float r = 1.0f / a0;
    f->b0 = b0 * r; f->b1 = b1 * r; f->b2 = b2 * r; f->a1 = a1 * r; f->a2 = a2 * r;
}
GI void bq_clear(struct bq *f) { f->z1 = f->z2 = 0; }
GI void bq_pass(struct bq *f) { f->b0 = 1; f->b1 = f->b2 = f->a1 = f->a2 = 0; }

/* Dynamics compressor, FET style: the web app's DynamicsCompressorNode curve (soft
 * knee, peak detection, make-up gain: Chrome adds (1/full-range gain)^0.6, the app
 * 0.4 more, together -threshold x (1 - 1/ratio) dB), then the FET stage's grit: a
 * soft clip that grows with the gain reduction (comp_fet). on = 2 is ALL: every
 * ratio at once, 20:1 with a hard knee, faster attack and much more grit. */
struct comp { float th, ratio, knee, att, rel, makeup, g; uint8_t on, all; };
static AC void comp_set(struct comp *c, const struct gke_comp *p, float knee, unsigned makeup_app)
{
    float ra = p->on ? maxf(p->ra, 1.0f) : 1.0f;
    c->all = p->on == 2;
    if (c->all) { ra = 20.0f; knee = 1.0f; }
    c->on = ra > 1.001f;
    c->th = p->th; c->ratio = ra; c->knee = knee;
    c->att = decay_mul(maxf(p->at * (c->all ? 0.5f : 1.0f), 0.00005f)); c->rel = decay_mul(maxf(p->re, 0.005f));
    c->makeup = c->on ? db2lin(-p->th * (1.0f - 1.0f / ra) * (makeup_app ? 1.0f : 0.6f)) : 1.0f;
}
GI float comp_gain(struct comp *c, float level)
{
    float x = lin2db(level + 1e-9f), d = x - c->th, W = c->knee, y;
    if (2.0f * d < -W) y = x;
    else if (W > 0 && 2.0f * d <= W) { float t = d + W * 0.5f; y = x + (1.0f / c->ratio - 1.0f) * t * t / (2.0f * W); }
    else y = c->th + d / c->ratio;
    float gr = y - x;
    c->g = gr < c->g ? c->att * c->g + (1.0f - c->att) * gr : c->rel * c->g + (1.0f - c->rel) * gr;
    return db2lin(c->g) * c->makeup;
}
/* The FET stage: unity for small signals, its peaks rounded off more the more the
 * compressor pulls down (0 dB: clean, 18 dB and more: full). */
GI float comp_fet_a(const struct comp *c)
{
    float d = clampf(-c->g * (1.0f / 18.0f), 0, 1);
    return 1.0f + d * (c->all ? 2.5f : 1.2f);
}
GI float comp_fet(float a, float x) { return a < 1.01f ? x : tanhf_(a * x) / a; }
/* StereoPannerNode, equal power. Mono input: */
GI void pan_mono(float pan, float *l, float *r)
{
    float x = (clampf(pan, -1, 1) + 1.0f) * 0.5f * 1.57079633f;
    *l = cosf_(x); *r = sinf_(x);
}
/* Stereo input: */
GI void pan_stereo(float pan, float *L, float *R)
{
    pan = clampf(pan, -1, 1);
    float x = (pan <= 0 ? pan + 1.0f : pan) * 1.57079633f, gl = cosf_(x), gr = sinf_(x), l = *L, r = *R;
    if (pan <= 0) { *L = l + r * gl; *R = r * gr; } else { *L = l * gl; *R = r + l * gr; }
}
/* shaperCurve(k): tanh(a x)/tanh(a), a = 1 + 30 k, input clamped to [-1, 1]. */
GI float shaper(float x, float a, float norm) { return tanhf_(a * clampf(x, -1, 1)) * norm; }

/* ------------------------------------------------------------- presets */
unsigned gke_bass_presets_count(void) { return GKE_BASS_PRESETS; }
const struct gke_bass_preset *gke_bass_preset(unsigned i) { return i < GKE_BASS_PRESETS ? &gke_bass_presets[i] : NULL; }
unsigned gke_kits_count(void) { return GKE_KITS; }
const struct gke_kit *gke_kit(unsigned i) { return i < GKE_KITS ? &gke_kits[i] : NULL; }
unsigned gke_fx_presets_count(unsigned fx) { return fx < GKE_FX ? gke_fx_counts[fx] : 0; }
const struct gke_fx_preset *gke_fx_preset(unsigned fx, unsigned i) { return fx < GKE_FX && i < gke_fx_counts[fx] ? &gke_fx_presets[fx][i] : NULL; }
const char *gke_div_name(unsigned i) { return i < GKE_DIVS ? gke_div_names[i] : ""; }
unsigned gke_divs_count(void) { return GKE_DIVS; }

/* defEQ() and laneComp() */
static void eq_defaults(struct gke_eq eq[GKE_EQ_BANDS])
{
    static const float f[GKE_EQ_BANDS] = {80, 400, 2500, 8000, 20000}, q[GKE_EQ_BANDS] = {0.7f, 1, 1, 0.7f, 0.71f};
    for (unsigned b = 0; b < GKE_EQ_BANDS; ++b) { eq[b].f = f[b]; eq[b].g = 0; eq[b].q = q[b]; eq[b].slope24 = 0; }
}
static void lane_comp(struct gke_comp *c) { c->on = 0; c->th = -18; c->ra = 4; c->at = 0.0008f; c->re = 0.1f; }   /* FET ranges */
void gke_bass_load(struct gke_sound *s, unsigned preset)
{
    if (preset >= GKE_BASS_PRESETS) return;
    s->bass_preset = (uint8_t)preset;
    s->synth = gke_bass_presets[preset].p;
    s->benv = gke_bass_presets[preset].env;
}
/* setKit: each lane keeps its role (findRole, ROLE_FALLBACK). */
static unsigned find_role(const struct gke_kit *k, unsigned role)
{
    /* kick2 snare2 phh ride shaker cowbell clave mtom -> kick snare chh crash chh rim rim ltom */
    static const int8_t fallback[17] = {-1, 0, -1, 2, -1, -1, -1, 6, -1, -1, 9, -1, -1, 12, 6, 4, 4};
    for (unsigned pass = 0; pass < 2; ++pass) {
        for (unsigned i = 0; i < k->sounds; ++i) if (k->role[i] == role) return i;
        if (role >= 17 || fallback[role] < 0) break;
        role = (unsigned)fallback[role];
    }
    return 0;
}
void gke_kit_load(struct gke_sound *s, unsigned kit)
{
    if (kit >= GKE_KITS) return;
    const struct gke_kit *old = &gke_kits[s->kit < GKE_KITS ? s->kit : 0];
    for (unsigned l = 0; l < GK_LANES; ++l) {
        unsigned snd = s->lane[l].snd < old->sounds ? s->lane[l].snd : old->sounds - 1U;
        s->lane[l].snd = (uint8_t)find_role(&gke_kits[kit], old->role[snd]);
    }
    s->kit = (uint8_t)kit;
}
void gke_fx_load(struct gke_sound *s, unsigned fx, unsigned preset)
{
    const struct gke_fx_preset *p = gke_fx_preset(fx, preset);
    if (!p) return;
    struct gke_fx *f = &s->fx[fx];
    f->on = 1; f->preset = (uint8_t)preset;
    for (unsigned k = 0; k < 3; ++k) f->p[k] = p->p[k];
    if (fx == GKE_FX_REVERB) { f->ir = p->ir; f->pd = p->pd; gke_reverb_character(f); }
    if (fx == GKE_FX_DELAY) f->tone = p->tone;
}
/* Each reverb type's character: a hall moves and blooms in the bass, a plate is dense
 * and bright, a room is grainy and short in the bass, the gate dense and still. */
void gke_reverb_character(struct gke_fx *f)
{
    static const float mod[4] = {0.5f, 0.3f, 0.2f, 0}, diff[4] = {0.7f, 0.9f, 0.45f, 0.8f}, bass[4] = {1.3f, 1.0f, 0.8f, 1.0f};
    unsigned i = f->ir < 4 ? f->ir : 0;
    f->mod = mod[i]; f->diff = diff[i]; f->bass = bass[i];
}
/* defaultSong() */
void gke_defaults(struct gke_sound *s)
{
    static const float pans[GK_LANES] = {0, 0, 0.2f, 0.2f, 0, -0.25f, 0.25f, -0.15f};
    memset(s, 0, sizeof *s);
    s->bpm = 112; s->swing = 0; s->master = 0.85f;
    s->drums.level = 0.9f; s->drums.pan = 0; eq_defaults(s->drums.eq);
    s->drums.comp = (struct gke_comp){1, -14, 4, 0.0008f, 0.12f};
    s->drums.lfo = (struct gke_lfo){0, GKE_LFO_CUTOFF, 2, 0};
    for (unsigned l = 0; l < GK_LANES; ++l) {
        struct gke_lane *L = &s->lane[l];
        L->level = 0.85f; L->pan = pans[l];
        L->send[0] = l == 1 || l == 4 ? 0.18f : 0;
        L->a = 0; L->d = 1; L->p = 0; L->t = 1;
        lane_comp(&L->comp);
    }
    s->kit = 0;
    for (unsigned l = 0; l < GK_LANES; ++l) s->lane[l].snd = gke_kits[0].lane[l];
    gke_bass_load(s, 0);
    s->gate = 0.6f;
    s->bass.level = 0.8f; s->bass.pan = 0; eq_defaults(s->bass.eq);
    s->bass.comp = (struct gke_comp){1, -16, 4, 0.0008f, 0.15f};
    s->bass.lfo = (struct gke_lfo){0, GKE_LFO_CUTOFF, 3, 0};
    gke_mod_defaults(s);
    s->bsend[0] = 0.06f; s->bsend[1] = 0.08f; s->bsend[2] = 0.15f; s->bsend[3] = 0;
    /* fx:[{on,p:[.45,.4,.75]},{on,p:[5,.3,.6]},{on,p:[.5,.4,.8]},{on,p:[.5,.6,.5]}], reverb hall pd .015, delay tone 4500 */
    /* Returns (p[2]) start at -12 dB, as a mixer's return faders (the web app's: .75 .6 .8 .5). */
    static const float fp[GKE_FX][3] = {{0.45f, 0.4f, 0.2511886f}, {5, 0.3f, 0.2511886f}, {0.5f, 0.4f, 0.2511886f}, {0.5f, 0.6f, 0.2511886f}};
    for (unsigned i = 0; i < GKE_FX; ++i) {
        s->fx[i].on = 1; s->fx[i].preset = 255;
        for (unsigned k = 0; k < 3; ++k) s->fx[i].p[k] = fp[i][k];
    }
    s->fx[0].ir = GKE_IR_HALL; s->fx[0].pd = 0.015f; s->fx[1].tone = 4500;
    gke_reverb_character(&s->fx[0]);
}

/* ------------------------------------------------------ settings list */
unsigned gke_fields(struct gke_sound *s, gke_field_fn fn, void *ctx)
{
    unsigned n = 0;
    struct gke_field f;
#define FV(x, k, l, h) (f = (struct gke_field){&(x), GKE_FIELD_FLOAT, (k), (l), (h)}, fn(ctx, &f), ++n)
#define FB(x, h) (f = (struct gke_field){&(x), GKE_FIELD_U8, 1, 0, (h)}, fn(ctx, &f), ++n)
#define FI(x, l, h) (f = (struct gke_field){&(x), GKE_FIELD_I8, 1, (l), (h)}, fn(ctx, &f), ++n)
#define COMP(c) (FB((c).on, 2), FV((c).th, 1000, -60, 0), FV((c).ra, 1000, 1, 20), FV((c).at, 100000, 0.0001f, 1), FV((c).re, 100000, 0.001f, 3))
    FV(s->bpm, 100, 40, 240); FV(s->swing, 10000, 0, 0.75f); FV(s->master, 10000, 0, 1); FV(s->gate, 10000, 0.05f, 1);
    for (unsigned t = 0; t < 2; ++t) {
        struct gke_track *k = t ? &s->bass : &s->drums;
        FV(k->level, 10000, 0, 1); FV(k->pan, 10000, -1, 1);
        for (unsigned b = 0; b < GKE_EQ_BANDS; ++b) {
            FV(k->eq[b].f, 10, 20, 20000); FV(k->eq[b].g, 1000, -15, 15); FV(k->eq[b].q, 1000, 0.1f, 10); FB(k->eq[b].slope24, 1);
        }
        COMP(k->comp);
        FB(k->lfo.shape, 3); FB(k->lfo.dest, 3); FV(k->lfo.rate, 10000, 0.01f, 20); FV(k->lfo.depth, 10000, 0, 1);
    }
    for (unsigned i = 0; i < 4; ++i) FV(s->bsend[i], 10000, 0, 1);
    for (unsigned l = 0; l < GK_LANES; ++l) {
        struct gke_lane *L = &s->lane[l];
        FB(L->snd, 15); FV(L->level, 10000, 0, 1); FV(L->pan, 10000, -1, 1);
        for (unsigned i = 0; i < 4; ++i) FV(L->send[i], 10000, 0, 1);
        FV(L->a, 10000, 0, 1); FV(L->d, 10000, 0.02f, 1); FV(L->p, 1000, -12, 12); FV(L->t, 10000, 0, 1);
        COMP(L->comp);
    }
    struct gke_synth *y = &s->synth;
    FB(y->type, GKE_GTR); FB(y->w1, GKE_WAVE_NOISE); FB(y->w2, GKE_WAVE_NOISE); FB(y->subw, GKE_WAVE_NOISE); FB(y->wave, GKE_WAVE_NOISE);
    FI(y->o1oct, -2, 2); FI(y->o2oct, -2, 2); FI(y->o2semi, -12, 12); FI(y->suboct, -2, -1);
    FV(y->l1, 10000, 0, 1); FV(y->l2, 10000, 0, 1); FV(y->det, 1000, -50, 50); FV(y->sub, 10000, 0, 1); FV(y->noise, 10000, 0, 1);
    FV(y->cut, 10, 20, 20000); FV(y->res, 10000, 0, 1); FV(y->env, 10, 0, 10000); FV(y->fdec, 10000, 0.005f, 5);
    FV(y->glide, 10000, 0, 1); FV(y->drive, 10000, 0, 1); FV(y->pw1, 10000, 0.01f, 0.99f); FV(y->pw2, 10000, 0.01f, 0.99f);
    FV(y->pwmrate, 10000, 0.01f, 20); FV(y->pwmdepth, 10000, 0, 1);
    FV(y->envmod, 10, 0, 10000); FV(y->decay, 10000, 0.01f, 5); FV(y->accent, 10000, 0, 1);
    FV(y->ratio, 10000, 0, 16); FV(y->index, 10000, 0, 20); FV(y->mdec, 10000, 0.005f, 5); FV(y->msus, 10000, 0, 1);
    FV(y->tone, 10, 20, 20000);
    FV(s->benv.a, 100000, 0, 5); FV(s->benv.d, 100000, 0, 5); FV(s->benv.s, 100000, 0, 1); FV(s->benv.r, 100000, 0, 5);
    for (unsigned i = 0; i < GKE_FX; ++i) {
        struct gke_fx *x = &s->fx[i];
        FB(x->on, 1); FB(x->ir, GKE_IR_GATE); FB(x->preset, 255);
        /* The web app's knobs: delay TIME is a DIVS index, chorus RATE 0.05..5 Hz, the rest 0..1. */
        for (unsigned k = 0; k < 3; ++k)
            FV(x->p[k], 10000, 0, !k && i == GKE_FX_DELAY ? (float)(GKE_DIVS - 1) : !k && i == GKE_FX_CHORUS ? 5 : 1);
        FV(x->pd, 100000, 0, 1); FV(x->tone, 10, 20, 20000);
    }
#undef COMP
#undef FI
#undef FB
#undef FV
    return n;
}
int32_t gke_field_get(const struct gke_field *f)
{
    if (f->kind == GKE_FIELD_U8) return *(const uint8_t *)f->p;
    if (f->kind == GKE_FIELD_I8) return *(const int8_t *)f->p;
    float x = *(const float *)f->p * (float)f->scale;
    return (int32_t)(x + (x < 0 ? -0.5f : 0.5f));
}
void gke_field_set(const struct gke_field *f, int32_t v)
{
    float x = (float)v / (float)f->scale;
    x = x < f->lo ? f->lo : x > f->hi ? f->hi : x;
    if (f->kind == GKE_FIELD_U8) *(uint8_t *)f->p = (uint8_t)x;
    else if (f->kind == GKE_FIELD_I8) *(int8_t *)f->p = (int8_t)x;
    else *(float *)f->p = x;
}

/* ------------------------------------------------------- drum synthesis
 * The 808/909 engine kits (renderEngine) are played live: each role is a
 * recipe of the web app's building blocks (sine, metal, noise, clap,
 * cowbell, filters, drive), then engLoud + norm: out = ROLE_GAIN x
 * tanh(k x / peak) / tanh(k). The peak is measured once per lane setting in
 * the control task (gke_publish). */
enum { R_KICK, R_KICK2, R_SNARE, R_SNARE2, R_RIM, R_CLAP, R_CHH, R_PHH, R_OHH, R_LTOM, R_MTOM, R_HTOM,
       R_CRASH, R_RIDE, R_SHAKER, R_COWBELL, R_CLAVE, R_ROLES };
static AD const float role_gain[R_ROLES] = {0.9f, 0.9f, 0.9f, 0.9f, 0.6f, 0.8f, 0.55f, 0.45f, 0.55f, 0.9f, 0.9f, 0.9f,
                                         0.5f, 0.45f, 0.4f, 0.55f, 0.6f};
static AD const float eng_loud[R_ROLES] = {1.5f, 1.5f, 3.2f, 1.5f, 2.2f, 3.2f, 2.6f, 1.5f, 2.6f, 1.7f, 1.7f, 1.7f,
                                        2, 2, 2.4f, 2, 1.5f};
struct recipe {
    float f1, sw1, swt1, tc1, g1;            /* sine with pitch sweep: f (1 + sw e^-t/swt) */
    float f2, tc2, g2;                       /* plain decaying sine */
    float ng, ntc, natt, nlen;               /* noise (natt attack, nlen: only that long) */
    uint8_t nf1, nf2, clap; float nf1f, nf1q, nf2f, nf2q, clap_tail;
    float mg, mmul, mtc, matt; uint8_t mf1, mf2; float mf1f, mf1q, mf2f, mf2q;   /* metal: 6 squares */
    float cg, cmul, ctc;                     /* cowbell: 540/800 Hz squares */
    uint8_t pf; float pff, pfq;              /* filter on the sum */
    float drive, len;                        /* drive(x, a) amount (0 off), seconds */
};
static AC void recipe_build(struct recipe *r, unsigned engine, unsigned role, float d, float p)
{
    memset(r, 0, sizeof *r);
    float m = 0.1f + 0.9f * d, pt = exp2f_(p / 12.0f), hold = 0;
#define SINE(f, tc, sw, swt) (r->f1 = (f), r->tc1 = (tc), r->sw1 = (sw), r->swt1 = (swt), r->g1 = 1, hold = maxf(hold, (tc) * 7))
#define SNARE(f, tcT, tcN, amt, color) (SINE(f, tcT, 0.3f, 0.01f), r->g1 = 0.7f, r->f2 = (f) * 1.62f, r->tc2 = (tcT) * 0.7f, r->g2 = 0.42f, \
        r->ng = (amt) * 1.3f, r->ntc = (tcN), r->nf1 = BQ_HPR, r->nf1f = 900, r->nf1q = 0.707f, r->nf2 = BQ_LPR, r->nf2f = (color), r->nf2q = 0.707f, \
        hold = maxf(hold, (tcN) * 7))
#define HAT(tc, br, amt, mul) (r->mg = 1, r->mmul = (mul), r->mtc = (tc), r->matt = 0.0008f, r->mf1 = BQ_BP, r->mf1f = 10000, r->mf1q = 0.8f, \
        r->mf2 = BQ_HPR, r->mf2f = 7000, r->mf2q = 0.707f, r->ng = (amt), r->ntc = (tc), r->natt = 0.0008f, r->nf1 = BQ_HPR, \
        r->nf1f = 7000 + (br) * 2000, r->nf1q = 0.707f, hold = (tc) * 7 + 0.01f)
#define CLAP(tail, color) (r->ng = 1, r->clap = 1, r->clap_tail = (tail), r->nf1 = BQ_BP, r->nf1f = (color), r->nf1q = 1.1f, \
        r->nf2 = BQ_HPR, r->nf2f = 500, r->nf2q = 0.707f, hold = 0.05f + (tail) * 6)
#define RIM(mul) (SINE(1700 * (mul), 0.006f, 0, 0.03f), r->f2 = 480 * (mul), r->tc2 = 0.012f, r->g2 = 0.6f, r->ng = 0.3f, r->ntc = 0.002f, \
        r->nlen = 0.01f, r->pf = BQ_HPR, r->pff = 300, r->pfq = 0.707f, hold = 0.08f)
#define CYM(tc, br) (r->mg = 1, r->mmul = 1.1f, r->mtc = (tc), r->matt = 0.002f, r->mf1 = BQ_HPR, r->mf1f = 4500, r->mf1q = 0.707f, \
        r->ng = 0.6f + (br) * 0.2f, r->ntc = (tc), r->natt = 0.002f, r->nf1 = BQ_HPR, r->nf1f = 5000, r->nf1q = 0.707f, hold = (tc) * 6)
#define TOM(f, tc, nz) (SINE(f, tc, 0.45f, 0.05f), r->ng = (nz), r->ntc = 0.02f, r->nlen = 0.1f, r->nf1 = BQ_LPR, r->nf1f = 3000, r->nf1q = 0.707f)
#define COWBELL(mul, tc) (r->cg = 1, r->cmul = (mul), r->ctc = (tc), r->pf = BQ_BP, r->pff = 850 * (mul), r->pfq = 2.2f, hold = 0.6f)
    if (engine == 1) {   /* 808 */
        switch (role) {
        case R_KICK: case R_KICK2: SINE(49 * pt, 0.32f * m, 1.1f, 0.012f); r->drive = 0.15f; hold = 2.4f * m + 0.05f; break;
        case R_SNARE: case R_SNARE2: SNARE(185 * pt, 0.05f * m, 0.08f * m, 0.6f, 7000); break;
        case R_LTOM: SINE(82 * pt, 0.16f * m, 0.25f, 0.06f); break;
        case R_MTOM: SINE(112 * pt, 0.14f * m, 0.25f, 0.06f); break;
        case R_HTOM: SINE(155 * pt, 0.12f * m, 0.25f, 0.06f); break;
        case R_RIM: RIM(pt); break;
        case R_CLAP: CLAP(0.07f * m + 0.01f, 1200); break;
        case R_CHH: case R_PHH: HAT(0.028f * m + 0.004f, 0.9f, 0.1f, pt); break;
        case R_OHH: HAT(0.22f * m + 0.01f, 0.9f, 0.1f, pt); break;
        case R_CRASH: case R_RIDE: CYM(0.7f * m + 0.05f, 0.6f); break;
        case R_COWBELL: COWBELL(pt, 0.12f * m + 0.01f); break;
        case R_SHAKER: r->ng = 1; r->ntc = 0.018f * m + 0.003f; r->nf1 = BQ_HPR; r->nf1f = 5000; r->nf1q = 0.707f; hold = 0.2f; break;
        default: SINE(2500 * pt, 0.022f * m + 0.003f, 0, 0.03f); hold = 0.3f; break;
        }
    } else {             /* 909 (and the sampled kits' fallback without a sample bank) */
        switch (role) {
        case R_KICK: case R_KICK2: SINE(52 * pt, 0.13f * m + 0.01f, 2.6f, 0.02f); r->ng = 0.55f * 0.7f; r->ntc = 0.0015f; r->nlen = 0.02f;
            r->nf1 = BQ_LPR; r->nf1f = 5000; r->nf1q = 0.707f; r->drive = 0.5f; hold += 0.05f; break;
        case R_SNARE: case R_SNARE2: SNARE(190 * pt, 0.04f * m, 0.11f * m + 0.01f, 0.95f, 11000); break;
        case R_LTOM: TOM(95 * pt, 0.13f * m + 0.01f, 0.15f); break;
        case R_MTOM: TOM(135 * pt, 0.12f * m + 0.01f, 0.15f); break;
        case R_HTOM: TOM(185 * pt, 0.1f * m + 0.01f, 0.15f); break;
        case R_RIM: case R_CLAVE: RIM(pt * 1.05f); break;
        case R_CLAP: CLAP(0.09f * m + 0.01f, 1300); break;
        case R_CHH: case R_PHH: case R_SHAKER: HAT(0.03f * m + 0.004f, 1, 1.2f, pt); break;
        case R_OHH: HAT(0.2f * m + 0.01f, 1, 1.2f, pt); break;
        case R_CRASH: CYM(0.6f * m + 0.05f, 1); break;
        case R_COWBELL: COWBELL(pt, 0.09f); break;
        default: {       /* ride: synRide(.8m+.05) */
            float tc = 0.8f * m + 0.05f;
            r->mg = 1; r->mmul = 1.25f; r->mtc = tc; r->mf1 = BQ_BP; r->mf1f = 6000; r->mf1q = 1.4f;
            r->ng = 0.15f; r->ntc = tc; r->nf1 = BQ_HPR; r->nf1f = 8000; r->nf1q = 0.707f;
            r->f2 = 3150; r->tc2 = 0.3f; r->g2 = 0.25f; hold = tc * 5;
        }
        }
    }
    r->len = maxf(hold, 0.05f);
#undef SINE
#undef SNARE
#undef HAT
#undef CLAP
#undef RIM
#undef CYM
#undef TOM
#undef COWBELL
}
/* One synthesised hit, running state. */
struct dsynth {
    struct recipe r;
    float t, ph1, ph2, e1, e1m, e2, e2m, en, enm, em, emm, ec1, ec1m, ec2, ec2m, cp1, cp2, sw, swm;
    float mph[6], mf[6];
    struct bq nb1, nb2, mb1, mb2, pb;
    float dk, dn;   /* drive k and 1/tanh(k) */
};
static AD const float metal_f[6] = {205.3f, 304.4f, 369.6f, 522.7f, 540.0f, 800.0f};
static AC void dsynth_start(struct dsynth *v)
{
    const struct recipe *r = &v->r;
    v->t = 0; v->ph1 = v->ph2 = 0;
    v->e1 = 1; v->e1m = decay_mul(r->tc1); v->e2 = 1; v->e2m = decay_mul(r->tc2);
    v->en = 1; v->enm = decay_mul(r->ntc); v->em = 1; v->emm = decay_mul(r->mtc);
    v->ec1 = 1; v->ec1m = decay_mul(0.012f); v->ec2 = 1; v->ec2m = decay_mul(r->ctc); v->cp1 = v->cp2 = 0;
    v->sw = 1; v->swm = decay_mul(r->swt1);
    for (unsigned j = 0; j < 6; ++j) { v->mph[j] = rnd01(); v->mf[j] = metal_f[j] * r->mmul / FS; }
    bq_clear(&v->nb1); bq_clear(&v->nb2); bq_clear(&v->mb1); bq_clear(&v->mb2); bq_clear(&v->pb);
    if (r->nf1) bq_set(&v->nb1, r->nf1, r->nf1f, r->nf1q, 0, FS); else bq_pass(&v->nb1);
    if (r->nf2) bq_set(&v->nb2, r->nf2, r->nf2f, r->nf2q, 0, FS); else bq_pass(&v->nb2);
    if (r->mf1) bq_set(&v->mb1, r->mf1, r->mf1f, r->mf1q, 0, FS); else bq_pass(&v->mb1);
    if (r->mf2) bq_set(&v->mb2, r->mf2, r->mf2f, r->mf2q, 0, FS); else bq_pass(&v->mb2);
    if (r->pf) bq_set(&v->pb, r->pf, r->pff, r->pfq, 0, FS); else bq_pass(&v->pb);
    v->dk = r->drive > 0 ? 1.0f + r->drive * 5.0f : 0;
    v->dn = v->dk > 0 ? 1.0f / tanhf_(v->dk) : 1;
}
/* One raw sample (before engLoud/norm). */
GI float dsynth_tick(struct dsynth *v)
{
    const struct recipe *r = &v->r;
    float t = v->t, x = 0;
    v->t = t + 1.0f / FS;
    if (r->g1 > 0) {
        v->ph1 += TAU * r->f1 * (1.0f + r->sw1 * v->sw) / FS; v->sw *= v->swm;
        if (v->ph1 > TAU) v->ph1 -= TAU;
        x += sinf_(v->ph1) * v->e1 * r->g1; v->e1 *= v->e1m;
    }
    if (r->g2 > 0) {
        v->ph2 += TAU * r->f2 / FS; if (v->ph2 > TAU) v->ph2 -= TAU;
        x += sinf_(v->ph2) * v->e2 * r->g2; v->e2 *= v->e2m;
    }
    if (r->ng > 0 && (r->nlen <= 0 || t < r->nlen)) {
        float n = bq_run(&v->nb2, bq_run(&v->nb1, rnd())), e;
        if (r->clap) {
            e = 0;
            static AD const float at[3] = {0, 0.011f, 0.023f};
            for (unsigned k = 0; k < 3; ++k) if (t >= at[k] && t < at[k] + 0.03f) e += expf_(-(t - at[k]) / 0.0045f);
            if (t > 0.03f) e += 0.7f * expf_(-(t - 0.03f) / r->clap_tail);
        } else { e = v->en; v->en *= v->enm; if (r->natt > 0 && t < r->natt) e *= t / r->natt; }
        x += n * e * r->ng;
    }
    if (r->mg > 0) {
        float s = 0;
        for (unsigned j = 0; j < 6; ++j) { v->mph[j] += v->mf[j]; if (v->mph[j] >= 1) v->mph[j] -= 1; s += v->mph[j] < 0.5f ? 1.0f : -1.0f; }
        float e = v->em; v->em *= v->emm;
        if (r->matt > 0 && t < r->matt) e *= t / r->matt;
        x += bq_run(&v->mb2, bq_run(&v->mb1, s / 6.0f)) * e * r->mg;
    }
    if (r->cg > 0) {
        v->cp1 += 540 * r->cmul / FS; v->cp2 += 800 * r->cmul / FS;
        if (v->cp1 >= 1) v->cp1 -= 1;
        if (v->cp2 >= 1) v->cp2 -= 1;
        x += ((v->cp1 < 0.5f ? 1.0f : -1.0f) + (v->cp2 < 0.5f ? 1.0f : -1.0f)) * (0.6f * v->ec1 + 0.4f * v->ec2);
        v->ec1 *= v->ec1m; v->ec2 *= v->ec2m;
    }
    x = bq_run(&v->pb, x);
    if (v->dk > 0) x = tanhf_(x * v->dk) * v->dn;
    return x;
}
/* Peak of a recipe's first 0.3 s (control task). */
static float recipe_peak(unsigned engine, unsigned role, float d, float p)
{
    static struct dsynth v;
    recipe_build(&v.r, engine, role, d, p);
    dsynth_start(&v);
    float m = 0;
    unsigned n = (unsigned)(minf(v.r.len, 0.3f) * FS);
    for (unsigned i = 0; i < n; ++i) { float x = absf(dsynth_tick(&v)); if (x > m) m = x; }
    return m > 1e-6f ? m : 1.0f;
}

/* ---------------------------------------------------------------- state */
static const struct gk_pattern (*pats)[GK_SLOTS];
static struct gke_sound live;              /* audio copy of the settings */
static volatile uint8_t live_dirty;
static float lane_peak[GK_LANES];          /* engine kits: raw peak per lane */
static struct gke_transport tp;            /* audio owns; control edits under LOCK; tp.loop: the SEQ page's */
static float next_in;                      /* samples to the next step */
static uint8_t bass_slide, bass_tail;
static volatile uint16_t hit_mask;         /* auditions from the control task */
static uint8_t hit_vel[GK_LANES];
static volatile uint16_t note_req;         /* 0x8000: synthOff pending (stop) */
enum { KQ = 32 };
static volatile uint16_t kq[KQ];           /* keys: note | velocity<<7, from the control task */
static volatile unsigned kq_w, kq_r;
static struct gke_global glob;             /* GLOBAL pages; control edits under LOCK */
static float ext_bpm;                      /* tempo of the followed MIDI clock, 0 = none */
GI float eff_bpm(void) { return glob.follow && ext_bpm > 0 ? ext_bpm : live.bpm; }
static uint8_t arp_n;                      /* notes the arpeggiator holds */
GI unsigned arp_active(void) { return glob.arp_on && arp_n; }

/* MIDI out (midi_router.c): notes queued for the control task to send, clock and start / stop. */
void groove_midi_gk(unsigned lane, unsigned status, unsigned a, unsigned b);
void groove_midi_clock(unsigned owner, unsigned tempo);
void groove_midi_transport(unsigned owner, uint8_t status);
static const uint8_t gm_note[GK_LANES] = {36, 38, 42, 46, 39, 41, 48, 49};   /* lane -> GM drum note */
GI unsigned lane_note(unsigned l) { return glob.map ? 36U + l : gm_note[l]; }
static float dout_left[GK_LANES];          /* samples until a sent drum note's Note Off */
static uint8_t sent_lane_note[GK_LANES], sent_drum_ch;   /* what that Note On was sent as */
static uint8_t bout_note = 255, bout_ch;   /* the bass note sent out and still on, its channel */
static uint8_t from_midi;                  /* playing notes that came in: do not send them out */
static AC void out_drum(unsigned l, unsigned vel)
{
    if (!(glob.out_notes & 1U) || from_midi || glob.out_drum > 15) return;
    unsigned n = lane_note(l);
    if (dout_left[l] > 0) groove_midi_gk(0, 0x80U | (sent_drum_ch & 15U), sent_lane_note[l], 0);
    groove_midi_gk(0, 0x90U | glob.out_drum, n, vel ? vel : 1U);
    sent_lane_note[l] = (uint8_t)n; sent_drum_ch = glob.out_drum;
    dout_left[l] = 0.05f * FS;
}
static AC void out_bass_off(void)
{
    if (bout_note == 255) return;
    groove_midi_gk(1, 0x80U | (bout_ch & 15U), bout_note, 0);
    bout_note = 255;
}
static AC void out_bass_on(unsigned note, unsigned vel, unsigned legato)
{
    if (!(glob.out_notes & 2U) || from_midi || glob.out_bass > 15) return;
    unsigned old = bout_note, old_ch = bout_ch;
    if (!legato) out_bass_off();
    groove_midi_gk(1, 0x90U | glob.out_bass, note & 127U, vel ? vel : 1U);
    bout_note = (uint8_t)(note & 127U); bout_ch = glob.out_bass;
    if (legato && old != 255 && (old != bout_note || old_ch != bout_ch)) groove_midi_gk(1, 0x80U | (old_ch & 15U), old, 0);   /* overlap = legato */
}
static uint8_t samples_ready;
static const uint8_t *kit_data[GK_LANES];
static uint32_t kit_frames[GK_LANES];
/* The sampled kit plays from the sample bank in Flash. While the app writes Flash
 * (gke_flash_write / erase) the audio must not read it: gke_render outputs silence. */
static volatile uint8_t flash_busy;
int gke_flash_write(uint32_t offset, const void *data, size_t bytes)
{
    flash_busy = 1; __asm__ volatile("" ::: "memory");   /* single core: the next audio block sees it */
    int r = fm1_flash_write(offset, data, bytes);
    __asm__ volatile("" ::: "memory"); flash_busy = 0;
    return r;
}
int gke_flash_erase(uint32_t offset)
{
    flash_busy = 1; __asm__ volatile("" ::: "memory");
    int r = fm1_flash_erase(offset);
    __asm__ volatile("" ::: "memory"); flash_busy = 0;
    return r;
}

/* AudioParam automation: linear ramp, then setTargetAtTime. */
struct ramp { float v, inc; uint32_t n; float tgt, k; };
GI float ramp_tick(struct ramp *r)
{
    if (r->n) { r->v += r->inc; --r->n; } else r->v += (r->tgt - r->v) * r->k;
    return r->v;
}
GI void ramp_lin(struct ramp *r, float peak, float secs, float tgt, float tc)
{
    uint32_t n = (uint32_t)(maxf(secs, 1.0f / FS) * FS);
    r->inc = (peak - r->v) / (float)n; r->n = n; r->tgt = tgt; r->k = tc_coef(tc);
}
GI void ramp_to(struct ramp *r, float tgt, float tc) { r->n = 0; r->tgt = tgt; r->k = tc_coef(tc); }

/* ----------------------------------------------------------- drum voices
 * playDrum: one voice per hit, lane level x velocity, attack a x 0.1 s,
 * sampled kits decay (d < 0.995), tone lowpass (t < 0.99), pan, sends. */
enum { DVOICES = 16 };
struct dvoice {
    uint8_t active, lane, role, sampled, tone_on;
    float lvl, pl, pr, send[4];
    uint32_t n, att_n, dec_at, end_n;
    float env, env_mul, fade, fade_mul;
    struct bq tone;
    float pos, step; int32_t grp; int16_t pa[FM1_SEA_GROUP], pb[FM1_SEA_GROUP]; int32_t st[8]; uint32_t frames; const uint8_t *data;
    float k, kn, inv, rg;      /* engine kits: rg x tanh(k x inv) x kn */
    uint32_t age;
    struct dsynth s;
};
static struct dvoice dv[DVOICES];
static uint32_t dv_age;
static float lane_buf[GK_LANES][2][FM1_BLOCK_FRAMES];
static float send_buf[GKE_FX][2][FM1_BLOCK_FRAMES];
static float drum_buf[2][FM1_BLOCK_FRAMES], bass_buf[FM1_BLOCK_FRAMES];
static float dfx = 1;                      /* drum sends, off while the drums are muted */

static AC int sea_group(struct dvoice *v, int32_t g, int16_t *pcm)
{
    unsigned chunk = (unsigned)g / 16U, gi = (unsigned)g % 16U;
    if ((chunk + 1U) * 228U > ((v->frames + 319U) / 320U) * 228U) return -1;
    return fm1_sea_decode_groups(v->data + chunk * 228U, 228U, 5, gke_dqt, gi, gi, v->st, pcm);
}
GI float sea_at(struct dvoice *v, uint32_t i)
{
    int32_t g = (int32_t)(i / FM1_SEA_GROUP);
    while (g > v->grp + 1) {
        for (unsigned k = 0; k < FM1_SEA_GROUP; ++k) v->pa[k] = v->pb[k];
        ++v->grp;
        if (sea_group(v, v->grp + 1, v->pb)) { for (unsigned k = 0; k < FM1_SEA_GROUP; ++k) v->pb[k] = 0; }
    }
    const int16_t *p = g == v->grp ? v->pa : v->pb;
    return (float)p[i % FM1_SEA_GROUP] * (1.0f / 32768.0f);
}
static uint16_t hit_bits;   /* lanes (bits 0-7) and bass (bit 8) played; gke_hits_take clears */
static AC void drum_trigger(unsigned l, float vel, int throw_fx)
{
    hit_bits |= (uint16_t)(1U << l);
    const struct gke_kit *kit = &gke_kits[live.kit < GKE_KITS ? live.kit : 0];
    const struct gke_lane *L = &live.lane[l];
    unsigned snd = L->snd < kit->sounds ? L->snd : 0U, role = kit->role[snd];
    unsigned sampled = !kit->engine && samples_ready && kit_data[l] && kit_frames[l] > 1;
    /* Closed or pedal hat chokes the open hat. */
    if (role == R_CHH || role == R_PHH)
        for (unsigned i = 0; i < DVOICES; ++i)
            if (dv[i].active && dv[i].role == R_OHH) dv[i].fade_mul = decay_mul(0.008f);
    struct dvoice *v = &dv[0];
    for (unsigned i = 0; i < DVOICES; ++i) {
        if (!dv[i].active) { v = &dv[i]; break; }
        if (dv[i].age < v->age) v = &dv[i];
    }
    v->active = 1; v->lane = (uint8_t)l; v->role = (uint8_t)role; v->sampled = (uint8_t)sampled; v->age = ++dv_age;
    v->lvl = L->level * vel * kit->out;
    pan_mono(L->pan, &v->pl, &v->pr);
    for (unsigned i = 0; i < 4; ++i) v->send[i] = throw_fx == (int)i ? 1.0f : L->send[i];
    v->n = 0; v->att_n = (uint32_t)(maxf(0.0005f, L->a * 0.1f) * FS);
    v->fade = 1; v->fade_mul = 1; v->env = 1; v->env_mul = 1; v->dec_at = 0xffffffffU;
    v->tone_on = L->t < 0.99f;
    if (v->tone_on) { bq_set(&v->tone, BQ_LP, 150.0f * exp2f_(L->t * 7.0f), 1, 0, FS); bq_clear(&v->tone); }
    if (sampled) {
        float rate = exp2f_(L->p / 12.0f);
        v->data = kit_data[l]; v->frames = kit_frames[l];
        v->pos = 0; v->step = rate * 32000.0f / FS; v->grp = 0;
        for (unsigned k = 0; k < 8; ++k) v->st[k] = 0;
        if (sea_group(v, 0, v->pa)) { v->active = 0; return; }
        if (sea_group(v, 1, v->pb)) for (unsigned k = 0; k < FM1_SEA_GROUP; ++k) v->pb[k] = 0;
        float dur = (float)v->frames / 32000.0f / rate;
        v->end_n = (uint32_t)(dur * FS);
        if (L->d < 0.995f) {
            float tc = maxf(0.003f, L->d * L->d * dur * 0.3f);
            v->dec_at = v->att_n; v->env_mul = decay_mul(tc);
            uint32_t e = v->att_n + (uint32_t)(tc * 8 * FS);
            if (e < v->end_n) v->end_n = e;
        }
    } else {
        unsigned engine = kit->engine ? kit->engine : 2U;
        recipe_build(&v->s.r, engine, role, L->d, kit->engine ? L->p : 0);
        dsynth_start(&v->s);
        v->end_n = (uint32_t)(v->s.r.len * FS);
        v->k = eng_loud[role]; v->kn = 1.0f / tanhf_(v->k); v->inv = 1.0f / lane_peak[l]; v->rg = role_gain[role];
        if (!kit->engine) {   /* sampled kit without its samples: level as engine, pitch by rate */
            v->inv = 1.0f / lane_peak[l];
        }
    }
}
static AC void drums_render(unsigned at, unsigned n)
{
    for (unsigned i = 0; i < DVOICES; ++i) {
        struct dvoice *v = &dv[i];
        if (!v->active) continue;
        if (v->sampled && !samples_ready) { v->active = 0; continue; }
        float *L = lane_buf[v->lane][0] + at, *R = lane_buf[v->lane][1] + at;
        for (unsigned k = 0; k < n; ++k) {
            if (v->n >= v->end_n || v->fade < 0.0001f) { v->active = 0; break; }
            float x;
            if (v->sampled) {
                uint32_t p = (uint32_t)v->pos;
                if (p + 1U >= v->frames) { v->active = 0; break; }
                float f = v->pos - (float)p, a = sea_at(v, p), b = sea_at(v, p + 1U);
                x = a + (b - a) * f; v->pos += v->step;
            } else x = v->rg * tanhf_(v->k * dsynth_tick(&v->s) * v->inv) * v->kn;
            float g = v->lvl;
            if (v->n < v->att_n) g *= (float)v->n / (float)v->att_n;
            if (v->n >= v->dec_at) { g *= v->env; v->env *= v->env_mul; }
            g *= v->fade; v->fade *= v->fade_mul;
            ++v->n;
            if (v->tone_on) x = bq_run(&v->tone, x);
            x *= g;
            float l = x * v->pl, r = x * v->pr;
            L[k] += l; R[k] += r;
            for (unsigned s = 0; s < 4; ++s)
                if (v->send[s] > 0) { send_buf[s][0][at + k] += l * v->send[s] * dfx; send_buf[s][1][at + k] += r * v->send[s] * dfx; }
        }
    }
}

/* ------------------------------------------------------------ bass voice
 * One mono voice per engine type, as moogOn/acidOn/fmOn/gtrNote. */
GI float blep(float t, float dt)
{
    if (t < dt) { t /= dt; return t + t - t * t - 1.0f; }
    if (t > 1.0f - dt) { t = (t - 1.0f) / dt; return t * t + t + t + 1.0f; }
    return 0;
}
GI float osc(unsigned wave, float ph, float dt, float pw)
{
    switch (wave) {
    case GKE_WAVE_SINE: return sinf_(TAU * ph);
    case GKE_WAVE_TRI: return ph < 0.5f ? 4.0f * ph - 1.0f : 3.0f - 4.0f * ph;
    case GKE_WAVE_SAW: return 2.0f * ph - 1.0f - blep(ph, dt);
    case GKE_WAVE_SQUARE: { float q = ph + 0.5f; if (q >= 1) q -= 1; return (ph < 0.5f ? 1.0f : -1.0f) + blep(ph, dt) - blep(q, dt); }
    case GKE_WAVE_PULSE: {   /* high for the last pw of the cycle, DC removed (the 8 Hz highpass) */
        float e = 1.0f - pw, q = ph - e; if (q < 0) q += 1;
        return (ph >= e ? 1.0f : -1.0f) + blep(q, dt) - blep(ph, dt) - (2.0f * pw - 1.0f);
    }
    default: return rnd() * 0.85f;
    }
}
enum { KS_MAX = 1536 };   /* lowest string note about 29 Hz (A#0) */
struct ks { uint8_t on; uint16_t n, i; float damp, fph, fdt, fe, fem, t, norm, fund;
            float pop, pe, pem, pph, pdt, pn;   /* slap: a bright noise click and a sine 2 octaves up */
            struct ramp amp; uint32_t left; float line[KS_MAX]; };
/* The guitar basses' string characters (the web app plays a sample set for each; here one
 * plucked string, shaped per preset): damp (sustain), bright (pluck noise), pos (pluck
 * position: small = brighter, thinner), pop (slap), fund (body sine), fdec (its decay, s). */
struct ks_char { float damp, bright, pos, pop, fund, fdec; };
static const struct ks_char ks_chars[8] = {
    {0.996f, 0.35f, 0.22f, 0.0f, 0.65f, 1.1f},    /* FINGER BASS: round, warm */
    {0.997f, 0.80f, 0.08f, 0.15f, 0.40f, 0.9f},   /* PICK BASS: bright, a pick click */
    {0.995f, 0.95f, 0.06f, 1.0f, 0.55f, 0.6f},    /* SLAP BASS: thumb thump and pop */
    {0.992f, 0.75f, 0.12f, 2.2f, 0.60f, 0.35f},   /* SLAP BASS 2: harder pop, shorter, more thump */
    {0.9985f, 0.18f, 0.32f, 0.0f, 0.80f, 2.0f},   /* FRETLESS: soft, long, singing */
    {0.988f, 0.25f, 0.28f, 0.0f, 0.95f, 0.45f},   /* UPRIGHT: woody, short, deep thump */
    {0.985f, 0.60f, 0.10f, 0.1f, 0.45f, 0.25f},   /* MUTED PICK: palm muted */
    {0.996f, 0.40f, 0.20f, 0.0f, 0.55f, 1.1f}};   /* USER BASS: the web app's KS_DEFAULT */
static struct {
    struct ramp vca, cut, mg;
    float f, ftgt, fk;                 /* base pitch (Hz), glide target, approach factor */
    float ph[3], pwm_ph, mph;
    struct bq f1, f2, hp, tone;
    unsigned coef_n;
    struct ks ks[2]; uint8_t ks_cur;
} bv;
static int16_t ks_tmp[KS_MAX];   /* the pluck before the comb, x 16384 */
/* The bass's LFO 2, mod envelope and paths (older songs: LFO 1 goes where its DEST says). */
void gke_mod_defaults(struct gke_sound *s)
{
    s->lfo2 = (struct gke_lfo){0, GKE_LFO_CUTOFF, 2, 0};
    s->env2 = (struct gke_benv){0.005f, 0.3f, 0, 0.2f};
    for (unsigned i = 0; i < 4; ++i) { s->lpath[0][i] = i == (s->bass.lfo.dest & 3U) ? 1.0f : 0; s->lpath[1][i] = i == 0 ? 1.0f : 0; s->epath[i] = 0; }
    s->lsync[0] = s->lsync[1] = 0;
    s->ftype = GKE_FILT_OFF; s->fcut = 1200; s->fres = 0.3f; s->fdrive = 0.2f;
}
static float lfo_val[2];               /* drums, bass: current LFO output -1..1 */
static float lfo_w2, env2_v, bass_cmod;   /* bass_cmod: the cutoff modulation, octaves */
          /* the bass's LFO 2 (-1..1) and mod envelope (0..1) */
static uint8_t env2_stage, lfo_sync_req;   /* 0 idle, 1 attack, 2 decay / sustain, 3 release */
GI float vel_of(unsigned v) { return (float)v / 127.0f; }
static AC void ks_start(struct ks *k, float midi, float vel)
{
    /* ksRender with the preset's character (ks_chars; others KS_DEFAULT), then norm(.9). */
    unsigned pi = live.bass_preset;
    const struct ks_char *c = &ks_chars[pi >= 8 && pi < 16 ? pi - 8U : 7U];
    float f = mtof(midi);
    unsigned N = (unsigned)(FS / f + 0.5f);
    if (N < 2) N = 2;
    if (N > KS_MAX) N = KS_MAX;
    float y = 0, peak = 0;
    float bright = c->bright * (0.75f + 0.35f * vel);   /* harder hits are brighter */
    for (unsigned i = 0; i < N; ++i) { y += (rnd() - y) * bright; ks_tmp[i] = (int16_t)clampf(y * 16384.0f, -32767, 32767); }
    unsigned off = (unsigned)((float)N * c->pos + 0.5f); if (off < 1) off = 1;
    for (unsigned i = 0; i < N; ++i) { k->line[i] = ((float)ks_tmp[i] - (float)ks_tmp[(i + off) % N] * 0.8f) * (1.0f / 16384.0f); if (absf(k->line[i]) > peak) peak = absf(k->line[i]); }
    k->n = (uint16_t)N; k->i = 0; k->damp = c->damp; k->fph = 0; k->fdt = f / FS; k->fe = 1; k->fem = decay_mul(c->fdec); k->t = 0;
    k->fund = c->fund; k->norm = 0.9f / (peak + c->fund);
    k->pop = c->pop * (0.5f + 0.5f * vel); k->pe = 1; k->pem = decay_mul(0.012f); k->pph = 0; k->pdt = 4.0f * f / FS; k->pn = 0;
    k->left = (uint32_t)(2.4f * FS); k->on = 1;
    const struct gke_benv *e = &live.benv;
    float pk = 0.25f + 0.75f * vel;
    k->amp.v = 0; ramp_lin(&k->amp, pk, maxf(e->a, 0.001f), pk * e->s, maxf(e->d, 0.01f) / 3.0f);
}
GI float ks_tick(struct ks *k)
{
    unsigned i = k->i, nx = i + 1U == k->n ? 0U : i + 1U;
    float cur = k->line[i];
    k->line[i] = k->damp * (cur * 0.5f + k->line[nx] * 0.5f);
    k->i = (uint16_t)nx;
    k->fph += k->fdt; if (k->fph >= 1) k->fph -= 1;
    float att = k->t < 0.004f ? k->t / 0.004f : 1.0f;
    k->t += 1.0f / FS;
    float x = cur + sinf_(TAU * k->fph) * k->fund * k->fe * att;
    k->fe *= k->fem;
    if (k->pop > 0 && k->pe > 0.001f) {   /* slap / pick: highpassed noise and a pop 2 octaves up */
        float nz = rnd(), hp = nz - k->pn; k->pn = nz;
        k->pph += k->pdt; if (k->pph >= 1) k->pph -= 1;
        x += k->pop * k->pe * (hp * 0.35f + sinf_(TAU * k->pph) * 0.4f);
        k->pe *= k->pem;
    }
    if (k->left) --k->left; else k->on = 0;
    return x * k->norm * ramp_tick(&k->amp);
}
static AC void bass_on(unsigned note, float vel, unsigned legato)
{
    hit_bits |= 1U << GK_LANES;
    if (!legato) { env2_stage = 1; lfo_sync_req = 1; }   /* the mod envelope starts; LFOs on NOTE restart */
    const struct gke_synth *sy = &live.synth;
    const struct gke_benv *e = &live.benv;
    float f = mtof((float)note);
    if (sy->type == GKE_GTR) {
        struct ks *old = &bv.ks[bv.ks_cur];
        if (old->on) ramp_to(&old->amp, 0, 0.012f);   /* mono bass: a new note cuts the old one */
        bv.ks_cur ^= 1U;
        ks_start(&bv.ks[bv.ks_cur], (float)note, vel);
        return;
    }
    if (sy->type == GKE_MOOG) {
        float gl = legato ? maxf(sy->glide, 0.045f) : sy->glide;
        bv.ftgt = f;
        if (gl > 0.003f) bv.fk = tc_coef(gl / 3.0f); else { bv.f = f; bv.fk = 1; }
        if (legato) return;
        float pk = 0.3f + 0.65f * vel, top = minf(16000.0f, sy->cut + sy->env * (0.4f + 1.1f * vel));
        ramp_lin(&bv.vca, pk, maxf(e->a, 0.001f), pk * e->s, maxf(e->d, 0.01f) / 3.0f);
        bv.cut.v = sy->cut; ramp_lin(&bv.cut, top, 0.004f, sy->cut, maxf(sy->fdec, 0.01f) / 3.0f);
    } else if (sy->type == GKE_ACID) {
        bv.ftgt = f;
        if (legato) { bv.fk = tc_coef(0.02f); return; }    /* 303 slide, no retrigger */
        bv.f = f; bv.fk = 1;
        float ak = vel >= 0.9f ? sy->accent : 0, pk = 2.0f * (0.4f + 0.35f * vel) * (1.0f + 0.6f * ak);
        float dec = ak > 0 ? minf(sy->decay, 0.22f) : sy->decay, top = minf(16000.0f, sy->cut + sy->envmod * (1.0f + 1.6f * ak));
        ramp_lin(&bv.vca, pk, maxf(e->a, 0.002f), pk * e->s, maxf(e->d, 0.01f) / 3.0f);
        bv.cut.v = sy->cut; ramp_lin(&bv.cut, top, 0.003f, sy->cut, maxf(dec, 0.02f) / 3.0f);
    } else {
        float mf = f * sy->ratio, pkI = sy->index * mf * (0.45f + 0.65f * vel);
        bv.ftgt = f;
        if (legato) { bv.fk = tc_coef(0.015f); ramp_to(&bv.mg, pkI * sy->msus, 0.02f); return; }
        bv.f = f; bv.fk = 1; bv.ph[0] = bv.ph[1] = bv.mph = 0;      /* operators restart (DX style) */
        bv.mg.v = pkI; ramp_to(&bv.mg, pkI * sy->msus, maxf(sy->mdec, 0.01f) / 3.0f);
        float pk = 1.9f * (0.3f + 0.6f * vel);
        ramp_lin(&bv.vca, pk, maxf(e->a, 0.001f), pk * e->s, maxf(e->d, 0.01f) / 3.0f);
    }
}
static AC void bass_off(void)
{
    out_bass_off();
    if (env2_stage) env2_stage = 3;
    float rt = maxf(live.benv.r, 0.005f) / 3.0f;
    if (live.synth.type == GKE_GTR) { struct ks *k = &bv.ks[bv.ks_cur]; if (k->on) ramp_to(&k->amp, 0, maxf(live.benv.r, 0.01f) / 3.0f); return; }
    ramp_to(&bv.vca, 0, rt);
}
static AC void bass_render(unsigned at, unsigned n)
{
    const struct gke_synth *sy = &live.synth;
    /* LFO 1, LFO 2 and the mod envelope, each by its path: cutoff +-4 octaves, pitch +-1 octave. */
    float m1 = live.bass.lfo.depth * lfo_val[1], m2 = live.lfo2.depth * lfo_w2;
    float cm = 4.0f * (m1 * live.lpath[0][GKE_LFO_CUTOFF] + m2 * live.lpath[1][GKE_LFO_CUTOFF] + env2_v * live.epath[GKE_LFO_CUTOFF]);
    bass_cmod = cm;
    float pmod = m1 * live.lpath[0][GKE_LFO_PITCH] + m2 * live.lpath[1][GKE_LFO_PITCH] + env2_v * live.epath[GKE_LFO_PITCH];
    float *out = bass_buf + at;
    if (sy->type == GKE_GTR) {
        for (unsigned k = 0; k < n; ++k) {
            float x = 0;
            for (unsigned j = 0; j < 2; ++j) if (bv.ks[j].on) x += ks_tick(&bv.ks[j]);
            if ((bv.coef_n++ & 15U) == 0) bq_set(&bv.tone, BQ_LP, sy->tone * exp2f_(cm), 1, 0, FS);
            out[k] += bq_run(&bv.tone, x);
        }
        return;
    }
    if (bv.vca.v < 0.00001f && bv.vca.tgt == 0 && !bv.vca.n) return;
    float pm = exp2f_(pmod);
    if (sy->type == GKE_MOOG) {
        float a = 1.0f + sy->drive * 0.5f * 30.0f, an = 1.0f / tanhf_(a);
        float r1 = exp2f_((float)sy->o1oct), r2 = exp2f_((float)sy->o2oct + (float)sy->o2semi / 12.0f + sy->det / 1200.0f);
        float rs = exp2f_((float)sy->suboct), gs = sy->sub * 0.6f, gn = sy->noise * 0.35f;
        for (unsigned k = 0; k < n; ++k) {
            bv.f += (bv.ftgt - bv.f) * bv.fk;
            float f = bv.f * pm, dt[3] = {f * r1 / FS, f * r2 / FS, f * rs / FS};
            bv.pwm_ph += sy->pwmrate / FS; if (bv.pwm_ph >= 1) bv.pwm_ph -= 1;
            float pwm = sinf_(TAU * bv.pwm_ph), x = 0;
            for (unsigned o = 0; o < 2; ++o) {
                float pw = o ? sy->pw2 : sy->pw1, lg = 2.0f * minf(sy->pwmdepth, 0.48f - absf(pw - 0.5f));
                pw = clampf(pw + 0.5f * lg * pwm, 0.02f, 0.98f);
                x += osc(o ? sy->w2 : sy->w1, bv.ph[o], dt[o], pw) * (o ? sy->l2 : sy->l1);
            }
            x += osc(sy->subw, bv.ph[2], dt[2], 0.5f) * gs + rnd() * gn;
            for (unsigned o = 0; o < 3; ++o) { bv.ph[o] += dt[o]; if (bv.ph[o] >= 1) bv.ph[o] -= 1; }
            x = shaper(x, a, an);
            float c = ramp_tick(&bv.cut);
            if ((bv.coef_n++ & 15U) == 0) {
                float fc = c * exp2f_(cm);
                bq_set(&bv.f1, BQ_LP, fc, sy->res * 22.0f, 0, FS); bq_set(&bv.f2, BQ_LP, fc, sy->res * 4.0f, 0, FS);
            }
            x = bq_run(&bv.f2, bq_run(&bv.f1, x));
            out[k] += x * ramp_tick(&bv.vca);
        }
    } else if (sy->type == GKE_ACID) {
        float a = 1.0f + sy->drive * 0.8f * 30.0f, an = 1.0f / tanhf_(a);
        for (unsigned k = 0; k < n; ++k) {
            bv.f += (bv.ftgt - bv.f) * bv.fk;
            float dt = bv.f * pm / FS;
            float x = osc(sy->wave == GKE_WAVE_SAW ? GKE_WAVE_SAW : GKE_WAVE_SQUARE, bv.ph[0], dt, 0.5f);
            bv.ph[0] += dt; if (bv.ph[0] >= 1) bv.ph[0] -= 1;
            float c = ramp_tick(&bv.cut);
            if ((bv.coef_n++ & 15U) == 0) {
                float fc = c * exp2f_(cm);
                bq_set(&bv.f1, BQ_LP, fc, sy->res * 25.0f, 0, FS); bq_set(&bv.f2, BQ_LP, fc * 1.2f, 0.7f + sy->res * 2.0f, 0, FS);
                bq_set(&bv.hp, BQ_HP, 35, 1, 0, FS);
            }
            x = shaper(bq_run(&bv.hp, bq_run(&bv.f2, bq_run(&bv.f1, x))), a, an);
            out[k] += x * ramp_tick(&bv.vca);
        }
    } else {
        float a = 1.0f + sy->drive * 0.8f * 30.0f, an = 1.0f / tanhf_(a);
        float det = exp2f_(sy->det / 1200.0f), g2 = sy->det != 0 ? 0.45f : 0;
        for (unsigned k = 0; k < n; ++k) {
            bv.f += (bv.ftgt - bv.f) * bv.fk;
            float f = bv.f * pm, mf = f * sy->ratio, mod = sinf_(TAU * bv.mph) * ramp_tick(&bv.mg);
            bv.mph += mf / FS; if (bv.mph >= 1) bv.mph -= 1;
            float x = sinf_(TAU * bv.ph[0]) * 0.55f + sinf_(TAU * bv.ph[1]) * g2;
            bv.ph[0] += (f + mod) / FS; bv.ph[1] += (f * det + mod) / FS;
            for (unsigned o = 0; o < 2; ++o) { while (bv.ph[o] >= 1) bv.ph[o] -= 1; while (bv.ph[o] < 0) bv.ph[o] += 1; }
            if ((bv.coef_n++ & 15U) == 0) bq_set(&bv.tone, BQ_LP, sy->tone * exp2f_(cm), 0.5f, 0, FS);
            x = shaper(bq_run(&bv.tone, x), a, an);
            out[k] += x * ramp_tick(&bv.vca);
        }
    }
}

/* ----------------------------------------------------------- track strips
 * makeTrack: EQ (low shelf, 2 peaks, high shelf, high cut 12/24 dB) ->
 * compressor -> LFO filter -> tremolo -> pan -> level -> mute. */
struct strip {
    struct bq eq[2][6]; uint8_t on[6];
    struct comp c;
    struct bq filt[2];
    float lfo_ph, lfo_ph2, lvl, mute, gr;
    float ly[4], lg;   /* the bass's ladder filter: its 4 poles and coefficient */
};
/* The analogue filter: a 4-pole transistor ladder (Moog style). The input and the
 * resonance feedback go through tanh, so driving it saturates and a high resonance
 * compresses and rounds off instead of clipping; at resonance near 1 it sings. */
static AC float ladder(struct strip *s, float x, unsigned type, float k, float drv, float out_g)
{
    float u = tanhf_(drv * x - k * s->ly[3]), g = s->lg;
    s->ly[0] += g * (u - s->ly[0]);
    s->ly[1] += g * (s->ly[0] - s->ly[1]);
    s->ly[2] += g * (s->ly[1] - s->ly[2]);
    s->ly[3] += g * (s->ly[2] - s->ly[3]);
    float y = type == GKE_FILT_LP24 ? s->ly[3] : type == GKE_FILT_LP12 ? s->ly[1]
            : type == GKE_FILT_BP ? 2.0f * (s->ly[1] - s->ly[3])
            : u - 4.0f * s->ly[0] + 6.0f * s->ly[1] - 4.0f * s->ly[2] + s->ly[3];
    return y * out_g;
}
static struct strip st_drums, st_bass;
/* Track meters: each block's peak, falling about 20 dB a second (audio side). */
static volatile float meter_pk[2];
static AC void meter_run(unsigned which, const float *L, const float *R, float gain)
{
    float p = 0;
    for (unsigned k = 0; k < FM1_BLOCK_FRAMES; ++k) { p = maxf(p, absf(L[k])); p = maxf(p, absf(R[k])); }
    p *= gain;
    float held = meter_pk[which] * 0.9933f;
    meter_pk[which] = p > held ? p : held;
}
static struct comp lane_c[GK_LANES], limiter;
static AC void strip_design(struct strip *s, const struct gke_track *t)
{
    static AD const uint8_t type[4] = {BQ_LSHELF, BQ_PEAK, BQ_PEAK, BQ_HSHELF};
    for (unsigned b = 0; b < 4; ++b) {
        s->on[b] = t->eq[b].g != 0;
        for (unsigned ch = 0; ch < 2; ++ch) bq_set(&s->eq[ch][b], type[b], t->eq[b].f, t->eq[b].q, t->eq[b].g, FS);
    }
    const struct gke_eq *h = &t->eq[GKE_HC];
    unsigned off = h->f >= 19990.0f, s24 = h->slope24;
    s->on[4] = !off; s->on[5] = !off && s24;
    for (unsigned ch = 0; ch < 2; ++ch) {
        bq_set(&s->eq[ch][4], BQ_LP, h->f, s24 ? h->q * 0.76f : h->q, 0, FS);
        bq_set(&s->eq[ch][5], BQ_LP, h->f, 1.31f * h->q / 0.71f, 0, FS);
    }
    comp_set(&s->c, &t->comp, 6, 1);
}
/* A track's EQ response (the strip's 6 biquads, as strip_design) in dB at n
 * frequencies spaced evenly in log from lo to hi Hz: the EQ page's graph. Control task. */
static float bq_mag2(const struct bq *f, float c1, float s1, float c2, float s2)
{
    float nr = f->b0 + f->b1 * c1 + f->b2 * c2, ni = -(f->b1 * s1 + f->b2 * s2);
    float dr = 1.0f + f->a1 * c1 + f->a2 * c2, di = -(f->a1 * s1 + f->a2 * s2);
    return (nr * nr + ni * ni) / maxf(dr * dr + di * di, 1e-12f);
}
void gke_eq_curve(const struct gke_track *t, float lo, float hi, unsigned n, float *db)
{
    static struct strip s;   /* only its filters are used */
    strip_design(&s, t);
    float l2 = log2f_(lo), span = log2f_(hi) - l2;
    for (unsigned i = 0; i < n; ++i) {
        float f = exp2f_(l2 + span * (float)i / (float)(n > 1 ? n - 1 : 1)), w = TAU * f / FS;
        float c1 = cosf_(w), s1 = sinf_(w), c2 = c1 * c1 - s1 * s1, s2 = 2.0f * s1 * c1, m = 1.0f;
        for (unsigned b = 0; b < 6; ++b) if (s.on[b]) m *= bq_mag2(&s.eq[0][b], c1, s1, c2, s2);
        db[i] = 0.5f * lin2db(maxf(m, 1e-12f));
    }
}
GI float lfo_wave(unsigned shape, float ph)
{
    switch (shape) {
    case 0: return sinf_(TAU * ph);
    case 1: return ph < 0.25f ? 4 * ph : ph < 0.75f ? 2 - 4 * ph : 4 * ph - 4;
    case 2: return 2 * ph - 1;
    default: return ph < 0.5f ? 1.0f : -1.0f;
    }
}
/* Process one block in place. Mono (bass): R is NULL and the result is panned into out. */
static AC void strip_run(struct strip *s, const struct gke_track *t, float *L, float *R, float *outL, float *outR,
                         unsigned muted, unsigned drums, float *lfo_out)
{
    const struct gke_lfo *l = &t->lfo;
    float lvl_k = tc_coef(0.02f), mute_k = tc_coef(0.01f), mute_t = muted ? 0.0f : 1.0f;
    /* The bass only (the drums' LFO moves nothing): volume and pan from LFO 1, LFO 2 and
     * the mod envelope, by their paths. */
    float cv[2] = {0, 0}, cp[2] = {0, 0}, ev = 0, ep = 0, base = 1;
    unsigned ftype = drums ? 0U : live.ftype;
    float fk = 4.1f * clampf(live.fres, 0, 1), fdrv = 0.5f + 4.0f * live.fdrive, fout = (1.0f + 0.5f * fk) / fdrv;
    if (!ftype) s->ly[0] = s->ly[1] = s->ly[2] = s->ly[3] = 0;
    if (!drums) {
        if (lfo_sync_req) { lfo_sync_req = 0; if (live.lsync[0]) s->lfo_ph = 0; if (live.lsync[1]) s->lfo_ph2 = 0; }
        for (unsigned j = 0; j < 2; ++j) {
            float d = j ? live.lfo2.depth : l->depth;
            cv[j] = d * live.lpath[j][GKE_LFO_VOLUME]; cp[j] = d * live.lpath[j][GKE_LFO_PAN];
        }
        /* The mod envelope, once a block: attack, decay to sustain, release. */
        const struct gke_benv *e2 = &live.env2;
        float bt = (float)FM1_BLOCK_FRAMES / FS;
        if (env2_stage == 1) { env2_v += bt / maxf(e2->a, 0.001f); if (env2_v >= 1) { env2_v = 1; env2_stage = 2; } }
        else if (env2_stage == 2) env2_v += (e2->s - env2_v) * minf(1.0f, bt * 3.0f / maxf(e2->d, 0.01f));
        else if (env2_stage == 3) { env2_v -= env2_v * minf(1.0f, bt * 3.0f / maxf(e2->r, 0.005f)); if (env2_v < 0.0001f) { env2_v = 0; env2_stage = 0; } }
        float a = live.epath[GKE_LFO_VOLUME];
        ev = a > 0 ? 1.0f + a * (env2_v - 1.0f) : 1.0f + a * env2_v;   /* + the envelope shapes the level, - it ducks it */
        ep = live.epath[GKE_LFO_PAN] * env2_v;
        base = 1.0f - 0.5f * (absf(cv[0]) + absf(cv[1]));
    }
    for (unsigned k = 0; k < FM1_BLOCK_FRAMES; ++k) {
        s->lfo_ph += l->rate / FS; if (s->lfo_ph >= 1) s->lfo_ph -= 1;
        float w = lfo_wave(l->shape, s->lfo_ph), w2 = 0;
        if (!drums) { s->lfo_ph2 += live.lfo2.rate / FS; if (s->lfo_ph2 >= 1) s->lfo_ph2 -= 1; w2 = lfo_wave(live.lfo2.shape, s->lfo_ph2); }
        if (k == 0) { *lfo_out = w; if (!drums) lfo_w2 = w2; }
        if (ftype) {
            if ((k & 15U) == 0) {
                float fc = clampf(live.fcut * exp2f_(bass_cmod), 20.0f, FS * 0.42f);
                s->lg = 1.0f - expf_(-6.2831853f * fc / FS);
            }
            L[k] = ladder(s, L[k], ftype, fk, fdrv, fout);
        }
        float x = L[k], y = R ? R[k] : 0;
        for (unsigned b = 0; b < 6; ++b)
            if (s->on[b]) { x = bq_run(&s->eq[0][b], x); if (R) y = bq_run(&s->eq[1][b], y); }
        if (s->c.on) {
            float g = comp_gain(&s->c, maxf(absf(x), absf(y))), a = comp_fet_a(&s->c);
            x = comp_fet(a, x * g); y = comp_fet(a, y * g);
        }
        float g = drums ? 1.0f : maxf(0, (base + 0.5f * (cv[0] * w + cv[1] * w2)) * ev);
        s->lvl += (t->level - s->lvl) * lvl_k; s->mute += (mute_t - s->mute) * mute_k;
        g *= s->lvl * s->mute;
        float pan = drums ? t->pan : clampf(t->pan + cp[0] * w + cp[1] * w2 + ep, -1, 1);
        if (R) { x *= g; y *= g; pan_stereo(pan, &x, &y); outL[k] += x; outR[k] += y; }
        else { float pl, pr; pan_mono(pan, &pl, &pr); x *= g; outL[k] += x * pl; outR[k] += x * pr; }
    }
    s->gr = -s->c.g;
}

/* ------------------------------------------------------------------- FX */
enum { RV_A = 1557, RV_B = 1867, RV_C = 2251, RV_D = 2719, RV_TOTAL = RV_A + RV_B + RV_C + RV_D,
       PRE = 6656, AP_TOTAL = 142 + 107 + 379 + 277, DLY = 20480, CHO = 2048 };   /* PRE: 100 ms + the early reflections (47 ms) */
static AD const uint16_t rv_len[4] = {RV_A, RV_B, RV_C, RV_D};
static AD const uint16_t ap_len[4] = {142, 107, 379, 277};
static AD const float er_t[16] = {0.0043f, 0.0071f, 0.0094f, 0.0122f, 0.0151f, 0.0177f, 0.0203f, 0.0236f,
                                  0.0262f, 0.0291f, 0.0318f, 0.0347f, 0.0371f, 0.0402f, 0.0433f, 0.0466f};
static AD const float er_s[16] = {1, -1, 1, 1, -1, 1, -1, -1, 1, -1, 1, 1, -1, 1, -1, 1};
static CACHE_RAM int16_t rv_buf[RV_TOTAL];
static CACHE_RAM float ap_buf[AP_TOTAL];
static CACHE_RAM int16_t cho_buf[CHO];   /* x 8192, as the others */
static int16_t pre_buf[PRE], dly_buf[DLY];
static volatile uint8_t delay_lent;
void *gke_delay_borrow(size_t bytes)
{
    if (bytes > sizeof dly_buf || delay_lent) return NULL;
    delay_lent = 1; __asm__ volatile("" ::: "memory");   /* single core: the audio is not inside the delay now */
    return dly_buf;
}
void gke_delay_return(void)
{
    memset(dly_buf, 0, sizeof dly_buf);
    __asm__ volatile("" ::: "memory"); delay_lent = 0;
}
static struct {
    unsigned rv_pos[4], ap_pos[4], pre_w, aps, er_n, er_d[16];
    float g[4], lp[4], dk, wet, gate, gate_t, er_g[16], er_amp;
    float gb[4], lb[4], apg, mod_d, mph[4];   /* bass decay, diffusion, modulation */
    struct bq damp[2];
    unsigned dly_w, dly_half; float dly_t, dly_in, dly_y0, dly_y1; struct bq dtone;
    unsigned cho_w; float cho_ph;
    struct bq dist[2]; float da, dan;
    float ret[GKE_FX];
} fx;
static AC void fx_design(void)
{
    const struct gke_fx *r = &live.fx[GKE_FX_REVERB];
    unsigned ir = r->ir;
    float size = r->p[0], sec = ir == GKE_IR_GATE ? 0.3f : 0.4f + size * 5.6f;
    float rt = ir == GKE_IR_GATE ? 1.2f : sec;            /* the gate's tail is cut, below */
    float e = 0;
    for (unsigned i = 0; i < 4; ++i) {
        fx.g[i] = exp2f_(-3.0f * 3.32192809f * (float)rv_len[i] / (rt * FS));
        e += fx.g[i] * fx.g[i];
    }
    e *= 0.25f;
    fx.dk = ir == GKE_IR_PLATE ? 1.0f : 0.76f;
    /* Diffusion: the input allpasses' gain and count (dense from 0.5 up). */
    float diff = clampf(r->diff, 0, 1);
    fx.apg = 0.3f + 0.45f * diff;
    fx.aps = ir == GKE_IR_PLATE || diff >= 0.5f ? 4U : 2U;
    /* Bass decay: the lows below ~250 Hz decay over rt x bass. */
    float bm = clampf(r->bass > 0 ? r->bass : 1.0f, 0.5f, 2.0f);
    for (unsigned i = 0; i < 4; ++i)
        fx.gb[i] = minf(exp2f_(-3.0f * 3.32192809f * (float)rv_len[i] / (rt * bm * FS)), 0.9995f);
    /* Modulation: up to 16 samples of slow sweep on each line, chorusing the tail. */
    fx.mod_d = clampf(r->mod, 0, 1) * 8.0f;
    /* ConvolverNode normalisation: wet RMS = 0.00125 x sqrt(IR length in samples) per unit input. */
    float tail = ir == GKE_IR_ROOM ? 0.55f : 1.0f;
    float fdn = 0.5f / maxf(1.0f - e * (ir == GKE_IR_PLATE ? 1.0f : 0.7f), 0.001f);
    fx.wet = 0.00125f * sqrtf_(sec * FS) / sqrtf_(fdn) * tail;
    fx.er_n = ir == GKE_IR_ROOM ? 16U : 0U;
    for (unsigned i = 0; i < 16; ++i) { fx.er_d[i] = (unsigned)(er_t[i] * FS); fx.er_g[i] = er_s[i] * (1.0f - er_t[i] / 0.055f) * 1.6f; }
    fx.er_amp = 0.00125f * sqrtf_(sec * FS) / sqrtf_(fdn + 16.0f) * 0.6f;
    float df = 20000.0f * (1.0f - r->p[1]) * (1.0f - r->p[1]) + 800.0f;
    bq_set(&fx.damp[0], BQ_LP, df, 1, 0, FS); fx.damp[1] = fx.damp[0];
    bq_set(&fx.dtone, BQ_LP, live.fx[GKE_FX_DELAY].tone > 0 ? live.fx[GKE_FX_DELAY].tone : 4500, 1, 0, FS * 0.5f);
    const struct gke_fx *d = &live.fx[GKE_FX_DIST];
    fx.da = 1.0f + d->p[0] * 30.0f; fx.dan = 1.0f / tanhf_(fx.da);
    bq_set(&fx.dist[0], BQ_LP, 500.0f * exp2f_(d->p[1] * 5.2f), 1, 0, FS); fx.dist[1] = fx.dist[0];
}
static AC void fx_render(float *outL, float *outR)
{
    float ret_k = tc_coef(0.02f);
    for (unsigned i = 0; i < GKE_FX; ++i) {
        const struct gke_fx *f = &live.fx[i];
        float tgt = f->on ? f->p[2] * (i == GKE_FX_DIST ? 0.6f : 1.0f) : 0.0f;
        fx.ret[i] += (tgt - fx.ret[i]) * minf(1.0f, ret_k * (float)FM1_BLOCK_FRAMES);
        if (absf(fx.ret[i] - tgt) < 0.0005f) fx.ret[i] = tgt;
    }
    const struct gke_fx *rv = &live.fx[GKE_FX_REVERB];
    unsigned pd = (unsigned)(clampf(rv->pd, 0, 0.1f) * FS);   /* up to 100 ms (PRE holds 185 ms with the early reflections) */
    float dsec = gke_divs[live.fx[GKE_FX_DELAY].p[0] < (float)GKE_DIVS ? (unsigned)live.fx[GKE_FX_DELAY].p[0] : 4U] * 60.0f / maxf(eff_bpm(), 20.0f);
    float dtgt = clampf(dsec * FS * 0.5f, 2.0f, (float)(DLY - 4)), dk = tc_coef(0.05f) * 2.0f, fb = live.fx[GKE_FX_DELAY].p[1] * 0.92f;
    float cdep = live.fx[GKE_FX_CHORUS].p[1] * 0.006f * FS, crate = live.fx[GKE_FX_CHORUS].p[0] / FS;
    for (unsigned k = 0; k < FM1_BLOCK_FRAMES; ++k) {
        float l = 0, r = 0;
        /* reverb */
        if (fx.ret[0] > 0) {
            float in = (send_buf[0][0][k] + send_buf[0][1][k]) * 0.5f;
            pre_buf[fx.pre_w] = (int16_t)clampf(in * 8192.0f, -32767, 32767);
            float x = (float)pre_buf[(fx.pre_w + PRE - pd) % PRE] * (1.0f / 8192.0f), er = 0;
            for (unsigned i = 0; i < fx.er_n; ++i) er += (float)pre_buf[(fx.pre_w + PRE - pd - fx.er_d[i]) % PRE] * fx.er_g[i];
            fx.pre_w = (fx.pre_w + 1U) % PRE;
            unsigned base = 0;
            for (unsigned a = 0; a < fx.aps; ++a) {
                float *b = ap_buf + base, z = b[fx.ap_pos[a]], u = x + fx.apg * z;
                b[fx.ap_pos[a]] = u; x = z - fx.apg * u;
                if (++fx.ap_pos[a] >= ap_len[a]) fx.ap_pos[a] = 0;
                base += ap_len[a];
            }
            float o[4]; base = 0;
            static AD const float mrate[4] = {0.73f / FS, 0.91f / FS, 1.13f / FS, 0.57f / FS};
            for (unsigned i = 0; i < 4; ++i) {
                if (fx.mod_d > 0) {
                    /* A slow sine (parabola) moves the read point 0..2 x depth samples ahead. */
                    fx.mph[i] += mrate[i]; if (fx.mph[i] >= 1.0f) fx.mph[i] -= 1.0f;
                    float t = 2.0f * fx.mph[i] - 1.0f, sn = 4.0f * t * (1.0f - absf(t));
                    float off = fx.mod_d * (1.0f + sn);
                    unsigned io = (unsigned)off, a0 = fx.rv_pos[i] + io;
                    if (a0 >= rv_len[i]) a0 -= rv_len[i];
                    unsigned a1 = a0 + 1U >= rv_len[i] ? 0U : a0 + 1U;
                    float fr = off - (float)io;
                    o[i] = ((float)rv_buf[base + a0] * (1.0f - fr) + (float)rv_buf[base + a1] * fr) * (1.0f / 8192.0f);
                } else o[i] = (float)rv_buf[base + fx.rv_pos[i]] * (1.0f / 8192.0f);
                fx.lp[i] += (o[i] - fx.lp[i]) * fx.dk;
                base += rv_len[i];
            }
            float h0 = 0.5f * (fx.lp[0] + fx.lp[1] + fx.lp[2] + fx.lp[3]), h1 = 0.5f * (fx.lp[0] - fx.lp[1] + fx.lp[2] - fx.lp[3]);
            float h2 = 0.5f * (fx.lp[0] + fx.lp[1] - fx.lp[2] - fx.lp[3]), h3 = 0.5f * (fx.lp[0] - fx.lp[1] - fx.lp[2] + fx.lp[3]);
            float h[4] = {h0, h1, h2, h3};
            base = 0;
            for (unsigned i = 0; i < 4; ++i) {
                fx.lb[i] += (h[i] - fx.lb[i]) * 0.035f;   /* ~250 Hz: the lows decay on their own time */
                rv_buf[base + fx.rv_pos[i]] = (int16_t)clampf((x + fx.g[i] * (h[i] - fx.lb[i]) + fx.gb[i] * fx.lb[i]) * 8192.0f, -32767, 32767);
                if (++fx.rv_pos[i] >= rv_len[i]) fx.rv_pos[i] = 0;
                base += rv_len[i];
            }
            float wl = 0.5f * (o[0] + o[2]) * fx.wet + er * (1.0f / 8192.0f) * fx.er_amp, wr = 0.5f * (o[1] + o[3]) * fx.wet + er * (1.0f / 8192.0f) * fx.er_amp;
            if (rv->ir == GKE_IR_GATE) {   /* flat burst, hard cut after 0.24 s */
                if (absf(in) > 0.01f) fx.gate_t = 0.24f * FS;
                if (fx.gate_t > 0) { fx.gate_t -= 1; fx.gate = 1; } else fx.gate *= 0.9985f;
                wl *= fx.gate; wr *= fx.gate;
            }
            l += bq_run(&fx.damp[0], wl) * fx.ret[0]; r += bq_run(&fx.damp[1], wr) * fx.ret[0];
        }
        /* delay: mono line at 22.05 kHz (up to 0.93 s), tone lowpass in the feedback loop;
         * silent while the control task borrows its buffer (gke_delay_borrow) */
        if (fx.ret[1] > 0 && !delay_lent) {
            fx.dly_in += (send_buf[1][0][k] + send_buf[1][1][k]) * 0.25f;
            if (fx.dly_half) {
                fx.dly_t += (dtgt - fx.dly_t) * dk;
                float rp = (float)fx.dly_w - fx.dly_t; if (rp < 0) rp += DLY;
                unsigned i0 = (unsigned)rp; float fr = rp - (float)i0;
                float a = dly_buf[i0 % DLY], b = dly_buf[(i0 + 1U) % DLY];
                float y = bq_run(&fx.dtone, (a + (b - a) * fr) * (1.0f / 8192.0f));
                dly_buf[fx.dly_w] = (int16_t)clampf((fx.dly_in + fb * y) * 8192.0f, -32767, 32767);
                fx.dly_w = (fx.dly_w + 1U) % DLY; fx.dly_in = 0;
                fx.dly_y0 = fx.dly_y1; fx.dly_y1 = y;
            }
            fx.dly_half ^= 1U;
            float y = fx.dly_half ? 0.5f * (fx.dly_y0 + fx.dly_y1) : fx.dly_y1;
            l += y * fx.ret[1]; r += y * fx.ret[1];
        }
        /* chorus: two taps around 18 ms, swept in opposite directions, panned hard */
        if (fx.ret[2] > 0) {
            cho_buf[fx.cho_w] = (int16_t)clampf((send_buf[2][0][k] + send_buf[2][1][k]) * 8192.0f, -32767, 32767);
            fx.cho_ph += crate; if (fx.cho_ph >= 1) fx.cho_ph -= 1;
            float s = sinf_(TAU * fx.cho_ph), out[2];
            for (unsigned c = 0; c < 2; ++c) {
                float rp = (float)fx.cho_w - (0.018f * FS + (c ? -s : s) * cdep); if (rp < 0) rp += CHO;
                unsigned i0 = (unsigned)rp; float fr = rp - (float)i0, a = (float)cho_buf[i0 % CHO] * (1.0f / 8192.0f), b = (float)cho_buf[(i0 + 1U) % CHO] * (1.0f / 8192.0f);
                out[c] = a + (b - a) * fr;
            }
            fx.cho_w = (fx.cho_w + 1U) % CHO;
            l += out[0] * fx.ret[2]; r += out[1] * fx.ret[2];
        }
        /* distortion: waveshaper, tone lowpass */
        if (fx.ret[3] > 0) {
            l += bq_run(&fx.dist[0], shaper(send_buf[3][0][k], fx.da, fx.dan)) * fx.ret[3];
            r += bq_run(&fx.dist[1], shaper(send_buf[3][1][k], fx.da, fx.dan)) * fx.ret[3];
        }
        outL[k] += l; outR[k] += r;
    }
}

/* ------------------------------------------------------------ sequencer
 * scheduleStep / barEnd / tick of the web app, sample-accurate. */
static struct { uint8_t valid, scene, slot, step; float in; } pend;   /* a swung tick waits */
static float boff_in = -1;                                          /* scheduled synthOff */
/* Live recording: a lane just recorded ahead of the playhead is not played again on
 * its tick (bits 0-7 the lanes, 8 the bass). The metronome: a short tick (higher on
 * the bar), dry to the output; a count-in clicks the beats before the song starts. */
static uint8_t skip_tick = 255; static uint16_t skip_mask;
static volatile float click_gain;   /* while the song plays (0 = off) */
static float clk_y1, clk_y2, clk_c, clk_env, clk_dec, clk_amp;
static float cin_in; static uint16_t cin_k, cin_n; static uint8_t cin_scene, cin_slot; static float cin_gain;
static AC void click_start(unsigned bar, float gain)
{
    if (gain <= 0) return;
    float w = TAU * (bar ? 1760.0f : 1175.0f) / FS;
    clk_c = 2.0f * cosf_(w); clk_y1 = -sinf_(w); clk_y2 = -sinf_(2.0f * w);
    clk_env = 1.0f; clk_dec = decay_mul(0.012f); clk_amp = gain * (bar ? 0.5f : 0.36f);
}
static AC void click_render(float *o, unsigned n)
{
    for (unsigned k = 0; k < n; ++k) {
        if (clk_env < 0.0005f) { o[k] = 0; continue; }
        float y = clk_c * clk_y1 - clk_y2; clk_y2 = clk_y1; clk_y1 = y;
        o[k] = y * clk_env * clk_amp; clk_env *= clk_dec;
    }
}
GI unsigned is_var(unsigned s) { return s >= GK_V1 && s <= GK_V4; }
/* The engine steps in ticks, 48 per bar; notes sit on cells (see gk.h). */
static AD const int8_t tick_cells[12] = {0, -1, 1, 2, 3, -1, 4, -1, 5, 6, 7, -1};
GI int cell_of(unsigned t) { int k = tick_cells[t % 12U]; return k < 0 ? -1 : (int)(t / 12U * 8U) + k; }
GI unsigned len_of(const struct gk_pattern *p) { unsigned b = p->bars >= 1 && p->bars <= 4 ? p->bars : 1U; return b * GK_TICKS_BAR; }
GI float sd_of(void) { return FS * 240.0f / maxf(eff_bpm(), 20.0f) / (float)GK_TICKS_BAR; }
/* The cells that play on tick t: its own, and on AllTriplets the straight 16th before it. */
GI int play_cell(const struct gk_pattern *p, unsigned t, unsigned which)
{
    if (p->grid != GK_GRID_ALLT) return which ? -1 : cell_of(t);
    if (t & 1U) return -1;
    return which ? (t % 6U == 4U ? cell_of(t - 1U) : -1) : cell_of(t);
}
GI int note_on_tick(const struct gk_pattern *p, unsigned t)
{
    for (unsigned w = 0; w < 2; ++w) { int c = play_cell(p, t, w); if (c >= 0 && p->note[c]) return c; }
    return -1;
}
GI const struct gk_pattern *pat(unsigned sc, unsigned sl) { return pats && sc < GK_SCENES && sl < GK_SLOTS ? &pats[sc][sl] : NULL; }
static AC void schedule_step(unsigned sc, unsigned sl, unsigned t)
{
    const struct gk_pattern *p = pat(sc, sl);
    if (!p) return;
    unsigned len = len_of(p);
    float sd = sd_of();
    unsigned skip = 0;
    if (skip_tick == t) { skip = skip_mask; skip_tick = 255; skip_mask = 0; }
    for (unsigned w = 0; w < 2 && !tp.mute_d; ++w) {
        int c = play_cell(p, t, w);
        if (c < 0 || !(p->drum[c] & ~skip)) continue;
        unsigned v = p->dvel[c] ? p->dvel[c] : 100U;
        float vel = vel_of(v);
        for (unsigned l = 0; l < GK_LANES; ++l) if (((p->drum[c] & ~skip) >> l) & 1U) { drum_trigger(l, vel, -1); out_drum(l, v); }
    }
    unsigned synth = live.synth.type != GKE_GTR;
    if (tp.mute_b) { if (bass_slide && synth) bass_off(); bass_slide = 0; bass_tail = 0; return; }
    if (arp_active()) { bass_slide = 0; bass_tail = 0; return; }   /* the arpeggiator has the bass */
    int c = note_on_tick(p, t);
    if (c >= 0 && (skip & 0x100U)) { bass_slide = 0; bass_tail = (uint8_t)((p->blen[c] ? p->blen[c] : 1U) - 1U); return; }   /* played live */
    if (c >= 0) {
        unsigned flags = p->bflag[c], ln = p->blen[c] ? p->blen[c] : 1U, slide = (flags >> 1) & 1U;
        unsigned nx = t + ln < len && note_on_tick(p, t + ln) >= 0;
        slide = slide && nx;
        /* The gate shortens the note's last step: a 1/16 (3 ticks) or a 1/16T (2). */
        unsigned u = t % 3U == 0 ? 3U : 2U;
        if (u > ln) u = ln;
        unsigned v = p->bvel[c] ? p->bvel[c] : (flags & 1U) ? 127U : 95U;
        float dur = slide ? sd * ((float)ln + 0.05f * (float)u) : sd * ((float)(ln - u) + live.gate * (float)u);
        if (synth) { bass_on(p->note[c], vel_of(v), bass_slide); boff_in = slide ? -1.0f : dur; }
        else { bass_on(p->note[c], vel_of(v), 0); boff_in = slide ? dur + sd * (float)u * 0.6f : dur; }
        out_bass_on(p->note[c], v, synth && bass_slide);
        bass_slide = (uint8_t)slide; bass_tail = (uint8_t)(ln - 1U);
    } else if (bass_tail > 0) --bass_tail;
    else { if (bass_slide && synth) bass_off(); bass_slide = 0; }
}
static AC void bar_end(void)
{
    unsigned s = tp.slot;
    if (tp.loop) {
        /* Loop: no intro / fill / outro rules; the slot plays again unless another was chosen. */
        if (tp.q_scene != GK_NONE) { tp.scene = tp.q_scene; tp.q_scene = GK_NONE; }
        unsigned q = tp.q_outro != GK_NONE ? tp.q_outro : tp.q_fill != GK_NONE ? tp.q_fill : tp.q_var;
        tp.q_var = tp.q_fill = tp.q_outro = GK_NONE;
        if (q != GK_NONE) { tp.slot = (uint8_t)q; if (q >= GK_V1 && q <= GK_V4) tp.active_var = (uint8_t)q; }
        return;
    }
    if (s == GK_O1 || s == GK_O2) { tp.running = 0; bass_off(); return; }
    if (tp.q_scene != GK_NONE) { tp.scene = tp.q_scene; tp.q_scene = GK_NONE; }
    if (tp.q_outro != GK_NONE) { tp.slot = tp.q_outro; tp.q_outro = GK_NONE; return; }
    if (tp.q_fill != GK_NONE) { tp.slot = tp.q_fill; tp.q_fill = GK_NONE; return; }
    if (s <= GK_I2) tp.active_var = GK_V1;
    if (tp.q_var != GK_NONE) { tp.active_var = tp.q_var; tp.q_var = GK_NONE; }
    tp.slot = tp.active_var;
}
static AC void step_boundary(void)
{
    const struct gk_pattern *p = pat(tp.scene, tp.slot);
    if (!p) { tp.running = 0; return; }
    unsigned i = tp.step, len = len_of(p);
    if (i >= len) i = 0;
    /* Swing delays the straight offbeat 16ths only (AllTriplets has none). */
    float sd = sd_of(), sw = i % 6U == 3U && p->grid != GK_GRID_ALLT ? live.swing * 3.0f * sd * 0.66f : 0;
    if (sw > 0) { pend.valid = 1; pend.scene = tp.scene; pend.slot = tp.slot; pend.step = (uint8_t)i; pend.in = sw; }
    else schedule_step(tp.scene, tp.slot, i);
    if (i % 12U == 0) click_start(i % GK_TICKS_BAR == 0, click_gain);
    next_in += sd;
    if (++i >= len) { i = 0; bar_end(); }
    tp.step = (uint8_t)i;
    const struct gk_pattern *q = pat(tp.scene, tp.slot);
    tp.length = (uint8_t)(q ? len_of(q) : GK_TICKS_BAR);
}

/* ----------------------------------------------------------------- MIDI
 * The routing task queues short messages here (single producer); the audio
 * interrupt plays them at the start of each block. */
enum { MQ = 128, CLK_SPAN = 24 };
static volatile uint32_t mq[MQ];
static volatile unsigned mq_w, mq_r;
static void mq_fence(void)
{
#ifndef FM1_HOST_TEST
    __asm__ volatile("csync" ::: "memory");
#endif
}
void gke_midi_push(const uint8_t *m, unsigned n)
{
    if (!m || !n || n > 3) return;
    unsigned w = mq_w;
    if (w - mq_r >= MQ) return;   /* full: drop */
    mq[w & (MQ - 1U)] = m[0] | (n > 1 ? (uint32_t)m[1] << 8 : 0) | (n > 2 ? (uint32_t)m[2] << 16 : 0);
    mq_fence();
    mq_w = w + 1U;
}
static uint32_t blocks;                    /* rendered blocks: the clock's time base */
static uint32_t clk_at[CLK_SPAN];          /* sample times of the last pulses */
static unsigned clk_n, pulse_acc;
static uint8_t start_out, stop_out;        /* MIDI Start / Stop to send */
static volatile uint8_t out_flush;         /* from the control task: end sent notes (1 drums, 2 bass) */
static uint8_t bass_held[8], bass_nheld, bass_vel = 100;
GI int map_lane(unsigned note)
{
    if (glob.map) return note >= 36 && note < 36 + GK_LANES ? (int)note - 36 : -1;
    switch (note) {
    case 35: case 36: return 0;
    case 38: case 40: return 1;
    case 42: case 44: return 2;
    case 46: return 3;
    case 39: return 4;
    case 41: case 43: case 45: return 5;
    case 47: case 48: case 50: return 6;
    case 49: case 51: case 52: case 55: case 57: return 7;
    default: return -1;
    }
}
/* Transport (audio side; gke_start / gke_stop take the lock and do the same). */
static AC void tp_start(unsigned slot, float first_in)
{
    tp.slot = (uint8_t)slot; tp.step = 0;
    if (is_var(slot)) tp.active_var = (uint8_t)slot;
    tp.q_var = tp.q_fill = tp.q_outro = tp.q_scene = GK_NONE;
    bass_slide = bass_tail = 0; pend.valid = 0;
    next_in = first_in;
    const struct gk_pattern *p = pat(tp.scene, slot);
    tp.length = (uint8_t)(p ? len_of(p) : GK_TICKS_BAR);
    tp.running = 1; start_out = 1; pulse_acc = 0;
}
static AC void tp_stop(void)
{
    tp.running = 0; pend.valid = 0;
    tp.q_var = tp.q_fill = tp.q_outro = GK_NONE;
    if (tp.q_scene != GK_NONE) { tp.scene = tp.q_scene; tp.q_scene = GK_NONE; }
    bass_off(); stop_out = 1;
}
GI unsigned pulses_per_step(void) { return 96U / GK_TICKS_BAR; }   /* 24 per beat: 2 per tick */
static AC void clock_event(unsigned st)
{
    uint32_t now = blocks * FM1_BLOCK_FRAMES;
    if (st == 0xf8) {
        if (clk_n && now - clk_at[(clk_n - 1U) % CLK_SPAN] > (uint32_t)FS) clk_n = 0;   /* a gap: start measuring again */
        clk_at[clk_n % CLK_SPAN] = now; ++clk_n;
        if (clk_n >= 3) {
            unsigned span = clk_n - 1U < CLK_SPAN - 1U ? clk_n - 1U : CLK_SPAN - 1U;
            uint32_t dt = now - clk_at[(clk_n - 1U - span) % CLK_SPAN];
            if (dt) ext_bpm = clampf(60.0f * FS * (float)span / (24.0f * (float)dt), 20.0f, 300.0f);
        }
        if (glob.follow && tp.running) {
            /* Steps follow the pulses: the step plays on its pulse. */
            if (pulse_acc == 0) step_boundary();
            if (++pulse_acc >= pulses_per_step()) pulse_acc = 0;
            next_in = 1e30f;
        }
        return;
    }
    if (!glob.follow && !glob.transport_in) return;
    /* Start / Stop that came in are not sent back out. */
    if (st == 0xfa) { tp_start(tp.active_var, glob.follow ? 1e30f : 0.0f); start_out = 0; }
    else if (st == 0xfb && !tp.running) { tp.running = 1; pulse_acc = 0; next_in = glob.follow ? 1e30f : 0.0f; }
    else if (st == 0xfc && tp.running) { tp_stop(); stop_out = 0; }
}
/* ---------------------------------------------------------- arpeggiator
 * The held bass notes (sorted, or in the order played) play one per step of
 * the rate, over 1-4 octaves. While the song plays, its steps fall on the
 * song's grid; stopped, it runs from the first key. While it holds notes the
 * pattern's bass rests. */
static uint8_t arp_notes[16], arp_order[16], arp_keys, arp_vel = 100, arp_cur = 255;
static volatile uint8_t arp_reset;
static unsigned arp_k, arp_rnd = 1;
static float arp_in = -1;                  /* samples to the next arp step, <0 idle */
static AD const uint8_t arp_divs[GKE_ARP_RATES] = {4, 8, 12, 16, 24, 32};
GI float arp_period(void) { return FS * 240.0f / maxf(eff_bpm(), 20.0f) / (float)arp_divs[glob.arp_rate < GKE_ARP_RATES ? glob.arp_rate : 3]; }
/* Samples to the next point of the rate's grid in the playing song, or -1 if free running. */
static AC float arp_sync(float period, unsigned first)
{
    if (!tp.running || glob.follow) return -1;
    float sd = FS * 240.0f / maxf(eff_bpm(), 20.0f) / (float)GK_TICKS_BAR, bar = sd * (float)GK_TICKS_BAR;
    float pos = (float)tp.step * sd - next_in;
    while (pos < 0) pos += bar;
    float rem = pos - (float)(int)(pos / period) * period, wait = period - rem;
    if (first) return rem < period * 0.03f ? 0.0f : wait;
    return wait < period * 0.25f ? wait + period : wait;
}
static AC void arp_stop(void)
{
    arp_n = arp_keys = 0; arp_in = -1;
    if (arp_cur != 255) { arp_cur = 255; bass_off(); boff_in = -1; }
}
static AC void arp_step(void)
{
    float period = arp_period();
    unsigned oct = glob.arp_range < 4 ? glob.arp_range + 1U : 1U, total = arp_n * oct, i = 0;
    if (!total) { arp_in = -1; return; }
    switch (glob.arp_dir) {
    case 1: i = total - 1U - arp_k % total; break;                                    /* DOWN */
    case 2: { unsigned cyc = total > 1 ? 2U * total - 2U : 1U, k = arp_k % cyc;           /* UP-DOWN */
              i = k < total ? k : cyc - k; break; }
    case 3: arp_rnd = arp_rnd * 1103515245U + 12345U; i = (arp_rnd >> 16) % total; break; /* RANDOM */
    default: i = arp_k % total; break;                                                /* UP, AS PLAYED */
    }
    ++arp_k;
    unsigned base = glob.arp_dir == 4 ? arp_order[i % arp_n] : arp_notes[i % arp_n];
    unsigned note = base + 12U * (i / arp_n);
    if (note > 127) note = 127;
    unsigned synth = live.synth.type != GKE_GTR, legato = glob.arp_gate >= 3 && synth && arp_cur != 255;
    bass_on(note, vel_of(arp_vel), legato);
    out_bass_on(note, arp_vel, legato);
    arp_cur = (uint8_t)note;
    boff_in = glob.arp_gate >= 3 ? -1.0f : period * 0.25f * (float)(glob.arp_gate + 1U);
    float w = arp_sync(period, 0);
    arp_in = w >= 0 ? w : period;
}
static AC void arp_key(unsigned note, unsigned vel, unsigned on)
{
    if (on) {
        if (glob.arp_hold && !arp_keys) arp_n = 0;   /* a new chord */
        ++arp_keys;
        unsigned i = 0;
        while (i < arp_n && arp_notes[i] != note) ++i;
        if (i == arp_n && arp_n < sizeof arp_notes) {
            unsigned j = arp_n;
            while (j > 0 && arp_notes[j - 1U] > note) { arp_notes[j] = arp_notes[j - 1U]; --j; }
            arp_notes[j] = (uint8_t)note; arp_order[arp_n] = (uint8_t)note; ++arp_n;
            if (arp_n == 1) { arp_k = 0; float w = arp_sync(arp_period(), 1); arp_in = w >= 0 ? w : 0.0f; }
        }
        arp_vel = (uint8_t)(vel ? vel : 100U);
    } else {
        if (arp_keys) --arp_keys;
        if (glob.arp_hold) return;
        unsigned n = arp_n, i = 0, j = 0;
        while (i < n && arp_notes[i] != note) ++i;
        while (j < n && arp_order[j] != note) ++j;
        if (i == n) return;
        for (; i + 1U < n; ++i) arp_notes[i] = arp_notes[i + 1U];
        for (; j + 1U < n; ++j) arp_order[j] = arp_order[j + 1U];
        arp_n = (uint8_t)(n - 1U);
        if (!arp_n) arp_stop();
    }
}
/* A bass note from the keys or MIDI in: the arpeggiator's, or played mono
 * (last note wins; releasing it goes back to a note still held). */
static AC void bass_input(unsigned a, unsigned v, unsigned on)
{
    if (glob.arp_on) { arp_key(a, v, on); return; }
    unsigned i = 0, top = bass_nheld ? bass_held[bass_nheld - 1U] : 255U;
    while (i < bass_nheld && bass_held[i] != a) ++i;
    if (i < bass_nheld) { for (; i + 1U < bass_nheld; ++i) bass_held[i] = bass_held[i + 1U]; --bass_nheld; }
    unsigned legato = live.synth.type != GKE_GTR;
    if (on) {
        if (bass_nheld == sizeof bass_held) { for (i = 0; i + 1U < bass_nheld; ++i) bass_held[i] = bass_held[i + 1U]; --bass_nheld; }
        bass_held[bass_nheld++] = (uint8_t)a; bass_vel = (uint8_t)v;
        bass_on(a, vel_of(v), top != 255U && legato);
        out_bass_on(a, v, top != 255U && legato);
        boff_in = -1;
    } else if (a == top) {
        if (bass_nheld) { bass_on(bass_held[bass_nheld - 1U], vel_of(bass_vel), legato); out_bass_on(bass_held[bass_nheld - 1U], bass_vel, legato); boff_in = -1; }
        else bass_off();
    }
}
static AC void midi_event(uint32_t e)
{
    unsigned st = e & 255U, a = (e >> 8) & 127U, b = (e >> 16) & 127U;
    if (st >= 0xf8) { clock_event(st); return; }
    unsigned type = st & 0xf0U, ch = st & 15U;
    if (type == 0x90 && !b) type = 0x80;
    if (type != 0x90 && type != 0x80) return;
    unsigned v = glob.fixed ? 100U : b;
    from_midi = 1;
    if (ch == glob.in_drum && type == 0x90) { int l = map_lane(a); if (l >= 0) drum_trigger((unsigned)l, vel_of(v), -1); }
    if (ch == glob.in_bass) bass_input(a, v, type == 0x90);
    from_midi = 0;
}
static AC void midi_block(void)
{
    ++blocks;
    unsigned r = mq_r;
    for (unsigned work = 0; work < MQ && r != mq_w; ++work, ++r) { mq_fence(); midi_event(mq[r & (MQ - 1U)]); }
    mq_fence(); mq_r = r;
    /* The followed clock stopped: back to the song's tempo. */
    if (clk_n && blocks * FM1_BLOCK_FRAMES - clk_at[(clk_n - 1U) % CLK_SPAN] > (uint32_t)(FS / 2)) { clk_n = 0; ext_bpm = 0; }
    /* Sent drum notes end after 50 ms (at once when the settings changed). */
    unsigned flush = out_flush; out_flush = 0;
    for (unsigned l = 0; l < GK_LANES; ++l)
        if (dout_left[l] > 0 && ((flush & 1U) || (dout_left[l] -= (float)FM1_BLOCK_FRAMES) <= 0)) {
            dout_left[l] = 0;
            groove_midi_gk(0, 0x80U | (sent_drum_ch & 15U), sent_lane_note[l], 0);
        }
    if (flush & 2U) out_bass_off();
}
unsigned gke_ext_tempo10(void) { float b = ext_bpm; return glob.follow && b > 0 ? (unsigned)(b * 10.0f + 0.5f) : 0U; }
void gke_global_set(const struct gke_global *g)
{
    LOCK();
    if (g->out_drum != glob.out_drum || g->out_bass != glob.out_bass || g->out_notes != glob.out_notes || g->map != glob.map)
        out_flush = 3;   /* end the notes sent with the old settings */
    unsigned lim = g->limiter != glob.limiter || g->ceiling != glob.ceiling;
    if (g->arp_on != glob.arp_on || (!g->arp_hold && glob.arp_hold)) arp_reset = 1;   /* off, or hold let go: the notes end */
    glob = *g;
    if (lim) live_dirty = 1;
    UNLOCK();
}

/* --------------------------------------------------------------- render */
static uint8_t designed;
static AC void design_all(void)
{
    strip_design(&st_drums, &live.drums);
    strip_design(&st_bass, &live.bass);
    for (unsigned l = 0; l < GK_LANES; ++l) comp_set(&lane_c[l], &live.lane[l].comp, 4, 1);
    struct gke_comp lim = {glob.limiter, (float)glob.ceiling, 20, 0.002f, 0.1f};
    comp_set(&limiter, &lim, 0, 0);
    fx_design();
}
AC void gke_render(int32_t *out)
{
    static float mixL[FM1_BLOCK_FRAMES], mixR[FM1_BLOCK_FRAMES], clk_buf[FM1_BLOCK_FRAMES];
    if (flash_busy) {   /* the app is writing Flash: no audio code may touch it (kit, tables) */
        for (unsigned k = 0; k < 2U * FM1_BLOCK_FRAMES; ++k) out[k] = 0;
        return;
    }
    if (live_dirty || !designed) { live_dirty = 0; designed = 1; design_all(); }
    for (unsigned k = 0; k < FM1_BLOCK_FRAMES; ++k) {
        mixL[k] = mixR[k] = 0; bass_buf[k] = 0; drum_buf[0][k] = drum_buf[1][k] = 0;
        for (unsigned l = 0; l < GK_LANES; ++l) lane_buf[l][0][k] = lane_buf[l][1][k] = 0;
        for (unsigned f = 0; f < GKE_FX; ++f) send_buf[f][0][k] = send_buf[f][1][k] = 0;
    }
    midi_block();
    /* Auditions from the control task (and out as MIDI notes). */
    if (hit_mask) {
        unsigned m = hit_mask; hit_mask = 0;
        for (unsigned l = 0; l < GK_LANES; ++l) if ((m >> l) & 1U) { drum_trigger(l, vel_of(hit_vel[l]), -1); out_drum(l, hit_vel[l]); }
    }
    if (arp_reset) { arp_reset = 0; arp_stop(); bass_nheld = 0; }
    if (note_req & 0x8000U) { note_req = 0; if (!arp_active()) bass_off(); }
    for (unsigned r = kq_r; r != kq_w; ++r) {
        mq_fence();
        unsigned e = kq[r & (KQ - 1U)];
        bass_input(e & 127U, (e >> 7) & 127U, ((e >> 7) & 127U) != 0);
        kq_r = r + 1U;
    }
    unsigned timed = tp.running && !glob.follow;
    if (timed && start_out && next_in <= (float)FM1_BLOCK_FRAMES) { start_out = 0; groove_midi_transport(0, 0xfa); }   /* Start, then this block's first pulse */
    if (stop_out) { stop_out = 0; if (!glob.follow) groove_midi_transport(0, 0xfc); }
    if (glob.follow) start_out = 0;
    float dfx_t = tp.mute_d ? 0.0f : 1.0f;
    dfx += (dfx_t - dfx) * minf(1.0f, tc_coef(0.01f) * FM1_BLOCK_FRAMES);
    unsigned pos = 0;
    while (pos < FM1_BLOCK_FRAMES) {
        if (timed && next_in <= 0) step_boundary();
        if (cin_n && cin_in <= 0) {
            if (cin_k % 12U == 0) click_start(cin_k % GK_TICKS_BAR == 0, cin_gain);
            cin_in += sd_of();
            if (++cin_k >= cin_n) { cin_n = 0; tp.scene = cin_scene; tp_start(cin_slot, cin_in); }
        }
        if (pend.valid && pend.in <= 0) { pend.valid = 0; schedule_step(pend.scene, pend.slot, pend.step); }
        if (boff_in >= 0 && boff_in <= 0.5f) { boff_in = -1; bass_off(); if (arp_cur != 255) arp_cur = 255; }
        if (arp_in >= 0 && arp_in <= 0.5f) { if (arp_active()) arp_step(); else arp_in = -1; }
        unsigned n = FM1_BLOCK_FRAMES - pos;
        if (timed && next_in < (float)n) n = next_in < 1 ? 1U : (unsigned)(next_in + 0.999f);
        if (cin_n && cin_in < (float)n) n = cin_in < 1 ? 1U : (unsigned)(cin_in + 0.999f);
        if (pend.valid && pend.in < (float)n) n = pend.in < 1 ? 1U : (unsigned)(pend.in + 0.999f);
        if (boff_in > 0.5f && boff_in < (float)n) n = boff_in < 1 ? 1U : (unsigned)(boff_in + 0.999f);
        if (arp_in > 0.5f && arp_in < (float)n) n = arp_in < 1 ? 1U : (unsigned)(arp_in + 0.999f);
        if (n > FM1_BLOCK_FRAMES - pos) n = FM1_BLOCK_FRAMES - pos;
        drums_render(pos, n);
        bass_render(pos, n);
        click_render(clk_buf + pos, n);
        if (timed) next_in -= (float)n;
        if (cin_n) cin_in -= (float)n;
        if (pend.valid) pend.in -= (float)n;
        /* Countdowns (-1 = idle) stop at 0: the rounded-up n can pass it. */
        if (boff_in > 0) { boff_in -= (float)n; if (boff_in < 0) boff_in = 0; }
        if (arp_in > 0) { arp_in -= (float)n; if (arp_in < 0) arp_in = 0; }
        pos += n;
    }
    /* Lane compressors into the drum track. */
    for (unsigned l = 0; l < GK_LANES; ++l) {
        struct comp *c = &lane_c[l];
        float *L = lane_buf[l][0], *R = lane_buf[l][1];
        for (unsigned k = 0; k < FM1_BLOCK_FRAMES; ++k) {
            if (!c->on) { drum_buf[0][k] += L[k]; drum_buf[1][k] += R[k]; continue; }
            float g = comp_gain(c, maxf(absf(L[k]), absf(R[k]))), a = comp_fet_a(c);
            drum_buf[0][k] += comp_fet(a, L[k] * g); drum_buf[1][k] += comp_fet(a, R[k] * g);
        }
    }
    strip_run(&st_drums, &live.drums, drum_buf[0], drum_buf[1], mixL, mixR, tp.mute_d, 1, &lfo_val[0]);
    float m = live.master * 0.6f;   /* the meters read the tracks as they reach the limiter */
    meter_run(0, mixL, mixR, m);
    /* The bass sends are taken after its strip (post fader). */
    static float bL[FM1_BLOCK_FRAMES], bR[FM1_BLOCK_FRAMES];
    for (unsigned k = 0; k < FM1_BLOCK_FRAMES; ++k) bL[k] = bR[k] = 0;
    strip_run(&st_bass, &live.bass, bass_buf, NULL, bL, bR, tp.mute_b, 0, &lfo_val[1]);
    meter_run(1, bL, bR, m);
    for (unsigned k = 0; k < FM1_BLOCK_FRAMES; ++k) {
        mixL[k] += bL[k]; mixR[k] += bR[k];
        for (unsigned f = 0; f < GKE_FX; ++f)
            if (live.bsend[f] > 0) { send_buf[f][0][k] += bL[k] * live.bsend[f]; send_buf[f][1][k] += bR[k] * live.bsend[f]; }
    }
    fx_render(mixL, mixR);
    if (!glob.follow) groove_midi_clock(0, (unsigned)(live.bpm + 0.5f));   /* MIDI clock out (when on) */
    /* master -> pre (0.6) -> limiter (-8 dB, 20:1, 2 ms / 100 ms). */
    for (unsigned k = 0; k < FM1_BLOCK_FRAMES; ++k) {
        float l = mixL[k] * m, r = mixR[k] * m, g = comp_gain(&limiter, maxf(absf(l), absf(r)));
        l = clampf(l * g + clk_buf[k], -1, 1); r = clampf(r * g + clk_buf[k], -1, 1);
        out[2 * k] = (int32_t)(l * 8388607.0f); out[2 * k + 1] = (int32_t)(r * 8388607.0f);
    }
}

/* -------------------------------------------------------------- control */
void gke_init(const struct gk_pattern (*patterns)[GK_SLOTS])
{
    memset(rv_buf, 0, sizeof rv_buf); memset(ap_buf, 0, sizeof ap_buf); memset(cho_buf, 0, sizeof cho_buf);   /* cache RAM */
    pats = patterns;
    struct gke_sound s; gke_defaults(&s);
    tp.running = 0; tp.scene = 0; tp.slot = tp.active_var = GK_V1;
    tp.q_var = tp.q_fill = tp.q_outro = tp.q_scene = GK_NONE; tp.length = GK_TICKS_BAR;
    gke_publish(&s);
}
void gke_publish(const struct gke_sound *s)
{
    /* Engine kits (and sampled kits without samples): measure each lane's peak once. */
    static struct { uint8_t kit, snd, valid; float d, p; } seen[GK_LANES];
    float peak[GK_LANES];
    const struct gke_kit *kit = &gke_kits[s->kit < GKE_KITS ? s->kit : 0];
    for (unsigned l = 0; l < GK_LANES; ++l) {
        const struct gke_lane *L = &s->lane[l];
        unsigned snd = L->snd < kit->sounds ? L->snd : 0U;
        float d = L->d, p = kit->engine ? L->p : 0;
        if (!seen[l].valid || seen[l].kit != s->kit || seen[l].snd != snd || seen[l].d != d || seen[l].p != p) {
            peak[l] = recipe_peak(kit->engine ? kit->engine : 2U, kit->role[snd], d, p);
            seen[l].valid = 1; seen[l].kit = s->kit; seen[l].snd = (uint8_t)snd; seen[l].d = d; seen[l].p = p;
        } else peak[l] = lane_peak[l];
    }
    LOCK();
    live = *s;
    for (unsigned l = 0; l < GK_LANES; ++l) lane_peak[l] = peak[l];
    live_dirty = 1;
    UNLOCK();
}
void gke_samples_bind(const uint8_t *const data[GK_LANES], const uint32_t bytes[GK_LANES], const uint32_t frames[GK_LANES])
{
    { LOCK(); samples_ready = 0; UNLOCK(); }
    for (unsigned l = 0; l < GK_LANES; ++l) {
        kit_data[l] = NULL; kit_frames[l] = 0;
        if (!data || !data[l] || !frames[l]) continue;
        uint32_t n = bytes[l] / 228U * 228U;
        if (!n) continue;
        kit_data[l] = data[l];   /* in Flash */
        kit_frames[l] = n / 228U * 320U < frames[l] ? n / 228U * 320U : frames[l];
    }
    { LOCK(); samples_ready = 1; UNLOCK(); }
}
void gke_transport_read(struct gke_transport *t) { LOCK(); *t = tp; UNLOCK(); }
void gke_start(unsigned scene, unsigned slot)
{
    if (scene >= GK_SCENES || slot >= GK_SLOTS) return;
    LOCK();
    tp.scene = (uint8_t)scene;
    tp_start(slot, glob.follow ? 1e30f : 0.06f * FS);   /* following: step 0 on the next pulse */
    UNLOCK();
}
void gke_stop(void)
{
    LOCK();
    unsigned gtr = live.synth.type == GKE_GTR;
    tp.running = 0; pend.valid = 0; cin_n = 0;
    tp.q_var = tp.q_fill = tp.q_outro = GK_NONE;
    if (tp.q_scene != GK_NONE) { tp.scene = tp.q_scene; tp.q_scene = GK_NONE; }
    if (!gtr) note_req = 0x8000U;   /* synthOff */
    else out_flush |= 2U;           /* the guitar rings on; its MIDI note ends */
    stop_out = 1;
    UNLOCK();
}
void gke_click(float gain) { click_gain = gain; }
void gke_count_in(unsigned scene, unsigned slot, unsigned beats, float gain)
{
    if (scene >= GK_SCENES || slot >= GK_SLOTS) return;
    if (!beats || glob.follow) { gke_start(scene, slot); return; }
    LOCK();
    cin_scene = (uint8_t)scene; cin_slot = (uint8_t)slot; cin_k = 0; cin_n = (uint16_t)(beats * 12U);
    cin_gain = gain; cin_in = 0.06f * FS;
    UNLOCK();
}
unsigned gke_count_left(void)
{
    LOCK();
    unsigned n = cin_n ? (cin_n - cin_k + 11U) / 12U : 0U;
    UNLOCK();
    return n;
}
int gke_play_pos16(void)
{
    LOCK();
    int r = -1;
    if (tp.running && tp.length) {
        float t = (float)tp.step;
        if (next_in < 1e29f) t -= next_in / sd_of();
        else t -= pulse_acc ? 1.0f : 0.5f;   /* following the clock: two pulses a tick */
        float L = (float)tp.length;
        while (t < 0) t += L;
        while (t >= L) t -= L;
        r = (int)(t * 16.0f);
    }
    UNLOCK();
    return r;
}
void gke_rec_skip(unsigned tick, unsigned lanes)
{
    LOCK();
    /* Only a tick the sequencer has still to play (within a beat). */
    unsigned len = tp.length ? tp.length : GK_TICKS_BAR;
    if (tp.running && (tick + len - tp.step) % len < 12U) {
        if (skip_tick != tick) skip_mask = 0;
        skip_tick = (uint8_t)tick; skip_mask |= (uint16_t)lanes;
    }
    UNLOCK();
}
void gke_loop(unsigned on) { LOCK(); tp.loop = on != 0; UNLOCK(); }
void gke_queue(unsigned which, unsigned value)
{
    uint8_t v = (uint8_t)(value < 256 ? value : GK_NONE);
    LOCK();
    if (which == 0) tp.q_var = v; else if (which == 1) tp.q_fill = v; else if (which == 2) tp.q_outro = v;
    else if (which == 3) { if (tp.running) tp.q_scene = v; else if (v < GK_SCENES) tp.scene = v; }
    UNLOCK();
}
void gke_set_active_var(unsigned var) { if (is_var(var)) { LOCK(); tp.active_var = (uint8_t)var; UNLOCK(); } }
void gke_mute(unsigned bass, unsigned on) { LOCK(); if (bass) tp.mute_b = (uint8_t)!!on; else tp.mute_d = (uint8_t)!!on; UNLOCK(); }
void gke_drum_hit(unsigned lane, unsigned velocity)
{
    if (lane >= GK_LANES) return;
    LOCK(); hit_vel[lane] = (uint8_t)(velocity > 127 ? 127 : velocity); hit_mask |= (uint16_t)(1U << lane); UNLOCK();
}
void gke_bass_note(unsigned note, unsigned velocity)
{
    unsigned w = kq_w;
    if (w - kq_r >= KQ) return;   /* full: dropped */
    kq[w & (KQ - 1U)] = (uint16_t)((note & 127U) | (velocity > 127 ? 127U : velocity) << 7);
    mq_fence();
    kq_w = w + 1U;
}
unsigned gke_arp_count(void) { return glob.arp_on ? arp_n : 0U; }
unsigned gke_hits_take(void)
{
    LOCK();
    unsigned h = hit_bits; hit_bits = 0;
    UNLOCK();
    return h;
}
unsigned gke_reduction_db(unsigned which) { return (gke_reduction_x10(which) + 5U) / 10U; }
unsigned gke_reduction_x10(unsigned which)
{
    float g = which == 0 ? st_drums.gr : which == 1 ? st_bass.gr : which == 2 ? -limiter.g
            : which < 3 + GK_LANES && lane_c[which - 3].on ? -lane_c[which - 3].g : 0;
    return g > 0 ? (unsigned)(g * 10.0f + 0.5f) : 0U;
}
int gke_meter_db(unsigned which)
{
    float p = which < 2 ? meter_pk[which] : 0, lv = 1.0f;
    int db = 0;
    while (db > -60 && p < lv) { lv *= 0.891251f; --db; }   /* 1 dB steps */
    return db;
}
#ifdef FM1_OPEN_WEB
__attribute__((export_name("sim_gke_meter"))) void sim_gke_meter(unsigned which, unsigned permille) { if (which < 2) meter_pk[which] = (float)permille / 1000.0f; }
/* Browser simulator test hook: arpeggiator state (0 samples to the next step, 1 steps played, 2 notes held, 3 samples to the note's end). */
__attribute__((export_name("sim_gke_arp"))) int sim_gke_arp(unsigned w)
{
    return w == 0 ? (int)arp_in : w == 1 ? (int)arp_k : w == 2 ? (int)arp_n : (int)boff_in;
}
#endif

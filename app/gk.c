/* SPDX-License-Identifier: GPL-3.0-only WITH GPL-3.0-linking-exception
 * Groove Keystone (GK) performance layer. See gk.h. */
#include "gk.h"
#include "gk_flash.h"
#include "instrument.h"
#include "gk_master.h"
#include "gke.h"
#include <string.h>

#ifdef FM1_HOST_TEST
#include <stdatomic.h>
#define GK_WORD _Atomic(unsigned)
#else
#define GK_WORD volatile unsigned
#endif

/* ------------------------------------------------------------------ data */
enum { GK_PATTERN_BYTES = 2 + 6 * GK_STEPS };
_Static_assert(sizeof(struct gk_pattern) == GK_PATTERN_BYTES, "gk pattern layout");
static struct gk_pattern store[GK_SCENES][GK_SLOTS];

static const char *const slot_names[GK_SLOTS + 1] = {
    "INTRO 1", "INTRO 2", "VAR 1", "VAR 2", "VAR 3", "VAR 4",
    "FILL 1", "FILL 2", "FILL 3", "FILL 4", "OUTRO 1", "OUTRO 2", "END"};
/* Pads in white-key order, exactly as the web app's PADS array. */
static const uint8_t pad_slot[12] = {GK_I1, GK_I2, GK_O1, GK_O2, GK_V1, GK_V2, GK_V3, GK_V4,
                                     GK_F1, GK_F2, GK_F3, GK_F4};
static uint8_t active;
static uint8_t rx_scene = GK_NONE, rx_slot = GK_NONE;
static uint32_t rx_ms;

static unsigned is_var(unsigned s) { return s >= GK_V1 && s <= GK_V4; }
static unsigned is_intro(unsigned s) { return s <= GK_I2; }
static unsigned is_outro(unsigned s) { return s == GK_O1 || s == GK_O2; }
/* Steps per bar of each edit grid: 1/16, 1/16T, 1/8T, AllTriplets (1/16T). */
static const uint8_t grid_steps[GK_GRIDS] = {16, 24, 12, 24};
unsigned gk_grid_steps(unsigned grid) { return grid < GK_GRIDS ? grid_steps[grid] : 16U; }
/* Every grid plays 1-4 bars. */
unsigned gk_grid_valid(unsigned grid, unsigned bars) { return bars >= 1 && bars <= 4 && grid < GK_GRIDS; }
unsigned gk_step_tick(unsigned grid, unsigned step) { return step * GK_TICKS_BAR / gk_grid_steps(grid); }
/* Cells: 8 per beat at these ticks (of 12). */
static const uint8_t cell_ticks[8] = {0, 2, 3, 4, 6, 8, 9, 10};
static const int8_t tick_cells[12] = {0, -1, 1, 2, 3, -1, 4, -1, 5, 6, 7, -1};
unsigned gk_cell_tick(unsigned c) { return c / 8U * 12U + cell_ticks[c % 8U]; }
int gk_tick_cell(unsigned t) { int k = tick_cells[t % 12U]; return k < 0 || t >= GK_STEPS / 8U * 12U ? -1 : (int)(t / 12U * 8U) + k; }
/* AllTriplets: the straight offbeat 16ths (ticks 3, 9 of a beat) play on the next 1/16T. */
unsigned gk_play_tick(const struct gk_pattern *p, unsigned c)
{
    unsigned t = gk_cell_tick(c);
    return p->grid == GK_GRID_ALLT && (t & 1U) ? t + 1U : t;
}
static unsigned bars_of(const struct gk_pattern *p) { return p->bars >= 1 && p->bars <= 4 ? p->bars : 1U; }
static unsigned cells_of(const struct gk_pattern *p) { return bars_of(p) * GK_CELLS_BAR; }
/* Edit steps in the pattern (its grid). */
static unsigned steps_of(const struct gk_pattern *p) { return bars_of(p) * gk_grid_steps(p->grid); }
static unsigned unit_of(const struct gk_pattern *p) { return GK_TICKS_BAR / gk_grid_steps(p->grid); }   /* ticks per step */
const char *gk_slot_name(unsigned s) { return s <= GK_SILENT ? slot_names[s] : ""; }
static unsigned pattern_empty(const struct gk_pattern *p)
{
    for (unsigned i = 0; i < GK_STEPS; ++i)
        if (p->drum[i] || p->note[i]) return 0;
    return 1;
}
static void pattern_clear(struct gk_pattern *p) { memset(p, 0, sizeof *p); p->bars = 1; }

/* ----------------------------------------------------------- the engine
 * gke.c plays the patterns in store itself (no M-VAVE track or sequencer).
 * GK keeps the song's sounds here and hands every change to the engine. */
static void mark_dirty(uint32_t now);
static struct gke_sound snd;
static uint32_t sound_ms;
static void sound_publish(void) { gke_publish(&snd); }
static unsigned playing(void) { struct gke_transport t; gke_transport_read(&t); return t.running; }
static const struct gk_pattern *pattern_of(unsigned sc, unsigned sl)
{
    return sl < GK_SLOTS && sc < GK_SCENES ? &store[sc][sl] : NULL;
}
/* Tempo 40..240 BPM and swing 0..75 % (the web app's ranges). Triplet
 * patterns are played natively; swing only bends 1/16 patterns. */
unsigned gk_tempo(void) { return (unsigned)(snd.bpm + 0.5f); }
void gk_tempo_edit(int delta)
{
    int t = (int)gk_tempo() + delta;
    snd.bpm = (float)(t < 40 ? 40 : t > 240 ? 240 : t);
    sound_publish(); mark_dirty(fm1_millis());
}
unsigned gk_swing(void) { return (unsigned)(snd.swing * 100.0f + 0.5f); }
void gk_swing_edit(int delta)
{
    int v = (int)gk_swing() + delta;
    snd.swing = (float)(v < 0 ? 0 : v > 75 ? 75 : v) / 100.0f;
    sound_publish(); mark_dirty(fm1_millis());
}

/* ------------------------------------------------------------ SEQ edits
 * The SEQ page works in steps of the pattern's grid; each step is a cell.
 * On AllTriplets a step also holds the straight 16th just before it (it
 * plays there), so a step reads and edits both cells. */
static void mark_dirty(uint32_t now);
static unsigned song_fits(void);
const struct gk_pattern *gk_seq_pattern(unsigned sc, unsigned sl) { return pattern_of(sc, sl); }
static struct gk_pattern undo;          /* the pattern before the edit in progress */
static uint32_t full_ms;                /* fm1_millis() of the last edit refused: the song is full */
static struct gk_pattern *edit_begin(unsigned sc, unsigned sl)
{
    if (sc >= GK_SCENES || sl >= GK_SLOTS) return NULL;
    undo = store[sc][sl];
    return &store[sc][sl];
}
/* After an edit: the engine reads the store itself. A song that no longer
 * fits its Flash image takes the edit back (-1). */
static int edited(unsigned sc, unsigned sl)
{
    if (!song_fits()) { store[sc][sl] = undo; full_ms = fm1_millis(); if (!full_ms) full_ms = 1; return -1; }
    mark_dirty(fm1_millis());
    return 0;
}
uint32_t gk_full_ms(void) { return full_ms; }
static void cell_clear(struct gk_pattern *p, unsigned c) { p->drum[c] = p->dvel[c] = p->note[c] = p->bvel[c] = p->bflag[c] = p->blen[c] = 0; }
/* The step's own cell, and on AllTriplets the 16th that plays on it (or -1). */
static int step_cell(const struct gk_pattern *p, unsigned step)
{
    if (step >= steps_of(p)) return -1;
    return gk_tick_cell(gk_step_tick(p->grid, step));
}
static int step_also(const struct gk_pattern *p, unsigned step)
{
    if (p->grid != GK_GRID_ALLT || step >= steps_of(p)) return -1;
    unsigned t = gk_step_tick(p->grid, step);
    return t % 6U == 4U ? gk_tick_cell(t - 1U) : -1;
}
/* The cell holding the drum lane / a bass note at this step, or -1. */
static int drum_cell(const struct gk_pattern *p, unsigned step, unsigned lane)
{
    int c = step_cell(p, step), d = step_also(p, step);
    if (c >= 0 && (p->drum[c] >> lane & 1U)) return c;
    if (d >= 0 && (p->drum[d] >> lane & 1U)) return d;
    return -1;
}
static int note_cell(const struct gk_pattern *p, unsigned step)
{
    int c = step_cell(p, step), d = step_also(p, step);
    if (c >= 0 && p->note[c]) return c;
    if (d >= 0 && p->note[d]) return d;
    return -1;
}
static unsigned clamp_len(int t) { return (unsigned)(t < 1 ? 1 : t > 4 * GK_TICKS_BAR ? 4 * GK_TICKS_BAR : t); }
void gk_seq_drum_toggle(unsigned sc, unsigned sl, unsigned lane, unsigned step, unsigned velocity)
{
    struct gk_pattern *p = edit_begin(sc, sl);
    if (!p || lane >= GK_LANES || step_cell(p, step) < 0) return;
    int c = drum_cell(p, step, lane);
    if (c >= 0) {
        /* Off: from every cell of the step. */
        int d = step_also(p, step), e = step_cell(p, step);
        int cs[2] = {e, d};
        for (unsigned k = 0; k < 2; ++k)
            if (cs[k] >= 0) { p->drum[cs[k]] &= (uint8_t)~(1U << lane); if (!p->drum[cs[k]]) p->dvel[cs[k]] = 0; }
    } else {
        c = step_cell(p, step);
        p->drum[c] |= (uint8_t)(1U << lane);
        p->dvel[c] = (uint8_t)(velocity < 1 ? 1 : velocity > 127 ? 127 : velocity);
    }
    edited(sc, sl);
}
void gk_seq_drum_velocity(unsigned sc, unsigned sl, unsigned step, int delta)
{
    struct gk_pattern *p = edit_begin(sc, sl);
    if (!p) return;
    int c = step_cell(p, step);
    if (c < 0 || !p->drum[c]) c = step_also(p, step);
    if (c < 0 || !p->drum[c]) return;
    int v = (p->dvel[c] ? p->dvel[c] : 100) + delta;
    p->dvel[c] = (uint8_t)(v < 1 ? 1 : v > 127 ? 127 : v);
    edited(sc, sl);
}
void gk_seq_bass_toggle(unsigned sc, unsigned sl, unsigned step, unsigned note, unsigned length, unsigned velocity)
{
    struct gk_pattern *p = edit_begin(sc, sl);
    if (!p || step_cell(p, step) < 0 || note < 1 || note > 127) return;
    int c = note_cell(p, step);
    if (c >= 0 && p->note[c] == note) { p->note[c] = 0; p->bvel[c] = 0; p->bflag[c] = 0; p->blen[c] = 0; }
    else {
        if (c >= 0) { p->note[c] = 0; p->bvel[c] = 0; p->bflag[c] = 0; p->blen[c] = 0; }
        c = step_cell(p, step);
        p->note[c] = (uint8_t)note; p->bvel[c] = (uint8_t)(velocity > 127 ? 127 : velocity);
        p->bflag[c] = 0; p->blen[c] = (uint8_t)clamp_len((int)((length < 1 ? 1 : length) * unit_of(p)));
    }
    edited(sc, sl);
}
void gk_seq_bass_edit(unsigned sc, unsigned sl, unsigned step, int length_delta, int velocity_delta)
{
    struct gk_pattern *p = edit_begin(sc, sl);
    if (!p) return;
    int c = note_cell(p, step);
    if (c < 0) return;
    /* Lengths move in whole steps of the grid. */
    int u = (int)unit_of(p), steps = ((int)p->blen[c] + u / 2) / u;
    if (steps < 1) steps = 1;
    steps += length_delta;
    p->blen[c] = (uint8_t)clamp_len((steps < 1 ? 1 : steps) * u);
    int v = (p->bvel[c] ? p->bvel[c] : 95) + velocity_delta;
    p->bvel[c] = (uint8_t)(v < 1 ? 1 : v > 127 ? 127 : v);
    edited(sc, sl);
}
/* Transpose the bass note starting at step by semitones (kept in C1..C5).
 * Returns the new note, or 0 if there is none there. */
unsigned gk_seq_bass_transpose(unsigned sc, unsigned sl, unsigned step, int semitones)
{
    struct gk_pattern *p = edit_begin(sc, sl);
    if (!p) return 0;
    int c = note_cell(p, step);
    if (c < 0) return 0;
    int n = (int)p->note[c] + semitones;
    p->note[c] = (uint8_t)(n < 24 ? 24 : n > 72 ? 72 : n);
    edited(sc, sl);
    return store[sc][sl].note[c];
}
/* Nudge one drum hit (one lane) or one bass note by a step. Returns the new
 * step, or -1 if there is nothing to move, the pattern ends or the step is taken. */
int gk_seq_drum_move(unsigned sc, unsigned sl, unsigned lane, unsigned step, int dir)
{
    struct gk_pattern *p = edit_begin(sc, sl);
    if (!p || lane >= GK_LANES) return -1;
    int c = drum_cell(p, step, lane), to = (int)step + (dir < 0 ? -1 : 1);
    if (c < 0 || to < 0 || to >= (int)steps_of(p) || drum_cell(p, (unsigned)to, lane) >= 0) return -1;
    int t = step_cell(p, (unsigned)to);
    unsigned v = p->dvel[c] ? p->dvel[c] : 100U;
    p->drum[c] &= (uint8_t)~(1U << lane);
    if (!p->drum[c]) p->dvel[c] = 0;
    if (!p->drum[t]) p->dvel[t] = (uint8_t)v;
    p->drum[t] |= (uint8_t)(1U << lane);
    return edited(sc, sl) ? -1 : to;
}
int gk_seq_bass_move(unsigned sc, unsigned sl, unsigned step, int dir)
{
    struct gk_pattern *p = edit_begin(sc, sl);
    if (!p) return -1;
    int c = note_cell(p, step), to = (int)step + (dir < 0 ? -1 : 1);
    if (c < 0 || to < 0 || to >= (int)steps_of(p) || note_cell(p, (unsigned)to) >= 0) return -1;
    int t = step_cell(p, (unsigned)to);
    p->note[t] = p->note[c]; p->bvel[t] = p->bvel[c]; p->bflag[t] = p->bflag[c]; p->blen[t] = p->blen[c];
    p->note[c] = 0; p->bvel[c] = 0; p->bflag[c] = 0; p->blen[c] = 0;
    return edited(sc, sl) ? -1 : to;
}
/* The grid only changes how the pattern is edited (and, for AllTriplets, played). */
int gk_seq_grid(unsigned sc, unsigned sl, unsigned grid)
{
    struct gk_pattern *p = edit_begin(sc, sl);
    if (!p || grid >= GK_GRIDS) return -1;
    if (grid != p->grid) { p->grid = (uint8_t)grid; edited(sc, sl); }
    return 0;
}
/* Clipboard: one whole slot (drums and bass, bars, grid). It lives in RAM only, so it
 * survives loading another song until the FM-1 is switched off. */
static struct gk_pattern clip;
static uint8_t clip_ok, clip_part;   /* part: 0 the whole slot, 1 drums, 2 bass */
unsigned gk_seq_clip_part(void) { return clip_part; }
int gk_seq_copy(unsigned sc, unsigned sl, unsigned part)
{
    if (sc >= GK_SCENES || sl >= GK_SLOTS || part > 2) return -1;
    clip = store[sc][sl]; clip_ok = 1; clip_part = (uint8_t)part;
    return 0;
}
/* The whole slot replaces the slot. Drums or bass alone replace only that part and keep
 * the slot's bars and grid: a shorter copy repeats to fill it, a longer one is cut. */
int gk_seq_paste(unsigned sc, unsigned sl)
{
    if (!clip_ok) return -2;
    struct gk_pattern *p = edit_begin(sc, sl);
    if (!p) return -1;
    if (clip_part == 0) { *p = clip; return edited(sc, sl); }
    unsigned n = cells_of(p), from = cells_of(&clip), end = bars_of(p) * GK_TICKS_BAR;
    for (unsigned i = 0; i < n; ++i) {
        unsigned j = i % from;
        if (clip_part == 1) { p->drum[i] = clip.drum[j]; p->dvel[i] = clip.dvel[j]; }
        else {
            p->note[i] = clip.note[j]; p->bvel[i] = clip.bvel[j]; p->bflag[i] = clip.bflag[j]; p->blen[i] = clip.blen[j];
            if (p->note[i] && gk_cell_tick(i) + p->blen[i] > end) p->blen[i] = (uint8_t)(end - gk_cell_tick(i));
        }
    }
    for (unsigned i = n; i < GK_STEPS; ++i)   /* nothing past the slot's end */
        if (clip_part == 1) p->drum[i] = p->dvel[i] = 0;
        else p->note[i] = p->bvel[i] = p->bflag[i] = p->blen[i] = 0;
    return edited(sc, sl);
}
int gk_seq_bars(unsigned sc, unsigned sl, unsigned bars)
{
    struct gk_pattern *p = edit_begin(sc, sl);
    if (!p || !gk_grid_valid(p->grid, bars)) return -1;
    if (bars != p->bars) {
        /* Cells past the new end are cleared; new bars start empty; notes end at the pattern end. */
        for (unsigned i = bars * GK_CELLS_BAR; i < GK_STEPS; ++i) cell_clear(p, i);
        for (unsigned i = 0; i < bars * GK_CELLS_BAR; ++i)
            if (p->note[i] && gk_cell_tick(i) + p->blen[i] > bars * GK_TICKS_BAR) p->blen[i] = (uint8_t)(bars * GK_TICKS_BAR - gk_cell_tick(i));
        p->bars = (uint8_t)bars;
        return edited(sc, sl);
    }
    return 0;
}
/* The pattern as the SEQ page shows it: steps of its grid, and the cells off it. */
void gk_seq_view(unsigned sc, unsigned sl, struct gk_view *v)
{
    memset(v, 0, sizeof *v);
    const struct gk_pattern *p = pattern_of(sc, sl);
    v->bars = 1; v->spb = 16; v->len = 16;
    if (!p) return;
    unsigned spb = gk_grid_steps(p->grid), u = GK_TICKS_BAR / spb, cells = cells_of(p);
    v->bars = (uint8_t)bars_of(p); v->grid = p->grid; v->spb = (uint8_t)spb; v->len = (uint8_t)(v->bars * spb);
    for (unsigned c = 0; c < cells; ++c) {
        if (!p->drum[c] && !p->note[c]) continue;
        unsigned t = gk_play_tick(p, c);
        if (t % u == 0 && t / u < v->len) {
            unsigned s = t / u;
            if (p->drum[c]) { v->drum[s] |= p->drum[c]; unsigned dv = p->dvel[c] ? p->dvel[c] : 100U; if (dv > (v->dvel[s] ? v->dvel[s] : 0U)) v->dvel[s] = (uint8_t)dv; }
            if (p->note[c] && !v->note[s]) {
                unsigned n = (p->blen[c] + u / 2U) / u;
                v->note[s] = p->note[c]; v->bvel[s] = p->bvel[c]; v->blen[s] = (uint8_t)(n < 1 ? 1 : n);
            }
        } else if (v->off < GK_STEPS) {
            v->offs[v->off].tick = (uint8_t)t; v->offs[v->off].drum = p->drum[c]; v->offs[v->off].dvel = p->dvel[c];
            v->offs[v->off].note = p->note[c]; v->offs[v->off].blen = p->blen[c]; ++v->off;
        }
    }
}

/* -------------------------------------------------------------- sounds */
/* Kits travel (SysEx) and are saved (Flash) by their web-app number;
 * removed kits get the closest kept one (ROCK, USER -> POP, DISCO -> FUNK, TECHNO -> EDM). */
static const uint8_t kit_web_map[10] = {0, 0, 1, 2, 1, 2, 3, 0, 4, 5};
static unsigned kit_from_web(unsigned k) { return k < 10 ? kit_web_map[k] : GK_NONE; }
static unsigned kit_to_web(unsigned k) { const struct gke_kit *x = gke_kit(k); return x ? x->wire : GK_NONE; }
/* Sampled kits: the web app sends their sounds as the FM1 sample bank, 8 per
 * kit, named "<KIT> <SOUND>". A GK bank holds up to 4 kits (groups). */
static int kit_group(unsigned k)
{
    const struct gke_kit *x = gke_kit(k);
    if (!x || x->engine) return -1;
    size_t n = strlen(x->name);
    for (unsigned g = 0; g < groove_samples_groups(); ++g) {
        const char *name = groove_samples_group_name(g);
        if (name && !strncmp(name, x->name, n) && name[n] == ' ') return (int)g;
    }
    return -1;
}
unsigned gk_kit_sampled(void) { return kit_group(snd.kit) >= 0; }
unsigned gk_kit_wants_samples(unsigned k) { const struct gke_kit *x = gke_kit(k); return x && !x->engine; }
static void kit_bind(void)
{
    int g = kit_group(snd.kit);
    const uint8_t *data[GK_LANES] = {0};
    uint32_t bytes[GK_LANES] = {0}, frames[GK_LANES] = {0};
    if (g >= 0)
        for (unsigned i = 0; i < GK_LANES; ++i)
            (void)groove_samples_entry((unsigned)g * 8U + i, &data[i], &bytes[i], &frames[i]);
    gke_samples_bind(g >= 0 ? data : NULL, bytes, frames);
}
const char *gk_bass_name(unsigned i) { const struct gke_bass_preset *b = gke_bass_preset(i); return b ? b->name : "--"; }
const char *gk_kit_name(unsigned i) { const struct gke_kit *k = gke_kit(i); return k ? k->name : "--"; }
static uint8_t user_on[2];   /* the user preset in use, 1-8 (0 none): [0] bass, [1] kit */
static void sound_choose(unsigned bass, unsigned kit, uint32_t now)
{
    if (bass < gke_bass_presets_count() && (bass != snd.bass_preset || user_on[0])) { gke_bass_load(&snd, bass); user_on[0] = 0; }
    if (kit < gke_kits_count() && (kit != snd.kit || user_on[1])) { gke_kit_load(&snd, kit); kit_bind(); user_on[1] = 0; }
    sound_ms = now; sound_publish(); mark_dirty(now);
}
unsigned gk_sound_count(unsigned which) { return which ? gke_kits_count() : gke_bass_presets_count(); }
static int user_apply(unsigned which, unsigned n);
/* The factory list, then USER 1-8 (empty ones are skipped). */
void gk_sound_step(unsigned which, int delta)
{
    if (!delta) return;
    which = which ? 1U : 0U;
    int factory = (int)gk_sound_count(which), rows = factory + GK_USER;
    int cur = gk_sound_row(which), next = cur;
    for (int left = delta > 0 ? delta : -delta; left > 0; ) {
        int v = next + (delta > 0 ? 1 : -1);
        while (v >= factory && v < rows && !gk_user_name(which, (unsigned)(v - factory))) v += delta > 0 ? 1 : -1;
        if (v < 0 || v >= rows) break;
        next = v; --left;
    }
    if (next == cur) return;
    if (next >= factory) { (void)user_apply(which, (unsigned)(next - factory)); return; }
    sound_choose(which ? GK_NONE : (unsigned)next, which ? (unsigned)next : GK_NONE, fm1_millis());
}
/* GK page knobs: K1 drum level, K2 bass level, K3 bass cutoff. */
void gk_track_knob(unsigned which, int delta)
{
    if (!delta) return;
    if (which < 2) {
        struct gke_track *t = which ? &snd.bass : &snd.drums;
        float v = t->level + (float)delta * 0.01f;
        t->level = v < 0 ? 0 : v > 1 ? 1 : v;
    } else {
        float c = snd.synth.cut * (delta > 0 ? 1.03f : 0.97f);
        if (delta > 1 || delta < -1) c = snd.synth.cut * (1.0f + 0.03f * (float)delta);
        snd.synth.cut = c < 20 ? 20 : c > 16000 ? 16000 : c;
    }
    sound_publish(); mark_dirty(fm1_millis());
}
unsigned gk_track_value(unsigned which)
{
    return which == 0 ? (unsigned)(snd.drums.level * 100.0f + 0.5f) : which == 1 ? (unsigned)(snd.bass.level * 100.0f + 0.5f)
         : (unsigned)(snd.synth.cut + 0.5f);
}

/* TRACKS view: row 0 the drum track, row 1 the bass track. The drums' reverb
 * send is the loudest lane send (as cmd 05); editing it moves every lane's. */
static int pct(float v) { return (int)(v * 100.0f + (v < 0 ? -0.5f : 0.5f)); }
void gk_track_row(unsigned row, struct gk_track_row *r)
{
    if (row == 0) {
        float send = 0;
        for (unsigned l = 0; l < GK_LANES; ++l) if (snd.lane[l].send[GKE_FX_REVERB] > send) send = snd.lane[l].send[GKE_FX_REVERB];
        r->name = gk_user_on(1) ? gk_user_name(1, gk_user_on(1) - 1U) : gk_kit_name(snd.kit); r->level = pct(snd.drums.level); r->pan = pct(snd.drums.pan); r->send = pct(send);
    } else {
        r->name = gk_user_on(0) ? gk_user_name(0, gk_user_on(0) - 1U) : gk_bass_name(snd.bass_preset); r->level = pct(snd.bass.level); r->pan = pct(snd.bass.pan);
        r->send = pct(snd.bsend[GKE_FX_REVERB]);
    }
    r->sound_editable = 1;
}
static float step01(float v, int delta, float lo, float hi) { v += (float)delta * 0.01f; return v < lo ? lo : v > hi ? hi : v; }
void gk_track_edit(unsigned row, unsigned what, int delta)
{
    if (!delta || row > 1) return;
    if (what == 2) { gk_sound_step(row == 0, delta); return; }   /* drum kit / bass preset */
    struct gke_track *t = row ? &snd.bass : &snd.drums;
    if (what == 0) t->level = step01(t->level, delta, 0, 1);
    else if (what == 1) t->pan = step01(t->pan, delta, -1, 1);
    else if (row) snd.bsend[GKE_FX_REVERB] = step01(snd.bsend[GKE_FX_REVERB], delta, 0, 1);
    else for (unsigned l = 0; l < GK_LANES; ++l) {
        float *x = &snd.lane[l].send[GKE_FX_REVERB];
        if (*x > 0 || delta > 0) *x = step01(*x, delta, 0, 1);
    }
    sound_publish(); mark_dirty(fm1_millis());
}
unsigned gk_hits_take(void) { unsigned h = gke_hits_take(); return (h & 0xffU ? 1U : 0U) | (h >> GK_LANES & 1U) << 1; }

/* ------------------------------------------------------------------ FX
 * Pages REVERB DELAY DRIVE CHORUS: the web app's 4 FX (preset, 3 settings,
 * the bass send). EQ / EQ FREQ: the drum or bass track's EQ. COMP: the drum
 * or bass track's compressor, or one drum lane's (SELECT chooses). */
struct gk_eq_preset { const char *name; int8_t db[4]; };
struct gk_comp_preset { const char *name; int8_t th; uint8_t ratio; uint16_t at_us, re_ms; };
enum { GK_EQ_PRESETS = 9, GK_COMP_PRESETS = 5, GK_RATIO_STEPS = 6, GK_RATIO_ALL = 5 };
static const struct gk_eq_preset gk_eqs[GK_EQ_PRESETS] = {
    {"FLAT", {0, 0, 0, 0}}, {"WARM", {3, 1, -2, -3}}, {"BRIGHT", {-1, 0, 2, 4}}, {"LOUD", {4, -2, 1, 3}},
    {"MID PUNCH", {0, 2, 3, -1}}, {"BASS BOOST", {6, -1, 0, 0}}, {"DARK", {1, 0, -2, -5}}, {"LO-FI", {-6, 2, 3, -6}},
    {"TELEPHONE", {-12, 4, 4, -12}}};
/* FET ratio steps: OFF, 4 8 12 20 : 1, then ALL (every button in: on = 2). */
static const float ratios[GK_RATIO_STEPS] = {1, 4, 8, 12, 20, 20};
/* FET ranges: attack 0.1-2 ms, release 50 ms - 1.1 s. */
static const struct gk_comp_preset gk_comps[GK_COMP_PRESETS] = {
    {"OFF", -18, 0, 800, 300}, {"GLUE", -12, 1, 800, 400}, {"PUNCH", -18, 2, 400, 120},
    {"SMASH", -30, GK_RATIO_ALL, 100, 80}, {"LIMIT", -4, 4, 100, 150}};
static const uint8_t page_fx[4] = {GKE_FX_REVERB, GKE_FX_DELAY, GKE_FX_DIST, GKE_FX_CHORUS};
static const float eq_lo[GKE_EQ_BANDS] = {20, 60, 300, 1500, 200}, eq_hi[GKE_EQ_BANDS] = {500, 4000, 10000, 18000, 20000};
static uint8_t fx_target;                        /* 0 drums, 1 bass, 2..9 lane 1..8 (COMP only) */
static uint8_t eq_choice = GK_NONE, comp_choice = GK_NONE;
static unsigned fx_count(unsigned fx)
{
    return fx < GK_FX_EQ ? gke_fx_presets_count(page_fx[fx]) : fx == GK_FX_COMP ? GK_COMP_PRESETS : GK_EQ_PRESETS;
}
static struct gke_track *target_track(void) { return fx_target == 1 ? &snd.bass : &snd.drums; }
static struct gke_comp *target_comp(void)
{
    return fx_target >= 2 && fx_target < 2 + GK_LANES ? &snd.lane[fx_target - 2].comp : &target_track()->comp;
}
void gk_fx_target_step(unsigned fx, int delta)
{
    /* The drums' COMP page: the drum track, then lanes 1-8 (the bass has its own pages). */
    if (!delta || fx != GK_FX_COMP || fx_target == 1) return;
    int i = fx_target ? (int)fx_target - 1 : 0;
    i += delta > 0 ? 1 : -1;
    i = i < 0 ? 0 : i > GK_LANES ? GK_LANES : i;
    gk_fx_target_set(i ? (unsigned)i + 1U : 0U);
}
unsigned gk_fx_target(void) { return fx_target; }
void gk_fx_target_set(unsigned target)
{
    if (target >= 2 + GK_LANES || target == fx_target) return;
    fx_target = (uint8_t)target;
    eq_choice = comp_choice = GK_NONE;
}
const char *gk_fx_target_name(unsigned fx)
{
    static const char *const lanes[GK_LANES] = {"KICK", "SNARE", "HAT CL", "HAT OP", "CLAP", "TOM LO", "TOM HI", "CRASH"};
    if (fx < GK_FX_EQ) return "";
    if (fx == GK_FX_COMP && fx_target >= 2) return lanes[fx_target - 2];
    return fx_target == 1 ? "BASS" : "DRUMS";
}
static void fx_choose(unsigned fx, unsigned preset, uint32_t now)
{
    if (fx >= GK_FX_PAGES || preset >= fx_count(fx)) return;
    if (fx < GK_FX_EQ) gke_fx_load(&snd, page_fx[fx], preset);
    else if (fx == GK_FX_COMP) {
        const struct gk_comp_preset *c = &gk_comps[preset];
        struct gke_comp *t = target_comp();
        t->on = c->ratio == GK_RATIO_ALL ? 2 : c->ratio != 0; t->th = c->th; t->ra = c->ratio ? ratios[c->ratio] : 4;
        t->at = (float)c->at_us / 1e6f; t->re = (float)c->re_ms / 1000.0f;
        comp_choice = (uint8_t)preset;
    } else {
        struct gke_track *t = target_track();
        for (unsigned b = 0; b < 4; ++b) t->eq[b].g = gk_eqs[preset].db[b];
        eq_choice = (uint8_t)preset;
    }
    sound_ms = now; sound_publish(); mark_dirty(now);
}
const char *gk_fx_preset_name(unsigned fx, unsigned i)
{
    if (fx >= GK_FX_PAGES || i >= fx_count(fx)) return "CUSTOM";
    if (fx < GK_FX_EQ) return gke_fx_preset(page_fx[fx], i)->name;
    return fx == GK_FX_COMP ? gk_comps[i].name : gk_eqs[i].name;
}
unsigned gk_fx_preset(unsigned fx)
{
    if (fx < GK_FX_EQ) { unsigned p = snd.fx[page_fx[fx]].preset; return p < fx_count(fx) ? p : GK_NONE; }
    return fx == GK_FX_COMP ? comp_choice : fx < GK_FX_PAGES ? eq_choice : GK_NONE;
}
void gk_fx_preset_step(unsigned fx, int delta)
{
    if (fx >= GK_FX_PAGES || !delta) return;
    int count = (int)fx_count(fx), cur = (int)gk_fx_preset(fx);
    int next = cur >= count ? (delta > 0 ? delta - 1 : count + delta) : cur + delta;
    fx_choose(fx, (unsigned)(next < 0 ? 0 : next >= count ? count - 1 : next), fm1_millis());
}
static void put_number(char out[8], int v)
{
    if (v < 0) { *out++ = '-'; v = -v; }
    char b[8]; int n = 0; do b[n++] = (char)('0' + v % 10); while (v /= 10);
    int k = 0; while (n) out[k++] = b[--n]; out[k] = 0;
}
static void put_db(char out[8], int v) { if (v > 0) { *out++ = '+'; } put_number(out, v); strcat(out, "dB"); }
static void put_tenths(char out[8], int v10, const char *unit)
{
    if (v10 < 0) { *out++ = '-'; v10 = -v10; }
    put_number(out, v10 / 10);
    if (v10 % 10) { size_t n = strlen(out); out[n] = '.'; out[n + 1] = (char)('0' + v10 % 10); out[n + 2] = 0; }
    strcat(out, unit);
}
static void put_hz(char out[8], float hz)
{
    if (hz < 1000) { put_number(out, (int)(hz + 0.5f)); strcat(out, "Hz"); }
    else put_tenths(out, (int)(hz / 100.0f + 0.5f), "k");
}
static void put_pct(char out[8], float v) { put_number(out, (int)(v * 100.0f + 0.5f)); strcat(out, "%"); }
static void put_ms(char out[8], float s)
{
    if (s >= 1.0f) put_tenths(out, (int)(s * 10.0f + 0.5f), "s");
    else if (s >= 0.01f) { put_number(out, (int)(s * 1000.0f + 0.5f)); strcat(out, "ms"); }
    else put_tenths(out, (int)(s * 10000.0f + 0.5f), "ms");
}
/* ------------------------------------------------------- ENV / LFO pages
 * The web app's ENV page (a drum lane's attack, decay, pitch and tone, or the
 * bass envelope) and LFO page (the drum or bass track's LFO). */
static float lin_step(float v, int d, float step, float lo, float hi) { v += (float)d * step; return v < lo ? lo : v > hi ? hi : v; }
static float log_step(float v, int d, float lo, float hi)
{
    if (v < lo) v = lo;
    for (int i = d; i > 0; --i) v *= 1.08f;
    for (int i = d; i < 0; ++i) v /= 1.08f;
    return v < lo ? lo : v > hi ? hi : v;
}
static float exp2_ctl(float x)   /* 2^x for display, no libm */
{
    int n = (int)x; if ((float)n > x) --n;
    float f = x - (float)n, r = 1.0f + f * (0.6565f + f * 0.3435f);
    for (; n > 0; --n) r *= 2.0f;
    for (; n < 0; ++n) r *= 0.5f;
    return r;
}
static void put_hundredths(char out[8], float v, const char *unit)
{
    int x = (int)(v * 100.0f + 0.5f);
    put_number(out, x / 100);
    size_t n = strlen(out); out[n] = '.'; out[n + 1] = (char)('0' + x / 10 % 10); out[n + 2] = (char)('0' + x % 10); out[n + 3] = 0;
    strcat(out, unit);
}
/* ENV targets: lanes 1-8, BASS (the amp envelope), BASS 2 (the mod envelope), its PATH.
 * LFO targets (the bass): LFO 1, its PATH, LFO 2, its PATH, the FILTER. */
enum { MOD_ENV2 = GK_LANES + 1U, MOD_EPATH, MOD_ENV_N };
enum { MOD_LFO1, MOD_LPATH1, MOD_LFO2, MOD_LPATH2, MOD_FILTER, MOD_LFO_N };
unsigned gk_mod_targets(unsigned page) { return page == GK_MOD_ENV ? MOD_ENV_N : MOD_LFO_N; }
const char *gk_mod_target_name(unsigned page, unsigned target)
{
    static const char *const lfo[MOD_LFO_N] = {"LFO 1", "LFO 1 PATH", "LFO 2", "LFO 2 PATH", "FILTER"};
    if (page == GK_MOD_LFO) return lfo[target < MOD_LFO_N ? target : 0];
    if (target == MOD_ENV2) return "BASS 2";
    if (target == MOD_EPATH) return "2 PATH";
    if (target >= GK_LANES) return "BASS";
    const struct gke_kit *k = gke_kit(snd.kit);
    unsigned i = snd.lane[target].snd;
    return k && i < k->sounds ? k->sound[i] : "--";
}
static void put_signed_pct(char out[8], float v)
{
    int x = (int)(v * 100.0f + (v < 0 ? -0.5f : 0.5f));
    if (x > 0) { out[0] = '+'; put_number(out + 1, x); } else put_number(out, x);
}
static void path_view(const float *p, struct gk_fx_view *v)
{
    v->label[0] = "CUTOFF"; v->label[1] = "PITCH"; v->label[2] = "VOLUME"; v->label[3] = "PAN";
    for (unsigned k = 0; k < 4; ++k) put_signed_pct(v->value[k], p[k]);
}
static void env_view(const struct gke_benv *e, struct gk_fx_view *v)
{
    v->label[0] = "ATTACK"; v->label[1] = "DECAY"; v->label[2] = "SUSTAIN"; v->label[3] = "RELEASE";
    put_ms(v->value[0], e->a); put_ms(v->value[1], e->d); put_pct(v->value[2], e->s); put_ms(v->value[3], e->r);
}
void gk_mod_view(unsigned page, unsigned target, struct gk_fx_view *v)
{
    static const char *const shapes[4] = {"SINE", "TRI", "SAW", "SQUARE"};
    static const char *const ftypes[GKE_FILT_TYPES] = {"OFF", "LP24", "LP12", "BP", "HP"};
    memset(v, 0, sizeof *v);
    if (page == GK_MOD_LFO) {
        if (target == MOD_LPATH1 || target == MOD_LPATH2) { path_view(snd.lpath[target == MOD_LPATH2], v); return; }
        if (target == MOD_FILTER) {
            v->label[0] = "CUTOFF"; v->label[1] = "RESONANCE"; v->label[2] = "TYPE"; v->label[3] = "DRIVE";
            put_hz(v->value[0], snd.fcut); put_pct(v->value[1], snd.fres);
            strcpy(v->value[2], ftypes[snd.ftype < GKE_FILT_TYPES ? snd.ftype : 0]); put_pct(v->value[3], snd.fdrive);
            return;
        }
        unsigned j = target == MOD_LFO2;
        const struct gke_lfo *l = j ? &snd.lfo2 : &snd.bass.lfo;
        v->label[0] = "RATE"; v->label[1] = "DEPTH"; v->label[2] = "SHAPE"; v->label[3] = "RETRIG";
        put_hundredths(v->value[0], l->rate, "Hz"); put_pct(v->value[1], l->depth);
        strcpy(v->value[2], shapes[l->shape & 3U]); strcpy(v->value[3], snd.lsync[j] ? "NOTE" : "FREE");
    } else if (target < GK_LANES) {
        const struct gke_lane *L = &snd.lane[target];
        v->label[0] = "ATTACK"; v->label[1] = "DECAY"; v->label[2] = "PITCH"; v->label[3] = "TONE";
        put_number(v->value[0], (int)(L->a * 100.0f + 0.5f)); strcat(v->value[0], "ms");
        if (L->d >= 0.995f) strcpy(v->value[1], "NATURAL"); else put_pct(v->value[1], L->d);
        int p = (int)(L->p + (L->p < 0 ? -0.5f : 0.5f));
        if (p > 0) { v->value[2][0] = '+'; put_number(v->value[2] + 1, p); } else put_number(v->value[2], p);
        strcat(v->value[2], "st");
        if (L->t >= 0.99f) strcpy(v->value[3], "OPEN"); else put_hz(v->value[3], 150.0f * exp2_ctl(L->t * 7.0f));
    } else if (target == MOD_EPATH) path_view(snd.epath, v);
    else env_view(target == MOD_ENV2 ? &snd.env2 : &snd.benv, v);
}
static float mod_lg(float v, float lo, float hi)   /* 0..1 on a log scale */
{
    float x = v / lo, e = 0, top = hi / lo;
    if (x <= 1.0f) return 0;
    for (unsigned i = 0; i < 2; ++i) {   /* log2 of x and of top */
        float y = i ? top : x, n = 0;
        while (y >= 2.0f) { y *= 0.5f; n += 1.0f; }
        n += (y - 1.0f) * (1.4427f - 0.4427f * (y - 1.0f));   /* log2 y on 1..2 */
        if (i) return e / n > 1.0f ? 1.0f : e / n;
        e = n;
    }
    return 0;
}
/* K1-K4 as 0..1 (a PATH's amounts: -1..1 as 0..1, lit from the middle). */
void gk_mod_dials(unsigned page, unsigned target, float pos[4])
{
    const float *path = page == GK_MOD_LFO ? (target == MOD_LPATH1 ? snd.lpath[0] : target == MOD_LPATH2 ? snd.lpath[1] : NULL)
                                           : target == MOD_EPATH ? snd.epath : NULL;
    if (path) { for (unsigned k = 0; k < 4; ++k) pos[k] = (path[k] + 1.0f) * 0.5f; return; }
    if (page == GK_MOD_LFO && target == MOD_FILTER) {
        pos[0] = mod_lg(snd.fcut, 20, 18000); pos[1] = snd.fres;
        pos[2] = (float)snd.ftype / (float)(GKE_FILT_TYPES - 1U); pos[3] = snd.fdrive;
    } else if (page == GK_MOD_LFO) {
        unsigned j = target == MOD_LFO2;
        const struct gke_lfo *l = j ? &snd.lfo2 : &snd.bass.lfo;
        pos[0] = mod_lg(l->rate, 0.05f, 20); pos[1] = l->depth; pos[2] = (float)(l->shape & 3U) / 3.0f; pos[3] = snd.lsync[j] ? 1.0f : 0;
    } else if (target < GK_LANES) {
        const struct gke_lane *L = &snd.lane[target];
        pos[0] = L->a; pos[1] = (L->d - 0.02f) / 0.98f; pos[2] = (L->p + 12.0f) / 24.0f; pos[3] = L->t;
    } else {
        const struct gke_benv *e = target == MOD_ENV2 ? &snd.env2 : &snd.benv;
        pos[0] = mod_lg(e->a, 0.001f, 2); pos[1] = mod_lg(e->d, 0.01f, 3); pos[2] = e->s; pos[3] = mod_lg(e->r, 0.005f, 3);
    }
}
/* A centred knob (lit from the middle): a lane's PITCH, every PATH amount. */
unsigned gk_mod_centred(unsigned page, unsigned target)
{
    if (page == GK_MOD_LFO) return target == MOD_LPATH1 || target == MOD_LPATH2 ? 15U : 0U;
    return target == MOD_EPATH ? 15U : target < GK_LANES ? 4U : 0U;
}
void gk_mod_knob(unsigned page, unsigned target, unsigned k, int d)
{
    if (!d || k > 3) return;
    float *path = page == GK_MOD_LFO ? (target == MOD_LPATH1 ? snd.lpath[0] : target == MOD_LPATH2 ? snd.lpath[1] : NULL)
                                     : target == MOD_EPATH ? snd.epath : NULL;
    if (path) {
        path[k] = lin_step(path[k], d, 0.01f, -1, 1);
        /* The web app's single LFO DEST: where LFO 1 goes most. */
        unsigned best = 0;
        for (unsigned i = 1; i < 4; ++i) if ((snd.lpath[0][i] < 0 ? -snd.lpath[0][i] : snd.lpath[0][i]) > (snd.lpath[0][best] < 0 ? -snd.lpath[0][best] : snd.lpath[0][best])) best = i;
        snd.bass.lfo.dest = (uint8_t)best;
    } else if (page == GK_MOD_LFO && target == MOD_FILTER) {
        if (k == 0) snd.fcut = log_step(snd.fcut, d, 20, 18000);
        else if (k == 1) snd.fres = lin_step(snd.fres, d, 0.01f, 0, 1);
        else if (k == 2) { int x = (int)snd.ftype + d; snd.ftype = (uint8_t)(x < 0 ? 0 : x >= GKE_FILT_TYPES ? GKE_FILT_TYPES - 1 : x); }
        else snd.fdrive = lin_step(snd.fdrive, d, 0.01f, 0, 1);
    } else if (page == GK_MOD_LFO) {
        unsigned j = target == MOD_LFO2;
        struct gke_lfo *l = j ? &snd.lfo2 : &snd.bass.lfo;
        if (k == 0) l->rate = log_step(l->rate, d, 0.05f, 20);
        else if (k == 1) l->depth = lin_step(l->depth, d, 0.01f, 0, 1);
        else if (k == 2) { int x = (int)l->shape + d; l->shape = (uint8_t)(x < 0 ? 0 : x > 3 ? 3 : x); }
        else snd.lsync[j] = d > 0;
    } else if (target < GK_LANES) {
        struct gke_lane *L = &snd.lane[target];
        if (k == 0) L->a = lin_step(L->a, d, 0.01f, 0, 1);
        else if (k == 1) L->d = lin_step(L->d, d, 0.01f, 0.02f, 1);
        else if (k == 2) L->p = lin_step((float)(int)(L->p + (L->p < 0 ? -0.5f : 0.5f)), d, 1, -12, 12);
        else L->t = lin_step(L->t, d, 0.01f, 0, 1);
    } else {
        struct gke_benv *e = target == MOD_ENV2 ? &snd.env2 : &snd.benv;
        if (k == 0) e->a = log_step(e->a, d, 0.001f, 2);
        else if (k == 1) e->d = log_step(e->d, d, 0.01f, 3);
        else if (k == 2) e->s = lin_step(e->s, d, 0.01f, 0, 1);
        else e->r = log_step(e->r, d, 0.005f, 3);
    }
    sound_publish(); mark_dirty(fm1_millis());
}
/* ------------------------------------------------------- SYNTH pages (EDIT)
 * The web app's bass engine pages: MOOG has WAVES, TUNE, MIXER, PULSE (its
 * OSC tabs) plus FILTER and DRIVE; ACID, FM and the guitars have their SOUND
 * pages. Ranges and readouts follow the web app's knobs. */
enum { O_W1, O_W2, O_SUBW, O_WAVE, O_O1OCT, O_O2OCT, O_O2SEMI, O_SUBOCT,   /* bytes */
       O_L1, O_L2, O_SUB, O_NOISE, O_DET, O_CUT, O_RES, O_ENV, O_FDEC, O_GLIDE, O_DRIVE, O_PW1, O_PW2,
       O_PWMRATE, O_PWMDEPTH, O_ENVMOD, O_DECAY, O_ACCENT, O_RATIO, O_INDEX, O_MDEC, O_MSUS, O_TONE,
       O_LEVEL, O_PAN, O_GATE };
enum { M_PCT, M_HZ_LOG, M_HZ_LIN, M_SEC_LOG, M_SEC_LIN, M_CENTS, M_OCT, M_SEMI, M_WAVE, M_SUBW, M_ACIDW, M_RATIO, M_TENTH, M_PAN };
struct osc_knob { const char *label; uint8_t id, mode; float lo, hi; };
struct osc_page { const char *name; struct osc_knob k[4]; };
static const struct osc_page osc_moog[6] = {
    {"WAVES", {{"OSC1 WAVE", O_W1, M_WAVE, 0, 5}, {"OSC1 OCT", O_O1OCT, M_OCT, -2, 2}, {"OSC2 WAVE", O_W2, M_WAVE, 0, 5}, {"OSC2 OCT", O_O2OCT, M_OCT, -2, 2}}},
    {"TUNE", {{"OSC2 SEMI", O_O2SEMI, M_SEMI, -12, 12}, {"OSC2 DETUNE", O_DET, M_CENTS, -50, 50}, {"SUB OCT", O_SUBOCT, M_OCT, -2, -1}, {"SUB WAVE", O_SUBW, M_SUBW, 0, 2}}},
    {"MIXER", {{"OSC1 LVL", O_L1, M_PCT, 0, 1}, {"OSC2 LVL", O_L2, M_PCT, 0, 1}, {"SUB LVL", O_SUB, M_PCT, 0, 1}, {"NOISE LVL", O_NOISE, M_PCT, 0, 1}}},
    {"PULSE", {{"OSC1 WIDTH", O_PW1, M_PCT, 0.05f, 0.95f}, {"OSC2 WIDTH", O_PW2, M_PCT, 0.05f, 0.95f}, {"PWM RATE", O_PWMRATE, M_HZ_LOG, 0.05f, 12}, {"PWM DEPTH", O_PWMDEPTH, M_PCT, 0, 0.45f}}},
    {"FILTER", {{"CUTOFF", O_CUT, M_HZ_LOG, 40, 8000}, {"RESONANCE", O_RES, M_PCT, 0, 1}, {"ENV AMT", O_ENV, M_HZ_LIN, 0, 8000}, {"GLIDE", O_GLIDE, M_SEC_LIN, 0, 0.3f}}},
    {"DRIVE", {{"DRIVE", O_DRIVE, M_PCT, 0, 1}, {"FLT DECAY", O_FDEC, M_SEC_LOG, 0.02f, 1.5f}, {"LEVEL", O_LEVEL, M_PCT, 0, 1}, {"GATE", O_GATE, M_PCT, 0.05f, 1}}}};
static const struct osc_page osc_acid[2] = {
    {"FILTER / ENV", {{"CUTOFF", O_CUT, M_HZ_LOG, 40, 6000}, {"RESONANCE", O_RES, M_PCT, 0, 1}, {"ENV MOD", O_ENVMOD, M_HZ_LIN, 0, 6000}, {"DECAY", O_DECAY, M_SEC_LOG, 0.05f, 2}}},
    {"WAVE / ACCENT", {{"WAVE", O_WAVE, M_ACIDW, 0, 1}, {"ACCENT", O_ACCENT, M_PCT, 0, 1}, {"DRIVE", O_DRIVE, M_PCT, 0, 1}, {"LEVEL", O_LEVEL, M_PCT, 0, 1}}}};
static const struct osc_page osc_fm[2] = {
    {"MODULATOR", {{"RATIO", O_RATIO, M_RATIO, 0, 7}, {"MOD AMT", O_INDEX, M_TENTH, 0, 12}, {"MOD DECAY", O_MDEC, M_SEC_LOG, 0.02f, 2}, {"MOD SUST", O_MSUS, M_PCT, 0, 1}}},
    {"TONE / DRIVE", {{"DETUNE", O_DET, M_CENTS, 0, 30}, {"TONE", O_TONE, M_HZ_LOG, 300, 14000}, {"DRIVE", O_DRIVE, M_PCT, 0, 1}, {"LEVEL", O_LEVEL, M_PCT, 0, 1}}}};
static const struct osc_page osc_gtr[1] = {
    {"TONE / LEVEL", {{"TONE", O_TONE, M_HZ_LOG, 200, 14000}, {"LEVEL", O_LEVEL, M_PCT, 0, 1}, {"PAN", O_PAN, M_PAN, -1, 1}, {"GATE", O_GATE, M_PCT, 0.05f, 1}}}};
static const float fm_ratios[8] = {0.5f, 1, 1.5f, 2, 3, 4, 5, 7};
static const struct osc_page *osc_pages(unsigned *n)
{
    switch (snd.synth.type) {
    case GKE_ACID: *n = 2; return osc_acid;
    case GKE_FM: *n = 2; return osc_fm;
    case GKE_GTR: *n = 1; return osc_gtr;
    default: *n = 6; return osc_moog;
    }
}
static float *osc_float(unsigned id)
{
    struct gke_synth *y = &snd.synth;
    switch (id) {
    case O_L1: return &y->l1; case O_L2: return &y->l2; case O_SUB: return &y->sub; case O_NOISE: return &y->noise;
    case O_DET: return &y->det; case O_CUT: return &y->cut; case O_RES: return &y->res; case O_ENV: return &y->env;
    case O_FDEC: return &y->fdec; case O_GLIDE: return &y->glide; case O_DRIVE: return &y->drive;
    case O_PW1: return &y->pw1; case O_PW2: return &y->pw2; case O_PWMRATE: return &y->pwmrate; case O_PWMDEPTH: return &y->pwmdepth;
    case O_ENVMOD: return &y->envmod; case O_DECAY: return &y->decay; case O_ACCENT: return &y->accent;
    case O_RATIO: return &y->ratio; case O_INDEX: return &y->index; case O_MDEC: return &y->mdec; case O_MSUS: return &y->msus;
    case O_TONE: return &y->tone; case O_LEVEL: return &snd.bass.level; case O_PAN: return &snd.bass.pan; case O_GATE: return &snd.gate;
    default: return NULL;
    }
}
static int8_t *osc_i8(unsigned id)
{
    struct gke_synth *y = &snd.synth;
    return id == O_O1OCT ? &y->o1oct : id == O_O2OCT ? &y->o2oct : id == O_O2SEMI ? &y->o2semi : id == O_SUBOCT ? &y->suboct : NULL;
}
static uint8_t *osc_u8(unsigned id)
{
    struct gke_synth *y = &snd.synth;
    return id == O_W1 ? &y->w1 : id == O_W2 ? &y->w2 : id == O_SUBW ? &y->subw : id == O_WAVE ? &y->wave : NULL;
}
static const uint8_t sub_waves[3] = {GKE_WAVE_SQUARE, GKE_WAVE_SINE, GKE_WAVE_TRI};
static const uint8_t acid_waves[2] = {GKE_WAVE_SAW, GKE_WAVE_SQUARE};
static int list_at(const uint8_t *list, unsigned n, uint8_t v) { for (unsigned i = 0; i < n; ++i) if (list[i] == v) return (int)i; return 0; }
unsigned gk_osc_pages(void) { unsigned n; (void)osc_pages(&n); return n; }
const char *gk_osc_engine(void)
{
    static const char *const names[4] = {"MOOG", "ACID", "FM", "GUITAR"};
    return names[snd.synth.type < 4 ? snd.synth.type : 0];
}
const char *gk_osc_view(unsigned page, struct gk_fx_view *v)
{
    static const char *const waves[6] = {"SINE", "TRI", "SAW", "SQUARE", "PULSE", "NOISE"};
    unsigned n; const struct osc_page *pg = osc_pages(&n);
    memset(v, 0, sizeof *v);
    if (page >= n) return "";
    for (unsigned k = 0; k < 4; ++k) {
        const struct osc_knob *q = &pg[page].k[k];
        char *o = v->value[k];
        v->label[k] = q->label;
        float *f = osc_float(q->id); int8_t *i8 = osc_i8(q->id); uint8_t *u8 = osc_u8(q->id);
        switch (q->mode) {
        case M_WAVE: strcpy(o, waves[*u8 < 6 ? *u8 : 2]); break;
        case M_SUBW: strcpy(o, waves[sub_waves[list_at(sub_waves, 3, *u8)]]); break;
        case M_ACIDW: strcpy(o, *u8 == GKE_WAVE_SQUARE ? "SQUARE" : "SAW"); break;
        case M_OCT: case M_SEMI:
            if (*i8 > 0) { o[0] = '+'; put_number(o + 1, *i8); } else put_number(o, *i8);
            strcat(o, q->mode == M_OCT ? " OCT" : " ST"); break;
        case M_CENTS: { int c = (int)(*f + (*f < 0 ? -0.5f : 0.5f));
            if (q->lo >= 0 && *f < 0.5f) { strcpy(o, "OFF"); break; }
            if (c > 0) { o[0] = '+'; put_number(o + 1, c); } else put_number(o, c);
            strcat(o, "ct"); break; }
        case M_RATIO: o[0] = 'x'; put_tenths(o + 1, (int)(*f * 10.0f + 0.5f), ""); break;
        case M_TENTH: put_tenths(o, (int)(*f * 10.0f + 0.5f), ""); break;
        case M_HZ_LOG: if (q->hi <= 20) put_hundredths(o, *f, "Hz"); else put_hz(o, *f); break;
        case M_HZ_LIN: put_hz(o, *f); break;
        case M_SEC_LOG: case M_SEC_LIN: put_ms(o, *f); break;
        case M_PAN: { int p = pct(*f); if (p > -3 && p < 3) strcpy(o, "C"); else { o[0] = p < 0 ? 'L' : 'R'; put_number(o + 1, p < 0 ? -p : p); } break; }
        default: put_pct(o, *f); break;
        }
    }
    return pg[page].name;
}
void gk_osc_knob(unsigned page, unsigned k, int d)
{
    unsigned n; const struct osc_page *pg = osc_pages(&n);
    if (!d || page >= n || k > 3) return;
    const struct osc_knob *q = &pg[page].k[k];
    float *f = osc_float(q->id); int8_t *i8 = osc_i8(q->id); uint8_t *u8 = osc_u8(q->id);
    switch (q->mode) {
    case M_WAVE: { int x = (int)*u8 + d; *u8 = (uint8_t)(x < 0 ? 0 : x > 5 ? 5 : x); break; }
    case M_SUBW: { int x = list_at(sub_waves, 3, *u8) + d; *u8 = sub_waves[x < 0 ? 0 : x > 2 ? 2 : x]; break; }
    case M_ACIDW: { int x = list_at(acid_waves, 2, *u8) + d; *u8 = acid_waves[x < 0 ? 0 : x > 1 ? 1 : x]; break; }
    case M_OCT: case M_SEMI: { int x = *i8 + d; *i8 = (int8_t)(x < (int)q->lo ? (int)q->lo : x > (int)q->hi ? (int)q->hi : x); break; }
    case M_RATIO: {
        unsigned at = 0; while (at < 7 && fm_ratios[at] < *f - 0.01f) ++at;
        int x = (int)at + d; *f = fm_ratios[x < 0 ? 0 : x > 7 ? 7 : x]; break; }
    case M_CENTS: *f = lin_step((float)(int)(*f + (*f < 0 ? -0.5f : 0.5f)), d, 1, q->lo, q->hi); break;
    case M_TENTH: *f = lin_step(*f, d, 0.1f, q->lo, q->hi); break;
    case M_HZ_LOG: case M_SEC_LOG: {
        float v = *f < q->lo ? q->lo : *f;
        for (int i = d; i > 0; --i) v *= 1.04f;
        for (int i = d; i < 0; ++i) v /= 1.04f;
        *f = v < q->lo ? q->lo : v > q->hi ? q->hi : v; break; }
    case M_HZ_LIN: case M_SEC_LIN: *f = lin_step(*f, d, (q->hi - q->lo) / 100.0f, q->lo, q->hi); break;
    default: *f = lin_step(*f, d, 0.01f, q->lo, q->hi); break;
    }
    sound_publish(); mark_dirty(fm1_millis());
}
/* ------------------------------------------------------- SENDS pages (ARP)
 * Each sound's send to one FX slot (gke order: reverb, delay, chorus, dist):
 * rows 0-7 the drum lanes, row 8 the bass; and that slot's return. */
int gk_send_value(unsigned fx, unsigned row)
{
    if (fx >= GKE_FX || row > GK_LANES) return 0;
    return pct(row < GK_LANES ? snd.lane[row].send[fx] : snd.bsend[fx]);
}
void gk_send_edit(unsigned fx, unsigned row, int delta)
{
    if (!delta || fx >= GKE_FX || row > GK_LANES) return;
    float *x = row < GK_LANES ? &snd.lane[row].send[fx] : &snd.bsend[fx];
    *x = lin_step(*x, delta, 0.01f, 0, 1);
    sound_publish(); mark_dirty(fm1_millis());
}
/* FX returns act as a mixer's return fader: the gain stays linear (0..1, as the web
 * app's), the knob steps in dB (0.5 dB down to -24 dB, then 1 dB to -60 dB, then -inf). */
#define RET_FLOOR_DB (-60.0f)
static float ret_lin(float db)   /* 10^(db/20), db <= 0 */
{
    float x = db * 0.115129255f / 32.0f, e = 1.0f + x * (1.0f + x * (0.5f + x * (0.16666667f + x * 0.041666668f)));
    for (unsigned i = 0; i < 5; ++i) e *= e;
    return e;
}
static float ret_db(float g)     /* the 0.1 dB nearest 20 log10(g); RET_FLOOR_DB - 1 for silence */
{
    if (g <= ret_lin(RET_FLOOR_DB - 0.25f)) return RET_FLOOR_DB - 1.0f;
    if (g >= 1.0f) return 0;
    float lo = RET_FLOOR_DB - 0.25f, hi = 0;
    for (unsigned i = 0; i < 24; ++i) { float m = 0.5f * (lo + hi); if (ret_lin(m) < g) lo = m; else hi = m; }
    return (float)(int)(hi * 10.0f - 0.5f) / 10.0f;
}
static float floor_tol(float x)   /* floor, with x a hair under an integer counting as it */
{
    int i = (int)x; if ((float)i > x) --i;
    if (x - (float)i > 0.99f) ++i;
    return (float)i;
}
static float ret_step(float g, int delta)
{
    float db = ret_db(g);
    for (; delta; delta += delta > 0 ? -1 : 1) {
        if (db < RET_FLOOR_DB) { if (delta > 0) db = RET_FLOOR_DB; continue; }
        if (delta > 0) { float st = db >= -24.0f ? 0.5f : 1.0f; db = floor_tol(db / st + 0.01f) * st + st; }
        else { float st = db > -24.0f ? 0.5f : 1.0f; db = -floor_tol(-db / st + 0.01f) * st - st; }
        if (db > 0) db = 0;
        if (db < RET_FLOOR_DB - 0.01f) db = RET_FLOOR_DB - 1.0f;
    }
    return db < RET_FLOOR_DB ? 0.0f : db >= 0 ? 1.0f : ret_lin(db);
}
static void put_return(char out[8], const struct gke_fx *f)
{
    float db = ret_db(f->p[2]);
    if (!f->on) strcpy(out, "OFF");
    else if (db < RET_FLOOR_DB) strcpy(out, "-INF");
    else put_tenths(out, (int)(db * 10.0f + (db < 0 ? -0.5f : 0.5f)), "dB");
}
/* The reverb's decay time (60 dB), as the engine sets it from SIZE. */
float gk_reverb_seconds(void)
{
    const struct gke_fx *f = &snd.fx[GKE_FX_REVERB];
    return f->ir == GKE_IR_GATE ? 0.3f : 0.4f + f->p[0] * 5.6f;
}
void gk_reverb_get(struct gk_reverb *r)
{
    const struct gke_fx *f = &snd.fx[GKE_FX_REVERB];
    r->seconds = gk_reverb_seconds(); r->size = f->p[0]; r->treble = 1.0f - f->p[1]; r->pd = f->pd;
    r->ir = f->ir; r->mod = f->mod; r->diff = f->diff; r->bass = f->bass; r->ret = gk_return_value(GKE_FX_REVERB);
}
int gk_return_value(unsigned fx)
{
    if (fx >= GKE_FX || !snd.fx[fx].on) return -1;
    float db = ret_db(snd.fx[fx].p[2]);
    return db < RET_FLOOR_DB ? 0 : (int)((db - RET_FLOOR_DB) * (100.0f / -RET_FLOOR_DB) + 0.5f);
}
void gk_return_text(unsigned fx, char out[8]) { if (fx < GKE_FX) put_return(out, &snd.fx[fx]); else out[0] = 0; }
void gk_return_edit(unsigned fx, int delta)
{
    if (!delta || fx >= GKE_FX) return;
    struct gke_fx *f = &snd.fx[fx];
    f->p[2] = ret_step(f->on ? f->p[2] : 0, delta);
    f->on = 1; f->preset = 255;   /* edited, as the web app's knobs */
    sound_publish(); mark_dirty(fm1_millis());
}
unsigned gk_comp_reduction(void) { return (gk_comp_reduction_x10() + 5U) / 10U; }
unsigned gk_comp_reduction_x10(void) { return gke_reduction_x10(fx_target < 2 ? fx_target : fx_target + 1U); }   /* lanes: 3.. */
unsigned gk_comp_ratio_step(void)   /* 0 OFF, 1-4 the ratios, 5 ALL */
{
    const struct gke_comp *c = target_comp();
    if (!c->on) return 0;
    if (c->on == 2) return GK_RATIO_ALL;
    unsigned r = 0;
    for (unsigned k = 1; k < GK_RATIO_ALL; ++k) if (c->ra >= ratios[k] - 0.01f) r = k;
    return r ? r : 1U;
}
void gk_eq_curve(float lo, float hi, unsigned n, float *db) { gke_eq_curve(target_track(), lo, hi, n, db); }
void gk_eq_bands(float f[5], float g[5])
{
    const struct gke_track *t = target_track();
    for (unsigned b = 0; b < GKE_EQ_BANDS; ++b) { f[b] = t->eq[b].f; g[b] = t->eq[b].g; }
}
void gk_comp_times(float *attack, float *release) { const struct gke_comp *c = target_comp(); *attack = c->at; *release = c->re; }
unsigned gk_comp_shape(float *th, float *ratio, float *knee)
{
    const struct gke_comp *c = target_comp();
    *th = c->th; *ratio = c->on == 2 ? 20.0f : c->on && c->ra > 1.0f ? c->ra : 1.0f;
    *knee = c->on == 2 ? 1.0f : fx_target < 2 ? 6.0f : 4.0f;   /* as gke's comp_set: tracks 6 dB, lanes 4 dB, ALL 1 dB */
    return *ratio > 1.001f;
}
/* The EQ pages' knobs: band | what << 4. */
enum { EQK_FREQ, EQK_GAIN, EQK_SLOPE, EQK_NONE = 0xff };
static const uint8_t eq_knob[3][4] = {
    {0, 0 | EQK_GAIN << 4, 1, 1 | EQK_GAIN << 4},
    {2, 2 | EQK_GAIN << 4, 3, 3 | EQK_GAIN << 4},
    {GKE_HC, GKE_HC | EQK_SLOPE << 4, EQK_NONE, EQK_NONE}};
/* The EQ pages' dials: each knob's position 0..1 (frequency on a log scale over
 * its range, gain -15..+15 dB, slope 12 / 24 dB); -1 for an unused knob. */
void gk_eq_dials(unsigned fx, float pos[4])
{
    const struct gke_track *t = target_track();
    for (unsigned k = 0; k < 4; ++k) {
        unsigned m = fx >= GK_FX_EQ && fx < GK_FX_EQ + 3U ? eq_knob[fx - GK_FX_EQ][k] : EQK_NONE, b = m & 15U;
        if (m == EQK_NONE) { pos[k] = -1; continue; }
        const struct gke_eq *e = &t->eq[b];
        if (m >> 4 == EQK_GAIN) pos[k] = (e->g + 15.0f) / 30.0f;
        else if (m >> 4 == EQK_SLOPE) pos[k] = e->slope24 ? 1.0f : 0.0f;
        else {   /* semitone steps from eq_lo */
            unsigned n = 0, all = 0;
            for (float x = eq_lo[b]; x < e->f * 0.9999f; x *= 1.05946309f) ++n;
            for (float x = eq_lo[b]; x < eq_hi[b] * 0.9999f; x *= 1.05946309f) ++all;
            pos[k] = all ? (float)n / (float)all : 0;
        }
    }
}
/* The FX knobs as dial positions 0..1 (DELAY, CHORUS, DRIVE; the EQ pages as gk_eq_dials). */
void gk_fx_dials(unsigned fx, float pos[4])
{
    for (unsigned k = 0; k < 4; ++k) pos[k] = -1;
    if (fx >= GK_FX_EQ && fx <= GK_FX_EQ_CUT) { gk_eq_dials(fx, pos); return; }
    if (fx >= GK_FX_EQ) return;
    unsigned i = page_fx[fx];
    const struct gke_fx *f = &snd.fx[i];
    unsigned divs = gke_divs_count();
    pos[0] = i == GKE_FX_DELAY ? (divs > 1 ? f->p[0] / (float)(divs - 1U) : 0) : i == GKE_FX_CHORUS ? (f->p[0] - 0.1f) / 7.9f : f->p[0];
    pos[1] = f->p[1]; pos[2] = f->on ? f->p[2] : 0; pos[3] = snd.bsend[i];
}
void gk_fx_view(unsigned fx, struct gk_fx_view *view)
{
    static const char *const labels[GK_FX_PAGES][4] = {
        {"SIZE", "DAMP", "RETURN", "BASS SEND"}, {"TIME", "FEEDBACK", "RETURN", "BASS SEND"},
        {"DRIVE", "TONE", "RETURN", "BASS SEND"}, {"RATE", "DEPTH", "RETURN", "BASS SEND"},
        {"LOW FREQ", "LOW", "LM FREQ", "LO MID"}, {"HM FREQ", "HI MID", "HI FREQ", "HIGH"},
        {"HI CUT", "SLOPE", NULL, NULL}, {"THRESHOLD", "RATIO", "ATTACK", "RELEASE"}};
    memset(view, 0, sizeof *view);
    if ((fx & ~(unsigned)GK_FX_MORE) == GK_FX_REVERB) {
        /* REVERB: DECAY PRE-DELAY TYPE RETURN; REVERB 2: BASS TREBLE MOD DIFFUSION. */
        static const char *const types[4] = {"HALL", "PLATE", "ROOM", "GATE"};
        const struct gke_fx *f = &snd.fx[GKE_FX_REVERB];
        if (fx & GK_FX_MORE) {
            view->label[0] = "BASS"; view->label[1] = "TREBLE"; view->label[2] = "MOD"; view->label[3] = "DIFFUSION";
            strcpy(view->value[0], "x"); put_tenths(view->value[0] + 1, (int)(f->bass * 10.0f + 0.5f), "");
            put_pct(view->value[1], 1.0f - f->p[1]); put_pct(view->value[2], f->mod); put_pct(view->value[3], f->diff);
            return;
        }
        view->label[0] = "DECAY"; view->label[1] = "PRE-DELAY"; view->label[2] = "TYPE"; view->label[3] = "RETURN";
        put_tenths(view->value[0], (int)(gk_reverb_seconds() * 10.0f + 0.5f), "s");
        int ms = (int)(f->pd * 1000.0f + 0.5f);
        if (ms) { put_number(view->value[1], ms); strcat(view->value[1], "ms"); } else strcpy(view->value[1], "OFF");
        strcpy(view->value[2], types[f->ir < 4 ? f->ir : 0]);
        put_return(view->value[3], f);
        return;
    }
    if (fx >= GK_FX_PAGES) return;
    for (unsigned k = 0; k < 4; ++k) view->label[k] = labels[fx][k];
    if (fx < GK_FX_EQ) {
        unsigned i = page_fx[fx];
        const struct gke_fx *f = &snd.fx[i];
        if (i == GKE_FX_DELAY) strcpy(view->value[0], gke_div_name((unsigned)f->p[0]));
        else if (i == GKE_FX_CHORUS) put_tenths(view->value[0], (int)(f->p[0] * 10.0f + 0.5f), "Hz");
        else put_pct(view->value[0], f->p[0]);
        put_pct(view->value[1], f->p[1]);
        put_return(view->value[2], f);
        put_pct(view->value[3], snd.bsend[i]);
        return;
    }
    if (fx == GK_FX_COMP) {
        const struct gke_comp *c = target_comp();
        /* FET: INPUT drives the signal into the threshold (INPUT 27 = threshold -27 dB). */
        put_number(view->value[0], (int)(-c->th + 0.5f)); strcat(view->value[0], "dB");
        unsigned r = gk_comp_ratio_step();
        if (!r) strcpy(view->value[1], "OFF"); else if (r == GK_RATIO_ALL) strcpy(view->value[1], "ALL");
        else if (c->ra > ratios[r] - 0.01f && c->ra < ratios[r] + 0.01f) { put_number(view->value[1], (int)ratios[r]); strcat(view->value[1], ":1"); }
        else put_tenths(view->value[1], (int)(c->ra * 10.0f + 0.5f), ":1");   /* an older song's ratio, until K2 turns */
        if (c->at < 0.00095f) { put_number(view->value[2], (int)(c->at * 1e6f + 0.5f)); strcat(view->value[2], "us"); }
        else put_ms(view->value[2], c->at);
        put_ms(view->value[3], c->re);
        return;
    }
    const struct gke_track *t = target_track();
    for (unsigned k = 0; k < 4; ++k) {
        unsigned m = eq_knob[fx - GK_FX_EQ][k], b = m & 15U;
        if (m == EQK_NONE) continue;
        const struct gke_eq *e = &t->eq[b];
        if (m >> 4 == EQK_GAIN) put_db(view->value[k], (int)(e->g + (e->g < 0 ? -0.5f : 0.5f)));
        else if (m >> 4 == EQK_SLOPE) strcpy(view->value[k], e->slope24 ? "24dB" : "12dB");
        else if (b == GKE_HC && e->f >= 19990.0f) strcpy(view->value[k], "OFF");
        else put_hz(view->value[k], e->f);
    }
}
static float stepf(float v, int delta, float step, float lo, float hi)
{
    v += (float)delta * step;
    return v < lo ? lo : v > hi ? hi : v;
}
void gk_fx_knob(unsigned fx, unsigned knob, int delta)
{
    if (!delta || knob > 3) return;
    if ((fx & ~(unsigned)GK_FX_MORE) == GK_FX_REVERB) {
        struct gke_fx *f = &snd.fx[GKE_FX_REVERB];
        if (fx & GK_FX_MORE) {
            if (knob == 0) f->bass = stepf(f->bass, delta, 0.1f, 0.5f, 2.0f);
            else if (knob == 1) f->p[1] = stepf(f->p[1], -delta, 0.01f, 0, 1);   /* TREBLE: less damping */
            else if (knob == 2) f->mod = stepf(f->mod, delta, 0.01f, 0, 1);
            else f->diff = stepf(f->diff, delta, 0.01f, 0, 1);
        } else if (knob == 0) f->p[0] = stepf(f->p[0], delta, 0.01f, 0, 1);
        else if (knob == 1) f->pd = (float)(int)(stepf(f->pd * 1000.0f + 0.5f, delta, 1, 0, 100)) / 1000.0f;
        else if (knob == 2) {   /* TYPE: brings its character (modulation, diffusion, bass decay) */
            int t = (int)f->ir + (delta > 0 ? 1 : -1);
            f->ir = (uint8_t)(t < 0 ? 0 : t > GKE_IR_GATE ? GKE_IR_GATE : t);
            gke_reverb_character(f);
        } else { f->p[2] = ret_step(f->on ? f->p[2] : 0, delta); f->on = 1; }
        f->preset = 255;
        sound_publish(); mark_dirty(fm1_millis());
        return;
    }
    if (fx >= GK_FX_PAGES) return;
    if (fx < GK_FX_EQ) {
        unsigned i = page_fx[fx];
        struct gke_fx *f = &snd.fx[i];
        if (knob == 3) snd.bsend[i] = stepf(snd.bsend[i], delta, 0.01f, 0, 1);
        else {
            if (knob == 0 && i == GKE_FX_DELAY) f->p[0] = stepf(f->p[0], delta > 0 ? 1 : -1, 1, 0, (float)(gke_divs_count() - 1U));
            else if (knob == 0 && i == GKE_FX_CHORUS) f->p[0] = stepf(f->p[0], delta, 0.1f, 0.1f, 8);
            else if (knob == 2) { f->p[2] = ret_step(f->p[2], delta); f->on = f->p[2] > 0; }
            else f->p[knob] = stepf(f->p[knob], delta, 0.01f, 0, 1);
            f->preset = 255;
        }
    } else if (fx == GK_FX_COMP) {
        struct gke_comp *c = target_comp();
        if (knob == 0) c->th = stepf(c->th, -delta, 1, -60, 0);   /* INPUT: more input, lower threshold */
        else if (knob == 1) {
            int n = (int)gk_comp_ratio_step() + (delta > 0 ? 1 : -1);
            n = n < 0 ? 0 : n >= GK_RATIO_STEPS ? GK_RATIO_STEPS - 1 : n;
            c->on = (uint8_t)(n == GK_RATIO_ALL ? 2 : n > 0); if (n) c->ra = ratios[n];
        } else if (knob == 2) c->at = stepf(c->at * (delta > 0 ? 1.2f : 0.833f), 0, 0, 0.0001f, 0.002f);
        else c->re = stepf(c->re * (delta > 0 ? 1.15f : 0.87f), 0, 0, 0.05f, 1.1f);
        comp_choice = GK_NONE;
    } else {
        struct gke_track *t = target_track();
        unsigned m = eq_knob[fx - GK_FX_EQ][knob], b = m & 15U;
        if (m == EQK_NONE) return;
        if (m >> 4 == EQK_GAIN) t->eq[b].g = stepf(t->eq[b].g, delta, 0.5f, -15, 15);
        else if (m >> 4 == EQK_SLOPE) t->eq[b].slope24 = delta > 0;
        else {
            float f = t->eq[b].f;
            for (int s = delta; s > 0; --s) f *= 1.05946309f;
            for (int s = delta; s < 0; ++s) f /= 1.05946309f;
            t->eq[b].f = f < eq_lo[b] ? eq_lo[b] : f > eq_hi[b] ? eq_hi[b] : f;
        }
        eq_choice = GK_NONE;
    }
    sound_publish(); mark_dirty(fm1_millis());
}

/* ------------------------------------------------------------- storage */
/* A song image: header, the 24 patterns, then these parts in order. Older
 * images stop after any part; the missing parts get their defaults. The
 * working song lives in two banks (written in turn); each song slot holds
 * one image. */
enum { GK_MAGIC = 0x31534b47U /* "GKS1" */, GK_BANK_BYTES = 4096 };   /* a song image: one sector (about 500 notes) */
struct gk_record { uint32_t magic, sequence, bytes, crc; };
struct gk_sound_record {
    uint8_t bass, kit, fx[GK_FX_ENGINE], valid;           /* valid = 1: the snapshot below is set */
    uint8_t effects[4], drum_send[2], bass_send[2];
    uint8_t bass_drive, bass_type, drum_drive, drum_dist;
};
struct gk_master_record { struct gk_master m; uint8_t eq, comp, chorus, song_slot; };
struct gk_chorus_record { struct gk_chorus c; };
struct gk_name_record { char name[GK_NAME]; };
/* The song's sounds (part 5 of a song image): every setting GK can edit,
 * as int16 (value x scale), and the switches as bytes. */
enum { GK_SOUND_VALUES = 135, GK_SOUND_BYTES = 30 };
struct gk_sound2_record { uint8_t version, values, bytes, pad; int16_t v[GK_SOUND_VALUES]; uint8_t b[GK_SOUND_BYTES]; };
static unsigned sound_values(struct gke_sound *s, float **v, float *sc)
{
    unsigned n = 0;
#define F(x, k) (v[n] = &(x), sc[n] = (k), ++n)
    F(s->bpm, 100); F(s->swing, 10000); F(s->master, 10000); F(s->gate, 10000); F(s->synth.cut, 1);
    for (unsigned t = 0; t < 2; ++t) {
        struct gke_track *k = t ? &s->bass : &s->drums;
        F(k->level, 10000); F(k->pan, 10000);
        for (unsigned b = 0; b < GKE_EQ_BANDS; ++b) { F(k->eq[b].g, 100); F(k->eq[b].f, 1); }
        F(k->comp.th, 100); F(k->comp.ra, 100); F(k->comp.at, 10000); F(k->comp.re, 10000);
    }
    for (unsigned i = 0; i < GKE_FX; ++i) { F(s->bsend[i], 10000); for (unsigned k = 0; k < 3; ++k) F(s->fx[i].p[k], 1000); }
    F(s->fx[GKE_FX_REVERB].pd, 10000); F(s->fx[GKE_FX_DELAY].tone, 1);
    for (unsigned l = 0; l < GK_LANES; ++l) {
        struct gke_lane *L = &s->lane[l];
        F(L->level, 10000); F(L->pan, 10000);
        for (unsigned k = 0; k < 4; ++k) F(L->send[k], 10000);
        F(L->comp.th, 100); F(L->comp.ra, 100); F(L->comp.at, 10000); F(L->comp.re, 10000);
    }
#undef F
    return n;
}
static unsigned sound_bytes(struct gke_sound *s, uint8_t **b)
{
    unsigned n = 0;
    for (unsigned i = 0; i < GKE_FX; ++i) { b[n++] = &s->fx[i].on; b[n++] = &s->fx[i].preset; }
    b[n++] = &s->fx[GKE_FX_REVERB].ir;
    b[n++] = &s->drums.comp.on; b[n++] = &s->bass.comp.on;
    b[n++] = &s->drums.eq[GKE_HC].slope24; b[n++] = &s->bass.eq[GKE_HC].slope24;
    for (unsigned l = 0; l < GK_LANES; ++l) { b[n++] = &s->lane[l].comp.on; b[n++] = &s->lane[l].snd; }
    b[n++] = &s->kit;
    return n;
}
static void sound_pack(struct gk_sound2_record *r)
{
    static float *v[GK_SOUND_VALUES]; static float sc[GK_SOUND_VALUES]; static uint8_t *b[GK_SOUND_BYTES];
    memset(r, 0, sizeof *r);
    unsigned nv = sound_values(&snd, v, sc), nb = sound_bytes(&snd, b);
    r->version = 1; r->values = (uint8_t)nv; r->bytes = (uint8_t)nb;
    for (unsigned i = 0; i < nv; ++i) {
        float x = *v[i] * sc[i];
        r->v[i] = (int16_t)(x > 32767 ? 32767 : x < -32767 ? -32767 : x + (x < 0 ? -0.5f : 0.5f));
    }
    for (unsigned i = 0; i < nb; ++i) r->b[i] = *b[i];
}
static void sound_unpack(const struct gk_sound2_record *r)
{
    static float *v[GK_SOUND_VALUES]; static float sc[GK_SOUND_VALUES]; static uint8_t *b[GK_SOUND_BYTES];
    if (r->version != 1) return;
    unsigned nv = sound_values(&snd, v, sc), nb = sound_bytes(&snd, b);
    for (unsigned i = 0; i < nv && i < r->values; ++i) *v[i] = (float)r->v[i] / sc[i];
    for (unsigned i = 0; i < nb && i < r->bytes; ++i) *b[i] = r->b[i];
}
/* Full settings (gke_fields): staged as int32 before they are applied, so a
 * song image is checked whole first. */
enum { GK_FIELDS_MAX = 400 };   /* the sound fields and the GLOB, USR, RVB and MOD blocks */
static int32_t staged[GK_FIELDS_MAX];
static unsigned staged_count;
static uint8_t staged_kit, staged_bass;   /* web kit number, bass preset (GK_NONE / 127 = none) */
/* -------------------------------------------------------------- GLOBAL
 * Device settings. The GK ones are saved with the working song (after its
 * sound fields, marked GLOB, which older firmware skips); a song slot's copy
 * is never loaded. Bluetooth, clock and MIDI Thru are the FM1's own settings. */
static struct gke_global glob = {9, 0, 0, 0, 9, 0, 0, 0, 1, 1, -8, 0, 3, 0, 0, 1, 0, 5, 0, 0, 1, 19};
/* The block holds GLOB_N values; older ones hold the first 10 (no arpeggiator). */
enum { GLOB_MAGIC = 0x424f4c47 /* "GLOB" */, GLOB_N = 21, USR_MAGIC = 0x50525355 /* "USRP" */, RVB_MAGIC = 0x31425652 /* "RVB1" */,
       MOD_MAGIC = 0x31444f4d /* "MOD1" */, MOD_N = 25 };
static uint8_t *const glob_u8[GLOB_N] = {&glob.in_drum, &glob.in_bass, &glob.map, &glob.fixed, &glob.out_drum,
                                         &glob.out_bass, &glob.out_notes, &glob.transport_in, &glob.limiter, NULL,
                                         &glob.arp_on, &glob.arp_rate, &glob.arp_dir, &glob.arp_range, &glob.arp_gate, &glob.arp_hold,
                                         &glob.rec_quant, &glob.rec_vel, &glob.rec_mode, &glob.rec_click, &glob.click_lvl};
static const int8_t glob_lo[GLOB_N] = {0, 0, 0, 0, 0, 0, 0, 0, 0, -12, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
                    glob_hi[GLOB_N] = {16, 16, 1, 1, 15, 15, 3, 1, 1, 0, 1, GKE_ARP_RATES - 1, GKE_ARP_DIRS - 1, 3, 3, 1, 5, 2, 2, 4, 31};
static int32_t glob_get(unsigned i) { return glob_u8[i] ? *glob_u8[i] : glob.ceiling; }
static void glob_set(unsigned i, int32_t v)
{
    v = v < glob_lo[i] ? glob_lo[i] : v > glob_hi[i] ? glob_hi[i] : v;
    if (glob_u8[i]) *glob_u8[i] = (uint8_t)v; else glob.ceiling = (int8_t)v;
}
static void global_from_staged(unsigned from);
static void user_from_staged(unsigned from);
struct fields_io { unsigned i; };
static void fields_save(void *c, const struct gke_field *f)
{
    struct fields_io *io = c;
    if (io->i < GK_FIELDS_MAX) staged[io->i] = gke_field_get(f);
    ++io->i;
}
static void fields_load(void *c, const struct gke_field *f)
{
    struct fields_io *io = c;
    if (io->i < staged_count && io->i < GK_FIELDS_MAX) gke_field_set(f, staged[io->i]);
    ++io->i;
}
static void fields_none(void *c, const struct gke_field *f) { (void)c; (void)f; }
static void stage_current(void)
{
    struct fields_io io = {0};
    unsigned n = gke_fields(&snd, fields_save, &io);
    staged_count = n < GK_FIELDS_MAX ? n : GK_FIELDS_MAX;
    staged_kit = (uint8_t)kit_to_web(snd.kit);
    staged_bass = snd.bass_preset < gke_bass_presets_count() ? snd.bass_preset : 127;
}
/* staged -> snd (fields the sender did not know keep their value). 1 = the kit changed. */
static unsigned stage_apply(void)
{
    user_on[0] = user_on[1] = 0;   /* a song's USR block sets them again (user_from_staged) */
    unsigned kit = kit_from_web(staged_kit), before = snd.kit;
    struct fields_io io = {0};
    (void)gke_fields(&snd, fields_load, &io);
    if (kit < gke_kits_count()) snd.kit = (uint8_t)kit;
    snd.bass_preset = staged_bass < gke_bass_presets_count() ? staged_bass : GK_NONE;
    const struct gke_kit *k = gke_kit(snd.kit);
    for (unsigned l = 0; l < GK_LANES; ++l)
        if (k && snd.lane[l].snd >= k->sounds) snd.lane[l].snd = k->lane[l];
    for (unsigned i = 0; i < GKE_FX; ++i)
        if (snd.fx[i].preset != 255 && snd.fx[i].preset >= gke_fx_presets_count(i)) snd.fx[i].preset = 255;
    return snd.kit != before;
}
struct gk_extras {
    struct gk_sound_record snd;      /* without: the project's sounds */
    struct gk_master_record mr;      /* without: EQ FLAT, comp OFF */
    struct gk_chorus_record cr;      /* without: chorus OFF */
    struct gk_name_record nm;        /* without: no name */
    struct gk_sound2_record s2;      /* without: the presets' settings (GK before its own engine) */
};
enum { GK_EXTRA_PARTS = 6 };
static const uint16_t extra_sizes[GK_EXTRA_PARTS] = {
    0, sizeof(struct gk_sound_record), sizeof(struct gk_sound_record) + sizeof(struct gk_master_record),
    sizeof(struct gk_sound_record) + sizeof(struct gk_master_record) + sizeof(struct gk_chorus_record),
    sizeof(struct gk_extras) - sizeof(struct gk_sound2_record), sizeof(struct gk_extras)};
_Static_assert(sizeof(struct gk_extras) == sizeof(struct gk_sound_record) + sizeof(struct gk_master_record) +
               sizeof(struct gk_chorus_record) + sizeof(struct gk_name_record) + sizeof(struct gk_sound2_record), "GK extras are packed");
/* Before cells: 1/16 1/16T 1/8T patterns of at most 64 steps (GKS1, GKS2 images). */
enum { OLD_STEPS = 64, OLD_PATTERN = 2 + 5 * OLD_STEPS, OLD_STORE = GK_SCENES * GK_SLOTS * OLD_PATTERN };
static uint32_t saved_sequence, dirty_ms;
static uint8_t dirty, storage_bank;
static int8_t storage_state;
/* Song images are read and checked here before they replace the working song. RAM is
 * short, so this borrows the delay line's buffer for the moment (gke_delay_borrow). */
static struct gk_pattern (*scratch)[GK_SLOTS];
static unsigned scratch_users;
static int scratch_take(void)
{
    if (!scratch_users) {
        void *b = gke_delay_borrow(sizeof(struct gk_pattern) * GK_SCENES * GK_SLOTS);
        if (!b) return -1;
        scratch = (struct gk_pattern (*)[GK_SLOTS])b;
    }
    ++scratch_users;
    return 0;
}
static void scratch_give(void)
{
    if (scratch_users && !--scratch_users) { scratch = NULL; gke_delay_return(); }
}
static char song_name[GK_NAME];
static char song_names[GK_SONGS][GK_NAME];
static uint8_t slot_used, song_slot = GK_NONE, song_event;   /* song_event: 1 saved, 2 loaded (over SysEx) */
static uint32_t song_ms;
uint32_t gk_flash_offset(void) { return GROOVE_GK_OFFSET; }
static void mark_dirty(uint32_t now) { dirty = 1; dirty_ms = now; }
static int storage_free(void)
{
    if (fm1_flash_size() < GROOVE_FLASH_BYTES) return FM1_FLASH_UNAVAILABLE;
    /* An older sample bank may extend into GK's sectors (songs or working song): never overwrite it. */
    if (GROOVE_SAMPLE_OFFSET + groove_samples_size() > GROOVE_GK_SONGS_OFFSET) return -10;
    return 0;
}
static void extras_defaults(struct gk_extras *x)
{
    memset(x, 0, sizeof *x);
    x->snd.bass = x->snd.kit = GK_NONE; memset(x->snd.fx, GK_NONE, sizeof x->snd.fx);
    gk_master_defaults(&x->mr.m); gk_chorus_defaults(&x->cr.c);
}
/* Images. v3 ("GKS3", written now): header, name, song slot, kit (web
 * number), bass preset, field count (u16), the fields (int32), then the 24
 * patterns: bars, grid, cell count, and per used cell: cell, drum lanes,
 * bass note, then velocity if drums, then velocity, flags, length if a note.
 * v2 ("GKS2") is the same with the old 64-step patterns, zero runs packed
 * (00 n = n zero bytes); v1 ("GKS1"): header, the old patterns, then the
 * extras parts. Old patterns are moved onto cells as they are read. All are
 * streamed through a 256-byte buffer. */
enum { GK_MAGIC2 = 0x32534b47U /* "GKS2" */, GK_MAGIC3 = 0x33534b47U /* "GKS3" */, GK_EXTRA_V2 = 0xffffU };
static struct {
    uint32_t at, n, end, crc; unsigned fill, pos; int err; uint8_t dry; uint8_t buf[256];
} io;
static void io_flush(void)
{
    if (!io.fill) return;
    if (!io.dry && !io.err) io.err = fm1_flash_write(io.at + sizeof(struct gk_record) + io.n, io.buf, io.fill);
    io.crc = groove_crc32(io.crc, io.buf, io.fill);
    io.n += io.fill; io.fill = 0;
}
static void io_put(uint8_t b) { io.buf[io.fill++] = b; if (io.fill == sizeof io.buf) io_flush(); }
static void io_put32(uint32_t v) { for (unsigned i = 0; i < 4; ++i) io_put((uint8_t)(v >> (8 * i))); }
static int io_get(void)
{
    if (io.pos == io.fill) {
        if (io.err || io.n >= io.end) { io.err = -1; return 0; }
        uint32_t k = io.end - io.n < sizeof io.buf ? io.end - io.n : sizeof io.buf;
        if (fm1_flash_read(io.at + sizeof(struct gk_record) + io.n, io.buf, k)) { io.err = -1; return 0; }
        io.crc = groove_crc32(io.crc, io.buf, k);
        io.n += k; io.fill = k; io.pos = 0;
    }
    return io.buf[io.pos++];
}
static uint32_t io_get32(void) { uint32_t v = 0; for (unsigned i = 0; i < 4; ++i) v |= (uint32_t)io_get() << (8 * i); return v; }
/* An old pattern (OLD_PATTERN bytes: bars, grid, drum, dvel, note, bvel, bflag) onto cells. */
static void old_convert(const uint8_t *o, struct gk_pattern *p)
{
    static const uint8_t per_bar[3] = {16, 24, 12};
    pattern_clear(p);
    unsigned bars = o[0], grid = o[1] < 3 ? o[1] : 0U, spb = per_bar[grid];
    if (bars < 1 || bars > 4) return;
    p->bars = (uint8_t)bars; p->grid = (uint8_t)grid;
    const uint8_t *drum = o + 2, *dvel = drum + OLD_STEPS, *note = dvel + OLD_STEPS, *bvel = note + OLD_STEPS, *bflag = bvel + OLD_STEPS;
    for (unsigned i = 0; i < bars * spb && i < OLD_STEPS; ++i) {
        int c = gk_tick_cell(i * GK_TICKS_BAR / spb);
        if (c < 0) continue;
        p->drum[c] = drum[i]; p->dvel[c] = drum[i] ? dvel[i] : 0;
        if (note[i]) {
            p->note[c] = note[i]; p->bvel[c] = bvel[i]; p->bflag[c] = bflag[i] & 3U;
            p->blen[c] = (uint8_t)clamp_len((int)(((bflag[i] >> 2) + 1U) * GK_TICKS_BAR / spb));
        }
    }
}
static struct { uint8_t b[OLD_PATTERN]; unsigned fill, k; } old_in;   /* v1/v2: one old pattern at a time */
static void old_put(uint8_t c)
{
    old_in.b[old_in.fill++] = c;
    if (old_in.fill == OLD_PATTERN) { old_convert(old_in.b, &scratch[0][0] + old_in.k); ++old_in.k; old_in.fill = 0; }
}
static void pattern_put(const struct gk_pattern *p)
{
    unsigned n = 0, cells = cells_of(p);
    for (unsigned c = 0; c < cells; ++c) n += p->drum[c] || p->note[c];
    io_put((uint8_t)bars_of(p)); io_put(p->grid < GK_GRIDS ? p->grid : 0); io_put((uint8_t)n);
    for (unsigned c = 0; c < cells; ++c) {
        if (!p->drum[c] && !p->note[c]) continue;
        io_put((uint8_t)c); io_put(p->drum[c]); io_put(p->note[c]);
        if (p->drum[c]) io_put(p->dvel[c]);
        if (p->note[c]) { io_put(p->bvel[c]); io_put(p->bflag[c]); io_put(p->blen[c]); }
    }
}
static int pattern_get(struct gk_pattern *p)
{
    pattern_clear(p);
    unsigned bars = (unsigned)io_get(), grid = (unsigned)io_get(), n = (unsigned)io_get();
    if (!gk_grid_valid(grid, bars)) return -1;
    p->bars = (uint8_t)bars; p->grid = (uint8_t)grid;
    for (unsigned i = 0; i < n && !io.err; ++i) {
        unsigned c = (unsigned)io_get();
        if (c >= bars * GK_CELLS_BAR) return -1;
        p->drum[c] = (uint8_t)io_get(); p->note[c] = (uint8_t)io_get();
        if (p->drum[c]) p->dvel[c] = (uint8_t)io_get();
        if (p->note[c]) { p->bvel[c] = (uint8_t)io_get(); p->bflag[c] = (uint8_t)(io_get() & 3); p->blen[c] = (uint8_t)clamp_len(io_get()); }
    }
    return 0;
}
/* The MOD block: LFO 2 (shape, rate, depth), the RETRIGs, the LFO paths, the mod
 * envelope, its path, the filter (type, cutoff, resonance, drive); x 1000 / 10000. */
static int32_t mod_i(float v, float k) { return (int32_t)(v * k + (v < 0 ? -0.5f : 0.5f)); }
static void mod_block(int32_t *m)
{
    unsigned n = 0;
    m[n++] = snd.lfo2.shape; m[n++] = mod_i(snd.lfo2.rate, 10000); m[n++] = mod_i(snd.lfo2.depth, 10000);
    m[n++] = snd.lsync[0]; m[n++] = snd.lsync[1];
    for (unsigned j = 0; j < 2; ++j) for (unsigned i = 0; i < 4; ++i) m[n++] = mod_i(snd.lpath[j][i], 1000);
    m[n++] = mod_i(snd.env2.a, 100000); m[n++] = mod_i(snd.env2.d, 100000); m[n++] = mod_i(snd.env2.s, 100000); m[n++] = mod_i(snd.env2.r, 100000);
    for (unsigned i = 0; i < 4; ++i) m[n++] = mod_i(snd.epath[i], 1000);
    m[n++] = snd.ftype; m[n++] = mod_i(snd.fcut, 10); m[n++] = mod_i(snd.fres, 10000); m[n++] = mod_i(snd.fdrive, 10000);
}
static float mod_f(int32_t v, float k, float lo, float hi) { float x = (float)v / k; return x < lo ? lo : x > hi ? hi : x; }
/* After a song's fields are staged: its MOD block, or (an older song) the defaults,
 * LFO 1 going where its DEST says. */
static void mod_from_staged(unsigned from)
{
    gke_mod_defaults(&snd);
    for (unsigned i = from; i + 2U + MOD_N <= staged_count; ++i)
        if (staged[i] == (int32_t)MOD_MAGIC && staged[i + 1U] == MOD_N) {
            const int32_t *m = &staged[i + 2U]; unsigned n = 0;
            snd.lfo2.shape = (uint8_t)(m[n] & 3); ++n;
            snd.lfo2.rate = mod_f(m[n++], 10000, 0.05f, 20); snd.lfo2.depth = mod_f(m[n++], 10000, 0, 1);
            snd.lsync[0] = m[n++] != 0; snd.lsync[1] = m[n++] != 0;
            for (unsigned j = 0; j < 2; ++j) for (unsigned k = 0; k < 4; ++k) snd.lpath[j][k] = mod_f(m[n++], 1000, -1, 1);
            snd.env2.a = mod_f(m[n++], 100000, 0, 5); snd.env2.d = mod_f(m[n++], 100000, 0, 5);
            snd.env2.s = mod_f(m[n++], 100000, 0, 1); snd.env2.r = mod_f(m[n++], 100000, 0, 5);
            for (unsigned k = 0; k < 4; ++k) snd.epath[k] = mod_f(m[n++], 1000, -1, 1);
            snd.ftype = (uint8_t)(m[n] >= 0 && m[n] < GKE_FILT_TYPES ? m[n] : 0); ++n;
            snd.fcut = mod_f(m[n++], 10, 20, 18000); snd.fres = mod_f(m[n++], 10000, 0, 1); snd.fdrive = mod_f(m[n++], 10000, 0, 1);
            break;
        }
    sound_publish();
}
/* The v3 body from store, snd, song_name and song_slot. */
static void image3_body(void)
{
    stage_current();
    for (unsigned i = 0; i < GK_NAME; ++i) io_put((uint8_t)song_name[i]);
    io_put(song_slot); io_put(staged_kit); io_put(staged_bass);
    unsigned total = staged_count + 2U + GLOB_N + 4U + 5U + 2U + MOD_N;   /* the sound fields, the GLOBAL, USR, RVB and MOD blocks */
    io_put((uint8_t)total); io_put((uint8_t)(total >> 8));
    for (unsigned i = 0; i < staged_count; ++i) io_put32((uint32_t)staged[i]);
    io_put32(GLOB_MAGIC); io_put32(GLOB_N);
    for (unsigned i = 0; i < GLOB_N; ++i) io_put32((uint32_t)glob_get(i));
    /* The user presets in use (older firmware skips the block). */
    io_put32(USR_MAGIC); io_put32(2); io_put32(user_on[0]); io_put32(user_on[1]);
    /* The reverb's character (modulation, diffusion, bass decay x 1000). */
    const struct gke_fx *rv = &snd.fx[GKE_FX_REVERB];
    io_put32(RVB_MAGIC); io_put32(3);
    io_put32((uint32_t)(int32_t)(rv->mod * 1000.0f + 0.5f)); io_put32((uint32_t)(int32_t)(rv->diff * 1000.0f + 0.5f)); io_put32((uint32_t)(int32_t)(rv->bass * 1000.0f + 0.5f));
    /* The bass's LFO 2, mod envelope, paths and filter (older firmware skips the block). */
    int32_t m[MOD_N]; mod_block(m);
    io_put32(MOD_MAGIC); io_put32(MOD_N);
    for (unsigned i = 0; i < MOD_N; ++i) io_put32((uint32_t)m[i]);
    for (unsigned sc = 0; sc < GK_SCENES; ++sc)
        for (unsigned sl = 0; sl < GK_SLOTS; ++sl) pattern_put(&store[sc][sl]);
    io_flush();
}
/* The working song fits one image (a dry run). */
static unsigned song_fits(void)
{
    io.at = 0; io.n = 0; io.crc = ~0U; io.fill = 0; io.err = 0; io.dry = 1;
    image3_body();
    return io.n <= GK_BANK_BYTES - sizeof(struct gk_record);
}
static int image23_read(uint32_t at, const struct gk_record *r, struct gk_extras *x)
{
    if (r->bytes > GK_BANK_BYTES - sizeof *r) return -1;
    io.at = at; io.n = 0; io.end = r->bytes; io.crc = ~0U; io.fill = io.pos = 0; io.err = 0;
    for (unsigned i = 0; i < GK_NAME; ++i) x->nm.name[i] = (char)io_get();
    x->mr.song_slot = (uint8_t)io_get();
    staged_kit = (uint8_t)io_get(); staged_bass = (uint8_t)io_get();
    unsigned count = (unsigned)io_get(); count |= (unsigned)io_get() << 8;
    staged_count = 0;
    for (unsigned i = 0; i < count && !io.err; ++i) {
        uint32_t v = io_get32();
        if (i < GK_FIELDS_MAX) staged[staged_count++] = (int32_t)v;
    }
    if (r->magic == GK_MAGIC3) {
        for (unsigned k = 0; k < GK_SCENES * GK_SLOTS && !io.err; ++k)
            if (pattern_get(&scratch[0][0] + k)) return -1;
    } else {
        old_in.fill = old_in.k = 0;
        for (unsigned i = 0; i < OLD_STORE && !io.err;) {
            uint8_t c = (uint8_t)io_get();
            if (c) { old_put(c); ++i; continue; }
            unsigned run = (unsigned)io_get();
            if (!run || i + run > OLD_STORE) return -1;
            for (unsigned j = 0; j < run; ++j) old_put(0);
            i += run;
        }
    }
    if (io.err || io.pos != io.fill || io.n != io.end || ~io.crc != r->crc) return -1;
    return 0;
}
/* Reads and checks an image into scratch and *x (v2, v3: and staged). 0 = valid. */
static unsigned last_extra;   /* bytes of extras in the image read last, GK_EXTRA_V2 for v2 and v3 */
static int image_read(uint32_t at, uint32_t *sequence, struct gk_extras *x)
{
    struct gk_record r;
    extras_defaults(x);
    if (fm1_flash_read(at, &r, sizeof r)) return -1;
    if (r.magic == GK_MAGIC2 || r.magic == GK_MAGIC3) {
        if (image23_read(at, &r, x)) return -1;
        x->nm.name[GK_NAME - 1] = 0;
        if (sequence) *sequence = r.sequence;
        last_extra = GK_EXTRA_V2;
        return 0;
    }
    if (r.magic != GK_MAGIC || r.bytes < OLD_STORE) return -1;
    uint32_t extra = r.bytes - OLD_STORE; unsigned known = 0;
    for (unsigned i = 0; i < GK_EXTRA_PARTS; ++i) known |= extra == extra_sizes[i];
    if (!known) return -1;
    uint32_t crc = ~0U;
    old_in.fill = old_in.k = 0;
    for (unsigned k = 0; k < GK_SCENES * GK_SLOTS; ++k) {
        if (fm1_flash_read(at + sizeof r + k * OLD_PATTERN, old_in.b, OLD_PATTERN)) return -1;
        crc = groove_crc32(crc, old_in.b, OLD_PATTERN);
        old_convert(old_in.b, &scratch[0][0] + k);
    }
    if (extra && fm1_flash_read(at + sizeof r + OLD_STORE, x, extra)) return -1;
    if (extra) crc = groove_crc32(crc, x, extra);
    if (~crc != r.crc) return -1;
    x->nm.name[GK_NAME - 1] = 0;
    if (sequence) *sequence = r.sequence;
    last_extra = extra;
    return 0;
}
static int image_write(uint32_t at, uint32_t sequence, const struct gk_extras *x)
{
    (void)x;
    /* Edits that would not fit are refused, so this only fails on a bad sector. */
    if (!song_fits()) return -11;
    int r = 0;
    for (uint32_t s = 0; s < GK_BANK_BYTES && !r; s += 4096U) r = fm1_flash_erase(at + s);
    if (r) return r;
    io.at = at; io.n = 0; io.crc = ~0U; io.fill = 0; io.err = 0; io.dry = 0;
    image3_body();
    if (io.err) return io.err;
    struct gk_record rec = {GK_MAGIC3, sequence, io.n, ~io.crc};
    return fm1_flash_write(at, &rec, sizeof rec); /* header last = commit */
}
/* scratch and *x become the working song (RAM only). */
static void image_apply(const struct gk_extras *x, unsigned extra)
{
    memcpy(store, scratch, sizeof store);
    for (unsigned sc = 0; sc < GK_SCENES; ++sc)
        for (unsigned sl = 0; sl < GK_SLOTS; ++sl)
            if (!gk_grid_valid(store[sc][sl].grid, store[sc][sl].bars)) pattern_clear(&store[sc][sl]);
    /* Presets first (every image has them), then the saved settings over them. */
    const struct gk_sound_record *r = &x->snd;
    gke_defaults(&snd);
    if (extra == GK_EXTRA_V2) {
        (void)stage_apply();
        memcpy(song_name, x->nm.name, sizeof song_name);
        song_slot = x->mr.song_slot < GK_SONGS ? x->mr.song_slot : GK_NONE;
        return;
    }
    if (extra >= extra_sizes[1]) {
        if (r->bass < gke_bass_presets_count()) gke_bass_load(&snd, r->bass);
        if (kit_from_web(r->kit) < gke_kits_count()) gke_kit_load(&snd, kit_from_web(r->kit));
        for (unsigned f = 0; f < GK_FX_ENGINE; ++f) if (r->fx[f] < fx_count(f)) gke_fx_load(&snd, page_fx[f], r->fx[f]);
    }
    if (extra >= extra_sizes[2] && x->mr.chorus < fx_count(GK_FX_CHORUS)) gke_fx_load(&snd, GKE_FX_CHORUS, x->mr.chorus);
    if (extra >= extra_sizes[5]) sound_unpack(&x->s2);
    memcpy(song_name, extra >= extra_sizes[4] ? x->nm.name : "", sizeof song_name);
    song_slot = extra >= extra_sizes[2] && x->mr.song_slot < GK_SONGS ? x->mr.song_slot : GK_NONE;
}
static void current_extras(struct gk_extras *x)
{
    memset(x, 0, sizeof *x);
    x->snd.valid = 0;
    x->snd.bass = snd.bass_preset; x->snd.kit = (uint8_t)kit_to_web(snd.kit);
    for (unsigned f = 0; f < GK_FX_ENGINE; ++f) x->snd.fx[f] = (uint8_t)gk_fx_preset(f);
    x->mr.eq = x->mr.comp = GK_NONE;
    x->mr.chorus = (uint8_t)gk_fx_preset(GK_FX_CHORUS);
    x->mr.song_slot = song_slot;
    memcpy(x->nm.name, song_name, sizeof x->nm.name);
    sound_pack(&x->s2);
}
static void storage_load(void)
{
    storage_state = (int8_t)storage_free();
    if (storage_state || scratch_take()) return;
    int best = -1;
    for (unsigned b = 0; b < 2; ++b) {
        static struct gk_extras x; uint32_t sequence;
        if (image_read(GROOVE_GK_OFFSET + b * GK_BANK_BYTES, &sequence, &x)) continue;
        if (best >= 0 && sequence <= saved_sequence) continue;
        image_apply(&x, last_extra);
        if (last_extra == GK_EXTRA_V2) global_from_staged(gke_fields(&snd, fields_none, NULL));
        if (last_extra == GK_EXTRA_V2) user_from_staged(gke_fields(&snd, fields_none, NULL));
        saved_sequence = sequence; storage_bank = (uint8_t)b; best = (int)b;
    }
    scratch_give();
}
static void storage_save(void)
{
    int r = storage_free();
    storage_state = (int8_t)r;
    if (r) return;
    unsigned bank = storage_bank ^ 1U;
    static struct gk_extras x; current_extras(&x);
    r = image_write(GROOVE_GK_OFFSET + bank * GK_BANK_BYTES, saved_sequence + 1U, &x);
    if (r) { storage_state = (int8_t)r; return; }
    saved_sequence = saved_sequence + 1U; storage_bank = (uint8_t)bank; dirty = 0;
}


static unsigned glob_follow_seen = 2;
static void global_publish(void)
{
    glob.follow = groove_clock_mode() == GROOVE_CLOCK_MIDI;
    glob_follow_seen = glob.follow;
    gke_global_set(&glob);
}
/* After image2_read of the working song: its GLOB block, if any. */
static void global_from_staged(unsigned from)
{
    for (unsigned i = from; i + 2U <= staged_count; ++i)
        if (staged[i] == GLOB_MAGIC && staged[i + 1U] >= 1 && staged[i + 1U] <= GLOB_N && i + 2U + (unsigned)staged[i + 1U] <= staged_count) {
            for (unsigned k = 0; k < (unsigned)staged[i + 1U]; ++k) glob_set(k, staged[i + 2U + k]);
            return;
        }
}
static void glob_step(unsigned i, int delta) { glob_set(i, glob_get(i) + (delta > 0 ? 1 : -1)); }
static void put_channel(char out[8], unsigned ch)
{
    if (ch > 15) { strcpy(out, "OFF"); return; }
    strcpy(out, "CH "); put_number(out + 3, (int)ch + 1);
}
static const char *port_name(unsigned port) { return port == FM1_MIDI_DIN ? "DIN" : port == FM1_MIDI_USB ? "USB" : "BT"; }
/* MIDI Thru: 0 off, else 1 + the input it copies (to every other output). */
static unsigned thru_value(void)
{
    unsigned ports = groove_midi_setting(0, 8), src = groove_midi_setting(0, 7);
    return ports ? 1U + src : 0U;
}
static void midi_setting_to(unsigned parameter, unsigned want)
{
    unsigned cur = groove_midi_setting(0, parameter);
    if (parameter == 8 && !(fm1_midi_output_ports() & 1U)) { want >>= 1; cur >>= 1; }   /* no DIN out: shifted */
    if (want != cur) groove_settings_midi(0, parameter, (int)want - (int)cur);
}
static void thru_step(int delta)
{
    unsigned in = fm1_midi_input_ports(), opts[4], n = 0, cur = thru_value(), at = 0;
    opts[n++] = 0;
    for (unsigned p = 0; p < 3; ++p) if (in & (1U << p)) opts[n++] = 1U + p;
    for (unsigned i = 0; i < n; ++i) if (opts[i] == cur) at = i;
    int v = (int)at + (delta > 0 ? 1 : -1);
    unsigned next = opts[v < 0 ? 0 : v >= (int)n ? n - 1U : (unsigned)v];
    if (next == cur) return;
    if (!next) { midi_setting_to(8, 0); return; }
    midi_setting_to(7, next - 1U);
    midi_setting_to(8, fm1_midi_output_ports() & ~(1U << (next - 1U)) & 7U);
}
/* ARP page: the bass arpeggiator (device setting, saved with the GLOBAL ones). */
static const char *const arp_rates[GKE_ARP_RATES] = {"1/4", "1/8", "1/8T", "1/16", "1/16T", "1/32"};
static const char *const arp_dirs[GKE_ARP_DIRS] = {"UP", "DOWN", "UP-DN", "RANDOM", "PLAYED"};
void gk_arp_view(struct gk_fx_view *v)
{
    static const char *const labels[4] = {"RATE", "DIRECTION", "OCTAVES", "GATE"};
    memset(v, 0, sizeof *v);
    for (unsigned k = 0; k < 4; ++k) v->label[k] = labels[k];
    strcpy(v->value[0], arp_rates[glob.arp_rate % GKE_ARP_RATES]);
    strcpy(v->value[1], arp_dirs[glob.arp_dir % GKE_ARP_DIRS]);
    put_number(v->value[2], (int)glob.arp_range + 1);
    if (glob.arp_gate >= 3) strcpy(v->value[3], "LEGATO");
    else { put_number(v->value[3], ((int)glob.arp_gate + 1) * 25); strcat(v->value[3], "%"); }
}
unsigned gk_arp_state(void) { return glob.arp_on | (unsigned)glob.arp_hold << 1 | gke_arp_count() << 2; }
/* knob 0-3: K1-K4; 4: HOLD; 5: on / off (delta > 0 on, < 0 off, ignored: toggle with 0x7fff). */
void gk_arp_knob(unsigned knob, int delta)
{
    if (!delta || knob > 5) return;
    static const uint8_t field[6] = {11, 12, 13, 14, 15, 10};
    unsigned f = field[knob];
    if (knob == 5 && delta == 0x7fff) glob_set(f, !glob.arp_on);
    else if (knob >= 4) glob_set(f, delta > 0);
    else glob_step(f, delta);
    global_publish(); mark_dirty(fm1_millis());
}
/* REC page: live recording into the slot that plays. What the keys play goes in at
 * the playhead, on the quantize grid; its settings are device settings (GLOBAL). */
static const char *const rec_quants[6] = {"OFF", "1/16", "1/16T", "1/8", "1/8T", "GRID"};
static const char *const rec_vels[3] = {"PLAYED", "100", "127"};
static const char *const rec_modes[3] = {"OVERDUB", "REPLACE", "LANE"};
static const char *const rec_clicks[5] = {"OFF", "REC", "ALWAYS", "REC+1BAR", "REC+2BAR"};
static struct {
    uint8_t on, lane, punched, pass, undo_ok, usc, usl;   /* undo: the slot before this pass */
    uint8_t bnote, btick, bunit;                         /* the bass note held (0 = none) */
    int last16;                                          /* the playhead last seen, 1/16 ticks */
    uint8_t fresh[GK_STEPS / 8];                         /* REPLACE: cells just played in, not wiped once */
} rec = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, -1, {0}};
static unsigned pat_len(const struct gk_pattern *p) { return (p->bars >= 1 && p->bars <= 4 ? p->bars : 1U) * GK_TICKS_BAR; }
static unsigned rec_unit(const struct gk_pattern *p)
{
    static const uint8_t u[6] = {1, 3, 2, 6, 4, 0};
    unsigned v = u[glob.rec_quant < 6 ? glob.rec_quant : 5];
    if (!v) v = p->grid == GK_GRID_16 ? 3U : p->grid == GK_GRID_8T ? 4U : 2U;
    return v;
}
/* The playhead on the grid: its tick (a tick that has a cell). */
static unsigned rec_snap(const struct gk_pattern *p, int pos16, unsigned u)
{
    unsigned len = pat_len(p), t = ((unsigned)pos16 + u * 8U) / (u * 16U) * u;
    if (u == 1 && gk_tick_cell(t % len) < 0) t = (unsigned)pos16 >= t * 16U ? t + 1U : t - 1U;
    return t % len;
}
static unsigned play_tick(const struct gk_pattern *p, unsigned t) { return p->grid == GK_GRID_ALLT && (t & 1U) ? t + 1U : t; }
static unsigned ahead(const struct gk_pattern *p, unsigned t, int pos16)
{
    unsigned L = pat_len(p) * 16U;
    return ((t * 16U + L - (unsigned)pos16) % L) < L / 2U && t * 16U != (unsigned)pos16;
}
static float click_db(void)
{
    if (!glob.click_lvl) return 0;
    float g = 1.0f;
    for (unsigned d = glob.click_lvl; d < 31U; ++d) g *= 0.891251f;
    return g;
}
/* The first change of each pass keeps the slot for HOME (undo). */
static struct gk_pattern *rec_touch(unsigned sc, unsigned sl)
{
    if (rec.pass || !rec.undo_ok || rec.usc != sc || rec.usl != sl) {
        undo = store[sc][sl]; rec.undo_ok = 1; rec.usc = (uint8_t)sc; rec.usl = (uint8_t)sl; rec.pass = 0;
    }
    return &store[sc][sl];
}
static void fresh_set(unsigned c) { rec.fresh[c >> 3] |= (uint8_t)(1U << (c & 7U)); }
static int rec_where(struct gke_transport *t, int *pos)
{
    gke_transport_read(t);
    *pos = gke_play_pos16();
    return rec.on && t->running && *pos >= 0 && t->scene < GK_SCENES && t->slot < GK_SLOTS;
}
static void rec_bass_end(int pos16)
{
    if (!rec.bnote) return;
    struct gke_transport t; gke_transport_read(&t);
    unsigned note = rec.bnote; rec.bnote = 0;
    if (rec.usc >= GK_SCENES || rec.usl >= GK_SLOTS) return;
    struct gk_pattern *p = &store[rec.usc][rec.usl];
    int c = gk_tick_cell(rec.btick);
    if (c < 0 || p->note[c] != note) return;
    unsigned len = pat_len(p), u = rec.bunit, n = u;
    if (pos16 >= 0) {
        unsigned L = len * 16U, d = ((unsigned)pos16 + L - rec.btick * 16U) % L;
        n = u > 1 ? (d + u * 8U) / (u * 16U) * u : (d + 8U) / 16U;
        if (n < u) n = u;
    }
    if (n > len) n = len;
    if (n > 255U) n = 255U;
    p->blen[c] = (uint8_t)n;
    /* One bass voice: notes under the new one go. */
    for (unsigned k = 1; k < n; ++k) {
        int e = gk_tick_cell((rec.btick + k) % len);
        if (e >= 0 && e != c && p->note[e]) { p->note[e] = p->bvel[e] = p->bflag[e] = p->blen[e] = 0; }
    }
    (void)edited(rec.usc, rec.usl);
}
int gk_rec_drum(unsigned lane, unsigned velocity)
{
    struct gke_transport t; int pos;
    if (lane >= GK_LANES || !rec_where(&t, &pos)) return 0;
    if (glob.rec_mode == 2 && rec.lane != lane) return 0;
    struct gk_pattern *p = &store[t.scene][t.slot];
    unsigned tk = rec_snap(p, pos, rec_unit(p));
    int c = gk_tick_cell(tk);
    if (c < 0) return 0;
    p = rec_touch(t.scene, t.slot);
    unsigned v = glob.rec_vel == 1 ? 100U : glob.rec_vel == 2 ? 127U : velocity > 127 ? 127U : velocity < 1 ? 1U : velocity;
    if (!p->drum[c] || v > (p->dvel[c] ? p->dvel[c] : 100U)) p->dvel[c] = (uint8_t)v;
    p->drum[c] |= (uint8_t)(1U << lane);
    if (ahead(p, tk, pos)) { fresh_set((unsigned)c); gke_rec_skip(play_tick(p, tk), 1U << lane); }
    rec.punched = 1;
    return edited(t.scene, t.slot);
}
int gk_rec_bass(unsigned note, unsigned velocity)
{
    struct gke_transport t; int pos;
    if (!velocity) { if (note == rec.bnote) { gke_transport_read(&t); rec_bass_end(gke_play_pos16()); } return 0; }
    if (!rec_where(&t, &pos) || note < 1 || note > 127) return 0;
    if (glob.rec_mode == 2 && rec.lane != GK_LANES) return 0;
    if (rec.bnote) rec_bass_end(pos);   /* legato: the last note ends here */
    struct gk_pattern *p = &store[t.scene][t.slot];
    unsigned u = rec_unit(p), tk = rec_snap(p, pos, u);
    int c = gk_tick_cell(tk);
    if (c < 0) return 0;
    p = rec_touch(t.scene, t.slot);
    unsigned v = glob.rec_vel == 1 ? 100U : glob.rec_vel == 2 ? 127U : velocity > 127 ? 127U : velocity;
    p->note[c] = (uint8_t)note; p->bvel[c] = (uint8_t)v; p->bflag[c] = 0; p->blen[c] = (uint8_t)u;
    if (ahead(p, tk, pos)) { fresh_set((unsigned)c); gke_rec_skip(play_tick(p, tk), 0x100U); }
    rec.bnote = (uint8_t)note; rec.btick = (uint8_t)tk; rec.bunit = (uint8_t)u; rec.punched = 1;
    return edited(t.scene, t.slot);
}
/* Every frame: REPLACE wipes the lane where the playhead passes; the metronome's level. */
void gk_rec_poll(void)
{
    struct gke_transport t; int pos;
    unsigned c = glob.rec_click, ok = rec_where(&t, &pos);
    gke_click(c == 2 || (rec.on && c != 0) ? click_db() : 0);
    if (!ok) { if (rec.bnote) rec_bass_end(-1); rec.last16 = -1; return; }
    if (rec.last16 >= 0 && pos + 8 < rec.last16) rec.pass = 1;   /* the loop came round */
    struct gk_pattern *p = &store[t.scene][t.slot];
    if (glob.rec_mode == 1 && rec.punched && rec.last16 >= 0 && pos != rec.last16) {
        unsigned len = pat_len(p), from = ((unsigned)rec.last16 + 15U) / 16U, to = (unsigned)pos / 16U, changed = 0;
        if (pos < rec.last16) to += len;
        for (unsigned k = from; k <= to && k < from + len; ++k) {
            int e = gk_tick_cell(k % len);
            if (e < 0) continue;
            unsigned bit = 1U << (e & 7);
            if (rec.fresh[e >> 3] & bit) { rec.fresh[e >> 3] &= (uint8_t)~bit; continue; }
            if (rec.lane < GK_LANES ? !(p->drum[e] >> rec.lane & 1U) : !p->note[e] || (rec.bnote && (unsigned)e == (unsigned)gk_tick_cell(rec.btick))) continue;
            p = rec_touch(t.scene, t.slot); changed = 1;
            if (rec.lane < GK_LANES) { p->drum[e] &= (uint8_t)~(1U << rec.lane); if (!p->drum[e]) p->dvel[e] = 0; }
            else p->note[e] = p->bvel[e] = p->bflag[e] = p->blen[e] = 0;
        }
        if (changed) (void)edited(t.scene, t.slot);
    }
    rec.last16 = pos;
}
void gk_rec_open(unsigned on)
{
    if (!on && rec.bnote) rec_bass_end(-1);
    rec.on = (uint8_t)!!on; rec.punched = rec.pass = rec.undo_ok = 0; rec.last16 = -1;
    memset(rec.fresh, 0, sizeof rec.fresh);
}
int gk_rec_play(void)
{
    struct gke_transport t; gke_transport_read(&t);
    if (t.running || gke_count_left()) { if (rec.bnote) rec_bass_end(-1); gke_stop(); return 0; }
    rec.punched = 0; rec.last16 = -1; memset(rec.fresh, 0, sizeof rec.fresh);
    unsigned beats = glob.rec_click == 3 ? 4U : glob.rec_click == 4 ? 8U : 0U;
    gke_count_in(t.scene, t.active_var, beats, click_db());
    return 0;
}
void gk_rec_lane(int delta)
{
    int l = (int)rec.lane + (delta > 0 ? 1 : -1);
    rec.lane = (uint8_t)(l < 0 ? 0 : l > GK_LANES ? GK_LANES : l);
}
unsigned gk_rec_selected(void) { return rec.lane; }
/* HOME: the slot as it was before this pass (1), or nothing to undo (0). */
unsigned gk_rec_undo(void)
{
    if (!rec.undo_ok || rec.usc >= GK_SCENES || rec.usl >= GK_SLOTS) return 0;
    rec.bnote = 0;
    store[rec.usc][rec.usl] = undo; rec.undo_ok = 0; rec.punched = 0;
    mark_dirty(fm1_millis());
    return 1;
}
unsigned gk_rec_can_undo(void) { return rec.undo_ok; }
/* SAVE: the selected lane (or the bass) of the slot that plays, cleared. */
void gk_rec_clear(void)
{
    struct gke_transport t; gke_transport_read(&t);
    unsigned sc = t.scene, sl = t.running ? t.slot : t.active_var;
    if (sc >= GK_SCENES || sl >= GK_SLOTS) return;
    rec.pass = 1; rec.bnote = 0;
    struct gk_pattern *p = rec_touch(sc, sl);
    for (unsigned c = 0; c < GK_STEPS; ++c) {
        if (rec.lane < GK_LANES) { p->drum[c] &= (uint8_t)~(1U << rec.lane); if (!p->drum[c]) p->dvel[c] = 0; }
        else p->note[c] = p->bvel[c] = p->bflag[c] = p->blen[c] = 0;
    }
    (void)edited(sc, sl);
}
void gk_rec_view(struct gk_fx_view *v)
{
    static const char *const labels[4] = {"QUANTIZE", "VELOCITY", "MODE", "CLICK"};
    memset(v, 0, sizeof *v);
    for (unsigned k = 0; k < 4; ++k) v->label[k] = labels[k];
    strcpy(v->value[0], rec_quants[glob.rec_quant % 6U]);
    strcpy(v->value[1], rec_vels[glob.rec_vel % 3U]);
    strcpy(v->value[2], rec_modes[glob.rec_mode % 3U]);
    strcpy(v->value[3], rec_clicks[glob.rec_click % 5U]);
}
/* The click level as text: OFF or -n dB. */
void gk_click_text(char out[8]) { if (!glob.click_lvl) strcpy(out, "OFF"); else put_db(out, (int)glob.click_lvl - 31); }
/* knob 0-3: K1-K4; 4: the click level (1 dB a detent). */
void gk_rec_knob(unsigned knob, int delta)
{
    if (!delta || knob > 4) return;
    if (knob == 4) glob_set(20, (int)glob.click_lvl + delta);
    else glob_step(16U + knob, delta);
    mark_dirty(fm1_millis());
}
/* CPU page: the audio interrupt's load, read every 300 ms (readable numbers). */
static unsigned cpu_now, cpu_peak, cpu_ok;
static uint32_t cpu_ms, cpu_over0;
static void cpu_reset(void)
{
    struct fm1_audio_stats st; fm1_audio_stats_read(&st);
    cpu_over0 = st.overruns; cpu_peak = 0;
}
unsigned gk_cpu_read(unsigned *now, unsigned *peak, unsigned *glitches)
{
    uint32_t t = fm1_millis();
    if (t - cpu_ms >= 300U || !cpu_ms) {
        unsigned avg = 0, max = 0;
        cpu_ok = fm1_audio_load(&avg, &max) != 0;
        if (cpu_ok) { cpu_now = avg; if (max > cpu_peak) cpu_peak = max; }
        cpu_ms = t ? t : 1U;
    }
    struct fm1_audio_stats st; fm1_audio_stats_read(&st);
    *now = cpu_now; *peak = cpu_peak; *glitches = st.overruns - cpu_over0;
    return cpu_ok;
}
static const char *const clock_src[4] = {"AUTO", "USB", "BT", "DIN"};
static unsigned ble_pick;   /* BLUETOOTH: the scanned device K4 shows */
const char *gk_global_view(unsigned page, struct gk_fx_view *v)
{
    static const char *const names[GK_GLO_PAGES] = {"MASTER", "MIDI IN", "MIDI OUT", "SYNC", "BLUETOOTH", "CPU"};
    static const char *const labels[GK_GLO_PAGES][4] = {
        {"MASTER", "SWING", "LIMITER", "CEILING"}, {"DRUM CH", "BASS CH", "DRUM MAP", "VELOCITY"},
        {"DRUM CH", "BASS CH", "NOTES OUT", "MIDI THRU"}, {"CLOCK", "CLOCK FROM", "CLOCK OUT", "START IN"},
        {"BLUETOOTH", "BT AUDIO", "BLE MIDI", "HOST DEVICE"}, {"LOAD", "PEAK", "GLITCHES", "RESET"}};
    memset(v, 0, sizeof *v);
    if (page >= GK_GLO_PAGES) return "";
    for (unsigned k = 0; k < 4; ++k) v->label[k] = labels[page][k];
    if (page == GK_GLO_MASTER) {
        put_pct(v->value[0], snd.master);
        put_number(v->value[1], (int)gk_swing()); strcat(v->value[1], "%");
        strcpy(v->value[2], glob.limiter ? "ON" : "OFF");
        put_db(v->value[3], glob.ceiling);
    } else if (page == GK_GLO_MIDI_IN) {
        put_channel(v->value[0], glob.in_drum); put_channel(v->value[1], glob.in_bass);
        strcpy(v->value[2], glob.map ? "C1-G1" : "GM");
        strcpy(v->value[3], glob.fixed ? "FIXED" : "ON");
    } else if (page == GK_GLO_MIDI_OUT) {
        static const char *const notes[4] = {"OFF", "DRUMS", "BASS", "BOTH"};
        put_channel(v->value[0], glob.out_drum); put_channel(v->value[1], glob.out_bass);
        strcpy(v->value[2], notes[glob.out_notes & 3U]);
        unsigned t = thru_value();
        strcpy(v->value[3], t ? port_name(t - 1U) : "OFF");
    } else if (page == GK_GLO_SYNC) {
        strcpy(v->value[0], groove_clock_mode() == GROOVE_CLOCK_MIDI ? "EXT" : "INT");
        strcpy(v->value[1], clock_src[groove_midi_setting(0, 6) & 3U]);
        strcpy(v->value[2], groove_midi_setting(0, 5) ? "ON" : "OFF");
        strcpy(v->value[3], glob.transport_in ? "ON" : "OFF");
    } else if (page == GK_GLO_CPU) {
        unsigned now, peak, glitches;
        if (gk_cpu_read(&now, &peak, &glitches)) {
            put_number(v->value[0], (int)(now + 5U) / 10); strcat(v->value[0], "%");
            put_number(v->value[1], (int)(peak + 5U) / 10); strcat(v->value[1], "%");
        } else { strcpy(v->value[0], "--"); strcpy(v->value[1], "--"); }
        put_number(v->value[2], (int)(glitches > 99999U ? 99999U : glitches));
        strcpy(v->value[3], "TURN");
    } else {
        unsigned flags = groove_settings_radio_flags(), host = groove_settings_role_value() == FM1_BLE_CENTRAL;
        strcpy(v->value[0], flags & GROOVE_RADIO_ON ? "ON" : "OFF");
        strcpy(v->value[1], flags & GROOVE_RADIO_AUDIO ? "ON" : "OFF");
        strcpy(v->value[2], host ? "HOST" : "DEVICE");
        struct fm1_ble_status st; fm1_ble_get_status(&st);
        unsigned count = st.count > FM1_BLE_MAX_DEVICES ? FM1_BLE_MAX_DEVICES : st.count;
        if (!host) strcpy(v->value[3], "-");
        else if (!count) strcpy(v->value[3], "NONE");
        else { if (ble_pick >= count) ble_pick = count - 1U; put_number(v->value[3], (int)ble_pick + 1); strcat(v->value[3], "/"); put_number(v->value[3] + strlen(v->value[3]), (int)count); }
    }
    return names[page];
}
void gk_global_knob(unsigned page, unsigned knob, int delta)
{
    if (!delta || page >= GK_GLO_PAGES || knob > 3) return;
    static const int8_t map[GK_GLO_PAGES][4] = {{-1, -1, 8, 9}, {0, 1, 2, 3}, {4, 5, 6, -1}, {-1, -1, -1, 7}, {-1, -1, -1, -1}, {-1, -1, -1, -1}};
    int f = map[page][knob];
    if (page == GK_GLO_MASTER && knob == 0) {
        float m = snd.master + (float)delta * 0.01f;
        snd.master = m < 0 ? 0 : m > 1 ? 1 : m;
        sound_publish(); mark_dirty(fm1_millis()); return;
    }
    if (page == GK_GLO_MASTER && knob == 1) { gk_swing_edit(delta); return; }
    if (page == GK_GLO_MIDI_OUT && knob == 3) { thru_step(delta); return; }
    if (page == GK_GLO_CPU) { if (knob == 3) cpu_reset(); return; }
    if (page == GK_GLO_SYNC) {
        if (knob == 0) groove_settings_clock(delta > 0 ? GROOVE_CLOCK_MIDI : GROOVE_CLOCK_INTERNAL);
        else if (knob == 1) groove_settings_midi(0, 6, delta > 0 ? 1 : -1);   /* also sets the clock to EXT */
        else if (knob == 2) groove_settings_midi(0, 5, delta > 0 ? 1 : -1);
        if (knob < 3) { global_publish(); return; }
    }
    if (page == GK_GLO_BT) {
        unsigned flags = groove_settings_radio_flags(), role = groove_settings_role_value();
        if (knob == 0) flags = delta > 0 ? flags | GROOVE_RADIO_ON : flags & ~(unsigned)GROOVE_RADIO_ON;
        else if (knob == 1) flags = delta > 0 ? flags | GROOVE_RADIO_AUDIO : flags & ~(unsigned)GROOVE_RADIO_AUDIO;
        else if (knob == 2) role = delta > 0 ? FM1_BLE_CENTRAL : FM1_BLE_PERIPHERAL;
        else { int v = (int)ble_pick + (delta > 0 ? 1 : -1); ble_pick = v < 0 ? 0U : (unsigned)v; return; }
        (void)groove_settings_radio(flags, role);
        return;
    }
    if (f < 0) return;
    if (f == 9) glob_set(9, glob.ceiling + delta);   /* CEILING: 1 dB a detent */
    else glob_step((unsigned)f, delta);
    global_publish(); mark_dirty(fm1_millis());
}
void gk_global_status(unsigned page, char out[40])
{
    out[0] = 0;
    if (page == GK_GLO_SYNC) {
        unsigned t10 = gke_ext_tempo10();
        if (groove_clock_mode() != GROOVE_CLOCK_MIDI) { strcpy(out, "INTERNAL "); put_number(out + strlen(out), (int)gk_tempo()); strcat(out, " BPM"); }
        else if (!t10) strcpy(out, "WAITING FOR MIDI CLOCK");
        else { strcpy(out, "FOLLOWING "); put_tenths(out + strlen(out), (int)t10, " BPM"); }
    } else if (page == GK_GLO_BT) {
        static const char *const states[] = {"OFF", "IDLE", "ADVERTISING", "SCANNING", "CONNECTING", "DISCOVERING", "CONNECTED", "READY", "DISCONNECTING"};
        struct fm1_bluetooth_status bt; fm1_bluetooth_get_status(&bt);
        struct fm1_ble_status st; fm1_ble_get_status(&st);
        if (!(groove_settings_radio_flags() & GROOVE_RADIO_ON)) { strcpy(out, "BLUETOOTH OFF"); return; }
        if (!bt.ready) { strcpy(out, "RADIO STARTING"); return; }
        strcpy(out, "MIDI "); strcat(out, st.pending ? "APPLYING" : st.state <= FM1_BLE_DISCONNECTING ? states[st.state] : "?");
        if (bt.audio_connected) strcat(out, bt.audio_playing ? "  AUDIO PLAYING" : "  AUDIO ON");
    } else if (page == GK_GLO_CPU) {
        unsigned now, peak, glitches;
        strcpy(out, gk_cpu_read(&now, &peak, &glitches) ? "AUDIO ENGINE: SHARE OF EACH BLOCK" : "MEASURED ON THE FM-1 ONLY");
    } else if (page == GK_GLO_MIDI_IN) {
        strcpy(out, glob.map ? "LANES 1-8 ON C1..G1" : "GM: 36 BD 38 SD 42 CH 46 OH");
    } else if (page == GK_GLO_MIDI_OUT) {
        strcpy(out, "PORTS:");
        unsigned ports = groove_midi_setting(0, 2);
        for (unsigned p = 0; p < 3; ++p) if (ports & (1U << p)) { strcat(out, " "); strcat(out, port_name(p)); }
    }
}
void gk_global_save(unsigned page)
{
    if (page != GK_GLO_BT || groove_settings_role_value() != FM1_BLE_CENTRAL) return;
    struct fm1_ble_status st; fm1_ble_get_status(&st);
    unsigned count = st.count > FM1_BLE_MAX_DEVICES ? FM1_BLE_MAX_DEVICES : st.count;
    if (st.state == FM1_BLE_CONNECTED || st.state == FM1_BLE_READY) (void)fm1_ble_disconnect();
    else if (count && st.state == FM1_BLE_IDLE) (void)fm1_ble_connect(ble_pick < count ? ble_pick : 0U);
    else if (st.state == FM1_BLE_IDLE || st.state == FM1_BLE_ADVERTISING) { ble_pick = 0; (void)fm1_ble_scan(); }
}
const char *gk_ble_device_name(void)
{
    static struct fm1_ble_device d;
    struct fm1_ble_status st; fm1_ble_get_status(&st);
    if (groove_settings_role_value() != FM1_BLE_CENTRAL || !st.count || fm1_ble_get_device(ble_pick, &d)) return "";
    d.name[sizeof d.name - 1U] = 0;
    return d.name;
}
unsigned gk_tempo_display(unsigned *external)
{
    unsigned t10 = gke_ext_tempo10();
    if (external) *external = t10 != 0;
    return t10 ? (t10 + 5U) / 10U : gk_tempo();
}
/* --------------------------------------------------------- song slots */
static uint32_t slot_at(unsigned n) { return GROOVE_GK_SONGS_OFFSET + n * GK_BANK_BYTES; }
static void slots_scan(void)
{
    slot_used = 0;
    if (storage_free() || scratch_take()) return;
    for (unsigned i = 0; i < GK_SONGS; ++i) {
        static struct gk_extras x;
        memset(song_names[i], 0, GK_NAME);
        if (image_read(slot_at(i), NULL, &x)) continue;
        slot_used |= (uint8_t)(1U << i);
        memcpy(song_names[i], x.nm.name, GK_NAME);
        if (!song_names[i][0]) { memcpy(song_names[i], "SONG 1", 7); song_names[i][5] = (char)('1' + i); }
    }
    scratch_give();
}
const char *gk_song_name(void)
{
    static char out[GK_NAME + 1];   /* a 16-letter name has no 0 of its own */
    memcpy(out, song_name, GK_NAME); out[GK_NAME] = 0;
    return out;
}
void gk_song_set_name(const char *name)
{
    char n[GK_NAME];
    memset(n, 0, sizeof n);
    for (unsigned i = 0; i < GK_NAME && name[i]; ++i) n[i] = name[i];
    for (int i = GK_NAME - 1; i >= 0 && (n[i] == ' ' || !n[i]); --i) n[i] = 0;   /* no trailing spaces */
    if (!memcmp(n, song_name, sizeof n)) return;
    memcpy(song_name, n, sizeof n);
    mark_dirty(fm1_millis());
}
const char *gk_song_slot_name(unsigned n) { return n < GK_SONGS && (slot_used >> n & 1U) ? song_names[n] : NULL; }
unsigned gk_song_slot(void) { return song_slot; }
static void kit_bind(void);
int gk_song_save(unsigned n)
{
    if (n >= GK_SONGS) return -2;
    if (playing()) return 1;          /* Flash writes wait for a stop, as for the working song */
    int r = storage_free();
    if (r) return r;
    if (!song_name[0]) { memcpy(song_name, "SONG 1", 7); song_name[5] = (char)('1' + n); }
    unsigned before = song_slot; song_slot = (uint8_t)n;
    static struct gk_extras x; current_extras(&x);
    r = image_write(slot_at(n), 0, &x);
    slots_scan();
    if (r) { song_slot = (uint8_t)before; return r; }
    mark_dirty(fm1_millis());        /* the working song keeps the name */
    return 0;
}
static int song_load(unsigned n);
int gk_song_load(unsigned n)
{
    if (n >= GK_SONGS) return -2;
    if (playing()) return 1;
    if (scratch_take()) return -1;
    int r = song_load(n);
    scratch_give();
    return r;
}
static int song_load(unsigned n)
{
    static struct gk_extras x;
    unsigned extra = sizeof x;
    if (slot_used >> n & 1U) {
        if (image_read(slot_at(n), NULL, &x)) { slots_scan(); return -1; }
        extra = last_extra;
    } else {
        /* Empty slot: a new, empty song that keeps the current sounds and FX. */
        extras_defaults(&x); stage_current(); extra = GK_EXTRA_V2;
        for (unsigned sc = 0; sc < GK_SCENES; ++sc)
            for (unsigned sl = 0; sl < GK_SLOTS; ++sl) pattern_clear(&scratch[sc][sl]);
    }
    unsigned keep[2] = {user_on[0], user_on[1]};
    image_apply(&x, extra);
    if (slot_used >> n & 1U) { if (extra == GK_EXTRA_V2) user_from_staged(gke_fields(&snd, fields_none, NULL)); }
    else { user_on[0] = (uint8_t)keep[0]; user_on[1] = (uint8_t)keep[1]; }   /* a new song keeps the sounds */
    gke_queue(3, 0); gke_set_active_var(GK_V1);
    kit_bind(); sound_publish();
    song_slot = (uint8_t)n;
    mark_dirty(fm1_millis());
    return 0;
}

/* ------------------------------------------------------------- User presets
 * One Flash sector below the song slots: 8 bass sounds and 8 drum kits. Each holds the
 * factory preset or kit it was made from and its own settings (the bass synth and
 * envelope; the 8 lanes), each setting in 16 bits of its range. Choosing one copies it
 * into the song, so a song keeps its sound when the preset changes later. */
enum { UB_FIELDS = 40, UK_FIELDS = 136, GK_UMAGIC = 0x50554b47 /* "GKUP" */ };
struct user_bass { uint8_t used, base; char name[GK_NAME + 1]; uint16_t v[UB_FIELDS]; };
struct user_kit { uint8_t used, base; char name[GK_NAME + 1]; uint16_t v[UK_FIELDS]; };
struct user_bank { struct gk_record r; struct user_bass bass[GK_USER]; struct user_kit kit[GK_USER]; };
_Static_assert(sizeof(struct user_bank) <= 4096, "the user presets fit one Flash sector");
static struct user_bank ubank;
static uint8_t user_loaded;
static void user_load(void)
{
    user_loaded = 1;
    uint32_t body = sizeof ubank - sizeof ubank.r;
    if (fm1_flash_size() < GROOVE_FLASH_BYTES ||
        fm1_flash_read(GROOVE_GK_PRESETS_OFFSET, &ubank, sizeof ubank) || ubank.r.magic != GK_UMAGIC ||
        ubank.r.bytes != body || groove_crc32(~0U, (const uint8_t *)&ubank + sizeof ubank.r, body) != ubank.r.crc)
        memset(&ubank, 0, sizeof ubank);
    for (unsigned i = 0; i < GK_USER; ++i) { ubank.bass[i].name[GK_NAME] = 0; ubank.kit[i].name[GK_NAME] = 0; }
}
/* The settings a user preset holds: the bass synth, its envelope and gate; or the 8 lanes. */
static unsigned user_field(unsigned which, const void *p)
{
    const uint8_t *a = (const uint8_t *)p;
    if (which) return a >= (const uint8_t *)&snd.lane[0] && a < (const uint8_t *)&snd.lane[GK_LANES];
    return (a >= (const uint8_t *)&snd.synth && a < (const uint8_t *)(&snd.synth + 1)) ||
           (a >= (const uint8_t *)&snd.benv && a < (const uint8_t *)(&snd.benv + 1)) || a == (const uint8_t *)&snd.gate;
}
struct user_io { unsigned which, n, max, save; uint16_t *v; };
static void user_fields(void *c, const struct gke_field *f)
{
    struct user_io *io = c;
    if (!user_field(io->which, f->p) || io->n >= io->max) return;
    float lo = f->lo * (float)f->scale, hi = f->hi * (float)f->scale, span = hi - lo;
    if (io->save) {
        float q = span > 0 ? ((float)gke_field_get(f) - lo) / span * 65535.0f + 0.5f : 0;
        io->v[io->n] = (uint16_t)(q < 0 ? 0 : q > 65535 ? 65535 : q);
    } else {
        float x = lo + (float)io->v[io->n] / 65535.0f * span;
        gke_field_set(f, (int32_t)(x + (x >= 0 ? 0.5f : -0.5f)));
    }
    ++io->n;
}
const char *gk_user_name(unsigned which, unsigned n)
{
    if (!user_loaded) user_load();
    if (n >= GK_USER) return NULL;
    return which ? (ubank.kit[n].used ? ubank.kit[n].name : NULL) : (ubank.bass[n].used ? ubank.bass[n].name : NULL);
}
unsigned gk_user_on(unsigned which)
{
    which = which ? 1U : 0U;
    unsigned n = user_on[which];
    if (!n || n > GK_USER || !gk_user_name(which, n - 1U)) return 0;
    unsigned base = which ? ubank.kit[n - 1U].base : ubank.bass[n - 1U].base;
    return base == (which ? snd.kit : snd.bass_preset) ? n : 0U;   /* still the song's sound */
}
unsigned gk_sound_row(unsigned which)
{
    unsigned u = gk_user_on(which);
    return u ? gk_sound_count(which) + u - 1U : which ? snd.kit : snd.bass_preset;
}
static int user_apply(unsigned which, unsigned n)
{
    if (!gk_user_name(which, n)) return -1;
    if (which) {
        const struct user_kit *u = &ubank.kit[n];
        if (u->base < gke_kits_count()) gke_kit_load(&snd, u->base);
        struct user_io io = {1, 0, UK_FIELDS, 0, (uint16_t *)u->v};
        (void)gke_fields(&snd, user_fields, &io);
        kit_bind();
    } else {
        const struct user_bass *u = &ubank.bass[n];
        if (u->base < gke_bass_presets_count()) gke_bass_load(&snd, u->base);
        struct user_io io = {0, 0, UB_FIELDS, 0, (uint16_t *)u->v};
        (void)gke_fields(&snd, user_fields, &io);
    }
    user_on[which ? 1 : 0] = (uint8_t)(n + 1U);
    uint32_t now = fm1_millis();
    sound_ms = now; sound_publish(); mark_dirty(now);
    return 0;
}
int gk_user_save(unsigned which, unsigned n, const char *name)
{
    if (n >= GK_USER) return -2;
    if (playing()) return 1;          /* Flash writes wait for a stop, as for songs */
    if (fm1_flash_size() < GROOVE_FLASH_BYTES) return FM1_FLASH_UNAVAILABLE;
    if (GROOVE_SAMPLE_OFFSET + groove_samples_size() > GROOVE_GK_PRESETS_OFFSET) return -10;   /* an older, larger bank */
    if (!user_loaded) user_load();
    char *nm; uint8_t *used, *base; struct user_io io = {which ? 1U : 0U, 0, 0, 1, NULL};
    if (which) { struct user_kit *u = &ubank.kit[n]; nm = u->name; used = &u->used; base = &u->base; io.v = u->v; io.max = UK_FIELDS; *base = snd.kit; }
    else { struct user_bass *u = &ubank.bass[n]; nm = u->name; used = &u->used; base = &u->base; io.v = u->v; io.max = UB_FIELDS; *base = snd.bass_preset; }
    (void)gke_fields(&snd, user_fields, &io);
    memset(nm, 0, GK_NAME + 1U);
    for (unsigned i = 0; i < GK_NAME && name && name[i]; ++i) nm[i] = name[i] >= 'a' && name[i] <= 'z' ? (char)(name[i] - 32) : name[i];
    for (int i = GK_NAME - 1; i >= 0 && (nm[i] == ' ' || !nm[i]); --i) nm[i] = 0;
    if (!nm[0]) { strcpy(nm, "USER 1"); nm[5] = (char)('1' + n); }
    *used = 1;
    ubank.r.magic = GK_UMAGIC; ubank.r.sequence++; ubank.r.bytes = sizeof ubank - sizeof ubank.r;
    ubank.r.crc = groove_crc32(~0U, (const uint8_t *)&ubank + sizeof ubank.r, ubank.r.bytes);
    int r = fm1_flash_erase(GROOVE_GK_PRESETS_OFFSET);
    for (uint32_t at = 0; !r && at < sizeof ubank; at += 256U)
        r = fm1_flash_write(GROOVE_GK_PRESETS_OFFSET + at, (const uint8_t *)&ubank + at, sizeof ubank - at < 256U ? sizeof ubank - at : 256U);
    if (r) { user_loaded = 0; return r < 0 ? r : -1; }   /* read back what Flash holds next time */
    user_on[which ? 1 : 0] = (uint8_t)(n + 1U);
    mark_dirty(fm1_millis());          /* the song remembers it */
    return 0;
}
/* After a song's fields are staged: its RVB block, or (an older song) its reverb type's character. */
static void reverb_from_staged(unsigned from)
{
    struct gke_fx *f = &snd.fx[GKE_FX_REVERB];
    gke_reverb_character(f);
    for (unsigned i = from; i + 5U <= staged_count; ++i)
        if (staged[i] == (int32_t)RVB_MAGIC && staged[i + 1U] == 3) {
            float v[3];
            for (unsigned k = 0; k < 3; ++k) v[k] = (float)staged[i + 2U + k] / 1000.0f;
            f->mod = v[0] < 0 ? 0 : v[0] > 1 ? 1 : v[0];
            f->diff = v[1] < 0 ? 0 : v[1] > 1 ? 1 : v[1];
            f->bass = v[2] < 0.5f ? 0.5f : v[2] > 2 ? 2 : v[2];
            return;
        }
}
/* After a song's fields are staged: its USR block, if any (else none in use). */
static void user_from_staged(unsigned from)
{
    reverb_from_staged(from);
    mod_from_staged(from);
    user_on[0] = user_on[1] = 0;
    for (unsigned i = from; i + 4U <= staged_count; ++i)
        if (staged[i] == (int32_t)USR_MAGIC && staged[i + 1U] == 2) {
            for (unsigned k = 0; k < 2; ++k) {
                int32_t v = staged[i + 2U + k];
                user_on[k] = (uint8_t)(v >= 1 && v <= GK_USER ? v : 0);
            }
            return;
        }
}

/* ------------------------------------------------------------- SysEx */
static struct { uint8_t bytes[1024]; uint8_t source; GK_WORD length; } incoming;
static uint8_t part_buffer[2700];
static unsigned part_length, part_next, part_scene, part_slot;
static void barrier(void)
{
#ifndef FM1_HOST_TEST
    __asm__ volatile("csync" ::: "memory");
#endif
}
int gk_sysex_receive(const uint8_t *m, size_t n)
{
    if (!m || n < 8 || m[0] != 0xf0 || m[1] != 0x7d || m[2] != 0x44 || m[3] != 0x41) return 0;   /* 8: a command with no body (09, 0A) */
    if (n > sizeof incoming.bytes || incoming.length) return 1; /* ours, but busy: dropped */
    incoming.source = (uint8_t)fm1_midi_input_source();
    memcpy(incoming.bytes, m, n);
    barrier();
    incoming.length = (unsigned)n;
    fm1_control_request();
    return 1;
}
static void reply(const uint8_t *body, unsigned n)
{
    uint8_t m[128];
    if (n + 7 > sizeof m) return;
    unsigned sum = 0;
    m[0] = 0xf0; m[1] = 0x7d; m[2] = 0x44; m[3] = 0x41; m[4] = 1;
    for (unsigned i = 0; i < n; ++i) { m[5 + i] = body[i] & 127U; sum += body[i] & 127U; }
    m[5 + n] = (uint8_t)(sum & 127U); m[6 + n] = 0xf7;
    if (fm1_midi_send_port(incoming.source, m, n + 7) == -1) (void)fm1_midi_send(m, n + 7);
}
static uint8_t last_ack = 255;   /* the workbench's MIDI file import reads it */
static void ack(unsigned sc, unsigned sl, unsigned status)
{
    last_ack = (uint8_t)status;
    const uint8_t body[4] = {3, (uint8_t)sc, (uint8_t)sl, (uint8_t)status};
    reply(body, 4);
}
/* Decode a v1 dump body (after the command byte). 0 ok, 2 bad data,
 * 4 no room (the song would not fit its Flash image; the slot is kept). */
static int decode(const uint8_t *b, unsigned n)
{
    if (n < 8) return 2;
    unsigned sc = b[0], sl = b[1], grid = b[2], bars = b[3];
    if (sc >= GK_SCENES || sl >= GK_SLOTS || grid > 2 || bars < 1 || bars > 4) return 2;
    unsigned spb = gk_grid_steps(grid), len = bars * spb, k = 4;
    unsigned hits = (unsigned)b[k] << 7 | b[k + 1]; k += 2;
    if (k + hits * 5U + 2U > n) return 2;
    static struct gk_pattern p;
    pattern_clear(&p); p.bars = (uint8_t)bars; p.grid = (uint8_t)grid;
    /* Every grid lands on cells exactly. */
    for (unsigned h = 0; h < hits; ++h, k += 5) {
        unsigned lane = b[k], step = b[k + 1];
        uint32_t v = (uint32_t)b[k + 2] << 14 | (uint32_t)b[k + 3] << 7 | b[k + 4];
        if (lane >= GK_LANES || step >= len || !(v & 1U)) continue;
        int at = gk_tick_cell(gk_step_tick(grid, step));
        if (at < 0) continue;
        unsigned vel = (v >> 12) & 127U, accent = (v >> 1) & 1U;
        if (!vel) vel = accent ? 127U : 92U;
        if (accent) vel = 127U;
        p.drum[at] |= (uint8_t)(1U << lane);
        if (vel > p.dvel[at]) p.dvel[at] = (uint8_t)vel;
    }
    unsigned notes = (unsigned)b[k] << 7 | b[k + 1]; k += 2;
    /* An optional last byte: 1 only the drums, 2 only the bass are new; the slot keeps its other part. */
    unsigned body = k + notes * 5U, only = body + 1U == n ? b[n - 1] : 0U;
    if (only > 2 || (n != body && n != body + 1U)) return 2;
    for (unsigned h = 0; h < notes; ++h, k += 5) {
        unsigned step = b[k], note = b[k + 1], flags = b[k + 2], length = b[k + 3], vel = b[k + 4];
        if (step >= len || !note) continue;
        int at = gk_tick_cell(gk_step_tick(grid, step));
        if (at < 0 || p.note[at]) continue;
        p.note[at] = (uint8_t)note;
        p.bvel[at] = (uint8_t)vel;
        p.bflag[at] = (uint8_t)(flags & 3U);
        p.blen[at] = (uint8_t)clamp_len((int)((length < 1 ? 1 : length) * GK_TICKS_BAR / spb));
    }
    if (only) {   /* the kept part repeats to fill the new length, or is cut, as a part paste */
        const struct gk_pattern *o = &store[sc][sl];
        unsigned cells = cells_of(&p), from = cells_of(o), end = bars_of(&p) * GK_TICKS_BAR;
        for (unsigned i = 0; i < cells; ++i) {
            unsigned j = i % from;
            if (only == 2) { p.drum[i] = o->drum[j]; p.dvel[i] = o->dvel[j]; }
            else {
                p.note[i] = o->note[j]; p.bvel[i] = o->bvel[j]; p.bflag[i] = o->bflag[j]; p.blen[i] = o->blen[j];
                if (p.note[i] && gk_cell_tick(i) + p.blen[i] > end) p.blen[i] = (uint8_t)(end - gk_cell_tick(i));
            }
        }
    }
    undo = store[sc][sl];
    store[sc][sl] = p;
    if (!song_fits()) { store[sc][sl] = undo; full_ms = fm1_millis(); if (!full_ms) full_ms = 1; return 4; }
    rx_scene = (uint8_t)sc; rx_slot = (uint8_t)sl; rx_ms = fm1_millis();
    dirty = 1; dirty_ms = rx_ms;
    return 0;
}
/* The wire grid for a slot: the first of its own grid, 1/16, 1/16T, 1/8T
 * that holds every note where it plays; if none does (straight and triplet
 * notes mixed), its own grid, notes moved to the nearest step there. */
static unsigned wire_grid(const struct gk_pattern *p)
{
    unsigned own = p->grid == GK_GRID_ALLT ? GK_GRID_16T : p->grid < 3 ? p->grid : 0U;
    const uint8_t order[4] = {(uint8_t)own, GK_GRID_16, GK_GRID_16T, GK_GRID_8T};
    for (unsigned k = 0; k < 4; ++k) {
        unsigned u = GK_TICKS_BAR / gk_grid_steps(order[k]), ok = 1;
        for (unsigned c = 0; c < cells_of(p) && ok; ++c)
            if ((p->drum[c] || p->note[c]) && gk_play_tick(p, c) % u) ok = 0;
        if (ok) return order[k];
    }
    return own;
}
/* Encode a slot as a v1 dump body (without the command byte). */
static unsigned encode(unsigned sc, unsigned sl, uint8_t *out, unsigned capacity)
{
    const struct gk_pattern *p = &store[sc][sl];
    unsigned grid = wire_grid(p), spb = gk_grid_steps(grid), u = GK_TICKS_BAR / spb, len = bars_of(p) * spb;
    unsigned cells = cells_of(p), k = 0, hits = 0, notes = 0;
#define GK_AT(c) ((gk_play_tick(p, c) + u / 2U) / u >= len ? len - 1U : (gk_play_tick(p, c) + u / 2U) / u)
    for (unsigned c = 0; c < cells; ++c) {
        for (unsigned l = 0; l < GK_LANES; ++l) hits += (p->drum[c] >> l) & 1U;
        notes += p->note[c] != 0;
    }
    if (6U + hits * 5U + 2U + notes * 5U > capacity) return 0;
    out[k++] = (uint8_t)sc; out[k++] = (uint8_t)sl;
    out[k++] = (uint8_t)grid; out[k++] = p->bars;
    unsigned kh = k; k += 2; hits = 0;
    for (unsigned c = 0; c < cells; ++c)
        for (unsigned l = 0; l < GK_LANES; ++l)
            if ((p->drum[c] >> l) & 1U) {
                uint32_t v = 1U | (uint32_t)(p->dvel[c] & 127U) << 12;
                out[k++] = (uint8_t)l; out[k++] = (uint8_t)GK_AT(c);
                out[k++] = (uint8_t)(v >> 14 & 127U); out[k++] = (uint8_t)(v >> 7 & 127U); out[k++] = (uint8_t)(v & 127U);
                ++hits;
            }
    out[kh] = (uint8_t)(hits >> 7); out[kh + 1] = (uint8_t)(hits & 127U);
    /* One bass note per step: a later note on a step already used is left out. */
    static uint8_t used[GK_VIEW_STEPS];
    memset(used, 0, sizeof used);
    unsigned kn = k; k += 2; notes = 0;
    for (unsigned c = 0; c < cells; ++c)
        if (p->note[c] && !used[GK_AT(c)]) {
            unsigned at = GK_AT(c), n = (p->blen[c] + u / 2U) / u;
            used[at] = 1;
            out[k++] = (uint8_t)at; out[k++] = p->note[c]; out[k++] = p->bflag[c] & 3U;
            out[k++] = (uint8_t)(n < 1 ? 1 : n > 127 ? 127 : n); out[k++] = p->bvel[c] & 127U;
            ++notes;
        }
    out[kn] = (uint8_t)(notes >> 7); out[kn + 1] = (uint8_t)(notes & 127U);
#undef GK_AT
    return k;
}
static void send_slot(unsigned sc, unsigned sl)
{
    static uint8_t body[2700];
    unsigned n = encode(sc, sl, body, sizeof body);
    if (!n) return;
    /* Replies must fit the 128-byte output queue: always use parts. */
    enum { CHUNK = 100 };
    unsigned total = (n + CHUNK - 1) / CHUNK;
    for (unsigned part = 0; part < total; ++part) {
        uint8_t msg[5 + CHUNK];
        unsigned size = n - part * CHUNK < CHUNK ? n - part * CHUNK : CHUNK;
        msg[0] = 4; msg[1] = (uint8_t)sc; msg[2] = (uint8_t)sl; msg[3] = (uint8_t)part; msg[4] = (uint8_t)total;
        memcpy(msg + 5, body + part * CHUNK, size);
        reply(msg, 5 + size);
    }
}
static void sysex_poll(void)
{
    unsigned n = incoming.length;
    if (!n) return;
    barrier();
    const uint8_t *m = incoming.bytes;
    if (m[4] != 1 || m[n - 1] != 0xf7) { incoming.length = 0; return; }
    const uint8_t *body = m + 5;
    unsigned count = n - 7, sum = 0;
    for (unsigned i = 0; i < count; ++i) sum += body[i];
    unsigned cmd = body[0];
    if ((sum & 127U) != m[n - 2]) {
        if ((cmd == 1 || cmd == 4) && count >= 3) ack(body[1], body[2], 1);
        incoming.length = 0; return;
    }
    if (cmd == 1) {
        int r = decode(body + 1, count - 1);
        ack(body[1], body[2], (unsigned)r);
    } else if (cmd == 5 && count >= 3) {
        /* Sound: 05 bass kit (127 = unchanged), then optional reverb, delay and
         * drive presets, drum/bass reverb+delay sends (0..15), chorus preset (0 OFF)
         * and chorus mix. ACK: 03 127 127 status. */
        unsigned bass = body[1], kit = body[2];
        unsigned bad = (bass != 127 && bass >= gke_bass_presets_count()) || (kit != 127 && kit_from_web(kit) == GK_NONE);
        for (unsigned f = 0; f < GK_FX_ENGINE && 3 + f < count; ++f)
            if (body[3 + f] != 127 && body[3 + f] >= fx_count(f)) bad = 1;
        if (!bad) {
            uint32_t now = fm1_millis();
            sound_choose(bass == 127 ? GK_NONE : bass, kit == 127 ? GK_NONE : kit_from_web(kit), now);
            for (unsigned f = 0; f < GK_FX_ENGINE && 3 + f < count; ++f)
                if (body[3 + f] != 127) fx_choose(f, body[3 + f], now);
            /* Sends: drums (the app sends its loudest lane send) and bass, reverb and delay. */
            for (unsigned i = 0; i < 4 && 6 + i < count; ++i) {
                unsigned v = body[6 + i], fx = i & 1U;
                if (v > 15) continue;
                if (i >= 2) snd.bsend[fx] = (float)v / 15.0f;
                else for (unsigned l = 0; l < GK_LANES; ++l)
                    if (snd.lane[l].send[fx] > 0 || v == 0) snd.lane[l].send[fx] = (float)v / 15.0f;
            }
            if (10 < count) {
                if (body[10] == 0) snd.fx[GKE_FX_CHORUS].on = 0;
                else if (body[10] - 1U < gke_fx_presets_count(GKE_FX_CHORUS)) gke_fx_load(&snd, GKE_FX_CHORUS, body[10] - 1U);
            }
            if (11 < count && body[11] <= 100 && snd.fx[GKE_FX_CHORUS].p[2] > 0.01f) {
                float b = (float)body[11] / 100.0f / snd.fx[GKE_FX_CHORUS].p[2];
                snd.bsend[GKE_FX_CHORUS] = b > 1 ? 1 : b;
            }
            sound_publish(); mark_dirty(now);
        }
        ack(127, 127, bad ? 2 : 0);
    } else if (cmd == 6) {
        /* Song name: 06 chars (printable ASCII, up to 15). ACK 03 127 124 0. */
        memset(song_name, 0, sizeof song_name);
        for (unsigned i = 1, k = 0; i < count && k < GK_NAME - 1; ++i)
            if (body[i] >= 32 && body[i] < 127) song_name[k++] = (char)(body[i] >= 'a' && body[i] <= 'z' ? body[i] - 32 : body[i]);
        mark_dirty(fm1_millis());
        ack(127, 124, 0);
    } else if (cmd == 7 && count >= 2) {
        /* Save the working song to a slot: 07 slot. ACK 03 127 126 status (0 saved, 2 bad, 3 playing, 4 Flash). */
        int r = body[1] < GK_SONGS ? gk_song_save(body[1]) : -2;
        ack(127, 126, r == 0 ? 0 : r == 1 ? 3 : r == -2 ? 2 : 4);
        song_ms = fm1_millis(); song_event = r ? 0 : 1;
    } else if (cmd == 8 && count >= 2) {
        /* Load a slot into the working song: 08 slot. ACK 03 127 125 status (0 loaded, 2 bad, 3 playing, 4 Flash). */
        int r = body[1] < GK_SONGS ? gk_song_load(body[1]) : -2;
        ack(127, 125, r == 0 ? 0 : r == 1 ? 3 : r == -2 ? 2 : 4);
        song_ms = fm1_millis(); song_event = r ? 0 : 2;
    } else if (cmd == 9) {
        /* Song list: 09 slot used name... for each slot, then 09 127 slot name for the working song. */
        for (unsigned i = 0; i <= GK_SONGS; ++i) {
            uint8_t m[3 + GK_NAME] = {9, (uint8_t)(i < GK_SONGS ? i : 127), 0};
            const char *name = i < GK_SONGS ? gk_song_slot_name(i) : song_name;
            m[2] = i < GK_SONGS ? (name != NULL) : (song_slot < GK_SONGS ? song_slot : 127);
            unsigned k = 3;
            for (const char *c = name ? name : ""; *c && k < sizeof m; ++c) m[k++] = (uint8_t)(*c & 127);
            reply(m, k);
        }
    } else if (cmd == 10) {
        /* Sound request: answered with the same message the app sends (cmd 05). */
        uint8_t m[12];
        float ds[2] = {0, 0};
        for (unsigned l = 0; l < GK_LANES; ++l) for (unsigned i = 0; i < 2; ++i) if (snd.lane[l].send[i] > ds[i]) ds[i] = snd.lane[l].send[i];
        m[0] = 5; m[1] = snd.bass_preset; m[2] = (uint8_t)kit_to_web(snd.kit);
        for (unsigned f = 0; f < GK_FX_ENGINE; ++f) { unsigned p = gk_fx_preset(f); m[3 + f] = p < 127 ? (uint8_t)p : 127; }
        for (unsigned i = 0; i < 2; ++i) { m[6 + i] = (uint8_t)(ds[i] * 15.0f + 0.5f); m[8 + i] = (uint8_t)(snd.bsend[i] * 15.0f + 0.5f); }
        unsigned cp = gk_fx_preset(GK_FX_CHORUS);
        m[10] = !snd.fx[GKE_FX_CHORUS].on ? 0 : cp < 126 ? (uint8_t)(cp + 1U) : 127;
        float mix = snd.fx[GKE_FX_CHORUS].p[2] * snd.bsend[GKE_FX_CHORUS] * 100.0f;
        m[11] = (uint8_t)(mix > 100 ? 100 : mix + 0.5f);
        reply(m, 12);
    } else if (cmd == 11 && count >= 6) {
        /* Full settings: 0B kit(web) bass(127 none) count(2 x 7 bits) then each
         * gke_fields value as 21-bit signed (3 x 7 bits, high first). Applied
         * and saved. ACK 03 127 123 status (0 ok, 2 bad). */
        unsigned fields = (unsigned)body[3] << 7 | body[4];
        unsigned bad = 5U + fields * 3U != count || kit_from_web(body[1]) == GK_NONE;
        if (!bad) {
            staged_kit = body[1]; staged_bass = body[2];
            staged_count = fields < GK_FIELDS_MAX ? fields : GK_FIELDS_MAX;
            for (unsigned i = 0; i < staged_count; ++i) {
                const uint8_t *q = body + 5 + i * 3;
                uint32_t u = (uint32_t)q[0] << 14 | (uint32_t)q[1] << 7 | q[2];
                staged[i] = (int32_t)(u & 0x100000U ? u | 0xffe00000U : u);
            }
            uint32_t now = fm1_millis();
            if (stage_apply()) kit_bind();
            sound_ms = now; sound_publish(); mark_dirty(now);
        }
        ack(127, 123, bad ? 2 : 0);
    } else if (cmd == 12) {
        /* Full-settings request: answered in parts 0D part total <bytes of a 0B body>. */
        static uint8_t full[5 + GK_FIELDS_MAX * 3];
        stage_current();
        unsigned k = 0;
        full[k++] = staged_kit; full[k++] = staged_bass;
        full[k++] = (uint8_t)(staged_count >> 7); full[k++] = (uint8_t)(staged_count & 127U);
        for (unsigned i = 0; i < staged_count; ++i) {
            uint32_t u = (uint32_t)staged[i] & 0x1fffffU;
            full[k++] = (uint8_t)(u >> 14); full[k++] = (uint8_t)(u >> 7 & 127U); full[k++] = (uint8_t)(u & 127U);
        }
        enum { CHUNK = 100 };
        unsigned total = (k + CHUNK - 1) / CHUNK;
        for (unsigned part = 0; part < total; ++part) {
            uint8_t msg[3 + CHUNK];
            unsigned size = k - part * CHUNK < CHUNK ? k - part * CHUNK : CHUNK;
            msg[0] = 13; msg[1] = (uint8_t)part; msg[2] = (uint8_t)total;
            memcpy(msg + 3, full + part * CHUNK, size);
            reply(msg, 3 + size);
        }
    } else if (cmd == 2 && count >= 3 && body[1] < GK_SCENES && body[2] < GK_SLOTS) {
        send_slot(body[1], body[2]);
    } else if (cmd == 4 && count >= 5) {
        /* Multi-part dump: 04 scene slot part total <bytes of a cmd-01 body>. */
        unsigned part = body[3], total = body[4], size = count - 5;
        if (part == 0) { part_length = 0; part_next = 0; part_scene = body[1]; part_slot = body[2]; }
        if (part != part_next || body[1] != part_scene || body[2] != part_slot ||
            part_length + size > sizeof part_buffer || !total) {
            part_next = 0; ack(body[1], body[2], 2);
        } else {
            memcpy(part_buffer + part_length, body + 5, size);
            part_length += size; ++part_next;
            if (part_next == total) {
                int r = decode(part_buffer, part_length);
                ack(body[1], body[2], (unsigned)r);
                part_next = 0;
            }
        }
    }
    barrier();
    incoming.length = 0;
}

/* --------------------------------------------------------------- API */
void gk_init(void)
{
    for (unsigned sc = 0; sc < GK_SCENES; ++sc)
        for (unsigned sl = 0; sl < GK_SLOTS; ++sl) pattern_clear(&store[sc][sl]);
    active = 0;
    gke_defaults(&snd);
    gke_init(store);
    dirty = 0; storage_bank = 1; saved_sequence = 0;
    incoming.length = 0; part_next = 0;
    slots_scan();
    storage_load();
    kit_bind();
    sound_publish();
    global_publish();
}
/* GK is the instrument: nothing to take over any more. */
void gk_enter(void) { active = 1; }
void gk_poll(uint32_t now)
{
    sysex_poll();
    /* A new sample bank arrived (or was erased): bind the kit's samples again. */
    static unsigned bank_seen = ~0U;
    unsigned bank = groove_samples_status() == 2 ? groove_samples_size() ^ groove_samples_groups() << 24 : 0U;
    if (bank != bank_seen) { bank_seen = bank; kit_bind(); }
    if (!playing() && dirty && now - dirty_ms >= 1500U) storage_save();
    if ((groove_clock_mode() == GROOVE_CLOCK_MIDI) != glob_follow_seen) global_publish();   /* the clock setting changed elsewhere */
}
int gk_play_toggle(void)
{
    struct gke_transport t; gke_transport_read(&t);
    if (t.running) gke_stop(); else gke_start(t.scene, t.active_var);
    return 0;
}
int gk_play_slot(unsigned scene, unsigned slot)
{
    struct gke_transport t; gke_transport_read(&t);
    if (t.running) gke_stop();
    else if (scene < GK_SCENES && slot < GK_SLOTS) gke_start(scene, slot);
    return 0;
}
void gk_queue_slot(unsigned scene, unsigned slot)
{
    struct gke_transport t; gke_transport_read(&t);
    if (!t.running || scene >= GK_SCENES || slot >= GK_SLOTS) return;
    /* Only the latest choice stands: clear the other queues first. */
    gke_queue(0, GK_NONE); gke_queue(1, GK_NONE); gke_queue(2, GK_NONE);
    gke_queue(3, scene == t.scene ? GK_NONE : scene);
    if (slot == t.slot && scene == t.scene) return;   /* it is playing */
    if (is_var(slot)) gke_queue(0, slot);
    else if (is_outro(slot)) gke_queue(2, slot);
    else gke_queue(1, slot);   /* an intro or a fill plays once */
}
int gk_pad(unsigned pad)
{
    if (pad >= 16) return 0;
    struct gke_transport t; gke_transport_read(&t);
    if (pad == GK_PAD_MUTE_BASS) { gke_mute(1, !t.mute_b); return 0; }
    if (pad == GK_PAD_MUTE_DRUMS) { gke_mute(0, !t.mute_d); return 0; }
    if (pad == GK_PAD_SCENE1 || pad == GK_PAD_SCENE2) {
        unsigned s = pad - GK_PAD_SCENE1;
        gke_queue(3, t.running && s == t.scene ? GK_NONE : s);
        return 0;
    }
    unsigned sl = pad_slot[pad];
    if (!t.running) { gke_start(t.scene, sl); return 0; }
    if (is_var(sl)) gke_queue(0, sl == t.active_var && t.slot == sl ? GK_NONE : sl);
    else if (is_outro(sl)) gke_queue(2, sl);
    else gke_queue(1, sl);
    return 0;
}
/* The pattern that follows the playing one (barEnd), for the screen. */
static unsigned planned(const struct gke_transport *t, unsigned *scene_out)
{
    *scene_out = t->q_scene != GK_NONE ? t->q_scene : t->scene;
    if (t->loop) {   /* the SEQ page: the slot repeats unless another was chosen */
        unsigned q = t->q_outro != GK_NONE ? t->q_outro : t->q_fill != GK_NONE ? t->q_fill : t->q_var;
        return q != GK_NONE ? q : t->slot;
    }
    if (is_outro(t->slot)) return GK_SILENT;
    if (t->q_outro != GK_NONE) return t->q_outro;
    if (t->q_fill != GK_NONE) return t->q_fill;
    unsigned av = is_intro(t->slot) ? GK_V1 : t->active_var;
    return t->q_var != GK_NONE ? t->q_var : av;
}
void gk_status_read(struct gk_status *s)
{
    memset(s, 0, sizeof *s);
    struct gke_transport t; gke_transport_read(&t);
    s->active = active; s->playing = t.running; s->scene = t.scene; s->slot = t.running ? t.slot : t.active_var;
    s->active_var = t.active_var; s->q_var = t.q_var; s->q_fill = t.q_fill; s->q_outro = t.q_outro; s->q_scene = t.q_scene;
    unsigned ps; s->planned_slot = t.running ? (uint8_t)planned(&t, &ps) : GK_NONE; s->planned_scene = t.running ? (uint8_t)ps : t.scene;
    /* Musical position in sixteenths (the engine counts ticks, 48 per bar). */
    const struct gk_pattern *pat = pattern_of(t.scene, s->slot);
    unsigned bars = pat ? bars_of(pat) : 1U, len = bars * GK_TICKS_BAR;
    s->length = (uint8_t)(bars * 16U);
    if (t.running) s->step = (uint8_t)(((t.step + len - 1U) % len) / 3U);
    s->muted_drums = t.mute_d; s->muted_bass = t.mute_b;
    for (unsigned sc = 0; sc < GK_SCENES; ++sc)
        for (unsigned sl = 0; sl < GK_SLOTS; ++sl)
            if (!pattern_empty(&store[sc][sl])) s->content[sc] |= (uint16_t)(1U << sl);
    s->rx_scene = rx_scene; s->rx_slot = rx_slot; s->rx_ms = rx_ms;
    s->storage = storage_state ? storage_state : dirty ? 1 : 0;
    s->bass = snd.bass_preset; s->kit = snd.kit; s->sound_ms = sound_ms;
    s->song_event = song_event; s->song_slot = song_slot; s->song_ms = song_ms;
}
uint32_t gk_pad_leds(unsigned blink)
{
    struct gk_status s;
    gk_status_read(&s);
    uint32_t bits = 0;
    for (unsigned pad = 0; pad < 12; ++pad) {
        unsigned sl = pad_slot[pad], on = (s.content[s.scene] >> sl) & 1U;
        unsigned queued = sl == s.q_var || sl == s.q_fill || sl == s.q_outro;
        if (s.playing && sl == s.slot) on = 1;
        if (queued) on = blink;
        if (on) bits |= 1U << pad;
    }
    if (s.muted_bass) bits |= 1U << GK_PAD_MUTE_BASS;
    if (s.muted_drums) bits |= 1U << GK_PAD_MUTE_DRUMS;
    unsigned shown = s.q_scene != GK_NONE ? s.q_scene : s.scene;
    if (s.q_scene != GK_NONE && blink) shown ^= 1U;
    bits |= 1U << (GK_PAD_SCENE1 + (shown & 1U));
    return bits;
}
int gk_seq_play_step(unsigned sc, unsigned sl)
{
    struct gke_transport t; gke_transport_read(&t);
    const struct gk_pattern *p = pattern_of(sc, sl);
    if (!p || !t.running || t.scene != sc || t.slot != sl) return -1;
    unsigned len = bars_of(p) * GK_TICKS_BAR, tick = (t.step + len - 1U) % len;
    return (int)(tick / unit_of(p));
}

#ifdef FM1_OPEN_WEB
/* Browser simulator test hooks. */
/* slot | playing<<4 | scene<<5 | step<<8 | planned slot<<16 | q_var<<20 | q_fill<<24 | active<<28 (15 = none). */
__attribute__((export_name("sim_gk_status"))) uint32_t sim_gk_status(void)
{
    struct gk_status s;
    gk_status_read(&s);
    unsigned n = 15U;
    return (s.slot & 15U) | (uint32_t)s.playing << 4 | (uint32_t)(s.scene & 1U) << 5 | (uint32_t)s.step << 8 |
           (uint32_t)(s.planned_slot == GK_NONE ? n : s.planned_slot & 15U) << 16 |
           (uint32_t)(s.q_var == GK_NONE ? n : s.q_var) << 20 | (uint32_t)(s.q_fill == GK_NONE ? n : s.q_fill) << 24 |
           (uint32_t)(s.active ? 1U : 0U) << 28;
}
/* The working song: its image bytes (a dry run) | steps holding notes << 16. */
__attribute__((export_name("sim_gk_song_size"))) uint32_t sim_gk_song_size(void)
{
    (void)song_fits();
    unsigned n = 0;
    for (unsigned sc = 0; sc < GK_SCENES; ++sc)
        for (unsigned sl = 0; sl < GK_SLOTS; ++sl)
            for (unsigned c = 0; c < GK_STEPS; ++c) {
                n += store[sc][sl].drum[c] || store[sc][sl].note[c];
            }
    return io.n | (uint32_t)(n > 65535U ? 65535U : n) << 16;
}
/* Tempo: BPM | swing % <<9 */
__attribute__((export_name("sim_gk_tempo"))) uint32_t sim_gk_tempo(void) { return gk_tempo() | gk_swing() << 9; }
/* bass preset | kit<<8 | kit sampled<<16 */
__attribute__((export_name("sim_gk_sound"))) uint32_t sim_gk_sound(void)
{
    return snd.bass_preset | (uint32_t)snd.kit << 8 | (uint32_t)gk_kit_sampled() << 16;
}
/* Audition: lane 0..7, or 8 + MIDI note for the bass (velocity 0 = release). */
__attribute__((export_name("sim_gk_hit"))) void sim_gk_hit(unsigned what, unsigned velocity)
{
    if (what < GK_LANES) gke_drum_hit(what, velocity); else gke_bass_note(what - 8U, velocity);
}
/* Names of the 8 bound lane samples, "|"-separated. */
__attribute__((export_name("sim_gk_pads"))) const char *sim_gk_pads(void)
{
    static char t[160]; t[0] = 0;
    int g = kit_group(snd.kit);
    for (unsigned i = 0; i < 8; ++i) {
        const uint8_t *d; uint32_t b, f;
        strcat(t, g >= 0 && !groove_samples_entry((unsigned)g * 8U + i, &d, &b, &f) ? "S" : "-"); strcat(t, "|");
    }
    return t;
}
static char sim_text[1024];
static size_t put_s(size_t k, const char *t) { while (*t && k < sizeof sim_text - 1) sim_text[k++] = *t++; sim_text[k] = 0; return k; }
static size_t put_u(size_t k, unsigned v) { char b[12]; int n = 0; do b[n++] = (char)('0' + v % 10); while (v /= 10); while (n) { char c[2] = {b[--n], 0}; k = put_s(k, c); } return k; }
/* "PRESET|v0|v1|v2|v3|GR|TARGET" for an FX page. */
__attribute__((export_name("sim_gk_fx"))) const char *sim_gk_fx(unsigned fx)
{
    struct gk_fx_view view; gk_fx_view(fx, &view);
    size_t k = put_s(0, gk_fx_preset_name(fx, gk_fx_preset(fx)));
    for (unsigned i = 0; i < 4; ++i) k = put_s(put_s(k, "|"), view.value[i]);
    k = put_u(put_s(k, "|"), gk_comp_reduction());
    k = put_s(put_s(k, "|"), gk_fx_target_name(fx));
    return sim_text;
}
/* Workbench menus: which 0 a bass preset, 1 a drum kit. Name of entry i, or NULL past the end. */
__attribute__((export_name("sim_gk_name"))) const char *sim_gk_name(unsigned which, unsigned i)
{
    if (i >= gk_sound_count(which ? 1U : 0U)) return NULL;
    return which ? gk_kit_name(i) : gk_bass_name(i);
}
/* Choose a bass preset (which 0) or drum kit (which 1), as ALGORITHM / PRESETS do. */
__attribute__((export_name("sim_gk_choose"))) int sim_gk_choose(unsigned which, unsigned i)
{
    if (i >= gk_sound_count(which ? 1U : 0U)) return -1;
    sound_choose(which ? GK_NONE : i, which ? i : GK_NONE, fm1_millis());
    return 0;
}
/* Load song slot n (an empty slot starts a new song): 0 done, 1 playing, <0 error. */
__attribute__((export_name("sim_gk_song_load"))) int sim_gk_song_load(unsigned n) { return gk_song_load(n); }
/* MIDI file import: the last slot dump's ACK status (255 none yet, 254 still waiting), then cleared. */
__attribute__((export_name("sim_gk_ack"))) unsigned sim_gk_ack(void)
{
    if (incoming.length) return 254;
    unsigned r = last_ack; last_ack = 255; return r;
}
__attribute__((export_name("sim_gk_set_tempo"))) void sim_gk_set_tempo(unsigned bpm) { gk_tempo_edit((int)bpm - (int)gk_tempo()); }
/* "name|slot|n0|n1|...|n7" (empty slots: -). */
__attribute__((export_name("sim_gk_songs"))) const char *sim_gk_songs(void)
{
    size_t k = put_s(0, song_name); k = put_u(put_s(k, "|"), song_slot);
    for (unsigned i = 0; i < GK_SONGS; ++i) { const char *n = gk_song_slot_name(i); k = put_s(put_s(k, "|"), n ? n : "-"); }
    return sim_text;
}
#endif

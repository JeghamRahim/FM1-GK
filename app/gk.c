/* SPDX-License-Identifier: GPL-3.0-only WITH GPL-3.0-linking-exception
 * Groove Keystone (GK) performance layer. See gk.h. */
#include "gk.h"
#include "instrument.h"
#include "gk_master.h"
#include <string.h>

#ifdef FM1_HOST_TEST
#include <stdatomic.h>
#define GK_WORD _Atomic(unsigned)
#else
#define GK_WORD volatile unsigned
#endif

/* ------------------------------------------------------------------ data */
enum { GK_PATTERN_BYTES = 2 + 5 * GK_STEPS };
_Static_assert(sizeof(struct gk_pattern) == GK_PATTERN_BYTES, "gk pattern layout");
static struct gk_pattern store[GK_SCENES][GK_SLOTS];

static const char *const slot_names[GK_SLOTS + 1] = {
    "INTRO 1", "INTRO 2", "VAR 1", "VAR 2", "VAR 3", "VAR 4",
    "FILL 1", "FILL 2", "FILL 3", "FILL 4", "OUTRO 1", "OUTRO 2", "END"};
/* Pads in white-key order, exactly as the web app's PADS array. */
static const uint8_t pad_slot[12] = {GK_I1, GK_I2, GK_O1, GK_O2, GK_V1, GK_V2, GK_V3, GK_V4,
                                     GK_F1, GK_F2, GK_F3, GK_F4};
/* GK lanes: kick, snare, closed hat, open hat, clap, low tom, high tom, crash.
 * Each lane tries General MIDI notes until the drum source has a pad. */
static const uint8_t lane_notes[GK_LANES][4] = {
    {36, 35, 0, 0}, {38, 40, 37, 0}, {42, 44, 0, 0}, {46, 42, 0, 0},
    {39, 37, 0, 0}, {41, 43, 45, 0}, {50, 48, 47, 45}, {49, 57, 51, 46}};

static int8_t lane_pad[GK_LANES];
static uint8_t active, scene, slot, active_var, q_var, q_fill, q_outro, q_scene;
static uint8_t cur_scene, cur_slot, plan_scene, plan_slot, was_playing, start_pending;
static uint8_t last_step, cur_len;
static uint8_t engine_id[GK_STEPS]; /* scene*16+slot held by each engine cell, 255 unknown */
static uint8_t rx_scene = GK_NONE, rx_slot = GK_NONE, rx_quantized;
static uint32_t rx_ms;

static unsigned is_var(unsigned s) { return s >= GK_V1 && s <= GK_V4; }
static unsigned is_intro(unsigned s) { return s <= GK_I2; }
static unsigned is_outro(unsigned s) { return s == GK_O1 || s == GK_O2; }
/* Steps per bar of each grid: 1/16, 1/16T, 1/8T. */
static const uint8_t grid_steps[3] = {16, 24, 12};
unsigned gk_grid_steps(unsigned grid) { return grid < 3 ? grid_steps[grid] : 16U; }
/* The FM1 sequencer steps in 16ths and loops 16/32/48/64 steps, so a triplet
 * pattern runs the engine clock faster (or slower) with whole cells:
 *   1/16T, 1-2 bars: tempo x1.5, 24 cells per bar (one per step)
 *   1/8T, 1-2 bars:  tempo x1.5, 24 cells per bar (two per step)
 *   1/8T, 4 bars:    tempo x0.75, 12 cells per bar (one per step)
 * A 1-bar triplet pattern fills 48 cells by playing twice per loop. */
unsigned gk_grid_valid(unsigned grid, unsigned bars)
{
    if (bars < 1 || bars > 4) return 0;
    return grid == 0 || (grid == 1 && bars <= 2) || (grid == 2 && bars != 3);
}
struct layout { uint8_t cells, copy, length, num, den; }; /* cells per step, one copy, engine loop, tempo num/den */
static struct layout layout_of(const struct gk_pattern *p)
{
    struct layout l = {1, 16, 16, 1, 1};
    unsigned bars = p && p->bars ? p->bars : 1U, grid = p && gk_grid_valid(p->grid, bars) ? p->grid : 0U;
    if (grid == 0) { l.copy = (uint8_t)(bars * 16U); l.length = l.copy; return l; }
    if (grid == 2 && bars == 4) { l.copy = 48; l.length = 48; l.num = 3; l.den = 4; return l; }
    l.cells = grid == 2 ? 2 : 1; l.copy = (uint8_t)(bars * 24U); l.length = 48; l.num = 3; l.den = 2;
    return l;
}
static unsigned steps_of(const struct gk_pattern *p)
{
    unsigned bars = p->bars ? p->bars : 1U;
    return bars * (gk_grid_valid(p->grid, bars) ? grid_steps[p->grid] : 16U);
}
const char *gk_slot_name(unsigned s) { return s <= GK_SILENT ? slot_names[s] : ""; }
static unsigned pattern_empty(const struct gk_pattern *p)
{
    for (unsigned i = 0; i < GK_STEPS; ++i)
        if (p->drum[i] || p->note[i]) return 0;
    return 1;
}
static void pattern_clear(struct gk_pattern *p) { memset(p, 0, sizeof *p); p->bars = 1; }

/* --------------------------------------------------------- engine cells */
static int transport(uint8_t status)
{
    const uint8_t m[1] = {status};
    return groove_midi_local(m, 1) ? -2 : 0;
}
static unsigned gk_bank_loaded(void);
static void map_lanes(void)
{
    /* A GK sample bank holds the 8 lanes in lane order on sampler pads 1-8. */
    if (groove_source_type(GK_DRUM_TRACK) == GROOVE_SAMPLE && gk_bank_loaded()) {
        for (unsigned l = 0; l < GK_LANES; ++l) lane_pad[l] = (int8_t)l;
        return;
    }
    for (unsigned l = 0; l < GK_LANES; ++l) {
        lane_pad[l] = -1;
        for (unsigned k = 0; k < 4 && lane_notes[l][k] && lane_pad[l] < 0; ++k) {
            int pad = groove_pad_index(GK_DRUM_TRACK, lane_notes[l][k]);
            if (pad >= 0 && pad < 16) lane_pad[l] = (int8_t)pad;
        }
    }
}
/* Build the 64 engine cells of one pattern (both tracks). */
static void build(const struct gk_pattern *p, struct groove_step drums[GK_STEPS],
                  struct groove_step bass[GK_STEPS])
{
    memset(drums, 0, sizeof(struct groove_step) * GK_STEPS);
    memset(bass, 0, sizeof(struct groove_step) * GK_STEPS);
    if (!p) return;
    unsigned len = steps_of(p);
    struct layout lay = layout_of(p);
    unsigned k = lay.cells;
    for (unsigned i = 0; i < len; ++i) {
        uint16_t mask = 0;
        for (unsigned l = 0; l < GK_LANES; ++l)
            if ((p->drum[i] >> l) & 1U && lane_pad[l] >= 0) mask |= (uint16_t)(1U << lane_pad[l]);
        if (mask) { drums[i * k].drums = mask; drums[i * k].velocity = p->dvel[i] ? p->dvel[i] : 100; }
    }
    for (unsigned i = 0; i < len; ++i) {
        if (!p->note[i]) continue;
        unsigned flags = p->bflag[i], n = (flags >> 2) + 1U, accent = flags & 1U, slide = (flags >> 1) & 1U;
        unsigned vel = accent ? 127U : p->bvel[i] ? (p->bvel[i] > 110 ? 110U : p->bvel[i]) : 95U;
        unsigned end = i + n;
        if (end > len) end = len;
        for (unsigned j = i + 1; j < end; ++j)
            if (p->note[j]) { end = j; break; }
        for (unsigned j = i * k; j < end * k; ++j) {
            unsigned last = j + 1 == end * k;
            bass[j].note = p->note[i];
            bass[j].velocity = (uint8_t)vel;
            /* Gate 15 = full step, 10 = about 60 %. Tie keeps a long note
             * (or slides into the next one) without a new attack. */
            unsigned gate = (end - i) * k == 1 && !slide ? 10U : 15U;
            unsigned tie = !last || slide;
            bass[j].drums = (uint16_t)((gate << 5) | (tie ? 1U << 12 : 0U));
        }
    }
    /* A 1-bar triplet pattern plays twice to fill the 48-cell loop. */
    for (unsigned c = lay.copy; c < lay.length && c < GK_STEPS; ++c) { drums[c] = drums[c - lay.copy]; bass[c] = bass[c - lay.copy]; }
}
static unsigned id_of(unsigned sc, unsigned sl) { return sc * 16U + sl; }
static const struct gk_pattern *pattern_of(unsigned sc, unsigned sl)
{
    return sl < GK_SLOTS && sc < GK_SCENES ? &store[sc][sl] : NULL;
}
/* Engine loop length of a pattern (16/32/48/64). */
static unsigned length_of(unsigned sc, unsigned sl)
{
    const struct gk_pattern *p = pattern_of(sc, sl);
    return p ? layout_of(p).length : 16U;
}

/* ---------------------------------------------------------------- tempo
 * GK's tempo is the musical one. While a triplet pattern plays, the engine
 * runs at tempo x num/den, and swing is off (it would bend the triplets). */
static uint16_t base_tempo;
static uint8_t tempo_num = 1, tempo_den = 1, swing_saved;
static unsigned engine_tempo(void) { struct groove_view v; groove_get_view(GK_DRUM_TRACK, 0, &v); return v.tempo; }
static unsigned scaled(unsigned bpm)
{
    unsigned t = (bpm * tempo_num + tempo_den / 2U) / tempo_den;
    return t < 30 ? 30 : t > 300 ? 300 : t;
}
static void tempo_for(unsigned num, unsigned den)
{
    if (num == tempo_num && den == tempo_den) return;
    unsigned straight = tempo_num == tempo_den;
    if (straight) base_tempo = (uint16_t)engine_tempo();
    if (straight && num != den) {
        swing_saved = (uint8_t)groove_sequence_setting(0);
        if (swing_saved) groove_sequence_setting_edit(0, -(int)swing_saved);
    } else if (!straight && num == den && swing_saved) {
        groove_sequence_setting_edit(0, (int)swing_saved); swing_saved = 0;
    }
    tempo_num = (uint8_t)num; tempo_den = (uint8_t)den;
    int delta = (int)scaled(base_tempo) - (int)engine_tempo();
    if (delta) groove_tempo_edit(delta);
}
static void tempo_of(unsigned sc, unsigned sl)
{
    const struct gk_pattern *p = pattern_of(sc, sl);
    struct layout l = layout_of(p);
    tempo_for(l.num, l.den);
}
unsigned gk_tempo(void) { return tempo_num == tempo_den ? engine_tempo() : base_tempo; }
void gk_tempo_edit(int delta)
{
    if (tempo_num == tempo_den) { groove_tempo_edit(delta); return; }
    int t = (int)base_tempo + delta;
    base_tempo = (uint16_t)(t < 30 ? 30 : t > 300 ? 300 : t);
    int d = (int)scaled(base_tempo) - (int)engine_tempo();
    if (d) groove_tempo_edit(d);
}
unsigned gk_swing(void) { return tempo_num == tempo_den ? groove_sequence_setting(0) : swing_saved; }
void gk_swing_edit(int delta)
{
    if (tempo_num == tempo_den) { groove_sequence_setting_edit(0, delta); return; }
    int v = (int)swing_saved + delta;
    swing_saved = (uint8_t)(v < 0 ? 0 : v > 50 ? 50 : v);
}
/* Write the cells of (sc, sl) into every engine step that is safe to change:
 * already played in this loop, or beyond the playing pattern's end. */
static void load(unsigned sc, unsigned sl, unsigned all)
{
    static struct groove_step drums[GK_STEPS], bass[GK_STEPS];
    unsigned id = id_of(sc, sl), first = GK_STEPS, last = 0;
    for (unsigned i = 0; i < GK_STEPS; ++i)
        if (engine_id[i] != id && (all || i <= last_step || i >= cur_len)) {
            if (first == GK_STEPS) first = i;
            last = i;
        }
    if (first == GK_STEPS) return;
    build(pattern_of(sc, sl), drums, bass);
    /* Replace one contiguous run per track; cells inside it that must not
     * change yet are rewritten with what the engine already holds. */
    for (unsigned i = first; i <= last; ++i) {
        unsigned safe = all || i <= last_step || i >= cur_len;
        if (!safe) {
            struct groove_view keep;
            groove_get_view(GK_DRUM_TRACK, i, &keep); drums[i] = keep.step;
            groove_get_view(GK_BASS_TRACK, i, &keep); bass[i] = keep.step;
        } else engine_id[i] = (uint8_t)id;
    }
    groove_sequence_replace(GK_DRUM_TRACK, first, drums + first, last - first + 1);
    groove_sequence_replace(GK_BASS_TRACK, first, bass + first, last - first + 1);
}
static void request_length(unsigned steps)
{
    if (groove_sequence_length(GK_DRUM_TRACK) != steps) groove_sequence_length_set(GK_DRUM_TRACK, steps);
    if (groove_sequence_length(GK_BASS_TRACK) != steps) groove_sequence_length_set(GK_BASS_TRACK, steps);
}

/* ------------------------------------------------------------ SEQ edits */
static void mark_dirty(uint32_t now);
const struct gk_pattern *gk_seq_pattern(unsigned sc, unsigned sl) { return pattern_of(sc, sl); }
int gk_seq_play_step(unsigned sc, unsigned sl)
{
    struct groove_view v; groove_get_view(GK_DRUM_TRACK, 0, &v);
    const struct gk_pattern *p = pattern_of(sc, sl);
    if (!p || !v.playing || cur_scene != sc || cur_slot != sl) return -1;
    struct layout l = layout_of(p);
    return (int)((v.play_step % l.copy) / l.cells);
}
/* After an edit: rewrite the engine cells that hold this pattern, now. */
static void edited(unsigned sc, unsigned sl)
{
    static struct groove_step drums[GK_STEPS], bass[GK_STEPS];
    unsigned id = id_of(sc, sl);
    build(pattern_of(sc, sl), drums, bass);
    for (unsigned i = 0; i < GK_STEPS;) {
        if (engine_id[i] != id) { ++i; continue; }
        unsigned j = i; while (j < GK_STEPS && engine_id[j] == id) ++j;
        groove_sequence_replace(GK_DRUM_TRACK, i, drums + i, j - i);
        groove_sequence_replace(GK_BASS_TRACK, i, bass + i, j - i);
        i = j;
    }
    mark_dirty(fm1_millis());
}
void gk_seq_drum_toggle(unsigned sc, unsigned sl, unsigned lane, unsigned step, unsigned velocity)
{
    struct gk_pattern *p = sc < GK_SCENES && sl < GK_SLOTS ? &store[sc][sl] : NULL;
    if (!p || lane >= GK_LANES || step >= steps_of(p)) return;
    p->drum[step] ^= (uint8_t)(1U << lane);
    if (p->drum[step] >> lane & 1U) p->dvel[step] = (uint8_t)(velocity < 1 ? 1 : velocity > 127 ? 127 : velocity);
    else if (!p->drum[step]) p->dvel[step] = 0;
    edited(sc, sl);
}
void gk_seq_drum_velocity(unsigned sc, unsigned sl, unsigned step, int delta)
{
    struct gk_pattern *p = sc < GK_SCENES && sl < GK_SLOTS ? &store[sc][sl] : NULL;
    if (!p || step >= steps_of(p) || !p->drum[step]) return;
    int v = (p->dvel[step] ? p->dvel[step] : 100) + delta;
    p->dvel[step] = (uint8_t)(v < 1 ? 1 : v > 127 ? 127 : v);
    edited(sc, sl);
}
void gk_seq_bass_toggle(unsigned sc, unsigned sl, unsigned step, unsigned note, unsigned length, unsigned velocity)
{
    struct gk_pattern *p = sc < GK_SCENES && sl < GK_SLOTS ? &store[sc][sl] : NULL;
    if (!p || step >= steps_of(p) || note < 1 || note > 127) return;
    if (p->note[step] == note) { p->note[step] = 0; p->bvel[step] = 0; p->bflag[step] = 0; }
    else {
        if (length < 1) length = 1;
        if (length > 64) length = 64;
        p->note[step] = (uint8_t)note; p->bvel[step] = (uint8_t)(velocity > 127 ? 127 : velocity);
        p->bflag[step] = (uint8_t)((length - 1U) << 2);
    }
    edited(sc, sl);
}
void gk_seq_bass_edit(unsigned sc, unsigned sl, unsigned step, int length_delta, int velocity_delta)
{
    struct gk_pattern *p = sc < GK_SCENES && sl < GK_SLOTS ? &store[sc][sl] : NULL;
    if (!p || step >= steps_of(p) || !p->note[step]) return;
    int n = (int)(p->bflag[step] >> 2) + 1 + length_delta;
    n = n < 1 ? 1 : n > 64 ? 64 : n;
    int v = (p->bvel[step] ? p->bvel[step] : 95) + velocity_delta;
    p->bvel[step] = (uint8_t)(v < 1 ? 1 : v > 127 ? 127 : v);
    p->bflag[step] = (uint8_t)((p->bflag[step] & 3U) | (unsigned)(n - 1) << 2);
    edited(sc, sl);
}
/* Nudge one drum hit (one lane) or one bass note by a step. Returns the new
 * step, or -1 if there is nothing to move, the pattern ends or the step is taken. */
int gk_seq_drum_move(unsigned sc, unsigned sl, unsigned lane, unsigned step, int dir)
{
    struct gk_pattern *p = sc < GK_SCENES && sl < GK_SLOTS ? &store[sc][sl] : NULL;
    if (!p || lane >= GK_LANES || step >= steps_of(p) || !(p->drum[step] >> lane & 1U)) return -1;
    int to = (int)step + (dir < 0 ? -1 : 1);
    if (to < 0 || to >= (int)steps_of(p) || (p->drum[to] >> lane & 1U)) return -1;
    unsigned v = p->dvel[step] ? p->dvel[step] : 100U;
    p->drum[step] &= (uint8_t)~(1U << lane);
    if (!p->drum[step]) p->dvel[step] = 0;
    if (!p->drum[to]) p->dvel[to] = (uint8_t)v;
    p->drum[to] |= (uint8_t)(1U << lane);
    edited(sc, sl);
    return to;
}
int gk_seq_bass_move(unsigned sc, unsigned sl, unsigned step, int dir)
{
    struct gk_pattern *p = sc < GK_SCENES && sl < GK_SLOTS ? &store[sc][sl] : NULL;
    if (!p || step >= steps_of(p) || !p->note[step]) return -1;
    int to = (int)step + (dir < 0 ? -1 : 1);
    if (to < 0 || to >= (int)steps_of(p) || p->note[to]) return -1;
    p->note[to] = p->note[step]; p->bvel[to] = p->bvel[step]; p->bflag[to] = p->bflag[step];
    p->note[step] = 0; p->bvel[step] = 0; p->bflag[step] = 0;
    edited(sc, sl);
    return to;
}
/* A new length or grid: the engine reloads this pattern (and its loop length, tempo). */
static void relayout(unsigned sc, unsigned sl)
{
    for (unsigned i = 0; i < GK_STEPS; ++i) if (engine_id[i] == id_of(sc, sl)) engine_id[i] = 255;
}
/* Re-place every step on a new grid (nearest step) or a new bar count. */
static void regrid(struct gk_pattern *p, unsigned grid, unsigned bars)
{
    static struct gk_pattern old;
    old = *p;
    unsigned from = gk_grid_steps(old.grid), to = gk_grid_steps(grid), len = bars * to, old_len = steps_of(&old);
    memset(p->drum, 0, sizeof p->drum); memset(p->dvel, 0, sizeof p->dvel);
    memset(p->note, 0, sizeof p->note); memset(p->bvel, 0, sizeof p->bvel); memset(p->bflag, 0, sizeof p->bflag);
    p->grid = (uint8_t)grid; p->bars = (uint8_t)bars;
    for (unsigned i = 0; i < old_len; ++i) {
        unsigned at = (i * to + from / 2U) / from;
        if (at >= len) continue;
        if (old.drum[i]) { p->drum[at] |= old.drum[i]; if (old.dvel[i] > p->dvel[at]) p->dvel[at] = old.dvel[i]; }
        if (old.note[i] && !p->note[at]) {
            unsigned n = ((old.bflag[i] >> 2) + 1U) * to + from / 2U; n /= from;
            if (n < 1) n = 1;
            p->note[at] = old.note[i]; p->bvel[at] = old.bvel[i];
            p->bflag[at] = (uint8_t)((old.bflag[i] & 3U) | (n - 1U) << 2);
        }
    }
}
int gk_seq_grid(unsigned sc, unsigned sl, unsigned grid)
{
    struct gk_pattern *p = sc < GK_SCENES && sl < GK_SLOTS ? &store[sc][sl] : NULL;
    if (!p || grid > 2 || !gk_grid_valid(grid, p->bars)) return -1;
    if (grid != p->grid) { regrid(p, grid, p->bars); edited(sc, sl); relayout(sc, sl); }
    return 0;
}
int gk_seq_bars(unsigned sc, unsigned sl, unsigned bars)
{
    struct gk_pattern *p = sc < GK_SCENES && sl < GK_SLOTS ? &store[sc][sl] : NULL;
    if (!p || !gk_grid_valid(p->grid, bars)) return -1;
    if (bars != p->bars) {
        /* Steps past the new end are cleared; new bars start empty. */
        unsigned len = bars * gk_grid_steps(p->grid);
        for (unsigned i = len; i < GK_STEPS; ++i) { p->drum[i] = p->dvel[i] = p->note[i] = p->bvel[i] = p->bflag[i] = 0; }
        p->bars = (uint8_t)bars;
        edited(sc, sl); relayout(sc, sl);
    }
    return 0;
}

/* -------------------------------------------------------- arrangement */
static void plan(void)
{
    unsigned sc = q_scene != GK_NONE ? q_scene : scene;
    if (is_outro(cur_slot)) { plan_scene = (uint8_t)sc; plan_slot = GK_SILENT; return; }
    plan_scene = (uint8_t)sc;
    if (q_outro != GK_NONE) { plan_slot = q_outro; return; }
    if (q_fill != GK_NONE) { plan_slot = q_fill; return; }
    unsigned av = active_var;
    if (is_intro(cur_slot)) av = GK_V1;
    if (q_var != GK_NONE) av = q_var;
    plan_slot = (uint8_t)av;
}
static void arrive(void)
{
    /* The planned pattern is now playing; apply the web app's barEnd rules. */
    unsigned prev = cur_slot;
    cur_scene = plan_scene; cur_slot = plan_slot;
    scene = cur_scene; slot = cur_slot;
    if (q_scene == scene) q_scene = GK_NONE;
    if (cur_slot == GK_SILENT) return;
    if (q_outro == cur_slot) q_outro = GK_NONE;
    if (q_fill == cur_slot) q_fill = GK_NONE;
    if (is_var(cur_slot)) {
        active_var = cur_slot;
        if (q_var == cur_slot) q_var = GK_NONE;
    }
    (void)prev;
    cur_len = (uint8_t)length_of(cur_scene, cur_slot);
    tempo_of(cur_scene, cur_slot);
}
static void stop_state(void)
{
    q_var = q_fill = q_outro = GK_NONE;
    if (q_scene != GK_NONE) { scene = q_scene; q_scene = GK_NONE; }
    was_playing = start_pending = 0;
}
static int start(unsigned sl)
{
    cur_scene = scene; cur_slot = (uint8_t)sl; slot = (uint8_t)sl;
    if (is_var(sl)) active_var = (uint8_t)sl;
    q_var = q_fill = q_outro = q_scene = GK_NONE;
    cur_len = (uint8_t)length_of(scene, sl);
    last_step = 0;
    load(scene, sl, 1);
    request_length(cur_len);
    tempo_of(scene, sl);
    if (transport(0xfa)) return -2;
    start_pending = 1;
    return 0;
}

/* -------------------------------------------------------------- sounds */
/* The web app's 40 bass presets and 10 kits, rebuilt on the FM1 engines
 * (tools/gk_sounds.mjs). 255 = not chosen: the project's own sound stays. */
struct gk_bass_preset { const char *name; uint8_t source, fm; uint8_t tone[GROOVE_TONE_PARAMS]; };
struct gk_kit { const char *name; uint8_t sampled; uint8_t part[12][10]; };
struct gk_fx_preset { const char *name; uint8_t v[3]; };
#include "gk_sounds.inc"
static uint8_t sound_bass = GK_NONE, sound_kit = GK_NONE, sound_pending;
/* Kits travel (SysEx) and are saved (Flash) by their web-app number. */
static unsigned kit_from_web(unsigned k) { return k < GK_WEB_KITS ? gk_kit_from_web[k] : GK_NONE; }
static unsigned kit_to_web(unsigned k) { return k < GK_KITS ? gk_kit_web[k] : GK_NONE; }
static uint32_t sound_ms;
static void tones(unsigned track, unsigned part, const uint8_t *value, unsigned n)
{
    uint8_t cur[GROOVE_TONE_PARAMS];
    if (groove_tone_copy(track, part, cur) <= 0) return;
    unsigned count = groove_tone_count(track, part);
    if (count > n) count = n;
    for (unsigned i = 0; i < count; ++i)
        if (cur[i] != value[i]) groove_tone_edit(track, part, i, (int)value[i] - (int)cur[i]);
}
static void bass_apply(void)
{
    if (sound_bass >= GK_BASS_PRESETS) return;
    const struct gk_bass_preset *b = &gk_bass_presets[sound_bass];
    if (groove_source_type(GK_BASS_TRACK) != b->source && groove_source_set(GK_BASS_TRACK, b->source)) return;
    if (b->source == GROOVE_DX7) {
        if (b->fm < GK_FM_PATCHES) (void)groove_fm_import(GK_BASS_TRACK, gk_fm_patches[b->fm]);
        groove_mono_set(GK_BASS_TRACK, 1);
    } else tones(GK_BASS_TRACK, 0, b->tone, GROOVE_TONE_PARAMS);
}
/* Sampled kits: the web app sends the kits' sounds as the FM1 sample bank,
 * 8 per kit, named "<KIT> <SOUND>" (for example "POP KICK"). A GK bank holds
 * up to 4 kits (groups); an M-VAVE style bank holds one. Without its samples
 * a sampled kit plays on the 808 engine. */
static int kit_group(unsigned k)
{
    if (k >= GK_KITS || !gk_kits[k].sampled) return -1;
    size_t n = strlen(gk_kits[k].name);
    for (unsigned g = 0; g < groove_samples_groups(); ++g) {
        const char *name = groove_samples_group_name(g);
        if (name && !strncmp(name, gk_kits[k].name, n) && name[n] == ' ') return (int)g;
    }
    return -1;
}
static void tone_set(unsigned track, unsigned part, unsigned i, unsigned value);
unsigned gk_kit_sampled(void) { return kit_group(sound_kit) >= 0; }
static unsigned gk_bank_loaded(void) { return gk_kit_sampled(); }
unsigned gk_kit_wants_samples(unsigned k) { return k < GK_KITS && gk_kits[k].sampled; }
static void kit_apply(void)
{
    if (sound_kit >= GK_KITS) return;
    int g = kit_group(sound_kit);
    if (g >= 0 && !groove_samples_group((unsigned)g)) {
        if (groove_source_type(GK_DRUM_TRACK) != GROOVE_SAMPLE && groove_source_set(GK_DRUM_TRACK, GROOVE_SAMPLE)) return;
        /* Open hat is cut by the closed hat (choke group 1); other pads ring. */
        for (unsigned l = 0; l < GK_LANES; ++l) tone_set(GK_DRUM_TRACK, l, 3, l == 2 || l == 3 ? 1U : 0U);
        map_lanes();
        return;
    }
    if (groove_source_type(GK_DRUM_TRACK) != GROOVE_808 && groove_source_set(GK_DRUM_TRACK, GROOVE_808)) return;
    for (unsigned part = 0; part < 12; ++part) tones(GK_DRUM_TRACK, part, gk_kits[sound_kit].part[part], 10);
    map_lanes();
}
const char *gk_bass_name(unsigned i) { return i < GK_BASS_PRESETS ? gk_bass_presets[i].name : "PROJECT"; }
const char *gk_kit_name(unsigned i) { return i < GK_KITS ? gk_kits[i].name : "PROJECT"; }
static void mark_dirty(uint32_t now);
static void sound_choose(unsigned bass, unsigned kit, uint32_t now)
{
    if (bass < GK_BASS_PRESETS && bass != sound_bass) { sound_bass = (uint8_t)bass; sound_pending |= 1U; }
    if (kit < GK_KITS && kit != sound_kit) { sound_kit = (uint8_t)kit; sound_pending |= 2U; }
    sound_ms = now; mark_dirty(now);
}
void gk_sound_step(unsigned which, int delta)
{
    if (!delta) return;
    unsigned count = which ? GK_KITS : GK_BASS_PRESETS, cur = which ? sound_kit : sound_bass;
    int next = cur >= count ? (delta > 0 ? delta - 1 : (int)count + delta) : (int)cur + delta;
    next = next < 0 ? 0 : next >= (int)count ? (int)count - 1 : next;
    sound_choose(which ? GK_NONE : (unsigned)next, which ? (unsigned)next : GK_NONE, fm1_millis());
}

/* ------------------------------------------------------------------ FX */
/* The FM1's own effects: one reverb and one delay with a shared return
 * level, per-track sends (0..15), and drive inside the 303 and 808 engines.
 * Presets come from the web app (REVERB, DELAY, DIST); its chorus has no
 * FM1 equivalent. Knob edits go straight to the engine and are saved by GK. */
/* Master bus presets (GK's own: the web app has EQ and compressors per track only). */
struct gk_eq_preset { const char *name; int8_t db[GK_EQ_BANDS]; uint8_t f[GK_EQ_BANDS]; };
struct gk_comp_preset { const char *name; int8_t threshold; uint8_t ratio, attack, release; };
enum { GK_EQ_PRESETS = 9, GK_COMP_PRESETS = 5 };
/* Frequencies are steps of 1/6 octave: LOW 40 Hz, LO MID 100 Hz, HI MID 1 kHz, HI CUT 2 kHz
 * at step 0 (step 6 doubles it). HI CUT 20 = off. */
static const struct gk_eq_preset gk_eqs[GK_EQ_PRESETS] = {
    {"FLAT", {0, 0, 0, 0}, {6, 12, 8, 20}},        {"WARM", {3, 1, -2, -3}, {6, 9, 8, 20}},
    {"BRIGHT", {-1, 0, 2, 4}, {6, 12, 12, 20}},    {"LOUD", {4, -2, 1, 3}, {6, 12, 8, 20}},
    {"MID PUNCH", {0, 2, 3, -1}, {6, 15, 4, 20}},  {"BASS BOOST", {6, -1, 0, 0}, {6, 12, 8, 20}},
    {"DARK", {1, 0, -2, -5}, {6, 12, 8, 12}},      {"LO-FI", {-6, 2, 3, -6}, {12, 15, 6, 9}},
    {"TELEPHONE", {-12, 4, 4, -12}, {18, 15, 6, 6}}};
/* Ratio 0 off, 1..7 = 1.5 2 3 4 6 10 20:1. Attack 0..11 = 0.1 .. 200 ms, release 20 ms .. 1.5 s. */
static const struct gk_comp_preset gk_comps[GK_COMP_PRESETS] = {
    {"OFF", -12, 0, 4, 6}, {"GLUE", -10, 2, 7, 6}, {"PUNCH", -14, 4, 6, 3},
    {"SMASH", -28, 6, 1, 2}, {"LIMIT", -3, 7, 0, 5}};
static uint8_t fx_preset[GK_FX_PAGES] = {GK_NONE, GK_NONE, GK_NONE, 0, 0, 0, 0};
static const unsigned fx_count[GK_FX_PAGES] = {GK_REVERBS, GK_DELAYS, GK_DRIVES, GK_CHORUSES,
                                               GK_EQ_PRESETS, GK_EQ_PRESETS, GK_COMP_PRESETS};
static uint8_t chorus_mix_next = 255;   /* web app: mix scaled by its chorus sends, set after the preset */
static const struct gk_fx_preset *const fx_table[GK_FX_ENGINE] = {gk_reverbs, gk_delays, gk_drives};
/* 808 parts that have Drive / Dist, and where those parameters are. */
static const uint8_t drum_drive[3][3] = {{0, 5, 6}, {1, 5, 6}, {6, 5, 6}};
static void effect_set(unsigned parameter, unsigned value)
{
    uint8_t v[4]; groove_effects_get(v);
    if (v[parameter] != value) groove_effects_edit(parameter, (int)value - (int)v[parameter]);
}
static void send_set(unsigned track, unsigned parameter, unsigned value)
{
    uint8_t v[2]; groove_sends_get(track, v);
    if (v[parameter] != value) groove_sends_edit(track, parameter, (int)value - (int)v[parameter]);
}
static int tone_get(unsigned track, unsigned part, unsigned i)
{
    uint8_t v[GROOVE_TONE_PARAMS];
    return groove_tone_copy(track, part, v) > (int)i ? v[i] : -1;
}
static void tone_set(unsigned track, unsigned part, unsigned i, unsigned value)
{
    int cur = tone_get(track, part, i);
    if (cur >= 0 && (unsigned)cur != value) groove_tone_edit(track, part, i, (int)value - cur);
}
static void delay_set(unsigned value)
{
    uint8_t v[4]; groove_effects_get(v);
    if (groove_delay_synced(value) != groove_delay_synced(v[1])) groove_effects_edit(4, 1);
    effect_set(1, value);
}
static unsigned bass_has_drive(void) { return groove_source_type(GK_BASS_TRACK) == GROOVE_303; }
static void drive_set(unsigned bass, unsigned type, unsigned drum)
{
    if (bass_has_drive()) { tone_set(GK_BASS_TRACK, 0, 8, bass); tone_set(GK_BASS_TRACK, 0, 9, type); }
    if (groove_source_type(GK_DRUM_TRACK) == GROOVE_808)
        for (unsigned i = 0; i < 3; ++i) tone_set(GK_DRUM_TRACK, drum_drive[i][0], drum_drive[i][1], drum);
}
static void fx_apply(unsigned fx)
{
    if (fx_preset[fx] >= fx_count[fx]) return;
    if (fx == GK_FX_CHORUS) {
        const uint8_t *v = gk_choruses[fx_preset[fx]].v;
        struct gk_chorus c; gk_chorus_get(&c);
        c.rate = v[0]; c.depth = v[1]; c.mix = v[2]; c.delay = 18;
        if (chorus_mix_next <= 100) c.mix = chorus_mix_next;
        chorus_mix_next = 255;
        gk_chorus_set(&c);
        return;
    }
    if (fx >= GK_FX_ENGINE) {
        struct gk_master m; gk_master_get(&m);
        if (fx == GK_FX_COMP) {
            const struct gk_comp_preset *c = &gk_comps[fx_preset[fx]];
            m.threshold = c->threshold; m.ratio = c->ratio; m.attack = c->attack; m.release = c->release;
        } else {
            const struct gk_eq_preset *e = &gk_eqs[fx_preset[fx]];
            memcpy(m.eq_db, e->db, sizeof m.eq_db); memcpy(m.eq_f, e->f, sizeof m.eq_f);
        }
        gk_master_set(&m);
        return;
    }
    const uint8_t *v = fx_table[fx][fx_preset[fx]].v;
    if (fx == GK_FX_REVERB) { effect_set(0, v[0]); effect_set(3, v[1]); }
    else if (fx == GK_FX_DELAY) { delay_set(v[0]); effect_set(2, v[1]); }
    else drive_set(v[0], v[1], v[2]);
}
const char *gk_fx_preset_name(unsigned fx, unsigned i)
{
    if (fx >= GK_FX_PAGES || i >= fx_count[fx]) return "CUSTOM";
    return fx == GK_FX_COMP ? gk_comps[i].name : fx == GK_FX_CHORUS ? gk_choruses[i].name
         : fx >= GK_FX_ENGINE ? gk_eqs[i].name : fx_table[fx][i].name;
}
unsigned gk_fx_preset(unsigned fx) { return fx < GK_FX_PAGES ? fx_preset[fx] : GK_NONE; }
static void fx_choose(unsigned fx, unsigned preset, uint32_t now)
{
    if (fx >= GK_FX_PAGES || preset >= fx_count[fx]) return;
    if (fx == GK_FX_EQ_FREQ) fx = GK_FX_EQ;             /* one EQ preset for both pages */
    fx_preset[fx] = (uint8_t)preset; sound_pending |= 4U << fx; sound_ms = now; mark_dirty(now);
    if (fx == GK_FX_EQ) fx_preset[GK_FX_EQ_FREQ] = (uint8_t)preset;
}
void gk_fx_preset_step(unsigned fx, int delta)
{
    if (fx >= GK_FX_PAGES || !delta) return;
    int count = (int)fx_count[fx], cur = fx_preset[fx];
    int next = cur >= count ? (delta > 0 ? delta - 1 : count + delta) : cur + delta;
    fx_choose(fx, (unsigned)(next < 0 ? 0 : next >= count ? count - 1 : next), fm1_millis());
}
static void put_number(char out[8], int v);
/* "+3dB", "160Hz", "2.5k", "1.5:1", "0.3ms", "1.5s" */
static void put_db(char out[8], int v)
{
    char *o = out;
    if (v > 0) *o++ = '+'; else if (v < 0) { *o++ = '-'; v = -v; }
    put_number(o, v); strcat(out, "dB");
}
static void put_tenths(char out[8], unsigned v10, const char *unit)
{
    put_number(out, (int)(v10 / 10U));
    if (v10 % 10U) { size_t n = strlen(out); out[n] = '.'; out[n + 1] = (char)('0' + v10 % 10U); out[n + 2] = 0; }
    strcat(out, unit);
}
static void put_hz(char out[8], unsigned hz)
{
    if (hz < 1000) { put_number(out, (int)hz); strcat(out, "Hz"); }
    else put_tenths(out, (hz + 50U) / 100U, "k");
}
static void put_unit(char out[8], unsigned v, const char *unit) { put_number(out, (int)v); strcat(out, unit); }
static void master_view(unsigned fx, struct gk_fx_view *view)
{
    if (fx == GK_FX_CHORUS) {
        struct gk_chorus c; gk_chorus_get(&c);
        unsigned hz100 = c.rate * 5U; char *o = view->value[0];
        put_number(o, (int)(hz100 / 100U)); size_t n = strlen(o);
        o[n] = '.'; o[n + 1] = (char)('0' + hz100 / 10U % 10U); o[n + 2] = (char)('0' + hz100 % 10U); o[n + 3] = 0;
        strcat(o, "Hz");
        put_unit(view->value[1], c.depth, "%");
        if (c.mix) put_unit(view->value[2], c.mix, "%"); else strcpy(view->value[2], "OFF");
        put_unit(view->value[3], c.delay, "ms");
        return;
    }
    struct gk_master m; gk_master_get(&m);
    for (unsigned k = 0; k < 4; ++k) {
        char *o = view->value[k];
        if (fx == GK_FX_EQ) put_db(o, m.eq_db[k]);
        else if (fx == GK_FX_EQ_FREQ) {
            if (k == 3 && m.eq_f[3] >= GK_FREQ_STEPS - 1) strcpy(o, "OFF");
            else put_hz(o, gk_master_freq_hz(k, m.eq_f[k]));
        } else if (k == 0) put_db(o, m.threshold);
        else if (k == 1) { if (!m.ratio) strcpy(o, "OFF"); else { put_tenths(o, gk_master_ratio_x10(m.ratio), ":1"); } }
        else if (k == 2) put_tenths(o, gk_master_attack_ms10(m.attack), "ms");
        else { unsigned ms = gk_master_release_ms(m.release); if (ms >= 1000) put_tenths(o, ms / 100U, "s"); else { put_number(o, (int)ms); strcat(o, "ms"); } }
    }
}
unsigned gk_comp_reduction(void) { return gk_master_reduction_db(); }
static const char *const sync_names[] = {"1/32T", "1/32", "1/16T", "1/16", "1/8T", "1/16D", "1/8", "1/8D", "1/4"};
static void put_number(char out[8], int v)
{
    if (v < 0) { strcpy(out, "--"); return; }
    char b[8]; int n = 0; do b[n++] = (char)('0' + v % 10); while (v /= 10);
    int k = 0; while (n) out[k++] = b[--n]; out[k] = 0;
}
void gk_fx_view(unsigned fx, struct gk_fx_view *view)
{
    static const char *const labels[GK_FX_PAGES][4] = {
        {"SIZE", "RETURN", "DRUM SEND", "BASS SEND"}, {"TIME", "FEEDBACK", "DRUM SEND", "BASS SEND"},
        {"BASS DRIVE", "BASS TYPE", "DRUM DRIVE", "DRUM DIST"}, {"RATE", "DEPTH", "MIX", "DELAY"}, {"LOW", "LO MID", "HI MID", "HIGH"},
        {"LOW FREQ", "LO MID FREQ", "HI MID FREQ", "HI CUT"}, {"THRESHOLD", "RATIO", "ATTACK", "RELEASE"}};
    memset(view, 0, sizeof *view);
    if (fx >= GK_FX_PAGES) return;
    for (unsigned k = 0; k < 4; ++k) view->label[k] = labels[fx][k];
    if (fx >= GK_FX_ENGINE) { master_view(fx, view); return; }
    uint8_t e[4]; groove_effects_get(e);
    uint8_t ds[2], bs[2]; groove_sends_get(GK_DRUM_TRACK, ds); groove_sends_get(GK_BASS_TRACK, bs);
    if (fx == GK_FX_REVERB) {
        put_number(view->value[0], e[0]); put_number(view->value[1], e[3]);
        put_number(view->value[2], ds[0]); put_number(view->value[3], bs[0]);
    } else if (fx == GK_FX_DELAY) {
        if (groove_delay_synced(e[1])) strcpy(view->value[0], sync_names[e[1] - GROOVE_DELAY_SYNC]);
        else strcpy(view->value[0], "FREE");
        put_number(view->value[1], e[2]); put_number(view->value[2], ds[1]); put_number(view->value[3], bs[1]);
    } else {
        static const char *const types[] = {"OFF", "SOFT", "RAT"};
        int type = bass_has_drive() ? tone_get(GK_BASS_TRACK, 0, 9) : -1;
        put_number(view->value[0], bass_has_drive() ? tone_get(GK_BASS_TRACK, 0, 8) : -1);
        strcpy(view->value[1], type >= 0 && type < 3 ? types[type] : "--");
        int drum = groove_source_type(GK_DRUM_TRACK) == GROOVE_808 ? tone_get(GK_DRUM_TRACK, 0, 5) : -1;
        int dist = drum >= 0 ? tone_get(GK_DRUM_TRACK, 0, 6) : -1;
        put_number(view->value[2], drum);
        const fm1_param_t *q = drum >= 0 ? groove_tone_parameter(GK_DRUM_TRACK, 0, 6) : NULL;
        if (q && q->names && dist >= 0 && dist <= q->max) { strncpy(view->value[3], q->names[dist], 7); view->value[3][7] = 0; }
        else put_number(view->value[3], dist);
    }
}
void gk_fx_knob(unsigned fx, unsigned knob, int delta)
{
    if (!delta || fx >= GK_FX_PAGES || knob > 3) return;
    if (fx == GK_FX_CHORUS) {
        struct gk_chorus c; gk_chorus_get(&c);
        uint8_t *v = knob == 0 ? &c.rate : knob == 1 ? &c.depth : knob == 2 ? &c.mix : &c.delay;
        int x = *v + delta; *v = (uint8_t)(x < 0 ? 0 : x > 255 ? 255 : x);
        gk_chorus_set(&c);            /* clamps */
        fx_preset[GK_FX_CHORUS] = GK_NONE;
        mark_dirty(fm1_millis());
        return;
    }
    if (fx >= GK_FX_ENGINE) {
        struct gk_master m; gk_master_get(&m);
        if (fx == GK_FX_EQ) m.eq_db[knob] = (int8_t)(m.eq_db[knob] + delta);
        else if (fx == GK_FX_EQ_FREQ) { int f = m.eq_f[knob] + delta; m.eq_f[knob] = (uint8_t)(f < 0 ? 0 : f); }
        else if (knob == 0) m.threshold = (int8_t)(m.threshold + delta);
        else {
            uint8_t *v = knob == 1 ? &m.ratio : knob == 2 ? &m.attack : &m.release;
            int x = *v + delta; *v = (uint8_t)(x < 0 ? 0 : x);
        }
        gk_master_set(&m);            /* clamps */
        if (fx == GK_FX_COMP) fx_preset[GK_FX_COMP] = GK_NONE;
        else fx_preset[GK_FX_EQ] = fx_preset[GK_FX_EQ_FREQ] = GK_NONE;
        mark_dirty(fm1_millis());
        return;
    }
    if (fx == GK_FX_DRIVE) {
        if (knob < 2) { if (bass_has_drive()) groove_tone_edit(GK_BASS_TRACK, 0, 8U + knob, delta); }
        else if (groove_source_type(GK_DRUM_TRACK) == GROOVE_808)
            for (unsigned i = 0; i < 3; ++i)
                groove_tone_edit(GK_DRUM_TRACK, drum_drive[i][0], drum_drive[i][knob == 2 ? 1 : 2], delta);
    } else if (knob >= 2) groove_sends_edit(knob == 2 ? GK_DRUM_TRACK : GK_BASS_TRACK, fx, delta);
    else if (fx == GK_FX_REVERB) groove_effects_edit(knob ? 3 : 0, delta);
    else groove_effects_edit(knob ? 2 : 1, delta);
    fx_preset[fx] = GK_NONE;   /* edited: no longer the preset */
    mark_dirty(fm1_millis());
}

/* ------------------------------------------------------------- storage */
/* A song image: header, the 24 patterns, then these parts in order. Older
 * images stop after any part; the missing parts get their defaults. The
 * working song lives in two banks (written in turn); each song slot holds
 * one image. */
enum { GK_MAGIC = 0x31534b47U /* "GKS1" */, GK_BANK_BYTES = 2 * 4096 };
struct gk_record { uint32_t magic, sequence, bytes, crc; };
struct gk_sound_record {
    uint8_t bass, kit, fx[GK_FX_ENGINE], valid;           /* valid = 1: the snapshot below is set */
    uint8_t effects[4], drum_send[2], bass_send[2];
    uint8_t bass_drive, bass_type, drum_drive, drum_dist;
};
struct gk_master_record { struct gk_master m; uint8_t eq, comp, chorus, song_slot; };
struct gk_chorus_record { struct gk_chorus c; };
struct gk_name_record { char name[GK_NAME]; };
struct gk_extras {
    struct gk_sound_record snd;      /* without: the project's sounds */
    struct gk_master_record mr;      /* without: EQ FLAT, comp OFF */
    struct gk_chorus_record cr;      /* without: chorus OFF */
    struct gk_name_record nm;        /* without: no name */
};
enum { GK_EXTRA_PARTS = 5 };
static const uint16_t extra_sizes[GK_EXTRA_PARTS] = {
    0, sizeof(struct gk_sound_record), sizeof(struct gk_sound_record) + sizeof(struct gk_master_record),
    sizeof(struct gk_sound_record) + sizeof(struct gk_master_record) + sizeof(struct gk_chorus_record),
    sizeof(struct gk_extras)};
_Static_assert(sizeof(struct gk_extras) == sizeof(struct gk_sound_record) + sizeof(struct gk_master_record) +
               sizeof(struct gk_chorus_record) + sizeof(struct gk_name_record), "GK extras are packed");
_Static_assert(sizeof(struct gk_record) + sizeof store + sizeof(struct gk_extras) <= GK_BANK_BYTES,
               "GK song image fits two sectors");
static uint32_t saved_sequence, dirty_ms;
static struct gk_sound_record fx_saved;
static uint8_t dirty, storage_bank;
static int8_t storage_state;
static struct gk_pattern scratch[GK_SCENES][GK_SLOTS];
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
/* Reads and checks an image into scratch and *x. 0 = valid. */
static int image_read(uint32_t at, uint32_t *sequence, struct gk_extras *x)
{
    struct gk_record r;
    extras_defaults(x);
    if (fm1_flash_read(at, &r, sizeof r) || r.magic != GK_MAGIC || r.bytes < sizeof store) return -1;
    uint32_t extra = r.bytes - sizeof store; unsigned known = 0;
    for (unsigned i = 0; i < GK_EXTRA_PARTS; ++i) known |= extra == extra_sizes[i];
    if (!known) return -1;
    if (fm1_flash_read(at + sizeof r, scratch, sizeof scratch)) return -1;
    if (extra && fm1_flash_read(at + sizeof r + sizeof scratch, x, extra)) return -1;
    uint32_t crc = groove_crc32(~0U, scratch, sizeof scratch);
    if (extra) crc = groove_crc32(crc, x, extra);
    if (~crc != r.crc) return -1;
    x->nm.name[GK_NAME - 1] = 0;
    if (sequence) *sequence = r.sequence;
    return 0;
}
static int image_write(uint32_t at, uint32_t sequence, const struct gk_extras *x)
{
    struct gk_record rec = {GK_MAGIC, sequence, sizeof store + sizeof *x,
                            ~groove_crc32(groove_crc32(~0U, store, sizeof store), x, sizeof *x)};
    int r = fm1_flash_erase(at);
    if (!r) r = fm1_flash_erase(at + 4096);
    if (!r) r = fm1_flash_write(at + sizeof rec, store, sizeof store);
    if (!r) r = fm1_flash_write(at + sizeof rec + sizeof store, x, sizeof *x);
    if (!r) r = fm1_flash_write(at, &rec, sizeof rec); /* header last = commit */
    return r;
}
/* scratch and *x become the working song (RAM only). */
static void image_apply(const struct gk_extras *x)
{
    memcpy(store, scratch, sizeof store);
    for (unsigned sc = 0; sc < GK_SCENES; ++sc)
        for (unsigned sl = 0; sl < GK_SLOTS; ++sl)
            if (store[sc][sl].bars < 1 || store[sc][sl].bars > 4) pattern_clear(&store[sc][sl]);
    const struct gk_sound_record *snd = &x->snd;
    sound_bass = snd->bass < GK_BASS_PRESETS ? snd->bass : GK_NONE;
    sound_kit = (uint8_t)kit_from_web(snd->kit);
    for (unsigned f = 0; f < GK_FX_ENGINE; ++f) fx_preset[f] = snd->fx[f] < fx_count[f] ? snd->fx[f] : GK_NONE;
    fx_preset[GK_FX_EQ] = fx_preset[GK_FX_EQ_FREQ] = x->mr.eq < GK_EQ_PRESETS ? x->mr.eq : GK_NONE;
    fx_preset[GK_FX_COMP] = x->mr.comp < GK_COMP_PRESETS ? x->mr.comp : GK_NONE;
    fx_preset[GK_FX_CHORUS] = x->mr.chorus < GK_CHORUSES ? x->mr.chorus : GK_NONE;
    gk_master_set(&x->mr.m);          /* the master bus runs on every page, from boot */
    gk_chorus_set(&x->cr.c);
    memcpy(song_name, x->nm.name, sizeof song_name);
    song_slot = x->mr.song_slot < GK_SONGS ? x->mr.song_slot : GK_NONE;
    fx_saved = *snd;
}
/* The current song as image parts (engine FX read live while GK runs). */
static void current_extras(struct gk_extras *x)
{
    memset(x, 0, sizeof *x);
    struct gk_sound_record *snd = &x->snd;
    if (active) {
        snd->valid = 1;
        groove_effects_get(snd->effects);
        groove_sends_get(GK_DRUM_TRACK, snd->drum_send); groove_sends_get(GK_BASS_TRACK, snd->bass_send);
        int v = bass_has_drive() ? tone_get(GK_BASS_TRACK, 0, 8) : -1;
        snd->bass_drive = v < 0 ? 255 : (uint8_t)v;
        v = bass_has_drive() ? tone_get(GK_BASS_TRACK, 0, 9) : -1; snd->bass_type = v < 0 ? 255 : (uint8_t)v;
        v = groove_source_type(GK_DRUM_TRACK) == GROOVE_808 ? tone_get(GK_DRUM_TRACK, 0, 5) : -1;
        snd->drum_drive = v < 0 ? 255 : (uint8_t)v;
        v = groove_source_type(GK_DRUM_TRACK) == GROOVE_808 ? tone_get(GK_DRUM_TRACK, 0, 6) : -1;
        snd->drum_dist = v < 0 ? 255 : (uint8_t)v;
    } else *snd = fx_saved;
    snd->bass = sound_bass; snd->kit = (uint8_t)kit_to_web(sound_kit); memcpy(snd->fx, fx_preset, sizeof snd->fx);
    fx_saved = *snd;
    gk_master_get(&x->mr.m);
    x->mr.eq = fx_preset[GK_FX_EQ]; x->mr.comp = fx_preset[GK_FX_COMP]; x->mr.chorus = fx_preset[GK_FX_CHORUS];
    x->mr.song_slot = song_slot;
    gk_chorus_get(&x->cr.c);
    memcpy(x->nm.name, song_name, sizeof x->nm.name);
}
static void storage_load(void)
{
    storage_state = (int8_t)storage_free();
    if (storage_state) return;
    int best = -1;
    for (unsigned b = 0; b < 2; ++b) {
        static struct gk_extras x; uint32_t sequence;
        if (image_read(GROOVE_GK_OFFSET + b * GK_BANK_BYTES, &sequence, &x)) continue;
        if (best >= 0 && sequence <= saved_sequence) continue;
        image_apply(&x);
        saved_sequence = sequence; storage_bank = (uint8_t)b; best = (int)b;
    }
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

/* --------------------------------------------------------- song slots */
static uint32_t slot_at(unsigned n) { return GROOVE_GK_SONGS_OFFSET + n * GK_BANK_BYTES; }
static void slots_scan(void)
{
    slot_used = 0;
    if (storage_free()) return;
    for (unsigned i = 0; i < GK_SONGS; ++i) {
        static struct gk_extras x;
        memset(song_names[i], 0, GK_NAME);
        if (image_read(slot_at(i), NULL, &x)) continue;
        slot_used |= (uint8_t)(1U << i);
        memcpy(song_names[i], x.nm.name, GK_NAME);
        if (!song_names[i][0]) { memcpy(song_names[i], "SONG 1", 7); song_names[i][5] = (char)('1' + i); }
    }
}
const char *gk_song_name(void) { return song_name; }
const char *gk_song_slot_name(unsigned n) { return n < GK_SONGS && (slot_used >> n & 1U) ? song_names[n] : NULL; }
unsigned gk_song_slot(void) { return song_slot; }
static void sound_restore(void);
int gk_song_save(unsigned n)
{
    if (n >= GK_SONGS) return -2;
    struct groove_view v; groove_get_view(GK_DRUM_TRACK, 0, &v);
    if (v.playing || start_pending) return 1;          /* Flash writes wait for a stop, as for the working song */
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
int gk_song_load(unsigned n)
{
    if (n >= GK_SONGS) return -2;
    struct groove_view v; groove_get_view(GK_DRUM_TRACK, 0, &v);
    if (v.playing || start_pending) return 1;
    static struct gk_extras x;
    if (slot_used >> n & 1U) {
        if (image_read(slot_at(n), NULL, &x)) { slots_scan(); return -1; }
    } else {
        /* Empty slot: a new, empty song that keeps the current sounds and FX. */
        current_extras(&x);
        for (unsigned sc = 0; sc < GK_SCENES; ++sc)
            for (unsigned sl = 0; sl < GK_SLOTS; ++sl) pattern_clear(&scratch[sc][sl]);
        memset(x.nm.name, 0, sizeof x.nm.name);
    }
    image_apply(&x);
    scene = 0; slot = active_var = GK_V1; q_var = q_fill = q_outro = q_scene = GK_NONE;
    if (active) sound_restore();
    memset(engine_id, 255, sizeof engine_id);
    song_slot = (uint8_t)n;
    mark_dirty(fm1_millis());
    return 0;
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
static void ack(unsigned sc, unsigned sl, unsigned status)
{
    const uint8_t body[4] = {3, (uint8_t)sc, (uint8_t)sl, (uint8_t)status};
    reply(body, 4);
}
/* Decode a v1 dump body (after the command byte). 0 ok, 2 bad data. */
static int decode(const uint8_t *b, unsigned n)
{
    if (n < 8) return 2;
    unsigned sc = b[0], sl = b[1], grid = b[2], bars = b[3];
    if (sc >= GK_SCENES || sl >= GK_SLOTS || grid > 2 || bars < 1 || bars > 4) return 2;
    static const uint8_t per_bar[3] = {16, 24, 12};
    unsigned spb = per_bar[grid], len = bars * spb, k = 4;
    unsigned hits = (unsigned)b[k] << 7 | b[k + 1]; k += 2;
    if (k + hits * 5U + 2U > n) return 2;
    static struct gk_pattern p;
    pattern_clear(&p); p.bars = (uint8_t)bars;
    /* Triplet grids the FM1 can play are kept; others move to the nearest 1/16. */
    unsigned native = gk_grid_valid(grid, bars), quantized = 0;
    p.grid = (uint8_t)(native ? grid : 0U);
    unsigned room = native ? len : bars * 16U;
#define GK_POS(i) (native ? (i) : ((i) * 16U + spb / 2U) / spb)
    for (unsigned h = 0; h < hits; ++h, k += 5) {
        unsigned lane = b[k], step = b[k + 1];
        uint32_t v = (uint32_t)b[k + 2] << 14 | (uint32_t)b[k + 3] << 7 | b[k + 4];
        if (lane >= GK_LANES || step >= len || !(v & 1U)) continue;
        unsigned at = GK_POS(step);
        if (at >= room) at = room - 1U;
        quantized |= !native;
        unsigned vel = (v >> 12) & 127U, accent = (v >> 1) & 1U;
        if (!vel) vel = accent ? 127U : 92U;
        if (accent) vel = 127U;
        p.drum[at] |= (uint8_t)(1U << lane);
        if (vel > p.dvel[at]) p.dvel[at] = (uint8_t)vel;
    }
    unsigned notes = (unsigned)b[k] << 7 | b[k + 1]; k += 2;
    if (k + notes * 5U != n) return 2;
    for (unsigned h = 0; h < notes; ++h, k += 5) {
        unsigned step = b[k], note = b[k + 1], flags = b[k + 2], length = b[k + 3], vel = b[k + 4];
        if (step >= len || !note) continue;
        unsigned at = GK_POS(step);
        if (at >= room || p.note[at]) continue;
        unsigned steps = native ? length : (length * 16U + spb / 2U) / spb;
        if (steps < 1) steps = 1;
        if (steps > 64) steps = 64;
        p.note[at] = (uint8_t)note;
        p.bvel[at] = (uint8_t)vel;
        p.bflag[at] = (uint8_t)((flags & 3U) | ((steps - 1U) << 2));
    }
#undef GK_POS
    store[sc][sl] = p;
    for (unsigned i = 0; i < GK_STEPS; ++i)
        if (engine_id[i] == id_of(sc, sl)) engine_id[i] = 255; /* reload if it is playing */
    rx_scene = (uint8_t)sc; rx_slot = (uint8_t)sl; rx_ms = fm1_millis(); rx_quantized = (uint8_t)quantized;
    dirty = 1; dirty_ms = rx_ms;
    return 0;
}
/* Encode a slot as a v1 dump body (without the command byte). */
static unsigned encode(unsigned sc, unsigned sl, uint8_t *out, unsigned capacity)
{
    const struct gk_pattern *p = &store[sc][sl];
    unsigned len = steps_of(p), k = 0, hits = 0, notes = 0;
    for (unsigned i = 0; i < len; ++i) {
        for (unsigned l = 0; l < GK_LANES; ++l) hits += (p->drum[i] >> l) & 1U;
        notes += p->note[i] != 0;
    }
    if (6U + hits * 5U + 2U + notes * 5U > capacity) return 0;
    out[k++] = (uint8_t)sc; out[k++] = (uint8_t)sl;
    out[k++] = gk_grid_valid(p->grid, p->bars) ? p->grid : 0; out[k++] = p->bars;
    out[k++] = (uint8_t)(hits >> 7); out[k++] = (uint8_t)(hits & 127U);
    for (unsigned i = 0; i < len; ++i)
        for (unsigned l = 0; l < GK_LANES; ++l)
            if ((p->drum[i] >> l) & 1U) {
                uint32_t v = 1U | (uint32_t)(p->dvel[i] & 127U) << 12;
                out[k++] = (uint8_t)l; out[k++] = (uint8_t)i;
                out[k++] = (uint8_t)(v >> 14 & 127U); out[k++] = (uint8_t)(v >> 7 & 127U); out[k++] = (uint8_t)(v & 127U);
            }
    out[k++] = (uint8_t)(notes >> 7); out[k++] = (uint8_t)(notes & 127U);
    for (unsigned i = 0; i < len; ++i)
        if (p->note[i]) {
            out[k++] = (uint8_t)i; out[k++] = p->note[i]; out[k++] = p->bflag[i] & 3U;
            out[k++] = (uint8_t)((p->bflag[i] >> 2) + 1U); out[k++] = p->bvel[i] & 127U;
        }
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
        /* Sound: 05 bass kit (127 = unchanged). ACK: 03 127 127 status. */
        /* Optional: reverb, delay and drive presets (127 = unchanged). */
        unsigned bass = body[1], kit = body[2];
        unsigned bad = (bass != 127 && bass >= GK_BASS_PRESETS) || (kit != 127 && kit >= GK_WEB_KITS);
        for (unsigned f = 0; f < GK_FX_ENGINE && 3 + f < count; ++f)
            if (body[3 + f] != 127 && body[3 + f] >= fx_count[f]) bad = 1;
        if (!bad) {
            sound_choose(bass == 127 ? GK_NONE : bass, kit == 127 ? GK_NONE : kit_from_web(kit), fm1_millis());
            for (unsigned f = 0; f < GK_FX_ENGINE && 3 + f < count; ++f)
                if (body[3 + f] != 127) fx_choose(f, body[3 + f], fm1_millis());
            /* Optional: drum reverb, drum delay, bass reverb, bass delay sends (0..15). */
            for (unsigned i = 0; i < 4 && 6 + i < count; ++i)
                if (body[6 + i] <= 15) send_set(i < 2 ? GK_DRUM_TRACK : GK_BASS_TRACK, i & 1U, body[6 + i]);
            /* Optional: chorus preset (0 OFF, 1.. the web app's list + 1) and mix 0..100. */
            if (11 < count && body[11] <= 100) chorus_mix_next = body[11];
            if (10 < count && body[10] < GK_CHORUSES) fx_choose(GK_FX_CHORUS, body[10], fm1_millis());
            else if (11 < count && body[11] <= 100) {
                struct gk_chorus c; gk_chorus_get(&c); c.mix = body[11]; chorus_mix_next = 255;
                gk_chorus_set(&c); mark_dirty(fm1_millis());
            }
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
        uint8_t ds[2], bs[2], m[12];
        groove_sends_get(GK_DRUM_TRACK, ds); groove_sends_get(GK_BASS_TRACK, bs);
        struct gk_chorus c; gk_chorus_get(&c);
        m[0] = 5; m[1] = sound_bass < 127 ? sound_bass : 127; m[2] = sound_kit < GK_KITS ? (uint8_t)kit_to_web(sound_kit) : 127;
        for (unsigned f = 0; f < GK_FX_ENGINE; ++f) m[3 + f] = fx_preset[f] < 127 ? fx_preset[f] : 127;
        m[6] = ds[0]; m[7] = ds[1]; m[8] = bs[0]; m[9] = bs[1];
        m[10] = fx_preset[GK_FX_CHORUS] < 127 ? fx_preset[GK_FX_CHORUS] : 127; m[11] = c.mix;
        reply(m, 12);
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
    active = scene = was_playing = start_pending = 0;
    slot = active_var = GK_V1; cur_scene = 0; cur_slot = GK_V1;
    q_var = q_fill = q_outro = q_scene = GK_NONE;
    memset(engine_id, 255, sizeof engine_id);
    cur_len = 16; last_step = 0; dirty = 0; storage_bank = 1; saved_sequence = 0;
    incoming.length = 0; part_next = 0;
    slots_scan();
    storage_load();
}
/* The working song's sounds and FX onto the engines (GK page active). */
static void sound_restore(void)
{
    bass_apply(); kit_apply();
    if (fx_saved.valid) {
        const struct gk_sound_record *f = &fx_saved;
        effect_set(0, f->effects[0]); delay_set(f->effects[1]); effect_set(2, f->effects[2]); effect_set(3, f->effects[3]);
        for (unsigned i = 0; i < 2; ++i) { send_set(GK_DRUM_TRACK, i, f->drum_send[i]); send_set(GK_BASS_TRACK, i, f->bass_send[i]); }
        if (f->bass_drive != 255 && bass_has_drive()) { tone_set(GK_BASS_TRACK, 0, 8, f->bass_drive); tone_set(GK_BASS_TRACK, 0, 9, f->bass_type); }
        if (f->drum_drive != 255 && groove_source_type(GK_DRUM_TRACK) == GROOVE_808)
            for (unsigned i = 0; i < 3; ++i) {
                tone_set(GK_DRUM_TRACK, drum_drive[i][0], drum_drive[i][1], f->drum_drive);
                tone_set(GK_DRUM_TRACK, drum_drive[i][0], drum_drive[i][2], f->drum_dist);
            }
    } else for (unsigned f = 0; f < GK_FX_ENGINE; ++f) fx_apply(f);
    map_lanes();
}
/* GK's hold on the FM1: bass on track 1, drums on track 8, tracks 2-7 Off,
 * and GK's own kit, bass and FX. Also redone after a project or preset load,
 * which would otherwise put its own sounds (a chip synth, say) on GK's tracks. */
static uint32_t project_seen;
static void takeover(void)
{
    unsigned bass = groove_source_type(GK_BASS_TRACK);
    if (bass == GROOVE_808 || bass == GROOVE_SAMPLE) (void)groove_source_set(GK_BASS_TRACK, GROOVE_303);
    if (!groove_pad_count(GK_DRUM_TRACK)) (void)groove_source_set(GK_DRUM_TRACK, GROOVE_808);
    /* GK only uses 2 tracks. Tracks 2-7 are switched Off (as on the official
     * track settings page), which releases their engines, voices and DSP time.
     * The setting is saved with the session. The official pages hide Off tracks,
     * and GK keeps the bass and drum tracks on. */
    for (unsigned t = 0; t < GROOVE_TRACKS; ++t) {
        if (t == GK_BASS_TRACK || t == GK_DRUM_TRACK) {
            if (groove_track_role(t) == GROOVE_TRACK_OFF) (void)groove_settings_track(t, 0, -(int)GROOVE_TRACK_OFF);
            continue;
        }
        if (groove_track_role(t) != GROOVE_TRACK_OFF) (void)groove_settings_track(t, 0, GROOVE_TRACK_OFF);
    }
    sound_restore();
    memset(engine_id, 255, sizeof engine_id);
    project_seen = groove_project_revision();
}
void gk_enter(void)
{
    if (active) return;
    takeover();
    struct groove_view v; groove_get_view(GK_DRUM_TRACK, 0, &v);
    if (!v.playing) {
        cur_scene = scene; cur_slot = active_var; cur_len = (uint8_t)length_of(scene, active_var);
        last_step = 0; load(scene, active_var, 1); request_length(cur_len);
    }
    active = 1;
}
void gk_poll(uint32_t now)
{
    sysex_poll();
    /* Master-bus presets (chorus, EQ, comp) work on every page. */
    unsigned master_bits = ~0U << (2U + GK_FX_ENGINE);
    if ((sound_pending & master_bits) && now - sound_ms >= 150U) {
        for (unsigned f = GK_FX_ENGINE; f < GK_FX_PAGES; ++f) if (sound_pending & (4U << f)) fx_apply(f);
        sound_pending &= ~master_bits;
    }
    gk_master_poll();
    if (!active) return;
    /* A project or preset was loaded on the official pages: take tracks 1 and 8 back. */
    if (groove_project_revision() != project_seen) takeover();
    /* A new sample bank arrived (or was erased): choose sampler or 808 again. */
    static unsigned bank_seen = ~0U;
    unsigned bank = groove_samples_status() == 2 ? groove_samples_size() ^ groove_samples_groups() << 24 : 0U;
    if (bank != bank_seen) { if (bank_seen != ~0U) { sound_pending |= 2U; sound_ms = now - 150U; } bank_seen = bank; }
    /* Sound changes wait until the knob rests, then rebuild the engine sound. */
    if (sound_pending && now - sound_ms >= 150U) {
        if (sound_pending & 1U) bass_apply();
        if (sound_pending & 2U) { kit_apply(); memset(engine_id, 255, sizeof engine_id); }
        /* A new kit or bass resets drive: put the drive preset back. */
        if (sound_pending & 3U) sound_pending |= 4U << GK_FX_DRIVE;
        for (unsigned f = 0; f < GK_FX_PAGES; ++f) if (sound_pending & (4U << f)) fx_apply(f);
        sound_pending = 0;
        project_seen = groove_project_revision();   /* GK's own sound changes are not a project load */
    }
    struct groove_view v;
    groove_get_view(GK_DRUM_TRACK, 0, &v);
    if (!v.playing) {
        if (was_playing) stop_state();
        if (!start_pending) {
            /* Stopped: the engine shows the slot PLAY will start. */
            if (cur_scene != scene || cur_slot != active_var || engine_id[0] == 255 ||
                engine_id[0] != id_of(scene, active_var)) {
                cur_scene = scene; cur_slot = active_var; cur_len = (uint8_t)length_of(scene, active_var);
                last_step = 0; load(scene, active_var, 1); request_length(cur_len);
            }
            tempo_of(cur_scene, cur_slot);
        }
        if (dirty && now - dirty_ms >= 1500U) storage_save();
        return;
    }
    if (!was_playing) { was_playing = 1; start_pending = 0; last_step = v.play_step; }
    unsigned step = v.play_step;
    if (step < last_step) {
        /* Loop start: the planned pattern now plays. */
        last_step = (uint8_t)step;
        arrive();
        if (cur_slot == GK_SILENT) { (void)transport(0xfc); return; }
        load(cur_scene, cur_slot, 1);
    }
    last_step = (uint8_t)step;
    plan();
    if (plan_slot == GK_SILENT) {
        /* After an outro nothing plays: blank the cells behind the playhead. */
        static const struct groove_step none[GK_STEPS];
        unsigned upto = step + 1U;
        for (unsigned i = 0; i < upto && i < GK_STEPS; ++i)
            if (engine_id[i] != 254) {
                groove_sequence_replace(GK_DRUM_TRACK, i, none, 1);
                groove_sequence_replace(GK_BASS_TRACK, i, none, 1);
                engine_id[i] = 254;
            }
        return;
    }
    load(plan_scene, plan_slot, 0);
    request_length(length_of(plan_scene, plan_slot));
}
int gk_play_toggle(void)
{
    struct groove_view v;
    groove_get_view(GK_DRUM_TRACK, 0, &v);
    if (v.playing || start_pending) { start_pending = 0; return transport(0xfc); }
    return start(active_var);
}
int gk_pad(unsigned pad)
{
    if (pad >= 16) return 0;
    struct groove_view v;
    groove_get_view(GK_DRUM_TRACK, 0, &v);
    unsigned running = v.playing || start_pending;
    if (pad == GK_PAD_MUTE_BASS) { groove_mix_toggle(GK_BASS_TRACK, 0); return 0; }
    if (pad == GK_PAD_MUTE_DRUMS) { groove_mix_toggle(GK_DRUM_TRACK, 0); return 0; }
    if (pad == GK_PAD_SCENE1 || pad == GK_PAD_SCENE2) {
        unsigned s = pad - GK_PAD_SCENE1;
        if (running) q_scene = s == scene ? GK_NONE : (uint8_t)s;
        else scene = (uint8_t)s;
        return 0;
    }
    unsigned sl = pad_slot[pad];
    if (!running) {
        if (is_var(sl)) active_var = (uint8_t)sl;
        return start(sl);
    }
    if (is_var(sl)) q_var = sl == active_var && slot == sl ? GK_NONE : (uint8_t)sl;
    else if (is_outro(sl)) q_outro = (uint8_t)sl;
    else q_fill = (uint8_t)sl;
    return 0;
}
void gk_status_read(struct gk_status *s)
{
    memset(s, 0, sizeof *s);
    struct groove_view v;
    groove_get_view(GK_DRUM_TRACK, 0, &v);
    s->active = active; s->playing = v.playing; s->scene = scene; s->slot = v.playing ? slot : active_var;
    s->active_var = active_var; s->q_var = q_var; s->q_fill = q_fill; s->q_outro = q_outro; s->q_scene = q_scene;
    s->planned_scene = plan_scene; s->planned_slot = v.playing ? plan_slot : GK_NONE;
    /* Musical position, in sixteenths: a triplet pattern runs on a faster or
     * slower engine loop (see layout_of), so scale it back. */
    const struct gk_pattern *pat = v.playing ? pattern_of(cur_scene, cur_slot) : pattern_of(scene, active_var);
    unsigned len16 = pat && pat->bars >= 1 && pat->bars <= 4 ? pat->bars * 16U : 16U;
    s->length = (uint8_t)len16;
    if (v.playing && pat) { struct layout l = layout_of(pat); s->step = (uint8_t)((v.play_step % l.copy) * len16 / l.copy); }
    s->muted_drums = v.muted;
    groove_get_view(GK_BASS_TRACK, 0, &v);
    s->muted_bass = v.muted;
    for (unsigned sc = 0; sc < GK_SCENES; ++sc)
        for (unsigned sl = 0; sl < GK_SLOTS; ++sl)
            if (!pattern_empty(&store[sc][sl])) s->content[sc] |= (uint16_t)(1U << sl);
    s->rx_scene = rx_scene; s->rx_slot = rx_slot; s->rx_ms = rx_ms; s->rx_quantized = rx_quantized;
    s->storage = storage_state ? storage_state : dirty ? 1 : 0;
    s->bass = sound_bass; s->kit = sound_kit; s->sound_ms = sound_ms;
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

#ifdef FM1_OPEN_WEB
/* Browser simulator test hook: slot | playing<<4 | scene<<5 | step<<8 | planned slot<<16 | q_var<<20 | q_fill<<24 (4 bits each, 15 = none). */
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
/* Tempo: engine BPM | musical BPM<<9 | swing<<18 | engine loop length<<25 (length/16 - 1 in 2 bits). */
__attribute__((export_name("sim_gk_tempo"))) uint32_t sim_gk_tempo(void)
{
    struct groove_view v;
    groove_get_view(GK_DRUM_TRACK, 0, &v);
    return v.tempo | (uint32_t)gk_tempo() << 9 | (uint32_t)groove_sequence_setting(0) << 18 |
           (uint32_t)((v.sequence_length / 16U - 1U) & 3U) << 25;
}
/* Engine cell: note | velocity<<8 | drums/flags<<16. */
__attribute__((export_name("sim_gk_cell"))) uint32_t sim_gk_cell(unsigned track, unsigned step)
{
    struct groove_view v;
    groove_get_view(track, step, &v);
    return v.step.note | (uint32_t)v.step.velocity << 8 | (uint32_t)v.step.drums << 16;
}
__attribute__((export_name("sim_gk_lanes"))) uint32_t sim_gk_lanes(void)
{
    uint32_t r = 0;
    for (unsigned l = 0; l < GK_LANES; ++l) r |= (uint32_t)(lane_pad[l] & 15) << (l * 4);
    return r;
}
__attribute__((export_name("sim_gk_sound"))) uint32_t sim_gk_sound(void)
{
    uint8_t patch[156] = {0};
    (void)groove_fm_copy(GK_BASS_TRACK, patch, NULL);
    return sound_bass | (uint32_t)sound_kit << 8 | (uint32_t)groove_source_type(GK_BASS_TRACK) << 16 |
           (uint32_t)(patch[145] & 127U) << 24;
}
__attribute__((export_name("sim_gk_tone_edit"))) unsigned sim_gk_tone_edit(unsigned track, unsigned part, unsigned i, int delta)
{
    groove_tone_edit(track, part, i, delta);
    uint8_t v[GROOVE_TONE_PARAMS] = {0}; int r = groove_tone_copy(track, part, v);
    return v[i] | (unsigned)(r & 255) << 8;
}
/* Track roles, 2 bits per track (0 normal, 1 play, 2 off). */
/* Names of the 8 sample pads bound now, "|"-separated. */
__attribute__((export_name("sim_gk_pads"))) const char *sim_gk_pads(void)
{
    static char t[160]; t[0] = 0;
    for (unsigned i = 0; i < 8; ++i) { const char *n = groove_samples_name(i); strcat(t, n ? n : "-"); strcat(t, "|"); }
    return t;
}
/* Drum source | bass source<<8 | project revision (low 16 bits)<<16. */
__attribute__((export_name("sim_gk_sources"))) uint32_t sim_gk_sources(void)
{
    return groove_source_type(GK_DRUM_TRACK) | (uint32_t)groove_source_type(GK_BASS_TRACK) << 8 |
           (groove_project_revision() & 0xffffU) << 16;
}
__attribute__((export_name("sim_gk_roles"))) uint32_t sim_gk_roles(void)
{
    uint32_t r = 0;
    for (unsigned t = 0; t < GROOVE_TRACKS; ++t) r |= (uint32_t)groove_track_role(t) << (t * 2);
    return r;
}
/* Tone parameter dump for a source type on a track (dev aid). */
static char sim_text[8192];
static size_t put_s(size_t k, const char *t) { while (*t && k < sizeof sim_text - 1) sim_text[k++] = *t++; sim_text[k] = 0; return k; }
static size_t put_u(size_t k, unsigned v) { char b[12]; int n = 0; do b[n++] = (char)('0' + v % 10); while (v /= 10); while (n) { char c[2] = {b[--n], 0}; k = put_s(k, c); } return k; }
__attribute__((export_name("sim_gk_tones"))) const char *sim_gk_tones(unsigned track, unsigned type)
{
    if (type < GROOVE_SOURCES) (void)groove_source_set(track, type);
    size_t k = 0; sim_text[0] = 0;
    unsigned parts = groove_pad_count(track) ? groove_pad_count(track) + 1 : 1;
    for (unsigned part = 0; part < parts && part < 12; ++part)
        for (unsigned i = 0; i < groove_tone_count(track, part); ++i) {
            const fm1_param_t *q = groove_tone_parameter(track, part, i);
            uint8_t v[GROOVE_TONE_PARAMS]; groove_tone_copy(track, part, v);
            if (!q || k > sizeof sim_text - 80) continue;
            k = put_u(k, part); k = put_s(k, "."); k = put_u(k, i); k = put_s(k, " "); k = put_s(k, q->name);
            k = put_s(k, " max"); k = put_u(k, q->max); k = put_s(k, " def"); k = put_u(k, q->def);
            k = put_s(k, " cur"); k = put_u(k, v[i]);
            if (q->names) k = put_s(put_s(k, " "), q->names[0]);
            k = put_s(k, "|");
        }
    return sim_text;
}
/* "PRESET|v0|v1|v2|v3|GR" for an FX page. */
__attribute__((export_name("sim_gk_fx"))) const char *sim_gk_fx(unsigned fx)
{
    struct gk_fx_view view; gk_fx_view(fx, &view);
    size_t k = put_s(0, gk_fx_preset_name(fx, gk_fx_preset(fx)));
    for (unsigned i = 0; i < 4; ++i) k = put_s(put_s(k, "|"), view.value[i]);
    k = put_u(put_s(k, "|"), gk_comp_reduction());
    return sim_text;
}
/* "name|slot|n0|n1|...|n7" (empty slots: -). */
__attribute__((export_name("sim_gk_songs"))) const char *sim_gk_songs(void)
{
    size_t k = put_s(0, song_name); k = put_u(put_s(k, "|"), song_slot);
    for (unsigned i = 0; i < GK_SONGS; ++i) { const char *n = gk_song_slot_name(i); k = put_s(put_s(k, "|"), n ? n : "-"); }
    return sim_text;
}
#endif

/* SPDX-License-Identifier: GPL-3.0-only WITH GPL-3.0-linking-exception */
#include "instrument.h"
#include "fm_patch.h"
#include "version.h"
#include "fm1_engine_control.h"
#include "gk.h"
#include "gke.h"
#include <string.h>
enum {
    BACK = 0x0000,
    PANEL = 0x18e3,
    TEXT = 0xef5d,
    ACCENT = 0x07ff,
    DIM = 0x738e,
    GREEN = 0x07e0,
    AMBER = 0xfd20
};
enum { GK_PINK = 0xfb56, GK_VIOLET = 0xa2df, GK_YELLOW = 0xffe0, GK_BLUE = 0x3bdf, GK_ORANGE = 0xfbe0 };   /* GK pad colours */
/* Five columns per glyph, bit 0 at the top. Digits followed by uppercase. */
static const uint8_t font[36][5] = {
    {0x3e, 0x51, 0x49, 0x45, 0x3e}, {0, 0x42, 0x7f, 0x40, 0},       {0x42, 0x61, 0x51, 0x49, 0x46},
    {0x21, 0x41, 0x45, 0x4b, 0x31}, {0x18, 0x14, 0x12, 0x7f, 0x10}, {0x27, 0x45, 0x45, 0x45, 0x39},
    {0x3c, 0x4a, 0x49, 0x49, 0x30}, {0x01, 0x71, 0x09, 0x05, 0x03}, {0x36, 0x49, 0x49, 0x49, 0x36},
    {0x06, 0x49, 0x49, 0x29, 0x1e}, {0x7e, 0x11, 0x11, 0x11, 0x7e}, {0x7f, 0x49, 0x49, 0x49, 0x36},
    {0x3e, 0x41, 0x41, 0x41, 0x22}, {0x7f, 0x41, 0x41, 0x22, 0x1c}, {0x7f, 0x49, 0x49, 0x49, 0x41},
    {0x7f, 0x09, 0x09, 0x09, 0x01}, {0x3e, 0x41, 0x49, 0x49, 0x7a}, {0x7f, 0x08, 0x08, 0x08, 0x7f},
    {0, 0x41, 0x7f, 0x41, 0},       {0x20, 0x40, 0x41, 0x3f, 0x01}, {0x7f, 0x08, 0x14, 0x22, 0x41},
    {0x7f, 0x40, 0x40, 0x40, 0x40}, {0x7f, 0x02, 0x0c, 0x02, 0x7f}, {0x7f, 0x04, 0x08, 0x10, 0x7f},
    {0x3e, 0x41, 0x41, 0x41, 0x3e}, {0x7f, 0x09, 0x09, 0x09, 0x06}, {0x3e, 0x41, 0x51, 0x21, 0x5e},
    {0x7f, 0x09, 0x19, 0x29, 0x46}, {0x46, 0x49, 0x49, 0x49, 0x31}, {0x01, 0x01, 0x7f, 0x01, 0x01},
    {0x3f, 0x40, 0x40, 0x40, 0x3f}, {0x1f, 0x20, 0x40, 0x20, 0x1f}, {0x3f, 0x40, 0x38, 0x40, 0x3f},
    {0x63, 0x14, 0x08, 0x14, 0x63}, {0x07, 0x08, 0x70, 0x08, 0x07}, {0x61, 0x51, 0x49, 0x45, 0x43}};
/* Compose the final pixels before touching the LCD. Sixteen rows cost 7,680
 * bytes; unchanged bands and unchanged horizontal margins are not transferred.
 * A page change never exposes the temporary background clear on the panel. */
enum { PAINT_ROWS = 16, PAINT_BANDS = FM1_SCREEN_HEIGHT / PAINT_ROWS };
_Static_assert(FM1_SCREEN_WIDTH * PAINT_ROWS <= FM1_SCREEN_DMA_PIXELS, "LCD band capacity");
static uint16_t paint_pixels[FM1_SCREEN_WIDTH * PAINT_ROWS];
static uint8_t paint_left[PAINT_BANDS], paint_right[PAINT_BANDS];
static unsigned paint_rendering, paint_top, paint_next, paint_x, paint_end;
static uint32_t paint_priority;
static struct fm1_ble_status frame_ble;
static struct fm1_bluetooth_status frame_radio;
static unsigned frame_radio_flags, frame_radio_role;
static void paint_mark(unsigned x, unsigned y, unsigned w, unsigned h)
{
    for (unsigned b = y / PAINT_ROWS; b <= (y + h - 1) / PAINT_ROWS; ++b) {
        paint_priority |= 1U << b;
        if (x < paint_left[b]) paint_left[b] = (uint8_t)x;
        if (x + w > paint_right[b]) paint_right[b] = (uint8_t)(x + w);
    }
}
/* GK pages other than HOME draw their body gk_dy rows higher (into the header's free
 * kit / bass lines); rows from gk_foot down (the hint lines) stay where they are. */
static unsigned gk_dy, gk_foot = FM1_SCREEN_HEIGHT;
/* GK FX pages: the black background drawn charcoal instead (0 = off). */
static uint16_t gk_back;
static void paint_rect(unsigned x, unsigned y, unsigned w, unsigned h, uint16_t color);
static __attribute__((noinline)) void paint_fill(unsigned x, unsigned y, unsigned w, unsigned h, uint16_t color)
{
    if (gk_dy && y < gk_foot && h) {
        if (y + h <= gk_foot) y -= gk_dy;
        else if (color == BACK) { y -= gk_dy; h += gk_dy; }   /* a clear also clears the gap above the hints */
        else { unsigned top = gk_foot - y; paint_rect(x, y - gk_dy, w, top, color); y = gk_foot; h -= top; }
    }
    paint_rect(x, y, w, h, color);
}
/* Many LCD pages share this bounded fill; keep a single native copy. */
static __attribute__((noinline)) void paint_rect(unsigned x, unsigned y, unsigned w, unsigned h, uint16_t color)
{
    if (!color && gk_back) color = gk_back;
    if (!w || !h || x >= FM1_SCREEN_WIDTH || y >= FM1_SCREEN_HEIGHT) return;
    if (w > FM1_SCREEN_WIDTH - x) w = FM1_SCREEN_WIDTH - x;
    if (h > FM1_SCREEN_HEIGHT - y) h = FM1_SCREEN_HEIGHT - y;
    if (!paint_rendering) { paint_mark(x, y, w, h); return; }
    if (x >= paint_end || x + w <= paint_x) return;
    unsigned right = x + w < paint_end ? x + w : paint_end;
    if (x < paint_x) x = paint_x;
    unsigned first = y < paint_top ? paint_top : y;
    unsigned end = y + h < paint_top + PAINT_ROWS ? y + h : paint_top + PAINT_ROWS;
    for (unsigned row = first; row < end; ++row)
        for (unsigned col = x; col < right; ++col)
            paint_pixels[(row - paint_top) * (paint_end - paint_x) + col - paint_x] = color;
}
static const uint8_t punctuation[][6] = {
    {45,8,8,8,8,8}, {47,0x60,0x18,6,1,0}, {43,8,8,0x3e,8,8},
    {35,0x14,0x7f,0x14,0x7f,0x14}, {37,0x63,0x13,8,0x64,0x63},
    {62,0x41,0x22,0x14,8,0}, {63,2,1,0x51,9,6},
    {33,0,0,0x5f,0,0}, {34,0,7,0,7,0}, {36,0x24,0x2a,0x7f,0x2a,0x12},
    {38,0x36,0x49,0x55,0x22,0x50}, {39,0,5,3,0,0}, {40,0,0x1c,0x22,0x41,0},
    {41,0,0x41,0x22,0x1c,0}, {42,0x14,8,0x3e,8,0x14}, {44,0,0x50,0x30,0,0},
    {46,0,0x60,0x60,0,0}, {58,0,0x36,0x36,0,0}, {59,0,0x56,0x36,0,0},
    {60,8,0x14,0x22,0x41,0}, {61,0x14,0x14,0x14,0x14,0x14},
    {64,0x32,0x49,0x79,0x41,0x3e}, {91,0,0x7f,0x41,0x41,0},
    {92,1,6,0x18,0x60,0}, {93,0,0x41,0x41,0x7f,0}, {94,4,2,1,2,4},
    {95,0x40,0x40,0x40,0x40,0x40}, {96,0,1,2,4,0}, {123,0,8,0x36,0x41,0},
    {124,0,0,0x7f,0,0}, {125,0,0x41,0x36,8,0}, {126,8,4,8,0x10,8}
};
enum { TEXT_MID = 5 };
static void text(unsigned x, unsigned y, const char *s, unsigned scale, uint16_t color,
                 uint16_t background)
{
    /* scale TEXT_MID: one and a half (9 x 11 cells), between sizes 1 and 2. */
    unsigned num = scale == TEXT_MID ? 2U : 1U, den = scale == TEXT_MID ? 3U : scale;
    unsigned w = scale == TEXT_MID ? 9U : 6U * scale, h = scale == TEXT_MID ? 11U : 7U * scale;
    if (!background && gk_back) background = gk_back;
    if (gk_dy && y < gk_foot) y -= gk_dy;
    if (!s || !scale || (scale > 4 && scale != TEXT_MID) || x >= FM1_SCREEN_WIDTH ||
        y >= FM1_SCREEN_HEIGHT || h > FM1_SCREEN_HEIGHT - y) return;
    if (paint_rendering && (y >= paint_top + PAINT_ROWS || y + h <= paint_top)) return;
    if (!paint_rendering) {
        unsigned n = (unsigned)strlen(s), available = (FM1_SCREEN_WIDTH - x) / w;
        if (n > available) n = available;
        if (n) paint_mark(x, y, n * w, h);
        return;
    }
    for (; *s && x + w <= FM1_SCREEN_WIDTH; ++s, x += w) {
        if (x >= paint_end) break;
        if (x + w <= paint_x) continue;
        char letter = *s >= 'a' && *s <= 'z' ? (char)(*s - 'a' + 'A') : *s;
        static const uint8_t blank[5] = {0};
        const uint8_t *shape = blank;
        if (*s >= '0' && *s <= '9')
            shape = font[*s - '0'];
        else if (letter >= 'A' && letter <= 'Z')
            shape = font[10 + letter - 'A'];
        else if (*s != ' ')
            for (unsigned i = 0; i < sizeof punctuation / sizeof punctuation[0]; ++i)
                if ((uint8_t)*s == punctuation[i][0]) {
                    shape = punctuation[i] + 1;
                    break;
                }
        unsigned first_row = y < paint_top ? paint_top : y;
        unsigned end_row = y + h < paint_top + PAINT_ROWS ? y + h : paint_top + PAINT_ROWS;
        unsigned first_col = x < paint_x ? paint_x : x;
        unsigned end_col = x + w < paint_end ? x + w : paint_end;
        unsigned stride = paint_end - paint_x;
        for (unsigned row = first_row; row < end_row; ++row) {
            unsigned mask = 1U << ((row - y) * num / den);
            uint16_t *pixel = paint_pixels + (row - paint_top) * stride + first_col - paint_x;
            for (unsigned col = first_col; col < end_col; ++col) {
                unsigned column = (col - x) * num / den;
                *pixel++ = column < 5U && (shape[column] & mask) ? color : background;
            }
        }
    }
}
/* Eight tracks stay visible on HOME. SEQ maps the sixteen white keys to one
 * quarter of the 64-step pattern. All drawing and edits run on app_control. */
enum { OVERVIEW, STEPS, FM_EDIT, FM_ENV, FM_LFO, TONE_EDIT, MIX, BLE, PROJECT, NAME, EFFECTS, SOURCE, ACTIONS, STEP_EDIT, RHYTHM, FM_QUICK, PRESET_BROWSER, ARP_EDIT, STARTUP, GK_PERF };
enum { OCT_DOWN, OCT_UP, FX, SCL, ENV, LFO, EDIT, GLO, HOME, SAVE, ARP, SEQ, PLAY, REC };
#define BUTTON(b) (1U << (b))
static const uint16_t colors[8] = {0x3c9f, 0x07bf, 0x4eae, 0x06d4, 0xac9f, 0xed18, 0xff06, 0xfba5};
static const uint8_t white_keys[16] = {0, 2, 4, 6, 7, 9, 11, 12, 14, 16, 18, 19, 21, 23, 24, 26};
/* FM1 EDIT key IDs 15,17,19,22,24,27,29,31,34,36 minus 14. */
static const uint8_t edit_keys[10] = {1, 3, 5, 8, 10, 13, 15, 17, 20, 22};
static const struct fm_page {
    const char *title, *label[4];
    uint8_t parameter[4], per_operator;
} fm_pages[] = {
    /* Preserve the FM edit page and knob order. */
    {"TUNE/LVL", {"DETUNE", "COARSE", "FINE", "OUT LVL"}, {20, 18, 19, 16}, 1},
    {"OP RATES", {"RATE 1", "RATE 2", "RATE 3", "RATE 4"}, {0, 1, 2, 3}, 1},
    {"OP LEVELS", {"LEVEL 1", "LEVEL 2", "LEVEL 3", "LEVEL 4"}, {4, 5, 6, 7}, 1},
    {"SENS/OSC", {"AM SENS", "VELOC", "MODE", ""}, {14, 15, 17, 255}, 1},
    {"SCALING", {"L DEPTH", "R DEPTH", "BREAKPT", ""}, {9, 10, 8, 255}, 1},
    {"CURVES", {"L CURVE", "R CURVE", "RATE SC", ""}, {11, 12, 13, 255}, 1},
    {"PITCH RATES", {"RATE 1", "RATE 2", "RATE 3", "RATE 4"}, {126, 127, 128, 129}, 0},
    {"PITCH LEVELS", {"LEVEL 1", "LEVEL 2", "LEVEL 3", "LEVEL 4"}, {130, 131, 132, 133}, 0},
    {"COMMON", {"ALG", "FDBACK", "OSC SYNC", "TRANS"}, {134, 135, 136, 144}, 0},
    {"LFO", {"WAVE", "SPEED", "PMD", "AMD"}, {142, 137, 139, 140}, 0},
    {"LFO MOD", {"DELAY", "P SENS", "LFO SYNC", "OSC SYNC"}, {138, 143, 141, 136}, 0}};
static const char *const source_names[] = {"DX7 FM", "BASS 303", "DRUM 808", "PSG", "PLUCK", "SAMPLER"};
static const char *const actions[] = {"STEP DETAILS", "RHYTHM / RECORD", "COPY STEP", "COPY PAGE", "COPY TRACK",
    "PASTE STEP", "PASTE PAGE", "PASTE TRACK", "CLEAR STEP", "CLEAR PAGE", "CLEAR TRACK",
    "REPEAT TO 32", "REPEAT TO 48", "REPEAT TO 64", "UNDO / REDO", "COPY TIMBRE", "PASTE TIMBRE",
    "DX7 PATCH NAME", "BLUETOOTH / CLOCK", "STOP ALL / REWIND"};
enum { ACTION_COUNT = sizeof actions / sizeof actions[0] };
static unsigned source_preview, action, action_confirm, tone_clip_ready;
static struct groove_preset tone_clip;
static uint32_t midi_seen[8], midi_until[8];
static uint8_t midi_active[8];
static unsigned track, cursor, selected_note = 60, drum, writing, page, fm_group, op;
static unsigned music_page, subpage_return, project_return, rec_before_press, effects_page;
static unsigned seq_page, arp_page;
/* Groove Keystone: FX on the GK page steps through its FX pages (0 = pads). */
static unsigned gk_fx_page;
/* GLO on the GK page: the GLOBAL pages 1..GK_GLO_PAGES (0 = none). */
static unsigned gk_glo_page;
static unsigned gk_arp_page;   /* the bass ARPEGGIATOR page (hold ARP) */
static unsigned gk_rec_page;   /* the live recording page (REC) */
/* FX pages in screen order: each FX slot's settings, then every sound's send to it
 * (GK_FX_SENDS | slot, slots as the web app's: REVERB DELAY CHORUS DIST), then the master bus. */
/* Each slot has 3 SENDS pages (part << 2): drum lanes 1-4, lanes 5-8, the bass. */
/* The EQ and COMP pages come twice: the drums', then the bass's (GK_FX_BASS). */
/* FX steps through pages 1..GK_FX_MAIN (the 4 FX slots and their sends), SEL through the
 * rest (the EQ and COMP pages). */
enum { GK_FX_SENDS = 0x10, GK_FX_BASS = 0x20, GK_FX_SEQ = 25, GK_FX_MAIN = 17 };
#define GK_SENDS(slot) GK_FX_SENDS | (slot), GK_FX_SENDS | 4 | (slot), GK_FX_SENDS | 8 | (slot)
static const uint8_t gk_fx_order[GK_FX_SEQ] = {
    GK_FX_REVERB, GK_FX_MORE | GK_FX_REVERB, GK_SENDS(0), GK_FX_DELAY, GK_SENDS(1), GK_FX_CHORUS, GK_SENDS(2), GK_FX_DRIVE, GK_SENDS(3),
    GK_FX_EQ, GK_FX_EQ_FREQ, GK_FX_EQ_CUT, GK_FX_COMP,
    GK_FX_BASS | GK_FX_EQ, GK_FX_BASS | GK_FX_EQ_FREQ, GK_FX_BASS | GK_FX_EQ_CUT, GK_FX_BASS | GK_FX_COMP};
/* Groove Keystone: SEQ on the GK page opens the step grid of one slot:
 * the 8 drum lanes as rows, or the bass as a piano roll (row 8). */
static unsigned gk_seq_page, gk_seq_sel, gk_seq_row, gk_seq_pitch = 36, gk_seq_keys, gk_seq_vel = 100, gk_seq_len = 2;
static int gk_seq_cursor = -1;
static unsigned gk_seq_curmode;
static int gk_seq_cursor_last = -1;   /* where the cursor was when cursor mode was left */   /* SEL: a cursor on the grid (K1 steps, K2 rows, EDIT add/delete, K3 length, K4 nudge) */
static uint32_t gk_seq_msg_ms;
static const char *gk_seq_msg;
static struct gk_view gk_v;   /* the SEQ page's slot on its grid (gk_seq_view) */
static unsigned gk_seq_window(const struct gk_pattern *p)   /* steps under the 16 white keys */
{
    return p && p->grid ? 12U : 16U;
}
/* The bass note sounding at `step` if it has this pitch (on the grid): its start step, or -1. */
static int gk_seq_bass_at(const struct gk_view *v, unsigned step, unsigned pitch)
{
    for (int s = (int)step; s >= 0 && s < (int)v->len; --s)
        if (v->note[s]) return v->note[s] == pitch && step - (unsigned)s < v->blen[s] ? s : -1;
    return -1;
}
static unsigned gk_seq_windows(const struct gk_pattern *p)  /* key pages in the pattern */
{
    unsigned w = gk_seq_window(p), len = p ? p->bars * gk_grid_steps(p->grid) : 16U;
    return (len + w - 1U) / w;
}
/* Groove Keystone: SAVE on the GK page opens the SONG page (song slots). */
/* HOME switches the pads (0) and TRACKS (1). Turning ALGORITHM / PRESETS there pops up
 * the drum kit list (2) / the bass preset list (3): it closes after 2.5 s with no control
 * touched (not while its save view is open), or on HOME. */
static unsigned gk_track_page, gk_track_sel, gk_seq_drum_row;   /* SEQ: last drum lane */
static unsigned gk_peek, gk_peek_ret; static uint32_t gk_peek_ms;   /* the list popped up, the page under it */
static unsigned gk_list_bass;   /* HOME pages 3-4: the keys play the bass (K4), else the drums */
static unsigned gk_osc_page;   /* EDIT: SYNTH page 1.. (0 off) */
static unsigned gk_sends_page, gk_sends_part;   /* FX: on a SENDS page 1-4 (reverb delay chorus dist), its part 0-2 */
/* FX page 1..GK_FX_SEQ, or 0: the pads. */
/* An effect's first page: REVERB, DELAY, CHORUS, DIST, the EQs (LOW) and the COMPs. */
static unsigned gk_fx_first(int pg)
{
    unsigned e = gk_fx_order[pg - 1], f = e & 15U;
    return !(e & (GK_FX_SENDS | GK_FX_MORE)) && f != GK_FX_EQ_FREQ && f != GK_FX_EQ_CUT;
}
static void gk_fx_goto(unsigned pg)
{
    gk_fx_page = pg;
    gk_sends_page = pg && (gk_fx_order[pg - 1U] & GK_FX_SENDS) ? (gk_fx_order[pg - 1U] & 3U) + 1U : 0U;
    gk_sends_part = gk_sends_page ? (gk_fx_order[pg - 1U] >> 2) & 3U : 0U;
    if (pg && !gk_sends_page) {
        /* The drums' or the bass's EQ / COMP page: point them at that track (a drum lane's
         * compressor stays chosen on the drums' COMP page). */
        unsigned e = gk_fx_order[pg - 1U];
        if (e & GK_FX_BASS) gk_fx_target_set(1);
        else if ((e & 15U) >= GK_FX_EQ && (gk_fx_target() == 1 || (e & 15U) != GK_FX_COMP)) gk_fx_target_set(0);
    }
}
static unsigned gk_mod_page, gk_mod_target[3];   /* ENV / LFO page (GK_MOD_*) and each page's target */
static uint32_t gk_hit_ms[2];
static unsigned gk_song_page, gk_song_sel, gk_song_confirm;   /* confirm: 1 save, 2 load */
static unsigned gk_name_cur;       /* SONG page: the name letter K2 changes */
static uint32_t gk_name_ms;        /* the last name edit (the cursor shows for 5 s) */
/* The pads page: the GK page with no other page on it. Only there do the white keys
 * play the pads; on the other pages (not SEQ, where they are steps) the keys play
 * the instrument the page is about: the bass (all keys, chromatic from C2) or the
 * drums (white keys 1-8 the lanes, 9-16 the lanes accented). */
static unsigned gk_on_pads(void)
{
    return !gk_fx_page && !gk_song_page && !gk_seq_page && !gk_mod_page && !gk_sends_page &&
           !gk_osc_page && !gk_glo_page && !gk_track_page && !gk_arp_page && !gk_rec_page;
}
static unsigned gk_keys_bass(void)
{
    if (gk_osc_page || gk_arp_page) return 1;
    if (gk_rec_page) return gk_rec_selected() >= GK_LANES;   /* REC: the keys play the lane chosen */
    if (gk_mod_page == GK_MOD_ENV) return gk_mod_target[GK_MOD_ENV] >= GK_LANES;
    if (gk_mod_page == GK_MOD_LFO) return 1;   /* the LFO page is the bass's */
    if (gk_sends_page) return gk_sends_part == 2;
    if (gk_fx_page) return gk_fx_page > GK_FX_MAIN && gk_fx_target() == 1;   /* the BASS EQ / COMP pages */
    if (gk_track_page >= 2) return gk_list_bass;
    if (gk_track_page == 1) return gk_track_sel == 1;
    return 0;
}
enum { GK_KEY_BASE = 36, GK_KEY_NONE = 255 };
static uint32_t gk_bass_keys;   /* keys holding a bass note (bit per key) */
static int gk_bass_oct;         /* the bass keyboard's transposition, octaves (-2..2; OCT on HOME pages 2-4) */
static unsigned gk_key_note(unsigned k) { return (unsigned)((int)GK_KEY_BASE + 12 * gk_bass_oct + (int)k); }
static uint32_t gk_song_confirm_ms, gk_song_msg_ms;
static const char *gk_song_msg;
/* Groove Keystone: HOME held alone for 0.8 s returns to the GK page. */
static unsigned gk_home_down, gk_home_used;
static uint32_t gk_home_ms;
static unsigned boot_active, boot_phase;
static uint32_t boot_started;
static const char *const seq_pages[] = {"1/8 BASIC", "2/8 STEP DETAILS", "3/8 RHYTHM/REC", "4/8 LOCKS", "5/8 SYNC / LOOP", "6/8 MIDI TRACK", "7/8 MIDI ROUTING", "8/8 TRACK ROLE"};
static unsigned rec_down, rec_used;
static uint32_t rec_ms;
static int octave;
/* The editor cursor and the visible playback page are independent. Manual
 * paging/editing pins the view; SEQ resumes follow without moving the cursor. */
static unsigned step_follow = 1, transport_seen;
static const char *notice;
static uint32_t notice_until;
static char master_notice[24];
static unsigned step_first(const struct groove_view *v)
{
    return ((step_follow && v->playing ? v->play_step : cursor) % v->sequence_length) & ~15U;
}
static uint8_t operator_page[GROOVE_TRACKS][8], operator_selected[GROOVE_TRACKS],
    lfo_page[GROOVE_TRACKS];
static uint8_t tone_pages[GROOVE_TRACKS][GROOVE_PADS + 1], drum_parts[GROOVE_TRACKS];
static uint32_t operator_time[6], operator_held, operator_long;
static uint8_t key_note[27], key_track[27], retry_reset;
static uint32_t previous_buttons, previous_keys, blocked_keys, frame_ms, glo_ms;
static uint32_t project_keys; /* Held Play pitches across a project remapping. */
static uint32_t encoder_time[7];
static int8_t encoder_direction[7];
static uint8_t encoder_speed[7];
static unsigned glo_down, glo_used, ble_device, ble_was_linked, ble_view, ble_action;
static int ble_result, source_result;
static unsigned ble_forget, ble_stage, ble_seconds;
static uint32_t ble_stage_since;
static uint32_t health_output;
static uint32_t health_at, health_underruns, health_dropped, health_adapted, health_dma;
static int project_result;
static unsigned project_reload, project_operation;
static unsigned project_slot, project_factory, name_cursor;
static unsigned preset_slot, preset_bank, preset_loaded;
static unsigned preset_current_slot, preset_current_bank;
static uint32_t preset_project_revision;
static unsigned advanced_edit, edit_down, edit_long;
static uint32_t edit_ms;
static unsigned seq_down;
static uint32_t seq_ms;
static unsigned arp_down, arp_long;
static uint32_t arp_ms;
static char project_stored[13];
static int project_stored_result;
static uint32_t project_drawn_revision;
static void project_refresh(void)
{
    if (project_factory) {
        const char *name = groove_factory_name(project_slot);
        memset(project_stored, ' ', 12);
        if (name) memcpy(project_stored, name, strlen(name));
        project_stored[12] = 0;
        project_stored_result = name ? 0 : GROOVE_PROJECT_INVALID;
    } else project_stored_result = groove_project_info(project_slot, project_stored);
    project_drawn_revision = groove_project_revision();
}
static void preset_refresh(void)
{
    project_slot = preset_slot;
    project_factory = preset_bank;
    project_refresh();
}
static char edit_character(char old, int delta)
{
    static const char alphabet[] = " ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-";
    unsigned at = 0;
    if (old >= 'a' && old <= 'z')
        old = (char)(old - 'a' + 'A');
    for (unsigned i = 0; i < sizeof alphabet - 1; ++i)
        if (alphabet[i] == old)
            at = i;
    int n = (int)sizeof alphabet - 1;
    return alphabet[((int)at + delta % n + n) % n];
}
struct draw_cache {
    unsigned shown_page;
    uint32_t header_cache, title_cache, middle_cache, hint_cache, hold_cache, seq_cache, needle_cache;
    uint32_t foot_cache[4], row_cache[8], middle_shape, cell_cache[8][16], tile_cache[16];
    unsigned meter_cache[8];
};
static struct draw_cache saved_cache, band_cache, *cache = &saved_cache;
static uint32_t led_cache;
static uint16_t button_led_cache;
static struct groove_view frame_views[GROOVE_TRACKS];
static uint8_t frame_step_notes[16], frame_effects[4];
static uint8_t frame_patch[156];
static struct groove_fm_controls frame_controls;
static struct fm1_ble_device frame_devices[FM1_BLE_MAX_DEVICES];
static uint32_t frame_time;

/* Share frequently used control helpers instead of repeating their bodies
 * in every editor. These run at panel rate, outside the audio/scan paths. */
static __attribute__((noinline)) int clamp(int value, int low, int high)
{
    return value < low ? low : value > high ? high : value;
}
/* Groove Keystone: tracks set Off are left out of the track pages. Fills
 * list with the tracks that are on, in order, and returns how many. */
static unsigned tracks_on(unsigned list[8])
{
    unsigned n = 0;
    for (unsigned t = 0; t < 8; ++t)
        if (groove_track_role(t) != GROOVE_TRACK_OFF) list[n++] = t;
    return n;
}
static unsigned track_row(const unsigned list[8], unsigned n, unsigned t)
{
    for (unsigned r = 0; r < n; ++r) if (list[r] >= t) return r;
    return n ? n - 1 : 0;
}
static void move_step(const struct groove_view *view, int delta, int pages)
{
    if (step_follow && view->playing) cursor = view->play_step;
    if (pages) cursor = (unsigned)clamp((int)(cursor / 16) + pages, 0,
        (int)view->sequence_length / 16 - 1) * 16 + (cursor & 15U);
    cursor = (unsigned)clamp((int)cursor + delta, 0, (int)view->sequence_length - 1);
    step_follow = 0;
}
static unsigned navigation_mode(void)
{
    return page == BLE || page == PROJECT || page == PRESET_BROWSER || page == MIX || page == NAME ||
        (page >= SOURCE && page <= RHYTHM) || (page == STEPS && !writing) || glo_down;
}
static unsigned encoder_active(const int16_t values[7])
{
    for (unsigned i = 0; i < 7; ++i)
        if (values[i])
            return 1;
    return 0;
}
static void read_encoders(const struct fm1_controls *controls, uint32_t now, unsigned boundary)
{
    /* Apply the first detent immediately. A continuing fast turn accelerates
     * only continuous parameters; page/option selectors retain raw detents.
     * Reversal, a pause or a new control context returns to fine adjustment. */
    if (boundary) memset(encoder_direction, 0, sizeof encoder_direction);
    for (unsigned i = 0; i < 7; ++i) {
        int direction = (controls->encoders[i] > 0) - (controls->encoders[i] < 0);
        if (!direction) continue;
        encoder_speed[i] = direction == encoder_direction[i] && now - encoder_time[i] <= 40U
            ? (uint8_t)clamp(encoder_speed[i] + 1, 1, 4) : 1;
        encoder_direction[i] = (int8_t)direction;
        encoder_time[i] = now;
    }
}
#ifdef FM1_HOST_TEST
static unsigned web_fine;
void groove_screen_web_fine(unsigned fine) { web_fine = fine; }
#endif
static int fm_encoder_delta(unsigned encoder, int16_t value)
{
#ifdef FM1_HOST_TEST
    if (web_fine) return value;
#endif
    int amount = value < 0 ? -(int)value : value;
    int gain = amount < 2 ? 1 : amount < 4 ? 2 : amount == 4 ? 3 : 4;
    if (gain < encoder_speed[encoder]) gain = encoder_speed[encoder];
    return value * gain;
}
static unsigned parameter_page(unsigned value)
{
    return value == FM_ENV || value == FM_LFO || value == EFFECTS;
}
static void open_subpage(unsigned target)
{
    if (page == target) page = subpage_return;
    else {
        if (!parameter_page(page)) subpage_return = page;
        page = target;
    }
}
static int post(uint8_t command, uint8_t a, uint8_t b, unsigned bytes)
{
    const uint8_t message[3] = {command, a, b};
    if (!groove_midi_local(message, bytes))
        return 1;
    retry_reset = 1;
    return 0;
}
/* Reuse the formatter across panel fields instead of duplicating it at every call. */
static __attribute__((noinline)) void decimal(char out[12], int value, unsigned digits)
{
    unsigned n = value < 0 ? (unsigned)-value : (unsigned)value, length;
    /* All displayed values are within -24..300; minimum width is optional. */
    length = 1;
    for (unsigned v = n; v >= 10; v /= 10)
        ++length;
    if (length < digits)
        length = digits;
    unsigned start = value < 0;
    if (start)
        out[0] = '-';
    out[start + length] = 0;
    while (length) {
        out[start + --length] = (char)('0' + n % 10);
        n /= 10;
    }
}
/* Share numeric painting across pages instead of expanding it at every call. */
static __attribute__((noinline)) void number(unsigned x, unsigned y, int value, unsigned digits, unsigned scale,
                   uint16_t foreground, uint16_t background)
{
    char out[12];
    decimal(out, value, digits);
    text(x, y, out, scale, foreground, background);
}
static void note_name(unsigned note, char out[12])
{
    static const char names[] = "CCDDEFFGGAAB";
    static const uint16_t sharps = (1U << 1) | (1U << 3) | (1U << 6) | (1U << 8) | (1U << 10);
    unsigned pitch = note % 12, n = 1;
    out[0] = names[pitch];
    if (sharps & (1U << pitch))
        out[n++] = '#';
    char oct[12];
    decimal(oct, (int)(note / 12) - 1, 1);
    strcpy(out + n, oct);
}
static uint32_t signature(uint32_t seed, const void *bytes, unsigned n)
{
    const uint8_t *p = bytes;
    for (unsigned i = 0; i < n; ++i)
        seed = seed * 33U + p[i];
    return seed;
}
static void frame(unsigned x, unsigned y, unsigned w, unsigned h, uint16_t color)
{
    paint_fill(x, y, w, 1, color);
    paint_fill(x, y + h - 1, w, 1, color);
    paint_fill(x, y, 1, h, color);
    paint_fill(x + w - 1, y, 1, h, color);
}
static void line(int x, int y, int end_x, int end_y, uint16_t color)
{
    int shift = gk_dy && y < (int)gk_foot ? (int)gk_dy : 0;   /* GK graphs: as paint_fill moves them */
    if (paint_rendering && ((y < end_y ? y : end_y) - shift >= (int)(paint_top + PAINT_ROWS) ||
        (y > end_y ? y : end_y) - shift < (int)paint_top)) return;
    /* Algorithm wires are axis-aligned: one LCD window covers the whole wire. */
    if (x == end_x) {
        paint_fill((unsigned)x, (unsigned)(y < end_y ? y : end_y), 1,
                        (unsigned)(y < end_y ? end_y - y + 1 : y - end_y + 1), color);
        return;
    }
    if (y == end_y) {
        paint_fill((unsigned)(x < end_x ? x : end_x), (unsigned)y,
                        (unsigned)(x < end_x ? end_x - x + 1 : x - end_x + 1), 1, color);
        return;
    }
    int dx = end_x > x ? end_x - x : x - end_x, dy = end_y > y ? y - end_y : end_y - y;
    int sx = x < end_x ? 1 : -1, sy = y < end_y ? 1 : -1, error = dx + dy;
    for (;;) {
        paint_fill((unsigned)x, (unsigned)y, 1, 1, color);
        if (x == end_x && y == end_y)
            break;
        int twice = 2 * error;
        if (twice >= dy) {
            error += dy;
            x += sx;
        }
        if (twice <= dx) {
            error += dx;
            y += sy;
        }
    }
}
#ifdef FM1_HOST_TEST
static char web_knobs[4][2][16];
#endif
static void knob(unsigned col, const char *label, const char *value, uint16_t color)
{
#ifdef FM1_HOST_TEST
    if (col < 4) {
        memset(web_knobs[col], 0, sizeof web_knobs[col]);
        unsigned n = (unsigned)strlen(label); if (n > 15) n = 15;
        memcpy(web_knobs[col][0], label, n);
        n = (unsigned)strlen(value); if (n > 15) n = 15;
        memcpy(web_knobs[col][1], value, n);
    }
#endif
    if (paint_rendering && (paint_top >= 227 || paint_top + PAINT_ROWS <= 195)) return;
    uint32_t sig =
        signature(signature(color, label, (unsigned)strlen(label)), value, (unsigned)strlen(value));
    if (cache->foot_cache[col] == sig)
        return;
    cache->foot_cache[col] = sig;
    unsigned x = 6 + 59 * col;
    paint_fill(x, 195, 54, 32, BACK);
    paint_fill(x, 195, 54, 2, color);
    text(x, 200, label, 1, TEXT, BACK);
    text(x, 212, value, strlen(value) <= 4 ? 2 : 1, color, BACK);
}
static __attribute__((noinline)) void header(const struct groove_view *v)
{
    if (paint_rendering && paint_top >= 30) return;
    unsigned paused = !v->playing && !groove_sequence_rewound();
    unsigned count = (groove_sequence_count_in() + 3U) / 4U;
    if (count > 4) count = 4;
    uint32_t sig = v->tempo | ((uint32_t)v->play_step << 10) |
        ((uint32_t)v->playing << 16) | (writing << 17) |
        ((uint32_t)v->clock_mode << 18) | ((uint32_t)v->clock_state << 19) | (step_follow << 22) | (groove_arp_enabled(track) << 23) |
        ((uint32_t)(v->sequence_length >> 4) << 24) | (groove_project_dirty() << 27) | (paused << 28) | (count << 29);
    if (sig == cache->header_cache)
        return;
    uint32_t previous = cache->header_cache, changed = sig ^ previous;
    unsigned first = previous == ~0U;
    cache->header_cache = sig;
    if (first) {
        paint_fill(0, 0, 240, 30, BACK);
        text(122, 7, "/", 1, DIM, BACK);
    }
    if (first || (changed & (1U << 27)))
        text(165, 19, groove_project_dirty() ? "*" : " ", 1, AMBER, BACK);
    if (first || (changed & (7U << 24)))
        number(128, 7, v->sequence_length, 2, 1, DIM, BACK);
    /* Fixed-width glyphs replace their own background; a moving playhead
     * only updates its two digits and, at a page boundary, two indicators. */
    if (first || (changed & 1023U)) {
        if (v->clock_mode && !v->tempo)
            text(8, 8, "---", 2, DIM, BACK);
        else
            number(8, 8, v->tempo, 3, 2, TEXT, BACK);
    }
    if (first || (changed & (7U << 18))) {
        paint_fill(45, 15, 32, 7, BACK);
        text(45, 15, !v->clock_mode ? "BPM" : v->clock_state == GROOVE_CLOCK_LOST
            ? "LOST" : v->clock_state == GROOVE_CLOCK_LOCKED ? (groove_midi_setting(track,6) == 1 ? "USB" : groove_midi_setting(track,6) == 2 ? "BLE" : groove_midi_setting(track,6) == 3 ? "DIN" : "EXT") : "WAIT",
            1, v->clock_state == GROOVE_CLOCK_LOST ? AMBER : DIM, BACK);
    }
    if (first || (changed & ((1U << 16) | (1U << 28))))
        text(80, 7, v->playing ? "PLAY " : paused ? "PAUSE" : "STOP ", 1,
             v->playing ? GREEN : paused ? AMBER : DIM, BACK);
    if (first || (changed & (63U << 10)))
        number(110, 7, v->play_step + 1, 2, 1, TEXT, BACK);
    for (unsigned i = 0; i < 4; ++i) {
        unsigned active = v->playing && i == v->play_step / 16;
        unsigned was_active = (previous & (1U << 16)) && i == ((previous >> 14) & 3U);
        if (first || active != was_active || (changed & (7U << 24)))
            paint_fill(80 + i * 16, 20, 12, 3, active ? GREEN : i * 16 < v->sequence_length ? PANEL : BACK);
    }
    if (first || (changed & (1U << 22)))
        text(142, 7, step_follow ? "FOLLOW" : "EDIT  ", 1, step_follow ? GREEN : AMBER, BACK);
    if (first || (changed & ((1U << 16) | (1U << 17) | (1U << 23) | (7U << 29)))) {
        uint16_t color = writing ? AMBER : PANEL;
        paint_fill(181, 7, 51, 16, color);
        char counting[] = "CNT 4"; counting[4] = (char)('0' + count);
        text(192, 12, writing ? count ? counting : v->playing ? "REC" : "STEP"
             : groove_arp_enabled(track) ? "ARP" : "LIVE", 1, writing ? BACK : TEXT, color);
    }
}
static __attribute__((noinline)) void overview(const struct groove_view v[8])
{
    if (paint_rendering && (paint_top >= 190 || paint_top + PAINT_ROWS <= 32)) return;
    unsigned first = step_first(&v[track]);
    char project_name[13]; groove_project_name(project_name);
    uint32_t title = signature(first / 16 | (step_follow << 3) | (cursor << 4) |
        ((unsigned)v[track].sequence_length << 10), project_name, 12);
    if (title != cache->title_cache) {
        cache->title_cache = title;
        paint_fill(0, 32, 240, 13, BACK);
        text(8, 35, project_name, 1, ACCENT, BACK);
        text(86, 35, "OPEN " FM1_RELEASE_VERSION, 1, DIM, BACK);
        text(146, 35, step_follow ? "PAGE" : "STEP", 1, DIM, BACK);
        number(178, 35, step_follow ? first + 1 : cursor + 1, 2, 1, TEXT, BACK);
        text(190, 35, step_follow ? "-" : "/", 1, DIM, BACK);
        number(196, 35, step_follow ? first + 16 : v[track].sequence_length, 2, 1, TEXT, BACK);
    }
    static const char *const chip_names[] = {"PSG YM", "PSG AY", "PSG NOIS", "PSG MIX"};
    unsigned list[8], count = tracks_on(list);
    for (unsigned r = 0; r < 8; ++r) {
        unsigned y = 48 + 18 * r;
        if (paint_rendering && (y >= paint_top + PAINT_ROWS || y + 16 <= paint_top)) continue;
        if (r >= count) {
            if (cache->row_cache[r] != 0xfffffffeU) {
                cache->row_cache[r] = 0xfffffffeU; paint_fill(5, y, 230, 16, BACK);
                memset(cache->cell_cache[r], 0xff, sizeof cache->cell_cache[r]); cache->meter_cache[r] = ~0U;
            }
            continue;
        }
        unsigned t = list[r];
        uint32_t meta = ((uint32_t)t << 25) | v[t].program | ((uint32_t)v[t].volume << 7) | ((t == track) << 14) |
                        ((uint32_t)v[t].modified << 15) | ((uint32_t)v[t].muted << 16) |
                        ((uint32_t)v[t].solo << 17) | ((uint32_t)v[t].ready << 18) |
                        ((uint32_t)v[t].type << 19) | ((uint32_t)midi_active[t] << 22) |
                        ((uint32_t)groove_track_role(t) << 23);
        /* GK tracks show the GK kit / bass name instead of the engine. */
        const char *gk_name = NULL;
        {
            struct gk_status gs; gk_status_read(&gs);
            unsigned choice = t == GK_DRUM_TRACK ? gs.kit : t == GK_BASS_TRACK ? gs.bass : GK_NONE;
            if (gs.active && choice != GK_NONE) {
                gk_name = t == GK_DRUM_TRACK ? gk_kit_name(choice) : gk_bass_name(choice);
                meta ^= (choice + 1U) * 2654435761U;
            }
        }
        if (meta != cache->row_cache[r]) {
            cache->row_cache[r] = meta;
            paint_fill(5, y, 71, 16, BACK);
            uint16_t bg = t == track ? colors[t] : PANEL;
            paint_fill(6, y, 18, 16, bg);
            number(12, y + 5, t + 1, 1, 1, t == track ? BACK : colors[t], bg);
            paint_fill(7, y + 12, 3, 3, midi_active[t] ? GREEN : bg);
            char fm_name[8]={0}; uint8_t patch[156];
            if (v[t].type==GROOVE_DX7 && !groove_fm_copy(t,patch,NULL)) memcpy(fm_name,patch+145,7);
            char short_name[8] = {0};
            if (gk_name) strncpy(short_name, gk_name, 7);   /* 7 characters fit before the steps */
            text(29, y + 1,
                 !v[t].ready                  ? "ERROR"
                 : gk_name                    ? short_name
                 : v[t].type == GROOVE_DX7    ? fm_name
                 : v[t].type == GROOVE_303    ? (v[t].program ? "303 SQR" : "303 SAW")
                 : v[t].type == GROOVE_PSG    ? chip_names[v[t].program & 3U]
                 : v[t].type == GROOVE_PLUCK  ? "PLUCK"
                 : v[t].type == GROOVE_SAMPLE ? "SAMPLER"
                                              : "808 KIT",
                 1, colors[t], BACK);
            text(29, y + 9,
                 groove_track_role(t) == GROOVE_TRACK_OFF ? "OFF"
                 : groove_track_role(t) == GROOVE_TRACK_PLAY ? (v[t].muted ? "P MUT" : v[t].solo ? "P SOLO" : "PLAY")
                 : v[t].muted      ? "MUTE"
                 : v[t].solo     ? "SOLO"
                 : gk_name       ? (t == GK_DRUM_TRACK ? "GK KIT" : "GK BASS")
                 : v[t].modified ? "EDITED"
                                 : "",
                 1, DIM, BACK);
            number(214, y + 1, v[t].volume, 3, 1, t == track ? TEXT : DIM, BACK);
        }
        for (unsigned i = 0; i < 16; ++i) {
            unsigned step = first + i;
            unsigned enabled = step < v[t].sequence_length;
            unsigned on = enabled && (unsigned)((v[t].active_steps >> step) & 1U);
            unsigned head = v[t].playing && v[t].play_step == step;
            unsigned selected = enabled && t == track && step == cursor;
            uint32_t sig = on | (head << 1) | (selected << 2) | ((uint32_t)v[t].audible << 3) | (enabled << 4) | (t << 5);
            if (sig == cache->cell_cache[r][i])
                continue;
            cache->cell_cache[r][i] = sig;
            unsigned x = 80 + i * 8;
            paint_fill(x, y + 3, 6, 11, selected ? TEXT : BACK);
            paint_fill(x + 1, y + 5, 4, 8, on ? (v[t].audible ? colors[t] : DIM) : enabled ? PANEL : BACK);
            if (head)
                paint_fill(x, y + 3, 6, 2, GREEN);
        }
        unsigned meter = v[t].audible ? (v[t].level * 14 + 63) / 127 : 0;
        unsigned meter_signature = meter | (v[t].level >= 124 ? 16U : 0U) | (t << 5);
        if (meter_signature != cache->meter_cache[r]) {
            cache->meter_cache[r] = meter_signature;
            paint_fill(216, y + 11, 14, 3, PANEL);
            if (meter)
                paint_fill(216, y + 11, meter, 3, v[t].level >= 124 ? AMBER : colors[t]);
        }
    }
}
static void step_knob(unsigned col, unsigned bank)
{
    static const char *const labels[] = {"VELOCITY", "GATE", "PROB", "CHORD", "TIE", "LOCK", "VALUE", "NOTE"};
    unsigned setting = bank * 4 + col, v = groove_step_setting(track, cursor, setting);
    char value[12];
    if (setting == 1) { decimal(value, v ? v == 15 ? 100 : (v * 100 + 8) / 16 : 50, 1); strcat(value, "%"); }
    else if (setting == 2) { decimal(value, v ? (v * 100 + 4) / 8 : 100, 1); strcat(value, "%"); }
    else if (setting == 3) strcpy(value, groove_sequence_chord_name(v));
    else if (setting == 4) strcpy(value, v ? "ON" : "OFF");
    else if (setting == 5 && !v) strcpy(value, "OFF");
    else if (setting < 7) decimal(value, v, 1);
    else note_name(frame_views[track].step.note, value);
    if (groove_pad_count(track) && (setting == 1 || setting == 3 || setting == 4 || setting == 7)) strcpy(value, "--");
    knob(col, labels[setting], value, colors[col]);
}
static void step_adjust(unsigned bank, const int16_t *encoders, uint32_t now)
{
    for (unsigned i = 0; i < 4; ++i) if (encoders[2 + i]) {
        unsigned setting = bank * 4 + i;
        if (setting < 7) {
            if (groove_step_setting_edit(track, cursor, setting, encoders[2 + i])) {
                notice = "UNAVAILABLE / CHORD OR LOCK FULL"; notice_until = now + 2000U;
            }
        } else if (!groove_pad_count(track)) {
            struct groove_view v = {0}; groove_get_view(track, cursor, &v);
            groove_sequence_edit(track, cursor, (unsigned)clamp((int)v.step.note + encoders[2 + i], 0, 127), v.step.velocity);
        }
    }
}
static void sequence_length_adjust(int delta)
{
    if (!delta) return;
    struct groove_view v = {0}; groove_get_view(track, cursor, &v);
    unsigned length = (unsigned)clamp((int)(v.next_length / 16) + delta, 1, 4) * 16U;
    groove_sequence_length_set(track, length);
    cursor %= groove_sequence_length(track);
}
static __attribute__((noinline)) void steps(const struct groove_view *v)
{
    if (paint_rendering && (paint_top >= 184 || paint_top + PAINT_ROWS <= 32)) return;
    unsigned first = step_first(v);
    uint32_t title = track | (drum << 3) | (first << 7) | (writing << 13) |
        ((uint32_t)v->sequence_length << 14) | ((uint32_t)v->next_length << 21);
    if (title != cache->title_cache) {
        cache->title_cache = title;
        paint_fill(0, 32, 240, 34, BACK);
        text(8, 35, "T", 1, colors[track], BACK);
        number(14, 35, track + 1, 1, 1, colors[track], BACK);
        text(30, 35,
             groove_pad_count(track) != 0                ? groove_pad_name(track, drum)
             : groove_source_type(track) == GROOVE_303   ? "303 STEPS"
             : groove_source_type(track) == GROOVE_PSG   ? "PSG STEPS"
             : groove_source_type(track) == GROOVE_PLUCK ? "PLUCK STEPS"
                                                         : "DX7 STEPS",
             1, TEXT, BACK);
        unsigned pending = v->sequence_length != v->next_length;
        text(174, 35, pending ? "NEXT" : "LEN ", 1, pending ? AMBER : DIM, BACK);
        number(204, 35, v->next_length, 2, 1, pending ? AMBER : colors[track], BACK);
        for (unsigned p = 0; p < 4; ++p) {
            uint16_t bg = p == first / 16 ? colors[track] : p * 16 < v->sequence_length ? PANEL : BACK;
            paint_fill(8 + p * 57, 50, 53, 14, bg);
            number(19 + p * 57, 54, p * 16 + 1, 2, 1, p == first / 16 ? BACK : DIM, bg);
            text(31 + p * 57, 54, "-", 1, p == first / 16 ? BACK : DIM, bg);
            number(37 + p * 57, 54, p * 16 + 16, 2, 1, p == first / 16 ? BACK : DIM, bg);
        }
    }
    uint64_t lane = groove_pad_count(track) != 0 ? groove_drum_steps(track, drum) : v->active_steps;
    for (unsigned i = 0; i < 16; ++i) {
        unsigned step = first + i;
        unsigned x = 8 + (i % 4) * 57, y = 72 + (i / 4) * 29;
        if (paint_rendering && (y >= paint_top + PAINT_ROWS || y + 25 <= paint_top)) continue;
        unsigned on = (unsigned)((lane >> step) & 1U), head = v->playing && v->play_step == step;
        uint32_t sig = step | (on << 6) | (head << 7) | ((step == cursor) << 8) |
                       ((uint32_t)frame_step_notes[i] << 9) | (track << 16) | (drum << 19);
        if (sig == cache->tile_cache[i])
            continue;
        cache->tile_cache[i] = sig;
        uint16_t bg = on ? colors[track] : PANEL, fg = on ? BACK : TEXT;
        paint_fill(x, y, 53, 25, bg);
        if (step == cursor)
            frame(x, y, 53, 25, TEXT);
        if (head)
            paint_fill(x, y, 53, 3, GREEN);
        number(x + 5, y + 5, step + 1, 2, 1, fg, bg);
        char label[12];
        if (!on)
            strcpy(label, "-");
        else if (groove_pad_count(track) != 0)
            strcpy(label, "HIT");
        else
            note_name(frame_step_notes[i], label);
        text(x + 25, y + 14, label, 1, fg, bg);
    }
}
static unsigned fm_parameter(unsigned col)
{
    const struct fm_page *p = &fm_pages[fm_group];
    if (p->parameter[col] == 255)
        return 255;
    return p->parameter[col] + (p->per_operator ? (5 - op) * 21 : 0);
}
static void algorithm_draw(unsigned algorithm, unsigned muted);
static __attribute__((noinline, cold, minsize)) void fm_draw(const uint8_t patch[156], const struct groove_fm_controls *controls)
{
    if (paint_rendering && (paint_top >= 192 || paint_top + PAINT_ROWS <= 32)) return;
    const struct fm_page *p = &fm_pages[fm_group];
    /* Titles, diagrams and the summary row have independent damage. Editing
     * a number never retransmits an unchanged operator diagram. */
    uint32_t title = track | (op << 3) | (fm_group << 6) |
                     ((uint32_t)controls->operators << 10);
    uint32_t shape = patch[134] | (op << 5) | ((uint32_t)controls->operators << 8);
    if (page == FM_ENV)
        shape = signature(controls->enabled, controls->envelope, 4);
    else if (page == FM_EDIT &&
             (fm_group == 1 || fm_group == 2 || fm_group == 6 || fm_group == 7)) {
        unsigned offset = op == 6 ? 126 : (5 - op) * 21;
        shape = signature(op, patch + offset, 8);
    } else if (page == FM_LFO)
        memcpy(&shape, patch + 141, 3);
    if (cache->title_cache != title) {
        cache->title_cache = title;
        paint_fill(0, 32, 240, 40, BACK);
        text(8, 35, "T", 1, colors[track], BACK);
        number(14, 35, track + 1, 1, 1, colors[track], BACK);
        text(30, 35, "DX7", 1, TEXT, BACK);
        text(64, 35, page == FM_ENV ? "AMP ENV" : p->title, 1, colors[track], BACK);
        if (page == FM_EDIT) {
            number(206, 35, operator_page[track][op] + 1, 1, 1, TEXT, BACK);
            text(212, 35, op < 6 ? "/6" : op == 6 ? "/2" : "/1", 1, DIM, BACK);
        }
        for (unsigned i = 0; i < 6; ++i) {
            uint16_t bg = i == op && page == FM_EDIT ? colors[track] : PANEL;
            paint_fill(8 + i * 38, 51, 34, 16, bg);
            uint16_t fg = bg == colors[track] ? BACK : TEXT;
            text(13 + i * 38, 56, controls->operators & (1U << i) ? "X " : "OP", 1, fg, bg);
            number(25 + i * 38, 56, i + 1, 1, 1, fg, bg);
        }
    }
    uint32_t context = track | (fm_group << 3) | (page << 7) | ((op == 6U) << 11);
    if (cache->middle_shape != shape || cache->row_cache[0] != context) {
        cache->row_cache[0] = context;
        cache->middle_shape = shape;
        paint_fill(0, 72, 240, 108, BACK);
        if (page == FM_ENV) {
            text(8, 80, controls->enabled ? "ADSR ON" : "ADSR OFF", 1, GREEN, BACK);
            text(8, 95, controls->enabled ? "AMPLITUDE SHAPE" : "PREVIEW / BYPASSED", 1, DIM, BACK);
            /* Match adsr_config_set's millisecond/level mapping. Sustain has
             * an illustrative 400 ms hold; it lasts until the key is released. */
            unsigned a = 8U * controls->envelope[0], d = 100U + 8U * controls->envelope[1];
            unsigned r = 100U + 19U * controls->envelope[3], total = a + d + 400U + r;
            int x1 = 20 + a * 200U / total, x2 = 20 + (a + d) * 200U / total;
            int x3 = 20 + (a + d + 400U) * 200U / total;
            int y = 167 - (100U + 7U * controls->envelope[2]) * 53U / 1000U;
            unsigned color = controls->enabled ? colors[track] : DIM;
            line(20, 167, x1, 114, color); line(x1, 114, x2, y, color);
            line(x2, y, x3, y, color); line(x3, y, 220, 167, color);
        } else if (page == FM_EDIT &&
                   (fm_group == 1 || fm_group == 2 || fm_group == 6 || fm_group == 7)) {
            unsigned offset = op == 6 ? 126 : (5 - op) * 21;
            text(8, 80, "RATE / LEVEL PREVIEW", 1, DIM, BACK);
            text(8, 94, "HIGH RATE = FAST   L3 HOLDS", 1, DIM, BACK);
            if (op == 6)
                paint_fill(20, 134, 201, 1, PANEL);
            int x = 20, last_y = 166 - patch[offset + 7] * 64 / 99;
            /* Schematic widths keep all stages visible: higher RATE is faster.
             * L3 holds until release. This preview is not a millisecond trace. */
            for (unsigned i = 0; i < 4; ++i) {
                if (i == 3) { line(x, last_y, x + 30, last_y, colors[track]); x += 30; }
                int y = 166 - patch[offset + 4 + i] * 64 / 99;
                int next = x + 8 + (99 - patch[offset + i]) * 32 / 99;
                line(x, last_y, next, y, colors[track]);
                paint_fill((unsigned)next - 2, (unsigned)y - 2, 5, 5, TEXT);
                x = next;
                last_y = y;
            }
        } else if (page == FM_LFO) {
            static const char *const waves[6] = {"TRIANGLE", "SAW DOWN", "SAW UP",
                                                 "SQUARE",   "SINE",     "S/HOLD"};
            text(8, 91, "LFO WAVE", 1, DIM, BACK);
            text(8, 110, waves[patch[142] % 6], 2, colors[track], BACK);
            text(8, 146, patch[141] ? "KEY SYNC ON" : "KEY SYNC OFF", 1, TEXT, BACK);
            text(124, 146, "PM SENS", 1, DIM, BACK);
            number(178, 146, patch[143], 1, 1, TEXT, BACK);
        } else
            algorithm_draw(patch[134], controls->operators);
    }
    uint32_t sig = patch[134] | ((uint32_t)patch[135] << 5) | ((uint32_t)controls->mono << 8);
    sig = signature(sig, patch + 145, 10);
    if (cache->middle_cache == sig) return;
    cache->middle_cache = sig;
    paint_fill(0, 180, 240, 12, BACK);
    text(8, 181, "ALG", 1, DIM, BACK);
    number(32, 181, patch[134] + 1, 2, 1, TEXT, BACK);
    text(60, 181, "FB", 1, DIM, BACK);
    number(78, 181, patch[135], 1, 1, TEXT, BACK);
    text(104, 181, controls->mono ? "MONO" : "POLY 8", 1, DIM, BACK);
    char patch_name[11];
    for (unsigned i = 0; i < 10; ++i)
        patch_name[i] = patch[145 + i] >= 32 && patch[145 + i] <= 126 ? (char)patch[145 + i] : '?';
    patch_name[10] = 0;
    text(164, 181, page == FM_ENV ? "ENV OVERLAY" : patch_name, 1, DIM, BACK);
}
static unsigned tone_part(void) { return groove_pad_count(track) != 0 ? drum_parts[track] : 0; }
static unsigned tone_slot(void)
{
    return groove_pad_count(track) != 0 ? 1U + drum_parts[track] : 0;
}
/* ENV exposes each engine's actual time/shape controls, without changing
 * its synthesis model. A missing knob is blank rather than a dummy ADSR. */
static unsigned tone_parameter(unsigned col)
{
    unsigned type = groove_source_type(track);
    if (page != FM_ENV) return tone_pages[track][tone_slot()] * 4U + col;
    static const uint8_t bass[] = {BASS303_ENVMOD, BASS303_DECAY, BASS303_ACCDEC, BASS303_CUTOFF};
    static const uint8_t pluck[] = {0, 3, 1, 255};
    static const uint8_t sample[] = {2, 3, 255, 255};
    if (type == GROOVE_303) return bass[col];
    if (type == GROOVE_PSG) return col ? 255 : 3;
    if (type == GROOVE_PLUCK) return pluck[col];
    if (type == GROOVE_SAMPLE) return sample[col];
    const char *name = col == 0 ? "Decay" : col == 1 ? "Attack" : col == 2 ? "Tone" : "Tune";
    for (unsigned i = 0; i < groove_tone_count(track, tone_part()); ++i) {
        const fm1_param_t *p = groove_tone_parameter(track, tone_part(), i);
        if (p && !strcmp(p->name, name)) return i;
    }
    return 255;
}
static __attribute__((noinline)) void track_lfo_draw(void)
{
    const uint8_t *v = frame_patch;
    uint32_t sig = signature(track | (frame_views[track].type << 8), v, 4);
    if (cache->title_cache == sig) return;
    cache->title_cache = sig;
    paint_fill(0, 32, 240, 163, BACK);
    text(8, 40, "TRACK LFO", 2, colors[track], BACK);
    text(8, 62, "T", 1, colors[track], BACK);
    number(14, 62, track + 1, 1, 1, colors[track], BACK);
    text(32, 62, source_names[frame_views[track].type], 1, TEXT, BACK);
    text(8, 80, v[1] ? "MODULATION ON" : "DEPTH 0 = OFF", 1, v[1] ? GREEN : DIM, BACK);
    text(8, 100, v[2] ? "STEREO PAN" : "VOLUME TREMOLO", 2, TEXT, BACK);
    text(8, 140, "K1 RATE    K2 DEPTH", 1, DIM, BACK);
    text(8, 159, "K3 TARGET  K4 WAVE", 1, DIM, BACK);
    text(8, 181, "KEYS PLAY  SELECT TRACK", 1, DIM, BACK);
    static const char *const labels[] = {"RATE Hz", "DEPTH", "TARGET", "WAVE"};
    static const char *const waves[] = {"TRI", "SQUARE", "SAW UP", "SAW DOWN"};
    for (unsigned i = 0; i < 4; ++i) {
        char value[12];
        if (!i) {
            unsigned rate = groove_lfo_rate(v[0]);
            char fraction[12]; decimal(value, rate / 100, 1); decimal(fraction, rate % 100, 2);
            strcat(value, "."); strcat(value, fraction);
        } else if (i == 1) { decimal(value, v[i], 1); strcat(value, "%"); }
        else strcpy(value, i == 2 ? (v[i] ? "PAN" : "VOLUME") : waves[v[i]]);
        knob(i, labels[i], value, colors[i]);
    }
    text(8, 231, "LFO BACK  HOME TRACKS", 1, DIM, BACK);
}
static void tone_label(unsigned parameter, unsigned value, const fm1_param_t *p, char out[12])
{
    unsigned type = groove_source_type(track);
    if (p->names)
        strcpy(out, p->names[value]);
    else
        decimal(out,
                (int)value - (((type == GROOVE_PSG || type == GROOVE_PLUCK) && parameter == 2) ||
                                      (type == GROOVE_SAMPLE && parameter == 1)
                                  ? 24
                                  : 0),
                1);
}
static __attribute__((noinline)) void tone_draw(const uint8_t values[GROOVE_TONE_PARAMS])
{
    if (paint_rendering && (paint_top >= 195 || paint_top + PAINT_ROWS <= 32)) return;
    unsigned type = groove_source_type(track), part = tone_part(),
             pg = page == FM_ENV ? 0 : tone_pages[track][tone_slot()];
    const struct groove_view view = frame_views[track];
    uint32_t title = track | (part << 3) | (pg << 7) | (type << 12) | (view.mono << 16);
    if (cache->title_cache != title) {
        cache->title_cache = title;
        paint_fill(0, 32, 240, 163, BACK);
        text(8, 35,
             page == FM_ENV ? "SOURCE ENV" :
             type == GROOVE_303      ? "303 EDIT"
             : type == GROOVE_PSG    ? "PSG EDIT"
             : type == GROOVE_PLUCK  ? "PLUCK"
             : type == GROOVE_SAMPLE ? "SAMPLER"
                                     : "808 EDIT",
             2, colors[track], BACK);
        text(150, 38, "T", 1, colors[track], BACK);
        number(156, 38, track + 1, 1, 1, colors[track], BACK);
        number(192, 38, pg + 1, 1, 1, TEXT, BACK);
        text(198, 38, "/", 1, DIM, BACK);
        number(204, 38, page == FM_ENV ? 1 : (groove_tone_count(track, part) + 3) / 4, 1, 1, TEXT, BACK);
        static const char *const pages[] = {"FILTER", "OSCILLATOR / LEVEL", "DRIVE / SLIDE"};
        text(8, 56,
             page == FM_ENV && !groove_pad_count(track) ? source_names[type]
             : type == GROOVE_PSG                           ? "8 VOICES  YM / AY CHIPS"
             : type == GROOVE_PLUCK                       ? "8 VOICES  KARPLUS STRONG"
             : type == GROOVE_303                         ? pages[pg]
             : type == GROOVE_808 && part == GROOVE_DRUMS ? "KIT SETTINGS"
                                                          : groove_pad_name(track, part),
             1, TEXT, BACK);
        text(8, 181,
             page == FM_ENV ? (groove_pad_count(track) ? "PRESETS PART  KEYS PLAY" : "KEYS PLAY  SELECT TRACK")
             : type == GROOVE_PSG     ? "KEYS PLAY  PRESETS MODE"
             : type == GROOVE_PLUCK ? "KEYS PLAY  KNOBS EDIT"
             : type == GROOVE_303
                 ? (view.mono ? "MONO SLIDE  MONO/POLY KEYS" : "POLY 4      MONO/POLY KEYS")
             : type == GROOVE_SAMPLE ? "8 WHITE KEYS PLAY / SELECT"
                                     : page == FM_ENV ? "PRESETS DRUM  KEYS PLAY" : "PRESETS DRUM / KIT  KEYS PLAY",
             1, DIM, BACK);
        memset(cache->tile_cache, 0xff, sizeof cache->tile_cache);
    }
    if (!groove_pad_count(track)) {
        for (unsigned i = 0; i < 4; ++i) {
            unsigned parameter = tone_parameter(i);
            const fm1_param_t *p = groove_tone_parameter(track, 0, parameter);
            if (!p) continue;
            unsigned value = values[parameter];
            if (cache->tile_cache[i] == value) continue;
            cache->tile_cache[i] = value;
            unsigned y = 78 + i * 24;
            char label[12];
            tone_label(parameter, value, p, label);
            text(8, y, p->name, 1, DIM, BACK);
            paint_fill(56, y, 36, 7, BACK);
            text(56, y, label, 1, TEXT, BACK);
            paint_fill(100, y, 132, 8, PANEL);
            unsigned width = value * 132U / p->max;
            if (width)
                paint_fill(100, y, width, 8, colors[i]);
        }
    } else {
        unsigned count = type == GROOVE_SAMPLE ? groove_pad_count(track) : GROOVE_DRUMS + (page != FM_ENV);
        for (unsigned i = 0; i < count; ++i) {
            unsigned selected = i == part;
            if (cache->tile_cache[i] == selected)
                continue;
            cache->tile_cache[i] = selected;
            unsigned x = 8 + (i % 4) * 57, y = 74 + (i / 4) * 25;
            uint16_t bg = selected ? colors[track] : PANEL;
            paint_fill(x, y, 53, 22, bg);
            text(x + 4, y + 8, groove_pad_label(track, i), 1, selected ? BACK : TEXT, bg);
        }
    }
}
static __attribute__((noinline)) void mix_draw(const struct groove_view v[8])
{
    if (paint_rendering && (paint_top >= 184 || paint_top + PAINT_ROWS <= 32)) return;
    unsigned list[8], count = tracks_on(list);
    unsigned bank = track_row(list, count, track) / 4 | count << 4;
    if (cache->title_cache != bank) {
        cache->title_cache = bank;
        paint_fill(0, 32, 240, 33, BACK);
        char title[] = "MIX  8 TRACKS"; title[5] = (char)('0' + count);
        text(8, 35, title, 1, TEXT, BACK);
        text(8, 51, "KEYS 1-8 MUTE  9-16 SOLO", 1, DIM, BACK);
    }
    for (unsigned i = 0; i < 16; ++i) {
        unsigned x = 8 + (i % 4) * 57, y = 72 + (i / 4) * 29;
        if ((i & 7U) >= count) {
            if (cache->tile_cache[i] != 0xfffffffeU) { cache->tile_cache[i] = 0xfffffffeU; paint_fill(x, y, 53, 25, BACK); }
            continue;
        }
        unsigned t = list[i & 7U], on = i < 8 ? v[t].muted : v[t].solo;
        uint32_t sig = on | ((t == track) << 1) | (t << 2);
        if (sig == cache->tile_cache[i])
            continue;
        cache->tile_cache[i] = sig;
        uint16_t bg = on ? colors[t] : PANEL;
        paint_fill(x, y, 53, 25, bg);
        if (t == track)
            frame(x, y, 53, 25, TEXT);
        text(x + 7, y + 5, i < 8 ? "MUTE" : "SOLO", 1, on ? BACK : DIM, bg);
        number(x + 37, y + 5, t + 1, 1, 1, on ? BACK : colors[t], bg);
    }
}
static void radio_line(unsigned slot, unsigned y, const char *value, uint16_t color)
{
    uint32_t sig = signature(color, value, (unsigned)strlen(value));
    if (cache->tile_cache[slot] == sig) return;
    cache->tile_cache[slot] = sig;
    paint_fill(8, y, 224, 7, BACK);
    text(8, y, value, 1, color, BACK);
}
static __attribute__((noinline)) void draw_ble(const struct fm1_ble_status *status)
{
    static const char *const states[] = {"OFF", "IDLE", "WAITING FOR DEVICE",
        "SCANNING", "CONNECTING", "FINDING MIDI", "CONNECTED", "MIDI READY", "DISCONNECTING"};
    static const char *const errors[] = {
        "", "STACK BUSY", "TIMED OUT", "NOT BLE MIDI", "GATT FAILED", "LINK LOST"};
    unsigned on = (frame_radio_flags & GROOVE_RADIO_ON) != 0;
    unsigned midi = frame_radio_flags & GROOVE_RADIO_MIDI ? 1U + frame_radio_role : 0;
    if (cache->title_cache != ble_view) {
        cache->title_cache = ble_view;
        memset(cache->row_cache, 0xff, sizeof cache->row_cache);
        memset(cache->tile_cache, 0xff, sizeof cache->tile_cache);
        paint_fill(0, 0, 240, 240, BACK);
        paint_fill(0, 29, 240, 1, PANEL);
        text(8, 8, ble_view ? "MIDI HOST" : "BLUETOOTH", 2, ACCENT, BACK);
    }
    const char *state = !on ? "BLUETOOTH OFF" : !frame_radio.ready ? "RADIO AVAILABLE ON DEVICE"
        : status->pending ? "APPLYING SETTINGS"
        : !midi ? "MIDI OFF" : status->state == FM1_BLE_OFF ? "STARTING MIDI"
        : status->state <= FM1_BLE_DISCONNECTING ? states[status->state] : "UNKNOWN";
    char progress[40];
    if (on && frame_radio.ready && (status->pending || status->state == FM1_BLE_SCANNING ||
        status->state == FM1_BLE_CONNECTING || status->state == FM1_BLE_DISCOVERING)) {
        unsigned n = (unsigned)strlen(state);
        memcpy(progress, state, n);
        progress[n++] = ' ';
        decimal(progress + n, (int)ble_seconds, 1);
        n = (unsigned)strlen(progress);
        progress[n++] = 'S'; progress[n] = 0;
        state = progress;
    }
    radio_line(0, 39, state, on ? GREEN : DIM);
    if (!ble_view) {
        static const char *const labels[] = {"K1 BLUETOOTH", "K2 BT AUDIO", "K3 BLE ROLE", "K4 CLOCK"};
        unsigned values[] = {on, (frame_radio_flags & GROOVE_RADIO_AUDIO) != 0, midi, groove_clock_mode()};
        const char *const names[] = {on ? "ON" : "OFF", values[1] ? "ON" : "OFF",
            midi == 2 ? "HOST" : midi == 1 ? "DEVICE" : "OFF", values[3] ? "MIDI" : "INT"};
        for (unsigned i = 0; i < 4; ++i) {
            uint32_t sig = values[i] | (on << 8);
            if (cache->row_cache[i] == sig) continue;
            cache->row_cache[i] = sig;
            unsigned y = 61 + i * 30;
            paint_fill(8, y, 224, 20, BACK);
            text(8, y + 4, labels[i], 1, TEXT, BACK);
            text(146, y, names[i], 2, i && i < 3 && !on ? DIM : ACCENT, BACK);
        }
        const char *audio = !on || !values[1] ? "AUDIO OFF" : frame_radio.audio_playing ? "AUDIO PLAYING"
            : frame_radio.audio_connected ? "AUDIO CONNECTED" : "AUDIO WAITING FOR CONNECTION";
        radio_line(1, 184, audio, frame_radio.audio_playing ? GREEN : DIM);
        radio_line(2, 196, ble_action ? "> FORGET MIDI PAIRS" : "> MIDI DEVICE LIST (HOST)", ACCENT);
    } else {
        for (unsigned i = 0; i < FM1_BLE_MAX_DEVICES; ++i) {
            const struct fm1_ble_device *device = &frame_devices[i];
            uint32_t sig = signature(i == ble_device, device, sizeof *device);
            sig = sig * 33U + (i < status->count);
            if (!status->count) sig = sig * 33U + status->state;
            if (cache->row_cache[i] == sig) continue;
            cache->row_cache[i] = sig;
            unsigned y = 60 + i * 17;
            uint16_t bg = i < status->count && i == ble_device ? PANEL : BACK;
            paint_fill(8, y, 224, 15, bg);
            if (i < status->count) {
                number(12, y + 4, i + 1, 1, 1, ACCENT, bg);
                text(27, y + 4, device->name[0] ? device->name : "UNNAMED MIDI DEVICE", 1, TEXT, bg);
                char signal[12];
                decimal(signal, device->rssi, 1);
                text(204, y + 4, signal, 1, DIM, bg);
            } else if (!i)
                text(12, y + 4, status->state == FM1_BLE_SCANNING ? "LOOKING FOR MIDI DEVICES..."
                    : "NO DEVICES - SELECT SCAN BELOW", 1, DIM, bg);
        }
        static const char *const actions[] = {"> CONNECT SELECTED", "> SCAN", "> DISCONNECT", "> SETTINGS"};
        radio_line(1, 200, actions[ble_action], ACCENT);
    }
    const char *error = ble_forget == 1 ? "FORGET MIDI PAIRS? SAVE YES / HOME NO"
        : ble_forget == 2 && !status->pending && !status->error ? "PAIR AGAIN; FORGET FM1 ON PEER TOO"
        : groove_settings_status() ? "SETTINGS NOT SAVED - RETRY"
        : ble_result == -2 ? "BUSY - RETRY" : ble_result == -3 ? "RADIO AVAILABLE ON DEVICE"
        : ble_result ? "COMMAND UNAVAILABLE"
        : status->error <= FM1_BLE_LINK_LOST ? errors[status->error] : "";
    radio_line(3, 213, error, AMBER);
    radio_line(4, 229, "PRESETS ACTION  SAVE OK  HOME EXIT", DIM);
}
static __attribute__((noinline)) void project_draw(void)
{
    if (project_drawn_revision != groove_project_revision())
        project_refresh();
    char name[13];
    groove_project_name(name);
    uint32_t sig = signature(project_slot, project_stored, 12);
    sig = signature(sig, &project_stored_result, sizeof project_stored_result);
    if (cache->title_cache != sig) {
        cache->title_cache = sig;
        paint_fill(8, 40, 224, 7, BACK);
        text(8, 40, "USER", 1, DIM, BACK);
        number(38, 40, project_slot + 1, 2, 1, ACCENT, BACK);
        text(52, 40, "/16", 1, DIM, BACK);
        text(78, 40, project_stored_result < 0 ? "READ ERROR" : project_stored, 1, TEXT, BACK);
    }
    sig = signature(name_cursor, name, 12);
    if (cache->middle_cache != sig) {
        cache->middle_cache = sig;
        paint_fill(8, 77, 144, 18, BACK);
        text(8, 77, name, 2, ACCENT, BACK);
        paint_fill(8 + name_cursor * 12, 93, 10, 2, ACCENT);
    }
    sig = project_reload;
    if (cache->row_cache[0] != sig) {
        cache->row_cache[0] = sig;
        paint_fill(8, 126, 224, 26, BACK);
        text(8, 126, project_reload ? "OVERWRITE SELECTED SLOT?" : "SAVE WRITE PROJECT", 1, TEXT, BACK);
        text(8, 145, project_reload ? "SAVE CONFIRM  HOME CANCEL" : "K1 CURSOR  K2 LETTER", 1, DIM, BACK);
    }
    if (cache->hint_cache != 1U) {
        cache->hint_cache = 1U;
        text(8, 59, "WORKING NAME", 1, DIM, BACK);
        text(8, 105, "SELECT / PRESETS CHOOSE SLOT", 1, DIM, BACK);
        text(8, 224, "HOME CANCEL  EDIT SOUND", 1, DIM, BACK);
    }
    sig = (unsigned)(project_result + 16) | (project_operation << 16);
    if (cache->row_cache[1] == sig) return;
    cache->row_cache[1] = sig;
    const char *status = project_result == GROOVE_PROJECT_EMPTY     ? "NO VALID SAVE"
                         : project_result == GROOVE_PROJECT_TUNING_SPACE ? "REDUCE SAMPLE BANK"
                         : project_result == GROOVE_PROJECT_MEMORY  ? "NOT ENOUGH MEMORY"
                         : project_result == GROOVE_PROJECT_INVALID ? "INVALID PROJECT"
                         : project_result == FM1_FLASH_BUSY         ? "FLASH BUSY - RETRY"
                         : project_result == FM1_FLASH_UNAVAILABLE  ? "FLASH NOT READY"
                         : project_result                           ? "FLASH ERROR - RETRY"
                         : project_operation == 1                   ? "SAVED"
                         : project_operation == 3                   ? "SAVING"
                                                                    : "READY";
    paint_fill(8, 180, 224, 7, BACK);
    text(8, 180, status, 1, project_result ? AMBER : GREEN, BACK);
}
static __attribute__((noinline)) void preset_draw(void)
{
    uint32_t sig = signature(preset_slot | (preset_bank << 8),
                             project_stored, 12);
    sig = signature(sig, &project_result, sizeof project_result);
    if (cache->middle_cache == sig) return;
    cache->middle_cache = sig;
    paint_fill(0, 30, 240, 210, BACK);
    text(8, 42, preset_bank ? "FACTORY PRESETS" : "USER PROJECTS", 1, DIM, BACK);
    number(8, 65, preset_slot + 1, 2, 2, ACCENT, BACK);
    text(38, 65, "/16", 2, DIM, BACK);
    text(8, 97, project_stored_result < 0 ? "READ ERROR" : project_stored, 2, TEXT, BACK);
    text(8, 127, "SELECT / PRESETS LOAD", 1, TEXT, BACK);
    text(8, 148, "PLAY LOAD + RUN   SAVE PROJECT", 1, TEXT, BACK);
    text(8, 170, "WHITE KEYS 1-16 LOAD DIRECTLY", 1, DIM, BACK);
    text(8, 191, "K1 BANK: USER / FACTORY", 1, DIM, BACK);
    text(8, 213, project_result == GROOVE_PROJECT_EMPTY ? "EMPTY SLOT - CHOOSE ANOTHER" :
         project_result ? "LOAD FAILED - CURRENT KEPT" : "HOME BACK   HOME+SAVE UNDO", 1,
         project_result ? AMBER : DIM, BACK);
}
static __attribute__((noinline)) void name_draw(void)
{
    const uint8_t *patch = frame_patch;
    uint32_t sig = signature(name_cursor, patch + 145, 10);
    if (cache->middle_cache == sig)
        return;
    cache->middle_cache = sig;
    if (cache->title_cache != 1U) {
        cache->title_cache = 1U;
        text(8, 40, "DX7 PATCH NAME", 1, TEXT, BACK);
        text(8, 120, "SELECT CURSOR  K1 LETTER", 1, TEXT, BACK);
        text(8, 145, "SAVE STORES WITH PROJECT", 1, DIM, BACK);
        text(8, 171, "WEB IMPORT / EXPORT .SYX", 1, DIM, BACK);
        text(8, 225, "HOME EXIT  EDIT SOUND", 1, DIM, BACK);
    }
    paint_fill(8, 76, 120, 19, BACK);
    char name[11];
    for (unsigned i = 0; i < 10; ++i)
        name[i] = patch[145 + i] >= 32 && patch[145 + i] <= 126 ? (char)patch[145 + i] : '?';
    name[10] = 0;
    text(8, 76, name, 2, ACCENT, BACK);
    paint_fill(8 + name_cursor * 12, 93, 10, 2, ACCENT);
}
static __attribute__((noinline)) void effects_draw(void)
{
    const uint8_t *values = frame_effects;
    unsigned title = 1U + track + effects_page * 8U;
    if (cache->title_cache != title) {
        cache->title_cache = title;
        paint_fill(8, 40, 224, 36, BACK);
        if (effects_page) text(8, 40, effects_page == 2 ? "DELAY / SEQ TAP" : "SHARED FX / ALL TRACKS", 1, TEXT, BACK);
        else {
            text(8, 40, "TRACK", 1, TEXT, BACK);
            number(44, 40, track + 1U, 1, 1, ACCENT, BACK);
            text(60, 40, source_names[frame_views[track].type], 1, TEXT, BACK);
        }
        text(8, 64, "PRESETS: TRACK / SHARED / DELAY", 1, DIM, BACK);
    }
    static const char *const shared[4] = {"REV TIME", "DLY TIME", "FEEDBACK", "RETURN"};
    static const char *const local[4] = {"REV SEND", "DLY SEND", "TRK VOL", "ALL RET"};
    static const char *const delay[4] = {"SYNC", "TIME MS", "BPM", "FEEDBACK"};
    static const char *const division[] = {"1/32T", "1/32", "1/16T", "1/16", "1/8T", "1/16D", "1/8", "1/8D", "1/4"};
    const char *const *labels = effects_page == 2 ? delay : effects_page ? shared : local;
    for (unsigned i = 0; i < 4; ++i) {
        unsigned value = effects_page == 2 && !i ? values[1] : values[i], synced = groove_delay_synced(values[1]);
        const char *label = labels[i];
        char display[12];
        if (effects_page == 2 && !i) strcpy(display, synced ? "ON" : "OFF");
        else if (effects_page && i == 1 && synced) {
            label = "DIVISION"; strcpy(display, division[values[1] - GROOVE_DELAY_SYNC]);
        } else if (effects_page == 2 && i == 2 && frame_views[track].clock_mode) {
            strcpy(display, "MIDI");
        } else {
            if (effects_page && i == 1) value = (groove_delay_ticks() * 80U + 220U) / 441U;
            else if (effects_page == 2) value = i == 2 ? frame_views[track].tempo : values[2];
            decimal(display, (int)value, 1);
        }
        /* Knob cache covers labels as well as values when FREE/SYNC changes. */
        if (cache->row_cache[i] != (value | (synced << 16) | ((unsigned)frame_views[track].clock_mode << 17))) {
            cache->row_cache[i] = (value | (synced << 16) | ((unsigned)frame_views[track].clock_mode << 17));
            paint_fill(8, 88 + i * 22, 224, 18, BACK);
            text(8, 91 + i * 22, label, 1, TEXT, BACK);
            text(164, 91 + i * 22, display, 1, ACCENT, BACK);
            if (effects_page && i == 1 && !synced) text(190, 91 + i * 22, "MS", 1, DIM, BACK);
            if (!effects_page && i < 2) text(190, 91 + i * 22, "%", 1, DIM, BACK);
        }
        knob(i, label, display, colors[i]);
    }
}
static void leds(const struct groove_view *v, unsigned visible)
{
    uint32_t bits = 0;
    unsigned first = step_first(v), blink = (frame_time / 250U) & 1U;
    if (visible == STEPS && !writing) {
        uint64_t lane =
            groove_pad_count(track) != 0 ? groove_drum_steps(track, drum) : v->active_steps;
        for (unsigned i = 0; i < 16; ++i)
            if ((lane >> (first + i)) & 1U)
                bits |= 1U << white_keys[i];
        if (v->playing && (v->play_step & ~15U) == first)
            bits ^= 1U << white_keys[v->play_step & 15U];
    } else if (visible == GK_PERF && gk_seq_page) {
        /* SEQ page: keys show the steps of the selected lane (or pitch) in the key window. */
        unsigned sc = gk_seq_sel / GK_SLOTS, sl = gk_seq_sel % GK_SLOTS;
        const struct gk_pattern *p = gk_seq_pattern(sc, sl);
        if (p) {
            unsigned w = gk_seq_window(p), first = gk_seq_keys * w, len = p->bars * gk_grid_steps(p->grid);
            int play = gk_seq_play_step(sc, sl);
            gk_seq_view(sc, sl, &gk_v);
            for (unsigned i = 0; i < w && first + i < len; ++i) {
                unsigned st = first + i, on = gk_seq_row < GK_LANES ? (gk_v.drum[st] >> gk_seq_row) & 1U : gk_v.note[st] == gk_seq_pitch;
                if ((int)st == play) on ^= 1U;
                if (on) bits |= 1U << white_keys[i];
            }
        }
    } else if (visible == GK_PERF && gk_on_pads()) {
        uint32_t pads = gk_pad_leds(blink);
        for (unsigned i = 0; i < 16; ++i)
            if ((pads >> i) & 1U) bits |= 1U << white_keys[i];
    } else if (visible == PRESET_BROWSER) {
        bits = 1U << white_keys[preset_slot];
    } else if (visible == MIX) {
        unsigned list[8], count = tracks_on(list);
        for (unsigned r = 0; r < count; ++r) {
            if (frame_views[list[r]].muted)
                bits |= 1U << white_keys[r];
            if (frame_views[list[r]].solo)
                bits |= 1U << white_keys[r + 8];
        }
    } else
        for (unsigned key = 0; key < 27; ++key)
            if (key_note[key] != 0xff)
                bits |= 1U << key;
    if (visible == FM_EDIT) {
        for (unsigned i = 0; i < 10; ++i) bits &= ~(1U << edit_keys[i]);
        for (unsigned i = 0; i < 6; ++i)
            if (!(frame_controls.operators & (1U << i))) bits |= 1U << edit_keys[i];
        if (op < 8) {
            bits &= ~(1U << edit_keys[op]);
            if (!blink) bits |= 1U << edit_keys[op];
        }
        bits |= 1U << edit_keys[frame_controls.mono ? 8 : 9];
    } else if (visible == TONE_EDIT && v->type == GROOVE_303) {
        bits &= ~((1U << edit_keys[8]) | (1U << edit_keys[9]));
        bits |= 1U << edit_keys[v->mono ? 8 : 9];
    }
    uint32_t changed = bits ^ led_cache;
    for (unsigned key = 0; key < 27; ++key)
        if (changed & (1U << key))
            fm1_led_set(key + 14, (bits >> key) & 1U);
    led_cache = bits;
    unsigned step_pages = visible == STEPS || visible == ACTIONS;
    unsigned gk_seq_lit = visible == GK_PERF && gk_seq_page;
    const struct gk_pattern *gk_seq_p = gk_seq_lit ? gk_seq_pattern(gk_seq_sel / GK_SLOTS, gk_seq_sel % GK_SLOTS) : NULL;
    unsigned gk_home_oct = visible == GK_PERF && gk_track_page && !gk_fx_page && !gk_song_page;
    bits = ((gk_seq_lit ? gk_seq_keys > 0 : step_pages ? first > 0 : gk_home_oct ? gk_bass_oct < 0 : octave < 0) << OCT_DOWN)
        | ((gk_seq_lit ? gk_seq_keys + 1U < gk_seq_windows(gk_seq_p) : step_pages ? first + 16 < v->sequence_length : gk_home_oct ? gk_bass_oct > 0 : octave > 0) << OCT_UP)
        | ((visible == OVERVIEW) << HOME) | ((visible == EFFECTS || (visible == GK_PERF && gk_fx_page && gk_fx_page <= GK_FX_MAIN)) << FX)
        | ((visible == GK_PERF && gk_song_page) << SAVE)
        | (((visible != GK_PERF && groove_arp_enabled(track) != 0) || (visible == GK_PERF && (gk_arp_state() & 1U))) << ARP)
        | (((visible == FM_EDIT && (fm_group == 4 || fm_group == 5)) || (visible == GK_PERF && ((gk_seq_page && gk_seq_curmode) || gk_fx_page > GK_FX_MAIN))) << SCL)
        | ((visible == STEPS || visible == ACTIONS || visible == STEP_EDIT || visible == RHYTHM || (visible == GK_PERF && gk_seq_page)) << SEQ)
        | ((writing != 0) << REC)
        | ((v->playing != 0) << PLAY) | ((visible == MIX || (visible == GK_PERF && gk_glo_page)) << GLO)
        | ((visible == FM_EDIT || visible == TONE_EDIT || visible == FM_QUICK || visible == STEP_EDIT || (visible == GK_PERF && gk_osc_page && !gk_seq_page)) << EDIT)
        | ((visible == FM_ENV || (visible == GK_PERF && gk_mod_page == GK_MOD_ENV && !gk_seq_page)) << ENV)
        | ((visible == FM_LFO || (visible == GK_PERF && gk_mod_page == GK_MOD_LFO && !gk_seq_page)) << LFO)
        | ((visible == PROJECT || visible == SOURCE || (visible == ACTIONS && action_confirm)) << SAVE);
    changed = bits ^ button_led_cache;
    for (unsigned key = 0; key < 14; ++key)
        if (changed & (1U << key)) fm1_led_set(key, (bits >> key) & 1U);
    button_led_cache = (uint16_t)bits;
}
static __attribute__((noinline)) void edit_page_draw(unsigned visible)
{
    if (paint_rendering && paint_top + PAINT_ROWS <= 32) return;
    if (!paint_rendering) {
        uint32_t sig = visible * 33U + action + (action_confirm << 8);
        sig = sig * 33U + cursor;
        sig = sig * 33U + source_preview;
        sig = sig * 33U + (unsigned)source_result;
        for (unsigned i = 0; i < 7; ++i) sig = sig * 33U + groove_step_setting(track, cursor, i);
        for (unsigned i = 0; i < 3; ++i) sig = sig * 33U + groove_sequence_setting(i);
        sig = sig * 33U + groove_sequence_count_in();
        sig = sig * 33U + frame_views[track].volume;
        if (notice) sig = signature(sig, notice, (unsigned)strlen(notice));
        if (visible == FM_QUICK) {
            sig = signature(sig, frame_patch, 156);
            sig = sig * 33U + frame_views[track].program;
            sig = sig * 33U + frame_views[track].modified;
        }
        if (visible == ARP_EDIT) {
            sig = sig * 33U + track + (groove_arp_enabled(track) << 8) + (arp_page << 9);
            for (unsigned i = 0; i < 6; ++i) sig = sig * 33U + groove_arp_setting(track, i);
        }
        if (cache->middle_cache == sig) return;
        cache->middle_cache = sig;
    }
    paint_fill(0, 32, 240, 208, BACK);
    memset(cache->foot_cache, 0xff, sizeof cache->foot_cache);
    if (visible == SOURCE) {
        text(8, 42, "SELECT SOUND SOURCE", 1, TEXT, BACK);
        text(8, 78, source_names[source_preview], 2, ACCENT, BACK);
        text(8, 120, "SAVE APPLY  HOME CANCEL", 1, TEXT, BACK);
        text(8, 148, "NEW SOURCE RESETS ITS TIMBRE", 1, DIM, BACK);
        text(8, 165, "DRUM / PITCH CHANGE CLEARS STEPS", 1, AMBER, BACK);
        text(8, 196, source_result ? "NOT ENOUGH MEMORY - RETRY" : "UNDO IN HOLD SEQ MENU", 1, source_result ? AMBER : DIM, BACK);
        text(8, 231, "ALGO / K2 CHOOSE  SAVE APPLY", 1, DIM, BACK);
    } else if (visible == ACTIONS) {
        if (action_confirm) text(8, 38, "REPLACE PATTERN DATA?", 1, AMBER, BACK);
        else {
            text(8, 38, "T", 1, DIM, BACK); number(16, 38, track + 1, 1, 1, TEXT, BACK);
            text(36, 38, "STEP", 1, DIM, BACK); number(68, 38, cursor + 1, 2, 1, ACCENT, BACK);
            text(94, 38, "PAGE", 1, DIM, BACK); number(126, 38, cursor / 16 + 1, 1, 1, ACCENT, BACK);
            unsigned count = groove_edit_clipboard_count();
            text(154, 38, count == 1 ? "CLIP STEP" : count == 16 ? "CLIP PAGE" : count ? "CLIP TRACK" : "CLIP EMPTY", 1, DIM, BACK);
        }
        unsigned first = action < 4 ? 0 : action > ACTION_COUNT - 5 ? ACTION_COUNT - 8 : action - 3;
        for (unsigned i = 0; i < 8; ++i) {
            unsigned at = first + i, y = 57 + i * 19;
            uint16_t bg = at == action ? PANEL : BACK;
            paint_fill(6, y, 228, 17, bg);
            text(10, y + 5, actions[at], 1, at == action ? ACCENT : DIM, bg);
        }
        text(8, 213, notice ? notice : "SELECT ACTION  SAVE EXECUTE", 1, TEXT, BACK);
        text(8, 231, action_confirm ? "SAVE CONFIRM   HOME CANCEL" : "PRESETS STEP  OCT PAGE  SAVE DO", 1, DIM, BACK);
    } else if (visible == ARP_EDIT) {
        text(8, 40, "ARPEGGIATOR", 2, ACCENT, BACK);
        text(184, 40, "T", 2, colors[track], BACK);
        number(198, 40, track + 1, 1, 2, colors[track], BACK);
        text(8, 72, !groove_arp_enabled(track) ? "OFF - TAP ARP TO ENABLE" : groove_arp_setting(track, 5) ? "ON - HOLD LATCHES YOUR CHORD" : "ON - HOLD KEYS TO PLAY", 1, TEXT, BACK);
        text(8, 96, "SELECT TRACK  K1-K4 ADJUST", 1, DIM, BACK);
        text(8, 118, "RATE FOLLOWS BPM / MIDI CLOCK", 1, DIM, BACK);
        text(8, 140, arp_page ? "RELEASE ALL KEYS FOR A NEW CHORD" : groove_pad_count(track) ? "DRUMS: RANGE / GATE UNAVAILABLE" : "UP / DOWN / UP-DOWN / RANDOM", 1, DIM, BACK);
        text(8, 162, "SETTINGS SAVED WITH PROJECT", 1, DIM, BACK);
        text(8, 180, arp_page ? "2/2 SWING / HOLD  ALGO PAGE" : "1/2 NOTES  ALGO PAGE", 1, ACCENT, BACK);
        static const char *const rates[] = {"1/4", "1/8", "1/16", "1/32"};
        static const char *const modes[] = {"UP", "DOWN", "UP-DN", "RANDOM"};
        char range[12], gate[12];
        decimal(range, groove_arp_setting(track, 2) + 1, 1); strcat(range, " OCT");
        decimal(gate, (groove_arp_setting(track, 3) + 1) * 25, 1); strcat(gate, "%");
        if (!arp_page) {
            knob(0, "RATE", rates[groove_arp_setting(track, 0)], colors[0]);
            knob(1, "DIRECTION", modes[groove_arp_setting(track, 1)], colors[1]);
            knob(2, "RANGE", groove_pad_count(track) ? "--" : range, colors[2]);
            knob(3, "GATE", groove_pad_count(track) ? "--" : gate, colors[3]);
        } else {
            char swing[12]; decimal(swing, groove_arp_setting(track, 4), 1); strcat(swing, "%");
            knob(0, "SWING", swing, colors[0]);
            knob(1, "HOLD", groove_arp_setting(track, 5) ? "ON" : "OFF", colors[1]);
            knob(2, "-", "--", colors[2]); knob(3, "-", "--", colors[3]);
        }
        text(8, 231, notice ? notice : "ARP ON/OFF   HOME BACK", 1, DIM, BACK);
    } else {
        text(8, 40, "DX7 QUICK EDIT", 2, ACCENT, BACK);
        char name[11]; memcpy(name, frame_patch + 145, 10); name[10] = 0;
        number(8, 76, frame_views[track].program + 1, 3, 1, ACCENT, BACK);
        text(26, 76, "/128", 1, DIM, BACK);
        text(56, 76, frame_views[track].modified ? "*" : " ", 1, AMBER, BACK);
        text(70, 72, name, 2, TEXT, BACK);
        text(8, 102, "PRESETS SELECT VOICE", 1, TEXT, BACK);
        text(8, 126, "HOLD EDIT OPERATOR PARAMETERS", 1, DIM, BACK);
        text(8, 148, "ENV ENVELOPE    LFO MODULATION", 1, DIM, BACK);
        text(8, 170, "SEL SCALING     KEYS PLAY", 1, DIM, BACK);
        static const char *const labels[] = {"ALGORITHM", "FEEDBACK", "TRANSPOSE", "LEVEL"};
        int values[] = {frame_patch[134] + 1, frame_patch[135], (int)frame_patch[144] - 24, frame_views[track].volume};
        for (unsigned i = 0; i < 4; ++i) { char value[12]; decimal(value, values[i], 1); knob(i, labels[i], value, colors[i]); }
        text(8, 231, "EDIT BACK  HOLD EDIT MORE", 1, DIM, BACK);
    }
}
/* ---------------------------------------------------------------- GK page */
static const char *const gk_labels[16][2] = {
    {"INTRO", "1"}, {"INTRO", "2"}, {"OUTRO", "1"}, {"OUTRO", "2"},
    {"VAR", "1"}, {"VAR", "2"}, {"VAR", "3"}, {"VAR", "4"},
    {"FILL", "1"}, {"FILL", "2"}, {"FILL", "3"}, {"FILL", "4"},
    {"MUTE", "BASS"}, {"MUTE", "DRUMS"}, {"SCENE", "1"}, {"SCENE", "2"}};
static const uint8_t gk_pad_slots[12] = {GK_I1, GK_I2, GK_O1, GK_O2, GK_V1, GK_V2, GK_V3, GK_V4,
                                         GK_F1, GK_F2, GK_F3, GK_F4};
static void gk_center(unsigned x, unsigned y, unsigned w, const char *t, uint16_t color, uint16_t bg)
{
    unsigned n = (unsigned)strlen(t) * 6U;
    text(x + (w > n ? (w - n) / 2U : 0U), y, t, 1, color, bg);
}
static const char *const gk_lane_names[GK_LANES] = {"KK", "SN", "CH", "OH", "CP", "LT", "HT", "CR"};
/* Each drum lane's colour on the SEQ grid: kick red, snare orange, closed hat yellow,
 * open hat lime, clap cyan, low tom blue, high tom violet, crash magenta. */
static const uint16_t gk_lane_colors[GK_LANES] = {0xf8a2, 0xfd20, 0xffe0, 0x87e0, 0x07ff, 0x3c9f, 0xa81f, 0xf81f};
static uint16_t gk_half(uint16_t c) { return (uint16_t)((c >> 1) & 0x7befU); }
static const char *const gk_note_names[12] = {"C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"};
static void gk_note_name(char out[6], unsigned note)
{
    strcpy(out, gk_note_names[note % 12U]);
    size_t n = strlen(out); int oct = (int)(note / 12U) - 1;
    if (oct < 0) { out[n++] = '-'; oct = 1; }
    out[n] = (char)('0' + oct); out[n + 1] = 0;
}
/* SEQ page, y 82..239: one bar of the slot's grid. Drums: 8 lanes as rows.
 * Bass: a piano roll, one octave around the chosen pitch. */
static __attribute__((noinline)) void gk_seq_draw(void)
{
    unsigned sc = gk_seq_sel / GK_SLOTS, sl = gk_seq_sel % GK_SLOTS;
    const struct gk_pattern *p = gk_seq_pattern(sc, sl);
    if (!p) return;
    unsigned spb = gk_grid_steps(p->grid), len = p->bars * spb, w = gk_seq_window(p);
    unsigned first = gk_seq_keys * w, bar = first / spb, bar_first = bar * spb;
    int play = gk_seq_play_step(sc, sl);
    unsigned showing = gk_seq_msg && frame_time - gk_seq_msg_ms < 1500U;
    uint32_t sig = signature(0x5e9U + gk_seq_sel * 131U + gk_seq_row * 7U + gk_seq_pitch * 977U + gk_seq_keys * 31U +
                             (uint32_t)(play + 1) * 7919U + showing * 3U + gk_seq_vel * 13U + gk_seq_len * 17U +
                             (uint32_t)(gk_seq_cursor + 1) * 101U + gk_seq_curmode * 50021U, p, sizeof *p);
    if (showing) sig = signature(sig, gk_seq_msg, strlen(gk_seq_msg));   /* a new message on the same pattern */
    if (paint_rendering && paint_top + PAINT_ROWS + gk_dy <= 84) return;
    if (sig == cache->hint_cache) return;
    cache->hint_cache = sig;
    paint_fill(0, 82, 240, 158, BACK);
    gk_seq_view(sc, sl, &gk_v);
    const struct gk_view *v = &gk_v;
    static const char *const grids[GK_GRIDS] = {"1/16", "1/16T", "1/8T", "ALLTRIPLETS"};
    char line[40] = "SEQ SC1 ";
    line[6] = (char)('1' + sc);
    strcat(line, gk_slot_name(sl));
    text(4, 84, line, 1, TEXT, BACK);
    char right[24]; strcpy(right, grids[p->grid < GK_GRIDS ? p->grid : 0]);
    strcat(right, "  BAR 1/1"); size_t rn = strlen(right);
    right[rn - 3] = (char)('1' + bar); right[rn - 1] = (char)('0' + p->bars);
    text(236 - 6U * (unsigned)strlen(right), 84, right, 1, ACCENT, BACK);
    /* Grid geometry: columns for one bar. */
    unsigned bass = gk_seq_row >= GK_LANES, x0 = bass ? 26U : 20U, cw = (238U - x0) / spb;
    unsigned rows = bass ? 12U : GK_LANES, rh = bass ? 9U : 14U, y0 = 96;
    unsigned low = bass ? (gk_seq_pitch / 12U) * 12U : 0;   /* bass window: one octave */
    for (unsigned r = 0; r < rows; ++r) {
        unsigned y = y0 + r * rh, value = bass ? low + 11U - r : r;   /* bass: high notes on top */
        unsigned sel = bass ? value == gk_seq_pitch : value == gk_seq_row;
        char label[6];
        if (bass) gk_note_name(label, value); else strcpy(label, gk_lane_names[r]);
        text(2, y + (rh - 7U) / 2U, label, 1, bass ? (sel ? AMBER : DIM) : sel ? gk_lane_colors[r] : gk_half(gk_lane_colors[r]), BACK);
        if (!bass && sel) paint_fill(15, y, 2, rh - 1U, AMBER);   /* the chosen lane */
        unsigned black = bass && (value % 12U == 1 || value % 12U == 3 || value % 12U == 6 || value % 12U == 8 || value % 12U == 10);
        for (unsigned c = 0; c < spb; ++c) {
            unsigned st = bar_first + c, x = x0 + c * cw;
            uint16_t ink = black ? 0x0861 : PANEL;
            unsigned accent = 0;
            if (sel) ink = 0x3186;
            if (!bass) {
                if ((v->drum[st] >> r) & 1U) {
                    unsigned dv = v->dvel[st] ? v->dvel[st] : 100U;
                    ink = dv < 70U ? gk_half(gk_lane_colors[r]) : gk_lane_colors[r];   /* soft: dimmer */
                    accent = dv >= 110U;
                }
            } else {
                /* A note covers its start step and its length. */
                for (unsigned b = 0; b <= c + bar_first && b < len; ++b) {
                    unsigned at = c + bar_first - b;
                    if (v->note[at]) {
                        if (v->note[at] == value && b < v->blen[at]) ink = b ? (sel ? 0x0410 : DIM) : (sel ? ACCENT : TEXT);
                        break;
                    }
                }
            }
            paint_fill(x, y, cw - 1U, rh - 1U, ink);
            if (accent) paint_fill(x, y, cw - 1U, 2, TEXT);   /* accented: a white top edge */
            if (gk_seq_curmode && sel && (int)st == gk_seq_cursor) {
                /* Cursor: an amber frame around the cell. */
                paint_fill(x, y, cw - 1U, 1, AMBER); paint_fill(x, y + rh - 2U, cw - 1U, 1, AMBER);
                paint_fill(x, y, 1, rh - 1U, AMBER); paint_fill(x + cw - 2U, y, 1, rh - 1U, AMBER);
            }
        }
        /* Notes off this grid (other grids' notes): thin marks where they play,
         * green, the bass ones as long as they last. */
        unsigned bw = cw * spb, t0 = bar * GK_TICKS_BAR;
        for (unsigned k = 0; k < v->off; ++k) {
            unsigned t = v->offs[k].tick, on = bass ? v->offs[k].note == value : (v->offs[k].drum >> r) & 1U;
            unsigned span = bass ? v->offs[k].blen : 1U;
            if (!on || t + span <= t0 || t >= t0 + GK_TICKS_BAR) continue;
            unsigned a = t > t0 ? t - t0 : 0, z = t + span - t0 > GK_TICKS_BAR ? GK_TICKS_BAR : t + span - t0;
            unsigned xa = x0 + a * bw / GK_TICKS_BAR, xz = x0 + z * bw / GK_TICKS_BAR, mw = bw / 24U > 2U ? bw / 24U - 1U : 2U;
            if (!bass || xz < xa + mw) xz = xa + mw;
            paint_fill(xa, y + 2U, xz - xa, rh - 5U, t >= t0 ? GREEN : 0x0320);
        }
    }
    unsigned bottom = y0 + rows * rh;
    /* Beat marks, the key window and the playhead under the grid. */
    for (unsigned c = 0; c < spb; c += spb / 4U) paint_fill(x0 + c * cw, bottom + 1U, 1, 3, DIM);
    unsigned kf = first - bar_first, kn = w < len - first ? w : len - first;
    paint_fill(x0 + kf * cw, bottom + 5U, kn * cw - 1U, 2, ACCENT);
    if (play >= (int)bar_first && play < (int)(bar_first + spb)) paint_fill(x0 + (unsigned)(play - (int)bar_first) * cw, bottom + 1U, cw - 1U, 3, GREEN);
    if (gk_seq_cursor >= (int)bar_first && gk_seq_cursor < (int)(bar_first + spb))
        paint_fill(x0 + (unsigned)(gk_seq_cursor - (int)bar_first) * cw, bottom + 1U, cw - 1U, 1, AMBER);
    /* Knob line. */
    char k[48];
    if (showing) { text(4, 218, gk_seq_msg, 1, AMBER, BACK); }
    else if (gk_seq_curmode) {
        char cur[40] = "CURSOR ";
        if (bass) { char nn[6]; gk_note_name(nn, gk_seq_pitch); strcat(cur, nn); }
        else strcat(cur, gk_lane_names[gk_seq_row]);
        strcat(cur, " STEP ");
        char d[4] = {(char)('0' + (gk_seq_cursor + 1) / 10), (char)('0' + (gk_seq_cursor + 1) % 10), 0, 0};
        strcat(cur, gk_seq_cursor + 1 < 10 ? d + 1 : d);
        text(4, 218, cur, 1, AMBER, BACK);
    } else {
        if (bass) {
            char nn[6]; gk_note_name(nn, gk_seq_pitch);
            strcpy(k, "PITCH "); strcat(k, nn); strcat(k, " LEN ");
            char d[4] = {(char)('0' + gk_seq_len / 10U), (char)('0' + gk_seq_len % 10U), 0, 0};
            strcat(k, gk_seq_len < 10 ? d + 1 : d);
            strcat(k, "  EDIT COPY/HOLD PASTE");
        } else {
            strcpy(k, gk_lane_names[gk_seq_row]); strcat(k, " VEL ");
            char d[4] = {(char)('0' + gk_seq_vel / 100U), (char)('0' + gk_seq_vel / 10U % 10U), (char)('0' + gk_seq_vel % 10U), 0};
            strcat(k, gk_seq_vel < 100 ? d + 1 : d);
            strcat(k, "  EDIT COPY/HOLD PASTE");
        }
        text(4, 218, k, 1, TEXT, BACK);
    }
    text(4, 230, gk_seq_curmode ? "K1<> K2 UP/DN EDIT +/- K3 LEN K4 NUDGE"
                 : bass ? "SELECT SCENE K4 SLOT PRST PITCH SEL CUR" : "SELECT SCENE K4 SLOT ALGO LANE SEL CUR", 1, DIM, BACK);
}
/* TRACKS view (HOME): the drum track and the bass track: sound, level, pan,
 * reverb send, mute. A track's light flashes when it plays. */
static void gk_int(char *o, int v) { char t[8]; unsigned n = 0; if (v < 0) { *o++ = '-'; v = -v; } do t[n++] = (char)('0' + v % 10); while (v /= 10); while (n) *o++ = t[--n]; *o = 0; }
/* "03 POP": a preset's number (from 1) and name (up to 15 letters). */
static void gk_preset_line(char *o, unsigned i, const char *name)
{
    o[0] = (char)('0' + (i + 1U) / 10U % 10U); o[1] = (char)('0' + (i + 1U) % 10U); o[2] = ' '; o[3] = 0;
    strncat(o, name ? name : "--", 15);
}
/* "04 LO-FI", or "U3 MY KIT" for a user preset. */
static void gk_sound_line(char *o, unsigned which, unsigned factory)
{
    unsigned u = gk_user_on(which);
    if (!u) { gk_preset_line(o, factory, which ? gk_kit_name(factory) : gk_bass_name(factory)); return; }
    o[0] = 'U'; o[1] = (char)('0' + u); o[2] = ' '; o[3] = 0;
    strncat(o, gk_user_name(which, u - 1U), 15);
}
/* "OCT +1": the bass keyboard's transposition. */
static void gk_oct_text(char *o)
{
    strcpy(o, "OCT ");
    if (gk_bass_oct > 0) strcat(o, "+");
    char v[4]; gk_int(v, gk_bass_oct); strcat(o, v);
}
static void gk_meter_bar(unsigned x, unsigned y, unsigned w, uint16_t bg)
{
    unsigned amber = 208U * 36U / 48U, red = 208U * 45U / 48U;
    paint_fill(x, y, 208, 8, bg);
    if (w) paint_fill(x, y, w < amber ? w : amber, 8, GREEN);
    if (w > amber) paint_fill(x + amber, y, (w < red ? w : red) - amber, 8, AMBER);
    if (w > red) paint_fill(x + red, y, w - red, 8, 0xf800);
}
static __attribute__((noinline)) void gk_tracks_draw(const struct gk_status *s)
{
    if (!paint_rendering) {
        unsigned h = gk_hits_take();
        for (unsigned r = 0; r < 2; ++r) if (h >> r & 1U) gk_hit_ms[r] = frame_time | 1U;
    }
    for (unsigned r = 0; r < 2; ++r) {
        unsigned y = 86 + r * 72U;
        if (paint_rendering && (y >= paint_top + PAINT_ROWS || y + 68 <= paint_top)) continue;
        struct gk_track_row t; gk_track_row(r, &t);
        unsigned lit = gk_hit_ms[r] && frame_time - gk_hit_ms[r] < 120U, sel = r == gk_track_sel;
        unsigned muted = r ? s->muted_bass : s->muted_drums;
        uint32_t sig = ((uint32_t)t.level | (uint32_t)(t.pan + 100) << 7 |
                        (uint32_t)lit << 22 | (uint32_t)sel << 23 | (uint32_t)muted << 24) * 31U + (uint32_t)(uintptr_t)t.name;
        /* The meter: the track's peak, -48..0 dB; green, amber from -12 dB, red from -3 dB. */
        int db = gke_meter_db(r);
        unsigned mw = db <= -48 ? 0U : (unsigned)(db + 48) * 208U / 48U;
        if (sig == cache->tile_cache[r]) {
            if (mw == cache->meter_cache[r]) continue;
            cache->meter_cache[r] = mw;
            gk_meter_bar(22, y + 36, mw, sel ? BACK : PANEL);
            continue;
        }
        cache->tile_cache[r] = sig; cache->meter_cache[r] = mw;
        uint16_t bg = sel ? PANEL : BACK;
        paint_fill(2, y, 236, 68, bg);
        if (!sel) frame(2, y, 236, 68, PANEL);
        paint_fill(8, y + 8, 8, 8, lit ? GREEN : sel ? BACK : PANEL);
        text(22, y + 5, r ? "BASS" : "DRUMS", 2, sel ? AMBER : muted ? DIM : TEXT, bg);
        if (muted) text(190, y + 8, "MUTED", 1, AMBER, bg);
        char name[20] = ""; strncat(name, t.name ? t.name : "--", 19);
        text(22, y + 23, name, 1, sel ? TEXT : DIM, bg);
        gk_meter_bar(22, y + 36, mw, sel ? BACK : PANEL);
        char line[40] = "LEVEL ", v[8];
        gk_int(v, t.level); strcat(line, v); strcat(line, "   PAN ");
        if (t.pan > -3 && t.pan < 3) strcat(line, "C");
        else { v[0] = t.pan < 0 ? 'L' : 'R'; gk_int(v + 1, t.pan < 0 ? -t.pan : t.pan); strcat(line, v); }
        text(22, y + 52, line, 1, TEXT, bg);
    }
    if (cache->hint_cache != 0x7a12U + (unsigned)(gk_bass_oct + 2)) {
        cache->hint_cache = 0x7a12U + (unsigned)(gk_bass_oct + 2);
        paint_fill(0, 229, 240, 11, BACK);
        char h[40] = "K1 LVL K2 PAN K3 SND K4 TRK  ", o[16]; gk_oct_text(o); strcat(h, o);
        text(4, 231, h, 1, DIM, BACK);
    }
}
/* Preset lists (HOME 3rd and 4th press): the drum kits or the bass presets, then
 * USER 1-8; the one playing highlighted; K3 chooses. SAVE opens the save view. */
static unsigned gk_usave, gk_usave_slot, gk_usave_cur, gk_usave_confirm;   /* save view: on, USER slot, name cursor */
static char gk_usave_name[GK_NAME + 1];
static uint32_t gk_usave_ms, gk_usave_msg_ms;
static const char *gk_usave_msg;
/* A 16-letter name: move the cursor, change the letter (space A-Z 0-9 -), delete, insert a space. */
static void gk_name_knobs(char *n, unsigned *cur, int move, int letter, int del, int ins)
{
    static const char chars[] = " ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-";
    enum { NCH = sizeof chars - 1 };
    for (unsigned i = 0; i < GK_NAME; ++i) if (!n[i]) n[i] = ' ';
    n[GK_NAME] = 0;
    unsigned c = *cur < GK_NAME ? *cur : 0;
    if (move) { int v = (int)c + move; c = (unsigned)(v < 0 ? 0 : v >= GK_NAME ? GK_NAME - 1 : v); }
    if (letter) {
        const char *at = strchr(chars, n[c]);
        int v = (at ? (int)(at - chars) : 0) + letter;
        v %= NCH; if (v < 0) v += NCH;
        n[c] = chars[v];
    }
    if (del) { memmove(n + c, n + c + 1, GK_NAME - c - 1); n[GK_NAME - 1] = ' '; }
    if (ins) { memmove(n + c + 1, n + c, GK_NAME - c - 1); n[c] = ' '; }
    *cur = c;
}
static void gk_usave_close(void)
{
    gk_usave = gk_usave_confirm = 0;
    cache->title_cache = cache->hint_cache = ~0U;
    memset(cache->tile_cache, 0xff, sizeof cache->tile_cache);
}
/* The lists fill the screen (no song / scene header): a dark red title band, then
 * rows on charcoal, the sound playing boxed in white with its number in orange. */
enum { GKL_BAND = 0x88e2, GKL_TITLE = 0xf38c, GKL_BODY = 0x2104, GKL_CELL = 0x31a6, GKL_HOT = 0xeaa7, GKL_GREY = 0x9cf3 };
static void gk_frame(unsigned x, unsigned y, unsigned w, unsigned h, uint16_t c)
{
    paint_fill(x, y, w, 1, c); paint_fill(x, y + h - 1, w, 1, c);
    paint_fill(x, y, 1, h, c); paint_fill(x + w - 1, y, 1, h, c);
}
/* Each effect its main colour on the FX pages: the title band, its letters, the line
 * under it and the box edges (band, title, edge). Elsewhere: the InfeKt red. */
static const uint16_t gk_fx_theme[6][3] = {
    {0x390a, 0xdddf, 0xab3f}   /* REVERB */,
    {0x0209, 0x8f3e, 0x061d}   /* DELAY */,
    {0x1224, 0xaf77, 0x46ad}   /* CHORUS */,
    {0x48e2, 0xf594, 0xeaa6}   /* DIST */,
    {0x4a01, 0xff33, 0xf605}   /* EQ */,
    {0x48e7, 0xfd9b, 0xf2b5}   /* COMP */
};
static const uint16_t *gk_theme(void)
{
    static const uint16_t red[3] = {GKL_BAND, GKL_TITLE, GKL_HOT};
    if (gk_mod_page == GK_MOD_ENV && !gk_fx_page) {
        /* ENV: the lane's colour as on the SEQ page (the bass: amber): a dark band, light letters. */
        static uint16_t th[3];
        unsigned t = gk_mod_target[GK_MOD_ENV];
        uint16_t c = t < GK_LANES ? gk_lane_colors[t] : AMBER;
        unsigned r = c >> 11, g = c >> 5 & 63U, b = c & 31U;
        th[0] = (uint16_t)((r / 3U) << 11 | (g / 3U) << 5 | b / 3U);
        th[1] = (uint16_t)((r + (31U - r) / 2U) << 11 | (g + (63U - g) / 2U) << 5 | (b + (31U - b) / 2U));
        th[2] = c;
        return th;
    }
    if (!gk_fx_page) return red;
    unsigned e = gk_fx_order[gk_fx_page - 1U], f = e & 15U;
    unsigned g = e & GK_FX_SENDS ? e & 3U : f == GK_FX_REVERB ? 0U : f == GK_FX_DELAY ? 1U : f == GK_FX_CHORUS ? 2U
               : f == GK_FX_DRIVE ? 3U : f == GK_FX_COMP ? 5U : 4U;
    return gk_fx_theme[g];
}
static void gk_list_band(const char *title, const char *right)
{
    if (paint_rendering && paint_top >= 40) return;
    const uint16_t *th = gk_theme();
    paint_fill(0, 0, 240, 38, th[0]);
    paint_fill(0, 38, 240, 2, th[2]);
    /* Large, as InfeKt's titles; a long title one size down. */
    unsigned n = (unsigned)(strlen(title) + strlen(right)), sz = n <= 12 ? 3U : n <= 18 ? 2U : 1U, y = sz == 3 ? 8U : sz == 2 ? 12U : 16U;
    text(8, y, title, sz, th[1], th[0]);
    if (right[0]) text(234 - 6 * sz * (unsigned)strlen(right), y, right, sz, th[1], th[0]);
}
static void gk_dial_arc(unsigned cx, unsigned cy, float f, uint16_t col, unsigned centred);
/* FX pages, InfeKt style: K1-K4 as knobs in an orange-outlined panel, each with its
 * arc and name in its own colour and its value large in white (f < 0: unused). */
static uint16_t gk_needle = TEXT;
static unsigned gk_wave_shape(const char *v);
static void gk_wave(unsigned x, unsigned y, unsigned w, unsigned h, unsigned shape, uint16_t col, uint16_t bg);
static unsigned gk_ik_small, gk_ik_grey;   /* the compact box (72 high, two fit), all in grey (the next page) */
static __attribute__((noinline)) void gk_ik_knobs(const struct gk_fx_view *view, const float f[4], unsigned top, unsigned centred, unsigned dim)
{
    unsigned dy = gk_dy; gk_dy = 0;
    unsigned sm = gk_ik_small, ay = sm ? 22U : 26U, ly = sm ? 42U : 49U, vy = sm ? 52U : 60U, vh = sm ? 15U : 21U;
    if (gk_ik_grey) dim = 15U;
    gk_needle = gk_ik_grey ? DIM : TEXT;
    gk_frame(4, top, 232, sm ? 72U : 92U, gk_ik_grey ? DIM : gk_theme()[2]);   /* the effect's colour */
    for (unsigned k = 0; k < 4; ++k) {
        if (!view->label[k] || f[k] < 0) continue;
        unsigned cx = 34 + k * 57U, v = (unsigned)strlen(view->value[k]);
        gk_dial_arc(cx, top + ay, f[k], dim >> k & 1U ? DIM : colors[k], centred >> k & 1U);   /* each knob its colour */
        char l[10] = ""; strncat(l, view->label[k], 9);
        text(cx - 3U * (unsigned)strlen(l), top + ly, l, 1, dim >> k & 1U ? DIM : colors[k], BACK);
        unsigned shape = gk_wave_shape(view->value[k]);
        if (shape) { gk_wave(cx - 22U, top + vy + 1U, 44, vh - 2U, shape, dim >> k & 1U ? DIM : colors[k], BACK); continue; }   /* a wave: its picture */
        unsigned sz = v <= 2U && !sm ? 3U : v <= 4U ? 2U : v <= 5U ? TEXT_MID : 1U;   /* a gap between neighbours */
        unsigned w = sz == TEXT_MID ? 9U : 6U * sz, h = sz == TEXT_MID ? 11U : 7U * sz;
        text(cx - v * w / 2U, top + vy + (vh - h) / 2U, view->value[k], sz, gk_ik_grey ? DIM : TEXT, BACK);
    }
    gk_needle = TEXT;
    gk_dy = dy;
}
static __attribute__((noinline)) void gk_usave_draw(unsigned kits)
{
    unsigned confirm = gk_usave_confirm && frame_time - gk_usave_ms < 3000U;
    uint32_t sig = signature(0x05a7eU + kits * 7U + gk_usave_slot * 131U + gk_usave_cur * 977U + confirm * 7919U, gk_usave_name, GK_NAME);
    for (unsigned i = 0; i < GK_USER; ++i) { const char *n = gk_user_name(kits, i); sig = n ? signature(sig, n, GK_NAME) : sig * 3U + i; }
    if (sig == cache->hint_cache) return;
    cache->hint_cache = sig;
    char u[3] = {'U', (char)('1' + gk_usave_slot), 0};
    gk_list_band(kits ? "SAVE KIT" : "SAVE BASS", u);
    paint_fill(0, 40, 240, 200, GKL_BODY);
    paint_fill(4, 44, 232, 22, GKL_CELL);
    text(10, 47, gk_usave_name, 2, TEXT, GKL_CELL);
    paint_fill(10 + gk_usave_cur * 12U, 62, 10, 2, GKL_HOT);
    for (unsigned i = 0; i < GK_USER; ++i) {
        unsigned y = 69 + i * 17U, on = i == gk_usave_slot;
        const char *n = gk_user_name(kits, i);
        char num[3] = {'U', (char)('1' + i), 0}, line[20] = "";
        strncat(line, n ? n : "-", 16);
        uint16_t nb = on ? GKL_HOT : GKL_CELL, cb = on ? GKL_BODY : GKL_CELL;
        paint_fill(4, y + 1, 34, 15, nb);
        paint_fill(40, y + 1, 196, 15, cb);
        text(9, y + 2, num, 2, on ? TEXT : GKL_GREY, nb);
        text(44, y + 2, line, 2, on ? TEXT : n ? GKL_GREY : DIM, cb);
        if (on) gk_frame(2, y, 236, 17, TEXT);
    }
    if (confirm) text(6, 215, "REPLACE IT? PRESS SAVE AGAIN", 1, GKL_HOT, GKL_BODY);
    else text(6, 215, "K3 SLOT  K1 <>  K2 ABC  K4 DEL", 1, GKL_GREY, GKL_BODY);
    text(6, 228, "SAVE: SAVE   HOME: CANCEL", 1, GKL_GREY, GKL_BODY);
}
static __attribute__((noinline)) void gk_list_draw(const struct gk_status *s, unsigned kits)
{
    enum { ROWS = 9, TOP = 44, H = 20 };
    unsigned factory = gk_sound_count(kits), n = factory + GK_USER, cur = gk_sound_row(kits);
    (void)s;
    unsigned first = cur < n && cur > ROWS / 2 ? cur - ROWS / 2 : 0;
    if (n > ROWS && first > n - ROWS) first = n - ROWS;
    if (!(paint_rendering && paint_top >= 44) && cache->title_cache != (kits << 8 | cur)) {
        cache->title_cache = kits << 8 | cur;
        char v[12], w[6];
        if (cur >= factory) { strcpy(v, "U"); gk_int(w, (int)(cur - factory + 1U)); strcat(v, w); }
        else { gk_int(v, (int)(cur + 1U)); strcat(v, "/"); gk_int(w, (int)factory); strcat(v, w); }
        gk_list_band(kits ? "DRUM KITS" : "BASS", v);
        if (!(paint_rendering && paint_top + PAINT_ROWS <= 40)) paint_fill(0, 40, 240, TOP - 40, GKL_BODY);
    }
    for (unsigned r = 0; r < ROWS; ++r) {
        unsigned y = TOP + r * H, i = first + r;
        if (paint_rendering && (y >= paint_top + PAINT_ROWS || y + H <= paint_top)) continue;
        unsigned on = i == cur;
        const char *un = i >= factory && i < n ? gk_user_name(kits, i - factory) : NULL;
        uint32_t sig = i < n ? (kits << 30 | (uint32_t)on << 29 | i) : 0xfffffU;
        if (un) sig = signature(sig, un, GK_NAME);
        if (sig == cache->tile_cache[r]) continue;
        cache->tile_cache[r] = sig;
        paint_fill(0, y, 240, H, GKL_BODY);
        if (i >= n) continue;
        char num[4], line[24];
        if (i < factory) gk_int(num, (int)i + 1);
        else { num[0] = 'U'; num[1] = (char)('1' + i - factory); num[2] = 0; }
        if (i < factory) { line[0] = 0; strncat(line, kits ? gk_kit_name(i) : gk_bass_name(i), 16); }
        else { line[0] = 0; strncat(line, un ? un : "-", 16); }
        uint16_t nb = on ? GKL_HOT : GKL_CELL, cb = on ? GKL_BODY : GKL_CELL;
        paint_fill(4, y + 1, 34, H - 2, nb);
        paint_fill(40, y + 1, 196, H - 2, cb);
        text(21 - 6 * (unsigned)strlen(num), y + 3, num, 2, on ? TEXT : GKL_GREY, nb);
        text(44, y + 3, line, 2, on ? TEXT : i >= factory && !un ? DIM : GKL_GREY, cb);
        if (on) gk_frame(2, y, 236, H, TEXT);
    }
    unsigned showing = gk_usave_msg && frame_time - gk_usave_msg_ms < 2000U;
    unsigned hs = 0x7a13U + kits + (unsigned)(gk_bass_oct + 2) * 2U + gk_list_bass * 16U + showing * 64U;
    if (!(paint_rendering && paint_top + PAINT_ROWS <= 224) && cache->hint_cache != hs) {
        cache->hint_cache = hs;
        paint_fill(0, TOP + ROWS * H, 240, 240 - TOP - ROWS * H, GKL_BODY);
        if (showing) text(6, 229, gk_usave_msg, 1, GREEN, GKL_BODY);
        else {
            char h[48] = "K3 CHOOSE K4 KEYS ", o[16]; strcat(h, gk_list_bass ? "BASS " : "DRUMS "); gk_oct_text(o); strcat(h, o); strcat(h, " SAVE");
            text(6, 229, h, 1, GKL_GREY, GKL_BODY);
        }
    }
}
static float gk_sin(float x);
static float gk_cos(float x);
/* A SENDS page's part (0..2): lanes 1-4, lanes 5-8, bass + return. */
static unsigned gk_fx_part(unsigned pg)
{
    return (gk_fx_order[pg - 1U] >> 2) & 3U;
}
/* K1-K4 of a SENDS page: the sends of 4 lanes (0..100), or the bass send and the FX return. */
static void gk_sends_view(unsigned fx, unsigned part, struct gk_fx_view *view, float pos[4])
{
    memset(view, 0, sizeof *view);
    for (unsigned k = 0; k < 4; ++k) {
        unsigned r = part < 2 ? part * 4U + k : k == 0 ? GK_LANES : GK_NONE, is_ret = part == 2 && k == 3;
        int v = r != GK_NONE ? gk_send_value(fx, r) : is_ret ? gk_return_value(fx) : 0;
        pos[k] = r == GK_NONE && !is_ret ? -1.0f : (float)(v < 0 ? 0 : v > 100 ? 100 : v) / 100.0f;
        if (pos[k] < 0) continue;
        view->label[k] = is_ret ? "RETURN" : gk_mod_target_name(GK_MOD_ENV, r);
        if (is_ret) gk_return_text(fx, view->value[k]); else gk_int(view->value[k], v);
    }
}
/* An FX page's title ("DELAY SND 2", "DRUM EQ LOW", "BASS COMP", "REVERB 2"). */
static void gk_fx_page_name(unsigned pg, char *t)
{
    static const char *const names[GK_FX_PAGES] = {"REVERB", "DELAY", "DRIVE", "CHORUS", "EQ LOW", "EQ HIGH", "HI CUT", "COMP"};
    static const char *const snd[4] = {"REVERB", "DELAY", "CHORUS", "DIST"};
    unsigned e = gk_fx_order[pg - 1U], f = e & 15U;
    *t = 0;
    if (e & GK_FX_SENDS) {
        unsigned part = gk_fx_part(pg);
        strcat(t, snd[e & 3U]); strcat(t, " SND ");
        size_t n = strlen(t); t[n] = (char)('1' + part); t[n + 1] = 0;
        return;
    }
    if (f >= GK_FX_EQ) strcat(t, e & GK_FX_BASS ? "BASS " : "DRUM ");
    strcat(t, names[f]);
    if (e & GK_FX_MORE) strcat(t, " 2");
}
/* The pages with no picture (DELAY, CHORUS, DIST, the SENDS) show two compact boxes:
 * the page's knobs, and under them the next page's box in grey (its knobs and values
 * when it is such a page too, else empty rings), its name on the top edge. SELECT
 * moves that box up and lights it, and the one after it comes in grey below. */
/* A compact grey box (the next page): its knobs and values greyed, its name on the top edge. */
static void gk_ik_grey_box(unsigned top, const struct gk_fx_view *v, const float pos[4], unsigned centred, const char *name)
{
    gk_ik_small = 1; gk_ik_grey = 1;
    gk_ik_knobs(v, pos, top, centred, 0);
    gk_ik_small = 0; gk_ik_grey = 0;
    unsigned w = 6U * (unsigned)strlen(name) + 8U;
    paint_fill(120U - w / 2U, top - 3U, w, 7, BACK);
    text(124U - w / 2U, top - 3U, name, 1, DIM, BACK);
}
static __attribute__((noinline)) void gk_ik_next(unsigned top)
{
    unsigned dy = gk_dy; gk_dy = 0;
    paint_fill(0, top - 4U, 240, 244U - top, BACK);
    if (gk_fx_page < GK_FX_SEQ && gk_fx_page != GK_FX_MAIN) {   /* the last page of FX (DIST SND 3) or SEL: none */
        unsigned pg = gk_fx_page + 1U, e = gk_fx_order[pg - 1U], f = e & 15U;
        struct gk_fx_view v; memset(&v, 0, sizeof v);
        float pos[4] = {0, 0, 0, 0};
        if (e & GK_FX_SENDS) gk_sends_view(e & 3U, gk_fx_part(pg), &v, pos);
        else if (!(e & (GK_FX_MORE | GK_FX_BASS)) && f != GK_FX_REVERB && f < GK_FX_EQ) { gk_fx_view(f, &v); gk_fx_dials(f, pos); }
        else for (unsigned k = 0; k < 4; ++k) v.label[k] = "";   /* a page with a picture: rings only */
        char t[24]; gk_fx_page_name(pg, t);
        gk_ik_grey_box(top, &v, pos, 0, t);
    }
    text(8, 229, "SELECT: PAGE  ALGO: NEXT FX", 1, DIM, BACK);
    gk_dy = dy;
}
/* SENDS pages (FX): K1-K4 are the sends of 4 drum lanes to one FX slot (the bass
 * page: K1 the bass send, K4 the FX return). */
static __attribute__((noinline)) void gk_sends_draw(void)
{
    static const char *const names[4] = {"REVERB", "DELAY", "CHORUS", "DIST"};
    unsigned fx = gk_sends_page - 1U, part = gk_sends_part;
    uint32_t tsig = 0x5e00U | fx | part << 4;
    if (!(paint_rendering && paint_top + gk_dy >= 104) && cache->title_cache != tsig) {
        cache->title_cache = tsig;
        paint_fill(0, 82, 240, 22, BACK);
        char t[24] = ""; strcat(t, names[fx]); strcat(t, " SND ");   /* "CHORUS SND 3": 12 large letters */
        size_t n = strlen(t); t[n] = (char)('1' + part); t[n + 1] = 0;
        { unsigned d = gk_dy; gk_dy = 0; gk_list_band(t, ""); gk_dy = d; }   /* title band, no header, no page number */
    }
    struct gk_fx_view view; float pos[4];
    gk_sends_view(fx, part, &view, pos);
    char rtx[16] = "RETURN "; gk_return_text(fx, rtx + 7);
    uint32_t ksig = signature(signature(0x5e5U + fx * 7U + part * 131U, view.value, sizeof view.value), rtx, sizeof rtx);
    if (ksig != cache->tile_cache[0]) {
        cache->tile_cache[0] = ksig;
        unsigned d = gk_dy; gk_dy = 0;
        paint_fill(0, 40, 240, 102, BACK);
        text(8, 46, rtx, 2, GKL_GREY, BACK);   /* the FX return, also K4 on SND 3 */
        gk_ik_small = 1; gk_ik_knobs(&view, pos, 66, 0, 0); gk_ik_small = 0;
        gk_dy = d;
    }
    if (cache->hint_cache != 0x5e100U + gk_fx_page) {
        cache->hint_cache = 0x5e100U + gk_fx_page;
        gk_ik_next(146);
    }
}
static float gk_log2(float x)   /* x > 0 */
{
    int e = 0;
    while (x >= 2.0f) { x *= 0.5f; ++e; }
    while (x < 1.0f) { x *= 2.0f; --e; }
    float t = (x - 1.0f) / (x + 1.0f), t2 = t * t;   /* ln x = 2 atanh t */
    return (float)e + 2.88539008f * t * (1.0f + t2 * (0.33333333f + t2 * (0.2f + t2 * 0.14285714f)));
}
static void gk_dial_arc(unsigned cx, unsigned cy, float f, uint16_t col, unsigned centred);
/* EQ pages: the track's EQ response, 20 Hz..20 kHz across and -15..+15 dB, with
 * each band's point in its knob's colour, and K1-K4 below it. */
static __attribute__((noinline)) void gk_eq_draw(const struct gk_fx_view *view, unsigned fx, unsigned preset)
{
    enum { GX = 8, GY = 76, GW = 224, GH = 66, PTS = GW / 2 };
    unsigned dy = gk_dy; gk_dy = 22;   /* on the screen, under the title band */
    static float db[PTS];
    float f[5], g[5];
    gk_eq_curve(20.0f, 20000.0f, PTS, db);
    gk_eq_bands(f, g);
    paint_fill(GX - 1, GY - 1, GW + 2, GH + 2, PANEL);
    paint_fill(GX, GY, GW, GH, BACK);
    const unsigned mid = GY + GH / 2U;
    /* Grid: 100 Hz, 1 kHz, 10 kHz; +-6 and +-12 dB; 0 dB. */
    for (unsigned d = 1; d <= 3; ++d) {
        unsigned x = GX + (unsigned)(((float)d + 0.69897f) / 3.0f * (float)(GW - 1));   /* 10^(d+1) Hz: log10(f / 20) / 3 */
        for (unsigned t = 0; t < GH; t += 3) paint_fill(x, GY + t, 1, 1, PANEL);
    }
    for (int dB = -12; dB <= 12; dB += 6) {
        if (!dB) continue;
        unsigned y = (unsigned)((int)mid - dB * (int)(GH / 2U) / 15);
        for (unsigned t = 0; t < GW; t += 3) paint_fill(GX + t, y, 1, 1, PANEL);
    }
    paint_fill(GX, mid, GW, 1, DIM);
    /* The curve, with the area to 0 dB shaded. */
    int prev = -1;
    for (unsigned i = 0; i < PTS; ++i) {
        float v = db[i] > 15.0f ? 15.0f : db[i] < -15.0f ? -15.0f : db[i];
        int y = (int)mid - (int)(v * (float)(GH / 2U) / 15.0f + (v < 0 ? -0.5f : 0.5f));
        if (y < GY) y = GY;
        if (y > GY + GH - 2) y = GY + GH - 2;
        unsigned x = GX + i * 2U;
        if (y < (int)mid) paint_fill(x, (unsigned)y, 2, mid - (unsigned)y, PANEL);
        else if (y > (int)mid) paint_fill(x, mid + 1, 2, (unsigned)y - mid, PANEL);
        int lo = prev < 0 || y < prev ? y : prev, hi = prev < 0 || y > prev ? y : prev;
        paint_fill(x, (unsigned)lo, 2, (unsigned)(hi - lo + 2), ACCENT);
        prev = y;
    }
    /* Band points (high cut: a tick on the 0 dB line, when on). */
    for (unsigned b = 0; b < 5; ++b) {
        if (b == 4 && f[4] >= 19990.0f) continue;
        float r = gk_log2(f[b] / 20.0f) * 0.30103f / 3.0f;   /* log10(f / 20) / 3 */
        r = r < 0 ? 0 : r > 1 ? 1 : r;
        unsigned x = GX + (unsigned)(r * (float)(GW - 1));
        if (x < GX + 2) x = GX + 2;
        if (x > GX + GW - 4) x = GX + GW - 4;
        /* This page's bands in their gain knob's colour (K2, K4; the high cut K1), the others dim. */
        unsigned pg = fx - GK_FX_EQ;
        uint16_t col = b == 4 ? (pg == 2 ? colors[0] : DIM) : b / 2U == pg ? colors[b % 2U ? 3 : 1] : DIM;
        if (b == 4) { paint_fill(x, mid - 5, 2, 11, col); continue; }
        int y = (int)mid - (int)(g[b] * (float)(GH / 2U) / 15.0f);
        if (y < GY + 2) y = GY + 2;
        if (y > GY + GH - 4) y = GY + GH - 4;
        paint_fill(x - 2, (unsigned)y - 2, 6, 6, col);
    }
    text(8, 65, preset == GK_NONE ? "CUSTOM" : gk_fx_preset_name(fx, preset), 1, preset == GK_NONE ? DIM : ACCENT, BACK);
    /* K1-K4 as round dials: frequency, gain (lit from 0 dB), the high cut and its slope. */
    float pos[4]; gk_eq_dials(fx, pos);
    gk_ik_knobs(view, pos, 126, fx != GK_FX_EQ_CUT ? 0xaU : 0U, 0);   /* the gains lit from 0 dB */
    gk_dy = dy;
}
/* COMP page, FET style (drawn on the screen directly, gk_dy off): a gain-reduction
 * meter with a needle on a cream face (0 dB right, 20 dB left), and the four knobs as
 * round dials (INPUT, RATIO, ATTACK, RELEASE) with an arc to the value in their colour. */
enum { GKC_FACE = 0xf739, GKC_INK = 0x2104, GKC_RED = 0xb000, GKC_RING = 0x4208 };
enum { GKC_PX = 120, GKC_PY = 156 };   /* the needle's pivot, below the face */
static float gk_sin(float x)   /* |x| <= pi */
{
    float x2 = x * x;
    return x * (1.0f + x2 * (-0.166666667f + x2 * (0.00833333310f + x2 * (-0.000198408741f + x2 * 2.75255616e-6f))));
}
static float gk_cos(float x) { return gk_sin(1.57079633f - (x < 0 ? -x : x)); }   /* |x| <= pi */
/* The meter's angle for a reduction (dB): +0.7 rad at 0 dB, -0.7 at 20 dB, small reductions spread out. */
static float gk_needle_angle(float db)
{
    float f = db <= 0 ? 0 : db >= 20.0f ? 1.0f : db / 20.0f;
    f = f * (1.6f - 0.6f * f);
    return 0.7f - 1.4f * f;
}
static void gk_comp_meter(unsigned r10)
{
    paint_fill(18, 74, 204, 70, PANEL);
    paint_fill(20, 76, 200, 66, GKC_FACE);
    static const uint8_t ticks[9] = {0, 1, 2, 3, 5, 7, 10, 15, 20};
    for (unsigned t = 0; t < 9; ++t) {
        float a = gk_needle_angle((float)ticks[t]), sx = gk_sin(a), cy = gk_cos(a);
        uint16_t ink = ticks[t] >= 10 ? GKC_RED : GKC_INK;
        for (unsigned r = 58; r <= 66; ++r) paint_fill((unsigned)(GKC_PX + sx * (float)r), (unsigned)(GKC_PY - cy * (float)r), 2, 1, ink);
        if (t == 0 || t == 3 || t == 6 || t == 8) {   /* 0 3 10 20 */
            char n[4]; unsigned v = ticks[t], k = 0;
            if (v >= 10) n[k++] = (char)('0' + v / 10U);
            n[k++] = (char)('0' + v % 10U); n[k] = 0;
            text((unsigned)(GKC_PX + sx * 50.0f) - 3U * k, (unsigned)(GKC_PY - cy * 50.0f) - 3U, n, 1, ink, GKC_FACE);
        }
    }
    for (int a = -40; a <= 40; ++a) {   /* the scale's arc */
        float x = (float)a * 0.0175f;
        paint_fill((unsigned)(GKC_PX + gk_sin(x) * 66.0f), (unsigned)(GKC_PY - gk_cos(x) * 66.0f), 1, 1, GKC_INK);
    }
    text(GKC_PX - 15, 120, "GR dB", 1, GKC_INK, GKC_FACE);
    /* The needle, from inside the face to the scale. */
    float a = gk_needle_angle((float)r10 / 10.0f), sx = gk_sin(a), cy = gk_cos(a);
    for (unsigned r = 26; r <= 64; ++r) {
        unsigned x = (unsigned)(GKC_PX + sx * (float)r), y = (unsigned)(GKC_PY - cy * (float)r);
        if (y > 140) continue;
        paint_fill(x, y, 2, 1, r > 56 && r10 >= 100 ? GKC_RED : 0x0000);
    }
}
/* A round dial: a ring of 270 degrees lit up to the value (centred: lit from the top,
 * for a gain around 0 dB), and a pointer. */
static void gk_dial_arc(unsigned cx, unsigned cy, float f, uint16_t col, unsigned centred)
{
    f = f < 0 ? 0 : f > 1 ? 1 : f;
    float fk = f * 54.0f;
    for (int k = 0; k <= 54; ++k) {   /* -135..+135 degrees in 5 degree steps */
        float a = (-135.0f + 5.0f * (float)k) * 0.0174533f, sx = gk_sin(a), c = gk_cos(a);
        unsigned on = centred ? (k == 27 || (k > 27 ? (float)k <= fk + 0.01f : (float)k >= fk - 0.01f))
                              : (float)k <= fk + 0.01f;
        for (unsigned r = 15; r <= 17; ++r)
            paint_fill((unsigned)((float)cx + sx * (float)r), (unsigned)((float)cy - c * (float)r), 2, 2, on ? col : GKC_RING);
    }
    paint_fill(cx - 10, cy - 10, 21, 21, PANEL);
    float a = (-135.0f + 270.0f * f) * 0.0174533f, sx = gk_sin(a), c = gk_cos(a);
    for (unsigned r = 0; r <= 10; ++r) paint_fill((unsigned)((float)cx + sx * (float)r), (unsigned)((float)cy - c * (float)r), 2, 2, gk_needle);
}
static void gk_dial(unsigned cx, unsigned cy, float f, uint16_t col) { gk_dial_arc(cx, cy, f, col, 0); }
static __attribute__((noinline)) void gk_comp_draw(const struct gk_fx_view *view, unsigned preset)
{
    unsigned dy = gk_dy; gk_dy = 22;
    text(8, 65, preset == GK_NONE ? "CUSTOM" : gk_fx_preset_name(GK_FX_COMP, preset), 1, preset == GK_NONE ? DIM : ACCENT, BACK);
    static const char *const labels[4] = {"INPUT", "RATIO", "ATTACK", "RELEASE"};
    struct gke_comp_now { float th, ra, kn; } c;
    unsigned on = gk_comp_shape(&c.th, &c.ra, &c.kn), step = gk_comp_ratio_step();
    float at = 0, re = 0; gk_comp_times(&at, &re);
    float f[4] = {-c.th / 60.0f, (float)step / 5.0f, gk_log2(at / 0.0001f) / gk_log2(20.0f), gk_log2(re / 0.05f) / gk_log2(22.0f)};
    struct gk_fx_view lv = *view;
    for (unsigned k = 0; k < 4; ++k) lv.label[k] = labels[k];
    gk_ik_knobs(&lv, f, 126, 0, on ? 0U : 2U);
    gk_dy = dy;
}
/* REVERB pages, studio-rack style (on the screen directly, gk_dy off): a red LED
 * readout (decay time, type, pre-delay) beside the decay picture (level over time: the
 * pre-delay gap, then the mids, the bass and the treble dying away; the mids waver with
 * the modulation), and the four knobs as round dials below. */
enum { GKR_LED = 0xf8a2, GKR_LEDBG = 0x1000, GKR_LEDDIM = 0x5000 };
static __attribute__((noinline)) void gk_reverb_draw(const struct gk_fx_view *view, unsigned preset, unsigned more)
{
    static const char *const types[4] = {"HALL", "PLATE", "ROOM", "GATE"};
    struct gk_reverb r; gk_reverb_get(&r);
    unsigned dy = gk_dy; gk_dy = 22;
    text(8, 65, preset == GK_NONE ? "CUSTOM" : gk_fx_preset_name(GK_FX_REVERB, preset), 1, preset == GK_NONE ? DIM : ACCENT, BACK);
    /* LED readout. */
    paint_fill(8, 76, 104, 66, PANEL);
    paint_fill(10, 78, 100, 62, GKR_LEDBG);
    text(16, 82, "DECAY", 1, GKR_LEDDIM, GKR_LEDBG);
    char sec[8]; unsigned ds = (unsigned)(r.seconds * 10.0f + 0.5f), n = 0;
    if (ds >= 100) sec[n++] = (char)('0' + ds / 100U);
    sec[n++] = (char)('0' + ds / 10U % 10U); sec[n++] = '.'; sec[n++] = (char)('0' + ds % 10U); sec[n++] = 'S'; sec[n] = 0;
    text(16, 92, sec, 3, GKR_LED, GKR_LEDBG);
    text(16, 118, types[r.ir < 4 ? r.ir : 0], 1, GKR_LED, GKR_LEDBG);
    char pd[12] = "PD "; int ms = (int)(r.pd * 1000.0f + 0.5f);
    if (ms) { char t[6]; unsigned k = 0; if (ms >= 100) t[k++] = (char)('0' + ms / 100); if (ms >= 10) t[k++] = (char)('0' + ms / 10 % 10); t[k++] = (char)('0' + ms % 10); t[k] = 0; strcat(pd, t); strcat(pd, "MS"); }
    else strcat(pd, "OFF");
    text(16, 129, pd, 1, GKR_LEDDIM, GKR_LEDBG);
    /* Decay picture: 0..T seconds across, 0..-60 dB down. */
    enum { GX = 118, GY = 78, GW = 114, GH = 62 };
    paint_fill(GX - 2, GY - 2, GW + 4, GH + 4, PANEL);
    paint_fill(GX, GY, GW, GH, BACK);
    float tb = r.seconds * (r.ir == GKE_IR_GATE ? 1.0f : r.bass), tt = r.seconds * (0.35f + 0.65f * r.treble);
    float T = r.pd + (tb > r.seconds ? tb : r.seconds) * 1.1f;
    if (T < 0.5f) T = 0.5f;
    for (unsigned g = 1; g < 4; ++g) for (unsigned x = 0; x < GW; x += 3) paint_fill(GX + x, GY + g * GH / 4U, 1, 1, PANEL);
    unsigned px = GX + (unsigned)(r.pd / T * (float)GW);
    if (px > GX) for (unsigned y = 0; y < GH; y += 2) paint_fill(px, GY + y, 1, 1, DIM);   /* pre-delay */
    const float rts[3] = {tt, tb, r.seconds};
    const uint16_t ink[3] = {0x3c9f, AMBER, ACCENT};   /* treble, bass, mids */
    for (unsigned c = 0; c < 3; ++c)
        for (unsigned x = px > GX ? px - GX : 0; x < GW; ++x) {
            float t = (float)x / (float)GW * T - r.pd, db;
            if (r.ir == GKE_IR_GATE) db = t < 0.24f ? -6.0f : -60.0f;
            else db = -60.0f * t / (rts[c] > 0.05f ? rts[c] : 0.05f);
            if (c == 2 && r.mod > 0) db += r.mod * 2.5f * (float)(((x * 7U) % 9U) < 5U ? 1 : -1) * (t > 0.05f ? 1.0f : 0.0f);
            if (db < -60.0f) break;
            int y = (int)GY + (int)(-db / 60.0f * (float)(GH - 2));
            if (y < (int)GY) y = GY;
            paint_fill(GX + x, (unsigned)y, 1, 2, ink[c]);
        }
    text(GX + 3, GY + GH - 9, "MID", 1, ACCENT, BACK);
    text(GX + 27, GY + GH - 9, "LOW", 1, AMBER, BACK);
    text(GX + 51, GY + GH - 9, "HIGH", 1, 0x3c9f, BACK);
    /* Dials. */
    float f[4];
    if (more) { f[0] = (r.bass - 0.5f) / 1.5f; f[1] = r.treble; f[2] = r.mod; f[3] = r.diff; }
    else { f[0] = r.size; f[1] = r.pd / 0.1f; f[2] = (float)r.ir / 3.0f; f[3] = r.ret < 0 ? 0 : (float)r.ret / 100.0f; }
    gk_ik_knobs(view, f, 126, 0, 0);
    gk_dy = dy;
}
/* The needle and the GR readout, redrawn on their own while the reduction moves. */
static void gk_comp_needle(unsigned force)
{
    unsigned r10 = gk_comp_reduction_x10();
    if (r10 > 200) r10 = 200;
    r10 = (r10 + 2U) / 5U * 5U;   /* half-dB steps */
    if (!force && r10 == cache->needle_cache) return;
    cache->needle_cache = r10;
    unsigned dy = gk_dy; gk_dy = 22;
    char gr[16] = "GR 0dB"; size_t n = 4;
    if (r10) {
        n = 4; memcpy(gr, "GR -", 4);
        if (r10 >= 100) gr[n++] = (char)('0' + r10 / 100U);
        gr[n++] = (char)('0' + r10 / 10U % 10U); gr[n++] = '.'; gr[n++] = (char)('0' + r10 % 10U);
        memcpy(gr + n, "dB", 3);
    }
    paint_fill(236 - 6 * 10, 65, 60, 7, BACK);
    text(236 - 6 * (unsigned)strlen(gr), 65, gr, 1, r10 ? AMBER : DIM, BACK);
    gk_comp_meter(r10);
    gk_dy = dy;
}
/* A wave's shape drawn in a w x h box, two cycles (shape: SINE TRI SAW SQUARE PULSE NOISE,
 * as the names a value can have); returns 0 for a value that is no wave. */
static unsigned gk_wave_shape(const char *v)
{
    static const char *const names[6] = {"SINE", "TRI", "SAW", "SQUARE", "PULSE", "NOISE"};
    for (unsigned i = 0; i < 6; ++i) if (!strcmp(v, names[i])) return i + 1U;
    return 0;
}
static void gk_wave(unsigned x, unsigned y, unsigned w, unsigned h, unsigned shape, uint16_t col, uint16_t bg)
{
    paint_fill(x, y + h / 2U, w, 1, bg == PANEL ? GKC_RING : PANEL);   /* the zero line */
    int prev = -1; uint32_t r = 0x9e3779b9U;
    for (unsigned i = 0; i < w; ++i) {
        float t = (float)(i * 2U % w) / (float)w, v;   /* phase 0..1, two cycles */
        switch (shape) {
        case 1: v = gk_sin((t < 0.5f ? t : t - 1.0f) * 6.2831853f); break;
        case 2: v = t < 0.25f ? 4.0f * t : t < 0.75f ? 2.0f - 4.0f * t : 4.0f * t - 4.0f; break;
        case 3: v = 2.0f * t - 1.0f; break;
        case 4: v = t < 0.5f ? 1.0f : -1.0f; break;
        case 5: v = t < 0.2f ? 1.0f : -1.0f; break;
        default: r = r * 1664525U + 1013904223U; v = (float)(int)(r >> 24) / 128.0f - 1.0f; break;
        }
        int yy = (int)y + (int)((1.0f - v) * 0.5f * (float)(h - 2) + 0.5f);
        int lo = prev < 0 || yy < prev ? yy : prev, hi = prev < 0 || yy > prev ? yy : prev;
        paint_fill(x + i, (unsigned)lo, 1, (unsigned)(hi - lo + 2), col);
        prev = yy;
    }
}
/* The four knob tiles of a GK page (K1-K4: label, value). Moved up pages (gk_dy) get
 * the freed rows: taller tiles from row 106 to 222, values in large type. */
static __attribute__((noinline)) void gk_tiles(const struct gk_fx_view *view)
{
    unsigned big = gk_dy != 0, dy = gk_dy;
    gk_dy = 0;   /* placed on the screen directly */
    for (unsigned k = 0; k < 4; ++k) {
        unsigned x = 4 + (k % 2U) * 118U, y = big ? 106 + (k / 2U) * 60U : 146 + (k / 2U) * 42U, h = big ? 56U : 38U;
        paint_fill(x, y, 114, h, PANEL);
        if (!view->label[k]) continue;   /* a knob the page doesn't use */
        char label[16] = "K1 "; label[1] = (char)('1' + k);
        strncat(label, view->label[k], 12);
        text(x + 6, y + (big ? 7U : 5U), label, 1, DIM, PANEL);
        unsigned shape = gk_wave_shape(view->value[k]);
        if (shape) {   /* a wave: its shape instead of its name */
            if (big) gk_wave(x + 8, y + 21, 98, 28, shape, colors[k], PANEL);
            else gk_wave(x + 8, y + 17, 98, 16, shape, colors[k], PANEL);
            continue;
        }
        unsigned size = big && strlen(view->value[k]) <= 6 ? 3U : 2U;
        text(x + 6, big ? y + (size == 3 ? 25U : 29U) : y + 18U, view->value[k], size, colors[k], PANEL);
    }
    gk_dy = dy;
}
static __attribute__((noinline)) void gk_draw(void)
{
    struct gk_status s;
    gk_status_read(&s);
    if (gk_track_page >= 2) {
        /* The preset lists fill the screen: no header, no kit / bass lines. */
        gk_dy = 0; gk_foot = FM1_SCREEN_HEIGHT;
        if (gk_usave) gk_usave_draw(gk_track_page == 2);
        else gk_list_draw(&s, gk_track_page == 2);
        return;
    }
    unsigned blink = (frame_time / 250U) & 1U;
    unsigned receiving = s.rx_slot != GK_NONE && frame_time - s.rx_ms < 1500U;
    unsigned song_rx = s.song_event && frame_time - s.song_ms < 1500U && s.song_slot < GK_SONGS;
    if (song_rx && !receiving) receiving = 2;
    unsigned ext = 0, tempo = gk_tempo_display(&ext);   /* the musical tempo, or the followed MIDI clock's */
    /* Header: GK, scene, tempo, storage. Stopped on the SEQ page it shows the scene and
     * slot being edited: the ones PLAY starts. */
    unsigned h_scene = s.scene, h_slot = s.slot;
    if (gk_seq_page && !s.playing) { h_scene = gk_seq_sel / GK_SLOTS; h_slot = gk_seq_sel % GK_SLOTS; }
    uint32_t sig = tempo | (uint32_t)h_scene << 10 | (uint32_t)(s.q_scene != GK_NONE) << 11 |
                   (uint32_t)(s.q_scene != GK_NONE && blink) << 12 | (uint32_t)receiving << 13 |
                   (uint32_t)(s.rx_scene & 1U) << 14 | (uint32_t)(s.rx_slot & 15U) << 15 | (uint32_t)(receiving == 2) << 27 |
                   (uint32_t)(uint8_t)s.storage << 19;
    sig = sig * 31U + h_slot * 7U + s.playing + ext * 0x9e3779b9U;
    unsigned fx_full = gk_fx_page || gk_sends_page || gk_mod_page || gk_osc_page;   /* FX pages: a title band instead of the header */
    if (!fx_full && !(paint_rendering && paint_top >= 30) && sig != cache->header_cache) {
        cache->header_cache = sig;
        paint_fill(0, 0, 240, 29, BACK);
        if (receiving == 2) {
            char line[24] = "SONG 1 SAVED";
            line[5] = (char)('1' + s.song_slot);
            if (s.song_event == 2) memcpy(line + 7, "LOADED", 7);
            text(8, 11, line, 1, GREEN, BACK);
        } else if (receiving) {
            char line[24] = "RECEIVED SC1 ";
            line[11] = (char)('1' + (s.rx_scene & 1U));
            memcpy(line + 13, gk_slot_name(s.rx_slot), strlen(gk_slot_name(s.rx_slot)) + 1);
            text(8, 11, line, 1, GREEN, BACK);
        } else {
            /* "GK SC 1 / VAR 1": the scene (blinking to a queued one) and the playing slot. */
            text(8, 8, "GK", 2, AMBER, BACK);
            unsigned queued = s.q_scene != GK_NONE && blink;
            char sc[5] = {'S', 'C', ' ', (char)('1' + (queued ? s.q_scene : h_scene)), 0};
            text(42, 8, sc, 2, queued ? ACCENT : TEXT, BACK);
            text(92, 8, "/", 2, DIM, BACK);
            text(106, 8, gk_slot_name(h_slot), 2, s.playing ? AMBER : TEXT, BACK);
        }
        number(196, 8, (int)tempo, 3, 2, TEXT, BACK);
        text(196, 0, s.storage < 0 ? "NO SAV" : s.storage ? "SAVING" : ext ? "EXT   " : "BPM   ", 1, s.storage < 0 ? AMBER : ext ? ACCENT : DIM, BACK);
    }
    /* The kit and bass lines show on the HOME pages only (pads, TRACKS, the lists); the
     * other pages move up into their place (gk_dy) under a thin progress strip. */
    unsigned home = !gk_fx_page && !gk_song_page && !gk_seq_page && !gk_mod_page && !gk_sends_page &&
                    !gk_osc_page && !gk_glo_page && !gk_arp_page && !gk_rec_page;
    /* Middle: playing slot, next slot, progress. */
    if (!fx_full && !(paint_rendering && (paint_top >= 80 || paint_top + PAINT_ROWS <= 30))) {
        unsigned next = s.planned_slot != GK_NONE && s.planned_slot != s.slot ? s.planned_slot : GK_NONE;
        if (s.planned_slot == GK_SILENT) next = GK_SILENT;
        uint32_t mid = s.slot | (uint32_t)(next & 15U) << 4 | (uint32_t)(next == GK_NONE) << 8 |
                       (uint32_t)s.playing << 9 | (uint32_t)s.step << 10 | (uint32_t)s.length << 17 |
                       (uint32_t)(s.planned_scene != s.scene) << 25;
        unsigned recent = s.sound_ms && frame_time - s.sound_ms < 1500U;
        unsigned on_808 = gk_kit_wants_samples(s.kit) && !gk_kit_sampled();
        mid = mid * 31U + s.bass * 7U + s.kit * 131U + recent * 977U + on_808 * 7919U + gk_track_sel * 104729U +
              gk_user_on(0) * 1299709U + gk_user_on(1) * 15485863U;
        mid = mid * 3U + home;
        if (mid != cache->middle_cache && !home) {
            /* Other pages: only NEXT (a queued slot) and the progress bar, rows 31-41. */
            cache->middle_cache = mid;
            paint_fill(0, 31, 240, 11, BACK);
            unsigned x = 8;
            if (next != GK_NONE) {
                char line[24] = "NEXT ";
                if (s.planned_scene != s.scene) { line[5] = (char)('1' + s.planned_scene); line[6] = '/'; line[7] = 0; }
                strncat(line, gk_slot_name(next), sizeof line - strlen(line) - 1);
                text(8, 33, line, 1, ACCENT, BACK);
                x = 16 + 6 * (unsigned)strlen(line);
            }
            unsigned len = s.length ? s.length : 16U, w = 232 - x;
            paint_fill(x, 35, w, 3, PANEL);
            if (s.playing) paint_fill(x, 35, (s.step + 1U) * w / len, 3, AMBER);
            for (unsigned b = 16; b < len; b += 16) paint_fill(x + b * w / len, 34, 1, 5, BACK);
        }
        if (mid != cache->middle_cache) {
            cache->middle_cache = mid;
            paint_fill(0, 31, 240, 49, BACK);
            text(196, 36, s.playing ? "PLAY" : "STOP", 1, s.playing ? GREEN : DIM, BACK);
            char bars[8] = "1 BAR"; bars[0] = (char)('0' + (s.length + 15U) / 16U);
            if (s.length > 16) memcpy(bars + 1, " BARS", 6);
            text(196, 48, bars, 1, DIM, BACK);
            /* The drum kit and the bass preset (ALGORITHM / PRESETS knobs) with their
             * numbers; the track K3 changes has an amber label. A queued slot takes the
             * bass line's place until the sound changes. */
            if (home) {
                char kit[36] = "";
                gk_sound_line(kit, 1, s.kit);
                if (on_808) strcat(kit, "*");   /* its samples are not on the FM1 */
                text(8, 38, "DR", 1, gk_track_sel ? DIM : AMBER, BACK);
                text(24, 36, kit, TEXT_MID, recent ? ACCENT : TEXT, BACK);
            }
            if (!home && next == GK_NONE) {
                /* other pages: no sound lines */
            } else if (home && (recent || next == GK_NONE)) {
                char bass[36] = "";
                gk_sound_line(bass, 0, s.bass);
                text(8, 56, "BS", 1, gk_track_sel ? AMBER : DIM, BACK);
                text(24, 54, bass, TEXT_MID, recent ? ACCENT : TEXT, BACK);
            } else {
                char line[24] = "NEXT ";
                if (s.planned_scene != s.scene) { line[5] = (char)('1' + s.planned_scene); line[6] = '/'; line[7] = 0; }   /* NEXT 2/INTRO 1 */
                strncat(line, gk_slot_name(next), sizeof line - strlen(line) - 1);
                text(8, 54, line, TEXT_MID, ACCENT, BACK);
            }
            unsigned len = s.length ? s.length : 16U;
            paint_fill(8, 74, 224, 4, PANEL);
            if (s.playing) paint_fill(8, 74, (s.step + 1U) * 224U / len, 4, AMBER);
            for (unsigned b = 16; b < len; b += 16) paint_fill(8 + b * 224U / len, 72, 1, 8, BACK);
        }
    }
    gk_dy = home ? 0U : 40U;
    gk_foot = gk_song_page ? 210U : gk_seq_page ? 216U : 226U;   /* their hint lines stay at the bottom */
    if (gk_seq_page) {
        gk_seq_draw();
        return;
    }
    if (gk_song_page) {
        /* SONG page: the working song's name and the 8 song slots. */
        unsigned confirm = gk_song_confirm && frame_time - gk_song_confirm_ms < 3000U ? gk_song_confirm : 0;
        unsigned showing = gk_song_msg && frame_time - gk_song_msg_ms < 2000U;
        unsigned naming = gk_name_ms && frame_time - gk_name_ms < 5000U;   /* the cursor shows while you edit */
        uint32_t sig = 0x5a17U + gk_song_sel * 7U + confirm * 131U + showing * 1031U + gk_song_slot() * 17U + naming * 7919U + gk_name_cur * 104729U;
        sig = signature(sig, gk_song_name(), GK_NAME);
        for (unsigned i = 0; i < GK_SONGS; ++i) { const char *n = gk_song_slot_name(i); sig = n ? signature(sig, n, GK_NAME) : sig * 3U + i; }
        if (showing) sig = signature(sig, gk_song_msg, 8);
        if (paint_rendering && paint_top + PAINT_ROWS + gk_dy <= 84) return;
        if (sig == cache->hint_cache) return;
        cache->hint_cache = sig;
        paint_fill(0, 82, 240, 158, BACK);
        text(8, 92, "SONG", 1, DIM, BACK);
        const char *nm = gk_song_name();
        text(40, 88, nm[0] || naming ? nm : "UNNAMED", 2, nm[0] || naming ? ACCENT : DIM, BACK);
        if (naming) paint_fill(40 + gk_name_cur * 12U, 103, 10, 2, AMBER);
        for (unsigned i = 0; i < GK_SONGS; ++i) {
            unsigned x = 4 + (i / 4U) * 118U, y = 110 + (i % 4U) * 24U, sel = i == gk_song_sel;
            const char *n = gk_song_slot_name(i);
            uint16_t fill = sel ? PANEL : BACK;
            paint_fill(x, y, 114, 21, fill);
            if (sel) { paint_fill(x, y, 3, 21, AMBER); }
            char label[24] = "1 "; label[0] = (char)('1' + i);
            strncat(label, n ? n : "EMPTY", 15);
            text(x + 8, y + 7, label, 1, n ? (i == gk_song_slot() ? ACCENT : TEXT) : DIM, fill);
        }
        const char *line1 = "PRESETS SLOT  SAVE: SAVE  EDIT: LOAD", *line2 = "NAME: K1 <> K2 ABC K3 DEL K4 SPACE";
        uint16_t ink = DIM;
        if (showing) { line1 = gk_song_msg; line2 = ""; ink = GREEN; }
        else if (confirm == 1) { line1 = "REPLACE THIS SONG?"; line2 = "PRESS SAVE AGAIN"; ink = AMBER; }
        else if (confirm == 2) { line1 = gk_song_slot_name(gk_song_sel) ? "LOAD? UNSAVED CHANGES ARE LOST" : "START A NEW EMPTY SONG?";
                                 line2 = "PRESS EDIT AGAIN"; ink = AMBER; }
        text(8, 212, line1, 1, ink, BACK);
        text(8, 226, line2, 1, ink == GREEN ? DIM : ink, BACK);
        return;
    }
    if (gk_rec_page) {
        /* REC page: the lane the keys play, the beat (or the count-in), four knobs. */
        struct gk_fx_view view; gk_rec_view(&view);
        unsigned lane = gk_rec_selected(), cnt = gke_count_left(), beat = s.playing ? (s.step / 12U) & 3U : 7U;
        char lv[8]; gk_click_text(lv);
        uint32_t sig = signature(0x5ecU + lane * 7U + cnt * 131U + beat * 977U + gk_rec_can_undo() * 13U + s.playing * 3U, view.value, sizeof view.value);
        sig = signature(sig, lv, sizeof lv);
        if (paint_rendering && paint_top + PAINT_ROWS + gk_dy <= 84) return;
        if (sig == cache->hint_cache) return;
        cache->hint_cache = sig;
        paint_fill(0, 82, 240, 158, BACK);
        text(8, 88, "LIVE REC", 2, TEXT, BACK);
        const char *st = s.playing ? "REC" : cnt ? "COUNT" : "READY";
        text(234 - 6 * (unsigned)strlen(st), 92, st, 1, s.playing ? 0xf800 : cnt ? AMBER : DIM, BACK);
        char line[24] = "LANE ";
        if (lane < GK_LANES) { line[5] = (char)('1' + lane); line[6] = 0; } else strcat(line, "BASS");
        text(8, 114, line, 1, lane < GK_LANES ? gk_lane_colors[lane] : AMBER, BACK);
        /* The beats: 1-2-3-4, the one playing lit (the bar's first brighter); the count-in counts down. */
        for (unsigned b = 0; b < 4; ++b) {
            unsigned x = 120 + b * 28, on = cnt ? b == 3U - (cnt - 1U) % 4U : beat == b;
            paint_fill(x, 110, 22, 14, on ? (b == 0 ? 0xf800 : AMBER) : PANEL);
            char d[2] = {(char)(cnt ? '0' + (4U - b) : '1' + b), 0};
            text(x + 8, 114, d, 1, on ? BACK : DIM, on ? (b == 0 ? 0xf800 : AMBER) : PANEL);
        }
        strcpy(line, lane < GK_LANES ? "KEYS: DRUMS" : "KEYS: BASS");
        text(8, 130, line, 1, DIM, BACK);
        strcpy(line, "CLICK "); strcat(line, lv);
        text(234 - 6 * (unsigned)strlen(line), 130, line, 1, DIM, BACK);
        gk_tiles(&view);
        text(8, 232, gk_rec_can_undo() ? "PLAY  ALGO:LANE SAVE:CLR HOME:UNDO" : "PLAY  ALGO:LANE SAVE:CLR HOME:PADS", 1, DIM, BACK);
        return;
    }
    if (gk_arp_page) {
        /* ARPEGGIATOR page: on / off, hold, the notes held, four knobs (as the FX pages). */
        struct gk_fx_view view; gk_arp_view(&view);
        unsigned st = gk_arp_state();
        uint32_t sig = signature(0x7a1U + st * 131U, view.value, sizeof view.value);
        if (paint_rendering && paint_top + PAINT_ROWS + gk_dy <= 84) return;
        if (sig == cache->hint_cache) return;
        cache->hint_cache = sig;
        paint_fill(0, 82, 240, 158, BACK);
        text(8, 88, "BASS ARP", 2, TEXT, BACK);
        text(234 - 6 * 3, 92, st & 1U ? "ON" : "OFF", 1, st & 1U ? GREEN : DIM, BACK);
        char line[40] = "HOLD ";
        strcat(line, st & 2U ? "ON" : "OFF");
        if (st >> 2) { strcat(line, "   NOTES "); char d[4] = {(char)('0' + (st >> 2) / 10U), (char)('0' + (st >> 2) % 10U), 0, 0}; strcat(line, (st >> 2) < 10 ? d + 1 : d); }
        text(8, 114, line, 1, ACCENT, BACK);
        text(8, 128, st & 1U ? "KEYS / MIDI BASS: HOLD NOTES" : "TAP ARP TO TURN IT ON", 1, DIM, BACK);
        gk_tiles(&view);
        text(8, 232, "ARP: ON/OFF ALGO: HOLD HOME: PADS", 1, DIM, BACK);
        return;
    }
    if (gk_glo_page) {
        /* GLOBAL page: name, status, four knobs (as the FX pages). */
        unsigned pg = gk_glo_page - 1U;
        struct gk_fx_view view; const char *name = gk_global_view(pg, &view);
        char status[40]; gk_global_status(pg, status);
        const char *dev = pg == GK_GLO_BT ? gk_ble_device_name() : "";
        uint32_t sig = signature(0x610U + pg * 977U, view.value, sizeof view.value);
        sig = signature(sig, status, sizeof status);
        sig = signature(sig, dev, strlen(dev));
        if (paint_rendering && paint_top + PAINT_ROWS + gk_dy <= 84) return;
        if (sig == cache->hint_cache) return;
        cache->hint_cache = sig;
        paint_fill(0, 82, 240, 158, BACK);
        text(8, 88, name, 2, TEXT, BACK);
        char pn[8] = "GLO 1/5"; pn[4] = (char)('1' + pg); pn[6] = (char)('0' + GK_GLO_PAGES);
        text(234 - 6 * (unsigned)strlen(pn), 92, pn, 1, DIM, BACK);
        text(8, 114, status, 1, ACCENT, BACK);
        if (pg == GK_GLO_CPU) {
            /* The load as a bar (green, amber past 60 %, then the deadline in red),
             * a mark at the peak. */
            unsigned now, peak, glitches, ok = gk_cpu_read(&now, &peak, &glitches);
            paint_fill(8, 126, 224, 12, PANEL);
            if (ok) {
                unsigned w = (now > 1000U ? 1000U : now) * 224U / 1000U, pk = (peak > 1000U ? 1000U : peak) * 224U / 1000U;
                paint_fill(8, 126, w, 12, now >= 850U ? 0xf800 : now >= 600U ? AMBER : GREEN);
                if (pk) paint_fill(8 + pk - 1U, 124, 2, 16, TEXT);
            }
            paint_fill(8 + 224U * 6U / 10U, 139, 1, 3, DIM); paint_fill(8 + 224U * 85U / 100U, 139, 1, 3, DIM);
        } else if (*dev) text(8, 128, dev, 1, TEXT, BACK);
        else if (pg == GK_GLO_MASTER) text(8, 128, "LEVEL, SWING: THIS SONG", 1, DIM, BACK);
        gk_tiles(&view);
        const char *hint = "OCT/GLO: PAGE   HOME: PADS";
        if (pg == GK_GLO_CPU) hint = "K4: RESET PEAK + GLITCHES";
        if (pg == GK_GLO_BT) hint = groove_settings_role_value() == FM1_BLE_CENTRAL ? "SAVE: SCAN/CONNECT  HOME: PADS" : "K3 HOST: FIND DEVICES";
        text(8, 232, hint, 1, DIM, BACK);
        return;
    }
    if (gk_fx_page && !gk_sends_page) {
        /* FX page: name, preset, four knobs. */
        static const char *const names[GK_FX_PAGES] = {"REVERB", "DELAY", "DRIVE", "CHORUS", "EQ LOW", "EQ HIGH", "HI CUT", "COMP"};   /* titles fit 12 large letters */
        unsigned fx = gk_fx_order[gk_fx_page - 1U] & 15U, preset = gk_fx_preset(fx), more = gk_fx_order[gk_fx_page - 1U] & GK_FX_MORE;
        unsigned reduction = 0;   /* COMP: the needle redraws on its own (gk_comp_needle) */
        struct gk_fx_view view; gk_fx_view(fx | more, &view);
        const char *target = gk_fx_target_name(fx);
        uint32_t sig = signature(gk_fx_page * 7919U + fx * 977U + preset + reduction * 31U + (uint32_t)(uintptr_t)target * 7U, view.value, sizeof view.value);
        if (sig == cache->hint_cache) { if (fx == GK_FX_COMP) gk_comp_needle(0); return; }
        cache->hint_cache = sig;
        paint_fill(0, 82, 240, 158, BACK);
        /* Title: the track and the page ("BASS EQ LOWS", "DRUMS COMP", a lane: "COMP KICK"),
         * the page number small on the right. */
        char title[32] = "";
        unsigned lane = fx == GK_FX_COMP && gk_fx_target() >= 2;
        if (fx >= GK_FX_EQ && !lane) { strcat(title, target[0] == 'D' ? "DRUM" : target); strcat(title, " "); }
        strcat(title, names[fx]);
        if (more) strcat(title, " 2");
        if (lane) { strcat(title, " "); strcat(title, target); }
        { unsigned d = gk_dy; gk_dy = 0; gk_list_band(title, ""); gk_dy = d; }   /* title band, no header, no page number */
        if (fx == GK_FX_REVERB) {
            gk_reverb_draw(&view, preset, more);
            text(8, 232, "SELECT: PAGE  ALGO: NEXT FX", 1, DIM, BACK);
            return;
        }
        if (fx >= GK_FX_EQ && fx <= GK_FX_EQ_CUT) {
            gk_eq_draw(&view, fx, preset);
            text(8, 232, "SELECT: PAGE  ALGO: NEXT FX", 1, DIM, BACK);
            return;
        }
        if (fx == GK_FX_COMP) {
            gk_comp_draw(&view, preset);
            gk_comp_needle(1);
            text(8, 232, gk_fx_target() == 1 ? "SELECT: PAGE  ALGO: NEXT FX" : "SELECT: PAGE  OCT: LANE  HOME: PADS", 1, DIM, BACK);
            return;
        }
        {
            unsigned d = gk_dy; gk_dy = 0;
            text(8, 46, preset == GK_NONE ? "CUSTOM" : gk_fx_preset_name(fx, preset), 2, preset == GK_NONE ? DIM : ACCENT, BACK);
            float pos[4]; gk_fx_dials(fx, pos);
            gk_ik_small = 1; gk_ik_knobs(&view, pos, 66, 0, 0); gk_ik_small = 0;
            gk_dy = d;
        }
        gk_ik_next(146);
        return;
    }
    if (gk_sends_page) { gk_sends_draw(); return; }
    if (gk_osc_page) {
        /* SYNTH page, InfeKt style: the page name in the title band, the engine and the
         * bass preset, the page's knobs in a compact box and the next page's greyed below. */
        unsigned n = gk_osc_pages(), pg = gk_osc_page > n ? n : gk_osc_page;
        struct gk_fx_view view; const char *name = gk_osc_view(pg - 1U, &view);
        uint32_t sig = signature(0x05cU + pg * 977U + n * 31U + s.bass * 7919U + (uint32_t)(uintptr_t)name, view.value, sizeof view.value);
        if (sig == cache->hint_cache) return;
        cache->hint_cache = sig;
        unsigned d = gk_dy; gk_dy = 0;
        paint_fill(0, 40, 240, 200, BACK);
        gk_list_band(name, "");
        const char *eng = gk_osc_engine();
        text(8, 46, eng, 2, ACCENT, BACK);
        text(20 + 12U * (unsigned)strlen(eng), 50, gk_bass_name(s.bass), 1, GKL_GREY, BACK);
        float pos[4]; unsigned cen = gk_osc_dials(pg - 1U, pos);
        gk_ik_small = 1; gk_ik_knobs(&view, pos, 66, cen, 0); gk_ik_small = 0;
        if (pg < n) {
            struct gk_fx_view nv; const char *nn = gk_osc_view(pg, &nv);
            float np[4]; unsigned nc = gk_osc_dials(pg, np);
            gk_ik_grey_box(146, &nv, np, nc, nn);
        }
        text(8, 229, "SELECT: PAGE   EDIT: NEXT   HOME: PADS", 1, GKL_GREY, BACK);
        gk_dy = d;
        return;
    }
    if (gk_mod_page) {
        /* ENV / LFO page: target, four knobs (as the FX pages). */
        unsigned pg = gk_mod_page, tg = gk_mod_target[pg] < gk_mod_targets(pg) ? gk_mod_target[pg] : 0U;   /* LFO: the bass's LFO, or its FILTER */
        struct gk_fx_view view; gk_mod_view(pg, tg, &view);
        const char *name = gk_mod_target_name(pg, tg);
        uint32_t sig = signature(0x3c1U + pg * 977U + tg * 31U + (uint32_t)(uintptr_t)name * 7U, view.value, sizeof view.value);
        if (sig == cache->hint_cache) return;
        cache->hint_cache = sig;
        /* Full screen, InfeKt style: the title band, the target, the knobs in a box. */
        char title[32] = "";
        if (pg == GK_MOD_ENV || !tg) strcat(title, pg == GK_MOD_ENV ? "ENV " : "LFO ");   /* LFO BASS, FILTER */
        if (pg == GK_MOD_ENV && tg < GK_LANES) { char l[3] = {(char)('1' + tg), ' ', 0}; strcat(title, l); }
        strncat(title, name, 14);
        unsigned d = gk_dy; gk_dy = 0;
        paint_fill(0, 40, 240, 200, BACK);
        gk_list_band(title, "");
        text(8, 50, pg == GK_MOD_ENV ? (tg < GK_LANES ? "DRUM LANE" : "BASS ENVELOPE") : (tg ? "ANALOGUE LADDER" : "BASS TRACK"), 2, ACCENT, BACK);
        text(8, 72, pg == GK_MOD_ENV ? "ALGO: DRUMS/BASS  PRESETS: LANE" : "SELECT / PRESETS: LFO, FILTER", 1, GKL_GREY, BACK);
        float pos[4]; gk_mod_dials(pg, tg, pos);
        gk_ik_knobs(&view, pos, 92, pg == GK_MOD_ENV && tg < GK_LANES ? 4U : 0U, 0);   /* PITCH from the middle */
        text(8, 229, pg == GK_MOD_ENV ? "ENV: PADS   HOME: PADS" : "LFO: PADS   HOME: PADS", 1, GKL_GREY, BACK);
        gk_dy = d;
        return;
    }
    if (gk_track_page == 1) { gk_tracks_draw(&s); return; }
    /* Pads: 4 x 4, white keys 1-16. */
    for (unsigned pad = 0; pad < 16; ++pad) {
        unsigned row = pad / 4U, col = pad % 4U, x = 4 + col * 58U, y = 84 + row * 38U;
        if (paint_rendering && (y >= paint_top + PAINT_ROWS || y + 36 <= paint_top)) continue;
        /* Each kind of pad has its colour: an outline, and the whole pad while it plays
         * (intro pink, outro violet, variation green, fill orange, mute yellow, scene blue). */
        uint16_t kind = pad < 2 ? GK_PINK : pad < 4 ? GK_VIOLET : pad < 8 ? GREEN : pad < 12 ? GK_ORANGE : pad < 14 ? GK_YELLOW : GK_BLUE;
        uint16_t on_ink = kind == GK_BLUE || kind == GK_VIOLET ? TEXT : BACK;
        uint16_t fill = BACK, ink = DIM, edge = kind;
        if (pad < 12) {
            unsigned sl = gk_pad_slots[pad], has = (s.content[s.scene] >> sl) & 1U;
            unsigned queued = sl == s.q_var || sl == s.q_fill || sl == s.q_outro;
            if (has) { fill = PANEL; ink = TEXT; }
            if (sl == s.slot) { if (s.playing) { fill = kind; ink = on_ink; } else { ink = kind; edge = kind; } }
            if (queued && blink) { fill = ACCENT; ink = BACK; }
        } else if (pad == GK_PAD_MUTE_BASS || pad == GK_PAD_MUTE_DRUMS) {
            unsigned muted = pad == GK_PAD_MUTE_BASS ? s.muted_bass : s.muted_drums;
            fill = muted ? kind : PANEL; ink = muted ? on_ink : TEXT;
        } else {
            unsigned sc = pad - GK_PAD_SCENE1;
            if (sc == s.scene) { fill = kind; ink = on_ink; }
            else { fill = PANEL; ink = TEXT; }
            if (s.q_scene == sc && blink) { fill = AMBER; ink = BACK; }
        }
        uint32_t tile = ((uint32_t)fill << 16 | ink) * 31U + edge;
        if (tile == cache->tile_cache[pad]) continue;
        cache->tile_cache[pad] = tile;
        paint_fill(x, y, 56, 36, fill);
        if (fill == BACK || edge != PANEL) { frame(x, y, 56, 36, edge); frame(x + 1, y + 1, 54, 34, edge); }
        gk_center(x, y + 8, 56, gk_labels[pad][0], ink, fill);
        gk_center(x, y + 21, 56, gk_labels[pad][1], ink, fill);
    }
}
static __attribute__((noinline, cold, minsize)) void boot_draw(void)
{
    if (cache->title_cache != 0) {
        cache->title_cache = 0;
        text(96, 44, "GK", 4, AMBER, BACK);
        text(75, 84, "GROOVE KEYSTONE", 1, TEXT, BACK);
        text(81, 98, "FM1 OFFICIAL OPEN", 1, ACCENT, BACK);
        text((240 - 12 * (sizeof FM1_RELEASE_VERSION - 1)) / 2, 120,
             FM1_RELEASE_VERSION, 2, TEXT, BACK);
        text(102, 208, "M-VAVE", 1, DIM, BACK);
    }
    if (cache->middle_cache == boot_phase) return;
    cache->middle_cache = boot_phase;
    static const uint8_t height[8] = {8, 18, 30, 42, 42, 30, 18, 8};
    for (unsigned i = 0; i < 8; ++i)
        paint_fill(58 + 16 * i, 166 - height[i] / 2, 12, height[i],
                   i < boot_phase ? colors[i] : PANEL);
}
static void draw_page_body(const struct fm1_ble_status *ble)
{
    unsigned visible = boot_active ? STARTUP : glo_down && glo_used ? MIX : page;
    gk_back = visible == GK_PERF && (gk_fx_page || gk_sends_page || gk_mod_page || gk_osc_page) ? 0x2104 : 0;   /* the FX, ENV, LFO and EDIT pages: charcoal */
    if (visible != cache->shown_page) {
        cache->shown_page = visible;
        paint_fill(0, 0, 240, 240, BACK);
        if (visible != STARTUP) paint_fill(0, 29, 240, 1, PANEL);
        cache->header_cache = cache->title_cache = cache->middle_cache = cache->hint_cache = cache->hold_cache = cache->seq_cache = ~0U;
        memset(cache->foot_cache, 0xff, sizeof cache->foot_cache);
        memset(cache->row_cache, 0xff, sizeof cache->row_cache);
        memset(cache->cell_cache, 0xff, sizeof cache->cell_cache);
        memset(cache->tile_cache, 0xff, sizeof cache->tile_cache);
        memset(cache->meter_cache, 0xff, sizeof cache->meter_cache);
        if (visible == PROJECT || visible == PRESET_BROWSER)
            text(8, 8, visible == PROJECT ? "SAVE PROJECT" : "PRESETS", 2, ACCENT, BACK);
    }
    if (visible == STARTUP) { boot_draw(); return; }
    const struct groove_view *views = frame_views, *v = &views[track];
    if (!paint_rendering) leds(v, visible);
    if (visible == PRESET_BROWSER) {
        preset_draw();
        return;
    }
    if (visible == PROJECT) {
        project_draw();
        return;
    }
    if (visible == BLE) {
        draw_ble(ble);
        return;
    }
    if (visible == GK_PERF) {
        gk_draw();
        return;
    }
    header(v);
    if (visible >= SOURCE) {
        edit_page_draw(visible);
        return;
    }
    if (visible == NAME) {
        name_draw();
        return;
    }
    if (visible == EFFECTS) {
        effects_draw();
        if (cache->hint_cache != 1U) {
            cache->hint_cache = 1U;
            text(8, 231, "SELECT TRACK  PRESETS PAGE", 1, DIM, BACK);
        }
        return;
    }
    if (visible == FM_LFO && v->type != GROOVE_DX7) {
        track_lfo_draw();
        return;
    }
    const uint8_t *patch = frame_patch;
    const struct groove_fm_controls controls = frame_controls;
    if (visible == OVERVIEW)
        overview(views);
    else if (visible == STEPS)
        steps(v);
    else if (visible == MIX)
        mix_draw(views);
    else if (visible == TONE_EDIT || (visible == FM_ENV && v->type != GROOVE_DX7)) {
        tone_draw(patch);
    } else {
        fm_draw(patch, &controls);
    }
    /* Lower controls cannot intersect an upper LCD band. Avoid formatting
     * their labels and querying the engine once for every unrelated band. */
    if (paint_rendering && paint_top + PAINT_ROWS <= 184) return;
    if (visible == STEPS) {
        unsigned parameter = seq_page == 3 ? groove_step_setting(track, cursor, 5) : 0;
        uint32_t strip = parameter | (seq_page << 10) | ((unsigned)v->type << 13);
        if (cache->seq_cache != strip) {
            cache->seq_cache = strip;
            paint_fill(0, 184, 240, 11, BACK);
            text(8, 186, parameter ? groove_lock_parameter_name(track, parameter - 1) : seq_pages[seq_page], 1, ACCENT, BACK);
            if (!parameter) text(174, 186, "ALGO PAGE", 1, DIM, BACK);
        }
    }
    for (unsigned col = 0; col < 4; ++col) {
        char value[12];
        const char *label;
        uint16_t color = colors[col];
        if (visible == STEPS && (seq_page == 1 || seq_page == 3)) {
            step_knob(col, seq_page == 3); continue;
        } else if (visible == STEPS && seq_page == 2) {
            static const char *const labels[] = {"SWING", "CLICK", "COUNT IN", "LENGTH"};
            static const char *const clicks[] = {"OFF", "REC", "ON"};
            label = labels[col];
            if (!col) { decimal(value, groove_sequence_setting(0), 1); strcat(value, "%"); }
            else if (col == 1) strcpy(value, clicks[groove_sequence_setting(1)]);
            else if (col == 2) strcpy(value, groove_sequence_setting(2) ? "1 BAR" : "OFF");
            else decimal(value, v->next_length, 1);
        } else if (visible == STEPS && seq_page == 4) {
            static const char *const labels[] = {"CLOCK", "BPM", "LENGTH", "CLK IN"};
            label = labels[col];
            if (!col) strcpy(value, v->clock_mode ? "MIDI" : "INT");
            else if (col == 1) {
                if (v->clock_mode) {
                    label = "MIDI BPM";
                    if (v->tempo) decimal(value, v->tempo, 1);
                    else strcpy(value, v->clock_state == GROOVE_CLOCK_LOST ? "LOST" : "WAIT");
                }
                else decimal(value, v->tempo, 1);
            } else if (col == 2) decimal(value, v->next_length, 1);
            else { static const char *const sources[] = {"AUTO", "USB", "BLE", "DIN"}; strcpy(value, sources[groove_midi_setting(track,6)]); }
        } else if (visible == STEPS && seq_page == 7) {
            static const char *const roles[] = {"NORMAL", "PLAY", "OFF"};
            label = col == 0 ? "ROLE" : col == 1 ? "IN CH" : "";
            if (!col) strcpy(value,roles[groove_track_role(track)]);
            else if (col == 1) decimal(value,groove_midi_input_channel(track)+1,1);
            else value[0] = 0;
        } else if (visible == STEPS && seq_page >= 5) {
            static const uint8_t parameters[2][4] = {{0,1,2,4},{3,5,7,8}};
            static const char *const labels[2][4] = {{"SEQ/ARP", "OUT CH", "OUT PORT", "KEY OUT"}, {"LOCAL", "CLK OUT", "THRU IN", "THRU OUT"}};
            static const char *const modes[] = {"LOCAL", "BOTH", "MIDI"};
            static const char *const ports[] = {"OFF", "DIN", "USB", "DIN+USB", "BLE", "DIN+BLE", "USB+BLE", "ALL"};
            static const char *const sources[] = {"DIN", "USB", "BLE"};
            unsigned parameter = parameters[seq_page - 5][col], setting = groove_midi_setting(track,parameter);
            label = labels[seq_page - 5][col];
            if (!parameter) strcpy(value,modes[setting]);
            else if (parameter == 1) decimal(value,setting + 1,1);
            else if (parameter == 2 || parameter == 8) strcpy(value,ports[setting]);
            else if (parameter == 7) strcpy(value,sources[setting]);
            else strcpy(value,setting ? "ON" : "OFF");
        } else if (visible == MIX) {
            unsigned list[8], count = tracks_on(list), r = track_row(list, count, track) / 4 * 4 + col;
            static const char *const labels[8] = {"TRACK 1", "TRACK 2", "TRACK 3", "TRACK 4",
                                                  "TRACK 5", "TRACK 6", "TRACK 7", "TRACK 8"};
            if (r < count) {
                unsigned t = list[r];
                label = labels[t];
                color = colors[t];
                decimal(value, views[t].volume, 1);
            } else { label = ""; value[0] = 0; }
        } else if (visible == TONE_EDIT || (visible == FM_ENV && v->type != GROOVE_DX7)) {
            unsigned parameter = tone_parameter(col);
            const fm1_param_t *p = groove_tone_parameter(track, tone_part(), parameter);
            label = p ? p->name : "";
            if (!p)
                value[0] = 0;
            else
                tone_label(parameter, patch[parameter], p, value);
        } else if (visible == FM_ENV) {
            static const char *const labels[] = {"ATTACK", "DECAY", "SUSTAIN", "RELEASE"};
            label = labels[col];
            decimal(value, controls.envelope[col], 1);
            strcat(value, "%");
        } else if (visible == FM_EDIT || visible == FM_LFO) {
            unsigned parameter = fm_parameter(col);
            label = fm_pages[fm_group].label[col];
            if (parameter == 255)
                value[0] = 0;
            else if (parameter < 126 && parameter % 21 == 17)
                strcpy(value, patch[parameter] ? "FIXED" : "RATIO");
            else if (parameter == 136 || parameter == 141)
                strcpy(value, patch[parameter] ? "ON" : "OFF");
            else if (parameter < 126 && parameter % 21 == 20)
                decimal(value, (int)patch[parameter] - 7, 1);
            else if (parameter < 126 && parameter % 21 == 8)
                note_name(patch[parameter] + 9, value);
            else if (parameter < 126 && (parameter % 21 == 11 || parameter % 21 == 12)) {
                static const char *const curves[] = {"-LN", "-EX", "+EX", "+LN"};
                strcpy(value, curves[patch[parameter] & 3]);
            } else if (parameter == 142) {
                static const char *const waves[] = {"TRI", "SAWDN", "SAWUP", "SQR", "SINE", "S/H"};
                strcpy(value, waves[patch[parameter] % 6]);
            } else
                decimal(value,
                        patch[parameter] + (parameter == 134   ? 1
                                            : parameter == 144 ? -24
                                                               : 0),
                        1);
        } else {
            static const char *const labels[4] = {"LEVEL", "STEP", "NOTE", "BPM"};
            label = labels[col];
            if (col == 0)
                decimal(value, v->volume, 1);
            else if (col == 1 && visible == OVERVIEW) {
                label = "SOURCE";
                strcpy(value, source_names[v->type]);
                struct gk_status gs; gk_status_read(&gs);
                unsigned choice = track == GK_DRUM_TRACK ? gs.kit : track == GK_BASS_TRACK ? gs.bass : GK_NONE;
                if (gs.active && choice != GK_NONE) {   /* GK tracks: the kit / bass name */
                    label = track == GK_DRUM_TRACK ? "GK KIT" : "GK BASS";
                    value[0] = 0; strncat(value, track == GK_DRUM_TRACK ? gk_kit_name(choice) : gk_bass_name(choice), 9);
                }
            } else if (col == (visible == OVERVIEW ? 2U : 1U)) {
                label = visible != OVERVIEW && step_follow && v->playing ? "PLAY" : "STEP";
                decimal(value, step_follow && v->playing ? v->play_step + 1U : cursor + 1U, 2);
            } else if (col == 2 && groove_pad_count(track) != 0) {
                label = v->type == GROOVE_SAMPLE ? "SLOT" : "DRUM";
                decimal(value, drum + 1, 2);
            } else if (col == 2)
                note_name(selected_note, value);
            else if (v->clock_mode) {
                label = "MIDI";
                if (!v->tempo)
                    strcpy(value, v->clock_state == GROOVE_CLOCK_LOST ? "LOST" : "WAIT");
                else
                    decimal(value, v->tempo, 1);
            } else
                decimal(value, v->tempo, 1);
        }
        knob(col, label, value, color);
    }
    if (notice && (int32_t)(frame_time - notice_until) >= 0) notice = NULL;
    const char *hint = notice ? notice : source_result ? "SOURCE MEMORY FULL - RETRY"
                       : v->clock_mode && v->clock_state != GROOVE_CLOCK_LOCKED
                           ? "WAIT MIDI CLOCK - SEQ SYNC: INT/MIDI"
                       : writing && groove_sequence_count_in() ? "COUNT IN - RECORD ON NEXT BAR"
                       : writing ? v->playing ? "LIVE REC - PLAY KEYS  REC TO FINISH"
                                                             : "STEP REC - PLAY KEYS  REC TO FINISH"
                       : visible == OVERVIEW && (previous_buttons & BUTTON(HOME))
                           ? "PRESETS SOURCE  EDIT PARAMETERS"
                       : visible == OVERVIEW && (track == GK_DRUM_TRACK || track == GK_BASS_TRACK)
                           ? "PRESETS GK BASS  ALGO GK KIT"
                       : visible == OVERVIEW ? "PRESETS PRESET  ALGO ENGINE"
                       : visible == STEPS    ? "PRESETS STEP  OCT PAGE  HOLD SEQ MORE"
                       : visible == MIX      ? "KEYS MUTE/SOLO  GLO / HOME BACK"
                       : visible == FM_EDIT  ? "BLACK OP  SELECT PAGE  EDIT BACK"
                       : visible == FM_ENV && v->type != GROOVE_DX7 ? "ENV BACK  SELECT TRACK"
                       : visible == FM_ENV   ? "PRESETS ENV ON/OFF  HOME TRACKS"
                       : visible == TONE_EDIT && !advanced_edit
                           ? "HOLD EDIT MORE  SELECT TRACK"
                           : "SEL PAGE  HOME TRACKS";
    uint32_t hint_sig = signature(0, hint, (unsigned)strlen(hint));
    if (hint_sig != cache->hint_cache) {
        cache->hint_cache = hint_sig;
        paint_fill(6, 231, 228, 7, BACK);
        text(6, 231, hint, 1, DIM, BACK);
    }
}
static void draw_page(const struct fm1_ble_status *ble)
{
    gk_dy = 0;
    draw_page_body(ble);
    gk_dy = 0;   /* only the GK body moves */
    if (boot_active || (paint_rendering && paint_top >= 30)) return;
    uint32_t since = 0;
    unsigned active = 1;
    if (glo_down && !glo_used) since = glo_ms;
    else if (edit_down && !edit_long) since = edit_ms;
    else if (arp_down && !arp_long) since = arp_ms;
    else if (seq_down) since = seq_ms;
    else active = 0;
    unsigned width = active ? (unsigned)clamp((int)(frame_time - since), 0, 600) * 224U / 600U : 0;
    if (cache->hold_cache == width) return;
    cache->hold_cache = width;
    paint_fill(8, 27, 224, 2, BACK);
    if (width) paint_fill(8, 27, width, 2, ACCENT);
}
static void draw(const struct fm1_ble_status *ble)
{
    unsigned visible = glo_down && glo_used ? MIX : page;
    frame_time = fm1_millis();
    if (boot_active) {
        boot_phase = (frame_time - boot_started) / 120U;
        if (boot_phase > 8) boot_phase = 8;
    }
    if (notice && (int32_t)(frame_time - notice_until) >= 0) notice = NULL;
    for (unsigned t = 0; t < 8; ++t) {
        unsigned n = groove_midi_activity(t);
        if (n != midi_seen[t]) { midi_seen[t] = n; midi_until[t] = frame_time + 120U; }
        midi_active[t] = (int32_t)(midi_until[t] - frame_time) > 0;
    }
    frame_ble = *ble;
    if (visible == BLE) {
        fm1_bluetooth_get_status(&frame_radio);
        frame_radio_flags = groove_settings_radio_flags();
        frame_radio_role = groove_settings_role_value();
        memset(frame_devices, 0, sizeof frame_devices);
        for (unsigned i = 0; i < ble->count && i < FM1_BLE_MAX_DEVICES; ++i)
            fm1_ble_get_device(i, &frame_devices[i]);
    }
    for (unsigned t = 0; t < GROOVE_TRACKS; ++t)
        groove_get_view(t, cursor, &frame_views[t]);
    if (visible == STEPS) {
        unsigned first = step_first(&frame_views[track]);
        for (unsigned i = 0; i < 16; ++i) {
            struct groove_view cell = {0};
            groove_get_view(track, first + i, &cell);
            frame_step_notes[i] = cell.step.note;
        }
    }
    if (visible == EFFECTS) {
        groove_effects_get(frame_effects);
        if (!effects_page) {
            uint8_t sends[2]; groove_sends_get(track, sends);
            frame_effects[0] = (uint8_t)((sends[0] * 100U + 7U) / 15U);
            frame_effects[1] = (uint8_t)((sends[1] * 100U + 7U) / 15U);
            frame_effects[2] = frame_views[track].volume;
        }
    }
    memset(frame_patch, 0, sizeof frame_patch);
    memset(&frame_controls, 0, sizeof frame_controls);
    if (visible == TONE_EDIT || (visible == FM_ENV && groove_source_type(track) != GROOVE_DX7))
        groove_tone_copy(track, tone_part(), frame_patch);
    else if (visible == FM_LFO && groove_source_type(track) != GROOVE_DX7)
        groove_lfo_copy(track, frame_patch);
    else if ((visible >= FM_EDIT && visible <= FM_LFO) || visible == NAME || visible == FM_QUICK)
        groove_fm_copy(track, frame_patch, &frame_controls);
    /* Merge new damage with unfinished bands. Input can replace a pending
     * frame; no stale queue of old encoder positions needs to be displayed. */
    paint_priority = 0;
    cache = &saved_cache;
    draw_page(&frame_ble);
}
static void paint_flush(void)
{
    uint32_t started = fm1_millis();
    paint_rendering = 1;
    cache = &band_cache;
    for (unsigned visited = 0; visited < PAINT_BANDS; ++visited) {
        int pending = fm1_screen_pending();
        if (pending) {
            if (pending < 0) saved_cache.shown_page = ~0U;
            break;
        }
        unsigned band = paint_next;
        /* Fresh knob/key feedback goes ahead of the rest of a page repaint.
         * Rotate within that set so continuous motion cannot starve its text. */
        if (paint_priority)
            for (unsigned i = 0; i < PAINT_BANDS; ++i) {
                unsigned candidate = (paint_next + i) % PAINT_BANDS;
                if (paint_priority & (1U << candidate)) { band = candidate; break; }
            }
        paint_next = (band + 1U) % PAINT_BANDS;
        unsigned left = paint_left[band], width = paint_right[band] - left;
        if (left >= paint_right[band]) continue;
        paint_top = band * PAINT_ROWS;
        paint_x = left;
        paint_end = left + width;
        memset(cache, 0xff, sizeof *cache);
        draw_page(&frame_ble);
        /* Rasterize directly into the tightly packed DMA rectangle. */
        if (fm1_screen_submit(left, paint_top, width, PAINT_ROWS,
                            paint_pixels, width * PAINT_ROWS)) {
            saved_cache.shown_page = ~0U; /* Retry the whole page after a transport error. */
            break;
        }
        paint_left[band] = FM1_SCREEN_WIDTH;
        paint_right[band] = 0;
        paint_priority &= ~(1U << band);
        /* The DMA borrows paint_pixels. The next iteration/poll must observe
         * completion before composing another band into that same buffer. */
        if (fm1_millis() - started >= 4U) break;
    }
    paint_rendering = 0;
    cache = &saved_cache;
}
static int release_keys_except(uint32_t keep)
{
    for (unsigned key = 0; key < 27; ++key)
        if (key_note[key] != 0xff && !(keep & (1U << key))) {
            if (!post((uint8_t)(0x80 + groove_midi_input_channel(key_track[key])), key_note[key], 0, 3))
                return 0;
            key_note[key] = 0xff;
            project_keys &= ~(1U << key);
        }
    return 1;
}
static int release_keys(void) { return release_keys_except(0); }
/* HOME and the list load immediately, including over unsaved edits.
 * Selecting a preset replaces the workspace without writing a project slot. */
static int preset_load(unsigned start, uint32_t now)
{
    project_result = preset_bank ? groove_factory_load(preset_slot) : groove_project_load_slot(preset_slot);
    if (project_result) { page = PRESET_BROWSER; return project_result; }
    unsigned channels = 0; uint32_t keep = 0;
    for (unsigned t = 0; t < GROOVE_TRACKS; ++t)
        if (groove_track_role(t) == GROOVE_TRACK_PLAY) channels |= 1U << groove_midi_input_channel(t);
    for (unsigned key = 0; key < 27; ++key)
        if (key_note[key] != 0xff && (channels & (1U << groove_midi_input_channel(key_track[key]))))
            keep |= 1U << key;
    /* A physical key can feed Normal and Play together. The project has
     * retired Normal voices; retain its original pitch until key release. */
    if (!release_keys_except(keep)) return -1;
    project_keys = keep;
    blocked_keys |= previous_keys & ~keep;
    preset_loaded = 1;
    preset_project_revision = groove_project_revision();
    preset_current_slot = preset_slot; preset_current_bank = preset_bank;
    writing = cursor = drum = advanced_edit = 0; step_follow = 1;
    memset(operator_page, 0, sizeof operator_page);
    memset(operator_selected, 0, sizeof operator_selected);
    memset(lfo_page, 0, sizeof lfo_page);
    memset(tone_pages, 0, sizeof tone_pages);
    memset(drum_parts, 0, sizeof drum_parts);
    selected_note = groove_pad_count(track) ? groove_pad_note(track, 0) : 60;
    page = music_page = OVERVIEW;
    notice = start ? "PRESET LOADED - PLAYING" : "PRESET LOADED - PLAY TO START";
    notice_until = now + 2000U;
    if (start) {
        struct groove_view view = {0}; groove_get_view(track, cursor, &view);
        /* A live Play session keeps its transport during project replacement.
         * Sending Start again would rewind that clock and restart its ARP. */
        if (!view.playing && !post(0xfa, 0, 0, 1)) return -1;
    }
    return 0;
}
static void toggle_step(unsigned step)
{
    struct groove_view v = {0};
    groove_get_view(track, step, &v);
    unsigned enabled =
        groove_pad_count(track) != 0 ? (v.step.drums & (1U << drum)) != 0 : v.step.velocity != 0;
    if (!groove_pad_count(track) && enabled) selected_note = v.step.note;
    groove_sequence_edit(track, step, selected_note, enabled ? 0 : 100);
    cursor = step;
    step_follow = 0;
    if (page != TONE_EDIT && groove_pad_count(track)) drum_parts[track] = (uint8_t)drum;
}
/* Groove Keystone is the whole instrument: every page the framework would
 * open (a preset load, emergency stop, the workbench's shortcuts) becomes a
 * GK page. The step editor is the GK SEQ page, effects the GK FX pages,
 * everything else the pads. */
static void gk_steps_redirect(void)
{
    if (page == GK_PERF || page == STARTUP) return;
    unsigned fx = page == EFFECTS, seq = page == STEPS || page == STEP_EDIT || page == RHYTHM;
    if (!fx && !seq) {
        page = GK_PERF; gk_fx_page = gk_seq_page = gk_song_page = gk_seq_curmode = gk_glo_page = gk_arp_page = gk_rec_page = 0;
        memset(cache->tile_cache, 0xff, sizeof cache->tile_cache);
        cache->hint_cache = ~0U; cache->middle_cache = ~0U; cache->shown_page = ~0U; cache->header_cache = ~0U;
        return;
    }
    struct gk_status st; gk_status_read(&st);
    if (!st.active) { gk_enter(); gk_status_read(&st); }
    if (fx) {
        page = GK_PERF; gk_fx_goto(1); gk_seq_page = gk_song_page = gk_seq_curmode = gk_glo_page = gk_arp_page = gk_rec_page = 0;
        memset(cache->tile_cache, 0xff, sizeof cache->tile_cache);
        cache->hint_cache = ~0U; cache->middle_cache = ~0U; cache->shown_page = ~0U;
        return;
    }
    page = GK_PERF; gk_seq_page = 1; gk_fx_page = gk_song_page = gk_glo_page = gk_arp_page = gk_rec_page = 0;
    if (st.slot < GK_SLOTS && st.scene < GK_SCENES) gk_seq_sel = st.scene * GK_SLOTS + st.slot;
    if (track == GK_BASS_TRACK) gk_seq_row = GK_LANES;
    else if (gk_seq_row >= GK_LANES) gk_seq_row = 0;
    gk_seq_keys = 0; gk_seq_cursor = -1;
    memset(cache->tile_cache, 0xff, sizeof cache->tile_cache);
    cache->hint_cache = ~0U; cache->middle_cache = ~0U; cache->shown_page = ~0U;
}
void groove_screen_init(void)
{
    track = cursor = drum = writing = page = fm_group = op = 0;
    gk_init(); page = GK_PERF; gk_home_down = gk_home_used = 0; gk_fx_page = gk_song_page = gk_seq_page = gk_glo_page = gk_arp_page = gk_rec_page = 0;
    music_page = subpage_return = project_return = rec_before_press = OVERVIEW;
    rec_down = rec_used = 0;
    selected_note = 60;
    step_follow = 1;
    transport_seen = 0;
    notice = NULL;
    octave = 0;
    source_preview = action = action_confirm = tone_clip_ready = 0;
    seq_page = arp_page = 0;
    memset(midi_seen, 0, sizeof midi_seen);
    memset(midi_until, 0, sizeof midi_until);
    previous_buttons = previous_keys = blocked_keys = retry_reset = 0;
    glo_down = glo_used = ble_device = ble_was_linked = ble_view = ble_action = 0;
    ble_result = source_result = 0;
    ble_forget = ble_stage = ble_seconds = 0;
    ble_stage_since = fm1_millis();
    struct fm1_engine_stats health;
    fm1_engine_stats_read(&health);
    health_output = groove_midi_dropped();
    health_at = fm1_millis(); health_underruns = health.underruns; health_dropped = health.midi_dropped;
    struct fm1_audio_stats dma;
    fm1_audio_stats_read(&dma);
    health_dma = dma.overruns; health_adapted = 0;
    project_result = 0;
    project_reload = project_operation = 0;
    project_slot = project_factory = name_cursor = 0;
    preset_slot = preset_loaded = 0;
    preset_bank = 1;
    preset_current_slot = 0; preset_current_bank = 1;
    advanced_edit = edit_down = edit_long = 0;
    seq_down = 0;
    arp_down = arp_long = 0;
    memset(project_stored, 0, sizeof project_stored);
    cache->shown_page = ~0U;
    led_cache = button_led_cache = 0;
    memset(key_note, 0xff, sizeof key_note); project_keys = 0;
    memset(operator_page, 0, sizeof operator_page);
    memset(operator_selected, 0, sizeof operator_selected);
    memset(lfo_page, 0, sizeof lfo_page);
    memset(tone_pages, 0, sizeof tone_pages);
    memset(drum_parts, 0, sizeof drum_parts);
    operator_held = operator_long = 0;
    memset(paint_left, FM1_SCREEN_WIDTH, sizeof paint_left);
    memset(paint_right, 0, sizeof paint_right);
    paint_next = paint_rendering = paint_priority = 0;
    memset(encoder_direction, 0, sizeof encoder_direction);
    memset(encoder_speed, 0, sizeof encoder_speed);
    fm1_controls_init();
    for (unsigned key = 0; key < 41; ++key) fm1_led_set(key, 0);
    fm1_screen_init();
    boot_started = fm1_millis();
    boot_active = 1;
    struct fm1_ble_status ble = {0};
    fm1_ble_get_status(&ble);
    draw(&ble);
    paint_flush();
    frame_ms = fm1_millis();
}
static void select_track(int delta)
{
    unsigned before = track;
    unsigned list[8], count = tracks_on(list);
    if (count) track = list[clamp((int)track_row(list, count, track) + delta, 0, (int)count - 1)];
    if (page == FM_QUICK && groove_source_type(track) != GROOVE_DX7) page = TONE_EDIT;
    if (page == TONE_EDIT && !advanced_edit && groove_source_type(track) == GROOVE_DX7) page = FM_QUICK;
    if ((groove_source_type(track) != GROOVE_DX7 && page == FM_EDIT) ||
        (groove_source_type(track) == GROOVE_DX7 && page == TONE_EDIT)) page = OVERVIEW;
    if (before != track) {
        cursor %= groove_sequence_length(track);
        cache->middle_cache = ~0U; source_result = 0;
        drum = drum_parts[track] < groove_pad_count(track) ? drum_parts[track] : 0;
        if (!groove_pad_count(track) && groove_pad_count(before)) selected_note = 60;
    }
    if (groove_pad_count(track)) {
        drum %= groove_pad_count(track);
        selected_note = groove_pad_note(track, drum);
    }
}
void groove_screen_tap(uint32_t now)
{
    int bpm = groove_tempo_tap(now);
    notice = bpm < 0 ? "TAP: EXTERNAL MIDI CLOCK" : bpm ? "TAP TEMPO APPLIED" : "TAP AGAIN / HOME+SEQ";
    notice_until = now + 1500U;
}
static int apply_controls(const struct fm1_controls *controls, uint32_t now,
                          const struct fm1_ble_status *ble)
{
    uint32_t pressed = controls->buttons & ~previous_buttons;
    uint32_t old_keys = previous_keys, key_down = controls->keys & ~old_keys;
    unsigned play_handled = 0;
    previous_buttons = controls->buttons;
    previous_keys = controls->keys;
    blocked_keys &= controls->keys;
    if (pressed || encoder_active(controls->encoders)) notice = NULL;
    if (retry_reset) {
        blocked_keys = controls->keys;
        if (!post(0xff, 0, 0, 1))
            return 0;
        retry_reset = 0;
        memset(key_note, 0xff, sizeof key_note); project_keys = 0;
    }
    unsigned old_page = page, old_mode = navigation_mode();
    unsigned arp_tap = arp_down && !(controls->buttons & BUTTON(ARP)) && !arp_long;
    if (!(controls->buttons & BUTTON(ARP))) arp_down = arp_long = 0;
    if (pressed & BUTTON(ARP)) {
        arp_down = 1; arp_long = 0; arp_ms = now;
    }
    if (!(controls->buttons & BUTTON(EDIT))) edit_down = edit_long = 0;
    if (!(controls->buttons & BUTTON(SEQ))) seq_down = 0;
    if (pressed & BUTTON(SEQ)) {
        seq_down = 1; seq_ms = now;
    }
    if (page == OVERVIEW || page == STEPS) music_page = page;
    if (pressed & BUTTON(REC)) rec_before_press = writing;
    /* HOME defers REC until release so REC+SELECT never starts a take.
     * A held gesture preserves the previous recording state. */
    if ((pressed & BUTTON(REC)) && page == OVERVIEW && !glo_down &&
        !(controls->buttons & ~BUTTON(REC))) {
        rec_down = 1; rec_used = 0; rec_ms = now;
    }
    if (rec_down) {
        if (page != OVERVIEW || (pressed & ~BUTTON(REC))) rec_down = 0;
        else if (!(controls->buttons & BUTTON(REC))) {
            if (!rec_used && now - rec_ms < 600U) writing ^= 1U;
            rec_down = 0;
        } else {
            pressed &= ~BUTTON(REC);
            if (controls->encoders[0]) {
                rec_used = 1;
                if (now - rec_ms >= 600U) {
                    cursor = (unsigned)clamp((int)cursor + controls->encoders[0], 0,
                        (int)groove_sequence_length(track) - 1);
                    groove_edit_seek(track, cursor);
                    step_follow = 0;
                }
                goto controls_done;
            }
        }
    }
    /* Emergency stop has the same meaning in every modal page. */
    if ((controls->buttons & (BUTTON(HOME) | BUTTON(PLAY))) ==
            (BUTTON(HOME) | BUTTON(PLAY)) && (pressed & (BUTTON(HOME) | BUTTON(PLAY)))) {
        blocked_keys |= controls->keys;
        if (!post(0xff, 0, 0, 1)) return 0;
        memset(key_note, 0xff, sizeof key_note); project_keys = 0;
        page = music_page = OVERVIEW;
        writing = glo_down = glo_used = project_reload = edit_down = edit_long = 0;
        arp_down = arp_long = seq_down = rec_down = 0;
        groove_edit_record(0, track, cursor);
        return 1;
    }
    /* Groove Keystone: HOME alone, held 0.8 s, opens the GK page from any page. */
    if (pressed & BUTTON(HOME)) { gk_home_down = 1; gk_home_used = 0; gk_home_ms = now; }
    if (!(controls->buttons & BUTTON(HOME))) gk_home_down = 0;
    if (gk_home_down && (controls->buttons != BUTTON(HOME) || encoder_active(controls->encoders)))
        gk_home_used = 1;
    if (gk_home_down && !gk_home_used && page != GK_PERF && now - gk_home_ms >= 800U) {
        gk_home_used = 1;
        if (!release_keys()) return 0;
        blocked_keys |= controls->keys;
        gk_enter(); page = GK_PERF;
        goto controls_done;
    }
    {
        /* The SEQ page loops the slot being played (no intro / fill / outro rules). */
        static unsigned gk_looping;
        unsigned want = page == GK_PERF && gk_seq_page;
        if (want != gk_looping) { gk_looping = want; gke_loop(want); }
        if (gk_peek) {
            if (gk_track_page < 2 || page != GK_PERF) gk_peek = 0;                 /* left for another page */
            else if (gk_usave || pressed || controls->keys != previous_keys || encoder_active(controls->encoders)) gk_peek_ms = now;
            else if (now - gk_peek_ms >= 2500U) {
                gk_track_page = gk_peek_ret; gk_peek = 0;
                cache->title_cache = ~0U; cache->middle_cache = ~0U;
                memset(cache->tile_cache, 0xff, sizeof cache->tile_cache); cache->hint_cache = ~0U;
            }
        }
        static unsigned gk_rec_seen;
        unsigned rec_want = page == GK_PERF && gk_rec_page;
        if (rec_want != gk_rec_seen) { gk_rec_seen = rec_want; gk_rec_open(rec_want); }
        gk_rec_poll();
    }
    if (page == GK_PERF) {
        play_handled = 1;
        if ((pressed & BUTTON(REC)) && !(controls->buttons & BUTTON(HOME))) {
            /* REC: the live recording page; again: the pads. */
            unsigned open = !gk_rec_page;
            if (gk_seq_curmode && gk_seq_cursor >= 0) gk_seq_cursor_last = gk_seq_cursor;
            gk_song_page = gk_seq_page = gk_seq_curmode = gk_track_page = gk_mod_page = gk_sends_page = gk_osc_page = gk_glo_page = gk_arp_page = 0;
            gk_fx_goto(0);
            gk_rec_page = open;
            cache->title_cache = ~0U;
            memset(cache->tile_cache, 0xff, sizeof cache->tile_cache); cache->hint_cache = ~0U; cache->middle_cache = ~0U;
            goto controls_done;
        }
        if (gk_rec_page && (pressed & BUTTON(HOME)) && controls->buttons == BUTTON(HOME)) {
            /* HOME: undo the last pass; with nothing to undo, the pads. */
            gk_home_used = 1;
            if (!gk_rec_undo()) { gk_rec_page = 0; memset(cache->tile_cache, 0xff, sizeof cache->tile_cache); cache->middle_cache = ~0U; }
            cache->title_cache = ~0U; cache->hint_cache = ~0U;
            goto controls_done;
        }
        if (gk_rec_page && (pressed & BUTTON(SAVE)) && !(controls->buttons & BUTTON(HOME))) {
            gk_rec_clear(); cache->hint_cache = ~0U;   /* SAVE: clear the lane */
            goto controls_done;
        }
        /* ARP: tap turns the bass arpeggiator on / off; hold opens its page (again: the pads). */
        if (arp_down && !arp_long && now - arp_ms >= 600U) {
            arp_long = 1;
            if (gk_seq_curmode && gk_seq_cursor >= 0) gk_seq_cursor_last = gk_seq_cursor;
            unsigned open = !gk_arp_page;
            gk_song_page = gk_seq_page = gk_seq_curmode = gk_track_page = gk_mod_page = gk_sends_page = gk_osc_page = gk_glo_page = 0;
            gk_fx_goto(0);
            gk_arp_page = open; gk_rec_page = 0;
            cache->title_cache = ~0U;
            memset(cache->tile_cache, 0xff, sizeof cache->tile_cache); cache->hint_cache = ~0U; cache->middle_cache = ~0U;
            goto controls_done;
        }
        if (arp_tap) { gk_arp_knob(5, 0x7fff); cache->hint_cache = ~0U; }
        if ((pressed & BUTTON(GLO)) && !(controls->buttons & BUTTON(HOME))) {
            /* GLO: the GLOBAL pages in turn (MASTER, MIDI IN, MIDI OUT, SYNC, BLUETOOTH), then the pads. */
            if (gk_seq_curmode && gk_seq_cursor >= 0) gk_seq_cursor_last = gk_seq_cursor;
            gk_glo_page = gk_glo_page ? (gk_glo_page + 1U) % (GK_GLO_PAGES + 1U) : 1U;
            gk_arp_page = gk_rec_page = 0;
            gk_song_page = gk_seq_page = gk_seq_curmode = gk_track_page = gk_mod_page = gk_sends_page = gk_osc_page = gk_arp_page = gk_rec_page = 0;
            gk_fx_goto(0);
            cache->title_cache = ~0U;
            memset(cache->tile_cache, 0xff, sizeof cache->tile_cache); cache->hint_cache = ~0U; cache->middle_cache = ~0U;
            goto controls_done;
        }
        if (gk_usave && (gk_track_page < 2 || gk_fx_page || gk_song_page || gk_glo_page || gk_seq_page || gk_mod_page || gk_osc_page || gk_arp_page))
            gk_usave_close();
        if ((pressed & BUTTON(SAVE)) && gk_track_page >= 2 && !gk_fx_page && !gk_song_page && !(controls->buttons & BUTTON(HOME))) {
            /* A preset list: SAVE opens the save view (USER 1-8 and a name); SAVE there saves. */
            unsigned kits = gk_track_page == 2;
            if (!gk_usave) {
                gk_usave = 1; gk_usave_confirm = 0; gk_usave_cur = 0;
                unsigned u = gk_user_on(kits), row = gk_sound_row(kits);
                if (u) gk_usave_slot = u - 1U;
                else { gk_usave_slot = 0; while (gk_usave_slot + 1U < GK_USER && gk_user_name(kits, gk_usave_slot)) ++gk_usave_slot; }
                memset(gk_usave_name, 0, sizeof gk_usave_name);
                strncpy(gk_usave_name, u ? gk_user_name(kits, u - 1U) : kits ? gk_kit_name(row) : gk_bass_name(row), GK_NAME);
                cache->hint_cache = ~0U;
            } else if (gk_user_name(kits, gk_usave_slot) && !(gk_usave_confirm && now - gk_usave_ms < 3000U)) {
                gk_usave_confirm = 1; gk_usave_ms = now; cache->hint_cache = ~0U;   /* replacing: SAVE again */
            } else {
                int r = gk_user_save(kits, gk_usave_slot, gk_usave_name);
                static char msg[24];
                strcpy(msg, "SAVED AS USER 1"); msg[14] = (char)('1' + gk_usave_slot);
                gk_usave_msg = r == 0 ? msg : r == 1 ? "STOP FIRST, THEN SAVE" : r == -10 ? "NO SAVE: SAMPLE BANK TOO BIG" : "FLASH ERROR: NOT SAVED";
                gk_usave_msg_ms = now;
                gk_usave_close(); cache->middle_cache = ~0U;
            }
            goto controls_done;
        }
        if ((pressed & BUTTON(SAVE)) && gk_glo_page == GK_GLO_BT + 1U && !(controls->buttons & BUTTON(HOME))) {
            gk_global_save(GK_GLO_BT);   /* BLUETOOTH HOST: scan, connect or disconnect */
            cache->hint_cache = ~0U;
            goto controls_done;
        }
        if ((pressed & BUTTON(SAVE)) && !(controls->buttons & BUTTON(HOME))) {
            /* SAVE: open the SONG page; on it, save to the chosen slot. */
            if (!gk_song_page) {
                if (gk_seq_curmode && gk_seq_cursor >= 0) gk_seq_cursor_last = gk_seq_cursor;
                gk_glo_page = gk_arp_page = gk_rec_page = 0;
                gk_song_page = 1; gk_glo_page = gk_fx_page = gk_seq_page = gk_seq_curmode = gk_track_page = gk_mod_page = gk_sends_page = gk_osc_page = 0; gk_song_confirm = gk_arp_page = gk_rec_page = 0;
                gk_song_sel = gk_song_slot() < GK_SONGS ? gk_song_slot() : 0;
            } else if (gk_song_slot_name(gk_song_sel) && gk_song_sel != gk_song_slot() &&
                       !(gk_song_confirm == 1 && now - gk_song_confirm_ms < 3000U)) {
                gk_song_confirm = 1; gk_song_confirm_ms = now;
            } else {
                int r = gk_song_save(gk_song_sel);
                static char msg[24];
                memcpy(msg, "SAVED TO SLOT 1", 16); msg[14] = (char)('1' + gk_song_sel);
                gk_song_msg = r == 0 ? msg : r == 1 ? "STOP FIRST" : "FLASH FULL / ERROR";
                gk_song_msg_ms = now; gk_song_confirm = 0;
            }
            cache->hint_cache = ~0U;
            goto controls_done;
        }
        if (gk_song_page && (pressed & BUTTON(EDIT))) {
            if (!(gk_song_confirm == 2 && now - gk_song_confirm_ms < 3000U)) { gk_song_confirm = 2; gk_song_confirm_ms = now; }
            else {
                unsigned had = gk_song_slot_name(gk_song_sel) != NULL;
                int r = gk_song_load(gk_song_sel);
                static char msg[24];
                memcpy(msg, had ? "LOADED SLOT 1" : "NEW SONG IN SLOT 1", had ? 14 : 19);
                msg[had ? 12 : 17] = (char)('1' + gk_song_sel);
                gk_song_msg = r == 0 ? msg : r == 1 ? "STOP FIRST" : "COULD NOT READ SLOT";
                gk_song_msg_ms = now; gk_song_confirm = 0;
                memset(cache->tile_cache, 0xff, sizeof cache->tile_cache); cache->middle_cache = ~0U;
            }
            cache->hint_cache = ~0U;
            goto controls_done;
        }
        if ((pressed & BUTTON(SEQ)) && !(controls->buttons & BUTTON(HOME))) {
            /* SEQ: the step grid of a slot (the one playing, at first). */
            /* SEQ again: switch between the drum grid and the bass piano roll (HOME leaves). */
            if (gk_seq_curmode && gk_seq_cursor >= 0) gk_seq_cursor_last = gk_seq_cursor;
            if (gk_seq_page) {
                if (gk_seq_row < GK_LANES) { gk_seq_drum_row = gk_seq_row; gk_seq_row = GK_LANES; }
                else gk_seq_row = gk_seq_drum_row < GK_LANES ? gk_seq_drum_row : 0;
                gk_seq_keys = 0; gk_seq_cursor = -1;
            } else {
                gk_seq_page = 1; gk_glo_page = gk_fx_page = gk_song_page = gk_track_page = gk_mod_page = gk_sends_page = gk_osc_page = gk_arp_page = gk_rec_page = 0;
                struct gk_status st; gk_status_read(&st);
                if (st.slot < GK_SLOTS && st.scene < GK_SCENES) gk_seq_sel = st.scene * GK_SLOTS + st.slot;
                gk_seq_keys = 0; gk_seq_cursor = -1;
            }
            gk_seq_curmode = 0;
            memset(cache->tile_cache, 0xff, sizeof cache->tile_cache); cache->hint_cache = ~0U; cache->middle_cache = ~0U;
            seq_down = 0;
            goto controls_done;
        }
        if ((pressed & BUTTON(FX)) || ((pressed & BUTTON(SCL)) && !gk_seq_page) ||
            ((pressed & BUTTON(HOME)) && controls->buttons == BUTTON(HOME) && (gk_fx_page || gk_song_page || gk_seq_page || gk_mod_page || gk_sends_page || gk_osc_page || gk_glo_page || gk_arp_page))) {
            /* FX: REVERB > its SENDS 1-3 > DELAY > ... > DIST > SENDS 1-3 > pads.
             * SEL (not on the SEQ page, where it is the cursor): DRUMS EQ LOWS > EQ HIGHS > HI CUT > COMP >
             * the same for the BASS > pads. HOME on an FX, SEL or SONG page: pads. */
            unsigned next = 0;
            if (pressed & BUTTON(FX))
                next = !gk_song_page && gk_fx_page && gk_fx_page <= GK_FX_MAIN ? 0U : 1U;                /* FX: REVERB .. DIST SND 3, again: out */
            else if (pressed & BUTTON(SCL))
                next = !gk_song_page && gk_fx_page > GK_FX_MAIN ? 0U : GK_FX_MAIN + 1U;   /* SEL: the EQs and COMPs, again: out */
            if (gk_seq_curmode && gk_seq_cursor >= 0) gk_seq_cursor_last = gk_seq_cursor;
            gk_song_page = gk_seq_page = gk_seq_curmode = gk_glo_page = 0; gk_track_page = gk_mod_page = gk_sends_page = gk_osc_page = gk_arp_page = gk_rec_page = 0;
            gk_fx_goto(next);
            cache->title_cache = ~0U;
            memset(cache->tile_cache, 0xff, sizeof cache->tile_cache); cache->hint_cache = ~0U; cache->middle_cache = ~0U;
            gk_home_used = 1;
            goto controls_done;
        }
        if (gk_usave && (pressed & BUTTON(HOME))) { gk_usave_close(); gk_home_used = 1; goto controls_done; }   /* cancel */
        if ((pressed & BUTTON(HOME)) && controls->buttons == BUTTON(HOME)) {
            /* HOME on the pads: the TRACKS view, and back. */
            gk_home_used = 1;
            if (gk_peek && gk_track_page >= 2) gk_track_page = gk_peek_ret;   /* HOME on a list: back under it */
            else gk_track_page = gk_track_page ? 0U : 1U;                       /* pads <> TRACKS */
            gk_peek = 0;
            cache->title_cache = ~0U; cache->middle_cache = ~0U;
            memset(cache->tile_cache, 0xff, sizeof cache->tile_cache); cache->hint_cache = ~0U;
            if (!paint_rendering) (void)gk_hits_take();
            goto controls_done;
        }
        if ((pressed & (BUTTON(ENV) | BUTTON(LFO))) && !gk_seq_page) {
            /* ENV / LFO: their page (the SEQ page uses them to choose the slot). Again: the pads. */
            unsigned want = (pressed & BUTTON(ENV)) ? GK_MOD_ENV : GK_MOD_LFO;
            gk_mod_page = gk_mod_page == want ? 0U : want;
            gk_fx_page = gk_song_page = gk_track_page = gk_sends_page = gk_osc_page = gk_glo_page = gk_arp_page = gk_rec_page = 0;
            memset(cache->tile_cache, 0xff, sizeof cache->tile_cache); cache->hint_cache = ~0U; cache->middle_cache = ~0U;
            goto controls_done;
        }
        if ((pressed & BUTTON(EDIT)) && !gk_seq_page && !gk_song_page) {
            /* EDIT: the bass SYNTH pages in turn, then the pads. */
            unsigned n = gk_osc_pages();
            gk_osc_page = gk_osc_page ? (gk_osc_page + 1U) % (n + 1U) : 1U;
            gk_fx_page = gk_track_page = gk_mod_page = gk_sends_page = gk_glo_page = gk_arp_page = gk_rec_page = 0;
            memset(cache->tile_cache, 0xff, sizeof cache->tile_cache); cache->hint_cache = ~0U; cache->middle_cache = ~0U;
            goto controls_done;
        }
        /* PLAY: on the SEQ page it starts the scene and slot being edited. */
        if ((pressed & BUTTON(PLAY)) &&
            (gk_rec_page ? gk_rec_play() : gk_seq_page ? gk_play_slot(gk_seq_sel / GK_SLOTS, gk_seq_sel % GK_SLOTS) : gk_play_toggle()) < 0) { retry_reset = 1; return 0; }
        const int16_t *e = controls->encoders;
        if (gk_seq_page) {
            /* SEQ page: white keys = steps of the key window, OCT = window (bass roll:
             * transposes the selected note),
             * SELECT = scene, K4 = slot (ENV / LFO also step it), ALGORITHM = lane (or BASS),
             * PRESETS = bass pitch, K1 velocity, K2 grid, K3 bars. */
            unsigned sc = gk_seq_sel / GK_SLOTS, sl = gk_seq_sel % GK_SLOTS;
            const struct gk_pattern *p = gk_seq_pattern(sc, sl);
            if (!p) goto controls_done;
            unsigned w = gk_seq_window(p), len = p->bars * gk_grid_steps(p->grid);
            unsigned bass = gk_seq_row >= GK_LANES;
            uint32_t full_before = gk_full_ms();
            gk_seq_view(sc, sl, &gk_v);
            const struct gk_view *vw = &gk_v;
            {
                /* EDIT (not in cursor mode): a tap copies the slot, held 0.6 s pastes over it. */
                static unsigned edit_held, edit_long;
                static uint32_t edit_ms;
                static char msg[40];
                /* Taps on the same slot within 3 s step what is copied: WHOLE SLOT > DRUMS > BASS;
                 * another slot, or a paste, starts again at WHOLE SLOT. */
                static unsigned part, part_sel, seen_sel;
                static uint32_t part_ms;
                if (gk_seq_sel != seen_sel) { seen_sel = gk_seq_sel; part_sel = 0; }
                if ((pressed & BUTTON(EDIT)) && !gk_seq_curmode) { edit_held = 1; edit_long = 0; edit_ms = now; }
                if (!gk_seq_curmode && edit_held && !edit_long && (controls->buttons & BUTTON(EDIT)) && now - edit_ms >= 600U) {
                    edit_long = 1;
                    int r = gk_seq_paste(sc, sl);
                    part_sel = 0;
                    if (r == -2) gk_seq_msg = "NOTHING COPIED YET: TAP EDIT";
                    else if (r == 0) {
                        strcpy(msg, "PASTED INTO SC1 "); msg[14] = (char)('1' + sc); strcat(msg, gk_slot_name(sl));
                        unsigned cp = gk_seq_clip_part(); if (cp) strcat(msg, cp == 1 ? " DRUMS" : " BASS");
                        gk_seq_msg = msg; gk_seq_cursor = -1;
                    }
                    if (r != -1) gk_seq_msg_ms = now;   /* -1: the song is full (shown below) */
                }
                if (edit_held && !(controls->buttons & BUTTON(EDIT))) {
                    if (!edit_long && !gk_seq_curmode) {
                        part = part_sel == gk_seq_sel + 1U && now - part_ms < 3000U ? (part + 1U) % 3U : 0U;
                        part_sel = gk_seq_sel + 1U; part_ms = now;
                        if (gk_seq_copy(sc, sl, part) == 0) {
                            static const char *const parts[3] = {"", " DRUMS", " BASS"};
                            strcpy(msg, "COPIED SC1 "); msg[9] = (char)('1' + sc); strcat(msg, gk_slot_name(sl)); strcat(msg, parts[part]);
                            gk_seq_msg = msg; gk_seq_msg_ms = now;
                        }
                    }
                    edit_held = 0;
                }
            }
            if (pressed & BUTTON(SCL)) {
                /* SEL: cursor mode on (on the first note: earliest step, top row) or off. */
                if (gk_seq_curmode && gk_seq_cursor >= 0) gk_seq_cursor_last = gk_seq_cursor;
                gk_seq_curmode ^= 1U; gk_seq_cursor = -1;
                if (gk_seq_curmode && gk_seq_cursor_last >= 0) {
                    /* Back where it was (same row or pitch); clamped if the pattern got shorter. */
                    gk_seq_cursor = gk_seq_cursor_last < (int)len ? gk_seq_cursor_last : (int)len - 1;
                    gk_seq_keys = (unsigned)gk_seq_cursor / w;
                } else if (gk_seq_curmode) {
                    gk_seq_cursor = 0;
                    if (!bass) gk_seq_row = 0;
                    for (unsigned st = 0; st < len; ++st) {
                        if (!bass && vw->drum[st]) {
                            unsigned l = 0; while (!((vw->drum[st] >> l) & 1U)) ++l;
                            gk_seq_row = l; gk_seq_cursor = (int)st; break;
                        }
                        if (bass && vw->note[st]) { gk_seq_pitch = vw->note[st]; gk_seq_cursor = (int)st; break; }
                    }
                    gk_seq_keys = (unsigned)gk_seq_cursor / w;
                }
            }
            int paging = !!(pressed & BUTTON(OCT_UP)) - !!(pressed & BUTTON(OCT_DOWN));
            /* Bass roll with a note selected (under the cursor, or the last one entered):
             * OCT +/- transposes it a semitone, and the selection follows it. */
            int sel_note = paging && bass && gk_seq_cursor >= 0 && gk_seq_cursor < (int)len
                         ? gk_seq_bass_at(vw, (unsigned)gk_seq_cursor, gk_seq_pitch) : -1;
            if (sel_note >= 0) {
                unsigned n = gk_seq_bass_transpose(sc, sl, (unsigned)sel_note, paging);
                if (n) gk_seq_pitch = n;
                paging = 0;
            }
            if (paging) {
                int k = (int)gk_seq_keys + paging, last = (int)gk_seq_windows(p) - 1;
                gk_seq_keys = (unsigned)(k < 0 ? 0 : k > last ? last : k);
                if (gk_seq_curmode && gk_seq_cursor >= 0) {
                    unsigned c = gk_seq_keys * w + (unsigned)gk_seq_cursor % w;
                    gk_seq_cursor = (int)(c < len ? c : len - 1U);
                }
            }
            if (gk_seq_curmode) {
                if (gk_seq_cursor < 0 || gk_seq_cursor >= (int)len) gk_seq_cursor = 0;
                if (e[2]) {   /* K1: cursor left / right; the view follows */
                    int c = gk_seq_cursor + e[2];
                    gk_seq_cursor = c < 0 ? 0 : c >= (int)len ? (int)len - 1 : c;
                    gk_seq_keys = (unsigned)gk_seq_cursor / w;
                }
                if (e[3]) {   /* K2: cursor down (clockwise) / up */
                    if (!bass) {
                        int r = (int)gk_seq_row + e[3];
                        gk_seq_row = (unsigned)(r < 0 ? 0 : r > GK_LANES - 1 ? GK_LANES - 1 : r);
                    } else {
                        int v = (int)gk_seq_pitch - e[3];
                        gk_seq_pitch = (unsigned)(v < 24 ? 24 : v > 72 ? 72 : v);
                    }
                }
                unsigned c = (unsigned)gk_seq_cursor;
                int at = bass ? gk_seq_bass_at(vw, c, gk_seq_pitch) : -1;
                if (pressed & BUTTON(EDIT)) {   /* EDIT: add a note here, or delete the one here */
                    if (!bass) gk_seq_drum_toggle(sc, sl, gk_seq_row, c, gk_seq_vel);
                    else if (at >= 0) gk_seq_bass_toggle(sc, sl, (unsigned)at, gk_seq_pitch, 1, 0);
                    else gk_seq_bass_toggle(sc, sl, c, gk_seq_pitch, gk_seq_len, gk_seq_vel);
                    gk_seq_view(sc, sl, &gk_v);
                    at = bass ? gk_seq_bass_at(vw, c, gk_seq_pitch) : -1;
                }
                if (e[4]) {   /* K3: note length */
                    if (bass && at >= 0) {
                        gk_seq_bass_edit(sc, sl, (unsigned)at, e[4], 0);
                        int v = (int)gk_seq_len + e[4];   /* new notes take the length set last */
                        gk_seq_len = (unsigned)(v < 1 ? 1 : v > 16 ? 16 : v);
                    }
                    else { gk_seq_msg = bass ? "NO NOTE UNDER THE CURSOR" : "DRUM HITS HAVE NO LENGTH"; gk_seq_msg_ms = now; }
                }
                if (e[5]) {   /* K4: nudge the note left / right; the cursor follows */
                    int dir = e[5] > 0 ? 1 : -1, n = e[5] > 0 ? e[5] : -e[5], moved = 0;
                    for (int i = 0; i < n; ++i) {
                        int to = bass ? (at >= 0 ? gk_seq_bass_move(sc, sl, (unsigned)at, dir) : -1)
                                      : gk_seq_drum_move(sc, sl, gk_seq_row, (unsigned)gk_seq_cursor, dir);
                        if (to < 0) break;
                        gk_seq_cursor += to - (bass ? at : gk_seq_cursor);
                        if (bass) at = to;
                        moved = 1;
                    }
                    if (!moved) { gk_seq_msg = (bass ? at < 0 : !((vw->drum[c] >> gk_seq_row) & 1U)) ? "NO NOTE UNDER THE CURSOR" : "CAN'T MOVE THERE"; gk_seq_msg_ms = now; }
                    gk_seq_keys = (unsigned)gk_seq_cursor / w;
                }
            }
            for (unsigned i = 0; i < w; ++i)
                if (key_down & (1U << white_keys[i]) & ~blocked_keys) {
                    unsigned st = gk_seq_keys * w + i;
                    if (st >= len) continue;
                    if (gk_seq_row < GK_LANES) gk_seq_drum_toggle(sc, sl, gk_seq_row, st, gk_seq_vel);
                    else gk_seq_bass_toggle(sc, sl, st, gk_seq_pitch, gk_seq_len, gk_seq_vel);
                    gk_seq_cursor = (int)st;
                }
            /* SELECT: the scene (the same slot in it). */
            unsigned sel_before = gk_seq_sel;
            if (e[0]) {
                int v = (int)sc + (e[0] > 0 ? 1 : -1);
                v = v < 0 ? 0 : v >= GK_SCENES ? GK_SCENES - 1 : v;
                gk_seq_sel = (unsigned)v * GK_SLOTS + sl;
            }
            /* K4 (not in cursor mode): the slot in the pads' order, INTRO 1 > INTRO 2 > OUTRO 1 >
             * OUTRO 2 > VAR 1-4 > FILL 1-4. */
            if (e[5] && !gk_seq_curmode) {
                unsigned at = 0;
                while (at < 11U && gk_pad_slots[at] != sl) ++at;
                int v = (int)at + e[5];
                v = v < 0 ? 0 : v > 11 ? 11 : v;
                gk_seq_sel = sc * GK_SLOTS + gk_pad_slots[v];
            }
            int slot_step = !!(pressed & BUTTON(LFO)) - !!(pressed & BUTTON(ENV));
            if (slot_step) {
                int v = (int)gk_seq_sel + slot_step, n = GK_SCENES * GK_SLOTS;
                gk_seq_sel = (unsigned)(v < 0 ? 0 : v >= n ? n - 1 : v);
            }
            if (gk_seq_sel != sel_before) {
                gk_seq_keys = 0; gk_seq_cursor = -1;
                gk_queue_slot(gk_seq_sel / GK_SLOTS, gk_seq_sel % GK_SLOTS);   /* playing: it plays next */
                goto controls_done;   /* the other knobs act on the new slot from the next turn */
            }
            if (e[1]) {
                int v = (int)gk_seq_row + e[1];
                gk_seq_row = (unsigned)(v < 0 ? 0 : v > GK_LANES ? GK_LANES : v);
            }
            if (e[6]) {
                int v = (int)gk_seq_pitch + e[6];
                gk_seq_pitch = (unsigned)(v < 24 ? 24 : v > 72 ? 72 : v);
                gk_seq_row = GK_LANES;
            }
            if (e[2] && !gk_seq_curmode) {
                int v = (int)gk_seq_vel + e[2] * 4;
                gk_seq_vel = (unsigned)(v < 8 ? 8 : v > 127 ? 127 : v);
                if (gk_seq_cursor >= 0) {   /* also the last step pressed */
                    if (gk_seq_row < GK_LANES) gk_seq_drum_velocity(sc, sl, (unsigned)gk_seq_cursor, e[2] * 4);
                    else gk_seq_bass_edit(sc, sl, (unsigned)gk_seq_cursor, 0, e[2] * 4);
                }
            }
            if (e[3] && !gk_seq_curmode) {
                /* The grid changes the steps, not the notes: the cursor keeps its time. */
                int g = (int)p->grid + (e[3] > 0 ? 1 : -1);
                unsigned from = gk_grid_steps(p->grid);
                if (g >= 0 && g < GK_GRIDS && gk_seq_grid(sc, sl, (unsigned)g) == 0) {
                    p = gk_seq_pattern(sc, sl);
                    unsigned to = gk_grid_steps(p->grid), nw = gk_seq_window(p);
                    if (gk_seq_cursor >= 0) gk_seq_cursor = (int)((unsigned)gk_seq_cursor * to / from);
                    if (gk_seq_cursor_last >= 0) gk_seq_cursor_last = (int)((unsigned)gk_seq_cursor_last * to / from);
                    gk_seq_keys = gk_seq_cursor >= 0 ? (unsigned)gk_seq_cursor / nw : gk_seq_keys * w * to / from / nw;
                    if (gk_seq_keys >= gk_seq_windows(p)) gk_seq_keys = gk_seq_windows(p) - 1U;
                    if (p->grid == GK_GRID_ALLT) { gk_seq_msg = "ALLTRIPLETS: ALL NOTES PLAY AS 1/16T"; gk_seq_msg_ms = now; }
                }
            }
            if (e[4] && !gk_seq_curmode) {
                int b = (int)p->bars + (e[4] > 0 ? 1 : -1);
                while (b >= 1 && b <= 4 && !gk_grid_valid(p->grid, (unsigned)b)) b += e[4] > 0 ? 1 : -1;
                if (b >= 1 && b <= 4) gk_seq_bars(sc, sl, (unsigned)b);
                p = gk_seq_pattern(sc, sl);
                if (gk_seq_keys >= gk_seq_windows(p)) gk_seq_keys = gk_seq_windows(p) - 1U;
                gk_seq_cursor = -1;
            }
            if (gk_full_ms() != full_before) { gk_seq_msg = "SONG MEMORY FULL: NOT ADDED"; gk_seq_msg_ms = now; }
            goto controls_done;
        }
        {
            uint32_t down = key_down & ~blocked_keys, up = old_keys & ~controls->keys;
            /* Bass keys: each one on and off (the arpeggiator holds chords); keys
             * still held when the page stops playing the bass are let go. */
            uint32_t release = up & gk_bass_keys;
            if (!gk_keys_bass()) release = gk_bass_keys;
            for (unsigned k = 0; k < 27; ++k) if (release & (1U << k)) { gke_bass_note(gk_key_note(k), 0); gk_rec_bass(gk_key_note(k), 0); }
            gk_bass_keys &= ~release;
            if (gk_on_pads()) {
                for (unsigned i = 0; i < 16; ++i)
                    if (down & (1U << white_keys[i]))
                        if (gk_pad(i) < 0) { retry_reset = 1; return 0; }
            } else if (gk_keys_bass()) {
                for (unsigned k = 0; k < 27; ++k)
                    if (down & (1U << k)) { gk_bass_keys |= 1U << k; gke_bass_note(gk_key_note(k), 100); if (gk_rec_page) gk_rec_bass(gk_key_note(k), 100); }
            } else {
                for (unsigned i = 0; i < 16; ++i)
                    if (down & (1U << white_keys[i])) { gke_drum_hit(i & 7U, i < 8 ? 100U : 127U); if (gk_rec_page) gk_rec_drum(i & 7U, i < 8 ? 100U : 127U); }
            }
        }
        if (e[0] && !gk_fx_page && !gk_mod_page && !gk_osc_page) gk_tempo_edit(e[0]);                       /* SELECT: tempo (on the FX pages: the page) */
        int oct_step = !!(pressed & BUTTON(OCT_DOWN)) - !!(pressed & BUTTON(OCT_UP));   /* OCT: down / up a row */
        unsigned gk_tracks_here = gk_track_page && !gk_fx_page && !gk_song_page;
        if (gk_usave) {
            /* Save view: K3 the USER slot, K1 cursor, K2 letter, K4 delete. */
            if (e[4]) { int v = (int)gk_usave_slot + e[4]; gk_usave_slot = (unsigned)(v < 0 ? 0 : v >= GK_USER ? GK_USER - 1 : v); gk_usave_confirm = 0; }
            if (e[2] || e[3] || e[5]) gk_name_knobs(gk_usave_name, &gk_usave_cur, e[2], e[3], e[5] != 0, 0);
            goto controls_done;
        }
        unsigned gk_home_here = gk_tracks_here || gk_on_pads();
        if (gk_home_here) {
            /* HOME pages: ALGORITHM the drum kit, PRESETS the bass preset (each also selects
             * its track for K3); OCT on pages 2-4 transposes the bass keyboard. */
            if (e[1]) { gk_sound_step(1, e[1]); gk_track_sel = 0; }
            if (e[6]) { gk_sound_step(0, e[6]); gk_track_sel = 1; }
            if ((e[1] || e[6]) && !gk_usave) {
                /* The list of what they choose pops up (drum kits / bass presets). */
                unsigned want = e[6] ? 3U : 2U;
                if (gk_track_page < 2) { gk_peek_ret = gk_track_page; gk_peek = 1; }
                if (gk_track_page != want) {
                    gk_track_page = want; gk_list_bass = want == 3;
                    cache->title_cache = ~0U; cache->middle_cache = ~0U;
                    memset(cache->tile_cache, 0xff, sizeof cache->tile_cache); cache->hint_cache = ~0U;
                }
                gk_peek_ms = now;
            }
            if (oct_step && gk_tracks_here) {
                int o = gk_bass_oct - oct_step;
                o = o < -2 ? -2 : o > 2 ? 2 : o;
                if (o != gk_bass_oct) {
                    for (unsigned k = 0; k < 27; ++k) if (gk_bass_keys & (1U << k)) gke_bass_note(gk_key_note(k), 0);
                    gk_bass_keys = 0; gk_bass_oct = o; cache->hint_cache = ~0U;
                }
            }
        }
        if (gk_tracks_here && gk_track_page >= 2) {
            /* Preset list: K3 moves through it; the sound changes at once. */
            if (e[4]) { gk_sound_step(gk_track_page == 2, e[4]); gk_track_sel = gk_track_page == 2 ? 0U : 1U; }
            if (e[5]) { gk_list_bass = e[5] > 0; cache->hint_cache = ~0U; }   /* K4: the keys play the drums / bass */
            goto controls_done;
        }
        if (gk_rec_page) {
            /* REC page: K1-K4 quantize, velocity, mode, click; ALGORITHM the lane; PRESETS the click level. */
            for (unsigned k = 0; k < 4; ++k) if (e[2 + k]) gk_rec_knob(k, e[2 + k]);
            if (e[6]) gk_rec_knob(4, e[6]);
            if (e[1]) { gk_rec_lane(e[1]); cache->hint_cache = ~0U; }
            goto controls_done;
        }
        if (gk_arp_page) {
            /* ARPEGGIATOR page: K1-K4 rate, direction, octaves, gate; ALGORITHM hold. */
            for (unsigned k = 0; k < 4; ++k) if (e[2 + k]) gk_arp_knob(k, e[2 + k]);
            if (e[1]) gk_arp_knob(4, e[1]);
            goto controls_done;
        }
        if (gk_glo_page) {
            /* GLOBAL page: OCT + / - next / previous page, K1-K4 its settings. */
            if (oct_step) {
                int v = (int)gk_glo_page - oct_step;
                v = v < 1 ? 1 : v > GK_GLO_PAGES ? GK_GLO_PAGES : v;
                if ((unsigned)v != gk_glo_page) { gk_glo_page = (unsigned)v; cache->hint_cache = ~0U; }
                goto controls_done;
            }
            for (unsigned k = 0; k < 4; ++k) if (e[2 + k]) gk_global_knob(gk_glo_page - 1U, k, e[2 + k]);
            goto controls_done;
        }
        if (e[1] && !gk_fx_page && !gk_home_here && gk_mod_page != GK_MOD_ENV) gk_sound_step(1, e[1]);    /* ALGORITHM: drum kit (ENV: drums / bass) */
        if (gk_song_page) {
            /* SONG page: PRESETS chooses the slot; K1-K4 edit the working song's name. */
            if (e[6]) {
                int v = (int)gk_song_sel + e[6];
                gk_song_sel = (unsigned)(v < 0 ? 0 : v >= GK_SONGS ? GK_SONGS - 1 : v);
                gk_song_confirm = 0; cache->hint_cache = ~0U;
            }
            if (e[2] || e[3] || e[4] || e[5]) {
                static const char chars[] = " ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-";
                enum { NCH = sizeof chars - 1 };
                char n[GK_NAME + 1];
                memset(n, ' ', GK_NAME); n[GK_NAME] = 0;
                const char *cur = gk_song_name();
                for (unsigned i = 0; i < GK_NAME && cur[i]; ++i) n[i] = cur[i];
                unsigned c = gk_name_cur < GK_NAME ? gk_name_cur : 0;
                if (e[2]) { int v = (int)c + e[2]; c = (unsigned)(v < 0 ? 0 : v >= GK_NAME ? GK_NAME - 1 : v); }   /* K1: cursor */
                if (e[3]) {                                                       /* K2: the letter */
                    const char *at = n[c] ? strchr(chars, n[c]) : NULL;
                    int v = (at ? (int)(at - chars) : 0) + e[3];
                    v %= NCH; if (v < 0) v += NCH;
                    n[c] = chars[v];
                }
                if (e[4]) { memmove(n + c, n + c + 1, GK_NAME - c - 1); n[GK_NAME - 1] = ' '; }   /* K3: delete */
                if (e[5]) { memmove(n + c + 1, n + c, GK_NAME - c - 1); n[c] = ' '; }             /* K4: insert a space */
                gk_name_cur = c;
                gk_song_set_name(n);
                gk_name_ms = now | 1U; gk_song_confirm = 0; cache->hint_cache = ~0U;
            }
            goto controls_done;
        }
        if (gk_osc_page) {
            /* SYNTH page: K1-K4 its 4 settings. */
            unsigned n = gk_osc_pages();
            if (gk_osc_page > n) gk_osc_page = n;   /* a preset of another engine */
            if (e[0]) {
                /* SELECT: next / previous SYNTH page. */
                int v = (int)gk_osc_page + e[0];
                v = v < 1 ? 1 : v > (int)n ? (int)n : v;
                if ((unsigned)v != gk_osc_page) {
                    gk_osc_page = (unsigned)v;
                    memset(cache->tile_cache, 0xff, sizeof cache->tile_cache); cache->hint_cache = ~0U; cache->middle_cache = ~0U;
                }
                goto controls_done;
            }
            for (unsigned k = 0; k < 4; ++k) if (e[2 + k]) gk_osc_knob(gk_osc_page - 1U, k, e[2 + k]);
            goto controls_done;
        }
        if (gk_mod_page) {
            /* ENV / LFO page: SELECT chooses the lane or track, K1-K4 its settings. */
            unsigned n = gk_mod_targets(gk_mod_page), *t = &gk_mod_target[gk_mod_page];
            if (e[0]) { int v = (int)*t + e[0]; *t = (unsigned)(v < 0 ? 0 : v >= (int)n ? (int)n - 1 : v); }
            if (gk_mod_page == GK_MOD_LFO && e[6]) { int v = (int)*t + e[6]; *t = (unsigned)(v < 0 ? 0 : v >= (int)n ? (int)n - 1 : v); }   /* PRESETS: LFO, FILTER */
            if (gk_mod_page == GK_MOD_ENV) {
                /* ENV: ALGORITHM right the bass, left back to the drum lane; PRESETS the lanes 1-8. */
                static unsigned lane;
                if (*t < GK_LANES) lane = *t;
                if (e[1]) *t = e[1] > 0 ? GK_LANES : lane;
                if (e[6]) { int v = (int)lane + e[6]; *t = lane = (unsigned)(v < 0 ? 0 : v >= GK_LANES ? GK_LANES - 1 : v); }
            }
            if (*t >= n) *t = 0;
            for (unsigned k = 0; k < 4; ++k) if (e[2 + k]) gk_mod_knob(gk_mod_page, *t, k, e[2 + k]);
            goto controls_done;
        }
        if (gk_fx_page) {
            /* FX page: SELECT (and OCT + / -) the next / previous page, ALGORITHM the next /
             * previous effect, PRESETS = FX preset, K1-K4 = that page's settings; on DRUM
             * COMP, OCT + / - choose the track or a lane's compressor. */
            unsigned ent = gk_fx_order[gk_fx_page - 1U];
            if (oct_step && !(ent & (GK_FX_SENDS | GK_FX_BASS)) && (ent & 15U) == GK_FX_COMP) {
                gk_fx_target_step(GK_FX_COMP, -oct_step);
                goto controls_done;
            }
            if (oct_step || e[0] || e[1]) {
                /* SELECT / OCT: the pages of this block in turn (FX: REVERB .. DIST SND 3;
                 * SEL: DRUM EQ LOW .. BASS COMP); ALGORITHM: the next / previous effect's first page. */
                int v = (int)gk_fx_page, lo = gk_fx_page > GK_FX_MAIN ? GK_FX_MAIN + 1 : 1, hi = lo == 1 ? GK_FX_MAIN : GK_FX_SEQ;
                if (e[1]) {
                    int d = e[1] > 0 ? 1 : -1;
                    do v += d; while (v >= lo && v <= hi && !gk_fx_first(v));
                    if (v < lo || v > hi) v = (int)gk_fx_page;
                } else v += e[0] ? e[0] : -oct_step;
                v = v < lo ? lo : v > hi ? hi : v;
                if ((unsigned)v != gk_fx_page) {
                    gk_fx_goto((unsigned)v);
                    memset(cache->tile_cache, 0xff, sizeof cache->tile_cache); cache->hint_cache = ~0U; cache->middle_cache = ~0U;
                    cache->title_cache = ~0U;
                }
                goto controls_done;
            }
            if (gk_sends_page) {
                /* SENDS page: K1-K4 the sends of its 4 lanes (bass page: K1 the bass send, K4 the FX return). */
                for (unsigned k = 0; k < 4; ++k) {
                    if (!e[2 + k]) continue;
                    if (gk_sends_part < 2) gk_send_edit(gk_sends_page - 1U, gk_sends_part * 4U + k, e[2 + k]);
                    else if (k == 0) gk_send_edit(gk_sends_page - 1U, GK_LANES, e[2 + k]);
                    else if (k == 3) gk_return_edit(gk_sends_page - 1U, e[2 + k]);
                }
                goto controls_done;
            }
            unsigned fx = gk_fx_order[gk_fx_page - 1U] & 15U;
            if (e[6]) gk_fx_preset_step(fx, e[6]);
            for (unsigned k = 0; k < 4; ++k) if (e[2 + k]) gk_fx_knob(fx | (gk_fx_order[gk_fx_page - 1U] & GK_FX_MORE), k, e[2 + k]);
            goto controls_done;
        }
        if (gk_track_page == 1) {
            /* TRACKS: K4 picks DRUMS or BASS, K1 level, K2 pan, K3 kit / bass preset. */
            if (e[5]) gk_track_sel = e[5] > 0 ? 1U : 0U;
            for (unsigned k = 0; k < 3; ++k) if (e[2 + k]) gk_track_edit(gk_track_sel, k, e[2 + k]);
            goto controls_done;
        }
        if (e[2]) gk_track_knob(0, e[2]);                                   /* K1: drum level */
        if (e[3]) gk_track_knob(1, e[3]);                                   /* K2: bass level */
        if (e[4]) gk_sound_step(gk_track_sel ? 0U : 1U, e[4]);              /* K3: the selected track's sound */
        if (e[5]) gk_swing_edit(e[5]);                                      /* K4: swing */
        goto controls_done;
    }
    /* A project received over MIDI can replace the current instrument while
     * its editor is open. Leave editors that cannot apply to the new source. */
    if (page == NAME && groove_source_type(track) != GROOVE_DX7)
        page = OVERVIEW;
    if ((controls->buttons & (BUTTON(HOME) | BUTTON(SAVE))) == (BUTTON(HOME) | BUTTON(SAVE)) &&
        (pressed & (BUTTON(HOME) | BUTTON(SAVE)))) {
        int r = groove_edit_undo();
        notice = r ? "NOTHING TO UNDO / STOP REC FIRST" : "UNDO / REDO APPLIED";
        notice_until = now + 2000U;
        page = music_page;
        goto controls_done;
    }
    if ((pressed & BUTTON(SEQ)) && ((controls->buttons & BUTTON(HOME)) ||
        (page == EFFECTS && effects_page == 2 && controls->buttons == BUTTON(SEQ)))) {
        groove_screen_tap(now);
        seq_down = edit_down = 0;
        if (controls->buttons & BUTTON(HOME)) page = music_page;
        goto controls_done;
    }
    if ((controls->buttons & (BUTTON(HOME) | BUTTON(GLO))) == (BUTTON(HOME) | BUTTON(GLO)) &&
        (pressed & (BUTTON(HOME) | BUTTON(GLO)))) {
        page = BLE; glo_down = glo_used = ble_view = ble_forget = ble_action = 0; ble_result = 0;
        goto controls_done;
    }
    /* Keep the original HOME+PRESETS shortcut, including after HOME opens
     * the browser. A source replacement still requires an explicit SAVE. */
    if ((controls->buttons & BUTTON(HOME)) && controls->encoders[6] &&
        !(controls->buttons & BUTTON(PLAY))) {
        source_preview = (unsigned)((int)groove_source_type(track) +
            controls->encoders[6] % GROOVE_SOURCES + GROOVE_SOURCES) % GROOVE_SOURCES;
        page = SOURCE; source_result = 0;
        goto controls_done;
    }
    if ((controls->buttons & (BUTTON(SEQ) | BUTTON(EDIT))) == (BUTTON(SEQ) | BUTTON(EDIT)) &&
        (pressed & (BUTTON(SEQ) | BUTTON(EDIT)))) {
        if (!release_keys()) return 0;
        blocked_keys |= controls->keys;
        page = ACTIONS; action_confirm = 0; edit_down = seq_down = 0;
        goto controls_done;
    }
    if (seq_down && page == STEPS && now - seq_ms >= 600U) {
        page = ACTIONS; action_confirm = 0; seq_down = edit_down = 0;
        goto controls_done;
    }
    if (arp_down && !arp_long && now - arp_ms >= 600U) {
        arp_long = 1; if (page != ARP_EDIT) arp_page = 0; page = ARP_EDIT;
        goto controls_done;
    }
    /* Panel shortcuts precede modal editors. A menu must not swallow a
     * navigation key, transport control or the release of a held gesture. */
    if (glo_down && !(controls->buttons & BUTTON(GLO))) {
        unsigned tapped = !glo_used && now - glo_ms < 600U;
        glo_down = 0;
        blocked_keys |= controls->keys;
        if (tapped) page = page == MIX ? music_page : MIX;
    }
    if ((controls->buttons & (BUTTON(EDIT) | BUTTON(REC))) == (BUTTON(EDIT) | BUTTON(REC)) &&
        (pressed & (BUTTON(EDIT) | BUTTON(REC))) && groove_source_type(track) == GROOVE_DX7) {
        writing = rec_before_press;
        edit_down = glo_down = 0;
        page = NAME; name_cursor = 0;
        goto controls_done;
    }
    if (pressed & (BUTTON(HOME) | BUTTON(SEQ) | BUTTON(FX) | BUTTON(SCL) |
                   BUTTON(EDIT) | BUTTON(ENV) | BUTTON(LFO))) {
        glo_down = glo_used = 0;
        if (pressed & BUTTON(HOME)) {
            if (page == ACTIONS && action_confirm) action_confirm = 0;
            else if (page == BLE && ble_forget == 1) ble_forget = 0;
            else if (page == OVERVIEW) {
                preset_refresh(); project_result = 0; page = PRESET_BROWSER;
            } else page = OVERVIEW;
        } else if (pressed & BUTTON(SEQ)) {
            page = STEPS; seq_page = 0; step_follow = 1; cache->shown_page = ~0U;
        } else if (pressed & BUTTON(FX)) {
            if (page != EFFECTS) effects_page = 0;
            open_subpage(EFFECTS);
        } else if (pressed & BUTTON(SCL)) {
            if (groove_source_type(track) == GROOVE_DX7) {
                op = operator_selected[track] < 6 ? operator_selected[track] : 0;
                operator_selected[track] = (uint8_t)op;
                operator_page[track][op] = (uint8_t)(page == FM_EDIT && fm_group == 4 ? 5 : 4);
                fm_group = operator_page[track][op]; page = FM_EDIT;
            } else {
                advanced_edit = 1; page = TONE_EDIT;
                tone_pages[track][tone_slot()] = groove_source_type(track) == GROOVE_303 ? 1 : 0;
            }
        } else if (pressed & BUTTON(EDIT)) {
            unsigned edit = groove_source_type(track) == GROOVE_DX7 ? FM_QUICK : TONE_EDIT;
            edit_down = 1; edit_long = 0; edit_ms = now;
            page = page == FM_QUICK || page == FM_EDIT || page == edit ? music_page : edit;
            advanced_edit = 0;
            if (page == TONE_EDIT) tone_pages[track][tone_slot()] = 0;
            if (page == TONE_EDIT && groove_pad_count(track)) drum_parts[track] = (uint8_t)drum;
        } else if (pressed & BUTTON(ENV)) {
            if (groove_pad_count(track)) drum_parts[track] = (uint8_t)drum;
            open_subpage(FM_ENV);
        } else open_subpage(FM_LFO);
        goto controls_done;
    }
    if (edit_down && !edit_long && now - edit_ms >= 600U &&
        !(controls->buttons & (BUTTON(SEQ) | BUTTON(REC) | BUTTON(HOME)))) {
        edit_long = advanced_edit = 1;
        page = groove_source_type(track) == GROOVE_DX7 ? FM_EDIT : TONE_EDIT;
        goto controls_done;
    }
    if (arp_tap) {
        if (!release_keys()) return 0;
        blocked_keys |= controls->keys;
        groove_arp_set(track, !groove_arp_enabled(track));
        notice = groove_arp_enabled(track) ? "ARP ON / HOLD ARP FOR SETTINGS" : "ARP OFF / LIVE KEYS";
        notice_until = now + 2000U;
    }
    if (pressed & BUTTON(REC)) {
        writing ^= 1U;
        glo_down = 0;
        if (writing && (page == BLE || page == PROJECT || page == PRESET_BROWSER ||
                       page == MIX || page == NAME || (page >= SOURCE && page <= RHYTHM) ||
                       (page == STEPS && (seq_page == 1 || seq_page == 3)))) {
            page = STEPS; seq_page = 0; step_follow = 1;
        }
        goto controls_done;
    }
    if (page != STEPS && page != ACTIONS)
        octave = clamp(octave + !!(pressed & BUTTON(OCT_UP)) - !!(pressed & BUTTON(OCT_DOWN)), -2, 2);
    if ((pressed & BUTTON(SAVE)) && page != PROJECT && page != BLE &&
        page != SOURCE && page != ACTIONS) {
        project_return = page; page = PROJECT; project_result = 0;
        project_reload = project_operation = 0;
        project_slot = groove_project_slot(); project_factory = name_cursor = 0;
        glo_down = 0; project_refresh();
        goto controls_done;
    }
    if (pressed & BUTTON(GLO)) {
        glo_down = 1; glo_used = 0; glo_ms = now; blocked_keys |= old_keys;
    }
    if (glo_down || page == MIX) {
        if (glo_down && (now - glo_ms >= 600U || key_down || encoder_active(controls->encoders)))
            glo_used = 1;
        select_track(controls->encoders[0]);
        unsigned list[8], count = tracks_on(list), base = track_row(list, count, track) / 4 * 4;
        for (unsigned i = 0; i < 4; ++i)
            if (controls->encoders[2 + i] && base + i < count)
                groove_control_edit(list[base + i], 0, controls->encoders[2 + i], 0);
        for (unsigned i = 0; i < 16; ++i)
            if ((key_down & ~blocked_keys) & (1U << white_keys[i]) && (i & 7U) < count)
                groove_mix_toggle(list[i & 7U], i >= 8);
        goto controls_done;
    }
    if (page == OVERVIEW && !glo_down && (track == GK_DRUM_TRACK || track == GK_BASS_TRACK) &&
        (controls->encoders[1] || controls->encoders[6])) {
        /* GK tracks: ALGORITHM and PRESETS choose the GK drum kit and bass,
         * as on the GK page, instead of the engine and the factory presets. */
        struct gk_status st; gk_status_read(&st);
        if (!st.active) gk_enter();
        gk_sound_step(1, controls->encoders[1]);
        gk_sound_step(0, controls->encoders[6]);
        gk_status_read(&st);
        static char line[40];
        strcpy(line, controls->encoders[1] ? "GK KIT: " : "GK BASS: ");
        strncat(line, controls->encoders[1] ? gk_kit_name(st.kit) : gk_bass_name(st.bass), 24);
        notice = line; notice_until = now + 1500U;
        goto controls_done;
    }
    if (page == OVERVIEW && !glo_down && controls->encoders[6]) {
        int current = preset_loaded ? (int)preset_current_slot : controls->encoders[6] > 0 ? -1 : GROOVE_PROJECT_SLOTS;
        unsigned slot = (unsigned)clamp(current + controls->encoders[6],
                                        0, GROOVE_PROJECT_SLOTS - 1);
        if (!preset_loaded || slot != preset_current_slot) {
            struct groove_view view = {0}; groove_get_view(track, cursor, &view);
            preset_slot = slot; preset_bank = preset_current_bank; preset_refresh();
            preset_load(view.playing, now);
        }
        goto controls_done;
    }
    if (page == PRESET_BROWSER) {
        play_handled = 1;
        int delta = controls->encoders[0] + controls->encoders[6];
        unsigned bank = (unsigned)clamp((int)preset_bank + controls->encoders[2], 0, 1);
        unsigned slot = (unsigned)clamp((int)preset_slot + delta, 0, GROOVE_PROJECT_SLOTS - 1);
        unsigned load = 0, start = 0;
        for (unsigned i = 0; i < 16; ++i)
            if ((key_down & ~blocked_keys) & (1U << white_keys[i])) {
                struct groove_view view = {0}; groove_get_view(track, cursor, &view);
                slot = i; load = 1; start = view.playing;
            }
        if (bank != preset_bank || slot != preset_slot) {
            preset_bank = bank; preset_slot = slot; project_result = 0;
            preset_refresh();
            struct groove_view view = {0}; groove_get_view(track, cursor, &view);
            load = 1; start = view.playing;
        }
        if (pressed & BUTTON(PLAY)) { load = 1; start = 1; }
        if (load) {
            preset_load(start, now);
            if (!(pressed & BUTTON(PLAY)) && !key_down) page = PRESET_BROWSER;
        }
        goto controls_done;
    }
    if (page == SOURCE) {
        int delta = controls->encoders[0] + controls->encoders[1] + controls->encoders[3] + controls->encoders[6];
        source_preview = (unsigned)((int)source_preview + delta % GROOVE_SOURCES + GROOVE_SOURCES) % GROOVE_SOURCES;
        if (pressed & BUTTON(SAVE)) {
            source_result = groove_source_set(track, source_preview);
            if (!source_result) {
                memset(tone_pages[track], 0, sizeof tone_pages[track]);
                drum_parts[track] = drum = 0;
                selected_note = groove_pad_count(track) ? groove_pad_note(track, 0) : 60;
                page = music_page;
            }
        }
        goto controls_done;
    }
    if (page == ACTIONS) {
        int move = controls->encoders[6] + controls->encoders[3];
        int paging = !!(pressed & BUTTON(OCT_UP)) - !!(pressed & BUTTON(OCT_DOWN));
        if (move || paging) {
            cursor = (unsigned)clamp((int)cursor + move + paging * 16, 0,
                                     (int)groove_sequence_length(track) - 1);
            step_follow = action_confirm = 0;
        }
        for (unsigned i = 0; i < 16; ++i)
            if ((key_down & ~blocked_keys) & (1U << white_keys[i])) {
                cursor = (cursor & ~15U) + i;
                step_follow = action_confirm = 0;
            }
        if (controls->encoders[0]) {
            action = (unsigned)clamp((int)action + controls->encoders[0], 0, ACTION_COUNT - 1);
            action_confirm = 0;
        }
        if (pressed & BUTTON(SAVE)) {
            int r = 0;
            unsigned operation = action;
            unsigned destructive = (action >= 7 && action <= 13) || action == 16;
            if (destructive && !action_confirm) { action_confirm = 1; goto controls_done; }
            action_confirm = 0;
            if (action <= 1) { page = STEPS; seq_page = action + 1; step_follow = 0; cache->shown_page = ~0U; }
            else if (action <= 4) {
                r = groove_edit_copy(track, cursor, action - 2);
                if (!r) action += 3; /* Select the matching paste command. */
            }
            else if (action <= 7) {
                unsigned wanted = action == 5 ? 1U : action == 6 ? 16U : 64U;
                r = groove_edit_clipboard_count() == wanted ? groove_edit_paste(track, cursor, action - 5) : -3;
            }
            else if (action <= 10) r = groove_edit_clear(track, cursor, action - 8);
            else if (action <= 13) r = groove_edit_repeat(track, (action - 9) * 16);
            else if (action == 14) r = groove_edit_undo();
            else if (action == 15) { r = groove_timbre_export(track, (uint8_t *)&tone_clip, sizeof tone_clip); tone_clip_ready = !r; }
            else if (action == 16) r = tone_clip_ready ? groove_timbre_import(track, (uint8_t *)&tone_clip, sizeof tone_clip) : -1;
            else if (action == 17) {
                if (groove_source_type(track) == GROOVE_DX7) { page = NAME; name_cursor = 0; }
                else r = -1;
            } else if (action == 18) { page = BLE; ble_view = ble_forget = ble_action = 0; ble_result = 0; }
            else {
                if (!post(0xff, 0, 0, 1)) return 0;
                memset(key_note, 0xff, sizeof key_note); project_keys = 0; writing = 0; page = OVERVIEW;
            }
            notice = r == -3 ? "COPY MATCHING STEP / PAGE / TRACK FIRST"
                : r == -2 ? "CHORD / LOCK TABLE FULL" : r ? "UNAVAILABLE / INCOMPATIBLE"
                : operation == 2 ? "STEP COPIED - CHOOSE DESTINATION"
                : operation == 3 ? "PAGE COPIED - CHOOSE DESTINATION"
                : operation == 4 ? "TRACK COPIED - CHOOSE DESTINATION"
                : operation == 5 ? "STEP PASTED - UNDO AVAILABLE"
                : operation == 6 ? "PAGE PASTED - UNDO AVAILABLE" : "DONE";
            notice_until = now + 2000U;
            cache->middle_cache = ~0U;
        }
        goto controls_done;
    }
    if (page == PROJECT) {
        if (old_page == PROJECT) {
            if (controls->encoders[0] || controls->encoders[6]) {
                project_slot = (unsigned)clamp((int)project_slot + controls->encoders[0] + controls->encoders[6], 0, GROOVE_PROJECT_SLOTS - 1);
                project_reload = project_operation = 0;
                project_refresh();
            }
            name_cursor = (unsigned)clamp((int)name_cursor + controls->encoders[2], 0, 11);
            if (controls->encoders[3] && !project_factory) {
                char name[13];
                groove_project_name(name);
                groove_project_rename(name_cursor, edit_character(name[name_cursor], controls->encoders[3]));
                project_reload = 0;
            }
            if (pressed & BUTTON(SAVE)) {
                unsigned overwrite = project_slot != groove_project_slot() && !project_stored_result;
                project_reload = overwrite && !project_reload ? 2 : 0;
                project_result = 0;
                if (!project_reload) {
                    project_operation = 3;
                    draw(ble);
                    paint_next = 180U / PAINT_ROWS;
                    paint_flush();
                    project_result = groove_project_save_slot(project_slot);
                    project_operation = 1;
                    project_refresh();
                }
            }
        }
        if (!project_result && !project_reload && project_operation == 1) {
            page = project_return;
            if (page == PRESET_BROWSER) preset_refresh();
            notice = "PROJECT SAVED";
            notice_until = now + 2000U;
            project_operation = 0;
        }
    } else if (page == NAME) {
        name_cursor = (unsigned)clamp((int)name_cursor + controls->encoders[0], 0, 9);
        if (controls->encoders[2]) {
            uint8_t patch[156];
            if (!groove_fm_copy(track, patch, NULL))
                groove_fm_name_edit(track, name_cursor,
                    edit_character((char)patch[145 + name_cursor], controls->encoders[2]));
        }
    } else if (page == BLE) {
        if (encoder_active(controls->encoders)) ble_forget = 0;
        ble_action = (unsigned)clamp((int)ble_action + controls->encoders[6], 0, ble_view ? 3 : 1);
        if (!ble_view) {
            unsigned flags = groove_settings_radio_flags(), role = groove_settings_role_value();
            for (unsigned i = 0; i < 2; ++i) {
                int delta = controls->encoders[2 + i];
                if (delta > 0) flags |= 1U << i;
                else if (delta < 0) flags &= ~(1U << i);
            }
            if (controls->encoders[4]) {
                role = (unsigned)clamp((int)role + controls->encoders[4],
                                       FM1_BLE_PERIPHERAL, FM1_BLE_CENTRAL);
            }
            if (flags != groove_settings_radio_flags() || role != groove_settings_role_value())
                ble_result = groove_settings_radio(flags, role);
            if (controls->encoders[5])
                groove_settings_clock(controls->encoders[5] > 0 ? GROOVE_CLOCK_MIDI : GROOVE_CLOCK_INTERNAL);
            if (pressed & BUTTON(SAVE)) {
                if (ble_action) {
                    if (ble_forget != 1) ble_forget = 1;
                    else { ble_result = fm1_ble_forget_bonds(); ble_forget = ble_result ? 0 : 2; }
                } else if ((flags & (GROOVE_RADIO_ON | GROOVE_RADIO_MIDI)) ==
                    (GROOVE_RADIO_ON | GROOVE_RADIO_MIDI) && role == FM1_BLE_CENTRAL) {
                    ble_view = 1; ble_action = ble->count ? 0 : 1; ble_forget = 0;
                    if (ble->state == FM1_BLE_IDLE) ble_result = fm1_ble_scan();
                } else ble_result = -1;
            }
        } else {
            unsigned count = ble->count > FM1_BLE_MAX_DEVICES ? FM1_BLE_MAX_DEVICES : ble->count;
            ble_device = (unsigned)clamp((int)ble_device + controls->encoders[0], 0,
                                         count ? (int)count - 1 : 0);
            if (pressed & BUTTON(SAVE)) {
                if (!ble_action) ble_result = fm1_ble_connect(ble_device);
                else if (ble_action == 1) {
                    ble_result = fm1_ble_scan();
                    if (!ble_result) ble_device = 0;
                } else if (ble_action == 2) ble_result = fm1_ble_disconnect();
                else { ble_view = ble_action = ble_forget = 0; ble_result = 0; }
            }
        }
    } else {
        if (page != BLE) {
            unsigned tracks = page == OVERVIEW || page == STEPS || page == FM_QUICK || page == ARP_EDIT ||
                page == EFFECTS || page == FM_ENV || (page == FM_LFO && groove_source_type(track) != GROOVE_DX7) ||
                (page == TONE_EDIT && !advanced_edit);
            select_track(tracks ? controls->encoders[0] : 0);
            {
                if (page == OVERVIEW && (controls->encoders[1] || controls->encoders[3])) {
                    /* Type and timbre are separate controls. Finish old note-offs
                     * before replacing the instance; held keys wait for release. */
                    blocked_keys |= controls->keys;
                    if (!release_keys())
                        return 0;
                    int type = (int)groove_source_type(track);
                    type = (type + (controls->encoders[1] + controls->encoders[3]) % GROOVE_SOURCES + GROOVE_SOURCES) %
                           GROOVE_SOURCES;
                    source_preview = (unsigned)type;
                    source_result = 0;
                    page = SOURCE;
                    cache->shown_page = ~0U;
                    operator_held = operator_long = 0;
                    goto controls_done;
                }
                int oct_delta = (int)((pressed >> OCT_UP) & 1U) - (int)((pressed >> OCT_DOWN) & 1U);
                if (page == STEPS) {
                    unsigned next = (unsigned)clamp((int)seq_page + controls->encoders[1], 0, 7);
                    struct groove_view v = {0}; groove_get_view(track, cursor, &v);
                    int move = controls->encoders[6] + (!next ? controls->encoders[3] : 0);
                    if (next != seq_page || move || oct_delta) {
                        move_step(&v, move, oct_delta);
                        if (move) writing = 0;
                    }
                    if (next != seq_page) { seq_page = next; cache->shown_page = ~0U; }
                    if (seq_page == 1 || seq_page == 3) step_adjust(seq_page == 3, controls->encoders, now);
                    else if (seq_page == 2) {
                        for (unsigned i = 0; i < 3; ++i) groove_sequence_setting_edit(i, controls->encoders[2 + i]);
                        sequence_length_adjust(controls->encoders[5]);
                    } else if (seq_page == 4) {
                        if (controls->encoders[2]) groove_settings_clock(controls->encoders[2] > 0
                            ? GROOVE_CLOCK_MIDI : GROOVE_CLOCK_INTERNAL);
                        groove_tempo_edit(controls->encoders[3]);
                        sequence_length_adjust(controls->encoders[4]);
                        groove_settings_midi(track,6,controls->encoders[5]);
                        if (controls->encoders[3] && groove_clock_mode()) {
                            notice = "EXT CLOCK - CHANGE BPM AT SOURCE"; notice_until = now + 2000U;
                        }
                    } else if (seq_page == 7) {
                        if (controls->encoders[2] || controls->encoders[3]) { blocked_keys |= controls->keys; if (!release_keys()) return 0; }
                        for (unsigned i=0;i<2;++i) if (controls->encoders[2+i]) {
                            /* Groove Keystone: the bass and drum tracks stay on; the
                             * others are off and hidden, so nothing could bring them back. */
                            if (!i && (int)groove_track_role(track)+controls->encoders[2] >= (int)GROOVE_TRACK_OFF) {
                                notice="GK NEEDS THIS TRACK"; notice_until=now+1500U; continue;
                            }
                            int r=groove_settings_track(track,i,controls->encoders[2+i]);
                            notice=r ? "TRACK SETTING FAILED" : "TRACK SETTING - NOTES RELEASED";
                            notice_until=now+1500U;
                        }
                    } else if (seq_page >= 5) {
                        static const uint8_t parameters[2][4] = {{0,1,2,4},{3,5,7,8}};
                        for (unsigned i = 0; i < 4; ++i) if (controls->encoders[2+i]) {
                            groove_settings_midi(track,parameters[seq_page-5][i],controls->encoders[2+i]);
                            notice = "MIDI SETTING - NOTES RELEASED"; notice_until = now + 1500U;
                        }
                    }
                }
                if (page == ARP_EDIT) {
                    arp_page = (unsigned)clamp((int)arp_page + controls->encoders[1], 0, 1);
                    for (unsigned i = 0; i < 4; ++i) if (controls->encoders[2 + i]) {
                        if (arp_page) { if (i < 2) groove_arp_edit(track, i + 4, controls->encoders[2 + i]); }
                        else if (groove_pad_count(track) && i >= 2) {
                            notice = "RANGE / GATE FOR MELODIC TRACKS"; notice_until = now + 2000U;
                        } else groove_arp_edit(track, i, controls->encoders[2 + i]);
                    }
                } else if (page == NAME) {
                    name_cursor = (unsigned)clamp((int)name_cursor + controls->encoders[0], 0, 9);
                    if (controls->encoders[2]) {
                        uint8_t name_patch[156];
                        if (!groove_fm_copy(track, name_patch, NULL))
                            groove_fm_name_edit(track, name_cursor,
                                edit_character((char)name_patch[145 + name_cursor], controls->encoders[2]));
                    }
                } else if (page == FM_QUICK) {
                    static const uint8_t parameters[] = {134, 135, 144};
                    for (unsigned i = 0; i < 3; ++i) groove_fm_edit(track, parameters[i], controls->encoders[2 + i]);
                    groove_control_edit(track, 0, controls->encoders[5], 0);
                } else if (page == EFFECTS) {
                    unsigned next = (unsigned)clamp((int)effects_page + controls->encoders[6], 0, 2);
                    if (next != effects_page) { effects_page = next; cache->shown_page = ~0U; }
                    if (effects_page == 2) {
                        groove_effects_edit(4, controls->encoders[2]);
                        groove_effects_edit(1, controls->encoders[3]);
                        groove_tempo_edit(controls->encoders[4]);
                        groove_effects_edit(2, controls->encoders[5]);
                    } else if (effects_page) {
                        for (unsigned i = 0; i < 4; ++i)
                            groove_effects_edit(i, controls->encoders[2 + i]);
                    } else {
                        for (unsigned i = 0; i < 2; ++i)
                            groove_sends_edit(track, i, controls->encoders[2 + i]);
                        groove_control_edit(track, 0, controls->encoders[4], 0);
                        groove_effects_edit(3, controls->encoders[5]);
                    }
                } else if (page == FM_LFO && groove_source_type(track) != GROOVE_DX7) {
                    for (unsigned i = 0; i < 4; ++i)
                        groove_lfo_edit(track, i, i < 2 ? fm_encoder_delta(2 + i, controls->encoders[2 + i]) : controls->encoders[2 + i]);
                } else if (page == TONE_EDIT || (page == FM_ENV && groove_source_type(track) != GROOVE_DX7)) {
                    if (page == TONE_EDIT && groove_source_type(track) == GROOVE_303)
                        for (unsigned i = 8; i < 10; ++i)
                            if ((key_down & ~blocked_keys) & (1U << edit_keys[i]))
                                groove_mono_set(track, i == 8);
                    if (groove_pad_count(track) != 0) {
                        drum_parts[track] = (uint8_t)clamp(
                            (int)drum_parts[track] + controls->encoders[6], 0,
                            groove_source_type(track) == GROOVE_808 ? GROOVE_DRUMS - (page == FM_ENV)
                                                                    : groove_pad_count(track) - 1);
                        for (unsigned key = 0; key < 27; ++key)
                            if ((key_down & ~blocked_keys) & (1U << key)) {
                                int pad =
                                    groove_pad_index(track, groove_key_note(track, key, octave));
                                if (pad >= 0)
                                    drum_parts[track] = (uint8_t)pad;
                            }
                        if (drum_parts[track] < groove_pad_count(track)) {
                            drum = drum_parts[track];
                            selected_note = groove_pad_note(track, drum);
                        }
                    }
                    unsigned slot = tone_slot(), count = groove_tone_count(track, tone_part());
                    int direction = page == TONE_EDIT && advanced_edit ? (controls->encoders[0] > 0) - (controls->encoders[0] < 0) : 0;
                    if (!advanced_edit) tone_pages[track][slot] = 0;
                    tone_pages[track][slot] = (uint8_t)clamp(
                        (int)tone_pages[track][slot] + direction, 0, (int)((count - 1) / 4));
                    for (unsigned col = 0; col < 4; ++col)
                        if (controls->encoders[2 + col]) {
                            unsigned parameter = tone_parameter(col);
                            const fm1_param_t *p =
                                groove_tone_parameter(track, tone_part(), parameter);
                            if (p)
                                groove_tone_edit(
                                    track, tone_part(), parameter,
                                    p->names ? controls->encoders[2 + col]
                                             : fm_encoder_delta(2 + col, controls->encoders[2 + col]));
                        }
                } else if (page >= FM_EDIT && page <= FM_LFO) {
                    if (page == FM_EDIT) {
                        for (unsigned i = 0; i < 10; ++i) {
                            uint32_t bit = 1U << edit_keys[i];
                            if ((key_down & ~blocked_keys) & bit) {
                                if (i < 8)
                                    operator_selected[track] = (uint8_t)i;
                                else
                                    groove_mono_set(track, i == 8);
                                if (i < 6) {
                                    operator_time[i] = now;
                                    operator_held |= 1U << i;
                                    operator_long &= ~(1U << i);
                                }
                            }
                            if (i < 6) {
                                if (!(controls->keys & bit) || (blocked_keys & bit))
                                    operator_held &= ~(1U << i);
                                if ((operator_held & ~operator_long & (1U << i)) &&
                                    now - operator_time[i] >= 500U) {
                                    groove_operator_toggle(track, i);
                                    operator_long |= 1U << i;
                                }
                            }
                        }
                        op = operator_selected[track];
                        unsigned limit = op < 6 ? 5 : op == 6 ? 1 : 0;
                        int direction = (controls->encoders[0] > 0) - (controls->encoders[0] < 0);
                        operator_page[track][op] = (uint8_t)clamp(
                            (int)operator_page[track][op] + direction, 0, (int)limit);
                        fm_group = op < 6    ? operator_page[track][op]
                                   : op == 6 ? 6 + operator_page[track][op]
                                             : 8;
                    } else if (page == FM_LFO) {
                        lfo_page[track] =
                            (uint8_t)clamp((int)lfo_page[track] + controls->encoders[0], 0, 1);
                        fm_group = 9 + lfo_page[track];
                    }
                    for (unsigned col = 0; col < 4; ++col)
                        if (controls->encoders[2 + col]) {
                            if (page == FM_ENV)
                                groove_adsr_edit(track, col,
                                                 fm_encoder_delta(2 + col, controls->encoders[2 + col]));
                            else
                                groove_fm_edit(track, fm_parameter(col),
                                               fm_encoder_delta(2 + col, controls->encoders[2 + col]));
                        }
                } else if (page != STEPS || !seq_page) {
                    if (page == OVERVIEW) {
                        if (controls->encoders[4]) {
                            struct groove_view view = {0};
                            groove_get_view(track, cursor, &view);
                            move_step(&view, controls->encoders[4], 0);
                            if (writing) groove_edit_seek(track, cursor);
                        }
                    } else if (groove_pad_count(track) != 0) {
                        drum = (unsigned)clamp((int)drum + controls->encoders[4], 0,
                                               (int)groove_pad_count(track) - 1);
                        selected_note = groove_pad_note(track, drum);
                    } else if (page == STEPS) {
                        struct groove_view selected = {0};
                        groove_get_view(track, cursor, &selected);
                        if (controls->encoders[4] && step_follow && selected.playing) {
                            cursor = selected.play_step;
                            groove_get_view(track, cursor, &selected);
                        }
                        /* STEP selects the existing cell; NOTE edits its pitch
                         * without replacing velocity, chord, gate or locks.
                         * On an empty cell it sets the next inserted note. */
                        if (selected.step.velocity) selected_note = selected.step.note;
                        if (controls->encoders[4]) {
                            step_follow = 0;
                            selected_note = (unsigned)clamp((int)selected_note + controls->encoders[4], 0, 127);
                            if (selected.step.velocity) {
                                groove_sequence_edit(track, cursor, selected_note, selected.step.velocity);
                                groove_get_view(track, cursor, &selected);
                                selected_note = selected.step.note; /* Respect chord pitch limits. */
                            }
                        }
                    }
                    if (controls->encoders[2])
                        groove_control_edit(track, 0, controls->encoders[2], 0);
                    if (controls->encoders[5]) {
                        groove_tempo_edit(controls->encoders[5]);
                        if (groove_clock_mode() == GROOVE_CLOCK_MIDI) {
                            notice = "EXTERNAL CLOCK - USE INT FOR BPM";
                            notice_until = now + 2000U;
                        }
                    }
                }
                if (page == FM_ENV && groove_source_type(track) == GROOVE_DX7 && controls->encoders[6])
                    groove_adsr_enable(track, controls->encoders[6] > 0);
                if (controls->encoders[6] && page != ARP_EDIT && page != STEPS && page != FM_ENV && page != FM_LFO && page != EFFECTS && page != NAME && !(page == TONE_EDIT && groove_pad_count(track) != 0))
                    groove_control_edit(track, controls->encoders[6], 0, 0);
                if (controls->encoders[1] && page != STEPS && page != ARP_EDIT) {
                    if (groove_source_type(track) == GROOVE_DX7)
                        groove_fm_edit(track, 134, fm_encoder_delta(1, controls->encoders[1]));
                    else
                        groove_control_edit(track, 0, 0, controls->encoders[1]);
                }
            }
        }
    }
controls_done:
    gk_steps_redirect();
    {
        /* The full-screen preset lists (and their save view): the whole screen again on the way in and out. */
        static unsigned gk_full_seen;
        unsigned full = page != GK_PERF ? 0U : gk_track_page >= 2 ? 1U + gk_usave : gk_fx_page || gk_sends_page || gk_mod_page || gk_osc_page ? 3U : 0U;
        if (full != gk_full_seen) { gk_full_seen = full; cache->shown_page = ~0U; }
    }
    if (page != old_page) {
        glo_down = glo_used = action_confirm = ble_forget = project_reload = 0;
        if (!(pressed & BUTTON(EDIT))) edit_down = 0;
        if (page != STEPS) seq_down = 0;
    }
    if (page != OVERVIEW) rec_down = 0;
    if (page != old_page && page != ARP_EDIT) arp_down = arp_long = 0;
    /* Manual selection must not be overwritten by the recording cursor on
     * the next poll. Entering sequence editing finishes the recording take. */
    if (page == ACTIONS || page == STEP_EDIT || (page == STEPS && (seq_page == 1 || seq_page == 3))) writing = 0;
    groove_edit_record(writing, track, cursor);
    if ((pressed & BUTTON(PLAY)) && !play_handled) {
        struct groove_view view = {0};
        groove_get_view(track, cursor, &view);
        uint8_t command = view.playing ? 0xfc : (writing && groove_sequence_setting(2) && groove_sequence_rewound() ? 0xfa : 0xfb);
        if (!post(command, 0, 0, 1)) return 0;
    }
    unsigned mode = navigation_mode();
    if (page != FM_EDIT || glo_down)
        operator_held = operator_long = 0;
    if (mode != old_mode || page != old_page) {
        blocked_keys |= old_keys;
        if (!release_keys())
            return 0;
    }
    if (retry_reset) {
        blocked_keys |= controls->keys;
        if (!post(0xff, 0, 0, 1))
            return 0;
        retry_reset = 0;
        memset(key_note, 0xff, sizeof key_note); project_keys = 0;
    }
    uint32_t keys = controls->keys & ~blocked_keys;
    if (page == GK_PERF) keys = 0;
    /* EDIT's labelled black keys select OP1..6 / Pitch / Global / Mono / Poly;
     * they must never also generate keyboard MIDI, including on page changes. */
    if (page == FM_EDIT)
        for (unsigned i = 0; i < 10; ++i)
            keys &= ~(1U << edit_keys[i]);
    if (page == TONE_EDIT && groove_source_type(track) == GROOVE_303)
        keys &= ~((1U << edit_keys[8]) | (1U << edit_keys[9]));
    if (page == STEPS && !writing && !glo_down) {
        struct groove_view view = {0};
        groove_get_view(track, cursor, &view);
        unsigned first = step_first(&view);
        for (unsigned i = 0; i < 16; ++i)
            if ((key_down & keys) & (1U << white_keys[i])) {
                if (seq_page == 1 || seq_page == 3) { cursor = first + i; step_follow = 0; }
                else toggle_step(first + i);
            }
    }
    for (unsigned key = 0; key < 27; ++key) {
        unsigned note = groove_key_note(track, key, octave);
        if (key_note[key] != 0xff &&
            (mode || !(keys & (1U << key)) ||
             (key_note[key] != note && !(project_keys & (1U << key))) || key_track[key] != track)) {
            if (!post((uint8_t)(0x80 + groove_midi_input_channel(key_track[key])), key_note[key], 0, 3))
                return 0;
            key_note[key] = 0xff;
            project_keys &= ~(1U << key);
        }
        if (!mode && note < 128 && (keys & (1U << key)) && key_note[key] == 0xff) {
            if (!post((uint8_t)(0x90 + groove_midi_input_channel(track)), (uint8_t)note, 100, 3))
                return 0;
            key_note[key] = (uint8_t)note;
            key_track[key] = (uint8_t)track;
            selected_note = note;
            if (groove_pad_count(track) != 0)
                drum = (unsigned)groove_pad_index(track, note);

        }
    }
    if (page != TONE_EDIT && groove_pad_count(track)) drum_parts[track] = (uint8_t)drum;
    return 1;
}

void groove_screen_control(void)
{
    struct fm1_controls controls;
    fm1_controls_read(&controls);
    uint32_t now = fm1_millis(), key_down = controls.keys & ~previous_keys;
    if (!boot_active) { gk_steps_redirect(); gk_enter(); }
    gk_poll(now);
    unsigned master_changed = groove_master_update(controls.knob);
    if (master_changed && (!notice || notice == master_notice || (int32_t)(now - notice_until) >= 0)) {
        unsigned level = fm1_engine_output_level();
        if (level) {
            memcpy(master_notice, "MASTER ", 7);
            decimal(master_notice + 7, (int)((level * 100U + 63U) / 127U), 1);
            memcpy(master_notice + strlen(master_notice), " / 100", sizeof " / 100");
        }
        else memcpy(master_notice, "MASTER MUTED", sizeof "MASTER MUTED");
        notice = master_notice;
        notice_until = now + 1200U;
    }
    if (now - health_at >= 500U) {
        struct fm1_engine_stats health;
        fm1_engine_stats_read(&health);
        struct fm1_render_stats audio;
        groove_audio_stats(&audio);
        struct fm1_audio_stats dma;
        fm1_audio_stats_read(&dma);
        unsigned adapted = audio.adapted;
        if (health.underruns != health_underruns || dma.overruns != health_dma) {
            notice = "AUDIO OVERLOAD - REDUCE VOICES"; notice_until = now + 2500U;
        } else if (health.midi_dropped != health_dropped) {
            notice = "MIDI FULL - NOTES RESET"; notice_until = now + 2500U;
        } else if (groove_midi_dropped() != health_output) {
            notice = "MIDI OUT FULL - NOTES RESET"; notice_until = now + 2500U;
        } else if (adapted > health_adapted) {
            notice = "CPU GUARD - VOICES ADAPTED"; notice_until = now + 2500U;
        }
        health_output = groove_midi_dropped();
        health_adapted = adapted;
        health_dma = dma.overruns;
        health_at = now; health_underruns = health.underruns; health_dropped = health.midi_dropped;
    }
    unsigned input_changed = master_changed || controls.buttons != previous_buttons || controls.keys != previous_keys ||
                             encoder_active(controls.encoders);
    /* The logo never blocks control/audio or consumes the first gesture.
     * Ignore the initial MASTER ADC pickup when deciding whether to skip. */
    if (boot_active && (now - boot_started >= 1200U || controls.buttons || controls.keys ||
        encoder_active(controls.encoders) || (master_changed && now - boot_started >= 150U))) {
        boot_active = 0;
        input_changed = 1;
    }
    struct fm1_ble_status ble = {0};
    fm1_ble_get_status(&ble);
    unsigned stage = ble.state | (ble.pending << 8);
    if (stage != ble_stage) { ble_stage = stage; ble_stage_since = now; }
    ble_seconds = (now - ble_stage_since) / 1000U;
    if (ble_seconds > 999) ble_seconds = 999;
    unsigned linked = ble.state == FM1_BLE_CONNECTED || ble.state == FM1_BLE_READY ||
                      ble.state == FM1_BLE_DISCOVERING;
    if (ble_was_linked && !linked)
        retry_reset = 1;
    ble_was_linked = linked;
    writing = groove_edit_recording();
    if (writing) cursor = groove_edit_cursor();
    unsigned error = groove_edit_error();
    if (error && !notice) { notice = error == 1 ? "RECORD STOPPED - MIDI QUEUE FULL" : "CHORD LIMIT - LAST NOTES KEPT"; notice_until = now + 2000U; }
    struct groove_view transport = {0};
    groove_get_view(track, cursor, &transport);
    cursor %= transport.sequence_length;
    if (transport.playing && !transport_seen && !(page == STEPS && seq_page) && page != STEP_EDIT && page != ACTIONS) step_follow = 1;
    if (!transport.playing && transport_seen && step_follow && !writing)
        cursor = transport.play_step;
    transport_seen = transport.playing;
    unsigned old_page = page;
    unsigned boundary =
        controls.buttons != previous_buttons || controls.encoders[0] || controls.encoders[6];
    if (page == FM_EDIT && !glo_down) {
        for (unsigned i = 0; i < 10; ++i)
            boundary |= (key_down & (1U << edit_keys[i])) != 0;
    } else if (page == TONE_EDIT && groove_source_type(track) == GROOVE_303 && !glo_down) {
        boundary |= (key_down & ((1U << edit_keys[8]) | (1U << edit_keys[9]))) != 0;
    } else if (page == OVERVIEW || page == STEPS || glo_down ||
               ((page == TONE_EDIT || page == FM_ENV) && groove_pad_count(track) != 0))
        boundary |= key_down != 0;
    if (boundary) {
        if ((glo_down && !(controls.buttons & BUTTON(GLO))) ||
            (rec_down && !(controls.buttons & BUTTON(REC)))) {
            /* The encoder count includes motion before this release. Route
             * that motion through the held layer before closing it. */
            struct fm1_controls prior = controls;
            prior.keys = previous_keys;
            prior.buttons = previous_buttons;
            for (unsigned i = 0; i < 7; ++i) {
                controls.encoders[i] = 0;
            }
            if (encoder_active(prior.encoders) && !apply_controls(&prior, now, &ble))
                return;
        }
    }
    read_encoders(&controls, now, boundary);
    if (!apply_controls(&controls, now, &ble))
        return;
    /* Input changes do not wait for the animation timer. LCD work is bounded
     * separately and continues on later polls, even between animation frames. */
    if (now - frame_ms >= 33U || page != old_page || input_changed || saved_cache.shown_page == ~0U) {
        frame_ms = now;
        draw(&ble);
    }
    paint_flush();
}

void groove_screen_mmc(unsigned command)
{
    unsigned transport = command == 1 || command == 9 ? 0xfc :
                         command == 2 || command == 3 || command == 6 ? 0xfb : 0;
    if (!transport && command != 7) return;
    writing = command == 6;
    rec_down = 0;
    groove_edit_record(writing, track, cursor);
    if (transport) (void)post((uint8_t)transport, 0, 0, 1);
}
#ifdef FM1_HOST_TEST
int groove_screen_preset(unsigned slot)
{
    if (slot >= GROOVE_PROJECT_SLOTS) return GROOVE_PROJECT_INVALID;
    struct groove_view view = {0}; groove_get_view(track, cursor, &view);
    preset_slot = slot; preset_bank = 1; preset_refresh();
    return preset_load(view.playing, fm1_millis());
}
unsigned groove_screen_preset_position(void)
{
    unsigned current = preset_loaded && preset_project_revision == groove_project_revision();
    return preset_current_slot | (preset_current_bank << 8) | (current << 9);
}
/* Web shortcuts enter the same editor and use the same parameter handlers. */
int groove_screen_open(unsigned target)
{
    if (target > ARP_EDIT || target == PROJECT) return -1;
    boot_active = 0;
    unsigned quick = target == FM_QUICK;
    if (quick && groove_source_type(track) != GROOVE_DX7) target = TONE_EDIT;
    if ((target == FM_EDIT || target == NAME) &&
        groove_source_type(track) != GROOVE_DX7) {
        if (target == FM_EDIT) target = TONE_EDIT;
        else return -1;
    }
    if (!release_keys()) return -1;
    blocked_keys |= previous_keys;
    glo_down = glo_used = edit_down = seq_down = arp_down = arp_long = rec_down = 0;
    if (parameter_page(target)) {
        if (!parameter_page(page)) subpage_return = page;
    } else advanced_edit = !quick && (target == FM_EDIT || target == TONE_EDIT);
    page = target;
    if (target == STEP_EDIT || target == RHYTHM) { page = STEPS; seq_page = target == STEP_EDIT ? 1 : 2; step_follow = 0; }
    else if (page == STEPS) seq_page = 0;
    if (page == ARP_EDIT) arp_page = 0;
    if (page == ACTIONS || (page == STEPS && seq_page == 1)) {
        writing = 0;
        groove_edit_record(0, track, cursor);
    }
    if (quick && page == TONE_EDIT) tone_pages[track][tone_slot()] = 0;
    if (page == FM_ENV && groove_pad_count(track)) drum_parts[track] = (uint8_t)drum;
    action_confirm = name_cursor = 0;
    if (page == OVERVIEW || page == STEPS) music_page = page;
    if (page == SOURCE) { source_preview = groove_source_type(track); source_result = 0; }
    if (page == PRESET_BROWSER) { project_result = 0; preset_refresh(); }
    if (page == BLE) { ble_view = ble_forget = ble_action = 0; ble_result = 0; }
    cache->shown_page = ~0U;
    gk_steps_redirect();
    return 0;
}
/* Browser hit targets use the same cursor, record and step-edit handlers. */
/* Browser-only targets describe the real display, not an independent copy of
 * the synthesizer. Stale messages are rejected after a control-context change. */
struct web_target { int32_t x, y, w, h, action, index, owner, raw; char label[16], value[16]; };
static struct web_target web_targets[32];
static unsigned web_target_count;
unsigned groove_screen_web_context(void)
{
    unsigned context[] = {page, track, groove_source_type(track), op, fm_group,
        tone_part(), tone_pages[track][tone_slot()], effects_page,
        ble_view, advanced_edit, glo_down && glo_used,
        (page == STEP_EDIT || (page == STEPS && seq_page)) ? cursor : 0, seq_page, arp_page};
    return signature(2166136261U, context, sizeof context);
}
unsigned groove_screen_web_mask(void)
{
    unsigned mask = 0;
    if (glo_down && glo_used) return 0;
    if (page == OVERVIEW || page == STEPS || page == MIX || page == FM_EDIT ||
        page == FM_ENV || page == FM_LFO || page == TONE_EDIT || page == EFFECTS ||
        page == STEP_EDIT || page == RHYTHM || page == FM_QUICK || page == ARP_EDIT) {
        for (unsigned i = 0; i < 4; ++i)
            if (web_knobs[i][0][0] && strcmp(web_knobs[i][0], "-") &&
                web_knobs[i][1][0] && strcmp(web_knobs[i][1], "--")) mask |= 1U << i;
    }
    if ((page == OVERVIEW || (page == STEPS && !seq_page)) && groove_clock_mode()) mask &= ~8U;
    if (page == STEPS && seq_page == 4 && groove_clock_mode()) mask &= ~2U;
    if (page == EFFECTS && effects_page == 2 && groove_clock_mode()) mask &= ~4U;
    if (page == RHYTHM) mask &= 7U; /* Fixed 1/16 quantization is a readout. */
    return mask;
}
static void web_target(unsigned x, unsigned y, unsigned w, unsigned h, unsigned action,
                       unsigned index, unsigned owner, const char *label, int value, const char *display)
{
    if (web_target_count >= 32) return;
    struct web_target *t = &web_targets[web_target_count++];
    memset(t, 0, sizeof *t);
    t->x = x; t->y = y; t->w = w; t->h = h; t->action = action;
    t->index = index; t->owner = owner; t->raw = value;
    unsigned n = (unsigned)strlen(label); if (n > 15) n = 15;
    memcpy(t->label, label, n);
    if (display) { n = (unsigned)strlen(display); if (n > 15) n = 15; memcpy(t->value, display, n); }
    else decimal(t->value, value, 1);
}
static void web_alias(unsigned x, unsigned y, unsigned w, unsigned h, unsigned col)
{
    if (groove_screen_web_mask() & (1U << col))
        web_target(x, y, w, h, 0, col, track, web_knobs[col][0], 0, web_knobs[col][1]);
}
const void *groove_screen_web_targets(void)
{
    /* Browser navigation can change page before the next 33 ms paint tick.
     * Refresh the shared draw metadata before exposing its edit targets. */
    struct fm1_ble_status status = {0}; fm1_ble_get_status(&status); draw(&status);
    web_target_count = 0;
    if (glo_down && glo_used) return web_targets;
    struct groove_view v; groove_get_view(track, cursor, &v);
    unsigned type = groove_source_type(track);
    if (page != BLE && page != PROJECT && page != PRESET_BROWSER && !v.clock_mode)
        web_target(6, 4, 65, 23, 1, 0, track, "BPM", v.tempo, NULL);
    if (page == OVERVIEW) {
        unsigned list[8], count = tracks_on(list);
        for (unsigned r = 0; r < count; ++r) {
            unsigned t = list[r];
            struct groove_view row; groove_get_view(t, cursor, &row);
            char label[16] = "T1 LEVEL"; label[1] += t;
            web_target(210, 48 + r * 18, 27, 16, 2, 0, t, label, row.volume, NULL);
        }
    } else if (page == STEPS) {
        web_target(172, 31, 60, 17, 8, 0, track, "LOOP LENGTH", v.next_length, NULL);
        web_target(6, 181, 222, 12, 6, 1, track, "SEQ PAGE", seq_page + 1, seq_pages[seq_page]);
    } else if (page == ARP_EDIT) {
        web_target(6, 176, 222, 16, 6, 1, track, "ARP PAGE", arp_page + 1, arp_page ? "SWING / HOLD" : "NOTES");
    } else if (page == FM_EDIT || ((page == FM_ENV || page == FM_LFO) && type == GROOVE_DX7)) {
        uint8_t patch[156]; struct groove_fm_controls controls;
        groove_fm_copy(track, patch, &controls);
        web_target(6, 178, 47, 15, 3, 134, track, "ALGORITHM", patch[134] + 1, NULL);
        web_target(58, 178, 37, 15, 3, 135, track, "FEEDBACK", patch[135], NULL);
        web_target(101, 178, 56, 15, 4, 0, track, "VOICE MODE", controls.mono, controls.mono ? "MONO" : "POLY");
        if (page == FM_EDIT && op < 7)
            web_target(198, 31, 34, 17, 6, 0, track, "PARAMETER PAGE", operator_page[track][op] + 1, NULL);
        if (page == FM_ENV)
            web_target(6, 76, 65, 17, 5, 0, track, "ADSR", controls.enabled, controls.enabled ? "ON" : "OFF");
        if (page == FM_LFO) {
            static const char *const waves[] = {"TRI", "SAW DOWN", "SAW UP", "SQUARE", "SINE", "S/HOLD"};
            web_target(6, 106, 180, 22, 3, 142, track, "LFO WAVE", patch[142], waves[patch[142] % 6]);
            web_target(6, 142, 112, 17, 3, 141, track, "KEY SYNC", patch[141], patch[141] ? "ON" : "OFF");
            web_target(122, 142, 67, 17, 3, 143, track, "PM SENS", patch[143], NULL);
        }
    } else if (page == TONE_EDIT || (page == FM_ENV && type != GROOVE_DX7)) {
        if (!groove_pad_count(track))
            for (unsigned col = 0; col < 4; ++col) web_alias(6, 74 + col * 24, 228, 19, col);
        if (page == TONE_EDIT && advanced_edit && groove_tone_count(track, tone_part()) > 4)
            web_target(188, 33, 40, 17, 6, 0, track, "PARAMETER PAGE", tone_pages[track][tone_slot()] + 1, NULL);
    } else if (page == EFFECTS) {
        for (unsigned col = 0; col < 4; ++col) web_alias(6, 86 + col * 22, 204, 20, col);
        web_target(6, 59, 228, 18, 6, 6, track, "FX PAGE", effects_page, effects_page == 2 ? "DELAY" : effects_page ? "SHARED" : "TRACK");
    } else if (page == MIX) {
        unsigned list[8], count = tracks_on(list);
        for (unsigned i = 0; i < 16; ++i) {
            if ((i & 7U) >= count) continue;
            unsigned t = list[i & 7U];
            struct groove_view row; groove_get_view(t, cursor, &row);
            unsigned on = i < 8 ? row.muted : row.solo;
            char label[16] = "T1 MUTE"; label[1] += t;
            if (i >= 8) memcpy(label + 3, "SOLO", 4);
            web_target(8 + i % 4 * 57, 72 + i / 4 * 29, 53, 25, 7, i >= 8, t, label, on, on ? "ON" : "OFF");
        }
    }
    return web_targets;
}
unsigned groove_screen_web_target_count(void) { return web_target_count; }
int groove_screen_web_adjust(unsigned context, unsigned action, unsigned index, unsigned owner, int delta)
{
    if (context != groove_screen_web_context()) return 0;
    if (!delta || delta < -127 || delta > 127) return -1;
    unsigned valid = action == 0 && owner == track && index < 4 &&
        (groove_screen_web_mask() & (1U << index));
    groove_screen_web_targets();
    for (unsigned i = 0; i < web_target_count; ++i) {
        struct web_target *t = &web_targets[i];
        if (t->action == (int)action && t->index == (int)index && t->owner == (int)owner) valid = 1;
    }
    if (!valid) return -1;
    if (!action) return (int)index + 3; /* Encoder index + 1. */
    if (action == 6) return (int)index + 1;
    if (action == 1) groove_tempo_edit(delta);
    else if (action == 2) groove_control_edit(owner, 0, delta, 0);
    else if (action == 3) groove_fm_edit(owner, index, delta);
    else if (action == 4) groove_mono_set(owner, delta > 0);
    else if (action == 5) groove_adsr_enable(owner, delta > 0);
    else if (action == 7) {
        struct groove_view v; groove_get_view(owner, cursor, &v);
        if ((index ? v.solo : v.muted) != (unsigned)(delta > 0)) groove_mix_toggle(owner, index);
    }
    else if (action == 8) sequence_length_adjust(delta);
    return 0;
}
const char *groove_screen_web_knobs(void) { return &web_knobs[0][0][0]; }
unsigned groove_screen_web_first(void)
{
    struct groove_view v; groove_get_view(track, cursor, &v); return step_first(&v);
}
int groove_screen_web_step(unsigned step, unsigned toggle)
{
    struct groove_view v; groove_get_view(track, cursor, &v);
    if ((page != OVERVIEW && page != STEPS) || step >= v.sequence_length || toggle > 1) return -1;
    if (!release_keys()) return -1;
    blocked_keys |= previous_keys;
    writing = 0; step_follow = 0; cursor = step;
    if (page == OVERVIEW) seq_page = 0;
    page = music_page = STEPS;
    groove_edit_record(0, track, cursor);
    if (toggle && seq_page != 1 && seq_page != 3) toggle_step(cursor);
    cache->shown_page = ~0U;
    return 0;
}
/* Read-only panel state for the browser simulator. */
void groove_screen_snapshot(uint8_t state[8])
{
    state[0] = (uint8_t)track;
    state[1] = (uint8_t)page;
    state[2] = (uint8_t)cursor;
    state[3] = (uint8_t)drum;
    state[4] = (uint8_t)writing;
    state[5] = (uint8_t)op;
    state[6] = (uint8_t)fm_group;
    state[7] = (uint8_t)(octave + 24);
}
#endif

/* FM1 algorithm layout drawn with bounded RGB565 primitives. */
static const uint8_t algorithms[32][12] = {
    {0x20, 0x00, 0x21, 0x00, 0x30, 0x00, 0x31, 0x00, 0x32, 0x00, 0x33, 0x01}, /* 1 */
    {0x20, 0x00, 0x21, 0x01, 0x30, 0x00, 0x31, 0x00, 0x32, 0x00, 0x33, 0x00}, /* 2 */
    {0x20, 0x00, 0x21, 0x00, 0x22, 0x00, 0x30, 0x00, 0x31, 0x00, 0x32, 0x01}, /* 3 */
    {0x20, 0x00, 0x21, 0x00, 0x22, 0x00, 0x30, 0x00, 0x31, 0x00, 0x32, 0x03}, /* 4 */
    {0x10, 0x00, 0x11, 0x00, 0x20, 0x00, 0x21, 0x00, 0x30, 0x00, 0x31, 0x01}, /* 5 */
    {0x10, 0x00, 0x11, 0x00, 0x20, 0x00, 0x21, 0x00, 0x30, 0x00, 0x31, 0x02}, /* 6 */
    {0x20, 0x00, 0x21, 0x00, 0x30, 0x00, 0x31, 0x00, 0x41, 0x10, 0x42, 0x01}, /* 7 */
    {0x20, 0x00, 0x21, 0x00, 0x30, 0x00, 0x31, 0x01, 0x41, 0x10, 0x42, 0x00}, /* 8 */
    {0x20, 0x00, 0x21, 0x01, 0x30, 0x00, 0x31, 0x00, 0x41, 0x10, 0x42, 0x00}, /* 9 */
    {0x20, 0x00, 0x21, 0x00, 0x22, 0x01, 0x30, 0x00, 0x31, 0x00, 0x41, 0x10}, /* 10 */
    {0x20, 0x00, 0x21, 0x00, 0x22, 0x00, 0x30, 0x00, 0x31, 0x00, 0x41, 0x11}, /* 11 */
    {0x10, 0x00, 0x11, 0x01, 0x30, 0x00, 0x21, 0x20, 0x31, 0x00, 0x41, 0x10}, /* 12 */
    {0x10, 0x00, 0x11, 0x00, 0x30, 0x00, 0x21, 0x20, 0x31, 0x00, 0x41, 0x11}, /* 13 */
    {0x20, 0x00, 0x21, 0x00, 0x30, 0x00, 0x31, 0x00, 0x32, 0x00, 0x42, 0x11}, /* 14 */
    {0x20, 0x00, 0x21, 0x01, 0x30, 0x00, 0x31, 0x00, 0x32, 0x00, 0x42, 0x10}, /* 15 */
    {0x20, 0x00, 0x11, 0x20, 0x21, 0x00, 0x22, 0x00, 0x31, 0x10, 0x32, 0x01}, /* 16 */
    {0x20, 0x00, 0x11, 0x21, 0x21, 0x00, 0x22, 0x00, 0x31, 0x10, 0x32, 0x00}, /* 17 */
    {0x20, 0x00, 0x11, 0x20, 0x21, 0x01, 0x31, 0x10, 0x32, 0x00, 0x33, 0x00}, /* 18 */
    {0x10, 0x00, 0x11, 0x00, 0x12, 0x00, 0x20, 0x00, 0x30, 0x00, 0x21, 0x31}, /* 19 */
    {0x10, 0x00, 0x20, 0x00, 0x11, 0x31, 0x30, 0x00, 0x31, 0x00, 0x41, 0x10}, /* 20 */
    {0x10, 0x00, 0x20, 0x00, 0x11, 0x31, 0x30, 0x00, 0x40, 0x00, 0x31, 0x30}, /* 21 */
    {0x10, 0x00, 0x11, 0x00, 0x20, 0x00, 0x30, 0x00, 0x40, 0x00, 0x21, 0x41}, /* 22 */
    {0x10, 0x00, 0x20, 0x00, 0x21, 0x00, 0x30, 0x00, 0x40, 0x00, 0x31, 0x31}, /* 23 */
    {0x10, 0x00, 0x20, 0x00, 0x30, 0x00, 0x40, 0x00, 0x50, 0x00, 0x31, 0x41}, /* 24 */
    {0x10, 0x00, 0x20, 0x00, 0x30, 0x00, 0x40, 0x00, 0x50, 0x00, 0x41, 0x31}, /* 25 */
    {0x10, 0x00, 0x20, 0x00, 0x21, 0x00, 0x30, 0x00, 0x31, 0x00, 0x41, 0x11}, /* 26 */
    {0x10, 0x00, 0x20, 0x00, 0x21, 0x01, 0x30, 0x00, 0x31, 0x00, 0x41, 0x10}, /* 27 */
    {0x20, 0x00, 0x21, 0x00, 0x30, 0x00, 0x31, 0x00, 0x32, 0x01, 0x40, 0x10}, /* 28 */
    {0x10, 0x00, 0x20, 0x00, 0x30, 0x00, 0x31, 0x00, 0x40, 0x00, 0x41, 0x01}, /* 29 */
    {0x10, 0x00, 0x20, 0x00, 0x30, 0x00, 0x31, 0x00, 0x32, 0x01, 0x40, 0x00}, /* 30 */
    {0x10, 0x00, 0x20, 0x00, 0x30, 0x00, 0x40, 0x00, 0x50, 0x00, 0x51, 0x01}, /* 31 */
    {0x00, 0x00, 0x10, 0x00, 0x20, 0x00, 0x30, 0x00, 0x40, 0x00, 0x50, 0x01}, /* 32 */
};
static void algorithm_draw(unsigned algorithm, unsigned muted)
{
    const uint8_t *layout = algorithms[algorithm & 31U];
    unsigned left = 239, right = 0;
    /* Draw wires first so every destination terminates behind an operator. */
    for (unsigned i = 0; i < 6; ++i) {
        unsigned column = layout[i * 2] >> 4, row = layout[i * 2] & 15;
        int x = 19 + (int)column * 36, y = 151 - (int)row * 15;
        unsigned branch = layout[i * 2 + 1] >> 4, feedback = layout[i * 2 + 1] & 15;
        int bottom = row ? y + 15 : 169;
        if (!row) {
            if ((unsigned)x < left)
                left = (unsigned)x;
            if ((unsigned)x > right)
                right = (unsigned)x;
        }
        if (branch == 0)
            line(x, y + 12, x, bottom, DIM);
        else {
            line(x, y + 12, x, y + 15, DIM);
            int first = branch == 1 ? x - 36 : branch == 2 ? x + 36 : x;
            int last = branch == 4 ? x + 72 : branch >= 2 ? x + 36 : first;
            line(first < x ? first : x, y + 15, last > x ? last : x, y + 15, DIM);
            for (int dest = first; dest <= last; dest += 36)
                line(dest, y + 15, dest, bottom, DIM);
        }
        if (feedback) {
            int end_y = y + (int)(feedback - 1) * 15 + 12;
            line(x, end_y, x + 17, end_y, AMBER);
            line(x + 17, end_y, x + 17, y - 4, AMBER);
            line(x + 17, y - 4, x, y - 4, AMBER);
            line(x, y - 4, x, y, AMBER);
        }
    }
    line((int)left, 169, (int)right, 169, DIM);
    text(104, 172, "OUT", 1, DIM, BACK);
    for (unsigned i = 0; i < 6; ++i) {
        unsigned x = 8 + (layout[i * 2] >> 4) * 36, y = 151 - (layout[i * 2] & 15) * 15;
        uint16_t bg = muted & (1U << i) ? PANEL : i == op ? colors[track] : DIM;
        paint_fill(x, y, 22, 12, bg);
        number(x + 8, y + 3, i + 1, 1, 1, muted & (1U << i) ? DIM : BACK, bg);
    }
}

/* SPDX-License-Identifier: GPL-3.0-only WITH GPL-3.0-linking-exception */
#include "instrument.h"
#include "gk_guard.h"
#include "version.h"
#include "fm1_engine_control.h"
#include "gk.h"
#include "gke.h"
#include "board/gk_sd.h"
#include "bass_sd.h"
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
/* Groove Keystone shows its own page (GK_PERF) after the logo (STARTUP); the other ids remain only as the
 * browser's shortcut targets, which gk_steps_redirect maps to GK pages. All drawing runs on app_control. */
enum { OVERVIEW, STEPS, FM_EDIT, FM_ENV, FM_LFO, TONE_EDIT, MIX, BLE, PROJECT, NAME, EFFECTS, SOURCE, ACTIONS, STEP_EDIT, RHYTHM, FM_QUICK, PRESET_BROWSER, ARP_EDIT, STARTUP, GK_PERF };
enum { OCT_DOWN, OCT_UP, FX, SCL, ENV, LFO, EDIT, GLO, HOME, SAVE, ARP, SEQ, PLAY, REC };
#define BUTTON(b) (1U << (b))
static const uint16_t colors[8] = {0x3c9f, 0x07bf, 0x4eae, 0x06d4, 0xac9f, 0xed18, 0xff06, 0xfba5};
static const uint8_t white_keys[16] = {0, 2, 4, 6, 7, 9, 11, 12, 14, 16, 18, 19, 21, 23, 24, 26};
static unsigned track, page;   /* the selected track (GK_BASS_TRACK: SEQ opens on the bass row); page: STARTUP or GK_PERF */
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
enum { GK_FX_SENDS = 0x10, GK_FX_BASS = 0x20, GK_FX_SEQ = 12, GK_FX_MAIN = 4 };   /* (no DELAY pages: GK dropped the delay;
                                                                                    no reverb or drive SENDS pages: the MIXER and
                                                                                    DRUM GROUP + BASS have them;
                                                                                    the chorus: none, its bass send is there too) */
static const uint8_t gk_fx_order[GK_FX_SEQ] = {
    GK_FX_REVERB, GK_FX_MORE | GK_FX_REVERB, GK_FX_CHORUS, GK_FX_DRIVE,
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
static const unsigned gk_sends_bank = 0;   /* the lanes the SENDS pages' parts 1-2 show: 1-4, 5-8 (8 lanes) */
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
static unsigned gk_env_part;   /* ENV on a drum lane: 0 its ADSR, 1 its PITCH and TONE: low shelf, bell, high shelf (GK_MOD_ENV2) */
/* The LFO button's pages in order: the bass's FILTER first, then its LFO (gk_mod_target[GK_MOD_LFO] counts them;
 * gk.c's targets are 0 the LFO, 1 the FILTER). */
static unsigned gk_mod_tg(unsigned pg) { return pg == GK_MOD_LFO ? 1U - (gk_mod_target[pg] & 1U) : gk_mod_target[pg]; }
static uint32_t gk_cell_ms[GK_LANES], gk_lane_key_ms[GK_LANES];   /* a lane's cells lit on the drum page, a lane played from the keys */
/* White keys 1-16 on the drums: the standard layout, mirrored for two hands, bottom row first (keys 1-4 kick, closed
 * hat, closed hat, kick; 5-8 snare, open hat x2, snare; 9-12 floor tom, high tom x2, floor tom; 13-16 crash, ride x2,
 * crash). */
static const uint8_t gk_key_lane[16] = {0, 2, 2, 0, 1, 3, 3, 1, 4, 5, 5, 4, 6, 7, 7, 6};
static unsigned gk_draw_seq;      /* draw() calls: a page drawn in consecutive frames knows it was already on screen */
static unsigned gk_inst = 1;   /* HOME 2nd-5th press (gk_track_page 1): 1 the bass keyboard, 0 the drums' 16 cells, 2 the MIXER,
                                * 3 DRUM GROUP + BASS */
static uint32_t gk_bus_ms[2];     /* DRUM GROUP + BASS: each fader's name lit as its track plays */
static unsigned gk_mix_sel;       /* the MIXER's drum lane (0-7) */
static unsigned gk_bus_sel;       /* DRUM GROUP + BASS: 0 the drums, 1 the bass */
static unsigned gk_on_mixer(void) { return gk_track_page == 1 && gk_inst == 2; }
static unsigned gk_song_page, gk_song_sel, gk_song_confirm;   /* confirm: 1 save, 2 load */
static unsigned gk_f_step;           /* SAVE / LOAD's step: 0 SAVE or LOAD, 1 what, 2 the list and name */
static unsigned gk_name_cur;       /* SONG page: the name letter K2 changes */
static uint32_t gk_name_ms;        /* the last name edit (the cursor shows for 5 s) */
/* The pads page: the GK page with no other page on it. Only there do the white keys
 * play the pads; on the other pages (not SEQ, where they are steps) the keys play
 * the instrument the page is about: the bass (all keys, chromatic from C2) or the
 * drums (white keys 1-16 the standard layout, gk_key_lane). */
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
    if (gk_track_page == 1) return gk_inst == 3 ? gk_bus_sel : gk_inst == 2 ? 0U : gk_inst;   /* DRUM GROUP + BASS: the selected track's */
    return 0;
}
/* The FM-1's 27 keys run F to G (F3-G5 on the panel): key 0 is an F, F2 at OCT 0. */
enum { GK_KEY_BASE = 29, GK_KEY_NONE = 255 };   /* the bass keyboard starts on F1 (OCT 0) */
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
static uint8_t retry_reset;   /* the panel's reset (0xff) is still owed */
static uint32_t previous_buttons, previous_keys, blocked_keys, frame_ms;
static unsigned ble_was_linked;
static unsigned arp_down, arp_long;
static uint32_t arp_ms;
struct draw_cache {
    unsigned shown_page;
    uint32_t header_cache, title_cache, middle_cache, hint_cache, hold_cache, seq_cache, needle_cache;
    uint32_t foot_cache[4], row_cache[8], middle_shape, cell_cache[8][16], tile_cache[16];
    unsigned meter_cache[8];
};
static struct draw_cache saved_cache, band_cache, *cache = &saved_cache;
static uint32_t led_cache;
static uint16_t button_led_cache;
static struct groove_view frame_view;   /* the selected track: its transport (PLAY) */
static uint32_t frame_time;

/* Share frequently used control helpers instead of repeating their bodies
 * in every editor. These run at panel rate, outside the audio/scan paths. */
static __attribute__((noinline)) int clamp(int value, int low, int high)
{
    return value < low ? low : value > high ? high : value;
}
static unsigned encoder_active(const int16_t values[7])
{
    for (unsigned i = 0; i < 7; ++i)
        if (values[i])
            return 1;
    return 0;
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
static void leds(const struct groove_view *v)
{
    uint32_t bits = 0;
    unsigned blink = (frame_time / 250U) & 1U;
    if (gk_seq_page) {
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
    } else if (gk_on_pads()) {
        uint32_t pads = gk_pad_leds(blink);
        for (unsigned i = 0; i < 16; ++i)
            if ((pads >> i) & 1U) bits |= 1U << white_keys[i];
    }
    uint32_t changed = bits ^ led_cache;
    for (unsigned key = 0; key < 27; ++key)
        if (changed & (1U << key))
            fm1_led_set(key + 14, (bits >> key) & 1U);
    led_cache = bits;
    const struct gk_pattern *gk_seq_p = gk_seq_page ? gk_seq_pattern(gk_seq_sel / GK_SLOTS, gk_seq_sel % GK_SLOTS) : NULL;
    unsigned gk_home_oct = gk_track_page && (gk_track_page != 1 || gk_inst == 1) && !gk_fx_page && !gk_song_page;
    bits = ((gk_song_page ? 1U : gk_seq_page ? gk_seq_keys > 0 : gk_home_oct && gk_bass_oct < 0) << OCT_DOWN)
        | ((gk_song_page ? gk_f_step < 2 : gk_seq_page ? gk_seq_keys + 1U < gk_seq_windows(gk_seq_p) : gk_home_oct && gk_bass_oct > 0) << OCT_UP)
        | ((gk_fx_page && gk_fx_page <= GK_FX_MAIN) << FX)
        | ((gk_song_page != 0) << SAVE)
        | ((gk_arp_state() & 1U) << ARP)
        | (((gk_seq_page && gk_seq_curmode) || gk_fx_page > GK_FX_MAIN) << SCL)
        | ((gk_seq_page != 0) << SEQ)
        | ((v->playing != 0) << PLAY) | ((gk_glo_page != 0) << GLO)
        | ((gk_osc_page && !gk_seq_page) << EDIT)
        | ((gk_mod_page == GK_MOD_ENV && !gk_seq_page) << ENV)
        | ((gk_mod_page == GK_MOD_LFO && !gk_seq_page) << LFO);
    changed = bits ^ button_led_cache;
    for (unsigned key = 0; key < 14; ++key)
        if (changed & (1U << key)) fm1_led_set(key, (bits >> key) & 1U);
    button_led_cache = (uint16_t)bits;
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
/* The standard kit's lanes: kick, snare, closed and open hat, floor and high tom, crash, ride. */
static const char *const gk_lane_names[GK_LANES] = {"KK", "SN", "CH", "OH", "FT", "HT", "CR", "RD"};
/* Each drum lane's colour on the SEQ grid: kick red, snare orange, closed hat yellow, open hat lime, floor tom blue,
 * high tom violet, crash magenta, ride lilac. */
static const uint16_t gk_lane_colors[GK_LANES] = {0xf8a2, 0xfd20, 0xffe0, 0x87e0, 0x3c9f, 0xa81f, 0xf81f, 0xc59f};
static uint16_t gk_half(uint16_t c) { return (uint16_t)((c >> 1) & 0x7befU); }
static const char *const gk_note_names[12] = {"C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"};
static void gk_note_name(char out[6], unsigned note)
{
    strcpy(out, gk_note_names[note % 12U]);
    size_t n = strlen(out); int oct = (int)(note / 12U) - 1;
    if (oct < 0) { out[n++] = '-'; oct = 1; }
    out[n] = (char)('0' + oct); out[n + 1] = 0;
}
/* SEQ page, y 82..239: one bar of the slot's grid. Drums: the 8 lanes as rows.
 * Bass: a piano roll, one octave around the chosen pitch. */
/* A GK page body (y 82 down) to draw again: not while painting the bands above it, and only when its
 * signature changed (then cleared). 0: leave it as it is. */
static int gk_body_changed(uint32_t sig)
{
    if (paint_rendering && paint_top + PAINT_ROWS + gk_dy <= 84) return 0;
    if (sig == cache->hint_cache) return 0;
    cache->hint_cache = sig;
    paint_fill(0, 82, 240, 158, BACK);
    return 1;
}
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
    if (!gk_body_changed(sig)) return;
    gk_seq_view(sc, sl, &gk_v);
    const struct gk_view *v = &gk_v;
    static const char *const grids[GK_GRIDS] = {"1/16", "1/16T", "1/8T", "ALLTRIPLETS"};
    char line[40] = "SEQ SC1 ";
    line[6] = (char)('1' + sc);
    strcat(line, gk_slot_name(sl));
    unsigned lane0 = 0;   /* the drum lanes shown: all 8 */
    text(4, 84, line, 1, TEXT, BACK);
    char right[24]; strcpy(right, grids[p->grid < GK_GRIDS ? p->grid : 0]);
    strcat(right, "  BAR 1/1"); size_t rn = strlen(right);
    right[rn - 3] = (char)('1' + bar); right[rn - 1] = (char)('0' + p->bars);
    text(236 - 6U * (unsigned)strlen(right), 84, right, 1, ACCENT, BACK);
    /* Grid geometry: columns for one bar. */
    unsigned bass = gk_seq_row >= GK_LANES, x0 = bass ? 26U : 20U, cw = (238U - x0) / spb;
    unsigned rows = bass ? 12U : 8U, rh = bass ? 9U : 14U, y0 = 96;
    unsigned low = bass ? (gk_seq_pitch / 12U) * 12U : 0;   /* bass window: one octave */
    for (unsigned r = 0; r < rows; ++r) {
        unsigned y = y0 + r * rh, value = bass ? low + 11U - r : lane0 + r, ln = lane0 + r;   /* bass: high notes on top */
        unsigned sel = bass ? value == gk_seq_pitch : value == gk_seq_row;
        char label[6];
        if (bass) gk_note_name(label, value); else strcpy(label, gk_lane_names[ln]);
        text(2, y + (rh - 7U) / 2U, label, 1, bass ? (sel ? AMBER : DIM) : sel ? gk_lane_colors[ln] : gk_half(gk_lane_colors[ln]), BACK);
        if (!bass && sel) paint_fill(15, y, 2, rh - 1U, AMBER);   /* the chosen lane */
        unsigned black = bass && (value % 12U == 1 || value % 12U == 3 || value % 12U == 6 || value % 12U == 8 || value % 12U == 10);
        for (unsigned c = 0; c < spb; ++c) {
            unsigned st = bar_first + c, x = x0 + c * cw;
            uint16_t ink = black ? 0x0861 : PANEL;
            unsigned accent = 0;
            if (sel) ink = 0x3186;
            if (!bass) {
                if ((v->drum[st] >> ln) & 1U) {
                    unsigned dv = v->dvel[st] ? v->dvel[st] : 100U;
                    ink = dv < 70U ? gk_half(gk_lane_colors[ln]) : gk_lane_colors[ln];   /* soft: dimmer */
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
            unsigned t = v->offs[k].tick, on = bass ? v->offs[k].note == value : (v->offs[k].drum >> ln) & 1U;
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
static void gk_sound_line(char *o, unsigned which)
{
    unsigned u = gk_user_on(which), factory = gk_sound_row(which);
    int p = gk_preset_on(which);
    if (p >= 0) { strcpy(o, "SD "); strncat(o, gk_card_name(GK_CARD_PRESETS + which, (unsigned)p), 15); return; }
    if (!u && factory == GK_NO_ROW) { o[0] = '-'; o[1] = '-'; o[2] = ' '; o[3] = 0; strncat(o, gk_sound_now(which), 15); return; }
    if (!u) { gk_preset_line(o, factory, gk_sound_name(which, factory)); return; }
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
/* HOME 2nd press: the bass keyboard; 3rd press: the drums' 16 cells (white keys 1-16, gk_key_lane). The
 * sound and its level / pan on top; the keys or cells light while they play (the keys, the song, MIDI, the arpeggiator). */
static __attribute__((noinline)) void gk_inst_draw(const struct gk_status *s)
{
    enum { KX = 8, KY = 92, WW = 14, WH = 132, CY = 90, CW = 56, CH = 32, CG = 2, CR = 35 };
    /* The bass page takes the whole screen: its name and level at the top, the scope, then a lower keyboard. */
    enum { SX = 8, SY = 52, SW = 224, SH = 72, SN = SW / 2, BKY = 130, BWH = 96, BW = 9, BH = 58 };
    unsigned bass = gk_inst, HY = bass ? 2U : 44U;
    if (bass && !paint_rendering) {   /* the bass page just came (other pages share these caches): all of it is drawn */
        static unsigned seen;
        if (seen + 1U != gk_draw_seq) cache->tile_cache[1] = cache->tile_cache[2] = cache->tile_cache[3] = ~0U;
        seen = gk_draw_seq;
    }
    if (!paint_rendering) {   /* the lanes the song played (a key's own hit is already lit) */
        unsigned h = gke_hits_take();
        for (unsigned l = 0; l < GK_LANES; ++l)
            if ((h >> l & 1U) && !(gk_lane_key_ms[l] && frame_time - gk_lane_key_ms[l] < 60U)) gk_cell_ms[l] = frame_time | 1U;
    }
    unsigned now_note = gke_bass_now();
    /* The sound, its level and pan (and the note playing, the keyboard's octave). */
    struct gk_track_row t; gk_track_row(bass, &t);
    unsigned muted = bass ? s->muted_bass : s->muted_drums;
    uint32_t sig = ((uint32_t)t.level | (uint32_t)(t.pan + 100) << 7 | (uint32_t)muted << 15 | (uint32_t)bass << 16 |
                    (uint32_t)(gk_bass_oct + 2) << 17) * 31U + (uint32_t)(uintptr_t)t.name;
    if (!(paint_rendering && (HY - 2 >= paint_top + PAINT_ROWS || HY + 46 <= paint_top)) && sig != cache->tile_cache[0]) {
        cache->tile_cache[0] = sig;
        paint_fill(0, HY - 2, 240, bass ? 50U : 48U, BACK);
        text(4, HY, bass ? "BASS" : "DRUMS", 1, AMBER, BACK);
        if (muted) text(206, HY, "MUTED", 1, AMBER, BACK);
        char name[20] = ""; strncat(name, t.name ? t.name : "--", 16);
        text(4, HY + 11, name, 2, TEXT, BACK);
        char line[40] = "LEVEL ", v[8];
        gk_int(v, t.level); strcat(line, v); strcat(line, "  PAN ");
        if (t.pan > -3 && t.pan < 3) strcat(line, "C");
        else { v[0] = t.pan < 0 ? 'L' : 'R'; gk_int(v + 1, t.pan < 0 ? -t.pan : t.pan); strcat(line, v); }
        if (bass) { char o[16]; gk_oct_text(o); strcat(line, "  "); strcat(line, o); }
        text(4, HY + 31, line, 1, DIM, BACK);
    }
    /* The note playing (bass), top right over the name: only its own corner is redrawn as notes change (the header
     * above draws the name under it first). */
    if (bass) {
        enum { NX = 176, NW = 62 };
        uint32_t nsig = 0x6e6f7400U | now_note;
        if (!paint_rendering) {
            if (nsig != cache->tile_cache[3]) { cache->tile_cache[3] = nsig; paint_mark(NX, HY + 10, NW, 16); }
        } else if (now_note < 255U && !(HY + 10 >= paint_top + PAINT_ROWS || HY + 26 <= paint_top)) {
            char nn[6]; gk_note_name(nn, now_note);
            paint_fill(NX, HY + 10, NW, 16, BACK);
            text(236 - 12U * (unsigned)strlen(nn), HY + 11, nn, 2, AMBER, BACK);
        }
    }
    if (bass) {
        /* The scope: the bass after its strip, 20 ms (2 px a sample at 44.1 kHz / 8), from a rising zero crossing so a
         * held note stands still; scaled to its peak (but not past 36 dB, so silence stays a flat line). Read once a
         * frame, before the bands are drawn: every band draws the same picture. */
        static uint8_t ys[SN], old[SN];
        static uint32_t ysig;
        if (!paint_rendering) {   /* every frame (draw() runs every 33 ms) */
            memcpy(old, ys, sizeof old);
            static int16_t w[GKE_SCOPE_N];
            gke_bass_scope(w);
            unsigned t0 = GKE_SCOPE_N - SN;
            for (unsigned t = GKE_SCOPE_N - SN; t > 1U; --t)
                if (w[t - 2U] < -64 && w[t - 1U] < 0 && w[t] >= 0) { t0 = t; break; }
            int peak = 512;
            for (unsigned i = 0; i < SN; ++i) { int v = w[t0 + i]; if (v < 0) v = -v; if (v > peak) peak = v; }
            const int half = SH / 2 - 3;
            ysig = 2166136261U;
            for (unsigned i = 0; i < SN; ++i) {
                int y = SH / 2 - w[t0 + i] * half / peak;
                ys[i] = (uint8_t)(y < 1 ? 1 : y > SH - 2 ? SH - 2 : y);
                ysig = (ysig ^ ys[i]) * 16777619U;
            }
        }
        if (!paint_rendering) {
            uint32_t prev = cache->tile_cache[2];
            if (ysig != prev) {
                cache->tile_cache[2] = ysig;
                if (prev == ~0U) paint_mark(0, SY - 2, 240, SH + 4);   /* the page just came: all of it */
                else for (unsigned i = 0; i < SN; ++i) {   /* each column: where its line was and where it goes */
                    unsigned a = ys[i], b = i ? ys[i - 1U] : a, c = old[i], d = i ? old[i - 1U] : c;
                    unsigned lo = a, hi = a;
                    if (b < lo) lo = b; if (c < lo) lo = c; if (d < lo) lo = d;
                    if (b > hi) hi = b; if (c > hi) hi = c; if (d > hi) hi = d;
                    paint_mark(SX + 2U * i, SY + lo, 2, hi - lo + 1U);
                }
            }
        } else if (!(SY - 2 >= paint_top + PAINT_ROWS || SY + SH + 2 <= paint_top)) {
            paint_fill(0, SY - 2, 240, SH + 4, BACK);
            frame(SX - 1, SY - 1, SW + 2, SH + 2, PANEL);
            for (unsigned x = 0; x < SW; x += 4) paint_fill(SX + x, SY + SH / 2, 2, 1, PANEL);
            for (unsigned i = 0; i < SN; ++i) {
                unsigned y = ys[i], p = i ? ys[i - 1U] : y, lo = y < p ? y : p, hi = y < p ? p : y;
                paint_fill(SX + 2U * i, SY + lo, 2, hi - lo + 1U, AMBER);
            }
        }
        /* 27 keys from F, as on the FM-1: 16 white, 11 black; lit while held or while the bass plays their note. */
        uint32_t lit = gk_bass_keys;
        int k0 = now_note < 255U ? (int)now_note - (int)gk_key_note(0) : -1;
        if (k0 >= 0 && k0 < 27) lit |= 1U << k0;
        uint32_t ks = lit | 1U << 31;
        static const uint8_t white_of[12] = {0, 0, 1, 1, 2, 3, 3, 4, 4, 5, 5, 6};
        if (!paint_rendering) {
            uint32_t prev = cache->tile_cache[1];
            if (ks != prev) {
                cache->tile_cache[1] = ks;
                if ((prev >> 27) != 0x10U) paint_mark(0, BKY - 2, 240, BWH + 5);   /* not the keyboard before: all of it */
                else for (unsigned k = 0; k < 27; ++k) {   /* only the keys that lit or went out */
                    if (!((prev ^ ks) >> k & 1U)) continue;
                    unsigned n = k + 5U, pc = n % 12U, oc = n / 12U, black = pc == 1 || pc == 3 || pc == 6 || pc == 8 || pc == 10;
                    if (black) paint_mark(KX + (oc * 7U + white_of[pc] + 1U - 3U) * WW - (BW + 1U) / 2U - 1U, BKY, BW + 2U, BH + 1U);
                    else paint_mark(KX + (oc * 7U + white_of[pc] - 3U) * WW, BKY, WW - 1U, BWH);
                }
            }
        } else if (!(BKY - 2 >= paint_top + PAINT_ROWS || BKY + BWH + 2 <= paint_top)) {
            paint_fill(0, BKY - 2, 240, BWH + 5, BACK);
            /* n counts from the C below key 0 (an F: 5 semitones and 3 white keys up) */
            for (unsigned k = 0; k < 27; ++k) {
                unsigned n = k + 5U, pc = n % 12U, oc = n / 12U, black = pc == 1 || pc == 3 || pc == 6 || pc == 8 || pc == 10;
                if (black) continue;
                unsigned x = KX + (oc * 7U + white_of[pc] - 3U) * WW;
                paint_fill(x, BKY, WW - 1U, BWH, lit >> k & 1U ? AMBER : TEXT);
            }
            for (unsigned k = 0; k < 27; ++k) {
                unsigned n = k + 5U, pc = n % 12U, oc = n / 12U, black = pc == 1 || pc == 3 || pc == 6 || pc == 8 || pc == 10;
                if (!black) continue;
                unsigned x = KX + (oc * 7U + white_of[pc] + 1U - 3U) * WW - (BW + 1U) / 2U;
                paint_fill(x - 1U, BKY, BW + 2U, BH + 1U, BACK);
                paint_fill(x, BKY, BW, BH, lit >> k & 1U ? AMBER : PANEL);
            }
        }
    } else {
        /* 4 x 4: keys 1-16 as the standard layout's chart draws them (keys 1-4 the bottom row, 13-16 the top: the
         * cymbals); a lane's two cells light as it plays. Coming from the keyboard: the area cleared and
         * every cell drawn again (their cache may hold them from an earlier visit). */
        if (!(paint_rendering && (KY - 2 >= paint_top + PAINT_ROWS || KY + WH + 2 <= paint_top)) && cache->tile_cache[1] != 0x0d0d0d0dU) {
            cache->tile_cache[1] = 0x0d0d0d0dU;
            paint_fill(0, KY - 2, 240, WH + 4, BACK);
            memset(cache->cell_cache[0], 0xff, sizeof cache->cell_cache[0]);
        }
        for (unsigned c = 0; c < 16; ++c) {
            unsigned x = 4 + (c % 4U) * (CW + CG), y = CY + (c / 4U) * CR, lane = gk_key_lane[(3U - c / 4U) * 4U + c % 4U];
            if (paint_rendering && (y >= paint_top + PAINT_ROWS || y + CH <= paint_top)) continue;
            unsigned lit = gk_cell_ms[lane] && frame_time - gk_cell_ms[lane] < 150U;
            const char *nm = gk_mod_target_name(GK_MOD_ENV, lane);
            uint32_t cs = ((uint32_t)(uintptr_t)nm * 3U + lit) ^ 0x5a5a0000U;
            if (cs == cache->cell_cache[0][c]) continue;
            cache->cell_cache[0][c] = cs;
            uint16_t col = gk_lane_colors[lane], fill = lit ? col : PANEL;
            paint_fill(x, y, CW, CH, fill);
            if (!lit) frame(x, y, CW, CH, gk_half(col));
            char l[10] = ""; strncat(l, nm, 9);
            text(x + CW / 2U - 3U * (unsigned)strlen(l), y + CH / 2U - 4U, l, 1, lit ? BACK : col, fill);
        }
    }
    unsigned hint = 0x7a20U + bass * 8U + (unsigned)(gk_bass_oct + 2);
    if (cache->hint_cache != hint) {
        cache->hint_cache = hint;
        paint_fill(0, 229, 240, 11, BACK);
        text(4, 231, bass ? "PRESETS SOUNDS  K1 LVL K2 PAN  OCT +/-" : "PRESETS SOUNDS  K1 LVL  K2 PAN  K3 SND", 1, DIM, BACK);
    }
}
/* HOME 4th press: the MIXER. The 8 drum lanes on 2 pages of 4 faders (KK SN CH OH, then FT HT CR RD): the page is the one
 * holding the selected lane. K1 moves between them (on to the next page); K2 the level, K3 the pan, K4 the reverb send
 * (kick, snare, toms). A drum key selects its lane. A strip's name lights as it plays. */
static void gk_pan_text(char *o, int pan)
{
    if (pan > -3 && pan < 3) { strcpy(o, "C"); return; }
    o[0] = pan < 0 ? 'L' : 'R'; gk_int(o + 1, pan < 0 ? -pan : pan);
}
static float gk_sin(float x);
static float gk_cos(float x);
/* A small knob for the MIXER strips: a ring of radius 9-10 lit up to f (from the top when centred, as pan), a needle. */
static void gk_mini_dial(unsigned cx, unsigned cy, float f, uint16_t col, unsigned centred)
{
    f = f < 0 ? 0 : f > 1 ? 1 : f;
    const float fk = f * 27.0f;
    for (int k = 0; k <= 27; ++k) {   /* -135..+135 degrees in 10 degree steps */
        float a = (-135.0f + 10.0f * (float)k) * 0.0174533f, sx = gk_sin(a), c = gk_cos(a);
        unsigned on = centred ? (fk >= 13.5f ? (float)k >= 13.5f - 0.6f && (float)k <= fk + 0.01f
                                              : (float)k <= 13.5f + 0.6f && (float)k >= fk - 0.01f)
                              : (float)k <= fk + 0.01f;
        paint_fill((unsigned)((float)cx + sx * 9.5f), (unsigned)((float)cy - c * 9.5f), 2, 2, on ? col : PANEL);
    }
    paint_fill(cx - 5, cy - 5, 11, 11, PANEL);
    float a = (-135.0f + 270.0f * f) * 0.0174533f, sx = gk_sin(a), c = gk_cos(a);
    for (unsigned r = 0; r <= 6; ++r) paint_fill((unsigned)((float)cx + sx * (float)r), (unsigned)((float)cy - c * (float)r), 2, 2, TEXT);
}
static __attribute__((noinline)) void gk_mix_draw(const struct gk_status *s)
{
    enum { TOP = 0, SX = 4, SW = 58, PER = 4, NY = 4, FY0 = 25, FY1 = 120, VY = 125, L1 = 144, K1Y = 160, V1 = 173,
           L2 = 184, K2Y = 200, V2 = 213, BOX = 224, BOT = 226 };   /* the whole screen: no header */
    const unsigned page = gk_mix_sel / PER;
    if (!paint_rendering) {   /* the strips the song (or the keys) played */
        unsigned h = gke_hits_take();
        for (unsigned l = 0; l < GK_LANES; ++l) if (h >> l & 1U) gk_cell_ms[l] = frame_time | 1U;
    }
    if (!(paint_rendering && (TOP >= paint_top + PAINT_ROWS || BOT <= paint_top)) && cache->tile_cache[0] != (0x6d697800U | page)) {
        cache->tile_cache[0] = 0x6d697800U | page;
        paint_fill(0, TOP, 240, BOT - TOP, BACK);
        memset(cache->cell_cache[0], 0xff, sizeof cache->cell_cache[0]);
        cache->tile_cache[2] = ~0U;
    }
    for (unsigned j = 0; j < PER; ++j) {
        unsigned i = page * PER + j, x = SX + j * SW, cx = x + SW / 2U, sel = i == gk_mix_sel;
        if (paint_rendering && (TOP >= paint_top + PAINT_ROWS || BOX <= paint_top)) continue;
        uint32_t ms = gk_cell_ms[i];
        unsigned lit = ms && frame_time - ms < 150U;
        int lv = gk_mix_value(i, 0), pan = gk_mix_value(i, 1), rev = gk_mix_value(i, 2), drv = gk_mix_value(i, 3);
        const char *snd = gk_mod_target_name(GK_MOD_ENV, i);
        uint32_t sig = ((uint32_t)lv | (uint32_t)(pan + 100) << 7 | (uint32_t)sel << 15 | (uint32_t)lit << 16 | (uint32_t)i << 20 |
                        0x40000000U) + (uint32_t)(uintptr_t)snd * 7U + (uint32_t)(rev + 1) * 0x9e3779b9U + (uint32_t)drv * 0x85ebca6bU;
        if (sig == cache->cell_cache[0][j]) continue;
        cache->cell_cache[0][j] = sig;
        uint16_t col = gk_lane_colors[i];
        paint_fill(x, TOP, SW - 2U, BOX - TOP, BACK);
        frame(x, TOP, SW - 2U, BOX - TOP, sel ? AMBER : BACK);
        /* the lane, lit while it plays */
        const char *nm = gk_lane_names[i];
        if (lit) paint_fill(x + 3, NY - 2, SW - 8U, 17, col);
        text(cx - 1U - 6U * (unsigned)strlen(nm), NY, nm, 2, lit ? BACK : sel ? col : gk_half(col), lit ? col : BACK);
        /* the fader: its slot, filled up to the cap */
        unsigned span = FY1 - FY0, cy = FY1 - (unsigned)lv * span / 100U;
        if (cy > FY0) paint_fill(cx - 3, FY0, 5, cy - FY0, PANEL);
        if (cy < FY1) paint_fill(cx - 3, cy, 5, FY1 - cy, sel ? col : gk_half(col));
        paint_fill(cx - 16, cy - 3, 31, 7, sel ? AMBER : TEXT);
        paint_fill(cx - 16, cy, 31, 1, BACK);
        /* the level, then the knobs: PAN and REV (dim, `--`, on the lanes without a reverb send), then DRV */
        char v[8]; gk_int(v, lv);
        text(cx - 1U - 6U * (unsigned)strlen(v), VY, v, 2, sel ? TEXT : DIM, BACK);
        const unsigned px = cx - 14U, rx = cx + 13U;
        const uint16_t kc = sel ? col : gk_half(col), vc = sel ? TEXT : DIM;
        text(px - 9U, L1, "PAN", 1, DIM, BACK);
        text(rx - 9U, L1, "REV", 1, DIM, BACK);
        gk_mini_dial(px, K1Y, (float)(pan + 100) / 200.0f, kc, 1);
        gk_mini_dial(rx, K1Y, rev < 0 ? 0.0f : (float)rev / 100.0f, rev < 0 ? PANEL : kc, 0);
        gk_pan_text(v, pan);
        text(px - 3U * (unsigned)strlen(v), V1, v, 1, vc, BACK);
        if (rev < 0) strcpy(v, "--"); else gk_int(v, rev);
        text(rx - 3U * (unsigned)strlen(v), V1, v, 1, vc, BACK);
        text(cx - 9U, L2, "DRV", 1, DIM, BACK);
        gk_mini_dial(cx, K2Y, (float)drv / 100.0f, kc, 0);
        gk_int(v, drv);
        text(cx - 3U * (unsigned)strlen(v), V2, v, 1, vc, BACK);
    }
    (void)s;
    if (cache->hint_cache != 0x6d697801U + gk_mix_sel / 4U) {
        cache->hint_cache = 0x6d697801U + gk_mix_sel / 4U;
        paint_fill(0, 229, 240, 11, BACK);
        text(4, 231, "SEL:TRK K1:VOL K2:PAN K3:REV K4:DRV", 1, DIM, BACK);
        text(218, 231, gk_mix_sel < 4U ? "1/2" : "2/2", 1, TEXT, BACK);
    }
}
/* HOME 5th press: DRUM GROUP + BASS, the two tracks' faders (the drum track after its lanes, the bass track), no pan.
 * SELECT picks one, K1 its volume; the bass also has its CHORUS (K2) and DRIVE (K3) sends as knobs. A name lights as
 * its track plays. */
static __attribute__((noinline)) void gk_bus_draw(void)
{
    enum { TOP = 0, TY = 3, SY = 14, NY = 20, FY0 = 38, FY1 = 150, VY = 158, KL = 180, KY = 197, KV = 211, BOT = 226 };   /* no header */
    static const unsigned bx[2] = {14, 126};
    enum { BW = 100 };
    if (!paint_rendering) {   /* what the song (or the keys) played */
        unsigned h = gke_hits_take();
        if (h & ((1U << GK_LANES) - 1U)) gk_bus_ms[0] = frame_time | 1U;
        if (h >> GK_LANES & 1U) gk_bus_ms[1] = frame_time | 1U;
    }
    if (!(paint_rendering && (TOP >= paint_top + PAINT_ROWS || BOT <= paint_top)) && cache->tile_cache[0] != 0x62757300U) {
        cache->tile_cache[0] = 0x62757300U;
        paint_fill(0, TOP, 240, BOT - TOP, BACK);
        memset(cache->cell_cache[0], 0xff, sizeof cache->cell_cache[0]);
        text(120 - 6U * 17U / 2U, TY, "DRUM GROUP + BASS", 1, DIM, BACK);
    }
    for (unsigned i = 0; i < 2; ++i) {
        if (paint_rendering && (TOP >= paint_top + PAINT_ROWS || BOT <= paint_top)) continue;
        struct gk_track_row r; gk_track_row(i, &r);
        unsigned x = bx[i], cx = x + BW / 2U, sel = i == gk_bus_sel, lit = gk_bus_ms[i] && frame_time - gk_bus_ms[i] < 150U;
        int cho = i ? gk_send_value(GKE_FX_CHORUS, GK_LANES) : 0, drv = i ? gk_send_value(GKE_FX_DIST, GK_LANES) : 0;
        uint32_t sig = ((uint32_t)r.level | (uint32_t)cho << 7 | (uint32_t)sel << 15 | (uint32_t)lit << 16 | 0x40000000U) +
                       (uint32_t)drv * 0x85ebca6bU;
        if (sig == cache->cell_cache[0][i]) continue;
        cache->cell_cache[0][i] = sig;
        uint16_t col = i ? ACCENT : GREEN;
        paint_fill(x, SY, BW, BOT - SY, BACK);
        frame(x, SY, BW, BOT - SY, sel ? AMBER : BACK);
        /* the name: lit while it plays */
        const char *nm = i ? "BASS" : "DRUM GROUP";
        unsigned nw = 6U * (unsigned)strlen(nm);
        if (lit) paint_fill(x + 4, NY - 3, BW - 8U, 13, col);
        text(cx - nw / 2U, NY, nm, 1, lit ? BACK : sel ? col : gk_half(col), lit ? col : BACK);
        /* the fader: a wide slot filled up to the cap */
        int lv = r.level < 0 ? 0 : r.level > 100 ? 100 : r.level;
        unsigned span = FY1 - FY0, cy = FY1 - (unsigned)lv * span / 100U;
        if (cy > FY0) paint_fill(cx - 3, FY0, 7, cy - FY0, PANEL);
        if (cy < FY1) paint_fill(cx - 3, cy, 7, FY1 - cy, sel ? col : gk_half(col));
        paint_fill(cx - 22, cy - 4, 45, 9, sel ? AMBER : TEXT);
        paint_fill(cx - 22, cy, 45, 1, BACK);
        /* the volume, and the bass's CHORUS and DRIVE sends */
        char v[8];
        gk_int(v, lv);
        text(cx - 6U * (unsigned)strlen(v), VY, v, 2, sel ? TEXT : DIM, BACK);
        if (i) {
            const unsigned kx[2] = {cx - 22U, cx + 22U};
            const int val[2] = {cho, drv};
            static const char *const lab[2] = {"CHORUS", "DRIVE"};
            for (unsigned k = 0; k < 2; ++k) {
                text(kx[k] - 3U * (unsigned)strlen(lab[k]), KL, lab[k], 1, DIM, BACK);
                gk_mini_dial(kx[k], KY, (float)val[k] / 100.0f, sel ? col : gk_half(col), 0);
                gk_int(v, val[k]);
                text(kx[k] - 3U * (unsigned)strlen(v), KV, v, 1, sel ? TEXT : DIM, BACK);
            }
        }
    }
    if (cache->hint_cache != 0x62757301U) {
        cache->hint_cache = 0x62757301U;
        paint_fill(0, 229, 240, 11, BACK);
        text(4, 231, "SEL:TRACK K1:VOL K2:CHORUS K3:DRIVE", 1, DIM, BACK);
    }
}
/* Preset lists (HOME 3rd and 4th press): the drum kits or the bass presets, then USER 1-8 (no card) or the card's
 * presets; the one playing highlighted. SAVE opens SAVE / LOAD on that preset. */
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
    /* Every title in the same type (size 2, as the ENV pages'), a very long one a size down; TOM FLOOR as TOM FL. */
    char t[40] = ""; strncat(t, title, sizeof t - 1U);
    char *fl = strstr(t, "TOM FLOOR");
    if (fl) memmove(fl + 6, fl + 9, strlen(fl + 9) + 1U);
    unsigned n = (unsigned)(strlen(t) + strlen(right)), sz = n <= 18 ? 2U : 1U, y = sz == 2 ? 12U : 16U;
    text(8, y, t, sz, th[1], th[0]);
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
static float gk_expneg(float x)   /* e^-x, x >= 0 */
{
    if (x > 12.0f) return 0;
    float y = 1.0f + x / 64.0f;
    for (unsigned i = 0; i < 6; ++i) y *= y;
    return 1.0f / y;
}
/* ENV page: the envelope's shape, level up and time across: a drum lane's attack and decay (NATURAL: the sound's own
 * tail), the bass's ADSR (the sustain held a while), the MOOG's filter contour (attack, decay, sustain). */
static __attribute__((noinline)) void gk_env_graph(unsigned target, unsigned gy, unsigned gh)
{
    enum { GX = 8, GW = 224 };
    float v[4]; unsigned kind = gk_env_shape(target, v);
    const uint16_t *th = gk_theme();
    float a = v[0] > 0.0005f ? v[0] : 0.0005f, d = v[1] > 0.005f ? v[1] : 0.005f, sus = kind ? v[2] : 0, r = kind == 1 ? v[3] : 0;
    if (kind == 1 && r < 0.005f) r = 0.005f;
    float hold = kind ? (a + d + r) * 0.4f : 0;
    if (kind && hold < 0.12f) hold = 0.12f;
    float span = kind ? a + d + hold + r : (a + d * 1.3f < 0.3f ? 0.3f : a + d * 1.3f);
    float marks[3] = {a, a + d, a + d + hold};
    paint_fill(GX - 1, gy - 1, GW + 2, gh + 2, PANEL);
    paint_fill(GX, gy, GW, gh, BACK);
    for (unsigned m = 0; m < (kind == 1 ? 3U : kind ? 2U : 1U); ++m) {   /* where each stage ends */
        unsigned x = GX + (unsigned)(marks[m] / span * (float)(GW - 1));
        for (unsigned t = 0; t < gh; t += 3) paint_fill(x, gy + t, 1, 1, DIM);
    }
    int prev = -1;
    unsigned base = gy + gh - 2U;
    for (unsigned i = 0; i < GW; i += 2) {
        float t = span * (float)i / (float)GW, l;
        if (t < a) l = t / a;
        else if (!kind) l = gk_expneg(4.0f * (t - a) / d);
        else if (t < a + d) l = 1.0f - (1.0f - sus) * (1.0f - gk_expneg(4.0f * (t - a) / d));
        else if (t < a + d + hold || kind == 2) l = sus;
        else l = sus * gk_expneg(5.0f * (t - a - d - hold) / r);
        int y = (int)base - (int)(l * (float)(gh - 6U) + 0.5f);
        unsigned x = GX + i;
        if ((unsigned)y < base) paint_fill(x, (unsigned)y, 2, base - (unsigned)y, th[0]);
        int lo = prev < 0 || y < prev ? y : prev, hi = prev < 0 || y > prev ? y : prev;
        paint_fill(x, (unsigned)lo, 2, (unsigned)(hi - lo + 2), th[2]);
        prev = y;
    }
    static const char *const stages[3] = {"A D", "A D S R", "A D S"};
    text(GX + GW - 6U * (unsigned)strlen(stages[kind]) - 4U, gy + 3, stages[kind], 1, DIM, BACK);
}
static __attribute__((noinline)) void gk_list_draw(const struct gk_status *s, unsigned kits)
{
    enum { ROWS = 9, TOP = 44, H = 20 };
    unsigned factory = gk_sound_count(kits), users = factory + gk_user_rows(), n = users + gk_card_count(GK_CARD_PRESETS + kits), cur = gk_sound_row(kits);
    (void)s;
    unsigned first = cur < n && cur > ROWS / 2 ? cur - ROWS / 2 : 0;
    if (n > ROWS && first > n - ROWS) first = n - ROWS;
    uint32_t gen = gk_card_generation() * 0x9e3779b1U;   /* the card came or went: its names drawn again */
    if (!(paint_rendering && paint_top >= 44) && cache->title_cache != ((kits << 8 | cur) ^ gen)) {
        cache->title_cache = (kits << 8 | cur) ^ gen;
        char v[12], w[6];
        if (cur == GK_NO_ROW) { strcpy(v, "--/"); gk_int(w, (int)factory); strcat(v, w); }
        else if (cur >= users) { strcpy(v, "SD"); gk_int(w, (int)(cur - users + 1U)); strcat(v, w); }
        else if (cur >= factory) { strcpy(v, "U"); gk_int(w, (int)(cur - factory + 1U)); strcat(v, w); }
        else { gk_int(v, (int)(cur + 1U)); strcat(v, "/"); gk_int(w, (int)factory); strcat(v, w); }
        gk_list_band(kits ? "DRUM KITS" : "BASS", v);
        if (!(paint_rendering && paint_top + PAINT_ROWS <= 40)) paint_fill(0, 40, 240, TOP - 40, GKL_BODY);
    }
    for (unsigned r = 0; r < ROWS; ++r) {
        unsigned y = TOP + r * H, i = first + r;
        if (paint_rendering && (y >= paint_top + PAINT_ROWS || y + H <= paint_top)) continue;
        unsigned on = i == cur;
        const char *un = i >= users && i < n ? gk_card_name(GK_CARD_PRESETS + kits, i - users) :
                         i >= factory && i < users ? gk_user_name(kits, i - factory) : NULL;
        /* SMP plays samples (a bass: a set from the card; a kit: the sample bank), SYN is synthesised
         * (the guitars' plucked string and the drum engines too) */
        unsigned smp = i < factory || un ? gk_sound_sampled(kits, i) : 0;
        uint32_t sig = (i < n ? (kits << 30 | (uint32_t)on << 29 | (uint32_t)smp << 28 | i) : 0xfffffU) ^ gen;
        if (un) sig = signature(sig, un, GK_NAME);
        if (sig == cache->tile_cache[r]) continue;
        cache->tile_cache[r] = sig;
        paint_fill(0, y, 240, H, GKL_BODY);
        if (i >= n) continue;
        char num[4], line[24];
        if (i < factory) gk_int(num, (int)i + 1);
        else if (i >= users) { num[0] = 'S'; num[1] = 'D'; num[2] = 0; }
        else { num[0] = 'U'; num[1] = (char)('1' + i - factory); num[2] = 0; }
        if (i < factory) { line[0] = 0; strncat(line, gk_sound_name(kits, i), 14); }
        else { line[0] = 0; strncat(line, un ? un : "-", 14); }
        uint16_t nb = on ? GKL_HOT : GKL_CELL, cb = on ? GKL_BODY : GKL_CELL;
        paint_fill(4, y + 1, 34, H - 2, nb);
        paint_fill(40, y + 1, 196, H - 2, cb);
        text(21 - 6 * (unsigned)strlen(num), y + 3, num, 2, on ? TEXT : GKL_GREY, nb);
        text(44, y + 3, line, 2, on ? TEXT : i >= factory && !un ? DIM : GKL_GREY, cb);
        if (i < factory || un) {
            /* a solid badge, readable on the LCD and in the browser's scaled screen: green SMP, blue SYN */
            uint16_t badge = smp ? GREEN : GK_BLUE;
            paint_fill(213, y + 4, 21, H - 8, badge);
            text(215, y + 6, smp ? "SMP" : "SYN", 1, BACK, badge);
        }
        if (on) gk_frame(2, y, 236, H, TEXT);
    }
    unsigned hs = 0x7a13U + kits + (unsigned)(gk_bass_oct + 2) * 2U + gk_list_bass * 16U;
    if (!(paint_rendering && paint_top + PAINT_ROWS <= 224) && cache->hint_cache != hs) {
        cache->hint_cache = hs;
        paint_fill(0, TOP + ROWS * H, 240, 240 - TOP - ROWS * H, GKL_BODY);
        char h[48] = "K3 CHOOSE K4 KEYS ", o[16]; strcat(h, gk_list_bass ? "BASS " : "DRUMS "); gk_oct_text(o); strcat(h, o); strcat(h, " SAVE");
        text(6, 229, h, 1, GKL_GREY, GKL_BODY);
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
        unsigned r = part < 2 ? gk_sends_bank + part * 4U + k : k == 0 ? GK_LANES : GK_NONE, is_ret = part == 2 && k == 3;
        if (fx == GKE_FX_REVERB && r < GK_LANES && !gke_lane_reverb(r)) r = GK_NONE;   /* hats and cymbals: no reverb */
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
    static const char *const snd[4] = {"REVERB", "DELAY", "CHORUS", "DRIVE"};
    unsigned e = gk_fx_order[pg - 1U], f = e & 15U;
    *t = 0;
    if (e & GK_FX_SENDS) {
        unsigned part = gk_fx_part(pg);
        strcat(t, snd[e & 3U]);
        if ((e & 3U) == 2U) { strcat(t, " BASS"); return; }   /* the chorus: the bass's only */
        strcat(t, " SND ");
        size_t n = strlen(t); t[n] = (char)(part < 2 ? '1' + part + gk_sends_bank / 4U : '5'); t[n + 1] = 0;   /* 1-2: lanes 1-8, 5 bass */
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
    if (gk_fx_page < GK_FX_SEQ && gk_fx_page != GK_FX_MAIN) {   /* the last page of FX (DRIVE) or SEL: none */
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
    static const char *const names[4] = {"REVERB", "DELAY", "CHORUS", "DRIVE"};
    unsigned fx = gk_sends_page - 1U, part = gk_sends_part;
    uint32_t tsig = 0x5e00U | fx | part << 4 | gk_sends_bank << 8;
    if (!(paint_rendering && paint_top + gk_dy >= 104) && cache->title_cache != tsig) {
        cache->title_cache = tsig;
        paint_fill(0, 82, 240, 22, BACK);
        char t[24] = ""; strcat(t, names[fx]); strcat(t, " SND ");   /* "DRIVE SND 3": 12 large letters */
        size_t n = strlen(t); t[n] = (char)(part < 2 ? '1' + part + gk_sends_bank / 4U : '5'); t[n + 1] = 0;   /* 1-2: lanes 1-8, 5 bass */
        if (fx == 2U) strcpy(t, "CHORUS BASS");   /* the chorus: the bass's only */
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
/* ------------------------------------------------------------------ SAVE / LOAD (gk_song_page)
 * Three steps, OCT+ the OK button (SAVE too): SAVE opens it; 1 SELECT chooses SAVE or LOAD (SEL too), OK; 2 SELECT
 * chooses what: SONG, PATTERN, BASS PRESET, KIT PRESET (it starts on what the page showed: the SEQ page its slot's
 * pattern, a preset list that preset), OK; 3 a knob each: K1 (or SELECT) the list (+ NEW and the card's files, bass_sd.h; with no card the
 * FM1's song slots F1-F8 or USER presets U1-U8, loading: the ones in use), K2 the name's cursor, K3 its letter, K4 delete
 * (right) or a space (left); SAVE does it, asking first (SAVE again) before it replaces something or loads over the song.
 * PRESETS: the slot in the song a pattern is saved from or loaded into. OCT- (or HOME) goes back to the page SAVE was
 * pressed on. On + NEW, SAVE saves a new file; on an existing one (or a used F / U slot) it replaces it. */
enum { GK_F_SONG, GK_F_PATTERN, GK_F_BASS, GK_F_KIT, GK_F_WHATS };
enum { GK_ROW_NEW, GK_ROW_CARD, GK_ROW_FLASH, GK_ROW_NONE };
static unsigned gk_f_load, gk_f_what, gk_f_slot, gk_f_back;   /* back: 0 the pads, 1 the SEQ page, 2-3 a list */
static char gk_f_names[3][GK_NAME + 1];                        /* the pattern's and the presets' names (the song's is its own) */
static unsigned gk_f_kind(void)   /* the card list */
{
    return gk_f_what == GK_F_SONG ? GK_CARD_SONGS : gk_f_what == GK_F_PATTERN ? GK_CARD_SEQS : GK_CARD_PRESETS + (gk_f_what == GK_F_KIT);
}
/* The FM1's own song slots or USER presets: listed only without a card (with one, its files are the list). */
static unsigned gk_f_flash_n(void) { return gk_card_ready() || gk_f_what == GK_F_PATTERN ? 0U : gk_f_what == GK_F_SONG ? GK_SONGS : GK_USER; }
static const char *gk_f_flash_name(unsigned i)   /* a Flash slot's or USER preset's name, NULL empty */
{
    return gk_f_what == GK_F_SONG ? gk_song_slot_name(i) : gk_f_what >= GK_F_BASS ? gk_user_name(gk_f_what == GK_F_KIT, i) : NULL;
}
static unsigned gk_f_has_new(void) { return gk_f_load ? gk_f_what == GK_F_SONG : gk_card_ready(); }
static unsigned gk_f_card_n(void) { return gk_card_ready() ? gk_card_count(gk_f_kind()) : 0U; }
static unsigned gk_f_rows(void)
{
    unsigned n = gk_f_has_new() + gk_f_card_n();
    for (unsigned i = 0; i < gk_f_flash_n(); ++i) n += !gk_f_load || gk_f_flash_name(i);
    return n;
}
static unsigned gk_f_row(unsigned r, unsigned *i)   /* row r: GK_ROW_*, and its card file or Flash slot */
{
    *i = 0;
    if (gk_f_has_new()) { if (!r) return GK_ROW_NEW; --r; }
    unsigned n = gk_f_card_n();
    if (r < n) { *i = r; return GK_ROW_CARD; }
    r -= n;
    for (unsigned s = 0; s < gk_f_flash_n(); ++s) if ((!gk_f_load || gk_f_flash_name(s)) && !r--) { *i = s; return GK_ROW_FLASH; }
    return GK_ROW_NONE;
}
static unsigned gk_f_row_of(unsigned kind, unsigned idx)
{
    for (unsigned r = 0, n = gk_f_rows(), i; r < n; ++r) if (gk_f_row(r, &i) == kind && i == idx) return r;
    return 0;
}
static char *gk_f_buf(void) { return gk_f_names[gk_f_what - 1U]; }
static const char *gk_f_name_now(void) { return gk_f_what == GK_F_SONG ? gk_song_name() : gk_f_buf(); }
static void gk_f_trim(char *o, const char *n)   /* the name without its trailing spaces */
{
    memset(o, 0, GK_NAME + 1);
    strncpy(o, n, GK_NAME);
    for (int i = GK_NAME - 1; i >= 0 && (o[i] == ' ' || !o[i]); --i) o[i] = 0;
}
/* The row of what's in use now: the song's card file or slot, the pattern's name, the preset in use. */
static unsigned gk_f_start_row(void)
{
    if (gk_f_what == GK_F_SONG) {
        int c = gk_card_song_now()[0] ? gk_card_find(GK_CARD_SONGS, gk_card_song_now(), NULL) : -1;
        if (c >= 0 && gk_card_ready()) return gk_f_row_of(GK_ROW_CARD, (unsigned)c);
        return gk_song_slot() < GK_SONGS ? gk_f_row_of(GK_ROW_FLASH, gk_song_slot()) : 0;
    }
    char nm[GK_NAME + 1];
    gk_f_trim(nm, gk_f_buf());
    if (gk_f_what == GK_F_PATTERN) {
        int c = nm[0] && gk_card_ready() ? gk_card_find(GK_CARD_SEQS, NULL, nm) : -1;
        return c >= 0 ? gk_f_row_of(GK_ROW_CARD, (unsigned)c) : 0;
    }
    unsigned which = gk_f_what == GK_F_KIT, u = gk_user_on(which);
    int p = gk_preset_on(which);
    if (p >= 0 && gk_card_ready()) return gk_f_row_of(GK_ROW_CARD, (unsigned)p);
    return u ? gk_f_row_of(GK_ROW_FLASH, u - 1U) : 0;
}
static void gk_f_set(unsigned load, unsigned what)   /* SAVE / LOAD and what: the list from the row in use */
{
    if (what >= GK_F_BASS && what != gk_f_what) {   /* a preset: named as the sound it is */
        memset(gk_f_names[what - 1U], 0, GK_NAME + 1);
        strncpy(gk_f_names[what - 1U], gk_sound_now(what == GK_F_KIT), GK_NAME);
    }
    gk_f_load = load; gk_f_what = what;
    gk_song_sel = gk_f_start_row(); gk_song_confirm = 0; gk_name_ms = 0; gk_name_cur = 0;
    cache->hint_cache = ~0U;
}
static void gk_files_open(void)
{
    struct gk_status st; gk_status_read(&st);
    unsigned what = GK_F_SONG;
    gk_f_back = 0;
    if (gk_seq_page) { what = GK_F_PATTERN; gk_f_slot = gk_seq_sel; gk_f_back = 1; }
    else if (gk_track_page >= 2) { what = gk_track_page == 2 ? GK_F_KIT : GK_F_BASS; gk_f_back = gk_track_page; }
    else if (st.slot < GK_SLOTS && st.scene < GK_SCENES) gk_f_slot = st.scene * GK_SLOTS + st.slot;
    if (gk_seq_curmode && gk_seq_cursor >= 0) gk_seq_cursor_last = gk_seq_cursor;
    gk_glo_page = gk_fx_page = gk_seq_page = gk_seq_curmode = gk_track_page = gk_mod_page = gk_sends_page = gk_osc_page = 0;
    gk_arp_page = gk_rec_page = gk_peek = 0;
    gk_song_page = 1; gk_f_step = 0;
    gk_f_what = GK_F_WHATS;   /* (a preset takes the sound's name) */
    gk_f_set(0, what);
    cache->title_cache = ~0U; cache->middle_cache = ~0U;
    memset(cache->tile_cache, 0xff, sizeof cache->tile_cache);
}
static void gk_files_close(void)
{
    gk_song_page = gk_song_confirm = 0;
    if (gk_f_back == 1) { gk_seq_page = 1; gk_seq_sel = gk_f_slot; gk_seq_keys = 0; gk_seq_cursor = -1; }   /* the slot last saved or loaded */
    else if (gk_f_back >= 2) { gk_track_page = gk_f_back; gk_list_bass = gk_f_back == 3; }
    cache->title_cache = ~0U; cache->middle_cache = ~0U; cache->hint_cache = ~0U;
    memset(cache->tile_cache, 0xff, sizeof cache->tile_cache);
}
static void gk_f_go(int d)   /* OK (OCT+): a step on */
{
    int v = (int)gk_f_step + d;
    if (v < 0 || v > 2) return;
    gk_f_step = (unsigned)v;
    gk_f_set(gk_f_load, gk_f_what);
}
static void gk_f_slot_text(char *o)   /* "SC1 VAR 1" */
{
    strcpy(o, "SC1 ");
    o[2] = (char)('1' + gk_f_slot / GK_SLOTS);
    strcat(o, gk_slot_name(gk_f_slot % GK_SLOTS));
}
/* SAVE in the mode: do it (or ask first). */
static void gk_files_do(uint32_t now)
{
    unsigned i, k = gk_f_row(gk_song_sel, &i), which = gk_f_what == GK_F_KIT, kind = gk_f_kind();
    unsigned sc = gk_f_slot / GK_SLOTS, sl = gk_f_slot % GK_SLOTS;
    static char msg[40];
    char nm[GK_NAME + 1], where[24];
    gk_f_trim(nm, gk_f_name_now());
    gk_f_slot_text(where);
    if (k == GK_ROW_NONE) {
        gk_song_msg = gk_f_what == GK_F_PATTERN && !gk_card_ready() ? "PATTERNS NEED THE SD CARD" : "NOTHING TO LOAD";
        gk_song_msg_ms = now; return;
    }
    /* the card file a save replaces (the row's, or + NEW's of the same name) */
    int t = k == GK_ROW_CARD ? (int)i : k == GK_ROW_NEW && !gk_f_load && nm[0] ? gk_card_find(kind, NULL, nm) : -1;
    unsigned ask;
    if (gk_f_load) ask = gk_f_what <= GK_F_PATTERN;   /* over the song, or over the slot */
    else if (k == GK_ROW_FLASH)
        ask = gk_f_flash_name(i) && !(gk_f_what == GK_F_SONG ? i == gk_song_slot() : gk_user_on(which) == i + 1U);
    else ask = t >= 0 && !(gk_f_what == GK_F_SONG && !strcmp(gk_card_file(kind, (unsigned)t), gk_card_song_now()));
    if (ask && !(gk_song_confirm && now - gk_song_confirm_ms < 3000U)) { gk_song_confirm = 1; gk_song_confirm_ms = now; return; }
    gk_song_confirm = 0;
    unsigned at = t >= 0 ? (unsigned)t : gk_card_count(kind);
    int r = -1;
    const char *done = gk_f_load ? "LOADED" : "SAVED TO SD CARD";
    if (!gk_f_load) {
        if (gk_f_what == GK_F_SONG) r = k == GK_ROW_FLASH ? gk_song_save(i) : gk_card_song_save(at);
        else if (gk_f_what == GK_F_PATTERN) r = gk_card_seq_save(sc, sl, at, nm);
        else r = k == GK_ROW_FLASH ? gk_user_save(which, i, nm) : gk_card_preset_save(which, at, nm);
        if (k == GK_ROW_FLASH) {
            strcpy(msg, gk_f_what == GK_F_SONG ? "SAVED TO F1" : "SAVED TO U1");
            msg[10] = (char)('1' + i); done = msg;
        }
    } else {
        if (gk_f_what == GK_F_SONG) r = k == GK_ROW_NEW ? gk_song_new() : k == GK_ROW_CARD ? gk_card_song_load(i) : gk_song_load(i);
        else if (gk_f_what == GK_F_PATTERN) r = gk_card_seq_load(sc, sl, i);
        else r = k == GK_ROW_FLASH ? gk_user_load(which, i) : gk_card_preset_load(which, i);
        if (gk_f_what == GK_F_SONG && k == GK_ROW_NEW) done = "NEW EMPTY SONG";
        else if (gk_f_what == GK_F_PATTERN) { strcpy(msg, "LOADED INTO "); strcat(msg, where); done = msg; }
    }
    gk_song_msg = !r ? done : r == 1 ? "STOP FIRST" : r == -2 ? "NO SD CARD" : r == -11 ? "SONG TOO BIG" :
                  r == -4 ? "SONG MEMORY FULL: NOT LOADED" : r == -10 ? "NO SAVE: SAMPLE BANK TOO BIG" :
                  gk_f_load ? "COULD NOT READ IT" : k == GK_ROW_FLASH ? "FLASH ERROR: NOT SAVED" : "SD CARD ERROR: NOT SAVED";
    gk_song_msg_ms = now;
    if (!r) {
        if (gk_f_what == GK_F_PATTERN && !gk_f_load) { memset(gk_f_buf(), 0, GK_NAME + 1); strncpy(gk_f_buf(), gk_card_seq_saved(), GK_NAME); }
        if (gk_f_what == GK_F_PATTERN && gk_f_load) { memset(gk_f_buf(), 0, GK_NAME + 1); strncpy(gk_f_buf(), gk_card_name(GK_CARD_SEQS, i), GK_NAME); }
        gk_song_sel = gk_f_start_row();   /* (the card's list sorted again) */
        if (gk_f_what == GK_F_PATTERN && gk_f_load) gk_song_sel = gk_f_row_of(GK_ROW_CARD, i);
        if (gk_f_load) { memset(cache->tile_cache, 0xff, sizeof cache->tile_cache); cache->middle_cache = ~0U; }
    }
}
/* The mode's knobs: SELECT, ALGORITHM, PRESETS; K1 the list, K2 the cursor, K3 the letter, K4 delete / space. */
static void gk_files_knobs(const int16_t *e, uint32_t now)
{
    if (e[6]) {   /* PRESETS: the pattern's slot */
        int v = (int)gk_f_slot + e[6], last = GK_SCENES * GK_SLOTS - 1;
        gk_f_slot = (unsigned)(v < 0 ? 0 : v > last ? last : v);
        gk_song_confirm = 0;
    }
    cache->hint_cache = ~0U;
    if (gk_f_step == 0) { if (e[0]) gk_f_set(e[0] > 0, gk_f_what); return; }   /* SELECT: right LOAD, left SAVE */
    if (gk_f_step == 1) {                                                       /* SELECT (or ALGORITHM): what */
        int v = (int)gk_f_what + e[0] + e[1];
        v = v < 0 ? 0 : v >= GK_F_WHATS ? GK_F_WHATS - 1 : v;
        if ((unsigned)v != gk_f_what) gk_f_set(gk_f_load, (unsigned)v);
        return;
    }
    if (e[2] || e[0]) {   /* K1 (or SELECT): the list */
        int v = (int)gk_song_sel + e[2] + e[0], last = (int)gk_f_rows() - 1;
        gk_song_sel = (unsigned)(v < 0 ? 0 : v > last ? (last < 0 ? 0 : last) : v);
        gk_song_confirm = 0;
        unsigned i, k = gk_f_row(gk_song_sel, &i);
        if (!gk_f_load && gk_f_what != GK_F_SONG) {   /* saving over a file or USER slot: its name, to keep or change */
            const char *n = k == GK_ROW_CARD ? gk_card_name(gk_f_kind(), i) : k == GK_ROW_FLASH ? gk_f_flash_name(i) : NULL;
            if (n) { memset(gk_f_buf(), 0, GK_NAME + 1); strncpy(gk_f_buf(), n, GK_NAME); }
        }
    }
    if (!gk_f_load && (e[3] || e[4] || e[5])) {   /* the name (saving) */
        char n[GK_NAME + 1];
        memset(n, 0, sizeof n);
        strncpy(n, gk_f_name_now(), GK_NAME);
        gk_name_knobs(n, &gk_name_cur, e[3], e[4], e[5] > 0, e[5] < 0);
        if (gk_f_what == GK_F_SONG) gk_song_set_name(n); else memcpy(gk_f_buf(), n, GK_NAME + 1);
        gk_name_ms = now | 1U; gk_song_confirm = 0;
    }
    cache->hint_cache = ~0U;
}
static __attribute__((noinline)) void gk_files_draw(void)
{
    static const char *const whats[GK_F_WHATS] = {"SONG", "PATTERN", "BASS PRESET", "KIT PRESET"};
    if (gk_f_step < 2) {   /* 1 SAVE or LOAD, 2 what: big choices, ARP OK */
        char where[24], right[24];
        gk_f_slot_text(where);
        uint32_t s0 = 0x5e1ec7U + gk_f_step * 7U + gk_f_load * 131U + gk_f_what * 1031U + gk_f_slot * 7919U +
                      gk_card_ready() * 104729U;
        if (!gk_body_changed(s0)) return;
        text(4, 85, gk_f_step ? (gk_f_load ? "LOAD WHAT?" : "SAVE WHAT?") : "SAVE OR LOAD?", 1, TEXT, BACK);
        text(236 - 6U * 8U, 85, gk_f_step ? "STEP 2/3" : "STEP 1/3", 1, DIM, BACK);
        if (!gk_f_step) {
            for (unsigned k = 0; k < 2; ++k) {
                unsigned x = 4 + k * 118U, sel = k == gk_f_load;
                uint16_t fill = sel ? PANEL : BACK;
                paint_fill(x, 104, 114, 64, fill);
                if (sel) paint_fill(x, 104, 114, 3, k ? GREEN : AMBER);
                text(x + 57U - 24U, 128, k ? "LOAD" : "SAVE", 2, sel ? (k ? GREEN : AMBER) : DIM, fill);
            }
        } else {
            for (unsigned k = 0; k < GK_F_WHATS; ++k) {
                unsigned y = 98 + k * 27U, sel = k == gk_f_what;
                uint16_t fill = sel ? PANEL : BACK;
                paint_fill(4, y, 232, 25, fill);
                if (sel) paint_fill(4, y, 3, 25, gk_f_load ? GREEN : AMBER);
                text(14, y + 5, whats[k], 2, sel ? TEXT : DIM, fill);
                if (k == GK_F_PATTERN) {
                    if (gk_card_ready()) { strcpy(right, gk_f_load ? "INTO " : "FROM "); strcat(right, where); }
                    else strcpy(right, "NEEDS SD CARD");
                    text(232 - 6U * (unsigned)strlen(right), y + 9, right, 1, gk_card_ready() ? ACCENT : DIM, fill);
                }
            }
        }
        text(4, 212, !gk_f_step ? "SELECT: SAVE / LOAD" : gk_f_what == GK_F_PATTERN ? "SELECT: WHAT    PRESETS: SLOT" : "SELECT: WHAT", 1, DIM, BACK);
        text(4, 226, "OCT+: OK              OCT-: EXIT", 1, DIM, BACK);
        return;
    }
    unsigned confirm = gk_song_confirm && frame_time - gk_song_confirm_ms < 3000U;
    unsigned showing = gk_song_msg && frame_time - gk_song_msg_ms < 2000U;
    unsigned naming = !gk_f_load && gk_name_ms && frame_time - gk_name_ms < 5000U;   /* the cursor shows while you edit */
    unsigned rows = gk_f_rows();
    if (rows && gk_song_sel >= rows) gk_song_sel = rows - 1U;   /* the card taken out, a file gone */
    unsigned first = gk_song_sel / 8U * 8U, sel_i, sel_k = gk_f_row(gk_song_sel, &sel_i), kind = gk_f_kind();
    char where[24];
    gk_f_slot_text(where);
    uint32_t sig = 0xf11e5U + gk_song_sel * 7U + confirm * 131U + showing * 1031U + naming * 7919U + gk_name_cur * 104729U +
                   gk_f_load * 3U + gk_f_what * 17U + gk_f_slot * 1009U + rows * 31U + gk_card_generation() * 15485863U +
                   gk_song_slot() * 13U + gk_user_on(0) * 37U + gk_user_on(1) * 41U + (unsigned)(gk_preset_on(0) + 1) * 43U + (unsigned)(gk_preset_on(1) + 1) * 47U;
    sig = signature(sig, gk_f_name_now(), GK_NAME);
    sig = signature(sig, gk_card_song_now(), GK_CARD_FILE - 1U);
    for (unsigned r = first; r < first + 8U && r < rows; ++r) {
        unsigned i, k = gk_f_row(r, &i);
        const char *n = k == GK_ROW_CARD ? gk_card_name(kind, i) : k == GK_ROW_FLASH ? gk_f_flash_name(i) : NULL;
        sig = n ? signature(sig * 5U + k, n, GK_NAME) : sig * 3U + r;
    }
    if (showing) sig = signature(sig, gk_song_msg, strlen(gk_song_msg));
    if (!gk_body_changed(sig)) return;
    /* SAVE / LOAD and what; the pattern's slot, or how many there are on the card */
    text(4, 85, gk_f_load ? "LOAD" : "SAVE", 1, gk_f_load ? GREEN : AMBER, BACK);
    text(34, 85, whats[gk_f_what], 1, TEXT, BACK);
    char right[24] = "";
    if (gk_f_what == GK_F_PATTERN) { strcpy(right, gk_f_load ? "INTO " : "FROM "); strcat(right, where); }
    else if (gk_card_ready()) {
        char w[6];
        strcpy(right, "SD ");
        if (sel_k == GK_ROW_CARD) { gk_int(w, (int)sel_i + 1); strcat(right, w); strcat(right, "/"); }
        gk_int(w, (int)gk_card_count(kind)); strcat(right, w);
    }
    text(236 - 6U * (unsigned)strlen(right), 85, right, 1, gk_f_what == GK_F_PATTERN ? ACCENT : GREEN, BACK);
    /* the name: what's saved as (saving), or the one chosen (loading) */
    const char *big = gk_f_name_now();
    char chosen[GK_NAME + 1] = "";
    if (gk_f_load) {
        const char *n = sel_k == GK_ROW_CARD ? gk_card_name(kind, sel_i) : sel_k == GK_ROW_FLASH ? gk_f_flash_name(sel_i) :
                        sel_k == GK_ROW_NEW ? "NEW EMPTY SONG" : "";
        strncpy(chosen, n ? n : "", GK_NAME);
        big = chosen;
    }
    unsigned named = big[0] && big[0] != ' ';
    text(4, 96, named || naming ? big : gk_f_load ? "-" : "UNNAMED", 2, gk_f_load ? TEXT : named || naming ? ACCENT : DIM, BACK);
    if (naming) paint_fill(4 + gk_name_cur * 12U, 111, 10, 2, AMBER);
    /* the list, 8 at a time */
    for (unsigned k = 0; k < 8; ++k) {
        unsigned x = 4 + (k / 4U) * 118U, y = 116 + (k % 4U) * 23U, r = first + k, sel = r == gk_song_sel;
        uint16_t fill = sel ? PANEL : BACK;
        paint_fill(x, y, 114, 21, fill);
        if (r >= rows) continue;
        if (sel) paint_fill(x, y, 3, 21, AMBER);
        unsigned i, rk = gk_f_row(r, &i);
        char label[24] = "";
        uint16_t ink = TEXT;
        if (rk == GK_ROW_NEW) { strcpy(label, gk_f_what == GK_F_SONG ? "+ NEW SONG" : "+ NEW FILE"); ink = GREEN; }
        else if (rk == GK_ROW_CARD) {
            strncat(label, gk_card_name(kind, i), 17);
            unsigned now_on = gk_f_what == GK_F_SONG ? !strcmp(gk_card_file(kind, i), gk_card_song_now()) :
                              gk_f_what >= GK_F_BASS ? gk_preset_on(gk_f_what == GK_F_KIT) == (int)i : 0;
            if (now_on) ink = ACCENT;
        } else {
            const char *n = gk_f_flash_name(i);
            label[0] = gk_f_what == GK_F_SONG ? 'F' : 'U'; label[1] = (char)('1' + i); label[2] = ' '; label[3] = 0;
            strncat(label, n ? n : "EMPTY", 13);
            unsigned now_on = gk_f_what == GK_F_SONG ? i == gk_song_slot() : gk_user_on(gk_f_what == GK_F_KIT) == i + 1U;
            ink = !n ? DIM : now_on ? ACCENT : TEXT;
        }
        text(x + 8, y + 7, label, 1, ink, fill);
    }
    if (!rows) text(8, 123, gk_f_what == GK_F_PATTERN && !gk_card_ready() ? "PATTERNS ARE SAVED ON THE SD CARD" : "NOTHING SAVED YET", 1, DIM, BACK);
    /* saving: on an existing file or slot (K1) SAVE replaces it (asking first), on + NEW it's a new one */
    unsigned replace = sel_k == GK_ROW_CARD || (sel_k == GK_ROW_FLASH && gk_f_flash_name(sel_i));
    const char *line1 = gk_f_what == GK_F_PATTERN ?
                            (gk_f_load ? "PRESETS SLOT  SAVE: LOAD IT  OCT- EXIT" : replace ? "PRESETS SLOT  SAVE: REPLACE  OCT- EXIT" : "PRESETS SLOT  SAVE: AS NEW  OCT- EXIT") :
                        gk_f_load ? "SAVE: LOAD IT               OCT- EXIT" : replace ? "SAVE: REPLACE IT            OCT- EXIT" : "SAVE: SAVE AS NEW           OCT- EXIT";
    const char *line2 = gk_f_load ? "K1 LIST" : "K1 LIST  K2 <>  K3 ABC  K4 DEL/SPACE";
    uint16_t ink = DIM;
    static char ask[40];
    if (showing) { line1 = gk_song_msg; line2 = ""; ink = GREEN; }
    else if (confirm) {
        if (!gk_f_load) { strcpy(ask, "REPLACE "); strncat(ask, sel_k == GK_ROW_NEW ? big : sel_k == GK_ROW_CARD ? gk_card_name(kind, sel_i) : gk_f_flash_name(sel_i), GK_NAME); strcat(ask, "?"); }
        else if (gk_f_what == GK_F_PATTERN) { strcpy(ask, "REPLACE "); strcat(ask, where); strcat(ask, "?"); }
        else strcpy(ask, sel_k == GK_ROW_NEW ? "START A NEW EMPTY SONG?" : "LOAD? UNSAVED CHANGES ARE LOST");
        line1 = ask; line2 = "PRESS SAVE AGAIN"; ink = AMBER;
    }
    text(4, 212, line1, 1, ink, BACK);
    text(4, 226, line2, 1, ink == GREEN ? DIM : ink, BACK);
}
static __attribute__((noinline)) void gk_draw(void)
{
    struct gk_status s;
    gk_status_read(&s);
    if (gk_track_page >= 2) {
        /* The preset lists fill the screen: no header, no kit / bass lines. */
        gk_dy = 0; gk_foot = FM1_SCREEN_HEIGHT;
        gk_list_draw(&s, gk_track_page == 2);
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
    /* The bass keyboard, MIXER and DRUM GROUP + BASS pages: no header or progress bar either, they take the whole screen. */
    unsigned mix_full = !fx_full && !gk_song_page && !gk_glo_page && gk_track_page == 1 && gk_inst != 0;
    static unsigned was_full;
    if ((fx_full | mix_full) != was_full) { was_full = fx_full | mix_full; cache->header_cache = cache->middle_cache = ~0U; }
    fx_full |= mix_full;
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
    /* The keyboard and drum pages (HOME 2nd and 3rd press) show their own sound: only NEXT and the progress strip here. */
    unsigned inst = home && gk_track_page == 1;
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
              gk_user_on(0) * 1299709U + gk_user_on(1) * 15485863U + gk_sound_row(0) * 32452843U + gk_sound_row(1) * 49979687U +
              gk_card_generation() * 86028121U;
        mid = mid * 3U + home + inst;
        if (mid != cache->middle_cache && (!home || inst)) {
            /* Other pages (and the keyboard / drum pages): only NEXT (a queued slot) and the progress bar, rows 31-41. */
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
                gk_sound_line(kit, 1);
                if (on_808) strcat(kit, "*");   /* its samples are not on the FM1 */
                text(8, 38, "DR", 1, gk_track_sel ? DIM : AMBER, BACK);
                text(24, 36, kit, TEXT_MID, recent ? ACCENT : TEXT, BACK);
            }
            if (!home && next == GK_NONE) {
                /* other pages: no sound lines */
            } else if (home && (recent || next == GK_NONE)) {
                char bass[36] = "";
                gk_sound_line(bass, 0);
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
        gk_files_draw();
        return;
    }
    if (gk_rec_page) {
        /* REC page: the lane the keys play, the beat (or the count-in), four knobs. */
        struct gk_fx_view view; gk_rec_view(&view);
        unsigned lane = gk_rec_selected(), cnt = gke_count_left(), beat = s.playing ? (s.step / 12U) & 3U : 7U;
        char lv[8]; gk_click_text(lv);
        uint32_t sig = signature(0x5ecU + lane * 7U + cnt * 131U + beat * 977U + gk_rec_can_undo() * 13U + s.playing * 3U, view.value, sizeof view.value);
        sig = signature(sig, lv, sizeof lv);
        if (!gk_body_changed(sig)) return;
        text(8, 88, "LIVE REC", 2, TEXT, BACK);
        const char *st = s.playing ? "REC" : cnt ? "COUNT" : "READY";
        text(234 - 6 * (unsigned)strlen(st), 92, st, 1, s.playing ? 0xf800 : cnt ? AMBER : DIM, BACK);
        char line[24] = "LANE ";
        if (lane < GK_LANES) gk_int(line + 5, (int)lane + 1); else strcat(line, "BASS");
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
        if (!gk_body_changed(sig)) return;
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
        if (!gk_body_changed(sig)) return;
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
        text(20 + 12U * (unsigned)strlen(eng), 50, gk_sound_now(0), 1, GKL_GREY, BACK);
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
        unsigned pg = gk_mod_page, tg = gk_mod_target[pg] < gk_mod_targets(pg) ? gk_mod_tg(pg) : 0U;   /* LFO: the bass's FILTER, or its LFO */
        unsigned vpg = pg == GK_MOD_ENV && gk_env_part && tg < GK_LANES ? (unsigned)GK_MOD_ENV2 : pg;   /* a lane's 2nd ENV page */
        struct gk_fx_view view; gk_mod_view(vpg, tg, &view);
        const char *name = gk_mod_target_name(pg, tg);
        uint32_t sig = signature(0x3c1U + vpg * 977U + tg * 31U + (uint32_t)(uintptr_t)name * 7U, view.value, sizeof view.value);
        if (sig == cache->hint_cache) return;
        cache->hint_cache = sig;
        /* Full screen, InfeKt style: the title band, the target, the knobs in a box. */
        char title[32] = "";
        if (pg == GK_MOD_ENV || !tg) strcat(title, pg == GK_MOD_ENV ? "ENV " : "LFO ");   /* LFO BASS, FILTER */
        if (pg == GK_MOD_ENV && tg < GK_LANES) { char l[4]; gk_int(l, (int)tg + 1); strcat(title, l); strcat(title, " "); }
        strncat(title, name, 14);
        if (pg == GK_MOD_ENV && tg < GK_LANES) strcat(title, vpg == GK_MOD_ENV2 ? " 2/2" : " 1/2");
        unsigned d = gk_dy; gk_dy = 0;
        paint_fill(0, 40, 240, 200, BACK);
        gk_list_band(title, "");
        unsigned md = gk_bass_moog();   /* the Model D's names */
        text(8, 50, pg == GK_MOD_ENV ? (tg < GK_LANES ? "DRUM LANE" : tg > GK_LANES ? "FILTER CONTOUR" : md ? "LOUDNESS CONTOUR" : "BASS ENVELOPE")
                    : (tg ? "ANALOGUE LADDER" : md ? "MODULATION" : "BASS TRACK"), 2, ACCENT, BACK);
        float pos[4]; gk_mod_dials(vpg, tg, pos);
        if (pg == GK_MOD_ENV) {   /* ENV: its shape drawn, the knobs smaller under it */
            gk_env_graph(tg, 70, 76);
            gk_ik_small = 1; gk_ik_knobs(&view, pos, 152, vpg == GK_MOD_ENV2 ? 1U : 0U, 0); gk_ik_small = 0;   /* PITCH from the middle */
            text(4, 229, tg < GK_LANES ? "SEL LANE+PAGE PRESETS LANE ALGO BASS" : "ALGO DRUM/BASS  PRESETS LANE  HOME PADS", 1, GKL_GREY, BACK);
        } else {
            text(8, 72, "SELECT / PRESETS: FILTER, LFO", 1, GKL_GREY, BACK);
            gk_ik_knobs(&view, pos, 92, 0, 0);
            text(8, 229, "LFO: PADS   HOME: PADS", 1, GKL_GREY, BACK);
        }
        gk_dy = d;
        return;
    }
    if (gk_track_page == 1) { if (gk_inst == 3) gk_bus_draw(); else if (gk_inst == 2) gk_mix_draw(&s); else gk_inst_draw(&s); return; }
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
static void draw_page_body(void)
{
    unsigned visible = boot_active ? STARTUP : GK_PERF;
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
    }
    if (visible == STARTUP) { boot_draw(); return; }
    if (!paint_rendering) leds(&frame_view);
    gk_draw();
}
static void draw_page(void)
{
    gk_dy = 0;
    draw_page_body();
    gk_dy = 0;   /* only the GK body moves */
    if (boot_active || (paint_rendering && paint_top >= 30)) return;
    /* ARP held: the bar fills until its page opens (0.6 s). */
    unsigned width = arp_down && !arp_long ? (unsigned)clamp((int)(frame_time - arp_ms), 0, 600) * 224U / 600U : 0;
    if (cache->hold_cache == width) return;
    unsigned had = cache->hold_cache && cache->hold_cache != ~0U;   /* a bar was drawn */
    cache->hold_cache = width;
    if (width) { paint_fill(8, 27, 224, 2, BACK); paint_fill(8, 27, width, 2, ACCENT); }
    else if (had) cache->shown_page = ~0U;   /* the bar let go early: the page drawn again (no black line over a title band) */
}
static void draw(void)
{
    frame_time = fm1_millis();
    if (boot_active) {
        boot_phase = (frame_time - boot_started) / 120U;
        if (boot_phase > 8) boot_phase = 8;
    }
    groove_get_view(track, 0, &frame_view);
    /* Merge new damage with unfinished bands. Input can replace a pending
     * frame; no stale queue of old encoder positions needs to be displayed. */
    paint_priority = 0;
    cache = &saved_cache;
    ++gk_draw_seq;
    draw_page();
}
static void paint_flush(void)
{
    uint32_t started = fm1_millis();
    paint_rendering = 1;
    cache = &band_cache;
    for (unsigned visited = 0; visited < PAINT_BANDS; ++visited) {
        gk_bass_sd_poll();   /* between bands too: a playing set's next 60 ms in time (40 ms in RAM ahead) */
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
        draw_page();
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
/* Groove Keystone is the whole instrument: every page the framework would
 * open (a preset load, emergency stop, the workbench's shortcuts) becomes a
 * GK page. The step editor is the GK SEQ page, effects the GK FX pages,
 * everything else the pads. */
static void gk_steps_redirect(void)
{
    if (page == GK_PERF || page == STARTUP) return;
    unsigned fx = page == EFFECTS, seq = page == STEPS || page == STEP_EDIT || page == RHYTHM;
    page = GK_PERF;
    gk_seq_page = gk_song_page = gk_seq_curmode = gk_glo_page = gk_arp_page = gk_rec_page = 0;
    memset(cache->tile_cache, 0xff, sizeof cache->tile_cache);
    cache->hint_cache = ~0U; cache->middle_cache = ~0U; cache->shown_page = ~0U; cache->header_cache = ~0U;
    if (!fx && !seq) { gk_fx_page = 0; return; }
    struct gk_status st; gk_status_read(&st);
    if (!st.active) { gk_enter(); gk_status_read(&st); }
    if (fx) { gk_fx_goto(1); return; }
    gk_seq_page = 1; gk_fx_page = 0;
    if (st.slot < GK_SLOTS && st.scene < GK_SCENES) gk_seq_sel = st.scene * GK_SLOTS + st.slot;
    if (track == GK_BASS_TRACK) gk_seq_row = GK_LANES;
    else if (gk_seq_row >= GK_LANES) gk_seq_row = 0;
    gk_seq_keys = 0; gk_seq_cursor = -1;
}
void groove_screen_init(void)
{
    track = 0;
    gk_guard_stage(GKG_SCREEN_INIT);
    gk_init(); gk_guard_stage(GKG_GK_INIT_DONE); page = GK_PERF; gk_home_down = gk_home_used = 0; gk_fx_page = gk_song_page = gk_seq_page = gk_glo_page = gk_arp_page = gk_rec_page = 0;
    previous_buttons = previous_keys = blocked_keys = retry_reset = 0;
    ble_was_linked = 0;
    arp_down = arp_long = 0;
    cache->shown_page = ~0U;
    led_cache = button_led_cache = 0;
    memset(paint_left, FM1_SCREEN_WIDTH, sizeof paint_left);
    memset(paint_right, 0, sizeof paint_right);
    paint_next = paint_rendering = paint_priority = 0;
    fm1_controls_init();
    for (unsigned key = 0; key < 41; ++key) fm1_led_set(key, 0);
    fm1_screen_init();
    gk_guard_stage(GKG_LCD_INIT_DONE);
    boot_started = fm1_millis();
    boot_active = 1;
    draw();
    paint_flush();
    frame_ms = fm1_millis();
    groove_tracks_release();   /* (again: nothing in the init may have turned one on) */
    gk_guard_stage(GKG_SCREEN_INIT_DONE);
}
void groove_screen_tap(uint32_t now)
{
    unsigned external;
    gk_tempo_display(&external);
    int bpm = external ? -1 : groove_tempo_tap(now);   /* the tempo shows on the page; nothing to tap to under MIDI clock */
    if (bpm > 0) gk_tempo_edit(bpm - (int)gk_tempo());
}
static int apply_controls(const struct fm1_controls *controls, uint32_t now)
{
    uint32_t pressed = controls->buttons & ~previous_buttons;
    uint32_t old_keys = previous_keys, key_down = controls->keys & ~old_keys;
    previous_buttons = controls->buttons;
    previous_keys = controls->keys;
    blocked_keys &= controls->keys;
    if (retry_reset) {
        blocked_keys = controls->keys;
        if (!post(0xff, 0, 0, 1))
            return 0;
        retry_reset = 0;
    }
    unsigned arp_tap = arp_down && !(controls->buttons & BUTTON(ARP)) && !arp_long;
    if (!(controls->buttons & BUTTON(ARP))) arp_down = arp_long = 0;
    if (pressed & BUTTON(ARP)) {
        arp_down = 1; arp_long = 0; arp_ms = now;
    }
    /* Emergency stop (HOME+PLAY): every note and the transport off; the page stays. */
    if ((controls->buttons & (BUTTON(HOME) | BUTTON(PLAY))) ==
            (BUTTON(HOME) | BUTTON(PLAY)) && (pressed & (BUTTON(HOME) | BUTTON(PLAY)))) {
        blocked_keys |= controls->keys;
        if (!post(0xff, 0, 0, 1)) return 0;
        gk_home_used = 1;
        return 1;
    }
    /* Tap tempo: hold HOME and tap SEQ. */
    if ((pressed & BUTTON(SEQ)) && (controls->buttons & BUTTON(HOME))) {
        gk_home_used = 1;
        groove_screen_tap(now);
        return 1;
    }
    if (pressed & BUTTON(HOME)) { gk_home_down = 1; gk_home_used = 0; gk_home_ms = now; }
    if (!(controls->buttons & BUTTON(HOME))) gk_home_down = 0;
    if (gk_home_down && (controls->buttons != BUTTON(HOME) || encoder_active(controls->encoders)))
        gk_home_used = 1;
    {
        /* The SEQ page loops the slot being played (no intro / fill / outro rules). */
        static unsigned gk_looping;
        unsigned want = page == GK_PERF && gk_seq_page;
        if (want != gk_looping) { gk_looping = want; gke_loop(want); }
        if (gk_peek) {
            if (gk_track_page < 2 || page != GK_PERF) gk_peek = 0;                 /* left for another page */
            else if (pressed || controls->keys != previous_keys || encoder_active(controls->encoders)) gk_peek_ms = now;
            else if (now - gk_peek_ms >= 1500U) {   /* a sound chosen: back to the page it was opened on */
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
        /* SAVE / LOAD: OCT+ is OK (a step on); OCT- (or HOME) back to the page it was opened on; SEL SAVE <> LOAD on
         * the first step; SAVE a step on, then does it. */
        if (gk_song_page) {
            unsigned exit = (pressed & BUTTON(OCT_DOWN)) || ((pressed & BUTTON(HOME)) && controls->buttons == BUTTON(HOME));
            if (exit) { gk_home_used = 1; gk_files_close(); goto controls_done; }
            if ((pressed & BUTTON(OCT_UP)) || ((pressed & BUTTON(SAVE)) && gk_f_step < 2 && !(controls->buttons & BUTTON(HOME)))) {
                gk_f_go(1); goto controls_done;
            }
            if (pressed & BUTTON(SCL)) { if (!gk_f_step) gk_f_set(!gk_f_load, gk_f_what); goto controls_done; }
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
        if ((pressed & BUTTON(SAVE)) && gk_glo_page == GK_GLO_BT + 1U && !(controls->buttons & BUTTON(HOME))) {
            gk_global_save(GK_GLO_BT);   /* BLUETOOTH HOST: scan, connect or disconnect */
            cache->hint_cache = ~0U;
            goto controls_done;
        }
        if ((pressed & BUTTON(SAVE)) && !(controls->buttons & BUTTON(HOME))) {
            if (!gk_song_page) gk_files_open(); else gk_files_do(now);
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
            goto controls_done;
        }
        if ((pressed & BUTTON(FX)) || ((pressed & BUTTON(SCL)) && !gk_seq_page) ||
            ((pressed & BUTTON(HOME)) && controls->buttons == BUTTON(HOME) && (gk_fx_page || gk_song_page || gk_seq_page || gk_mod_page || gk_sends_page || gk_osc_page || gk_glo_page || gk_arp_page))) {
            /* FX: the REVERB page, again: the pads (SELECT / OCT step its pages, ALGORITHM its effects).
             * SEL (not on the SEQ page, where it is the cursor): DRUMS EQ LOWS > EQ HIGHS > HI CUT > COMP >
             * the same for the BASS > pads. HOME on an FX, SEL or SONG page: pads. */
            unsigned next = 0;
            if (pressed & BUTTON(FX))
                next = !gk_song_page && gk_fx_page && gk_fx_page <= GK_FX_MAIN ? 0U : 1U;                /* FX: REVERB .. DRIVE, again: out */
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
        if ((pressed & BUTTON(HOME)) && controls->buttons == BUTTON(HOME)) {
            /* HOME on the pads: the TRACKS view, and back. */
            gk_home_used = 1;
            if (gk_peek && gk_track_page >= 2) gk_track_page = gk_peek_ret;   /* HOME on a list: back under it */
            else if (!gk_track_page) { gk_track_page = 1; gk_inst = 1; }        /* pads > the bass keyboard > the drums > the MIXER > DRUM GROUP + BASS > pads */
            else if (gk_track_page == 1 && gk_inst == 1) gk_inst = 0;
            else if (gk_track_page == 1 && gk_inst == 0) gk_inst = 2;
            else if (gk_track_page == 1 && gk_inst == 2) gk_inst = 3;
            else gk_track_page = 0;
            gk_peek = 0;
            cache->title_cache = ~0U; cache->middle_cache = ~0U;
            memset(cache->tile_cache, 0xff, sizeof cache->tile_cache); cache->hint_cache = ~0U;
            if (!paint_rendering) (void)gke_hits_take();
            goto controls_done;
        }
        if ((pressed & (BUTTON(ENV) | BUTTON(LFO))) && !gk_seq_page) {
            /* ENV / LFO: their page (the SEQ page uses them to choose the slot). Again: the pads. */
            unsigned want = (pressed & BUTTON(ENV)) ? GK_MOD_ENV : GK_MOD_LFO;
            gk_mod_page = gk_mod_page == want ? 0U : want; gk_env_part = 0;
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
                    if (down & (1U << white_keys[i])) {
                        unsigned l = gk_key_lane[i];   /* keys 1-16: the standard layout */
                        if (gk_on_mixer()) gk_mix_sel = l;   /* MIXER: the key's lane selected */
                        gke_drum_hit(l, 100U); if (gk_rec_page) gk_rec_drum(l, 100U);
                        gk_cell_ms[l] = now | 1U; gk_lane_key_ms[l] = now | 1U;
                    }
                for (unsigned i = 0; i < 16; ++i)   /* a lane's keys all let go: its hit's RELEASE */
                    if (up & (1U << white_keys[i])) {
                        unsigned l = gk_key_lane[i], held = 0;
                        for (unsigned j = 0; j < 16; ++j) if (gk_key_lane[j] == l && (controls->keys & (1U << white_keys[j]))) held = 1;
                        if (!held) gke_drum_release(l);
                    }
            }
        }
        if (gk_song_page) { gk_files_knobs(e, now); goto controls_done; }   /* SAVE / LOAD: every knob its own */
        if (e[0] && !gk_fx_page && !gk_mod_page && !gk_osc_page && !(gk_track_page == 1 && gk_inst >= 2)) gk_tempo_edit(e[0]);   /* (the two mixer pages: the track) */                       /* SELECT: tempo (on the FX pages: the page) */
        int oct_step = !!(pressed & BUTTON(OCT_DOWN)) - !!(pressed & BUTTON(OCT_UP));   /* OCT: down / up a row */
        unsigned gk_tracks_here = gk_track_page && !gk_fx_page && !gk_song_page;
        unsigned gk_home_here = gk_tracks_here || gk_on_pads();
        if (gk_tracks_here && gk_on_mixer()) {
            /* MIXER: SELECT the track (left / right, on to the other page), K1 its level, K2 its pan, K3 its reverb send,
             * K4 its drive send. */
            if (e[0]) {
                int m = (int)gk_mix_sel + (e[0] > 0 ? 1 : -1);
                gk_mix_sel = m < 0 ? 0U : m > (int)GK_LANES - 1 ? GK_LANES - 1U : (unsigned)m;
            }
            for (unsigned k = 0; k < 4; ++k) if (e[2 + k]) gk_mix_edit(gk_mix_sel, k, e[2 + k]);
            goto controls_done;
        }
        if (gk_tracks_here && gk_track_page == 1 && gk_inst == 3) {
            /* DRUM GROUP + BASS: SELECT the track (left / right), K1 its volume; the bass's K2 chorus send, K3 drive send. */
            if (e[0]) gk_bus_sel = e[0] > 0 ? 1U : 0U;
            if (e[2]) gk_track_edit(gk_bus_sel, 0, e[2]);
            if (gk_bus_sel == 1) {
                if (e[3]) gk_send_edit(GKE_FX_CHORUS, GK_LANES, e[3]);
                if (e[4]) gk_send_edit(GKE_FX_DIST, GK_LANES, e[4]);
            }
            goto controls_done;
        }
        if (gk_home_here) {
            /* HOME pages: ALGORITHM the drum kit, PRESETS the bass preset (each also selects
             * its track for K3); OCT on pages 2-4 transposes the bass keyboard. */
            /* PRESETS on the keyboard / drum page: the list of its sounds (a turn more: the next sound), and on that list
             * the next sound; the list goes back to the page a moment after the last turn. Elsewhere: the bass preset. */
            int pre = e[6];
            if (pre && (gk_track_page == 1 || (gk_peek && gk_peek_ret == 1 && gk_track_page >= 2))) {
                if (gk_track_page == 1) {
                    gk_peek_ret = 1; gk_peek = 1;
                    gk_track_page = gk_inst ? 3U : 2U; gk_list_bass = gk_inst;
                    cache->title_cache = ~0U; cache->middle_cache = ~0U;
                    memset(cache->tile_cache, 0xff, sizeof cache->tile_cache); cache->hint_cache = ~0U;
                } else { gk_sound_step(gk_track_page == 2, pre); gk_track_sel = gk_track_page == 2 ? 0U : 1U; }
                gk_peek_ms = now; pre = 0;
            }
            if (e[1]) { gk_sound_step(1, e[1]); gk_track_sel = 0; }
            if (pre) { gk_sound_step(0, pre); gk_track_sel = 1; }
            if (e[1] || pre) {
                /* The list of what they choose pops up (drum kits / bass presets). */
                unsigned want = pre ? 3U : 2U;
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
            if (e[0] && gk_mod_page == GK_MOD_ENV && *t <= GK_LANES) {
                /* ENV: SELECT walks each lane's 2 pages in turn (KICK 1/2, KICK 2/2, SNARE 1/2 ...), then the BASS. */
                int v = (*t < GK_LANES ? (int)(*t * 2U + gk_env_part) : 2 * GK_LANES) + e[0];
                if (v < 0) v = 0;
                if (v >= 2 * GK_LANES) { *t = GK_LANES + (unsigned)(v - 2 * GK_LANES); if (*t >= n) *t = n - 1U; gk_env_part = 0; }
                else { *t = (unsigned)v / 2U; gk_env_part = (unsigned)v & 1U; }
            } else if (e[0]) { int v = (int)*t + e[0]; *t = (unsigned)(v < 0 ? 0 : v >= (int)n ? (int)n - 1 : v); }
            if (gk_mod_page == GK_MOD_LFO && e[6]) { int v = (int)*t + e[6]; *t = (unsigned)(v < 0 ? 0 : v >= (int)n ? (int)n - 1 : v); }   /* PRESETS: LFO, FILTER */
            if (gk_mod_page == GK_MOD_ENV) {
                /* ENV: ALGORITHM right the bass, left back to the drum lane; PRESETS the lanes 1-8. */
                static unsigned lane;
                if (*t < GK_LANES) lane = *t;
                if (e[1]) *t = e[1] > 0 ? (*t >= GK_LANES && n > GK_LANES + 1U ? GK_LANES + 1U : GK_LANES) : (*t > GK_LANES ? GK_LANES : lane);   /* (MOOG: then its FILTER contour) */
                if (e[6]) { int v = (int)lane + e[6]; *t = lane = (unsigned)(v < 0 ? 0 : v >= GK_LANES ? GK_LANES - 1 : v); }
            }
            if (*t >= n) *t = 0;
            unsigned tg = gk_mod_tg(gk_mod_page), vpg = gk_mod_page == GK_MOD_ENV && gk_env_part && tg < GK_LANES ? (unsigned)GK_MOD_ENV2 : gk_mod_page;
            for (unsigned k = 0; k < 4; ++k) if (e[2 + k]) gk_mod_knob(vpg, tg, k, e[2 + k]);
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
                /* SELECT / OCT: the pages of this block in turn (FX: REVERB .. DIST;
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
                /* SENDS page: K1-K4 the sends of its 4 lanes (bass page: K1 the bass send, K4 the FX return);
                 * the reverb's hat and cymbal lanes have none). */
                for (unsigned k = 0; k < 4; ++k) {
                    if (!e[2 + k]) continue;
                    if (gk_sends_part < 2) gk_send_edit(gk_sends_page - 1U, gk_sends_bank + gk_sends_part * 4U + k, e[2 + k]);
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
            /* The keyboard / drum page: K1 level, K2 pan, K3 the sound (the bass preset / the kit). */
            for (unsigned k = 0; k < 3; ++k) if (e[2 + k]) gk_track_edit(gk_inst, k, e[2 + k]);
            goto controls_done;
        }
        if (e[2]) gk_track_knob(0, e[2]);                                   /* K1: drum level */
        if (e[3]) gk_track_knob(1, e[3]);                                   /* K2: bass level */
        if (e[4]) gk_sound_step(gk_track_sel ? 0U : 1U, e[4]);              /* K3: the selected track's sound */
        if (e[5]) gk_swing_edit(e[5]);                                      /* K4: swing */
        goto controls_done;
    }
controls_done:
    gk_steps_redirect();
    {
        /* The full-screen preset lists (and their save view): the whole screen again on the way in and out. */
        static unsigned gk_full_seen;
        unsigned full = gk_track_page >= 2 ? 1U : gk_fx_page || gk_sends_page || gk_mod_page || gk_osc_page ? 3U : 0U;
        if (full != gk_full_seen) { gk_full_seen = full; cache->shown_page = ~0U; }
    }
    return 1;
}

void groove_screen_control(void)
{
    struct fm1_controls controls;
    fm1_controls_read(&controls);
    uint32_t now = fm1_millis();
    gk_guard_poll(now);
    if (!boot_active) { gk_steps_redirect(); gk_enter(); }
    gk_poll(now);
    unsigned master_changed = groove_master_update(controls.knob);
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
    unsigned linked = ble.state == FM1_BLE_CONNECTED || ble.state == FM1_BLE_READY ||
                      ble.state == FM1_BLE_DISCOVERING;
    if (ble_was_linked && !linked)
        retry_reset = 1;
    ble_was_linked = linked;
    unsigned old_page = page;
    if (!apply_controls(&controls, now))
        return;
#if GK_SD
    /* An m-card's check, once the logo is gone: the card started, a test file written and read back
     * (gk_sd.h). Blocks this pass for about a second; the audio runs on. */
    static unsigned sd_checked;
    if (!boot_active && !sd_checked) {
        gk_sd_report_t sd;
        char sd_line[40];
        sd_checked = 1;
        gk_sd_check(&sd, sd_line, sizeof sd_line);
        now = fm1_millis();
        input_changed = 1;
    }
    gk_bass_sd_poll();   /* the sampled bass's set, and the sound its notes play next (board/bass_sd.c) */
#endif
    /* Input changes do not wait for the animation timer. LCD work is bounded
     * separately and continues on later polls, even between animation frames. */
    if (now - frame_ms >= 33U || page != old_page || input_changed || saved_cache.shown_page == ~0U) {
        frame_ms = now;
        draw();
    }
    paint_flush();
}

void groove_screen_mmc(unsigned command)
{
    unsigned transport = command == 1 || command == 9 ? 0xfc :
                         command == 2 || command == 3 || command == 6 ? 0xfb : 0;
    if (transport) (void)post((uint8_t)transport, 0, 0, 1);
}
#ifdef FM1_HOST_TEST
/* The browser's page shortcuts: the step editor opens SEQ, effects open FX, anything else the pads. */
int groove_screen_open(unsigned target)
{
    if (target > ARP_EDIT) return -1;
    boot_active = 0;
    page = target;
    cache->shown_page = ~0U;
    gk_steps_redirect();
    return 0;
}
/* Read-only panel state for the browser simulator. */
void groove_screen_snapshot(uint8_t state[8])
{
    memset(state, 0, 8);
    state[0] = (uint8_t)track;
    state[1] = (uint8_t)page;
    state[7] = 24;
}
#endif

/* FM1 algorithm layout drawn with bounded RGB565 primitives. */

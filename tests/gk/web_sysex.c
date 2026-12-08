/* SPDX-License-Identifier: GPL-3.0-only WITH GPL-3.0-linking-exception */
/* Groove Keystone host test (tests/gk/run.sh): gk.c included whole, so its static functions are reachable.
 * The firmware receiving what the GK web app sends (web_sysex.h, made by web.mjs from groove-keystone.html):
 * the 16-lane settings in 0E parts, the 8-lane settings (older app: 0B), a pattern with hits on lanes 9-16. */
#include GKC
#include <stdio.h>
#include <math.h>
#include "web_sysex.h"
#define T(c) do { if (!(c)) { printf("FAIL %d: %s\n", __LINE__, #c); fails++; } } while (0)
static void feed(const uint8_t *m, unsigned n) { incoming.length = 0; gk_sysex_receive(m, n); sysex_poll(); }
/* each value of the app's list: dropped (the delay's settings: the GK firmware has no delay), or its range */
struct range { unsigned i; uint8_t drop[GK_FIELDS_MAX]; int32_t lo[GK_FIELDS_MAX], hi[GK_FIELDS_MAX]; };
static void range_fn(void *c, const struct gke_field *f)
{
    struct range *r = c;
    if (r->i < GK_FIELDS_MAX) {
        r->drop[r->i] = (uint8_t)gke_field_is_dropped(&snd, f->p);
        r->lo[r->i] = f->kind == GKE_FIELD_U8 || f->kind == GKE_FIELD_I8 ? INT32_MIN : (int32_t)lrintf(f->lo * (float)f->scale);
        r->hi[r->i] = f->kind == GKE_FIELD_U8 || f->kind == GKE_FIELD_I8 ? INT32_MAX : (int32_t)lrintf(f->hi * (float)f->scale);
    }
    ++r->i;
}
static struct range rg;
/* the firmware's settings, as the app's list of values, against what was sent: the same (off by 1 at most: rounding),
 * a value out of its range at its nearest end, a dropped one kept as it was */
static unsigned differ(const int32_t *want, unsigned n, unsigned lanes, const int32_t *before)
{
    unsigned o = gke_fields_lanes(lanes); rg.i = 0; (void)gke_fields_v3(&snd, range_fn, &rg); gke_fields_lanes(o);
    stage_current_lanes(1, lanes);
    if (staged_count != n) { printf("  %u values, sent %u\n", staged_count, n); return n; }
    unsigned bad = 0;
    for (unsigned i = 0; i < n; ++i) {
        int32_t w = rg.drop[i] ? before[i] : want[i] < rg.lo[i] ? rg.lo[i] : want[i] > rg.hi[i] ? rg.hi[i] : want[i];
        if (staged[i] - w > 1 || w - staged[i] > 1) { if (++bad <= 5) printf("  value %u: sent %d, firmware %d\n", i, want[i], staged[i]); }
    }
    return bad;
}
static int32_t new16[GK_FIELDS_MAX], new8[GK_FIELDS_MAX];
static int32_t keep[GK_FIELDS_MAX];
int main(void)
{
    int fails = 0;
    gk_init();
    stage_current_lanes(1, GK_LANES); memcpy(new16, staged, sizeof new16);       /* (a new song's: the dropped values stay these) */
    stage_current_lanes(1, GK_LANES_OLD); memcpy(new8, staged, sizeof new8);
    T(web_fields(GK_LANES) == N16 && web_fields(GK_LANES_OLD) == N8);
    /* 16 lanes in parts: one ACK, after the last */
    unsigned parts = sizeof m16_n / sizeof m16_n[0];
    last_ack = 255;
    for (unsigned i = 0; i < parts; ++i) { feed(m16[i], m16_n[i]); if (i + 1 < parts) T(last_ack == 255); }
    T(last_ack == 0);
    T(differ(v16, N16, GK_LANES, new16) == 0);
    for (unsigned l = 8; l < 16; ++l) {
        const struct gke_lane *L = &snd.lane[l];
        T(L->snd == (unsigned)lanes9[l - 8][0]);
        T(L->level - lanes9[l - 8][1] < 0.001f && lanes9[l - 8][1] - L->level < 0.001f);
        T(L->pan - lanes9[l - 8][2] < 0.001f && lanes9[l - 8][2] - L->pan < 0.001f);
    }
    /* parts out of order: refused (status 2), nothing changed */
    memcpy(keep, staged, sizeof keep);
    last_ack = 255; feed(m16[0], m16_n[0]); feed(m16[2], m16_n[2]); T(last_ack == 2);
    T(differ(keep, N16, GK_LANES, keep) == 0);
    /* a part with a bad checksum: dropped, and the rest no longer completes */
    { static uint8_t m[1100]; memcpy(m, m16[1], m16_n[1]); m[m16_n[1] - 2] ^= 1;
      last_ack = 255; feed(m16[0], m16_n[0]); feed(m, m16_n[1]); for (unsigned i = 2; i < parts; ++i) feed(m16[i], m16_n[i]);
      T(last_ack == 2 || last_ack == 255); T(differ(keep, N16, GK_LANES, keep) == 0); }
    /* the app sending 8 lanes: lanes 1-8 as sent, 9-16 as a new song's */
    last_ack = 255; feed(m8[0], m8_n[0]); T(last_ack == 0);
    T(differ(v8, N8, GK_LANES_OLD, new8) == 0);
    { static struct gke_sound d; d = snd; for (unsigned l = GK_LANES_OLD; l < GK_LANES; ++l) gke_lane_defaults(&d, l);
      T(!memcmp(&d.lane[GK_LANES_OLD], &snd.lane[GK_LANES_OLD], sizeof d.lane[0] * (GK_LANES - GK_LANES_OLD))); }
    /* asked for (0C 16): 16 lanes back */
    stage_current_lanes(1, GK_LANES); T(staged_count == N16);
    /* a pattern with hits on lanes 1, 9, 14 and 16 */
    last_ack = 255;
    for (unsigned i = 0; i < sizeof pm_n / sizeof pm_n[0]; ++i) feed(pm[i], pm_n[i]);
    T(last_ack == 0);
    const struct gk_pattern *p = &store[0][PSLOT];
    for (unsigned h = 0; h < sizeof hits / sizeof hits[0]; ++h) {
        int c = gk_tick_cell(gk_step_tick(p->grid, hits[h][1]));
        T(c >= 0 && (p->drum[c] >> hits[h][0] & 1U));
    }
    unsigned cells = 0; for (unsigned c = 0; c < GK_STEPS; ++c) cells += __builtin_popcount(p->drum[c]);
    T(cells == sizeof hits / sizeof hits[0]);
    printf(fails ? "web SysEx: %d FAILED\n" : "web SysEx: %u parts, %u values, pattern on lanes 9-16: ok\n", fails ? fails : (int)parts, N16);
    return fails != 0;
}

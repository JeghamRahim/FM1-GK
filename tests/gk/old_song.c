/* SPDX-License-Identifier: GPL-3.0-only WITH GPL-3.0-linking-exception */
/* Groove Keystone host test (tests/gk/run.sh): gk.c included whole, so its static functions are reachable. */
/* A song saved by the firmware before 16 lanes (old_song.bin.gz: a Flash image with a GKS3 song) read into 16 lanes,
 * saved as GKS5 and read back; lanes 9-16's hits and settings kept; old 8-lane user kit presets. */
#include GKC
#include <stdio.h>
extern uint8_t flash[1 << 20];
#define T(c) do { if (!(c)) { printf("FAIL %d: %s\n", __LINE__, #c); fails++; } } while (0)
static int32_t a[GK_FIELDS_MAX], b[GK_FIELDS_MAX]; static unsigned na, nb;
static void grab(int32_t *d, unsigned *n) { stage_current(); memcpy(d, staged, sizeof staged); *n = staged_count; }
int main(int argc, char **argv) { int fails = 0;
 FILE *f = fopen(argv[1], "rb"); if (!f || fread(flash, 1, sizeof flash, f) != sizeof flash) { printf("no image\n"); return 1; } fclose(f);
 /* the old image: GKS3 at 0x3f000 (8 lanes, the delay's settings) */
 uint32_t at = 0x3f000; struct gk_record r; memcpy(&r, flash + at, sizeof r);
 T(r.magic == GK_MAGIC3);
 const uint8_t *body = flash + at + sizeof r + GK_NAME + 3;
 unsigned count = body[0] | body[1] << 8; const uint8_t *raw = body + 2;
 gk_init(); storage_load();
 T(storage_bank == (0x3f000 - GROOVE_GK_OFFSET) / GK_BANK_BYTES);
 /* the song as 8 lanes in the old order again = the image's fields */
 unsigned o = gke_fields_lanes(GK_LANES_OLD); struct fields_io io = {0};
 unsigned n8 = gke_fields_v3(&snd, fields_save, &io); gke_fields_lanes(o);
 unsigned same = 0, diff = 0;
 for (unsigned i = 0; i < n8 && i < count; ++i) { int32_t v; memcpy(&v, raw + 4 * i, 4); if (v == staged[i]) ++same; else { ++diff; if (diff < 6) printf("  field %u: image %d now %d\n", i, v, staged[i]); } }
 printf("old song: %u of %u fields as the image has them\n", same, n8);
 T(diff == 7);   /* (as the code before 16 lanes reads it: 7 values clamped or set by it) */
 /* its GLOB block read (it follows the fields) */
 for (unsigned i = n8; i + 1 < count; ++i) { uint32_t m; memcpy(&m, raw + 4 * i, 4); if (m == GLOB_MAGIC) { uint32_t k; memcpy(&k, raw + 4 * i + 4, 4);
   for (unsigned g = 0; g < k && g < GLOB_N; ++g) { int32_t v; memcpy(&v, raw + 4 * (i + 2 + g), 4); if (g != 9 && glob_get(g) != v) { printf("  GLOB %u: %d vs %d\n", g, v, glob_get(g)); fails++; } } break; } }
 /* lanes 9-16 as a new song's with the song's kit */
 static struct gke_sound d; d = snd; for (unsigned l = GK_LANES_OLD; l < GK_LANES; ++l) gke_lane_defaults(&d, l);
 T(!memcmp(&d.lane[GK_LANES_OLD], &snd.lane[GK_LANES_OLD], sizeof d.lane[0] * (GK_LANES - GK_LANES_OLD)));
 printf("  kit %s, lane 9 %s, lane 16 %s\n", gk_kit_name(snd.kit), gk_mod_target_name(GK_MOD_ENV, 8), gk_mod_target_name(GK_MOD_ENV, 15));
 /* old patterns kept */
 unsigned hits = 0; for (unsigned s = 0; s < GK_SCENES * GK_SLOTS; ++s) for (unsigned c = 0; c < GK_STEPS; ++c) hits += (&store[0][0])[s].drum[c] != 0;
 printf("  %u drum cells in the old song (none, as before)\n", hits);
 /* saved: GKS5; loaded back the same */
 grab(a, &na);
 io.i = 0; (void)io;
 storage_save(); T(storage_state == 0);
 uint32_t at5 = GROOVE_GK_OFFSET + storage_bank * GK_BANK_BYTES; memcpy(&r, flash + at5, sizeof r);
 T(r.magic == GK_MAGIC5);
 static struct gk_pattern keep[GK_SCENES][GK_SLOTS]; memcpy(keep, store, sizeof keep);
 gk_init(); storage_load(); grab(b, &nb);
 T(na == nb && !memcmp(a, b, na * 4) && !memcmp(keep, store, sizeof keep));
 printf("  GKS3 %u bytes -> GKS5 %u bytes\n", (unsigned)((struct gk_record *)(flash + at))->bytes, (unsigned)r.bytes);
 /* lanes 9-16: hits and settings kept */
 store[0][1].drum[7] = 0x8101; store[0][1].dvel[7] = 90; store[1][11].drum[0] = 0xff00;
 snd.lane[12].level = 0.3f; snd.lane[15].snd = 3; snd.lane[9].comp.on = 1; snd.lane[13].send[0] = 0.5f; snd.lane[10].pan = -0.6f;
 grab(a, &na); memcpy(keep, store, sizeof keep);
 storage_save(); T(storage_state == 0);
 gk_init(); storage_load(); grab(b, &nb);
 T(na == nb && !memcmp(a, b, na * 4) && !memcmp(keep, store, sizeof keep));
 T(store[0][1].drum[7] == 0x8101 && store[1][11].drum[0] == 0xff00 && snd.lane[15].snd == 3 && snd.lane[9].comp.on == 1);
 T(snd.lane[12].level > 0.299f && snd.lane[12].level < 0.301f && snd.lane[10].pan < -0.599f);
 /* a full song: notes on every lane until it won't fit */
 unsigned cells = 0;
 for (unsigned s = 0; s < GK_SCENES * GK_SLOTS; ++s) { struct gk_pattern *p = &store[0][0] + s; p->bars = 1; p->grid = 0; }
 for (unsigned s = 0; s < GK_SCENES * GK_SLOTS && song_fits(); ++s) for (unsigned c = 0; c < 32 && song_fits(); c += 2) { (&store[0][0])[s].drum[c] = 0xffff; ++cells; }
 printf("  a song holds %u drum cells of 16 hits (%u hits)\n", cells - 1, (cells - 1) * 16);
 /* the old user presets (GKUP): 8 lanes, lanes 9-16 as a new song's */
 user_loaded = 0; user_load();
 int u = -1; for (unsigned i = 0; i < GK_USER; ++i) if (ubank.kit[i].used) { u = (int)i; break; }
 printf("  user kit %d\n", u);
 if (u >= 0) {
   snd.lane[12].level = 0.1f; T(user_apply(1, (unsigned)u) == 0);
   d = snd; for (unsigned l = GK_LANES_OLD; l < GK_LANES; ++l) gke_lane_defaults(&d, l);
   T(!memcmp(&d.lane[GK_LANES_OLD], &snd.lane[GK_LANES_OLD], sizeof d.lane[0] * (GK_LANES - GK_LANES_OLD)));
   /* saved again (GKU2): lanes 1-8 the same */
   static struct gke_lane l8[GK_LANES_OLD]; memcpy(l8, snd.lane, sizeof l8);
   T(gk_user_save(1, (unsigned)u, "K") == 0); user_loaded = 0; snd.lane[3].level = 0.01f; T(user_apply(1, (unsigned)u) == 0);
   unsigned ok = 1; for (unsigned l = 0; l < GK_LANES_OLD; ++l) ok &= snd.lane[l].snd == l8[l].snd && snd.lane[l].level - l8[l].level < 0.001f && l8[l].level - snd.lane[l].level < 0.001f;
   T(ok);
 }
 /* the web app's full settings (0C asked, 0B sent back): 8 lanes; lanes 9-16 stay */
 snd.lane[14].level = 0.42f;
 stage_current_v3(1); unsigned web = staged_count; o = gke_fields_lanes(GK_LANES_OLD); io.i = 0;
 T(web == gke_fields_v3(&snd, fields_none, NULL)); gke_fields_lanes(o);
 staged_from_old(1, GK_LANES_OLD); (void)stage_apply();
 printf("  web settings: %u values\n", web);
 T(snd.lane[14].level > 0.84f);   /* (a sender of 8 lanes: lanes 9-16 as a new song's) */
 printf(fails ? "%d FAILED\n" : "16 lanes: ok\n", fails); return fails; }

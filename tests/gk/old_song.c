/* SPDX-License-Identifier: GPL-3.0-only WITH GPL-3.0-linking-exception */
/* Groove Keystone host test (tests/gk/run.sh): gk.c included whole, so its static functions are reachable. */
/* A song saved before the standard kit (old_song.bin.gz: a Flash image with a GKS3 song, 8 lanes in the old order)
 * read into the standard kit's 8 lanes by role, saved as GKS6 and read back; old user kit presets; the web app's
 * settings with 8 lanes and (an app before the standard kit) 16. */
#include GKC
#include <stdio.h>
extern uint8_t flash[1 << 20];
#define T(c) do { if (!(c)) { printf("FAIL %d: %s\n", __LINE__, #c); fails++; } } while (0)
static int32_t a[GK_FIELDS_MAX], b[GK_FIELDS_MAX]; static unsigned na, nb;
static void grab(int32_t *d, unsigned *n) { stage_current(); memcpy(d, staged, sizeof staged); *n = staged_count; }
static int near(float x, float y) { return x - y < 0.0002f && y - x < 0.0002f; }
int main(int argc, char **argv) { int fails = 0;
 FILE *f = fopen(argv[1], "rb"); if (!f || fread(flash, 1, sizeof flash, f) != sizeof flash) { printf("no image\n"); return 1; } fclose(f);
 /* the old image: GKS3 at 0x3f000 (8 old lanes, the delay's settings) */
 uint32_t at = 0x3f000; struct gk_record r; memcpy(&r, flash + at, sizeof r);
 T(r.magic == GK_MAGIC3);
 const uint8_t *head = flash + at + sizeof r; unsigned wire = head[GK_NAME + 1];
 const uint8_t *body = head + GK_NAME + 3;
 unsigned count = body[0] | body[1] << 8; const uint8_t *raw = body + 2;
 gk_init(); storage_load();
 T(storage_bank == (0x3f000 - GROOVE_GK_OFFSET) / GK_BANK_BYTES);
 /* the image's lanes (gke_fields_v3, 8 lanes): each new lane has the first old lane of its role, or a new song's */
 unsigned o = gke_fields_lanes(GK_LANES_OLD); struct lane_at x = {0, 0, 0, 0, 0, NULL};
 (void)gke_fields_v3(&snd, lane_at_fn, &x); gke_fields_lanes(o);
 unsigned per = x.at1 - x.at0;
 T(per == GK_LANE_FIELDS + 1);
 static struct gke_sound d; d = snd; for (unsigned l = 0; l < GK_LANES; ++l) gke_lane_defaults(&d, l);
 printf("old song: kit %u (now %s), %u fields; lanes:", wire, gk_kit_name(snd.kit), count);
 for (unsigned l = 0; l < GK_LANES; ++l) {
   int src = -1;
   for (unsigned i = 0; i < GK_LANES_OLD && src < 0; ++i) { int32_t s; memcpy(&s, raw + 4 * (x.at0 + i * per), 4); if (gke_old_lane(wire, (unsigned)s) == (int)l) src = (int)i; }
   printf(" %d", src);
   T(snd.lane[l].snd == l);
   if (src < 0) { T(near(snd.lane[l].level, d.lane[l].level) && near(snd.lane[l].pan, d.lane[l].pan)); continue; }
   int32_t lv, pn; memcpy(&lv, raw + 4 * (x.at0 + (unsigned)src * per + 1), 4); memcpy(&pn, raw + 4 * (x.at0 + (unsigned)src * per + 2), 4);
   T(near(snd.lane[l].level, (float)lv / 10000.0f) && near(snd.lane[l].pan, (float)pn / 10000.0f));
 }
 printf("\n");
 { int32_t bpm; memcpy(&bpm, raw, 4); T(near(snd.bpm, (float)bpm / 100.0f)); }
 /* its GLOB block read (it follows the fields) */
 for (unsigned i = 0; i + 1 < count; ++i) { uint32_t m; memcpy(&m, raw + 4 * i, 4); if (m == GLOB_MAGIC) { uint32_t k; memcpy(&k, raw + 4 * i + 4, 4);
   for (unsigned g = 0; g < k && g < GLOB_N; ++g) { int32_t v; memcpy(&v, raw + 4 * (i + 2 + g), 4); if (g != 9 && glob_get(g) != v) { printf("  GLOB %u: %d vs %d\n", g, v, glob_get(g)); fails++; } } break; } }
 unsigned hits = 0; for (unsigned s = 0; s < GK_SCENES * GK_SLOTS; ++s) for (unsigned c = 0; c < GK_STEPS; ++c) hits += (&store[0][0])[s].drum[c] != 0;
 printf("  %u drum cells in the old song\n", hits);
 /* saved: GKS6; loaded back the same */
 grab(a, &na);
 storage_save(); T(storage_state == 0);
 uint32_t at6 = GROOVE_GK_OFFSET + storage_bank * GK_BANK_BYTES; memcpy(&r, flash + at6, sizeof r);
 T(r.magic == GK_MAGIC6);
 static struct gk_pattern keep[GK_SCENES][GK_SLOTS]; memcpy(keep, store, sizeof keep);
 gk_init(); storage_load(); grab(b, &nb);
 T(na == nb && !memcmp(a, b, na * 4) && !memcmp(keep, store, sizeof keep));
 printf("  GKS3 %u bytes -> GKS6 %u bytes\n", (unsigned)((struct gk_record *)(flash + at))->bytes, (unsigned)r.bytes);
 /* the 8 lanes' hits and settings kept */
 store[0][1].drum[7] = 0x81; store[0][1].dvel[7] = 90; store[1][11].drum[0] = 0xf0;
 snd.lane[7].level = 0.3f; snd.lane[6].snd = 3; snd.lane[1].comp.on = 1; snd.lane[5].send[0] = 0.5f; snd.lane[4].pan = -0.6f;
 grab(a, &na); memcpy(keep, store, sizeof keep);
 storage_save(); T(storage_state == 0);
 gk_init(); storage_load(); grab(b, &nb);
 T(na == nb && !memcmp(a, b, na * 4) && !memcmp(keep, store, sizeof keep));
 T(store[0][1].drum[7] == 0x81 && store[1][11].drum[0] == 0xf0 && snd.lane[6].snd == 3 && snd.lane[1].comp.on == 1);
 T(near(snd.lane[7].level, 0.3f) && near(snd.lane[4].pan, -0.6f) && near(snd.lane[5].send[0], 0.5f));
 /* the drums' SUSTAIN, RELEASE and TONE shelves (the DEN1 and TON1 blocks) kept */
 snd.lane[0].s = 0.4f; snd.lane[0].r = 0.25f; snd.lane[2].lo = 0.35f; snd.lane[3].hi = 0.6f; snd.lane[3].t = 0.5f;
 storage_save(); T(storage_state == 0);
 gk_init(); storage_load();
 T(near(snd.lane[0].s, 0.4f) && near(snd.lane[0].r, 0.25f) && near(snd.lane[2].lo, 0.35f) && near(snd.lane[3].hi, 0.6f) && near(snd.lane[3].t, 0.5f));
 T(near(snd.lane[1].lo, 0) && near(snd.lane[1].hi, 1) && near(snd.lane[1].r, 1));
 /* a GKS5 song (16 old lanes) is read by role too: the same song written as GKS5 by hand is not possible here (the
  * fields are the engine's), so the conversion itself is checked below with the web app's 16 lanes. */
 /* a full song: notes on every lane until it won't fit */
 unsigned cells = 0;
 for (unsigned s = 0; s < GK_SCENES * GK_SLOTS; ++s) { struct gk_pattern *p = &store[0][0] + s; p->bars = 1; p->grid = 0; }
 for (unsigned s = 0; s < GK_SCENES * GK_SLOTS && song_fits(); ++s) for (unsigned c = 0; c < 32 && song_fits(); c += 2) { (&store[0][0])[s].drum[c] = 0xff; ++cells; }
 printf("  a song holds %u drum cells of 8 hits (%u hits)\n", cells - 1, (cells - 1) * 8);
 /* the old user presets (GKUP: 8 old lanes, old kit numbers): converted as they load, saved as GKU3 */
 user_loaded = 0; user_load();
 int u = -1; for (unsigned i = 0; i < GK_USER; ++i) if (ubank.kit[i].used) { u = (int)i; break; }
 printf("  user kit %d\n", u);
 if (u >= 0) {
   T(ubank.kit[u].base < gke_kits_count());
   T(user_apply(1, (unsigned)u) == 0);
   unsigned ok = 1; for (unsigned l = 0; l < GK_LANES; ++l) ok &= snd.lane[l].snd == l;
   T(ok);
   static struct gke_lane l8[GK_LANES]; memcpy(l8, snd.lane, sizeof l8);
   T(gk_user_save(1, (unsigned)u, "K") == 0); user_loaded = 0; snd.lane[3].level = 0.01f; T(user_apply(1, (unsigned)u) == 0);
   T(ubank.r.magic == GK_UMAGIC3);
   ok = 1; for (unsigned l = 0; l < GK_LANES; ++l) ok &= snd.lane[l].snd == l8[l].snd && near(snd.lane[l].level, l8[l].level);
   T(ok);
 }
 /* the web app's full settings (0C asked, 0B sent back): 8 lanes, the standard kit's */
 snd.lane[7].level = 0.42f;
 stage_current_v3(1); unsigned web = staged_count;
 T(web == web_fields(GK_LANES) && web != web_fields(GK_LANES_16));
 staged_from_old(1, GK_LANES, 0); (void)stage_apply();
 T(near(snd.lane[7].level, 0.42f));
 printf("  web settings: %u values (16 old lanes: %u)\n", web, web_fields(GK_LANES_16));
 /* an app before the standard kit: 16 lanes in the old order (POP: kick snare chh ohh clap ltom htom crash, kick2 snare2
  * rim phh mtom ride shaker cowbell); lane i at level 0.1 + i / 20 */
 static const uint8_t old_snd[16] = {0, 2, 6, 8, 5, 9, 11, 12, 1, 3, 4, 7, 10, 13, 14, 15};
 stage_current_lanes(1, GK_LANES_16);
 T(staged_count == web_fields(GK_LANES_16));
 o = gke_fields_lanes(GK_LANES_16); struct lane_at y = {0, 0, 0, 0, 0, NULL}; (void)gke_fields_v3(&snd, lane_at_fn, &y); gke_fields_lanes(o);
 for (unsigned i = 0; i < 16; ++i) { staged[y.at0 + i * per] = old_snd[i]; staged[y.at0 + i * per + 1] = 1000 + 500 * (int)i; }
 staged_kit = 0;
 staged_from_old(1, GK_LANES_16, 1); (void)stage_apply();
 static const unsigned from[GK_LANES] = {0, 1, 2, 3, 5, 6, 7, 13};
 unsigned ok = 1; for (unsigned l = 0; l < GK_LANES; ++l) ok &= near(snd.lane[l].level, 0.1f + 0.05f * (float)from[l]) && snd.lane[l].snd == l;
 T(ok && !strcmp(gk_kit_name(snd.kit), "STANDARD"));
 T(lane_map[4] == -1 && lane_map[5] == 4 && lane_map[13] == 7 && lane_map[8] == -1 && lane_map[15] == -1);
 /* Before DISCO: a MODEL D bass (BLUE MONDAY, old 22) becomes ITALO SEQ BASS; an old ACID one (31, RUBBER ACID) and a later FM one (21,
  * EIGHTIES FM) become P-FUNK RUBBER and 80S TIGHT POP; the bass list is the disco presets. */
 gke_bass_load(&snd, 0); snd.synth.type = GKE_MOOG; snd.synth.l1 = 0.123f; snd.bass_preset = 22; gke_bass_upgrade(&snd);
 T(snd.bass_preset == 5 && snd.synth.type == GKE_DISCO && !strcmp(gke_bass_preset(5)->name, "ITALO SEQ BASS") && snd.synth.l1 > 0.5f);
 gke_bass_load(&snd, 0); snd.synth.type = GKE_ACID; snd.bass_preset = 31; gke_bass_upgrade(&snd);
 T(snd.bass_preset == 3 && snd.synth.type == GKE_DISCO && !strcmp(gke_bass_preset(3)->name, "P-FUNK RUBBER"));
 gke_bass_load(&snd, 0); snd.synth.type = GKE_FM; snd.bass_preset = 21; gke_bass_upgrade(&snd);
 T(snd.bass_preset == 6 && snd.synth.type == GKE_DISCO);
 T(gke_bass_presets_count() == 30 && builtin_count(0) == 22 && !strcmp(gk_sound_name(0, 21), "ROCK PICK") && !strcmp(gk_sound_name(0, 7), "FRENCH HOUSE SUB"));
 /* the list: the 8, then the 8 GM basses (presets 16-23, after the guitars); a guitar preset has no row */
 T(!strcmp(gk_sound_name(0, 8), "GM ACOUSTIC") && !strcmp(gk_sound_name(0, 15), "GM SYNTH 2") && bass_row_preset(8) == 16 &&
   bass_preset_row(16) == 8 && bass_preset_row(10) == GK_NONE && bass_preset_row(5) == 5);
 row_choose(0, 9, 0); T(snd.bass_preset == 17 && snd.synth.type == GKE_DISCO && sound_row_now(0) == 9);
 gke_bass_load(&snd, 10); gke_bass_upgrade(&snd); T(snd.bass_preset == 10 && snd.synth.type == GKE_GTR);   /* (unchanged) */
 /* USER sounds: the engine exactly now, older ones as 0-65535 of 0-3; MODEL D and ACID USER basses are dropped, a
  * DISCO one keeps its sound. */
 T(user_engine(0) == GKE_MOOG && user_engine(21845) == GKE_ACID && user_engine(43690) == GKE_FM && user_engine(65535) == GKE_GTR &&
   user_engine(0xF004) == GKE_DISCO && user_engine(0xF002) == GKE_FM);
 { struct user_at a = {0, ~0U}; (void)gke_fields(&snd, user_type_at, &a); T(a.at < UB_FIELDS);
   memset(&ubank, 0, sizeof ubank);
   ubank.bass[0].used = 1; ubank.bass[0].base = 22; strcpy(ubank.bass[0].name, "BLUE MONDAY"); ubank.bass[0].v[a.at] = 0;
   ubank.bass[1].used = 1; ubank.bass[1].base = 31; strcpy(ubank.bass[1].name, "MY ACID"); ubank.bass[1].v[a.at] = 21845;
   user_drop_model_d();
   T(!ubank.bass[0].used && !ubank.bass[1].used);
   gke_bass_load(&snd, 3); struct user_io io = {0, 0, UB_FIELDS, 1, ubank.bass[2].v}; (void)gke_fields(&snd, user_fields, &io);
   gke_bass_load(&snd, 10); struct user_io in = {0, 0, UB_FIELDS, 0, ubank.bass[2].v}; (void)gke_fields(&snd, user_fields, &in);
   T(snd.synth.type == GKE_DISCO && near(snd.synth.l1, gke_bass_preset(3)->p.l1)); }
 printf(fails ? "%d FAILED\n" : "standard kit (8 lanes), old basses, USER sounds: ok\n", fails); return fails; }

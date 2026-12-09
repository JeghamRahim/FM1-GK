/* SPDX-License-Identifier: GPL-3.0-only WITH GPL-3.0-linking-exception */
/* Groove Keystone host test (tests/gk/run.sh): gk.c included whole, so its static functions are reachable. */
/* Songs (GKS5), presets and sequences (GKQ2) saved to and loaded from a card (files in RAM). */
#define GK_SD 1
#include <stdint.h>
#include <string.h>
static const char *cf[2][3] = {{"FINGER","UPRIGHT"},{"EDM","LOFI","POP"}}, *cn[2][3] = {{"FINGER BASS","UPRIGHT"},{"EDM","LO-FI","POP"}};
static unsigned cc_[6] = {2, 3, 0, 0, 0, 0}, ready = 1;
/* the card's songs and presets: files in RAM */
static char sf[6][8][9], sn[6][8][17]; static uint8_t sdata[6][8][8192]; static uint32_t slen[6][8]; static uint8_t sbase[6][8], scard[6][8];
static uint8_t tmp[8192]; static uint32_t tlen; static int open_ = 0, ropen = -1, okind;
void gk_bass_sd_poll(void) {}
unsigned gk_card_ready(void) { return ready; }
unsigned gk_card_count(unsigned k) { return cc_[k < 6 ? k : 0]; }
const char *gk_card_name(unsigned k, unsigned i) { return k >= 2 ? sn[k][i] : cn[k?1:0][i]; }
const char *gk_card_file(unsigned k, unsigned i) { return k >= 2 ? sf[k][i] : cf[k?1:0][i]; }
unsigned gk_card_base(unsigned k, unsigned i) { return sbase[k][i]; }
unsigned gk_card_has_card(unsigned k, unsigned i) { return scard[k][i]; }
int gk_card_find(unsigned k, const char *f, const char *n) { for (unsigned i = 0; i < cc_[k]; ++i) if (f && f[0] ? !strcmp(gk_card_file(k,i), f) : n && !strcmp(gk_card_name(k,i), n)) return (int)i; return -1; }
unsigned gk_card_busy(void) { return 0; }
int gk_card_open(unsigned k, const char *file, unsigned w) { if (open_) return -1; okind = k; if (w) { open_ = 2; tlen = 0; memset(tmp, 0xee, sizeof tmp); return 0; } int i = gk_card_find(k, file, NULL); if (i < 0) return -1; ropen = i; open_ = 1; return 0; }
int gk_card_read(uint32_t at, void *b, unsigned n) { if (open_ != 1 || at + n > slen[okind][ropen]) return -1; memcpy(b, sdata[okind][ropen] + at, n); return 0; }
int gk_card_write(uint32_t at, const void *b, unsigned n) { if (open_ != 2 || at + n > sizeof tmp) return -1; memcpy(tmp + at, b, n); if (at + n > tlen) tlen = at + n; return 0; }
int gk_card_close(const char *file) { int was = open_, k = okind; open_ = 0; if (was != 2) return was ? 0 : -1; if (!file) return -1;
  int i = gk_card_find(k, file, NULL); if (i < 0) { i = (int)cc_[k]++; strcpy(sf[k][i], file); }
  memcpy(sdata[k][i], tmp, tlen); slen[k][i] = tlen; memset(sn[k][i], 0, 17); memcpy(sn[k][i], tmp + (k == 2 || k == 5 ? 16 : 12), 16);
  if (k == 3 || k == 4) { sbase[k][i] = tmp[8]; scard[k][i] = tmp[28] > 32; } return 0; }
const char *gk_card_new_file(unsigned k, const char *name) { static char f[9]; int i = gk_card_find(k, NULL, name); if (i >= 0) return sf[k][i];
  unsigned n = 0; for (unsigned j = 0; name[j] && n < 8; ++j) if (name[j] != ' ') f[n++] = name[j]; f[n] = 0; return f; }
#include GKC
#include <stdio.h>
#include <math.h>
#define T(c) do { if (!(c)) { printf("FAIL %d: %s\n", __LINE__, #c); fails++; } } while (0)
int main(void){ int fails = 0; gk_init();
 gk_song_set_name("GROOVE ONE");
 row_choose(1, 3, 0); row_choose(0, gke_bass_presets_count() + 1, 0);
 T(!strcmp(card_kit, "LOFI") && !strcmp(card_bass, "UPRIGHT"));
 store[0][0].drum[3] = 5; store[0][0].dvel[3] = 99; store[1][2].note[0] = 40; store[1][2].bvel[0] = 77; store[1][2].blen[0] = 6;
 T(gk_card_song_save(cc_[2]) == 0);
 T(cc_[2] == 1 && !strcmp(sf[2][0], "GROOVEON") && !strcmp(sn[2][0], "GROOVE ONE") && !strcmp(gk_card_song_now(), "GROOVEON") && gk_song_slot() == GK_NONE);
 T(!open_ && slen[2][0] > 16 && !memcmp(sdata[2][0], "GKS6", 4));
 /* the working song changed, then the card's song back */
 gk_song_set_name("OTHER"); row_choose(1, 0, 0); row_choose(0, 0, 0); pattern_clear(&store[0][0]); pattern_clear(&store[1][2]);
 T(!card_kit[0] && !card_bass[0]);
 T(gk_card_song_load(0) == 0 && !open_);
 T(!strcmp(gk_song_name(), "GROOVE ONE") && !strcmp(card_kit, "LOFI") && !strcmp(card_bass, "UPRIGHT"));
 T(store[0][0].drum[3] == 5 && store[0][0].dvel[3] == 99 && store[1][2].note[0] == 40 && store[1][2].bvel[0] == 77 && store[1][2].blen[0] == 6);
 T(gk_sound_row(1) == 3 && !strcmp(gk_card_want(1), "LOFI") && gk_song_slot() == GK_NONE && !strcmp(gk_card_song_now(), "GROOVEON"));
 /* saved over (its index): the same file */
 store[0][0].drum[4] = 2; T(gk_card_song_save(0) == 0 && cc_[2] == 1);
 /* unnamed: SONG 1, then SONG 2 */
 gk_song_set_name(""); T(gk_card_song_save(cc_[2]) == 0 && cc_[2] == 2 && !strcmp(sn[2][1], "SONG 1") && !strcmp(gk_song_name(), "SONG 1"));
 gk_song_set_name(""); T(gk_card_song_save(cc_[2]) == 0 && cc_[2] == 3 && !strcmp(sn[2][2], "SONG 2"));
 /* a Flash slot: the card song forgotten */
 T(gk_song_save(0) == 0 && !gk_card_song_now()[0] && gk_song_slot() == 0);
 /* damaged: refused, the working song kept */
 sdata[2][0][40] ^= 1; gk_song_set_name("KEEP ME");
 T(gk_card_song_load(0) == -1 && !open_ && !strcmp(gk_song_name(), "KEEP ME"));
 /* a failed write (the card full) */
 sdata[2][0][40] ^= 1; T(gk_card_song_load(0) == 0 && store[0][0].drum[4] == 2);
 T(gk_card_song_load(7) == -2);
 ready = 0; T(gk_card_song_save(0) == -2);
 /* presets on the card: saved, changed, chosen from the list back */
 ready = 1;
 unsigned fac = gk_sound_count(0);
 row_choose(0, gke_bass_presets_count() + 1, 0);   /* UPRIGHT from the card */
 snd.gate = 0.37f; float cut = snd.synth.cut = 1234.0f;
 T(gk_card_preset_save(0, cc_[3], "deep one") == 0 && cc_[3] == 1 && !strcmp(sn[3][0], "DEEP ONE") && !strcmp(sf[3][0], "DEEPONE"));
 T(gk_preset_on(0) == 0 && gk_sound_row(0) == fac + gk_user_rows() && !strcmp(gk_sound_now(0), "DEEP ONE") && gk_sound_sampled(0, fac + gk_user_rows()));
 row_choose(0, 2, 0); snd.gate = 0.9f; snd.synth.cut = 300;
 T(gk_preset_on(0) == -1 && !card_bass[0] && gk_sound_row(0) == 2);
 gk_sound_step(0, 100);   /* to the list's end: the card preset (the empty USER slots skipped) */
 T(gk_preset_on(0) == 0 && !strcmp(card_bass, "UPRIGHT") && fabsf(snd.gate - 0.37f) < 0.01f && fabsf(snd.synth.cut - cut) < 2);
 /* a kit preset, its card kit */
 row_choose(1, 3, 0); T(!strcmp(card_kit, "LOFI"));
 T(gk_card_preset_save(1, 99, "") == 0 && cc_[4] == 1 && !strcmp(sn[4][0], "MY KIT") && gk_preset_on(1) == 0);
 row_choose(1, 0, 0); T(gk_preset_on(1) == -1 && !card_kit[0]);
 T(gk_card_preset_load(1, 0) == 0 && !strcmp(card_kit, "LOFI") && gk_sound_row(1) == gk_sound_count(1) + gk_user_rows());
 /* a user preset chosen: the card preset off */
 T(gk_user_save(0, 0, "U ONE") == 0 && gk_user_on(0) == 1 && gk_preset_on(0) == -1);
 T(gk_card_preset_load(0, 0) == 0 && gk_user_on(0) == 0 && gk_preset_on(0) == 0);
 /* saved over by index; damaged: refused, the sound kept */
 T(gk_card_preset_save(0, 0, "DEEP TWO") == 0 && cc_[3] == 1 && !strcmp(sn[3][0], "DEEP TWO"));
 sdata[3][0][50] ^= 1; row_choose(0, 2, 0);
 T(gk_card_preset_load(0, 0) == -1 && gk_sound_row(0) == 2);
 T(gk_card_preset_load(0, 5) == -2);
 /* a song loaded: no card preset on */
 sdata[3][0][50] ^= 1; T(gk_card_preset_load(0, 0) == 0); T(gk_card_song_load(0) == 0 && gk_preset_on(0) == -1);
 ready = 0; T(gk_card_preset_save(0, 0, "X") == -2);
 /* sequences: a slot saved, another slot loaded from it */
 ready = 1;
 pattern_clear(&store[1][5]); store[1][5].bars = 2; store[1][5].grid = 1;
 store[1][5].drum[5] = 9; store[1][5].dvel[5] = 120; store[1][5].note[30] = 45; store[1][5].bvel[30] = 88; store[1][5].blen[30] = 12; store[1][5].bflag[30] = 1;
 struct gk_pattern keep = store[1][5];
 T(gk_card_seq_save(1, 5, cc_[5], "groove a") == 0 && cc_[5] == 1 && !strcmp(sn[5][0], "GROOVE A") && !strcmp(gk_card_seq_saved(), "GROOVE A"));
 T(!memcmp(sdata[5][0], "GKQ3", 4));
 pattern_clear(&store[0][3]); store[0][3].drum[0] = 1;
 T(gk_card_seq_load(0, 3, 0) == 0 && !memcmp(&store[0][3], &keep, sizeof keep));
 T(!memcmp(&store[1][5], &keep, sizeof keep));
 /* unnamed: SEQ 1; over one by index */
 T(gk_card_seq_save(0, 0, cc_[5], "  ") == 0 && cc_[5] == 2 && !strcmp(sn[5][1], "SEQ 1") && !strcmp(gk_card_seq_saved(), "SEQ 1"));
 T(gk_card_seq_save(0, 0, 0, "GROOVE A") == 0 && cc_[5] == 2);
 T(gk_card_seq_load(1, 1, 0) == 0 && !memcmp(&store[1][1], &store[0][0], sizeof keep));
 /* damaged: refused, the slot kept */
 sdata[5][0][20] ^= 1; keep = store[0][3];
 T(gk_card_seq_load(0, 3, 0) == -1 && !memcmp(&store[0][3], &keep, sizeof keep));
 T(gk_card_seq_load(0, 3, 9) == -2 && gk_card_seq_load(9, 0, 0) == -3);
 /* a sequence from before the standard kit (GKQ2: the 16 old lanes): kick clap low-tom ride shaker -> kick, floor tom, ride */
 pattern_clear(&store[0][6]); store[0][6].drum[0] = 1U | 1U << 4 | 1U << 5 | 1U << 13 | 1U << 14; store[0][6].dvel[0] = 100;
 store[0][6].drum[1] = 1U << 4; store[0][6].dvel[1] = 90; store[0][6].note[1] = 40; store[0][6].bvel[1] = 70;
 T(gk_card_seq_save(0, 6, cc_[5], "OLD") == 0); memcpy(sdata[5][cc_[5] - 1], "GKQ2", 4);
 T(gk_card_seq_load(0, 7, cc_[5] - 1) == 0 && store[0][7].drum[0] == (1U | 1U << 4 | 1U << 7) && store[0][7].dvel[0] == 100);
 T(store[0][7].drum[1] == 0 && store[0][7].dvel[1] == 0 && store[0][7].note[1] == 40);
 ready = 0; T(gk_card_seq_save(0, 0, 0, "X") == -2);
 printf(fails ? "%d FAILED\n" : "card songs, presets and sequences: ok\n", fails); return fails; }

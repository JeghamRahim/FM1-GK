/* SPDX-License-Identifier: GPL-3.0-only WITH GPL-3.0-linking-exception */
/* Groove Keystone host test (tests/gk/run.sh): gk.c included whole, so its static functions are reachable. */
/* The SOUND page's kit and bass lists with a card's kits and bass sets in them (GK_SD). */
#define GK_SD 1
#include <stdint.h>
#include <string.h>
static const char *cf[2][3] = {{"FINGER","UPRIGHT"},{"EDM","LOFI","STANDARD"}}, *cn[2][3] = {{"FINGER BASS","UPRIGHT"},{"EDM","LO-FI","STANDARD"}};
static unsigned cc_[6] = {2, 3, 0, 0, 0, 0};
void gk_bass_sd_poll(void) {}
unsigned gk_card_count(unsigned k) { return cc_[k < 6 ? k : 0]; }
const char *gk_card_name(unsigned k, unsigned i) { return cn[k?1:0][i]; }
const char *gk_card_file(unsigned k, unsigned i) { return cf[k?1:0][i]; }
int gk_card_find(unsigned k, const char *f, const char *n) { k = k?1:0; for (unsigned i = 0; i < cc_[k]; ++i) if (f && f[0] ? !strcmp(cf[k][i], f) : n && !strcmp(cn[k][i], n)) return (int)i; return -1; }
unsigned gk_card_busy(void) { return 0; }
unsigned gk_card_ready(void) { return 1; }
int gk_card_open(unsigned k, const char *f, unsigned w) { return -1; }
int gk_card_read(uint32_t a, void *b, unsigned n) { return -1; }
int gk_card_write(uint32_t a, const void *b, unsigned n) { return -1; }
int gk_card_close(const char *f) { return -1; }
const char *gk_card_new_file(unsigned k, const char *n) { return ""; }
unsigned gk_card_base(unsigned k, unsigned i) { return 0; }
unsigned gk_card_has_card(unsigned k, unsigned i) { return 0; }
#include GKC
#include <stdio.h>
#define T(c) do { if (!(c)) { printf("FAIL %d: %s\n", __LINE__, #c); fails++; } } while (0)
int main(void){ int fails = 0; gk_init();
 T(gk_sound_count(1) == 5);
 T(!strcmp(gk_sound_name(1,0),"808 ENGINE") && !strcmp(gk_sound_name(1,1),"909 ENGINE") && !strcmp(gk_sound_name(1,2),"EDM") && !strcmp(gk_sound_name(1,4),"STANDARD"));
 T(!gk_sound_sampled(1,0) && gk_sound_sampled(1,3));
 T(gk_sound_count(0) == gke_bass_presets_count() + 2 && gk_sound_sampled(0, gke_bass_presets_count()) && !gk_sound_sampled(0, 8));
 printf("start: kit row %u (%s), bass row %u (%s)\n", gk_sound_row(1), gk_sound_now(1), gk_sound_row(0), gk_sound_now(0));
 row_choose(1, 3, 0);   /* LO-FI from the card (on the STANDARD kit: one sampled kit) */
 T(!strcmp(card_kit, "LOFI") && !strcmp(gk_kit_name(snd.kit), "STANDARD") && gk_sound_row(1) == 3 && !strcmp(gk_card_want(1), "LOFI"));
 gk_sound_step(1, 1); T(gk_sound_row(1) == 4 && !strcmp(gk_card_want(1), "STANDARD"));
 gk_sound_step(1, -4); T(gk_sound_row(1) == 0 && !card_kit[0] && !gk_card_want(1) && !strcmp(gk_sound_now(1), "808 ENGINE"));
 /* the web app (or an old song) names STANDARD: the card's STANDARD */
 sound_choose(GK_NONE, 0, 0); T(!card_kit[0] && gk_card_want(1) && !strcmp(gk_card_want(1), "STANDARD") && gk_sound_row(1) == 4);
 /* a card kit not on this card */
 memcpy(card_kit, "ROCK", 5); T(gk_sound_row(1) == GK_NO_ROW && !strcmp(gk_sound_now(1), "ROCK") && !gk_card_want(1));
 gk_sound_step(1, 1); T(gk_sound_row(1) == 0);
 /* card bass: the guitar bass of its name */
 unsigned b = gke_bass_presets_count();
 row_choose(0, b, 0); T(!strcmp(card_bass, "FINGER") && !strcmp(gk_bass_name(snd.bass_preset), "FINGER BASS") && gk_sound_row(0) == b);
 row_choose(0, b + 1, 0); T(!strcmp(card_bass, "UPRIGHT") && !strcmp(gk_bass_name(snd.bass_preset), "UPRIGHT") && gk_sound_row(0) == b + 1);
 gk_sound_step(0, -1); T(gk_sound_row(0) == b && !strcmp(card_bass, "FINGER"));
 gk_sound_step(0, -1); T(gk_sound_row(0) == b - 1 && !card_bass[0]);
 printf(fails ? "%d FAILED\n" : "SD lists: ok\n", fails); return fails; }

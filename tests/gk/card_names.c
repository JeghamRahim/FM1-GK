/* SPDX-License-Identifier: GPL-3.0-only WITH GPL-3.0-linking-exception */
/* Groove Keystone host test (tests/gk/run.sh): gk.c included whole, so its static functions are reachable. */
/* A song keeps the card kit and bass it plays (working song, song slots, user presets). */
#include GKC
#include <stdio.h>
extern uint8_t flash[1 << 20];
int main(void){ int fails = 0; memset(flash, 0xff, sizeof flash); gk_init();
 memcpy(card_kit,"POP",4); memcpy(card_bass,"FINGER",7); storage_save();
 card_kit[0] = card_bass[0] = 0; gk_init(); storage_load();
 if (strcmp(card_kit,"POP") || strcmp(card_bass,"FINGER")) { printf("FAIL working song: '%s' '%s'\n", card_kit, card_bass); fails++; }
 if (gk_song_save(2)) { printf("FAIL save\n"); fails++; }
 card_kit[0] = 0; memcpy(card_bass,"PICK",5);
 if (gk_song_load(2) || strcmp(card_kit,"POP") || strcmp(card_bass,"FINGER")) { printf("FAIL slot: '%s' '%s'\n", card_kit, card_bass); fails++; }
 /* a user preset keeps its card file */
 memcpy(card_bass,"SLAP1",6); if (gk_user_save(0, 3, "MY SLAP")) { printf("FAIL user save\n"); fails++; }
 card_bass[0] = 0; user_loaded = 0;
 if (user_apply(0, 3) || strcmp(card_bass, "SLAP1") || !gk_user_sampled(0, 3)) { printf("FAIL user preset: '%s'\n", card_bass); fails++; }
 /* the built-in sound clears it */
 sound_choose(2, GK_NONE, 0); if (card_bass[0]) { printf("FAIL built-in keeps card bass\n"); fails++; }
 printf(fails ? "%d FAILED\n" : "card names: ok\n", fails); return fails; }

/* SPDX-License-Identifier: GPL-3.0-only WITH GPL-3.0-linking-exception */
/* Groove Keystone: the m-card's microSD library (app/board/bass_sd.c): the drum kits and bass sample sets on the
 * card, listed after the factory sounds, one kit and one bass loaded at a time. Control task only.
 * The card's folders (FatFs 8.3 names: 8 letters at most):
 *   GK/DRUMS    drum kits, NAME.GKK (tools/kits/make-kits.sh): copied into the FM1's sample bank when chosen
 *   GK/BASS     bass sample sets, NAME.GKB (tools/bass/make-sets.sh): played from the card
 *   GK/SONGS    songs, NAME.GKS (a song slot's image): saved and loaded on the SONG page
 *   GK/PRESETS  presets, NAME.GKP: a bass sound or a drum kit (its magic says which), listed after USER 1-8
 *   GK/SEQS     sequences, NAME.GKQ: one slot's pattern, saved and loaded from the SEQ page (SAVE there)
 * Without GK_SD there is no card: the lists are the built-in sounds, as before. */
#ifndef GK_BASS_SD_H
#define GK_BASS_SD_H
#include <stdint.h>
#ifndef GK_SD
#define GK_SD 0
#endif
#define GK_SD_DRUMS "GK/DRUMS"
#define GK_SD_BASS "GK/BASS"
#define GK_SD_SONGS "GK/SONGS"
#define GK_SD_PRESETS "GK/PRESETS"
#define GK_SD_SEQS "GK/SEQS"
enum { GK_CARD_MAX = 32 /* files of a kind listed */, GK_CARD_SONGS_MAX = 100 /* songs listed */, GK_CARD_FILE = 9 /* an 8.3 file's name without ".GKK" / ".GKB", NUL ended */,
       GK_CARD_NAME = 16 /* a song's name; a kit's or bass set's is 15 letters at most */,
       GK_CARD_SONGS = 2 /* the songs' list (kits: 1 the kits, 0 the bass sets) */,
       GK_CARD_PRESETS = 3 /* the bass presets' list; + 1 the kit presets' */,
       GK_CARD_SEQS = 5 /* the sequences' list */ };
/* A sequence file (gk.c): a record as a song's ("GKQ2", 0, bytes, CRC), its name (16), one pattern as in a song
 * (GKQ3: the standard kit's 8 lanes, as GKS6; GKQ2 16 old lanes as GKS5; GKQ1 8 old lanes as GKS4: converted by role). */
enum { GK_SEQ_MAGIC = 0x31514b47 /* "GKQ1" */, GK_SEQ_MAGIC2 = 0x32514b47 /* "GKQ2" */, GK_SEQ_MAGIC3 = 0x33514b47 /* "GKQ3": the standard kit's lanes */ };
/* A preset file (gk.c): magic, CRC of what follows it, base sound, field count (u16) at 10, name (16) at 12,
 * card file (8, no 0) at 28, the fields (u16 each) from 36: a bass's 40, a kit's 240 (16 lanes; 136 before, 120 used). */
enum { GK_PRESET_BASS = 0x42504b47 /* "GKPB" */, GK_PRESET_KIT = 0x4b504b47 /* "GKPK" */, GK_PRESET_HEAD = 36 };
/* gk.c: the card file the song wants (kits 1: the kit, 0: the bass), or NULL (a built-in sound). */
const char *gk_card_want(unsigned kits);
#if GK_SD
void gk_bass_sd_poll(void);              /* the card's lists, the wanted kit copied and bass loaded: call often */
unsigned gk_card_ready(void);            /* 1 while a card is in and read (and songs can be saved there) */
unsigned gk_card_generation(void);       /* changes each time the card comes or goes (the screens draw again) */
unsigned gk_card_count(unsigned kits);   /* the kits (1), bass sets (0) or songs (2) found on the card (0 before it's read) */
const char *gk_card_name(unsigned kits, unsigned i);   /* its name (the file's header), up to 15 letters (a song's 16) */
unsigned gk_card_base(unsigned kits, unsigned i);       /* a preset's base sound */
unsigned gk_card_has_card(unsigned kits, unsigned i);   /* a preset plays a card kit or bass set */
const char *gk_card_file(unsigned kits, unsigned i);   /* its file's name, "POP" for GK/DRUMS/POP.GKK */
int gk_card_find(unsigned kits, const char *file, const char *name);   /* by file name, else by name; -1 */
unsigned gk_card_busy(void);             /* 1 while a kit is copied into the sample bank */
/* A song (GK/SONGS) or preset (GK/PRESETS) file, kits GK_CARD_SONGS or a GK_CARD_PRESETS list: opened to read, or to
 * write (written to ~SAVE.TMP, which close puts in place as FILE, replacing the old file only then; the lists are
 * read again). 0 or -1. One file at a time. */
int gk_card_open(unsigned kits, const char *file, unsigned write);
int gk_card_read(uint32_t at, void *buf, unsigned bytes);
int gk_card_write(uint32_t at, const void *buf, unsigned bytes);
int gk_card_close(const char *file);     /* writing: the file it becomes (NULL: dropped) */
const char *gk_card_new_file(unsigned kits, const char *name);   /* the file one of this name is saved in (its own, or a new one) */
#else
static inline void gk_bass_sd_poll(void) {}
static inline unsigned gk_card_count(unsigned kits) { (void)kits; return 0; }
static inline const char *gk_card_name(unsigned kits, unsigned i) { (void)kits; (void)i; return ""; }
static inline const char *gk_card_file(unsigned kits, unsigned i) { (void)kits; (void)i; return ""; }
static inline int gk_card_find(unsigned kits, const char *file, const char *name) { (void)kits; (void)file; (void)name; return -1; }
static inline unsigned gk_card_busy(void) { return 0; }
static inline unsigned gk_card_ready(void) { return 0; }
static inline unsigned gk_card_generation(void) { return 0; }
static inline unsigned gk_card_base(unsigned kits, unsigned i) { (void)kits; (void)i; return 0; }
static inline unsigned gk_card_has_card(unsigned kits, unsigned i) { (void)kits; (void)i; return 0; }
static inline int gk_card_open(unsigned kits, const char *file, unsigned write) { (void)kits; (void)file; (void)write; return -1; }
static inline int gk_card_read(uint32_t at, void *buf, unsigned bytes) { (void)at; (void)buf; (void)bytes; return -1; }
static inline int gk_card_write(uint32_t at, const void *buf, unsigned bytes) { (void)at; (void)buf; (void)bytes; return -1; }
static inline int gk_card_close(const char *file) { (void)file; return -1; }
static inline const char *gk_card_new_file(unsigned kits, const char *name) { (void)kits; (void)name; return ""; }
#endif
#endif

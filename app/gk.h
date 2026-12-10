/* SPDX-License-Identifier: GPL-3.0-only WITH GPL-3.0-linking-exception
 * Groove Keystone (GK) performance layer for the FM1 Open firmware.
 *
 * GK keeps 2 scenes x 12 slots (INTRO 1-2, VAR 1-4, FILL 1-4, OUTRO 1-2).
 * Each slot holds one drum + bass pattern of 1-4 bars of sixteenths. The
 * slot that plays is copied into two engine tracks: track 1 (bass, 303 or
 * any melodic source) and track 8 (drums, 808 or sampler, MIDI channel 10).
 * Pads switch slots at the end of the playing pattern, using the same rules
 * as the Groove Keystone web app (see Lesson 7 of the tutorial).
 *
 * Patterns arrive from the web app as SysEx (SYSEX.md, format v1, plus the
 * multi-part command 0x04) and are kept in Flash, in four sectors reserved
 * just below the DX7 library. All functions belong to the control task,
 * except gk_sysex_receive, which only copies the frame. */
#ifndef FM1_GK_H
#define FM1_GK_H
#include <stddef.h>
#include <stdint.h>

enum {
    GK_SCENES = 2, GK_SLOTS = 12, GK_LANES = 8 /* the standard kit: kick snare closed-hat open-hat floor-tom high-tom crash ride */,
    GK_LANES_OLD = 8 /* songs, presets and the web app before 16 lanes (the old order: lane 5 a clap) */, GK_LANES_16 = 16 /* GKS5 songs, card presets */,
    GK_TICKS_BAR = 48, GK_CELLS_BAR = 32, GK_STEPS = 4 * GK_CELLS_BAR,  /* cells: every 1/16 and 1/16T position */
    GK_BASS_TRACK = 0, GK_DRUM_TRACK = 7,
    GK_NONE = 255
};
/* Slot numbers match the SysEx slot field and the web app's SLOTS order. */
enum { GK_I1, GK_I2, GK_V1, GK_V2, GK_V3, GK_V4, GK_F1, GK_F2, GK_F3, GK_F4, GK_O1, GK_O2, GK_SILENT };
/* The 16 pads, in white-key order (4 rows of 4), as in the web app. */
enum { GK_PAD_MUTE_BASS = 12, GK_PAD_MUTE_DRUMS = 13, GK_PAD_SCENE1 = 14, GK_PAD_SCENE2 = 15 };

/* One slot's pattern, 1-4 bars. Timing is kept in ticks, 48 per bar; a note
 * can start on any 1/16 or 1/16T position (1/8T is part of 1/16T), so
 * straight and triplet notes live together. Those positions are the
 * pattern's cells, 32 per bar (8 per beat: ticks 0 2 3 4 6 8 9 10 of 12).
 * The grid is only how the SEQ page edits it (the steps under the keys and
 * the cursor); changing it moves nothing. GK_GRID_ALLT is the other way:
 * every note plays (and shows) on the nearest 1/16T position, as if the
 * whole pattern were converted; back on another grid they return.
 * drum: lane bits; dvel: velocity (0 = 100); bflag: bit0 accent, bit1 slide;
 * blen: bass note length in ticks. */
enum { GK_GRID_16, GK_GRID_16T, GK_GRID_8T, GK_GRID_ALLT, GK_GRIDS };
struct gk_pattern {
    uint8_t bars, grid;
    uint16_t drum[GK_STEPS]; uint8_t dvel[GK_STEPS];
    uint8_t note[GK_STEPS], bvel[GK_STEPS], bflag[GK_STEPS], blen[GK_STEPS];
};
unsigned gk_cell_tick(unsigned cell);                /* tick in the pattern */
int gk_tick_cell(unsigned tick);                     /* its cell, or -1 */
unsigned gk_play_tick(const struct gk_pattern *p, unsigned cell);  /* where it sounds (AllTriplets: snapped) */
unsigned gk_grid_steps(unsigned grid);               /* steps per bar of the edit grid */
unsigned gk_grid_valid(unsigned grid, unsigned bars);
unsigned gk_step_tick(unsigned grid, unsigned step); /* tick of an edit step */
/* The SEQ page's view of a pattern on its edit grid: the notes on the grid
 * as steps, and the others (off the grid) by tick. */
enum { GK_VIEW_STEPS = 4 * 24 };
struct gk_view {
    uint8_t bars, grid, spb; uint8_t len;   /* steps per bar, steps */
    uint16_t drum[GK_VIEW_STEPS]; uint8_t dvel[GK_VIEW_STEPS], note[GK_VIEW_STEPS], bvel[GK_VIEW_STEPS];
    uint8_t blen[GK_VIEW_STEPS];            /* note length in steps (rounded, at least 1) */
    uint8_t off;                            /* off-grid cells: */
    struct { uint16_t drum; uint8_t tick, dvel, note, blen; } offs[GK_STEPS];  /* tick in the pattern, length in ticks */
};
void gk_seq_view(unsigned scene, unsigned slot, struct gk_view *v);
/* SEQ page: read and edit any slot (scene, slot). Edits are saved and heard at once. */
const struct gk_pattern *gk_seq_pattern(unsigned scene, unsigned slot);
int gk_seq_play_step(unsigned scene, unsigned slot);  /* step playing in it, or -1 */
void gk_seq_drum_toggle(unsigned scene, unsigned slot, unsigned lane, unsigned step, unsigned velocity);
void gk_seq_drum_velocity(unsigned scene, unsigned slot, unsigned step, int delta);
/* Bass: toggle a note (same pitch removes it, else it replaces the step's note). */
void gk_seq_bass_toggle(unsigned scene, unsigned slot, unsigned step, unsigned note, unsigned length, unsigned velocity);
void gk_seq_bass_edit(unsigned scene, unsigned slot, unsigned step, int length_delta, int velocity_delta);
int gk_seq_drum_move(unsigned scene, unsigned slot, unsigned lane, unsigned step, int dir);  /* new step or -1 */
int gk_seq_bass_move(unsigned scene, unsigned slot, unsigned step, int dir);
unsigned gk_seq_bass_transpose(unsigned scene, unsigned slot, unsigned step, int semitones);  /* new note, 0 none */
int gk_seq_grid(unsigned scene, unsigned slot, unsigned grid);  /* 0, or -1 */
int gk_seq_bars(unsigned scene, unsigned slot, unsigned bars);  /* 0, or -1 */
int gk_seq_copy(unsigned sc, unsigned sl, unsigned part);   /* the slot to the clipboard: 0 whole, 1 drums, 2 bass */
unsigned gk_seq_clip_part(void);   /* what the clipboard holds: 0 whole slot, 1 drums, 2 bass */
int gk_seq_paste(unsigned sc, unsigned sl);   /* the clipboard over the slot: 0, -1 song full, -2 nothing copied */
/* fm1_millis() of the last edit or received pattern refused because the song
 * would no longer fit its Flash image (0 = never). */
uint32_t gk_full_ms(void);
/* Musical tempo and swing (swing bends the 1/16 offbeats only). */
unsigned gk_tempo(void);
void gk_tempo_edit(int delta);
unsigned gk_swing(void);
void gk_swing_edit(int delta);

struct gk_status {
    uint8_t active, playing, scene, slot, active_var;
    uint8_t q_var, q_fill, q_outro, q_scene, planned_scene, planned_slot;
    uint8_t step, length, muted_bass, muted_drums;
    uint16_t content[GK_SCENES];   /* bit per slot: holds notes */
    uint8_t rx_scene, rx_slot;      /* last received pattern, GK_NONE if none */
    uint32_t rx_ms;                 /* fm1_millis() of the last reception */
    int8_t storage;                 /* 0 ok, 1 saving pending, <0 unavailable */
    uint8_t bass, kit;              /* GK sound choices, GK_NONE = the project's own */
    uint32_t sound_ms;              /* fm1_millis() of the last sound change */
    uint8_t song_event, song_slot;  /* song saved (1) / loaded (2) over SysEx, and the slot */
    uint32_t song_ms;
};

void gk_init(void);
/* Take over the bass and drum tracks (sources); tracks 2-7 are set Off. */
void gk_enter(void);
void gk_poll(uint32_t now);
void gk_status_read(struct gk_status *s);
/* Pad 0..15 in white-key order. Returns 0, or <0 when MIDI was busy (retry). */
int gk_pad(unsigned pad);
/* PLAY: start from the active variation, or stop. */
int gk_play_toggle(void);
int gk_play_slot(unsigned scene, unsigned slot);
void gk_queue_slot(unsigned scene, unsigned slot);   /* playing: that scene and slot next, at the end of the pattern */   /* PLAY on the SEQ page: start that scene and slot, or stop */
/* LED bits for the 16 white keys (bit = pad index). */
uint32_t gk_pad_leds(unsigned blink);
const char *gk_slot_name(unsigned slot);
/* The web app's sounds, played by the GK engine (gke.h): 40 bass presets
 * and 6 kits. which: 0 bass, 1 kit. */
void gk_sound_step(unsigned which, int delta);   /* through the factory list, then the saved USER presets */
/* User presets (one Flash sector): 8 bass sounds (which 0) and 8 drum kits (which 1). */
enum { GK_USER = 8 };
const char *gk_user_name(unsigned which, unsigned n);   /* NULL: empty */
unsigned gk_user_on(unsigned which);                    /* the user preset in use, 1-8, or 0 */
unsigned gk_user_base(unsigned which, unsigned n);      /* the factory preset user preset n was made from */
unsigned gk_sound_row(unsigned which);                  /* in the list: the factory index, or factory count + user */
int gk_user_save(unsigned which, unsigned n, const char *name);   /* 0, 1 stop first, -10 the sample bank uses the space, <0 Flash error */
int gk_user_load(unsigned which, unsigned n);   /* USER n+1 into the song: 0, -1 empty */
unsigned gk_user_rows(void);   /* USER 1-8's rows in the sound lists: 0 with a card (its presets instead), else GK_USER */
unsigned gk_sound_count(unsigned which);   /* 1 drum kits, 0 bass presets: the built-in ones, then the card's (bass_sd.h) */
enum { GK_NO_ROW = 0xffffU };              /* gk_sound_row: the song's card sound is not on this card */
const char *gk_sound_name(unsigned which, unsigned row);   /* a row of the list (built-in, then card) */
unsigned gk_sound_sampled(unsigned which, unsigned row);   /* 1: it plays samples (SMP), 0 synthesised (SYN); user rows too */
const char *gk_sound_now(unsigned which);  /* the song's sound: its user preset, card sound or built-in sound */
unsigned gk_user_sampled(unsigned which, unsigned n);
/* The card's presets (GK/PRESETS, bass_sd.h: list GK_CARD_PRESETS + which), after USER 1-8 in the lists. Choosing one
 * copies it into the song, as a user preset. Save: over preset i, or i >= the count: a new file named from name. */
int gk_card_preset_load(unsigned which, unsigned i);   /* 0, -1 unreadable, -2 none */
int gk_card_preset_save(unsigned which, unsigned i, const char *name);   /* 0, 1 playing, -2 no card, <0 error */
int gk_preset_on(unsigned which);                     /* the card preset in use (its index), -1 none */
/* The card's sequences (GK/SEQS, bass_sd.h: list GK_CARD_SEQS): one slot's pattern. Save: the slot over sequence i, or
 * i >= the count: a new file named from name (none: SEQ n). Load: the sequence into the slot, replacing it. */
int gk_card_seq_save(unsigned sc, unsigned sl, unsigned i, const char *name);   /* 0, 1 playing, -2 no card, <0 error */
int gk_card_seq_load(unsigned sc, unsigned sl, unsigned i);   /* 0, -1 unreadable, -2 none, -4 the song full */
const char *gk_card_seq_saved(void);   /* the name the last sequence was saved as (an unnamed one: SEQ n) */
const char *gk_bass_name(unsigned preset);
const char *gk_kit_name(unsigned kit);
/* 1 when the chosen kit's samples are in the FM1 sample bank (sampler plays it). */
unsigned gk_kit_sampled(void);
unsigned gk_kit_wants_samples(unsigned kit); /* a sampled kit in the web app */
/* FX pages: the web app's reverb, delay, drive (distortion) and chorus, then
 * the track EQ (gains, frequencies) and compressors. (The screen shows
 * CHORUS third, as in the web app.) */
enum { GK_FX_REVERB, GK_FX_DELAY, GK_FX_DRIVE, GK_FX_ENGINE,
       GK_FX_CHORUS = GK_FX_ENGINE, GK_FX_EQ, GK_FX_EQ_FREQ, GK_FX_EQ_CUT, GK_FX_COMP, GK_FX_PAGES };   /* EQ: LOW + LO MID, HI MID + HIGH, HI CUT */
/* gk_fx_view / gk_fx_knob: GK_FX_MORE | GK_FX_REVERB is the reverb's second page (pre-delay, type). */
enum { GK_FX_MORE = 0x40 };
struct gk_fx_view { const char *label[4]; char value[4][8]; };
void gk_fx_preset_step(unsigned fx, int delta);
unsigned gk_fx_preset(unsigned fx);                 /* GK_NONE = edited / none */
const char *gk_fx_preset_name(unsigned fx, unsigned preset);
void gk_fx_knob(unsigned fx, unsigned knob, int delta);
void gk_fx_view(unsigned fx, struct gk_fx_view *view);
unsigned gk_comp_reduction(void);
unsigned gk_comp_reduction_x10(void);    /* tenths of a dB, for the COMP needle */
unsigned gk_comp_ratio_step(void);       /* 0 OFF, 1-4 4 8 12 20 : 1, 5 ALL */
/* The COMP page's compressor (its target): threshold dB, ratio (1 = off), knee dB; returns on. */
unsigned gk_comp_shape(float *th, float *ratio, float *knee);
void gk_comp_times(float *attack, float *release);   /* seconds */
/* The EQ pages' track (drums or bass): its response in dB at n log-spaced frequencies lo..hi Hz,
 * and its bands (low shelf, 2 peaks, high shelf, high cut: frequency Hz, gain dB; high cut 20 kHz = off). */
void gk_eq_curve(float lo, float hi, unsigned n, float *db);
void gk_eq_bands(float f[5], float g[5]);
void gk_fx_dials(unsigned fx, float pos[4]);   /* DELAY / CHORUS / DRIVE (and EQ) knobs 0..1, -1 unused */
void gk_eq_dials(unsigned fx, float pos[4]);   /* EQ page knobs 0..1, -1 unused */
/* ENV page (target 0-7 a drum lane, 8 the bass) and LFO page (0 drums, 1 bass). */
enum { GK_MOD_ENV = 1, GK_MOD_LFO = 2, GK_MOD_ENV2 = 3 /* a drum lane's second ENV page: PITCH, LOW, BELL, HIGH */ };
unsigned gk_mod_targets(unsigned page);
unsigned gk_bass_moog(void);   /* the bass is the MOOG engine (a Model D style voice) */
const char *gk_mod_target_name(unsigned page, unsigned target);
void gk_mod_view(unsigned page, unsigned target, struct gk_fx_view *view);
/* The ENV page's envelope, seconds (and 0..1 levels): 0 a drum lane (attack, decay, its decay 0..1 in v[2]: 1 natural),
 * 1 the bass's ADSR (v[0..3] attack, decay, sustain, release), 2 the MOOG's filter contour (attack, decay, sustain). */
unsigned gk_env_shape(unsigned target, float v[4]);
void gk_mod_knob(unsigned page, unsigned target, unsigned knob, int delta);
void gk_mod_dials(unsigned page, unsigned target, float pos[4]);   /* K1-K4 0..1 */
/* GLOBAL pages (GLO): device settings, kept apart from the songs (MASTER level and swing
 * excepted: they are the song's). */
enum { GK_GLO_MASTER, GK_GLO_MIDI_IN, GK_GLO_MIDI_OUT, GK_GLO_SYNC, GK_GLO_BT, GK_GLO_CPU, GK_GLO_PAGES };
/* CPU page: the audio engine's load in 1/1000 of each block's time (now, and
 * the highest since the reset), glitches (late blocks) since the reset. 0 = not measured. */
unsigned gk_cpu_read(unsigned *now, unsigned *peak, unsigned *glitches);
const char *gk_global_view(unsigned page, struct gk_fx_view *view);   /* returns the page name */
void gk_global_knob(unsigned page, unsigned knob, int delta);
void gk_global_status(unsigned page, char out[40]);   /* the page's status line */
void gk_global_save(unsigned page);                    /* SAVE on a page: BLUETOOTH scans / connects */
/* ARP page: the bass arpeggiator. */
void gk_arp_view(struct gk_fx_view *view);             /* K1 RATE, K2 DIRECTION, K3 OCTAVES, K4 GATE */
unsigned gk_arp_state(void);                           /* bit 0 on, bit 1 hold, bits 2.. notes held */
void gk_arp_knob(unsigned knob, int delta);             /* 0-3 K1-K4, 4 HOLD (+on/-off), 5 ARP (0x7fff toggles) */
/* REC page: live recording into the slot that plays (see gk.c). */
void gk_rec_open(unsigned on);                          /* the page opens / closes */
void gk_rec_poll(void);                                 /* every frame (also the metronome's level) */
int gk_rec_drum(unsigned lane, unsigned velocity);      /* a pad played */
int gk_rec_bass(unsigned note, unsigned velocity);      /* a bass key on (velocity 0: off) */
int gk_rec_play(void);                                  /* PLAY: count in and start, or stop */
void gk_rec_lane(int delta);                            /* ALGORITHM: lanes 1-8, then BASS (8) */
unsigned gk_rec_selected(void);
unsigned gk_rec_undo(void);                             /* HOME: back to before this pass (0: none) */
unsigned gk_rec_can_undo(void);
void gk_rec_clear(void);                                /* SAVE: the selected lane cleared */
void gk_rec_view(struct gk_fx_view *view);              /* K1 QUANTIZE, K2 VELOCITY, K3 MODE, K4 CLICK */
void gk_rec_knob(unsigned knob, int delta);             /* 0-3 K1-K4, 4 the click level */
void gk_click_text(char out[8]);
unsigned gk_tempo_display(unsigned *external);
const char *gk_ble_device_name(void);                 /* BLUETOOTH HOST: the device K4 picks, "" if none */         /* the tempo shown: the followed MIDI clock's when following */
/* SYNTH pages (EDIT): the bass engine's settings, 4 knobs a page (DISCO 5 pages, ACID 2, FM 2, GUITAR 1). */
unsigned gk_osc_pages(void);
const char *gk_osc_engine(void);
const char *gk_osc_view(unsigned page, struct gk_fx_view *view);   /* returns the page name */
unsigned gk_osc_dials(unsigned page, float pos[4]);   /* K1-K4 0..1 (-1 unused); the centred knobs (bits) */
void gk_osc_knob(unsigned page, unsigned knob, int delta);
/* SENDS pages (ARP): fx 0 reverb, 1 delay, 2 chorus, 3 dist; row 0-7 a drum lane, 8 the bass. Percent. */
int gk_send_value(unsigned fx, unsigned row);
void gk_send_edit(unsigned fx, unsigned row, int delta);
int gk_return_value(unsigned fx);
/* The reverb pages' picture. */
struct gk_reverb { float seconds, size, treble, pd, mod, diff, bass; unsigned ir; int ret; };
void gk_reverb_get(struct gk_reverb *r);
float gk_reverb_seconds(void);            /* return fader position 0..100 (-60 dB..0 dB, linear in dB), -1 = the FX is off */
void gk_return_text(unsigned fx, char out[8]); /* "-6.5dB", "-INF", "OFF" */
void gk_return_edit(unsigned fx, int delta); /* also turns the FX on */                  /* compressor gain reduction (drum or bass track), dB */
/* EQ / EQ FREQ / COMP pages work on a target: drum track, bass track, or (COMP) a drum lane. */
void gk_fx_target_step(unsigned fx, int delta);
/* The EQ / COMP pages' target: 0 drums, 1 bass, 2.. drum lane 1..; set by the page shown. */
unsigned gk_fx_target(void);
void gk_fx_target_set(unsigned target);
const char *gk_fx_target_name(unsigned fx);
/* GK page knobs: 0 drum level, 1 bass level (0..100), 2 bass cutoff (Hz). */
void gk_track_knob(unsigned which, int delta);
/* TRACKS view (HOME): row 0 the drum track, row 1 the bass track. Edits: 0 level,
 * 1 pan, 2 sound (drum kit / bass preset), 3 reverb send. */
struct gk_track_row { const char *name; int level, pan, send; unsigned sound_editable; };
void gk_track_row(unsigned row, struct gk_track_row *r);
void gk_track_edit(unsigned row, unsigned what, int delta);
unsigned gk_hits_take(void);   /* bit 0 drums, bit 1 bass played since the last call */
/* MIXER page (HOME 4th press): row 0-7 a drum lane. what: 0 level (0..100), 1 pan (-100..100),
 * 2 reverb send (0..100; -1 a lane with no reverb send). */
int gk_mix_value(unsigned row, unsigned what);
void gk_mix_edit(unsigned row, unsigned what, int delta);
/* Song slots: 8 whole songs (patterns, sounds, FX, master bus, name) in Flash.
 * The working song is saved on its own; these are copies, as in the web
 * app's song library. */
enum { GK_SONGS = 8, GK_NAME = 16 };
const char *gk_song_name(void);              /* working song ("" = unnamed) */
void gk_song_set_name(const char *name);     /* up to GK_NAME letters; saved with the working song */
const char *gk_song_slot_name(unsigned slot); /* NULL = empty slot */
unsigned gk_song_slot(void);                 /* slot last loaded or saved, GK_NONE = none */
int gk_song_save(unsigned slot);             /* 0 saved, 1 playing, <0 Flash error */
int gk_song_load(unsigned slot);             /* 0 loaded (empty slot: new song), 1 playing, <0 error */
/* The card's songs (GK/SONGS, bass_sd.h: gk_card_count(GK_CARD_SONGS), gk_card_name). Save: over song i, or
 * i >= the count: a new file named from the song's name (an unnamed song becomes SONG n). */
int gk_song_new(void);                       /* a new, empty song with the current sounds: 0, 1 playing */
int gk_card_song_save(unsigned i);           /* 0 saved, 1 playing, -2 no card, -11 too big, <0 error */
int gk_card_song_load(unsigned i);           /* 0 loaded, 1 playing, <0 error */
const char *gk_card_song_now(void);          /* the card song's file last loaded or saved, "" none */
/* Routing-task hook: copies a GK SysEx frame (F0 7D 44 41 ...). Returns 1 if
 * the frame was GK's (claimed), 0 otherwise. */
int gk_sysex_receive(const uint8_t *m, size_t n);
/* Flash area reserved for GK below the DX7 library (4 sectors). */
#endif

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
    GK_SCENES = 2, GK_SLOTS = 12, GK_STEPS = 64, GK_LANES = 8,
    GK_BASS_TRACK = 0, GK_DRUM_TRACK = 7,
    GK_NONE = 255
};
/* Slot numbers match the SysEx slot field and the web app's SLOTS order. */
enum { GK_I1, GK_I2, GK_V1, GK_V2, GK_V3, GK_V4, GK_F1, GK_F2, GK_F3, GK_F4, GK_O1, GK_O2, GK_SILENT };
/* The 16 pads, in white-key order (4 rows of 4), as in the web app. */
enum { GK_PAD_MUTE_BASS = 12, GK_PAD_MUTE_DRUMS = 13, GK_PAD_SCENE1 = 14, GK_PAD_SCENE2 = 15 };

struct gk_status {
    uint8_t active, playing, scene, slot, active_var;
    uint8_t q_var, q_fill, q_outro, q_scene, planned_scene, planned_slot;
    uint8_t step, length, muted_bass, muted_drums;
    uint16_t content[GK_SCENES];   /* bit per slot: holds notes */
    uint8_t rx_scene, rx_slot;      /* last received pattern, GK_NONE if none */
    uint32_t rx_ms;                 /* fm1_millis() of the last reception */
    int8_t storage;                 /* 0 ok, 1 saving pending, <0 unavailable */
    uint8_t rx_quantized;           /* last reception had triplets moved to sixteenths */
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
/* LED bits for the 16 white keys (bit = pad index). */
uint32_t gk_pad_leds(unsigned blink);
const char *gk_slot_name(unsigned slot);
/* Sounds rebuilt from the web app on the FM1 engines: 40 bass presets
 * (303, DX7 or pluck) and 10 kits (808 engine). which: 0 bass, 1 kit. */
void gk_sound_step(unsigned which, int delta);
const char *gk_bass_name(unsigned preset);
const char *gk_kit_name(unsigned kit);
/* 1 when the chosen kit's samples are in the FM1 sample bank (sampler plays it). */
unsigned gk_kit_sampled(void);
unsigned gk_kit_wants_samples(unsigned kit); /* a sampled kit in the web app */
/* FX: reverb, delay, drive (the FM1's own effects), then the GK master bus:
 * chorus, EQ gains, EQ frequencies, compressor. EQ and EQ FREQ share one
 * preset. (The screen shows CHORUS third, as in the web app.) */
enum { GK_FX_REVERB, GK_FX_DELAY, GK_FX_DRIVE, GK_FX_ENGINE,
       GK_FX_CHORUS = GK_FX_ENGINE, GK_FX_EQ, GK_FX_EQ_FREQ, GK_FX_COMP, GK_FX_PAGES };
struct gk_fx_view { const char *label[4]; char value[4][8]; };
void gk_fx_preset_step(unsigned fx, int delta);
unsigned gk_fx_preset(unsigned fx);                 /* GK_NONE = edited / none */
const char *gk_fx_preset_name(unsigned fx, unsigned preset);
void gk_fx_knob(unsigned fx, unsigned knob, int delta);
void gk_fx_view(unsigned fx, struct gk_fx_view *view);
unsigned gk_comp_reduction(void);                  /* master compressor gain reduction, dB */
/* Song slots: 8 whole songs (patterns, sounds, FX, master bus, name) in Flash.
 * The working song is saved on its own; these are copies, as in the web
 * app's song library. */
enum { GK_SONGS = 8, GK_NAME = 16 };
const char *gk_song_name(void);              /* working song ("" = unnamed) */
const char *gk_song_slot_name(unsigned slot); /* NULL = empty slot */
unsigned gk_song_slot(void);                 /* slot last loaded or saved, GK_NONE = none */
int gk_song_save(unsigned slot);             /* 0 saved, 1 playing, <0 Flash error */
int gk_song_load(unsigned slot);             /* 0 loaded (empty slot: new song), 1 playing, <0 error */
/* Routing-task hook: copies a GK SysEx frame (F0 7D 44 41 ...). Returns 1 if
 * the frame was GK's (claimed), 0 otherwise. */
int gk_sysex_receive(const uint8_t *m, size_t n);
/* Flash area reserved for GK below the DX7 library (4 sectors). */
uint32_t gk_flash_offset(void);
#endif

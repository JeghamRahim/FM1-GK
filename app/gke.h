/* SPDX-License-Identifier: GPL-3.0-only WITH GPL-3.0-linking-exception
 * Groove Keystone engine (gke): the web app's instrument, rebuilt from scratch.
 * The FM1 framework only gives it the audio output; no M-VAVE engine, track
 * or sequencer plays. One drum track (8 lanes) and one mono bass track:
 *
 *   lane voice -> tone LP -> level/pan -> lane compressor -+-> drum track
 *                                    \-> 4 FX sends        |
 *   drum/bass track: 4-band EQ -> high cut -> compressor -> LFO filter/volume/pan
 *                    -> level -> mute -> master -> limiter
 *   FX returns (reverb, delay, chorus, distortion) -> master
 *
 * Sounds follow groove-keystone.html (DSP section, buildAudio, playDrum, the
 * moog/acid/fm voices, scheduleStep and barEnd). Sampled kits play the FM1
 * sample bank (SEA5); the 808/909 engine kits and the guitar basses are
 * synthesised.
 *
 * Threads: gke_render runs in the audio interrupt. Everything else belongs to
 * the control task; settings are copied to the audio side by gke_publish. */
#ifndef FM1_GKE_H
#define FM1_GKE_H
#include <stddef.h>
#include <stdint.h>
#include "fm1.h"
#include "gk.h"

enum { GKE_WAVE_SINE, GKE_WAVE_TRI, GKE_WAVE_SAW, GKE_WAVE_SQUARE, GKE_WAVE_PULSE, GKE_WAVE_NOISE };
enum { GKE_MOOG, GKE_ACID, GKE_FM, GKE_GTR, GKE_DISCO };   /* GKE_MOOG: the old Model D, now played as DISCO */
enum { GKE_IR_HALL, GKE_IR_PLATE, GKE_IR_ROOM, GKE_IR_GATE };
enum { GKE_LFO_CUTOFF, GKE_LFO_PITCH, GKE_LFO_VOLUME, GKE_LFO_PAN };
enum { GKE_FX_REVERB, GKE_FX_DELAY, GKE_FX_CHORUS, GKE_FX_DIST, GKE_FX };
enum { GKE_EQ_BANDS = 5, GKE_HC = 4 };

/* Bass synth, one struct for all 4 engines (web app: S.bass.synth). */
struct gke_synth {
    uint8_t type, w1, w2, subw, wave;
    int8_t o1oct, o2oct, o2semi, suboct;
    float l1, l2, det, sub, noise, cut, res, env, fdec, glide, drive, pw1, pw2, pwmrate, pwmdepth;
    float envmod, decay, accent;                                                               /* acid */
    float ratio, index, mdec, msus, tone;                                                      /* fm, gtr tone */
    /* DISCO: l1 saw, l2 pulse, pw1 its width, sub; msus the FM level, ratio, index, mdec its decay; cut, res, env,
     * fdec; envmod the pitch punch (semitones), decay its time; glide; drive. */
};
struct gke_benv { float a, d, s, r; };
struct gke_eq { float f, g, q; uint8_t slope24; };
struct gke_comp { uint8_t on; float th, ra, at, re; };
struct gke_lfo { uint8_t shape, dest; float rate, depth; };   /* shape: sine tri saw square */
struct gke_track { float level, pan; struct gke_eq eq[GKE_EQ_BANDS]; struct gke_comp comp; struct gke_lfo lfo; };
/* a, d, s, r: the hit's envelope (attack x 100 ms, decay 0-1 (1 = the whole sound), sustain level 0-1, release 0-1 (1 = none:
 * the sound plays on); the release starts when the hit's key or MIDI note is let go, or its step ends); p pitch; the TONE: t a +4 dB bell, 1 octave
 * wide, 50 Hz .. 10 kHz (0.99 and up off), lo a -4 dB low shelf 30 Hz .. 1 kHz (0.01 and down off), hi a -4 dB high
 * shelf 1 .. 16 kHz (0.99 and up off). */
struct gke_lane { uint8_t snd; float level, pan, send[4]; float a, d, p, t; struct gke_comp comp; float s, r, lo, hi; };
struct gke_fx { uint8_t on, ir, preset; float p[3], pd, tone;     /* preset: 255 = edited */
               float mod, diff, bass; };   /* reverb character (GK only): modulation 0-1, diffusion 0-1, bass decay x0.5-2 */

/* Everything that sounds (web app: S without the patterns). */
struct gke_sound {
    float bpm, swing, master;
    uint8_t kit, bass_preset;
    struct gke_track drums, bass;
    struct gke_lane lane[GK_LANES];
    struct gke_synth synth;
    struct gke_benv benv;
    float gate, bsend[4];
    struct gke_fx fx[GKE_FX];
    /* GK only: the bass's analogue filter (a 4-pole transistor ladder): type 0 off, LP24,
     * LP12, BP, HP; cutoff Hz, resonance 0..1 (sings near 1), drive 0..1. */
    uint8_t ftype; float fcut, fres, fdrive;
    /* GK only, the MOOG engine (a Minimoog Model D style voice): its filter contour's attack (s) and sustain (0..1 of
     * the contour amount), and how far the cutoff follows the keyboard (0 none, 1 a full octave per octave). */
    float mfa, mfs, mkb;
};
enum { GKE_FILT_OFF, GKE_FILT_LP24, GKE_FILT_LP12, GKE_FILT_BP, GKE_FILT_HP, GKE_FILT_TYPES };
void gke_filter_defaults(struct gke_sound *s);

struct gke_bass_preset { const char *name; struct gke_synth p; struct gke_benv env; };
struct gke_fx_preset { const char *name; float p[3]; uint8_t ir; float pd, tone; };
struct gke_kit {
    const char *name; uint8_t wire, engine, sounds; float out;
    uint8_t role[16], lane[GK_LANES]; const char *sound[16];
};
unsigned gke_bass_presets_count(void);
/* Settings from before DISCO: a MODEL D, ACID or FM bass becomes the nearest disco preset (only DISCO and GUITAR now); an ACID or FM
 * preset's old number (29-39) its number now. */
void gke_bass_upgrade(struct gke_sound *s);
const struct gke_bass_preset *gke_bass_preset(unsigned i);
unsigned gke_kits_count(void);
unsigned gke_lane_comp(unsigned lane);     /* 1: the lane has a compressor (kick, snare) */
unsigned gke_lane_reverb(unsigned lane);   /* 1: it sends to the reverb (kick, snare, the toms) */
int gke_old_lane(unsigned wire, unsigned snd);   /* an old song's lane -> the standard kit's, or -1 (dropped) */
const struct gke_kit *gke_kit(unsigned i);
unsigned gke_fx_presets_count(unsigned fx);
const struct gke_fx_preset *gke_fx_preset(unsigned fx, unsigned i);

/* The web app's defaultSong() sounds. */
void gke_defaults(struct gke_sound *s);
void gke_bass_load(struct gke_sound *s, unsigned preset);   /* setBassPreset */
void gke_kit_load(struct gke_sound *s, unsigned kit);       /* setKit: lanes get the kit's sounds */
void gke_lane_defaults(struct gke_sound *s, unsigned lane); /* a new song's lane, with its kit's sound */
void gke_fx_load(struct gke_sound *s, unsigned fx, unsigned preset);
void gke_reverb_character(struct gke_fx *f);   /* the reverb type's modulation, diffusion and bass decay */

/* Every setting, in one fixed order: the full-settings SysEx (0B/0D) and
 * song images carry them as int32 = value x scale. The web app builds the
 * same list (gkFields in groove-keystone.html). Kit and bass preset travel
 * apart: the kit as its web-app number. */
enum { GKE_FIELD_FLOAT, GKE_FIELD_U8, GKE_FIELD_I8 };
struct gke_field { void *p; uint8_t kind; int32_t scale; float lo, hi; };
typedef void (*gke_field_fn)(void *ctx, const struct gke_field *f);
unsigned gke_fields(struct gke_sound *s, gke_field_fn fn, void *ctx);   /* returns the count */
unsigned gke_fields_v3(struct gke_sound *s, gke_field_fn fn, void *ctx);   /* the older list, with the delay's settings */
/* The lanes the lists enumerate (GK_LANES; up to GK_LANES_16 for an old sender's, the ones past 8 in a spare):
 * set, returns the previous count. */
unsigned gke_fields_lanes(unsigned n);
int gke_field_is_dropped(const struct gke_sound *s, const void *p);          /* a delay setting (not in gke_fields) */
/* A track's EQ response in dB at n log-spaced frequencies lo..hi Hz (control task). */
void gke_eq_curve(const struct gke_track *t, float lo, float hi, unsigned n, float *db);
int32_t gke_field_get(const struct gke_field *f);
void gke_field_set(const struct gke_field *f, int32_t v);               /* clamped to lo..hi */

/* Device-wide settings (the GLOBAL pages), not part of a song. Channels 0-15, 16 = off. */
struct gke_global {
    uint8_t in_drum, in_bass;    /* MIDI input channels */
    uint8_t map;                 /* drum notes in and out: 0 General MIDI, 1 lanes on C1..G1 (36..43) */
    uint8_t fixed;               /* 1: incoming notes at velocity 100 */
    uint8_t out_drum, out_bass;  /* MIDI output channels */
    uint8_t out_notes;           /* bit 0 the drums, bit 1 the bass go out as notes */
    uint8_t follow;              /* follow incoming MIDI clock (the FM1 clock setting EXT) */
    uint8_t transport_in;        /* internal clock: start / stop from MIDI */
    uint8_t limiter;             /* the master limiter on */
    int8_t ceiling;              /* its threshold, dB (-12..0) */
    /* Bass arpeggiator: the held bass notes (keys, MIDI in) play in turn, in time with the song. */
    uint8_t arp_on, arp_rate;    /* rate: 1/4 1/8 1/8T 1/16 1/16T 1/32 */
    uint8_t arp_dir;             /* UP DOWN UP-DOWN RANDOM AS PLAYED */
    uint8_t arp_range;           /* octaves - 1 (0..3) */
    uint8_t arp_gate;            /* 25 50 75 100 % (0..3); 100 = legato */
    uint8_t arp_hold;            /* the chord stays after the keys are let go */
    /* The REC page (gk.c; the engine does not read them). */
    uint8_t rec_quant;           /* OFF 1/16 1/16T 1/8 1/8T GRID (the pattern's own) */
    uint8_t rec_vel;             /* AS PLAYED, FIXED 100, FIXED 127 */
    uint8_t rec_mode;            /* OVERDUB, REPLACE, LANE */
    uint8_t rec_click;           /* metronome: OFF, REC, ALWAYS, REC + 1 BAR / 2 BARS count-in */
    uint8_t click_lvl;           /* 0 OFF, n: (n - 31) dB */
};
enum { GKE_ARP_RATES = 6, GKE_ARP_DIRS = 5 };
void gke_global_set(const struct gke_global *g);
/* MIDI routing task: a short message (notes, clock, start / stop) for the engine. */
void gke_midi_push(const uint8_t *m, unsigned n);
unsigned gke_ext_tempo10(void);   /* the followed MIDI clock's tempo x 10, 0 = none */

/* Control task. */
void gke_init(const struct gk_pattern (*patterns)[GK_SLOTS]);
void gke_publish(const struct gke_sound *s);    /* new settings to the audio */
/* Sampled kit: bind 8 SEA5 pads (lane order) or NULL, copied into RAM. */
void gke_samples_bind(const uint8_t *const data[GK_LANES], const uint32_t bytes[GK_LANES], const uint32_t frames[GK_LANES]);

/* Transport, as the web app's P state. Control task; short interrupt locks. */
struct gke_transport {
    uint8_t running, scene, slot, active_var, q_var, q_fill, q_outro, q_scene, mute_d, mute_b;
    uint8_t step, length;   /* step in the playing pattern, pattern length in steps */
    uint8_t loop;           /* the slot repeats (SEQ page) */
};
void gke_transport_read(struct gke_transport *t);
void gke_start(unsigned scene, unsigned slot);
void gke_stop(void);
void gke_queue(unsigned which, unsigned value);  /* 0 var, 1 fill, 2 outro, 3 scene (GK_NONE clears) */
void gke_set_active_var(unsigned var);
void gke_loop(unsigned on);   /* 1: the playing slot repeats (SEQ page); queued choices replace it at the pattern's end */
void gke_mute(unsigned bass, unsigned on);
/* Live recording and the metronome. */
void gke_click(float gain);                        /* the tick on each beat while the song plays (0 = off) */
void gke_count_in(unsigned scene, unsigned slot, unsigned beats, float gain);   /* click the beats, then start */
unsigned gke_count_left(void);                     /* count-in beats still to click (0 = none) */
int gke_play_pos16(void);                          /* the playhead in 1/16 ticks, -1 stopped */
void gke_rec_skip(unsigned tick, unsigned lanes);  /* the lanes (8 = bass) played live: not again on this tick */
/* Audition (pads, keys): drum lane or bass note now. */
void gke_drum_hit(unsigned lane, unsigned velocity);
void gke_drum_release(unsigned lane);   /* the lane's held hit let go: its RELEASE starts */
void gke_bass_note(unsigned note, unsigned velocity);  /* velocity 0 = release that note */
unsigned gke_arp_count(void);                   /* bass notes the arpeggiator holds */
unsigned gke_hits_take(void);                   /* lanes (bits 0-15) and bass (bit 16) played since the last call */
/* The bass as it leaves its strip, the last GKE_SCOPE_N samples at 44.1 kHz / 8 (46 ms), oldest first: the bass
 * keyboard page's scope. Control task; the audio may write while it copies (a torn picture, never a fault). */
enum { GKE_SCOPE_N = 256 };
void gke_bass_scope(int16_t *out);
unsigned gke_bass_now(void);                    /* the bass note sounding, 255 none */
unsigned gke_reduction_x10(unsigned which);      /* the same in tenths of a dB */
int gke_meter_db(unsigned which);                /* 0 drum, 1 bass track: its peak level, dBFS (-60..0) */

/* Audio interrupt: FM1_BLOCK_FRAMES stereo Q23 frames. */
FM1_AUDIO_CODE void gke_render(int32_t *out);
/* The CPU page's breakdown of the slowest block since gke_prof_reset (FM-1 only; the web build reads 0s):
 * per mille of a block for the triggers and MIDI, the drum voices, the bass and click, the lane compressors,
 * the strips and meters, the FX, the limiter; and the drum voices sounding in that block. */
enum { GKE_PROF_SETUP, GKE_PROF_DRUMS, GKE_PROF_BASS, GKE_PROF_COMP, GKE_PROF_STRIPS, GKE_PROF_FX, GKE_PROF_OUT, GKE_PROF_N };
void gke_prof_read(unsigned permille[GKE_PROF_N], unsigned *voices);
void gke_prof_reset(void);
/* Measuring only (SysEx 25; 0 = normal): parts of the engine skipped, to time them. */
enum { GKE_BYPASS_FX = 1, GKE_BYPASS_STRIPS = 2, GKE_BYPASS_COMP = 4, GKE_BYPASS_SENDS = 8, GKE_BYPASS_TONE = 16, GKE_BYPASS_VOICES = 32, GKE_BYPASS_FETCH = 64 };
extern volatile uint8_t gke_debug_bypass;
#if defined(GK_SD) && GK_SD
/* the guitar basses' sample sets (app/bass_smp.h, app/board/bass_sd.c): the control task's view */
struct bsmp_link; struct bsmp_mem;
extern struct bsmp_link gke_bsmp_link;
struct bsmp_mem *gke_bsmp_mem(void);   /* over the plucked strings' memory: bsmp_link.state 1 before writing it */
unsigned gke_bass_want(void);          /* the bass preset published, if a guitar bass (GKE_GTR), else 255 */
#endif
#endif

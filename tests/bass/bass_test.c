/* SPDX-License-Identifier: GPL-3.0-only WITH GPL-3.0-linking-exception */
/* Groove Keystone's card library on the host (tests/bass/run.sh): a bass set made by tools/bass/gkbass.c and kits made
 * by tools/kits/gkkit.c from test tones, put on fm1-base's modelled card (third_party/sd/tests) with FAT32, then
 * app/board/bass_sd.c, app/samples.c over a modelled Flash and the voice of app/bass_smp.h as the engine runs them:
 *   - the lists: GK/BASS and GK/DRUMS by their headers' names, other files left out;
 *   - a kit copied into the sample bank when wanted (after the list settles), replacing the one there, not again
 *     when it's there; another chosen while copying: that one; a damaged one left out, the bank not bound;
 *   - the set listed; loaded once a guitar bass wants it, dropped for a synth bass;
 *   - a note's sound bit for bit the decoder's (SEA5) while the card keeps up, the rings never overwritten early;
 *   - the card late: that chunk silent, counted, then the sound again; pulled: the set dropped, the plucked string. */
#define GK_SD 1
#define GK_SD_HOST 1
#define FF_USE_MKFS 1
#define FM1_HOST_TEST 1
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned lcd_busy;
static void gk_test_lcd_sync(void) { lcd_busy = 0; }
#include "../../app/board/sd_card.c"

/* ---- the engine's side, as gke.c has it ---- */
#include "../../app/gke.h"
#include "gke_dqt.inc"
#include "../../app/bass_smp.h"
static union { struct { float line[2][1560]; int16_t tmp[1536]; } ks; struct bsmp_mem smp; } bmem;   /* as gke.c */
struct bsmp_link gke_bsmp_link;
struct bsmp_mem *gke_bsmp_mem(void) { return &bmem.smp; }
static unsigned want = 255;
unsigned gke_bass_want(void) { return want; }
static struct gke_bass_preset presets[16];
const struct gke_bass_preset *gke_bass_preset(unsigned i) { return i < 16 ? &presets[i] : NULL; }
static unsigned unbinds;
void gke_samples_bind(const uint8_t *const data[GK_LANES], const uint32_t bytes[GK_LANES], const uint32_t frames[GK_LANES])
{ (void)bytes; (void)frames; if (!data) unbinds++; }
/* gk.c's side: the card files the song wants */
static const char *want_kit, *want_bass;
static unsigned running;   /* the sequencer playing: the card isn't asked for */
void gke_transport_read(struct gke_transport *t) { memset(t, 0, sizeof *t); t->running = (uint8_t)running; }
const char *gk_card_want(unsigned kits) { return kits ? want_kit : want_bass; }

#include "../../app/instrument.h"
/* ---- the user area's Flash (NOR: erased to 1s, written to 0s), for app/samples.c ---- */
static uint8_t flash[GROOVE_FLASH_BYTES];
static uint32_t now_ms, erases;
static uint32_t calls;
uint32_t fm1_millis(void) { return now_ms + ++calls / 8; }   /* (time passes inside a poll too) */
uint32_t fm1_flash_size(void) { return GROOVE_FLASH_BYTES; }
int fm1_flash_read(uint32_t o, void *d, size_t n) { if (o + n > sizeof flash) return -1; memcpy(d, flash + o, n); return 0; }
int gke_flash_write(uint32_t o, const void *d, size_t n)
{ if (o + n > sizeof flash) return -1; for (size_t i = 0; i < n; ++i) flash[o + i] &= ((const uint8_t *)d)[i]; return 0; }
int gke_flash_erase(uint32_t o) { if (o % 4096 || o >= sizeof flash) return -1; memset(flash + o, 0xff, 4096); erases++; return 0; }
const uint8_t *fm1_flash_map(uint32_t o, size_t n) { return o + n <= sizeof flash ? flash + o : NULL; }
int fm1_flash_invalidate(uint32_t o, size_t n) { (void)o; (void)n; return 0; }
void fm1_engine_pause(void) {}
void groove_samples_stop(void) {}
void fm1_engine_stop(void) {}
void fm1_engine_resume(void) {}
void groove_edit_record(unsigned enabled, unsigned track, unsigned step) { (void)enabled; (void)track; (void)step; }
int sampledrum_bind(unsigned pad, const uint8_t *data, unsigned bytes, unsigned frames, const char *name)
{ (void)pad; (void)data; (void)bytes; (void)frames; (void)name; return 0; }
uint32_t groove_crc32(uint32_t crc, const void *data, unsigned bytes)
{
    const uint8_t *p = data;
    while (bytes--) { crc ^= *p++; for (int k = 0; k < 8; ++k) crc = crc >> 1 ^ (0xedb88320u & (0u - (crc & 1u))); }
    return crc;
}
#include "../../app/samples.c"
#include "../../app/board/bass_sd.c"
static unsigned settle(void)   /* polls, 10 ms apart, until the wanted kit is settled and copied */
{
    unsigned n = 0;
    for (uint32_t t0 = fm1_millis(); n < 5000 && (fm1_millis() - t0 < 800 || gk_card_busy()); ++n) { now_ms += 10; gk_bass_sd_poll(); }
    return n;
}

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

enum { FS = 44100, ROOTS = 5 };
static const uint8_t roots[ROOTS] = {28, 33, 40, 45, 52};
static uint8_t *set_bytes; static uint32_t set_size;
static uint8_t *kit_bytes[2]; static uint32_t kit_size_of[2];
static uint8_t *slurp(const char *path, uint32_t *size)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END); *size = (uint32_t)ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *b = malloc(*size);
    if (fread(b, 1, *size, f) != *size) { free(b); b = NULL; }
    fclose(f);
    return b;
}
static void card_put(const char *name, const uint8_t *b, uint32_t n)
{
    FIL f; UINT w;
    CHECK(f_open(&f, name, FA_CREATE_ALWAYS | FA_WRITE) == FR_OK);
    CHECK(f_write(&f, b, n, &w) == FR_OK && w == n);
    CHECK(f_close(&f) == FR_OK);
}

static void write_wav(const char *path, unsigned root, unsigned frames)
{
    FILE *f = fopen(path, "wb");
    uint8_t h[44] = "RIFF....WAVEfmt ";
    uint32_t v[] = {16, 0x00010001u, 32000, 64000, 0x00100002u};
    memcpy(h + 16, v, 20); memcpy(h + 36, "data", 4);
    uint32_t n = frames * 2, r = n + 36;
    memcpy(h + 4, &r, 4); memcpy(h + 40, &n, 4);
    fwrite(h, 1, 44, f);
    double hz = 440.0 * pow(2.0, ((int)root - 69) / 12.0);
    for (unsigned i = 0; i < 300; ++i) { int16_t z = 0; fwrite(&z, 2, 1, f); }   /* the silence gkbass cuts */
    for (unsigned i = 300; i < frames; ++i) {
        double t = (i - 300) / 32000.0, e = exp(-t * 1.5);
        int16_t s = (int16_t)(9000 * e * (sin(2 * M_PI * hz * t) + 0.3 * sin(6 * M_PI * hz * t)));
        fwrite(&s, 2, 1, f);
    }
    fclose(f);
}
static void make_set(const char *tool, const char *dir)
{
    char cmd[4096], arg[256];
    snprintf(cmd, sizeof cmd, "%s %s/T.GKB \"TEST BASS\"", tool, dir);
    for (unsigned z = 0; z < ROOTS; ++z) {
        snprintf(arg, sizeof arg, "%s/t%u.wav", dir, z);
        write_wav(arg, roots[z], 32000 * (z == 2 ? 4 : 1) + 300);      /* one longer than 3 s: kept to 3 s */
        snprintf(cmd + strlen(cmd), sizeof cmd - strlen(cmd), " %u:%s", roots[z], arg);
    }
    CHECK(system(cmd) == 0);
    snprintf(arg, sizeof arg, "%s/T.GKB", dir);
    FILE *f = fopen(arg, "rb");
    fseek(f, 0, SEEK_END); set_size = (uint32_t)ftell(f); fseek(f, 0, SEEK_SET);
    set_bytes = malloc(set_size);
    CHECK(fread(set_bytes, 1, set_size, f) == set_size);
    fclose(f);
}
static void card_with(const char *name)   /* a 64 MiB FAT32 card; the set at name (NULL: none) */
{
    static uint8_t work[4096];
    MKFS_PARM opt = {FM_FAT32, 0, 0, 0, 0};
    free(sdm.img); memset(&sdm, 0, sizeof sdm);
    sdm.sectors = 131072; sdm.img = calloc(sdm.sectors, 512); sdm.hc = sdm.v2 = sdm.idle = 1; sdm.init_left = 3;
    plat_sd_stop();
    CHECK(plat_sd_start() == SD_E_NOFS);
    CHECK(f_mkfs("", &opt, work, sizeof work) == FR_OK);
    CHECK(plat_sd_start() == 0);
    CHECK(f_mkdir("GK") == FR_OK && f_mkdir("GK/BASS") == FR_OK && f_mkdir("GK/DRUMS") == FR_OK);
    if (name) card_put(name, set_bytes, set_size);
    scanned = 0; loaded = NONE; memset(count, 0, sizeof count); failed[0] = failed[1] = 0;
    kit_copy = kit_seen = NONE;
    memset(&gke_bsmp_link, 0, sizeof gke_bsmp_link);
}
/* the zone's whole sound, as the device's decoder makes it */
static int16_t *decoded(unsigned z)
{
    const uint8_t *h = set_bytes + 32 + 16 * z;
    uint32_t frames = bsmp_rd32(h + 4), off = bsmp_rd32(h + 8), chunks = bsmp_rd32(h + 12);
    int16_t *pcm = calloc(chunks, 320 * 2);
    for (uint32_t c = 0; c < chunks; ++c) CHECK(fm1_sea_decode(set_bytes + off + c * 228, 228, 5, gke_dqt, pcm + c * 320) == 0);
    (void)frames;
    return pcm;
}
static float play(unsigned note, unsigned samples, unsigned poll_every, float *out)   /* bass_sd polled every n samples */
{
    float peak = 0;
    bsmp_note(&bmem.smp, &gke_bsmp_link, note, 1.0f, 1.0f, 1, 1.0f, 0.0f, 0.5f);   /* rate 1, envelope flat 1 */
    for (unsigned k = 0; k < samples; ++k) {
        if (poll_every && k % poll_every == 0) gk_bass_sd_poll();
        float x = bsmp_tick(&bmem.smp, &gke_bsmp_link, gke_dqt, 1.0f);
        if (out) out[k] = x;
        if (fabsf(x) > peak) peak = fabsf(x);
    }
    return peak;
}

int main(int argc, char **argv)
{
    static float out[3 * FS];
    if (argc < 4) { printf("usage: bass_test GKBASS DIR GKKIT\n"); return 2; }
    for (unsigned i = 8; i < 16; ++i) presets[i].p.type = GKE_GTR;
    presets[0].p.type = GKE_MOOG;
    printf("bass: a set from test tones (%u sounds)\n", ROOTS);
    make_set(argv[1], argv[2]);
    CHECK(bsmp_parse(&bmem.smp, set_bytes, set_size) == 0 && bmem.smp.zones == ROOTS);
    CHECK(bmem.smp.zone[2].frames == 3 * 32000);                     /* 4 s kept to 3 */
    CHECK(bmem.smp.zone[0].frames > 31990 && bmem.smp.zone[0].frames <= 32016);   /* the silence cut, 16 frames left */
    set_bytes[40] ^= 1;
    CHECK(bsmp_parse(&bmem.smp, set_bytes, set_size) == -1);         /* the CRC */
    set_bytes[40] ^= 1;
    CHECK(bsmp_parse(&bmem.smp, set_bytes, set_size - 512) == -1);   /* cut short */

    printf("bass: no set on the card\n");
    card_with(NULL);
    want = 8; want_bass = "FINGER";
    gk_bass_sd_poll();
    CHECK(gk_card_count(0) == 0 && gke_bsmp_link.state == 0);

    printf("bass: FINGER on the card (and a file that isn't a set)\n");
    card_with("GK/BASS/FINGER.GKB");
    card_put("GK/BASS/JUNK.GKB", (const uint8_t *)"not a bass set at all", 21);
    card_put("GK/BASS/README.TXT", set_bytes, 600);
    want = 255;
    gk_bass_sd_poll();
    CHECK(gk_card_count(0) == 1 && !strcmp(gk_card_name(0, 0), "TEST BASS") && !strcmp(gk_card_file(0, 0), "FINGER"));
    CHECK(gk_card_find(0, "FINGER", NULL) == 0 && gk_card_find(0, NULL, "TEST BASS") == 0 && gk_card_find(0, "PICK", NULL) < 0);
    CHECK(gke_bsmp_link.state == 0);                                 /* a synth bass: no set loaded */
    want = 8; want_bass = NULL;
    gk_bass_sd_poll();
    CHECK(gke_bsmp_link.state == 0);                                 /* a guitar bass, no card set chosen */
    want_bass = "FINGER";
    gk_bass_sd_poll();
    CHECK(gke_bsmp_link.state == 2 && loaded == 0);
    CHECK(memcmp(bmem.smp.head[3], set_bytes + bmem.smp.zone[3].offset, BSMP_HEAD * BSMP_CHUNK) == 0);

    printf("bass: notes as the decoder has them, the card polled every 5 ms\n");
    for (unsigned z = 0; z < ROOTS; ++z) {
        int16_t *ref = decoded(z);
        uint32_t frames = bmem.smp.zone[z].frames, bad = 0, under = gke_bsmp_link.underruns;
        memset(out, 0, sizeof out);
        play(roots[z], frames + 100, 220, out);
        for (uint32_t i = 0; i + 1 < frames; ++i) if (out[i] != ref[i] / 32768.0f) bad++;
        CHECK(bad == 0);
        CHECK(gke_bsmp_link.underruns == under);
        CHECK(!bmem.smp.v[0].on && !bmem.smp.v[1].on);              /* ended at the sound's end */
        free(ref);
    }

    printf("bass: notes over each other, cut after 30 ms\n");
    {
        int16_t *ref = decoded(4);
        uint32_t under = gke_bsmp_link.underruns;
        for (unsigned i = 0; i < 6; ++i) play(roots[i % ROOTS] + 1, 1323, 220, NULL);
        play(roots[4], 20000, 220, out);
        unsigned bad = 0;
        for (unsigned i = 2000; i < 20000; ++i) if (out[i] != ref[i] / 32768.0f) bad++;   /* (the cut note gone by then) */
        CHECK(bad == 0);
        CHECK(gke_bsmp_link.underruns == under);
        free(ref);
    }

    printf("bass: the card 120 ms late\n");
    {
        uint32_t under = gke_bsmp_link.underruns;
        bsmp_note(&bmem.smp, &gke_bsmp_link, roots[1], 1.0f, 1.0f, 1, 1.0f, 0.0f, 0.5f);
        float late = 0, after = 0;
        for (unsigned k = 0; k < 20000; ++k) {
            if (k >= 5292 && k % 220 == 0) gk_bass_sd_poll();
            float x = fabsf(bsmp_tick(&bmem.smp, &gke_bsmp_link, gke_dqt, 1.0f));
            if (k > 2000 && k < 5292 && x > late) late = x;
            if (k > 8000 && x > after) after = x;
        }
        printf("  %u chunks late, silent: %s; then the sound again: %s\n", gke_bsmp_link.underruns - under,
               late == 0 ? "yes" : "no", after > 0.05f ? "yes" : "no");
        CHECK(gke_bsmp_link.underruns > under && late == 0 && after > 0.05f);
    }

    printf("bass: a synth bass, then back\n");
    want = 255; gk_bass_sd_poll();
    CHECK(gke_bsmp_link.state == 0 && loaded == NONE);
    want = 8; want_bass = "PICK"; gk_bass_sd_poll();                  /* a set not on the card */
    CHECK(gke_bsmp_link.state == 0);
    want_bass = "FINGER"; gk_bass_sd_poll();
    CHECK(gke_bsmp_link.state == 2);

    printf("bass: the card pulled while a note plays\n");
    bsmp_note(&bmem.smp, &gke_bsmp_link, roots[2], 1.0f, 1.0f, 1, 1.0f, 0.0f, 0.5f);
    sdm.absent = 1;
    for (unsigned k = 0; k < 8000; ++k) {
        if (k % 220 == 0) gk_bass_sd_poll();
        if (gke_bsmp_link.state == 2) bsmp_tick(&bmem.smp, &gke_bsmp_link, gke_dqt, 1.0f);
    }
    CHECK(gke_bsmp_link.state == 0 && loaded == NONE && !gk_card_ready() && gk_card_count(0) == 0);   /* the card gone */
    CHECK(!sdm.open);
    sdm.absent = 0;

    printf("kits: two on the card, copied into the sample bank\n");
    {
        char cmd[4096], a[512];
        for (unsigned k = 0; k < 2; ++k) {
            snprintf(cmd, sizeof cmd, "%s %s/K%u.GKK \"%s\"", argv[3], argv[2], k, k ? "ALPHA KIT" : "ZULU KIT");
            for (unsigned l = 0; l < 8; ++l) {
                snprintf(a, sizeof a, "%s/k%u%u.wav", argv[2], k, l);
                write_wav(a, 40 + 7 * l + k, 32000 / (l + 2) + 300);
                snprintf(cmd + strlen(cmd), sizeof cmd - strlen(cmd), " %s", l == 6 && k ? "-" : a);
            }
            CHECK(system(cmd) == 0);
            snprintf(a, sizeof a, "%s/K%u.GKK", argv[2], k);
            kit_bytes[k] = slurp(a, &kit_size_of[k]);
            CHECK(kit_bytes[k] != NULL);
        }
    }
    card_with(NULL);
    card_put("GK/DRUMS/ZULU.GKK", kit_bytes[0], kit_size_of[0]);
    card_put("GK/DRUMS/ALPHA.GKK", kit_bytes[1], kit_size_of[1]);
    {
        uint8_t *bad = malloc(kit_size_of[1]);
        memcpy(bad, kit_bytes[1], kit_size_of[1]); bad[5000] ^= 0x10;   /* a sound's byte: the bank's CRC fails */
        memcpy(bad + 932, "BROKEN KIT\0\0\0\0\0", 15);
        card_put("GK/DRUMS/BROKEN.GKK", bad, kit_size_of[1]);
        free(bad);
    }
    card_put("GK/DRUMS/BASS.GKK", set_bytes, 2048);                    /* not a kit */
    groove_samples_init();
    memset(flash, 0xff, sizeof flash);
    want = 255; want_bass = NULL; want_kit = NULL;
    gk_bass_sd_poll();
    CHECK(gk_card_count(1) == 3);
    CHECK(!strcmp(gk_card_name(1, 0), "ALPHA KIT") && !strcmp(gk_card_name(1, 1), "BROKEN KIT") && !strcmp(gk_card_name(1, 2), "ZULU KIT"));
    CHECK(!strcmp(gk_card_file(1, 0), "ALPHA") && gk_card_find(1, NULL, "ZULU KIT") == 2);
    /* the kit wanted: nothing while the list settles, then copied a slice each poll */
    want_kit = "ZULU";
    unsigned polls = 0, unb = unbinds;
    for (unsigned t = 0; t < 500; t += 10) { now_ms += 10; gk_bass_sd_poll(); }
    CHECK(!gk_card_busy() && groove_samples_status() != 3);             /* the list may still be scrolling */
    polls = settle();
    CHECK(unbinds > unb);
    CHECK(groove_samples_status() == 2 && groove_samples_kit_name() && !strcmp(groove_samples_kit_name(), "ZULU KIT"));
    CHECK(groove_samples_size() == kit_size_of[0]);
    /* (the commit word as the bank has it: 0) */
    CHECK(!memcmp(flash + GROOVE_SAMPLE_OFFSET, kit_bytes[0], 16) && !memcmp(flash + GROOVE_SAMPLE_OFFSET + 20, kit_bytes[0] + 20, kit_size_of[0] - 20));
    {
        const uint8_t *d; uint32_t b, f;
        CHECK(groove_samples_entry(0, &d, &b, &f) == 0 && f > 0);
        CHECK(groove_samples_entry(8, &d, &b, &f) != 0);
    }
    printf("  ZULU KIT copied in %u polls\n", polls);
    uint32_t e = erases;
    for (unsigned i = 0; i < 100; ++i) { now_ms += 10; gk_bass_sd_poll(); }
    CHECK(erases == e && !gk_card_busy());                             /* there already: not again */
    /* the bank found there at boot: not copied again either */
    groove_samples_init();
    for (unsigned i = 0; i < 200 && groove_samples_status() == 1; ++i) groove_samples_poll();
    CHECK(groove_samples_status() == 2);
    scanned = 0; count[0] = count[1] = 0; kit_seen = NONE;
    for (unsigned i = 0; i < 100; ++i) { now_ms += 10; gk_bass_sd_poll(); }
    CHECK(erases == e);
    /* another kit chosen while one is copied: that one instead */
    want_kit = "ALPHA";
    for (unsigned i = 0; i < 300 && !(gk_card_busy() && kit_pos > 4096); ++i) { now_ms += 10; gk_bass_sd_poll(); }
    CHECK(gk_card_busy() && kit_pos < kit_size);
    want_kit = "ZULU";
    settle();
    CHECK(groove_samples_kit_name() && !strcmp(groove_samples_kit_name(), "ZULU KIT"));
    want_kit = "ALPHA";
    settle();
    CHECK(groove_samples_kit_name() && !strcmp(groove_samples_kit_name(), "ALPHA KIT"));
    {
        const uint8_t *d; uint32_t b, f;
        CHECK(groove_samples_entry(6, &d, &b, &f) != 0 && groove_samples_entry(7, &d, &b, &f) == 0);   /* its lane 7 silent */
    }
    /* a damaged kit: copied, refused at the end, left out after */
    want_kit = "BROKEN";
    settle();
    CHECK(groove_samples_status() == 4 && !groove_samples_kit_name() && (failed[1] >> 1 & 1u));
    e = erases;
    for (unsigned i = 0; i < 200; ++i) { now_ms += 10; gk_bass_sd_poll(); }
    CHECK(erases == e && !gk_card_busy());
    want_kit = "ZULU";
    settle();
    CHECK(groove_samples_kit_name() && !strcmp(groove_samples_kit_name(), "ZULU KIT"));
    /* songs: GK/SONGS made on the first save, written through ~SAVE.TMP, listed by their names */
    {
        FILINFO fi;
        uint8_t img[64], back[16];
        CHECK(gk_card_ready() && gk_card_count(GK_CARD_SONGS) == 0);
        memset(img, 0, sizeof img); memcpy(img, "GKS4", 4); memcpy(img + 16, "MY SONG", 7);
        CHECK(gk_card_open(GK_CARD_SONGS, NULL, 1) == 0 && gk_card_open(GK_CARD_SONGS, NULL, 1) == -1);   /* one at a time */
        CHECK(gk_card_write(16, img + 16, 48) == 0 && gk_card_write(0, img, 16) == 0);   /* body, then header */
        CHECK(!strcmp(gk_card_new_file(GK_CARD_SONGS, "MY SONG"), "MYSONG"));
        CHECK(gk_card_close("MYSONG") == 0);
        CHECK(f_stat(GK_SD_SONGS "/~SAVE.TMP", &fi) == FR_NO_FILE && f_stat(GK_SD_SONGS "/MYSONG.GKS", &fi) == FR_OK && fi.fsize == 64);
        CHECK(gk_card_count(GK_CARD_SONGS) == 1 && !strcmp(gk_card_name(GK_CARD_SONGS, 0), "MY SONG") && !strcmp(gk_card_file(GK_CARD_SONGS, 0), "MYSONG"));
        CHECK(!strcmp(gk_card_new_file(GK_CARD_SONGS, "MY SONG"), "MYSONG"));          /* its own file */
        CHECK(!strcmp(gk_card_new_file(GK_CARD_SONGS, "My Song!"), "MYSONG01"));       /* another song, the same letters */
        CHECK(!strcmp(gk_card_new_file(GK_CARD_SONGS, "A VERY LONG NAME"), "AVERYLON"));
        CHECK(!strcmp(gk_card_new_file(GK_CARD_SONGS, "..."), "SONG"));
        /* the 16-letter name kept whole; a junk .GKS left out */
        memcpy(img + 16, "SIXTEEN LETTERS!", 16);
        CHECK(gk_card_open(GK_CARD_SONGS, NULL, 1) == 0 && gk_card_write(0, img, 64) == 0 && gk_card_close("SIXTEEN") == 0);
        card_put(GK_SD_SONGS "/JUNK.GKS", set_bytes, 64);
        scan(GK_CARD_SONGS);
        CHECK(gk_card_count(GK_CARD_SONGS) == 2 && !strcmp(gk_card_name(GK_CARD_SONGS, 1), "SIXTEEN LETTERS!"));
        /* saved over: the file keeps its place; a save that fails leaves the old song */
        memcpy(img + 16, "ANOTHER\0", 8);
        CHECK(gk_card_open(GK_CARD_SONGS, NULL, 1) == 0 && gk_card_write(0, img, 64) == 0 && gk_card_close("MYSONG") == 0);
        CHECK(gk_card_count(GK_CARD_SONGS) == 2 && !strcmp(gk_card_name(GK_CARD_SONGS, 0), "ANOTHER") && gk_card_find(GK_CARD_SONGS, "MYSONG", NULL) == 0);
        CHECK(gk_card_open(GK_CARD_SONGS, NULL, 1) == 0 && gk_card_write(0, "GKS4", 4) == 0 && gk_card_close(NULL) == -1);
        CHECK(f_stat(GK_SD_SONGS "/~SAVE.TMP", &fi) == FR_NO_FILE && gk_card_count(GK_CARD_SONGS) == 2);
        CHECK(gk_card_open(GK_CARD_SONGS, "MYSONG", 0) == 0 && gk_card_read(16, back, 8) == 0 && !memcmp(back, "ANOTHER", 8));
        CHECK(gk_card_read(60, back, 8) == -1 && gk_card_write(0, img, 4) == -1);   /* past its end; not written */
        CHECK(gk_card_close(NULL) == 0 && gk_card_open(GK_CARD_SONGS, "NOSUCH", 0) == -1);
        printf("  songs: ok\n");
    }
    /* presets: one folder, two kinds by their magic; a name's file taken by either kind */
    {
        uint8_t back[16], pb[GK_PRESET_HEAD + 80], pk[GK_PRESET_HEAD + 272];
        memset(pb, 0, sizeof pb); memset(pk, 0, sizeof pk);
        uint32_t mb = GK_PRESET_BASS, mk = GK_PRESET_KIT;
        memcpy(pb, &mb, 4); pb[8] = 7; memcpy(pb + 12, "FAT", 3); memcpy(pb + 28, "FINGER", 6);
        memcpy(pk, &mk, 4); pk[8] = 2; memcpy(pk + 12, "FAT", 3);
        CHECK(gk_card_count(GK_CARD_PRESETS) == 0 && gk_card_count(GK_CARD_PRESETS + 1) == 0);
        CHECK(gk_card_open(GK_CARD_PRESETS, NULL, 1) == 0 && gk_card_write(0, pb, sizeof pb) == 0);
        CHECK(!strcmp(gk_card_new_file(GK_CARD_PRESETS, "FAT"), "FAT") && gk_card_close("FAT") == 0);
        CHECK(gk_card_count(GK_CARD_PRESETS) == 1 && gk_card_count(GK_CARD_PRESETS + 1) == 0);
        CHECK(!strcmp(gk_card_name(GK_CARD_PRESETS, 0), "FAT") && gk_card_base(GK_CARD_PRESETS, 0) == 7 && gk_card_has_card(GK_CARD_PRESETS, 0));
        CHECK(!strcmp(gk_card_new_file(GK_CARD_PRESETS + 1, "FAT"), "FAT01"));   /* the bass preset has FAT.GKP */
        CHECK(gk_card_open(GK_CARD_PRESETS + 1, NULL, 1) == 0 && gk_card_write(0, pk, sizeof pk) == 0 && gk_card_close("FAT01") == 0);
        CHECK(gk_card_count(GK_CARD_PRESETS) == 1 && gk_card_count(GK_CARD_PRESETS + 1) == 1);
        CHECK(gk_card_base(GK_CARD_PRESETS + 1, 0) == 2 && !gk_card_has_card(GK_CARD_PRESETS + 1, 0) && !strcmp(gk_card_file(GK_CARD_PRESETS + 1, 0), "FAT01"));
        CHECK(gk_card_open(GK_CARD_PRESETS + 1, "FAT01", 0) == 0 && gk_card_read(8, back, 1) == 0 && back[0] == 2 && gk_card_close(NULL) == 0);
        FILINFO fi;
        CHECK(f_stat(GK_SD_PRESETS "/~SAVE.TMP", &fi) == FR_NO_FILE && f_stat(GK_SD_PRESETS "/FAT01.GKP", &fi) == FR_OK);
        /* the boot's scan finds both */
        scanned = 0; memset(count, 0, sizeof count);
        gk_bass_sd_poll();
        CHECK(gk_card_count(GK_CARD_PRESETS) == 1 && gk_card_count(GK_CARD_PRESETS + 1) == 1 && gk_card_count(GK_CARD_SONGS) == 2);
        printf("  presets: ok\n");
    }
    /* sequences: GK/SEQS by their magic and names */
    {
        uint8_t q[40];
        memset(q, 0, sizeof q);
        uint32_t m = GK_SEQ_MAGIC;
        memcpy(q, &m, 4); memcpy(q + 16, "BEAT ONE", 8);
        CHECK(gk_card_count(GK_CARD_SEQS) == 0);
        CHECK(gk_card_open(GK_CARD_SEQS, NULL, 1) == 0 && gk_card_write(0, q, sizeof q) == 0);
        CHECK(!strcmp(gk_card_new_file(GK_CARD_SEQS, "BEAT ONE"), "BEATONE") && gk_card_close("BEATONE") == 0);
        card_put(GK_SD_SEQS "/SONGLIKE.GKQ", set_bytes, 64);   /* not a sequence */
        scan(GK_CARD_SEQS);
        CHECK(gk_card_count(GK_CARD_SEQS) == 1 && !strcmp(gk_card_name(GK_CARD_SEQS, 0), "BEAT ONE"));
        CHECK(gk_card_count(GK_CARD_PRESETS) == 1 && gk_card_count(GK_CARD_SONGS) == 2);   /* the others as they were */
        FILINFO fi;
        CHECK(f_stat(GK_SD_SEQS "/~SAVE.TMP", &fi) == FR_NO_FILE && f_stat(GK_SD_SEQS "/BEATONE.GKQ", &fi) == FR_OK);
        printf("  sequences: ok\n");
    }
    /* the card pulled out and put back */
    printf("card: pulled out and put back\n");
    {
        unsigned g = gk_card_generation(), kits = gk_card_count(1);
        want_kit = NULL; want_bass = NULL; want = 255;
        for (unsigned i = 0; i < 50; ++i) { now_ms += 10; gk_bass_sd_poll(); }
        CHECK(gk_card_ready() && !gk_card_busy());
        /* pulled while nothing reads it: noticed within PING_MS */
        sdm.absent = 1;
        uint32_t t0 = now_ms;
        while (gk_card_ready() && now_ms - t0 < 5000) { now_ms += 10; gk_bass_sd_poll(); }
        CHECK(!gk_card_ready() && now_ms - t0 <= PING_MS + 100 && gk_card_generation() != g);
        CHECK(gk_card_count(0) == 0 && gk_card_count(1) == 0 && gk_card_count(GK_CARD_SONGS) == 0 && gk_card_count(GK_CARD_SEQS) == 0);
        CHECK(gk_card_open(GK_CARD_SONGS, NULL, 1) == -1);
        /* asked for while gone: a few ms each time, nothing found */
        uint32_t worst = 0;
        for (unsigned i = 0; i < 600; ++i) { uint32_t m = sdm_ms; now_ms += 10; gk_bass_sd_poll(); if (sdm_ms - m > worst) worst = sdm_ms - m; }
        CHECK(!gk_card_ready());
        printf("  no card: asked for every %u ms, %u ms at most each time\n", (unsigned)RETRY_MS, (unsigned)worst);
        CHECK(worst < 100);
        /* playing: not asked for; stopped: found again within RETRY_MS, the lists as they were */
        sdm.absent = 0; running = 1; g = gk_card_generation();
        for (unsigned i = 0; i < 400; ++i) { now_ms += 10; gk_bass_sd_poll(); }
        CHECK(!gk_card_ready());
        running = 0; t0 = now_ms;
        while (!gk_card_ready() && now_ms - t0 < 5000) { now_ms += 10; gk_bass_sd_poll(); }
        CHECK(gk_card_ready() && now_ms - t0 <= RETRY_MS + 100 && gk_card_generation() != g);
        CHECK(gk_card_count(1) == kits && gk_card_count(GK_CARD_SONGS) == 2 && gk_card_count(GK_CARD_SEQS) == 1 && gk_card_count(GK_CARD_PRESETS) == 1);
        /* pulled while a kit is copied: the half copy dropped; back: the song's kit copied again */
        want_kit = "ALPHA"; settle();
        CHECK(groove_samples_kit_name() && !strcmp(groove_samples_kit_name(), "ALPHA KIT"));
        want_kit = "ZULU";
        for (unsigned i = 0; i < 300 && !(gk_card_busy() && kit_pos > 4096); ++i) { now_ms += 10; gk_bass_sd_poll(); }
        CHECK(gk_card_busy());
        sdm.absent = 1;
        for (unsigned i = 0; i < 100 && gk_card_ready(); ++i) { now_ms += 10; gk_bass_sd_poll(); }
        CHECK(!gk_card_ready() && !gk_card_busy() && groove_samples_status() != 3 && !groove_samples_kit_name());
        sdm.absent = 0;
        for (unsigned i = 0; i < 300 && !gk_card_ready(); ++i) { now_ms += 10; gk_bass_sd_poll(); }
        CHECK(gk_card_ready());
        settle();
        CHECK(groove_samples_kit_name() && !strcmp(groove_samples_kit_name(), "ZULU KIT"));
        /* a card with no FAT file system: asked for less often */
        sdm.absent = 1;
        for (unsigned i = 0; i < 300 && gk_card_ready(); ++i) { now_ms += 10; gk_bass_sd_poll(); }
        CHECK(!gk_card_ready());
        uint8_t *img = sdm.img; sdm.img = calloc(sdm.sectors, 512); sdm.absent = 0;
        for (unsigned i = 0; i < 300; ++i) { now_ms += 10; gk_bass_sd_poll(); }
        CHECK(!gk_card_ready() && (int32_t)(retry_at - now_ms) > (int32_t)(RETRY_MS));
        free(sdm.img); sdm.img = img;
        for (unsigned i = 0; i < 1100 && !gk_card_ready(); ++i) { now_ms += 10; gk_bass_sd_poll(); }
        CHECK(gk_card_ready() && gk_card_count(1) == kits);
        printf("  card: ok\n");
    }
    /* more songs than the other lists hold: up to GK_CARD_SONGS_MAX, by name */
    {
        uint8_t img[64];
        memset(img, 0, sizeof img); memcpy(img, "GKS4", 4);
        unsigned have = gk_card_count(GK_CARD_SONGS);
        for (unsigned k = 0; k < GK_CARD_SONGS_MAX + 5; ++k) {
            char f[32], n[17];
            snprintf(n, sizeof n, "TUNE %03u", 200 - k);
            memset(img + 16, 0, 16); memcpy(img + 16, n, strlen(n));
            snprintf(f, sizeof f, GK_SD_SONGS "/T%03u.GKS", k);
            card_put(f, img, sizeof img);
        }
        scan(GK_CARD_SONGS);
        CHECK(gk_card_count(GK_CARD_SONGS) == GK_CARD_SONGS_MAX);
        unsigned sorted = 1;
        for (unsigned k = 1; k < gk_card_count(GK_CARD_SONGS); ++k) sorted &= strcmp(gk_card_name(GK_CARD_SONGS, k - 1), gk_card_name(GK_CARD_SONGS, k)) <= 0;
        CHECK(sorted && gk_card_count(GK_CARD_SEQS) == 1 && gk_card_count(1) == 3);   /* the other lists as they were */
        printf("  %u songs listed (%u on the card)\n", gk_card_count(GK_CARD_SONGS), GK_CARD_SONGS_MAX + 5 + have);
    }
    printf("bass: RAM: a set %zu bytes over the plucked strings' %zu\n", sizeof(struct bsmp_mem), sizeof bmem.ks);
    printf(fails ? "bass: %d FAILED\n" : "bass: ok\n", fails);
    return fails != 0;
}

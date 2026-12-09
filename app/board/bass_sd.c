/* SPDX-License-Identifier: GPL-3.0-only WITH GPL-3.0-linking-exception */
/* Groove Keystone: the m-card's microSD library (app/bass_sd.h). Once the card is up (the boot check, sd_card.c) it
 * lists the .GKK files in GK/DRUMS and the .GKB files in GK/BASS by the names in their headers. One kit and one bass are loaded at a time:
 * - the kit the song wants is copied into the FM1's sample bank (app/samples.c), a little each poll, replacing the
 *   kit there; a kit already there (its name in the bank) is not copied again. While it's copied the drums play the
 *   engine's sounds (gk.c binds the samples when the bank is whole).
 * - while the bass is a guitar bass and the song wants a card set, the set is loaded over the plucked string's
 *   memory (gke_bsmp_mem) and its notes' sound is fetched as they play (app/bass_smp.h).
 * - the songs in GK/SONGS (NAME.GKS: a song slot's image, gk.c) and the presets in GK/PRESETS (NAME.GKP: a bass
 *   sound or a drum kit, by its magic) are listed by their names; gk.c reads and writes them through gk_card_open ..
 *   gk_card_close. A file is written to ~SAVE.TMP in its folder first, then put in its file's place.
 * A kit or bass file that fails to load or read is left out until the card is read again.
 * The card may go and come back (no card-detect line: it's asked). A call that fails every try takes it for lost
 * (sd.c); stopped and with nothing open, a sector is read every PING_MS to notice a card pulled out. Gone: the lists
 * empty, the kit's copy dropped (the drums play the engine's), the bass set dropped (the plucked string). With no
 * card, stopped, it's asked for every RETRY_MS (a few ms with nothing there; RETRY_BAD_MS for a card that's there
 * but won't start or mount); found, it's read again and the song's kit and bass set load as before. */
#include "../bass_sd.h"
#if GK_SD
#include <stdint.h>
#include <string.h>
#include "gk_sd.h"
#include "../gke.h"
#include "../instrument.h"
#ifndef BSMP_CRC32
#define BSMP_CRC32(p, n) (~groove_crc32(~0U, (p), (n)))   /* (the CRC the songs and banks use) */
#endif
#include "../bass_smp.h"
#include "../../third_party/sd/fatfs/ff.h"

enum { NONE = 255, KIT_NAME_AT = 928 /* "GKK1" + name in the bank header's padding */, BASS_NAME_AT = 16,
       SONG_NAME_AT = 16 /* after the image's record (gk.c) */, PRESET_AT = 8 /* base, count, name, card file */,
       KINDS = 6,
       RETRY_MS = 2000, RETRY_BAD_MS = 10000, PING_MS = 2000,
       KIT_SETTLE_MS = 700 /* the kit list scrolled past: no copy for each kit on the way */, KIT_SLICE_MS = 4, KIT_SLICE_BYTES = 4096 };
struct entry { char file[GK_CARD_FILE], name[GK_CARD_NAME + 1]; uint8_t base, card /* a preset's */; };
/* [0] bass sets, [1] kits, [2] songs, [3] bass presets, [4] kit presets, [5] sequences; each by name, in one pool */
static const uint8_t cap[KINDS] = {GK_CARD_MAX, GK_CARD_MAX, GK_CARD_SONGS_MAX, GK_CARD_MAX, GK_CARD_MAX, GK_CARD_MAX};
enum { POOL = 5 * GK_CARD_MAX + GK_CARD_SONGS_MAX };
static struct entry pool[POOL];
static struct entry *L(unsigned k) { unsigned at = 0; for (unsigned i = 0; i < k; ++i) at += cap[i]; return pool + at; }
static uint8_t count[KINDS], scanned, loaded = NONE;
static FIL song_file;                       /* a song or preset read or written (FF_FS_TINY: no buffer of its own) */
static uint8_t song_open, song_kind;        /* open: 1 read, 2 written */
static uint8_t generation;                  /* one more each time the card comes or goes */
static uint32_t retry_at, pinged;
static uint32_t failed[2];
static FIL kit_file;                        /* the kit being copied (and the lists' reads) */
static uint8_t kit_copy = NONE, kit_seen = NONE;
static uint32_t kit_pos, kit_size, kit_since;
_Static_assert(sizeof(FIL) <= BSMP_CTL, "the open set fits bsmp_mem.ctl");
_Static_assert(GK_CARD_MAX <= 32, "a bit each in failed (the kits and bass sets)");
_Static_assert(GK_CARD_SONGS_MAX <= 255, "count is a byte");

static unsigned kind(unsigned k) { return k < KINDS ? k : 0; }
unsigned gk_card_ready(void) { return scanned == 2; }
unsigned gk_card_generation(void) { return generation; }
unsigned gk_card_count(unsigned kits) { return count[kind(kits)]; }
const char *gk_card_name(unsigned kits, unsigned i) { kits = kind(kits); return i < count[kits] ? L(kits)[i].name : ""; }
const char *gk_card_file(unsigned kits, unsigned i) { kits = kind(kits); return i < count[kits] ? L(kits)[i].file : ""; }
unsigned gk_card_base(unsigned kits, unsigned i) { kits = kind(kits); return i < count[kits] ? L(kits)[i].base : 0; }
unsigned gk_card_has_card(unsigned kits, unsigned i) { kits = kind(kits); return i < count[kits] && L(kits)[i].card; }
int gk_card_find(unsigned kits, const char *file, const char *name)
{
    kits = kind(kits);
    for (unsigned i = 0; i < count[kits]; ++i)
        if (file && file[0] ? !strncmp(L(kits)[i].file, file, GK_CARD_FILE) : name && !strcmp(L(kits)[i].name, name))
            return (int)i;
    return -1;
}
unsigned gk_card_busy(void) { return kit_copy != NONE; }
static const char *const folder[KINDS] = {GK_SD_BASS, GK_SD_DRUMS, GK_SD_SONGS, GK_SD_PRESETS, GK_SD_PRESETS, GK_SD_SEQS};
static const char *const ext[KINDS] = {".GKB", ".GKK", ".GKS", ".GKP", ".GKP", ".GKQ"};
static unsigned is_preset(unsigned k) { return k == GK_CARD_PRESETS || k == GK_CARD_PRESETS + 1; }
static void path(char *p, unsigned kits, const char *file)
{
    strcpy(p, folder[kits]);
    strcat(p, "/");
    strcat(p, file);
    strcat(p, ext[kits]);
}
/* A song image's magic: "GKS2" .. "GKS6" (gk.c). */
static unsigned song_magic(uint32_t m) { return m == 0x32534b47U || m == 0x33534b47U || m == 0x34534b47U || m == 0x35534b47U || m == 0x36534b47U; }
/* GK/DRUMS, GK/BASS or GK/SONGS: each file with its header's magic and a name, in name order. */
static void scan(unsigned kits)
{
    DIR d;
    FILINFO fi;
    count[kits] = 0;
    if (f_opendir(&d, folder[kits]) != FR_OK) return;
    while (count[kits] < cap[kits] && f_readdir(&d, &fi) == FR_OK && fi.fname[0]) {
        const char *dot = strchr(fi.fname, '.');
        if ((fi.fattrib & AM_DIR) || !dot || dot == fi.fname || dot - fi.fname >= GK_CARD_FILE || strcmp(dot, ext[kits]))
            continue;
        struct entry e;
        memset(&e, 0, sizeof e);
        memcpy(e.file, fi.fname, (size_t)(dot - fi.fname));
        char p[32];
        path(p, kits, e.file);
        uint8_t h[4], n[28];
        UINT got = 0, got2 = 0;
        unsigned preset = is_preset(kits);
        unsigned at = kits == 1 ? KIT_NAME_AT : kits == 2 ? SONG_NAME_AT : preset ? PRESET_AT : BASS_NAME_AT,
                 want = kits == 1 ? 20U : preset ? 28U : 16U;
        FIL *f = kits >= 2 ? &song_file : &kit_file;
        unsigned ok = !(kits == 1 && kit_copy != NONE) && !(kits >= 2 && song_open) && f_open(f, p, FA_READ) == FR_OK;
        if (ok) {
            ok = f_read(f, h, 4, &got) == FR_OK && got == 4 && f_lseek(f, at) == FR_OK &&
                 f_read(f, n, want, &got2) == FR_OK && got2 == want;
            f_close(f);
        }
        uint32_t magic = h[0] | h[1] << 8 | (uint32_t)h[2] << 16 | (uint32_t)h[3] << 24;
        if (!ok || (kits == 2 ? !song_magic(magic) : kits == GK_CARD_SEQS ? magic != GK_SEQ_MAGIC && magic != GK_SEQ_MAGIC2 && magic != GK_SEQ_MAGIC3 : preset ? magic != (kits == GK_CARD_PRESETS ? GK_PRESET_BASS : GK_PRESET_KIT)
                                                            : magic != (kits ? 0x53314d46U : BSMP_MAGIC)) || (kits == 1 && memcmp(n, "GKK1", 4)))
            continue;
        const uint8_t *nm = kits == 1 ? n + 4 : preset ? n + 4 : n;
        if (preset) { e.base = n[0]; e.card = n[20] > 32; }
        for (unsigned i = 0; i < (kits == 1 ? 15U : 16U) && nm[i] >= 32 && nm[i] < 127; ++i) e.name[i] = (char)nm[i];
        if (!e.name[0]) memcpy(e.name, e.file, sizeof e.file);
        unsigned k = count[kits]++;
        while (k && strcmp(L(kits)[k - 1].name, e.name) > 0) { L(kits)[k] = L(kits)[k - 1]; --k; }
        L(kits)[k] = e;
    }
    f_closedir(&d);
}

/* ------------------------------------------------------------------ kits */
static void kit_stop(unsigned bad)
{
    f_close(&kit_file);
    if (groove_samples_status() == 3) groove_samples_cancel();
    if (bad && kit_copy != NONE) failed[1] |= 1u << kit_copy;
    kit_copy = NONE;
}
static void kit_poll(void)
{
    const char *want = gk_card_want(1);
    int i = want ? gk_card_find(1, want, NULL) : -1;
    unsigned w = i < 0 || (failed[1] >> i & 1u) ? NONE : (unsigned)i;
    if (w != kit_seen) { kit_seen = (uint8_t)w; kit_since = fm1_millis(); }
    if (kit_copy != NONE && kit_copy != w) kit_stop(0);          /* another kit chosen: that one instead */
    if (w == NONE) return;
    if (kit_copy == NONE) {
        const char *have = groove_samples_kit_name();
        if (have && !strcmp(have, L(1)[w].name)) return;       /* in the bank already */
        if (groove_samples_status() == 3 || fm1_millis() - kit_since < KIT_SETTLE_MS) return;
        char p[32];
        path(p, 1, L(1)[w].file);
        if (f_open(&kit_file, p, FA_READ) != FR_OK) { failed[1] |= 1u << w; return; }
        kit_size = (uint32_t)f_size(&kit_file);
        static const uint32_t zero[GK_LANES];
        gke_samples_bind(NULL, zero, zero);                       /* the drums leave the bank before it's rewritten */
        kit_copy = (uint8_t)w; kit_pos = 0;
        if (kit_size > GROOVE_GK_SAMPLE_LIMIT || groove_samples_begin(kit_size)) { kit_stop(1); return; }
    }
    uint32_t t0 = fm1_millis();
    uint8_t b[128];
    for (unsigned done = 0; kit_pos < kit_size && done < KIT_SLICE_BYTES && fm1_millis() - t0 < KIT_SLICE_MS; done += sizeof b) {
        UINT n = kit_size - kit_pos < sizeof b ? kit_size - kit_pos : sizeof b, got = 0;
        if (f_read(&kit_file, b, n, &got) != FR_OK || got != n || groove_samples_write(kit_pos, b, n)) { kit_stop(1); return; }
        kit_pos += n;
    }
    if (kit_pos < kit_size) return;
    f_close(&kit_file);
    unsigned bad = groove_samples_finish() != 0;
    if (bad) { failed[1] |= 1u << kit_copy; if (groove_samples_status() == 3) groove_samples_cancel(); }
    kit_copy = NONE;                                              /* gk.c sees the new bank and binds it */
}

/* ------------------------------------------------------------------ bass */
static int file_read(void *ctx, uint32_t offset, void *buf, uint32_t bytes)
{
    UINT n;
    return f_lseek((FIL *)ctx, offset) != FR_OK || f_read((FIL *)ctx, buf, bytes, &n) != FR_OK || n != bytes ? -1 : 0;
}
static void unload(void)
{
    struct bsmp_link *l = &gke_bsmp_link;
    struct bsmp_mem *m = gke_bsmp_mem();
    if (loaded != NONE) f_close((FIL *)m->ctl);
    l->state = 1;                              /* (single core: the audio sees it on its next block) */
    BSMP_FENCE();
    memset(m, 0, sizeof *m);                   /* the plucked string's memory again, its strings quiet */
    BSMP_FENCE();
    l->state = 0;
    loaded = NONE;
}
static int load(unsigned s)
{
    struct bsmp_link *l = &gke_bsmp_link;
    struct bsmp_mem *m = gke_bsmp_mem();
    FIL *f = (FIL *)m->ctl;
    char p[32];
    l->state = 1;
    BSMP_FENCE();
    memset(m, 0, sizeof *m);
    path(p, 0, L(0)[s].file);
    if (f_open(f, p, FA_READ) != FR_OK) return -1;
    loaded = (uint8_t)s;                       /* (open: unload closes it) */
    uint8_t *h = m->ring[0][0];                /* the header read where the rings go */
    if (file_read(f, 0, h, BSMP_HDR) || bsmp_parse(m, h, (uint32_t)f_size(f))) return -1;
    for (unsigned z = 0; z < m->zones; ++z) {
        uint32_t c = m->zone[z].chunks < BSMP_HEAD ? m->zone[z].chunks : BSMP_HEAD;
        if (file_read(f, m->zone[z].offset, m->head[z], c * BSMP_CHUNK)) return -1;
    }
    memset(m->ring, 0, sizeof m->ring);
    l->pos[0] = l->pos[1] = 0xffu << 16; l->avail[0] = l->avail[1] = 0;
    BSMP_FENCE();
    l->state = 2;
    return 0;
}
static void bass_poll(void)
{
    const char *want = gke_bass_want() != 255 ? gk_card_want(0) : NULL;   /* a guitar bass playing a card set */
    int i = want ? gk_card_find(0, want, NULL) : -1;
    unsigned s = i < 0 || (failed[0] >> i & 1u) ? NONE : (unsigned)i;
    if (s != loaded) {
        if (loaded != NONE) unload();
        if (s != NONE && load(s)) { unload(); failed[0] |= 1u << s; }
    }
    if (loaded != NONE && bsmp_fill(gke_bsmp_mem(), &gke_bsmp_link, file_read, gke_bsmp_mem()->ctl) < 0) {
        failed[0] |= 1u << loaded;             /* the card gone, or the file damaged: the plucked string */
        unload();
    }
}

/* ------------------------------------------------------- songs and presets */
static void tmp_path(char *p, unsigned kits) { strcpy(p, folder[kits]); strcat(p, "/~SAVE.TMP"); }
int gk_card_open(unsigned kits, const char *file, unsigned write)
{
    char p[32];
    if (scanned != 2 || song_open || kits < 2 || kits >= KINDS) return -1;
    if (write) {
        FRESULT r = f_mkdir("GK");
        if (r == FR_OK || r == FR_EXIST) r = f_mkdir(folder[kits]);
        tmp_path(p, kits);
        if ((r != FR_OK && r != FR_EXIST) || f_open(&song_file, p, FA_WRITE | FA_CREATE_ALWAYS) != FR_OK) return -1;
        song_open = 2; song_kind = (uint8_t)kits;
        return 0;
    }
    if (!file || !file[0] || strlen(file) >= GK_CARD_FILE) return -1;
    path(p, kits, file);
    if (f_open(&song_file, p, FA_READ) != FR_OK) return -1;
    song_open = 1; song_kind = (uint8_t)kits;
    return 0;
}
int gk_card_read(uint32_t at, void *buf, unsigned bytes)
{
    UINT n;
    return song_open != 1 || f_lseek(&song_file, at) != FR_OK || f_read(&song_file, buf, bytes, &n) != FR_OK || n != bytes ? -1 : 0;
}
int gk_card_write(uint32_t at, const void *buf, unsigned bytes)
{
    UINT n;
    return song_open != 2 || f_lseek(&song_file, at) != FR_OK || f_write(&song_file, buf, bytes, &n) != FR_OK || n != bytes ? -1 : 0;
}
int gk_card_close(const char *file)
{
    unsigned was = song_open, kits = song_kind;
    song_open = 0;
    if (!was) return -1;
    int bad = f_close(&song_file) != FR_OK;
    if (was == 1) return bad ? -1 : 0;
    char p[32], t[32];
    tmp_path(t, kits);
    if (!bad && file && file[0] && strlen(file) < GK_CARD_FILE) {
        path(p, kits, file);
        FRESULT r = f_unlink(p);                 /* the old file goes only once the new one is whole */
        bad = (r != FR_OK && r != FR_NO_FILE) || f_rename(t, p) != FR_OK;
    } else bad = 1;
    if (bad) f_unlink(t);
    scan(kits);
    if (is_preset(kits)) scan(kits == GK_CARD_PRESETS ? GK_CARD_PRESETS + 1 : GK_CARD_PRESETS);   /* (one folder: a file may change kind) */
    return bad ? -1 : 0;
}
/* A file of the folder's taken (the presets: either kind). */
static unsigned taken(unsigned kits, const char *f)
{
    return gk_card_find(kits, f, NULL) >= 0 ||
           (is_preset(kits) && gk_card_find(kits == GK_CARD_PRESETS ? GK_CARD_PRESETS + 1 : GK_CARD_PRESETS, f, NULL) >= 0);
}
/* The file for a song or preset named name: the card's one of that name, else a new 8.3 name from its letters. */
const char *gk_card_new_file(unsigned kits, const char *name)
{
    static char f[GK_CARD_FILE];
    kits = kind(kits);
    int i = gk_card_find(kits, NULL, name);
    if (i >= 0) return L(kits)[i].file;
    unsigned n = 0;
    for (unsigned k = 0; name[k] && n < GK_CARD_FILE - 1; ++k) {
        char c = name[k];
        if (c >= 'a' && c <= 'z') c = (char)(c - 32);
        if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_') f[n++] = c;
    }
    if (!n) { memcpy(f, "SONG", 4); n = 4; }
    f[n] = 0;
    for (unsigned k = 1; k < 100 && taken(kits, f); ++k) {   /* taken by another: NAME01.. */
        unsigned at = n < GK_CARD_FILE - 3 ? n : GK_CARD_FILE - 3;
        f[at] = (char)('0' + k / 10); f[at + 1] = (char)('0' + k % 10); f[at + 2] = 0;
    }
    return f;
}

/* ------------------------------------------------------------ the card coming and going */
static unsigned stopped(void) { struct gke_transport t; gke_transport_read(&t); return !t.running; }
static void card_found(void)
{
    for (unsigned k = 0; k < KINDS; ++k) scan(k);
    memset(failed, 0, sizeof failed);
    kit_seen = NONE;
    scanned = 2; ++generation; pinged = fm1_millis();
}
static void card_gone(void)
{
    if (kit_copy != NONE) kit_stop(0);        /* the bank's half copy dropped: the drums play the engine's */
    if (loaded != NONE) unload();              /* the plucked string */
    if (song_open) { f_close(&song_file); song_open = 0; }
    memset(count, 0, sizeof count);
    memset(failed, 0, sizeof failed);
    kit_seen = NONE;
    plat_sd_stop();
    scanned = 1; ++generation;
    retry_at = fm1_millis() + RETRY_MS;
}
void gk_bass_sd_poll(void)
{
    uint32_t now = fm1_millis();
    if (!scanned) {                            /* after the boot check (screen.c) has started the card */
        int st = plat_sd_state();
        if (st == 0) return;
        scanned = 1; retry_at = now + (st == SD_E_NOCARD ? RETRY_MS : RETRY_BAD_MS);
        if (st == 1 && gk_sd_mounted()) card_found();
        else if (st == 1) plat_sd_stop();      /* a card without a FAT file system */
    }
    if (scanned == 2 && plat_sd_state() != 1) card_gone();
    if (scanned == 1) {                        /* no card: asked for now and then, stopped */
        if ((int32_t)(now - retry_at) < 0 || song_open || !stopped()) return;
        int rc = plat_sd_start();
        if (!rc) { card_found(); return; }
        plat_sd_stop();
        retry_at = fm1_millis() + (rc == SD_E_NOCARD ? RETRY_MS : RETRY_BAD_MS);
        return;
    }
    if (loaded == NONE && kit_copy == NONE && !song_open && now - pinged >= PING_MS && stopped()) {
        pinged = now;
        if (gk_sd_ping()) { card_gone(); return; }   /* pulled out while nothing read it */
    }
    bass_poll();                               /* first: the playing bass's sound is due sooner */
    kit_poll();
    if (plat_sd_state() != 1) card_gone();     /* a read above found it gone */
}
#endif

/* SPDX-License-Identifier: GPL-3.0-only WITH GPL-3.0-linking-exception */
/* Groove Keystone boot-loop guard: see app/gk_guard.h.
 *
 * The count of the starts lives in RAM that a restart keeps: the top of UPDATA_BEG's 128 bytes
 * (the engine and the bootloader use its first 88). Switching off clears it, and a record that
 * fails its check (power-on garbage) counts as none, so the guard can only miss, never fire
 * on its own.
 *
 * The download mode: the engine's nvram_set_boot_state (static, called by its USB update
 * message handler) copies "usb_update_mode" to UPDATA_BEG and resets the chip; the bootloader
 * then starts the chip's USB download mode. It is found in the firmware's code by its
 * instructions, which load UPDATA_BEG and the address of that string, and is used only when
 * exactly one place matches and that string is there (tests/gk/guard_check.py checks the
 * built firmware). Not found: no download mode, the guard only records. */
#include "gk_guard.h"
#include "instrument.h"
#include "fm1.h"
#include "fm1_device.h"
#include <stddef.h>
#include <string.h>

extern char UPDATA_BEG[], text_begin[], text_size[], HEAP_BEGIN[], HEAP_END[];
extern void *malloc(size_t);

/* The free heap, /16, at 4 points of a start (HEAP_AT): this start's and the last failed start's. */
enum { HEAP_POINTS = 4 };
static const uint8_t heap_at[HEAP_POINTS] = {GKG_MIDI_INIT, GKG_PROJECT_INIT, GKG_SCREEN_INIT_DONE, GKG_IO_START};
struct record {
    uint32_t magic;
    uint16_t starts;
    uint8_t fails, stage, last[3], spare;
    uint16_t heap_last[HEAP_POINTS], heap_now[HEAP_POINTS];
    uint32_t check;
};
enum { MAGIC = 0x31474b47U, RECORD_AT = 96, FAILS = 3, GOOD_MS = 20000U };   /* "GKG1" */
_Static_assert(RECORD_AT + sizeof(struct record) <= 128, "inside UPDATA_BEG's 128 bytes");
static struct record *const rec = (struct record *)(void *)(UPDATA_BEG + RECORD_AT);

static uint32_t sum(const struct record *r)
{
    const uint8_t *b = (const uint8_t *)r;
    uint32_t h = 0x9e3779b9U;
    for (unsigned i = 0; i < offsetof(struct record, check); ++i) h = (h ^ b[i]) * 0x01000193U;
    return h;
}
static void seal(void) { rec->check = sum(rec); }
static uint32_t rd32(const uint8_t *p) { return p[0] | p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

/* The engine's nvram_set_boot_state, or NULL. */
static void (*boot_state_fn(void))(void)
{
    static const uint8_t tail[16] = {0x10, 0x8f, 0x12, 0x07, 0x82, 0x07, 0x68, 0x20,
                                     0x41, 0x24, 0x42, 0x21, 0x43, 0x21, 0x80, 0xff};
    static const char flag[16] = "usb_update_mode";
    const uint8_t *text = (const uint8_t *)text_begin;
    uintptr_t size = (uintptr_t)text_size, begin = (uintptr_t)text_begin;
    uint32_t updata = (uint32_t)(uintptr_t)UPDATA_BEG;
    const uint8_t *found = 0;
    unsigned matches = 0;
    for (uintptr_t i = 0; i + 28 <= size; i += 2) {
        const uint8_t *p = text + i;
        if (p[0] != 0xc0 || p[1] != 0xff || rd32(p + 2) != updata || p[6] != 0xc1 || p[7] != 0xff ||
            memcmp(p + 12, tail, sizeof tail)) continue;
        uint32_t s = rd32(p + 8);
        if (s < begin || s - begin + sizeof flag > size || memcmp((const void *)(uintptr_t)s, flag, sizeof flag)) continue;
        found = p; ++matches;
    }
    return matches == 1 ? (void (*)(void))(uintptr_t)found : 0;
}

/* The free heap: the allocator's (dlmalloc, in the engine) top chunk and designated victim, read from its
 * state, whose address malloc loads in its first instructions ("r13 = _gm_": cd ff + the address).
 * tests/gk/guard_check.py checks that address is _gm_. Not found: 0xffff. */
static uint32_t heap_free(void)
{
    const uint8_t *p = (const uint8_t *)(uintptr_t)malloc;
    for (unsigned i = 0; i < 64; i += 2) {
        if (p[i] != 0xcd || p[i + 1] != 0xff) continue;
        uint32_t gm = rd32(p + i + 2);
        if (gm < 0x01c00000U || gm >= 0x01c80000U || (gm & 3U)) return ~0U;
        const volatile uint32_t *m = (const volatile uint32_t *)(uintptr_t)gm;
        return m[2] + m[3];   /* dvsize + topsize */
    }
    return ~0U;
}
static uint16_t in16(uint32_t bytes) { return bytes == ~0U ? 0xffffU : (uint16_t)(bytes / 16U > 0xfffeU ? 0xfffeU : bytes / 16U); }

/* The stages of the starts that stopped early, for a backup to show (M-Flasher, offset 0xFE000). */
static void save_stages(void)
{
    struct { char magic[8]; uint32_t starts; uint8_t fails, last[3]; uint8_t found, points; uint16_t heap_all, heap[HEAP_POINTS]; } out;
    memcpy(out.magic, "GKGUARD1", 8);
    out.starts = rec->starts; out.fails = rec->fails; memcpy(out.last, rec->last, 3);
    out.found = boot_state_fn() != 0; out.points = HEAP_POINTS;
    out.heap_all = in16((uint32_t)(HEAP_END - HEAP_BEGIN)); memcpy(out.heap, rec->heap_last, sizeof out.heap);
    uint32_t at = GROOVE_FLASH_BYTES - FM1_FLASH_SECTOR_BYTES;
    if (fm1_flash_size() >= GROOVE_FLASH_BYTES && fm1_flash_erase(at) == FM1_FLASH_OK) (void)fm1_flash_write(at, &out, sizeof out);
}

void gk_guard_boot(void)
{
    if (rec->magic != MAGIC || rec->check != sum(rec)) { memset(rec, 0, sizeof *rec); rec->magic = MAGIC; }
    ++rec->starts;
    if (rec->stage) {   /* the last start stopped before 20 s */
        rec->last[2] = rec->last[1]; rec->last[1] = rec->last[0]; rec->last[0] = rec->stage;
        if (rec->fails < 255) ++rec->fails;
        memcpy(rec->heap_last, rec->heap_now, sizeof rec->heap_last);
    } else rec->fails = 0;
    memset(rec->heap_now, 0, sizeof rec->heap_now);
    rec->stage = GKG_MIDI_INIT; rec->heap_now[0] = in16(heap_free());
    seal();
    if (rec->fails < FAILS) return;
    save_stages();
    void (*download)(void) = boot_state_fn();
    rec->fails = 0; rec->stage = 0; seal();   /* the start after the download mode runs the firmware */
    if (!download) return;
    (void)fm1_device_irq_save();
    download();   /* does not return: the chip restarts into its USB download mode */
    for (;;) {}
}
void gk_guard_stage(unsigned stage)
{
    if (rec->magic != MAGIC || !rec->stage || stage <= rec->stage) return;
    for (unsigned i = 1; i < HEAP_POINTS; ++i) if (stage == heap_at[i]) rec->heap_now[i] = in16(heap_free());
    rec->stage = (uint8_t)stage; seal();
}
void gk_guard_poll(uint32_t now)
{
    static uint32_t first;
    static uint8_t started;
    if (!rec->stage || rec->magic != MAGIC) return;
    if (!started) { started = 1; first = now; gk_guard_stage(GKG_FIRST_CONTROL); }
    if (rec->stage < GKG_AUDIO_RUNNING) { struct fm1_audio_stats s; fm1_audio_stats_read(&s); if (s.blocks) gk_guard_stage(GKG_AUDIO_RUNNING); }
    if (now - first >= 2000U) gk_guard_stage(GKG_TWO_SECONDS);
    if (now - first >= GOOD_MS) { rec->stage = 0; rec->fails = 0; seal(); }   /* a good start */
}

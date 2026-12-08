/* SPDX-License-Identifier: GPL-3.0-only WITH GPL-3.0-linking-exception */
#include "fm1_engine_control.h"
#include "gk_guard.h"
#include "fm1_device.h"
#include "instrument.h"
#include "sampledrum.h"
#include <string.h>
#include "gk_flash.h"

/* Single bank, no hidden second copy. CRC and a last-written commit word make
 * an interrupted import visibly incomplete. Projects occupy separate sectors.
 * The browser retains/downloads a complete bank before replacing one slot. */
struct sample_entry {
    uint32_t offset, frames, bytes;
    char name[16];
};
/* Version 1 (M-VAVE): a 512-byte header with 16 entries, pads 1-8 used.
 * Version 2 (Groove Keystone): a 1024-byte header with 32 entries, four
 * groups of 8 pads (one drum kit each); one group is bound at a time.
 * Version 3 (Groove Keystone, 16 sounds a kit): as version 2, two groups of 16 pads.
 * A kit from the SD card (GK/DRUMS/<NAME>.GKK, tools/kits/gkkit.c) is such a bank with its first group only and
 * the kit's name in the padding: "GKK1" and 16 bytes (NUL padded), the rest of the padding zero. */
static struct sample_header {
    uint32_t magic, version, bytes, crc, commit, rate, reserved[2];
    struct sample_entry entry[32];
    uint8_t padding[96];
} header;
_Static_assert(sizeof header == 1024, "sample bank header");
enum { V1_HEADER = 512, V1_ENTRIES = 16, GROUPS = 4 };
static unsigned header_bytes(void) { return header.version >= 2 ? sizeof header : V1_HEADER; }
static unsigned entries(void) { return header.version >= 2 ? 32U : V1_ENTRIES; }
static unsigned group_pads(void) { return header.version == 3 ? 16U : SAMPLE_DRUM_PADS; }
static unsigned state, total, position, group;
static uint32_t checksum, changed_at;
static uint32_t crc32(uint32_t crc, unsigned offset, const uint8_t *p, unsigned bytes)
{
    /* Treat the stored CRC and commit word as zero, including split writes. */
    static const uint8_t zero[8] = {0};
    if (offset < 12) {
        unsigned n = bytes < 12 - offset ? bytes : 12 - offset;
        crc = groove_crc32(crc, p, n);
        p += n; offset += n; bytes -= n;
    }
    if (offset < 20 && bytes) {
        unsigned n = bytes < 20 - offset ? bytes : 20 - offset;
        crc = groove_crc32(crc, zero, n);
        p += n; bytes -= n;
    }
    return groove_crc32(crc, p, bytes);
}
static void unbind(void)
{
    fm1_engine_pause();
    groove_samples_stop();
    for (unsigned i = 0; i < SAMPLE_DRUM_PADS; ++i)
        (void)sampledrum_bind(i, NULL, 0, 0, NULL);
    fm1_engine_resume();
}
static int valid(void)
{
    if (header.magic != 0x53314d46U || (header.version < 1 || header.version > 3) || header.commit ||
        header.rate != 32000 || header.bytes < header_bytes() ||
        header.bytes > GROOVE_SAMPLE_BYTES || header.reserved[0] || header.reserved[1])
        return 0;
    /* Padding: v1 bytes 480-511 (after 16 entries), v2 the last 96 bytes (a card kit's name first). */
    const uint8_t *raw = (const uint8_t *)&header;
    unsigned pad_from = 32U + entries() * (unsigned)sizeof(struct sample_entry);
    if (header.version >= 2 && !memcmp(header.padding, "GKK1", 4)) {
        if (header.padding[19]) return 0;
        for (unsigned n = 4; n < 19; ++n)
            if (header.padding[n] && (header.padding[n] < 32 || header.padding[n] > 126)) return 0;
        pad_from += 20U;
    }
    for (unsigned i = pad_from; i < header_bytes(); ++i)
        if (raw[i])
            return 0;
    unsigned next = header_bytes();
    for (unsigned i = 0; i < entries(); ++i) {
        const struct sample_entry *s = &header.entry[i];
        if (s->offset != next || s->frames > SAMPLE_DRUM_MAX_FRAMES ||
            (header.version == 1 && i >= SAMPLE_DRUM_PADS && (s->frames || s->name[0])) ||
            s->bytes != ((s->frames + 319U) / 320U) * 228U || s->bytes > header.bytes - next ||
            s->name[15])
            return 0;
        for (unsigned n = 0; n < 15; ++n)
            if ((uint8_t)s->name[n] && (s->name[n] < 32 || s->name[n] > 126))
                return 0;
        next += s->bytes;
    }
    return next == header.bytes;
}
static const uint8_t *mapped_data(void)
{
    const uint8_t *mapped = fm1_flash_map(GROOVE_SAMPLE_OFFSET, total);
    if (!mapped)
        return NULL;
    for (unsigned p = header_bytes(); p < total; p += 228U)
        if (mapped[p] != 1 || mapped[p + 1] != 0x45 || mapped[p + 2] != 20 || mapped[p + 3] != 0x5a)
            return NULL;
    return mapped;
}
static int bind(void)
{
    const uint8_t *mapped = mapped_data();
    if (!mapped)
        return GROOVE_PROJECT_INVALID;
    if (group * group_pads() >= entries()) group = 0;
    fm1_engine_pause();
    for (unsigned i = 0; i < SAMPLE_DRUM_PADS; ++i) {   /* (the sample drum instrument: the group's first 8 pads) */
        const struct sample_entry *s = &header.entry[group * group_pads() + i];
        (void)sampledrum_bind(i, s->frames ? mapped + s->offset : NULL, s->bytes, s->frames,
                              s->name);
    }
    fm1_engine_resume();
    state = 2;
    return 0;
}
/* The engine (sdk/lib) has just made its eight tracks' synths: 32 KB of a heap that USB and
 * Bluetooth need, for sounds that never play (gke_render makes all of Groove Keystone's). Turning a
 * track off releases its synth (its settings are kept, about 250 bytes). Nothing turns them on. */
void groove_tracks_release(void)
{
#if !defined(FM1_OPEN_WEB) && !defined(FM1_HOST_TEST)
    for (unsigned t = 0; t < GROOVE_TRACKS; ++t)
        if (groove_track_role(t) != GROOVE_TRACK_OFF) (void)groove_track_role_set(t, GROOVE_TRACK_OFF);
#endif
}
void groove_samples_init(void)
{
    gk_guard_stage(GKG_SAMPLES_INIT);
    groove_tracks_release();
    unbind();
    state = total = position = 0;
    checksum = ~0U;
    state = 1;
}
void groove_samples_poll(void)
{
    if (state == 3 && fm1_millis() - changed_at > 10000U)
        groove_samples_cancel();
    if (state != 1)
        return;
    if (!total) {
        if (fm1_flash_size() != GROOVE_FLASH_BYTES) {
            state = 4;
            return;
        }
        int r = fm1_flash_read(GROOVE_SAMPLE_OFFSET, &header, sizeof header);
        if (r == FM1_FLASH_BUSY)
            return;
        if (r) {
            state = 4;
            return;
        }
        if (!valid()) {
            state = 0;
            return;
        }
        total = header.bytes;
    }
    uint8_t bytes[512];
    for (unsigned budget = 0; budget < 8 && position < total; ++budget) {
        unsigned n = total - position;
        if (n > sizeof bytes)
            n = sizeof bytes;
        int r = fm1_flash_read(GROOVE_SAMPLE_OFFSET + position, bytes, n);
        if (r == FM1_FLASH_BUSY) return;
        if (r) {
            state = 4;
            return;
        }
        checksum = crc32(checksum, position, bytes, n);
        position += n;
    }
    if (position == total && (~checksum != header.crc || bind()))
        state = 4;
}
unsigned groove_samples_status(void)
{
    return state;
}
unsigned groove_samples_size(void)
{
    return state == 2 ? total : 0;
}
unsigned groove_samples_groups(void)
{
    return state == 2 ? (header.version == 3 ? 2U : header.version == 2 ? GROUPS : 1U) : 0U;
}
unsigned groove_samples_pads(void)
{
    return state == 2 && header.version >= 2 ? group_pads() : SAMPLE_DRUM_PADS;
}
const char *groove_samples_group_name(unsigned g)
{
    if (g >= groove_samples_groups()) return NULL;
    const struct sample_entry *s = &header.entry[g * group_pads()];
    return s->frames ? s->name : NULL;
}
/* A card kit's name (the bank came from GK/DRUMS on the SD card), or NULL. */
const char *groove_samples_kit_name(void)
{
    return state == 2 && header.version >= 2 && !memcmp(header.padding, "GKK1", 4) ? (const char *)header.padding + 4 : NULL;
}
/* Groove Keystone engine: one bound entry (group x groove_samples_pads() + pad) as mapped Flash. 0 ok. */
int groove_samples_entry(unsigned index, const uint8_t **data, uint32_t *bytes, uint32_t *frames)
{
    *data = NULL; *bytes = *frames = 0;
    if (state != 2 || index >= entries()) return -1;
    const struct sample_entry *s = &header.entry[index];
    if (!s->frames) return -1;
    const uint8_t *mapped = fm1_flash_map(GROOVE_SAMPLE_OFFSET, total);
    if (!mapped) return -1;
    *data = mapped + s->offset; *bytes = s->bytes; *frames = s->frames;
    return 0;
}
int groove_samples_begin(unsigned bytes)
{
    if (bytes < V1_HEADER || bytes > GROOVE_GK_SAMPLE_LIMIT ||
        fm1_flash_size() != GROOVE_FLASH_BYTES)
        return GROOVE_PROJECT_INVALID;
    unbind();
    /* Erase the commit first, before any old sample bytes can be overwritten. */
    groove_edit_record(0, 0, 0);
    fm1_engine_pause();
    fm1_engine_stop();
    fm1_engine_resume();
    int r = fm1_flash_erase(GROOVE_SAMPLE_OFFSET);
    if (r) {
        state = 4;
        return r;
    }
    state = 3;
    total = bytes;
    position = 0;
    group = 0;
    checksum = ~0U;
    changed_at = fm1_millis();
    memset(&header, 0, sizeof header);
    return 0;
}
int groove_samples_write(unsigned offset, const uint8_t *data, unsigned bytes)
{
    if (state != 3 || !data || !bytes || bytes > 128 || offset != position ||
        bytes > total - position)
        return GROOVE_PROJECT_INVALID;
    uint8_t copy[128];
    memcpy(copy, data, bytes);
    if (offset < sizeof header) {
        unsigned n = sizeof header - offset;
        if (n > bytes)
            n = bytes;
        memcpy((uint8_t *)&header + offset, data, n);
        for (unsigned i = 0; i < bytes; ++i)
            if (offset + i >= 16 && offset + i < 20)
                copy[i] = 255;
    }
    /* Requests may straddle a sector. Erase only the as-yet-unwritten sector. */
    unsigned first = offset / 4096U, last = (offset + bytes - 1U) / 4096U;
    int r = 0;
    if (offset && !(offset % 4096U))
        r = fm1_flash_erase(GROOVE_SAMPLE_OFFSET + first * 4096U);
    if (!r && last != first)
        r = fm1_flash_erase(GROOVE_SAMPLE_OFFSET + last * 4096U);
    if (!r)
        r = fm1_flash_write(GROOVE_SAMPLE_OFFSET + offset, copy, bytes);
    if (r) {
        state = 4;
        return r;
    }
    checksum = crc32(checksum, offset, data, bytes);
    position += bytes;
    changed_at = fm1_millis();
    return 0;
}
int groove_samples_finish(void)
{
    if (state != 3 || position != total || header.bytes != total || !valid() ||
        ~checksum != header.crc)
        return GROOVE_PROJECT_INVALID;
    /* Validate codec headers before committing, including data just written
     * through the raw Flash API and not yet visible in the mapped cache. */
    int r = fm1_flash_invalidate(GROOVE_SAMPLE_OFFSET, total);
    if (!r && !mapped_data())
        r = GROOVE_PROJECT_INVALID;
    uint32_t commit = 0;
    if (!r)
        r = fm1_flash_write(GROOVE_SAMPLE_OFFSET + 16, &commit, sizeof commit);
    if (!r)
        r = bind();
    if (r)
        state = 4;

    return r;
}
void groove_samples_cancel(void)
{
    if (state == 3)
        state = 4;
}
int groove_samples_read(unsigned offset, uint8_t *data, unsigned bytes)
{
    if (state != 2 || !data || !bytes || bytes > 64 || offset > total || bytes > total - offset)
        return GROOVE_PROJECT_INVALID;
    return fm1_flash_read(GROOVE_SAMPLE_OFFSET + offset, data, bytes);
}

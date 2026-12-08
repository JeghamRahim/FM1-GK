/* SPDX-License-Identifier: GPL-3.0-only WITH GPL-3.0-linking-exception */
/* Groove Keystone: the guitar basses' sample sets, streamed from the m-card's microSD (GK_SD).
 *
 * A set is one file on the card, GK/BASS/<NAME>.GKB (tools/bass/gkbass.c makes them):
 *   bytes 0..511  the header, little-endian: "GKB1", version 1 (u16), header bytes 512 (u16), rate 32000 (u32),
 *                 zones (u8, 1..13), head chunks 4 (u8), chunk bytes 228 (u16), name (16 bytes, NUL padded),
 *                 then a zone per 16 bytes from byte 32: root (MIDI note, u8), 3 zero bytes, frames (u32),
 *                 offset in the file (u32, a multiple of 512), chunks (u32); zones in rising root order;
 *                 CRC-32 (zlib's) of bytes 0..507 at 508.
 *   then each zone's sound: SEA5 at 32 kHz, mono, 228-byte chunks of 320 frames (fm1_sea.h).
 *
 * In RAM (struct bsmp_mem, which the engine lays over the plucked string's buffers: no RAM of its own) a set keeps
 * each zone's first BSMP_HEAD chunks (40 ms: a note starts at once) and two voices' rings of BSMP_RING chunks,
 * which the control task fills from the card while the notes play (bsmp_fill, app/board/bass_sd.c).
 *
 * Two sides share struct bsmp_link (aligned 32-bit words: a single core, the audio interrupt writes some, the
 * control task others):
 *   state     the control task's: 0 the plucked string plays (no set), 1 GTR silent (bsmp_mem being written),
 *             2 the set plays;
 *   pos[v]    the audio's: voice v's note (gen << 24), zone (<< 16, 0xff none) and the chunk it decodes (the
 *             chunks before it no longer needed);
 *   avail[v]  the control task's: for note gen (<< 24), the chunks below this count are in RAM. The audio zeroes
 *             it as a note starts (gen 0 is never used), so a count can't be taken for a later note's. */
#ifndef GK_BASS_SMP_H
#define GK_BASS_SMP_H
#include <stdint.h>
#include <string.h>
#include "fm1_sea.h"

enum { BSMP_RATE = 32000, BSMP_CHUNK = 228, BSMP_CHUNK_FRAMES = 320, BSMP_GROUPS = BSMP_CHUNK_FRAMES / FM1_SEA_GROUP,
       BSMP_ZONES = 13, BSMP_HEAD = 4, BSMP_RING = 6, BSMP_HDR = 512, BSMP_CTL = 96 };
#define BSMP_MAGIC 0x31424B47u     /* "GKB1" */

struct bsmp_zone { uint8_t root; uint32_t frames, offset, chunks; };
struct bsmp_voice {
    uint8_t on, zone, gen;
    int32_t grp, bad;                      /* group in pb (pa: the one before); a chunk that wasn't there (-1 none) */
    uint32_t ip, frames, chunks;           /* the frame, its fraction fp; the zone's frames and chunks */
    float fp, step;
    int16_t pa[FM1_SEA_GROUP], pb[FM1_SEA_GROUP];
    int32_t st[8];
    float env, inc, tgt, k;                /* inc for att_n samples, then towards tgt by k */
    uint32_t att_n;
};
struct bsmp_link { volatile uint32_t state, pos[2], avail[2], underruns; };
struct bsmp_mem {
    struct bsmp_zone zone[BSMP_ZONES];
    uint8_t zones, cur, gen;
    struct bsmp_voice v[2];
    uint8_t head[BSMP_ZONES][BSMP_HEAD][BSMP_CHUNK];
    uint8_t ring[2][BSMP_RING][BSMP_CHUNK];
    uint64_t ctl[BSMP_CTL / 8];            /* the control task's open file (bass_sd.c; its pointers aligned) */
};

#define BSMP_FENCE() __asm__ volatile("" ::: "memory")

/* ---- the file's header ---- */
static inline uint32_t bsmp_rd32(const uint8_t *p) { return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
/* CRC-32 (IEEE). The firmware sets BSMP_CRC32 to its own (groove_crc32, app/project.c); host tools use this one. */
#ifndef BSMP_CRC32
static inline uint32_t bsmp_crc32(const uint8_t *p, uint32_t n)
{
    uint32_t c = ~0u;
    while (n--) {
        c ^= *p++;
        for (unsigned k = 0; k < 8; ++k) c = c >> 1 ^ (0xEDB88320u & (0u - (c & 1u)));
    }
    return ~c;
}
#define BSMP_CRC32 bsmp_crc32
#endif
/* the header (512 bytes) into m's zone table: 0, or -1 not a set this takes; file_bytes 0: not checked */
static inline int bsmp_parse(struct bsmp_mem *m, const uint8_t *h, uint32_t file_bytes)
{
    unsigned n = h[12];
    if (bsmp_rd32(h) != BSMP_MAGIC || (h[4] | h[5] << 8) != 1 || (h[6] | h[7] << 8) != BSMP_HDR ||
        bsmp_rd32(h + 8) != BSMP_RATE || !n || n > BSMP_ZONES || h[13] != BSMP_HEAD ||
        (h[14] | h[15] << 8) != BSMP_CHUNK || bsmp_rd32(h + 508) != BSMP_CRC32(h, 508))
        return -1;
    for (unsigned z = 0; z < n; ++z) {
        const uint8_t *e = h + 32 + 16 * z;
        struct bsmp_zone *d = &m->zone[z];
        d->root = e[0]; d->frames = bsmp_rd32(e + 4); d->offset = bsmp_rd32(e + 8); d->chunks = bsmp_rd32(e + 12);
        if (d->root > 127 || !d->frames || d->chunks != (d->frames + BSMP_CHUNK_FRAMES - 1) / BSMP_CHUNK_FRAMES ||
            d->chunks > 0xffffu || d->offset < BSMP_HDR || d->offset % 512u ||
            (z && d->root <= m->zone[z - 1].root) ||
            (file_bytes && (d->offset > file_bytes || d->chunks > (file_bytes - d->offset) / BSMP_CHUNK)))
            return -1;
    }
    m->zones = (uint8_t)n;
    return 0;
}

/* ---- the audio side ---- */
static inline const uint8_t *bsmp_chunk(struct bsmp_mem *m, struct bsmp_link *l, unsigned vi, uint32_t c)
{
    struct bsmp_voice *v = &m->v[vi];
    if (c < BSMP_HEAD) return m->head[v->zone][c];
    uint32_t a = l->avail[vi];
    if (a >> 24 == v->gen && c < (a & 0xffffu)) return m->ring[vi][(c - BSMP_HEAD) % BSMP_RING];
    return 0;
}
/* group g of voice vi's zone into pcm; zeros past the end, or for a chunk the card hasn't delivered (an underrun:
 * that chunk's later groups too, which need its earlier ones; the next chunk starts afresh from its own seed) */
static inline void bsmp_group(struct bsmp_mem *m, struct bsmp_link *l, const int16_t *dqt, unsigned vi, int32_t g, int16_t *pcm)
{
    struct bsmp_voice *v = &m->v[vi];
    uint32_t c = (uint32_t)g / BSMP_GROUPS;
    const uint8_t *ch = 0;
    if (g >= 0 && c < v->chunks && (int32_t)c != v->bad) {
        l->pos[vi] = (uint32_t)v->gen << 24 | (uint32_t)v->zone << 16 | c;
        ch = bsmp_chunk(m, l, vi, c);
        if (!ch) { v->bad = (int32_t)c; l->underruns++; }
        else if (fm1_sea_decode_groups(ch, BSMP_CHUNK, 5, dqt, (unsigned)g % BSMP_GROUPS, (unsigned)g % BSMP_GROUPS, v->st, pcm)) {
            v->bad = (int32_t)c; ch = 0;
        }
    }
    if (!ch) for (unsigned i = 0; i < FM1_SEA_GROUP; ++i) pcm[i] = 0;
}
static inline float bsmp_at(struct bsmp_mem *m, struct bsmp_link *l, const int16_t *dqt, unsigned vi, uint32_t i)
{
    struct bsmp_voice *v = &m->v[vi];
    int32_t g = (int32_t)(i / FM1_SEA_GROUP);
    while (g > v->grp) {
        memcpy(v->pa, v->pb, sizeof v->pa);
        bsmp_group(m, l, dqt, vi, ++v->grp, v->pb);
    }
    return (float)(g == v->grp ? v->pb : v->pa)[i % FM1_SEA_GROUP] * (1.0f / 32768.0f);
}
/* the zone nearest the note (the lower one on a tie) */
static inline unsigned bsmp_zone_for(const struct bsmp_mem *m, unsigned note)
{
    unsigned best = 0;
    for (unsigned z = 1; z < m->zones; ++z) {
        int d = (int)note - m->zone[z].root, b = (int)note - m->zone[best].root;
        if ((d < 0 ? -d : d) < (b < 0 ? -b : b)) best = z;
    }
    return best;
}
/* a note: the voice playing is cut (by cut_k each sample), the other starts. rate: 32 kHz over the engine's rate;
 * the envelope rises to peak over att_n samples, then towards sus by dec_k */
static inline void bsmp_note(struct bsmp_mem *m, struct bsmp_link *l, unsigned note, float rate, float peak, uint32_t att_n,
                      float sus, float dec_k, float cut_k)
{
    struct bsmp_voice *o = &m->v[m->cur];
    if (o->on) { o->att_n = 0; o->tgt = 0; o->k = cut_k; }
    m->cur ^= 1u;
    unsigned vi = m->cur, z = bsmp_zone_for(m, note);
    struct bsmp_voice *v = &m->v[vi];
    int d = (int)note - m->zone[z].root;
    float r = rate;
    for (int i = 0; i < (d < 0 ? -d : d); ++i) r = d < 0 ? r * 0.94387431f : r * 1.05946309f;
    if (++m->gen == 0) m->gen = 1;
    l->avail[vi] = 0;
    v->gen = m->gen; v->zone = (uint8_t)z; v->frames = m->zone[z].frames; v->chunks = m->zone[z].chunks;
    v->ip = 0; v->fp = 0; v->step = r; v->grp = -1; v->bad = -1;
    memset(v->pb, 0, sizeof v->pb);
    l->pos[vi] = (uint32_t)v->gen << 24 | (uint32_t)z << 16;
    v->env = 0; v->att_n = att_n ? att_n : 1; v->inc = peak / (float)v->att_n; v->tgt = sus; v->k = dec_k;
    BSMP_FENCE();
    v->on = 1;
}
static inline void bsmp_release(struct bsmp_mem *m, float rel_k)
{
    struct bsmp_voice *v = &m->v[m->cur];
    if (v->on) { v->att_n = 0; v->tgt = 0; v->k = rel_k; }
}
static inline void bsmp_end(struct bsmp_link *l, struct bsmp_voice *v, unsigned vi)
{
    v->on = 0;
    l->pos[vi] = 0xffu << 16;              /* no zone: nothing for the card to fetch */
}
/* one sample of both voices; pm: the pitch LFO's factor */
static inline float bsmp_tick(struct bsmp_mem *m, struct bsmp_link *l, const int16_t *dqt, float pm)
{
    float out = 0;
    for (unsigned vi = 0; vi < 2; ++vi) {
        struct bsmp_voice *v = &m->v[vi];
        if (!v->on) continue;
        if (v->ip + 1u >= v->frames) { bsmp_end(l, v, vi); continue; }
        float a = bsmp_at(m, l, dqt, vi, v->ip), b = bsmp_at(m, l, dqt, vi, v->ip + 1u);
        if (v->att_n) { v->env += v->inc; --v->att_n; } else v->env += (v->tgt - v->env) * v->k;
        out += (a + (b - a) * v->fp) * v->env;
        v->fp += v->step * pm;
        if (v->fp >= 1.0f) { uint32_t s = (uint32_t)v->fp; v->ip += s; v->fp -= (float)s; }
        if (!v->att_n && v->tgt == 0 && v->env < 0.00002f) bsmp_end(l, v, vi);
    }
    return out;
}

/* ---- the control side ---- */
typedef int (*bsmp_read_fn)(void *ctx, uint32_t offset, void *buf, uint32_t bytes);   /* 0, or < 0 failed */
/* the rings topped up from the file: the chunks read, or -1 a read failed. A chunk c goes in ring slot
 * (c - HEAD) % RING once the voice decodes chunk c - RING + 1 or later (the chunk there before it no longer needed) */
static inline int bsmp_fill(struct bsmp_mem *m, struct bsmp_link *l, bsmp_read_fn rd, void *ctx)
{
    int read = 0;
    for (unsigned vi = 0; vi < 2; ++vi) {
        uint32_t p = l->pos[vi], gen = p >> 24, z = p >> 16 & 0xffu, need = p & 0xffffu;
        if (!gen || z >= m->zones) continue;
        uint32_t a = l->avail[vi], have = a >> 24 == gen ? a & 0xffffu : BSMP_HEAD;
        uint32_t end = need + BSMP_RING, chunks = m->zone[z].chunks;
        if (end > chunks) end = chunks;
        while (have < end) {
            uint32_t slot = (have - BSMP_HEAD) % BSMP_RING, run = end - have;
            if (run > BSMP_RING - slot) run = BSMP_RING - slot;
            if (rd(ctx, m->zone[z].offset + have * BSMP_CHUNK, m->ring[vi][slot], run * BSMP_CHUNK)) return -1;
            have += run; read += (int)run;
            BSMP_FENCE();
            l->avail[vi] = gen << 24 | have;   /* (for a note since replaced: never matches it, zeroed then) */
        }
    }
    return read;
}
#endif

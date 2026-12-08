/* SPDX-License-Identifier: GPL-3.0-only WITH GPL-3.0-linking-exception */
/* Groove Keystone: a drum kit for the m-card's microSD, GK/DRUMS/<NAME>.GKK (app/samples.c: a version 3 sample bank
 * with the kit in its first group of 16 pads and "GKK1" + the kit's name in the header's padding).
 *   gkkit OUT.GKK NAME KK SN CH OH CP LT HT CR [K2 S2 RS PH MT RD SH CB]
 * the 16 lanes' sounds (kick, snare, closed hat, open hat, clap, low tom, high tom, crash, then kick 2, snare 2, stick,
 * pedal hat, mid tom, ride, shaker, cowbell; given 8, lanes 9-16 are silent) as 16-bit PCM WAV, mono,
 * 32 kHz ("-": the lane silent); a sound may be given as RATE@FILE.wav to play it faster or slower (1.1@hat.wav).
 * Each sound's silence before it starts is cut and it's kept to its lane's longest time (as the web app sends
 * kits), with a fade at its end; the times shrink together until the kit fits the FM1's sample space (208 KB).
 * Each is coded SEA5 with the GK engine's table. Host tool: cc -O2 -Isdk/include -Iapp -o gkkit tools/kits/gkkit.c */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define FM1_AUDIO_DATA
#include <stdint.h>
#include "gke_dqt.inc"
#include "../../web/synth/sea_encode.h"

enum { RATE = 32000, CHUNK = 228, CHUNK_FRAMES = 320, LANES = 16, HEADER = 1024, ENTRIES = 32,
       LIMIT = 212992 /* GROOVE_GK_SAMPLE_LIMIT */ };
static const double max_sec[LANES] = {.9, .9, .45, 1.6, .9, 1.3, 1.1, 3.2,   /* the web app's GKX_MAX_SEC */
                                      .9, .9, .3, .7, 1.2, 2.4, .45, .6};
static const char *const lane_name[LANES] = {"KICK", "SNARE", "HAT CL", "HAT OP", "CLAP", "TOM LO", "TOM HI", "CRASH",
                                             "KICK 2", "SNARE 2", "STICK", "HAT PD", "TOM MID", "RIDE", "SHAKER", "COWBELL"};

static uint32_t rd32(const uint8_t *p) { return p[0] | p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static void put32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }
static uint32_t crc32(uint32_t crc, const uint8_t *p, size_t n)
{
    while (n--) { crc ^= *p++; for (int k = 0; k < 8; ++k) crc = crc >> 1 ^ (0xedb88320u & (0u - (crc & 1u))); }
    return crc;
}
static int16_t *load_wav(const char *path, uint32_t *frames)
{
    FILE *f = fopen(path, "rb");
    uint8_t h[12], c[8];
    int16_t *pcm = NULL;
    unsigned fmt_ok = 0;
    if (!f) return NULL;
    if (fread(h, 1, 12, f) != 12 || memcmp(h, "RIFF", 4) || memcmp(h + 8, "WAVE", 4)) goto bad;
    while (fread(c, 1, 8, f) == 8) {
        uint32_t n = rd32(c + 4);
        if (!memcmp(c, "fmt ", 4)) {
            uint8_t fm[16];
            if (n < 16 || fread(fm, 1, 16, f) != 16) goto bad;
            fmt_ok = ((fm[0] | fm[1] << 8) == 1 || (fm[0] | fm[1] << 8) == 0xfffe) && (fm[2] | fm[3] << 8) == 1 && rd32(fm + 4) == RATE && (fm[14] | fm[15] << 8) == 16;
            fseek(f, (long)(n - 16 + (n & 1)), SEEK_CUR);
        } else if (!memcmp(c, "data", 4)) {
            if (!fmt_ok) break;
            *frames = n / 2;
            pcm = malloc(n + 2);
            if (!pcm || fread(pcm, 2, *frames, f) != *frames) { free(pcm); pcm = NULL; }
            break;
        } else fseek(f, (long)(n + (n & 1)), SEEK_CUR);
    }
    if (!fmt_ok) fprintf(stderr, "%s: not 16-bit mono 32 kHz PCM\n", path);
bad:
    fclose(f);
    return pcm;
}

int main(int argc, char **argv)
{
    static int16_t *pcm[LANES];
    static uint32_t frames[LANES];
    if ((argc != 3 + LANES && argc != 3 + LANES / 2) || strlen(argv[2]) > 15 || !argv[2][0]) {
        fprintf(stderr, "usage: gkkit OUT.GKK NAME(<= 15) KK SN CH OH CP LT HT CR [K2 S2 RS PH MT RD SH CB]   (WAV files, '-' none, RATE@FILE)\n");
        return 2;
    }
    unsigned given = (unsigned)argc - 3U;
    for (unsigned l = 0; l < given; ++l) {
        const char *arg = argv[3 + l], *at = strchr(arg, '@');
        if (!strcmp(arg, "-")) continue;
        double rate = at ? atof(arg) : 1.0;
        const char *path = at ? at + 1 : arg;
        uint32_t n = 0, s = 0;
        int16_t *w = load_wav(path, &n);
        if (!w || !n || rate < 0.25 || rate > 4) { fprintf(stderr, "%s: can't read\n", arg); return 1; }
        while (s < n && abs(w[s]) < 60) ++s;                 /* the silence before it */
        s = s > 8 ? s - 8 : 0;
        n -= s;
        uint32_t out = (uint32_t)(n / rate);                 /* played faster or slower: resampled (linear) */
        int16_t *r = malloc((out + 1) * 2);
        for (uint32_t i = 0; i < out; ++i) {
            double x = s + i * rate; uint32_t a = (uint32_t)x; double fr = x - a;
            int b = a + 1 < s + n ? w[a + 1] : w[a];
            r[i] = (int16_t)(w[a] + (b - w[a]) * fr);
        }
        while (out > CHUNK_FRAMES && abs(r[out - 1]) < 30) --out;   /* the silence after it */
        free(w);
        pcm[l] = r; frames[l] = out;
    }
    if (!pcm[0]) { fprintf(stderr, "a kit needs a kick\n"); return 1; }
    /* the lanes' times shrink together until the kit fits */
    uint8_t *bank = NULL; uint32_t size = 0;
    for (double scale = 1; scale > 0.2; scale *= 0.9) {
        uint32_t len[LANES] = {0}, total = HEADER;
        for (unsigned l = 0; l < LANES; ++l) {
            if (!pcm[l]) continue;
            uint32_t cap = (uint32_t)(max_sec[l] * scale * RATE);
            len[l] = frames[l] < cap ? frames[l] : cap;
            total += (len[l] + CHUNK_FRAMES - 1) / CHUNK_FRAMES * CHUNK;
        }
        if (total > LIMIT) continue;
        bank = calloc(1, total); size = total;
        put32(bank, 0x53314d46u); put32(bank + 4, 3); put32(bank + 8, total);   /* (the commit word 0: the FM1 keeps it erased in Flash until the copy is whole) */
        put32(bank + 20, RATE);
        uint32_t off = HEADER;
        for (unsigned e = 0; e < ENTRIES; ++e) {
            uint8_t *x = bank + 32 + 28 * e;
            put32(x, off);
            if (e >= LANES || !len[e]) continue;
            uint32_t n = len[e], fade = n / 4 < RATE / 50 ? n / 4 : RATE / 50;
            if (n < frames[e]) fade = n / 4;                 /* cut short: a longer fade */
            int16_t *w = malloc(n * 2);
            memcpy(w, pcm[e], n * 2);
            for (uint32_t i = 0; i < fade; ++i) w[n - fade + i] = (int16_t)(w[n - fade + i] * (int32_t)(fade - 1 - i) / (int32_t)fade);
            uint32_t bytes = (n + CHUNK_FRAMES - 1) / CHUNK_FRAMES * CHUNK;
            uint8_t *sea = fm1_sea_encode(w, n, gke_dqt);
            if (!sea) { fprintf(stderr, "encode failed\n"); return 1; }
            memcpy(bank + off, sea, bytes);
            free(sea); free(w);
            put32(x + 4, n); put32(x + 8, bytes);
            snprintf((char *)x + 12, 16, "%s", lane_name[e]);
            off += bytes;
        }
        memcpy(bank + 928, "GKK1", 4);
        memcpy(bank + 932, argv[2], strlen(argv[2]));
        /* the bank's CRC: its bytes with the CRC and commit words as zero (app/samples.c) */
        static const uint8_t zero[8];
        uint32_t c = crc32(~0u, bank, 12);
        c = crc32(c, zero, 8);
        c = ~crc32(c, bank + 20, total - 20);
        put32(bank + 12, c);
        if (scale < 1) printf("%s: the sounds shortened to %.0f%% to fit\n", argv[1], scale * 100);
        break;
    }
    if (!bank) { fprintf(stderr, "the kit does not fit\n"); return 1; }
    FILE *o = fopen(argv[1], "wb");
    if (!o || fwrite(bank, 1, size, o) != size || fclose(o)) { perror(argv[1]); return 1; }
    printf("%s: %s, %u KB\n", argv[1], argv[2], (unsigned)(size / 1024));
    return 0;
}

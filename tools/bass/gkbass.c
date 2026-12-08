/* SPDX-License-Identifier: GPL-3.0-only WITH GPL-3.0-linking-exception */
/* Groove Keystone: a guitar bass's sample set for the m-card's microSD (app/bass_smp.h: the GKB1 file).
 *   gkbass OUT.GKB NAME ROOT:SOUND.wav [ROOT:SOUND.wav ...]
 * ROOT is the MIDI note each sound is (C1 = 24); the sounds are 16-bit PCM WAV, mono, 32 kHz (make-sets.sh converts
 * them). Each sound's silence before it starts is cut, it's kept to 3 s with a 30 ms fade at its end, and the set is
 * levelled together (its loudest peak at 0.9), then each is coded SEA5 (web/synth/sea_encode.h), the device's
 * codec. Host tool: cc -O2 -Isdk/include -Iapp -o gkbass tools/bass/gkbass.c */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define FM1_AUDIO_DATA
#include "bass_smp.h"
#include "gke_dqt.inc"
#include "../../web/synth/sea_encode.h"

enum { MAX_FRAMES = 3 * BSMP_RATE, FADE = BSMP_RATE * 30 / 1000 };

static int16_t *load_wav(const char *path, uint32_t *frames)
{
    FILE *f = fopen(path, "rb");
    uint8_t h[12], c[8];
    int16_t *pcm = NULL;
    unsigned fmt_ok = 0;
    if (!f) return NULL;
    if (fread(h, 1, 12, f) != 12 || memcmp(h, "RIFF", 4) || memcmp(h + 8, "WAVE", 4)) goto bad;
    while (fread(c, 1, 8, f) == 8) {
        uint32_t n = bsmp_rd32(c + 4);
        if (!memcmp(c, "fmt ", 4)) {
            uint8_t fm[16];
            if (n < 16 || fread(fm, 1, 16, f) != 16) goto bad;
            fmt_ok = (fm[0] | fm[1] << 8) == 1 && (fm[2] | fm[3] << 8) == 1 && bsmp_rd32(fm + 4) == BSMP_RATE && (fm[14] | fm[15] << 8) == 16;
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
static void put32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }

int main(int argc, char **argv)
{
    unsigned zones = (unsigned)argc - 3;
    static int16_t *pcm[BSMP_ZONES];
    static uint32_t frames[BSMP_ZONES];
    static uint8_t root[BSMP_ZONES], hdr[BSMP_HDR];
    int peak = 1;
    if (argc < 4 || zones > BSMP_ZONES || strlen(argv[2]) > 15) {
        fprintf(stderr, "usage: gkbass OUT.GKB NAME(<= 15) ROOT:SOUND.wav ... (1 to %d sounds, rising roots)\n", BSMP_ZONES);
        return 2;
    }
    for (unsigned z = 0; z < zones; ++z) {
        char *colon = strchr(argv[3 + z], ':');
        int r = atoi(argv[3 + z]);
        uint32_t n = 0, s = 0;
        if (!colon || r < 0 || r > 127 || (z && r <= root[z - 1])) { fprintf(stderr, "%s: ROOT:SOUND.wav, roots rising\n", argv[3 + z]); return 2; }
        root[z] = (uint8_t)r;
        int16_t *w = load_wav(colon + 1, &n);
        if (!w || !n) { fprintf(stderr, "%s: can't read\n", colon + 1); return 1; }
        while (s < n && abs(w[s]) < 100) ++s;          /* the silence before it (an MP3's priming) */
        s = s > 16 ? s - 16 : 0;
        n -= s;
        if (n > MAX_FRAMES) n = MAX_FRAMES;
        if (n < 2 * FADE) { fprintf(stderr, "%s: too short\n", colon + 1); return 1; }
        memmove(w, w + s, n * 2);
        for (uint32_t i = 0; i < FADE; ++i) w[n - FADE + i] = (int16_t)(w[n - FADE + i] * (int32_t)(FADE - 1 - i) / FADE);
        for (uint32_t i = 0; i < n; ++i) if (abs(w[i]) > peak) peak = abs(w[i]);
        pcm[z] = w; frames[z] = n;
    }
    double gain = 0.9 * 32767.0 / peak;
    FILE *o = fopen(argv[1], "wb");
    if (!o) { perror(argv[1]); return 1; }
    memset(hdr, 0, sizeof hdr);
    put32(hdr, BSMP_MAGIC); hdr[4] = 1; hdr[6] = BSMP_HDR & 255; hdr[7] = BSMP_HDR >> 8; put32(hdr + 8, BSMP_RATE);
    hdr[12] = (uint8_t)zones; hdr[13] = BSMP_HEAD; hdr[14] = BSMP_CHUNK & 255; hdr[15] = BSMP_CHUNK >> 8;
    memcpy(hdr + 16, argv[2], strlen(argv[2]));
    fwrite(hdr, 1, BSMP_HDR, o);
    uint32_t at = BSMP_HDR;
    for (unsigned z = 0; z < zones; ++z) {
        for (uint32_t i = 0; i < frames[z]; ++i) {
            double v = pcm[z][i] * gain;
            pcm[z][i] = (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
        }
        uint32_t chunks = (frames[z] + BSMP_CHUNK_FRAMES - 1) / BSMP_CHUNK_FRAMES, bytes = chunks * BSMP_CHUNK;
        uint8_t *sea = fm1_sea_encode(pcm[z], frames[z], gke_dqt);
        if (!sea) { fprintf(stderr, "encode failed\n"); return 1; }
        uint8_t *e = hdr + 32 + 16 * z;
        e[0] = root[z]; put32(e + 4, frames[z]); put32(e + 8, at); put32(e + 12, chunks);
        fseek(o, (long)at, SEEK_SET);
        fwrite(sea, 1, bytes, o);
        free(sea);
        at = (at + bytes + 511u) & ~511u;
    }
    put32(hdr + 508, bsmp_crc32(hdr, 508));
    fseek(o, 0, SEEK_SET);
    fwrite(hdr, 1, BSMP_HDR, o);
    fseek(o, 0, SEEK_END);
    long end = ftell(o);
    static const uint8_t pad[512];
    if (end < (long)at) fwrite(pad, 1, (size_t)(at - (uint32_t)end), o);
    if (fclose(o)) { perror(argv[1]); return 1; }
    printf("%s: %s, %u sounds, %u KB, level x%.2f\n", argv[1], argv[2], zones, at / 1024u, gain);
    return 0;
}

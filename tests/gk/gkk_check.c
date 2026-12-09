/* SPDX-License-Identifier: GPL-3.0-only WITH GPL-3.0-linking-exception */
/* Groove Keystone host test (tests/gk/run.sh). Checks a .GKK as app/samples.c valid() + its CRC + mapped_data() chunk heads, and as bass_sd.c lists it;
 * prints each pad's SEA decode hash (same hash as the web app's check). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "gke_dqt.inc"
#include "fm1_sea.h"
static uint32_t rd(const uint8_t *p) { return p[0] | p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint32_t crc(uint32_t c, const uint8_t *p, size_t n) { while (n--) { c ^= *p++; for (int k = 0; k < 8; ++k) c = c >> 1 ^ (0xedb88320u & (0u - (c & 1u))); } return c; }
int main(int argc, char **argv)
{
    FILE *f = fopen(argv[1], "rb"); if (!f) { perror(argv[1]); return 1; } static uint8_t d[300000]; size_t n = fread(d, 1, sizeof d, f); fclose(f);
    int bad = 0;
#define C(x) do { if (!(x)) { printf("BAD: %s\n", #x); bad = 1; } } while (0)
    C(n >= 1024 && n <= 212992);
    C(rd(d) == 0x53314d46u); C(rd(d + 4) == 2 || rd(d + 4) == 3);   /* the standard kit's 8 pads (version 2); 16 before it */ C(rd(d + 8) == n); C(rd(d + 16) == 0); C(rd(d + 20) == 32000); C(rd(d + 24) == 0 && rd(d + 28) == 0);
    const uint8_t *pad = d + 928;
    C(!memcmp(pad, "GKK1", 4)); C(pad[19] == 0);
    for (int i = 4; i < 19; ++i) C(!pad[i] || (pad[i] >= 32 && pad[i] <= 126));
    for (unsigned i = 32 + 32 * 28 + 20; i < 1024; ++i) C(!d[i]);
    unsigned next = 1024;
    for (int e = 0; e < 32; ++e) {
        const uint8_t *x = d + 32 + 28 * e; uint32_t off = rd(x), fr = rd(x + 4), by = rd(x + 8);
        C(off == next); C(by == (fr + 319) / 320 * 228); C(by <= n - next); C(x[27] == 0);
        for (int k = 0; k < 15; ++k) C(!x[12 + k] || (x[12 + k] >= 32 && x[12 + k] <= 126));
        if (fr) {
            uint32_t h = 0; int16_t pcm[320];
            for (uint32_t b = 0; b * 320 < fr; ++b) {
                C(fm1_sea_decode(d + off + b * 228, 228, 5, gke_dqt, pcm) == 0);
                for (unsigned i = 0; i < 320 && b * 320 + i < fr; ++i) h = h * 31u + (uint32_t)(int32_t)pcm[i];
            }
            printf("pad %2d %-15.15s %6u frames  hash %u\n", e, (const char *)x + 12, fr, h);
        }
        next += by;
    }
    C(next == n);
    for (unsigned p = 1024; p < n; p += 228) C(d[p] == 1 && d[p + 1] == 0x45 && d[p + 2] == 20 && d[p + 3] == 0x5a);
    static const uint8_t z[8];
    uint32_t c = crc(~0u, d, 12); c = crc(c, z, 8); c = ~crc(c, d + 20, n - 20);
    C(c == rd(d + 12));
    printf("%s: kit \"%.15s\", %zu bytes, %s\n", argv[1], pad + 4, n, bad ? "REJECTED" : "as the firmware wants it");
    return bad;
}

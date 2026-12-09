/* SPDX-License-Identifier: GPL-3.0-only WITH GPL-3.0-linking-exception */
/* Groove Keystone host test (tests/gk/run.sh): two engine_render outputs compared: the difference's RMS against the
 * reference's, in dB, per 4 s and overall, and the largest sample difference. Fails above LIMIT dB (default -80).
 *   engine_diff REF.raw NEW.raw [LIMIT] */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <math.h>
int main(int argc, char **argv)
{
    if (argc < 3) { fprintf(stderr, "usage: engine_diff REF.raw NEW.raw [LIMIT_DB]\n"); return 2; }
    FILE *a = fopen(argv[1], "rb"), *b = fopen(argv[2], "rb"); if (!a || !b) { perror("open"); return 2; }
    double limit = argc > 3 ? atof(argv[3]) : -80, s = 0, d = 0, ps = 0, pd = 0, worst = 0, worst_part = -200; long n = 0, part = 44100L * 2 * 4;
    int32_t x, y; int ok = 1;
    printf("engine: difference per 4 s:");
    while (fread(&x, 4, 1, a) == 1) {
        if (fread(&y, 4, 1, b) != 1) { printf(" (new output shorter)\n"); return 1; }
        double u = x / 8388608.0, v = y / 8388608.0, e = u - v;
        s += u * u; d += e * e; ps += u * u; pd += e * e; if (fabs(e) > worst) worst = fabs(e);
        if (++n % part == 0) { double db = 10 * log10(pd / (ps + 1e-20) + 1e-20); printf(" %.0f", db); if (db > worst_part) worst_part = db; ps = pd = 0; }
    }
    double all = 10 * log10(d / (s + 1e-20) + 1e-20);
    printf(" dB; overall %.1f dB, largest sample %.2g", all, worst);
    if (worst_part > limit) ok = 0;
    printf(ok ? " (limit %.0f dB): same sound\n" : " (limit %.0f dB): DIFFERENT\n", limit);
    return !ok;
}

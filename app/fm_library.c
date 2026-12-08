/* SPDX-License-Identifier: GPL-3.0-only WITH GPL-3.0-linking-exception */
/* Groove Keystone plays its own voices (gk.c), not DX7 banks: the engine's FM hooks stay linked but
 * every MIDI program is the standard DX7 INIT VOICE (one sine carrier, operator 1). */
#include "fm_patch.h"
#include <string.h>

void groove_fm_library_init(void) {}
FM1_DSP_CODE void groove_fm_program(uint8_t p[156], unsigned program)
{
    (void)program;
    memset(p, 0, 156);
    for (unsigned op = 0; op < 6; ++op) {
        uint8_t *q = p + op * 21;
        memset(q, 99, 7);              /* R1..R4, L1..L3 */
        q[8] = 39;                     /* break point C3 */
        q[16] = op == 5 ? 99 : 0;      /* output level: operator 1 only */
        q[18] = 1;                     /* coarse 1, detune centre */
        q[20] = 7;
    }
    memset(p + 126, 99, 4); memset(p + 130, 50, 4);
    p[136] = 1; p[137] = 35; p[141] = 1; p[143] = 3; p[144] = 24;
    memcpy(p + 145, "INIT VOICE", 10);
    p[155] = 63;
}

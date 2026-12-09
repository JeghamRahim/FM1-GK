/* SPDX-License-Identifier: GPL-3.0-only WITH GPL-3.0-linking-exception */
#include "instrument.h"
#include "gk_guard.h"
#include "fm1_engine_control.h"
#include "gk.h"
#include "gke.h"
#include <stdlib.h>
#include <string.h>

/* Device protocol: F0 7D 'F' 'M' 02 cmd token-lo token-hi packed checksum F7.
 * Packing is an LSB-first stream of 8-bit bytes in 7-bit MIDI data. Checksum
 * makes the sum from 7D through checksum zero modulo 128. Replies set cmd bit
 * 6, and begin with status (0 success, 1 empty, 64-error for negative errors).
 * One request at a time; exact retries receive the cached reply. Each reply
 * fits the SDK's 128-byte outgoing queue. Groove Keystone keeps the device info,
 * the sample bank and the statistics commands; its songs use gk.c's own SysEx.
 */
#ifdef FM1_HOST_TEST
#include <stdatomic.h>
#define TRANSFER_WORD _Atomic(unsigned)
#else
#define TRANSFER_WORD volatile unsigned
#endif
static struct { uint8_t bytes[192], source; TRANSFER_WORD length; } incoming;
static struct reply_cache {
    uint8_t request[192], reply[96];
    unsigned request_length, reply_length, pending;
    uint32_t started;
} replies[3];
static unsigned session_source;
static uint32_t last_activity;
static void barrier(void)
{
#ifndef FM1_HOST_TEST
    __asm__ volatile("csync" ::: "memory");
#endif
}
void fm1_app_sysex(const uint8_t *m, size_t n)
{
    if (gk_sysex_receive(m, n)) return; /* Groove Keystone patterns (F0 7D 44 41 ...) */
    if (!m || n < 6 || n > sizeof incoming.bytes || m[0] != 0xf0 || m[n - 1] != 0xf7 ||
        incoming.length)
        return;
    if (!(n >= 8 && m[1] == 0x7d && m[2] == 'F' && m[3] == 'M' && m[4] == 2) &&
        !(n == 6 && m[1] == 0x7f && (m[2] == 0 || m[2] == 0x7f) && m[3] == 6))
        return;
    incoming.source = (uint8_t)fm1_midi_input_source();
    memcpy(incoming.bytes, m, n);
    barrier();
    incoming.length = (unsigned)n;
    fm1_control_request();
}
void groove_transfer_init(void)
{
    gk_guard_stage(GKG_TRANSFER_INIT);
    incoming.length = 0; memset(replies,0,sizeof replies);
    session_source = FM1_MIDI_USB;
}
static uint32_t get32(const uint8_t *p)
{ return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static void put32(uint8_t *p, uint32_t value)
{ for (unsigned i = 0; i < 4; ++i) p[i] = (uint8_t)(value >> (i * 8U)); }
static int command(unsigned cmd, const uint8_t *data, unsigned n, uint8_t *out, unsigned *count)
{
    *count = 0;
    /* Additive capability reply. */
    if (cmd == 22 && !n) {
        out[0]=1; out[1]=128; out[2]=0; out[3]=0;   /* no DX7 library banks */
        put32(out+4,GROOVE_GK_SAMPLE_LIMIT); out[8]=1; /* session roles */
        out[9]=4;   /* Groove Keystone: 4 the standard kit (8 drum lanes, one sample kit of 8 pads, SYSEX.md); before it 1 banks v3, 2 16 lanes */
        *count=10; return 0;
    }
    /* The audio engine's breakdown of its slowest block since the reset (24), as the CPU page:
     * GKE_PROF_N x u16 per mille of a block, u8 drum voices, u32 audio overruns. */
    if (cmd == 23 && !n) {
        unsigned pm[GKE_PROF_N], voices; gke_prof_read(pm, &voices);
        for (unsigned i = 0; i < GKE_PROF_N; ++i) { out[2 * i] = (uint8_t)pm[i]; out[2 * i + 1] = (uint8_t)(pm[i] >> 8); }
        out[2 * GKE_PROF_N] = (uint8_t)voices;
        struct fm1_audio_stats st; fm1_audio_stats_read(&st);
        put32(out + 2 * GKE_PROF_N + 1, st.overruns);
        *count = 2 * GKE_PROF_N + 5; return 0;
    }
    if (cmd == 24 && !n) { gke_prof_reset(); return 0; }
#ifndef FM1_HOST_TEST
    if (cmd == 26 && !n) {
        void fm1_audio_bench(uint32_t out[7]);
        uint32_t b[7]; fm1_audio_bench(b);
        for (unsigned i = 0; i < 7; ++i) put32(out + 4 * i, b[i]);
        *count = 28; return 0;
    }
#endif
    if (cmd == 25 && n == 1) { gke_debug_bypass = data[0]; gke_prof_reset(); return 0; }   /* GKE_BYPASS_* (measuring) */
    if (cmd == 20 && !n) {
        put32(out, groove_master_state());
        *count = 4; return 0;
    }
    if (cmd == 19 && !n) {
        struct fm1_audio_stats stats; fm1_audio_stats_read(&stats);
        put32(out, stats.blocks); put32(out+4, stats.short_intervals);
        put32(out+8, stats.overruns); put32(out+12, stats.peak_ticks);
        *count = 16; return 0;
    }
    if (cmd == 18 && !n) {
        struct fm1_render_stats s; groove_audio_stats(&s);
        put32(out, s.render_ticks); put32(out+4, s.peak_ticks);
        put32(out+8, s.midi_ticks); put32(out+12, s.adapted);
        put32(out+16, s.overloads); put32(out+20, s.voice_capacity);
        put32(out+24, s.master_gain); put32(out+28, s.deadline_ticks);
        *count = 32; return 0;
    }
    if (cmd == 17 && !n) {
        struct fm1_engine_stats stats;
        fm1_engine_stats_read(&stats);
        put32(out, stats.submitted); put32(out + 4, stats.completed);
        put32(out + 8, stats.underruns); put32(out + 12, stats.midi_dropped);
        out[16] = (uint8_t)groove_samples_status();
        out[17] = (uint8_t)groove_edit_recording();
        *count = 18; return 0;
    }
    if (cmd == 11 && !n) {
        out[0] = (uint8_t)groove_samples_status();
        put32(out + 1, groove_samples_size());
        /* Region size, not the new-bank cap: SDK clients require this exact value.
         * groove_samples_begin rejects banks over GROOVE_GK_SAMPLE_LIMIT. */
        put32(out + 5, GROOVE_SAMPLE_BYTES);
        *count = 9; return 0;
    }
    if (cmd == 12 && n == 4) return groove_samples_begin(get32(data));
    if (cmd == 13 && n > 4 && n <= 132) return groove_samples_write(get32(data), data + 4, n - 4);
    if (cmd == 14 && !n) return groove_samples_finish();
    if (cmd == 15 && n == 5 && data[4] <= 64) {
        int r = groove_samples_read(get32(data), out, data[4]);
        if (!r) *count = data[4];
        return r;
    }
    if (cmd == 16 && !n) { groove_samples_cancel(); return 0; }
    if (cmd == 0 && !n) {
        out[0] = 5;   /* version 5: no project slots, settings only */
        out[1] = 0;
        out[2] = 0;
        out[3] = out[4] = 0;
        out[5] = (uint8_t)groove_clock_mode();
        for (unsigned t = 0; t < GROOVE_TRACKS; ++t)
            out[6 + t] = (uint8_t)groove_source_type(t);
        *count = 14;
        return 0;
    }
    return GROOVE_PROJECT_INVALID;
}
void groove_transfer_poll(void)
{
    uint32_t now = fm1_millis();
    /* Retry each port independently. A blocked BLE reply never delays USB
     * notes or its transfer ACK. Cached retries also belong to that port. */
    for (unsigned p=0;p<3;++p) if (replies[p].pending) {
        int r=fm1_midi_send_port(p,replies[p].reply,replies[p].reply_length);
        if (r!=-2 || now-replies[p].started>2000U) replies[p].pending=0;
    }
    unsigned n = incoming.length;
    if (!n) return;
    barrier();
    unsigned source=incoming.source;
    struct reply_cache *c=&replies[source];
    if (c->pending) return;
    if (c->request_length == n && !memcmp(c->request, incoming.bytes, n) && c->reply_length) {
        incoming.length = 0;
        c->started=now;
        if (source==session_source || groove_samples_status()!=3) last_activity=now;
        c->pending=fm1_midi_send_port(source,c->reply,c->reply_length)==-2;
        return;
    }
    /* Keep the last file reply across MMC and rejected frames.
     * These can arrive while the sender is retrying a lost chunk ACK. Hold
     * the incoming mailbox until validation has consumed all of its bytes. */
    const uint8_t *message = incoming.bytes;
    for (unsigned i = 1; i + 1 < n; ++i)
        if (message[i] >= 128)
            goto discard;
    if (message[1] == 0x7f) {
        unsigned code = message[4];
        barrier();
        incoming.length = 0;
        if (groove_midi_clock_accept(source, code == 1 ? 0xfc : 0xfa)) groove_screen_mmc(code);
        return;
    }
    if (n < 10 || message[5] >= 64)
        goto discard;
    unsigned sum = 0;
    for (unsigned i = 1; i + 1 < n; ++i)
        sum += message[i];
    if (sum & 127U)
        goto discard;
    uint8_t data[132], response[65];
    unsigned bits = 0, value = 0, bytes = 0;
    for (unsigned i = 8; i + 2 < n; ++i) {
        value |= (unsigned)message[i] << bits;
        bits += 7;
        if (bits >= 8) {
            if (bytes == sizeof data)
                goto discard;
            data[bytes++] = (uint8_t)value;
            value >>= 8;
            bits -= 8;
        }
    }
    if (value || bits >= 7)
        goto discard;
    if (groove_samples_status() == 3 && source != session_source) {
        uint8_t busy[12]; memcpy(busy,message,8); busy[5]|=64;
        busy[8]=64-FM1_FLASH_BUSY; busy[9]=0; unsigned sum=0;
        for (unsigned i=1;i<10;++i) sum+=busy[i];
        busy[10]=(uint8_t)((0U-sum)&127U); busy[11]=0xf7;
        (void)fm1_midi_send_port(source,busy,sizeof busy);
        goto discard;
    }
    memcpy(c->request, message, n);
    barrier();
    incoming.length = 0;
    c->request_length = n;
    c->reply_length = 0;
    unsigned count = 0;
    int r = command(c->request[5], data, bytes, response + 1, &count);
    if (!r && groove_samples_status() == 3) session_source = source;
    response[0] = (uint8_t)(r < 0 ? 64 - r : r);
    memcpy(c->reply, c->request, 8);
    c->reply[5] |= 64;
    unsigned at = 8;
    value = bits = 0;
    for (unsigned i = 0; i <= count; ++i) {
        value |= (unsigned)response[i] << bits;
        bits += 8;
        while (bits >= 7) {
            c->reply[at++] = value & 127U;
            value >>= 7;
            bits -= 7;
        }
    }
    if (bits)
        c->reply[at++] = value & 127U;
    sum = 0;
    for (unsigned i = 1; i < at; ++i)
        sum += c->reply[i];
    c->reply[at++] = (uint8_t)((0U - sum) & 127U);
    c->reply[at++] = 0xf7;
    c->reply_length = at;
    c->started = last_activity = now;
    c->pending = fm1_midi_send_port(source,c->reply,c->reply_length)==-2;
    return;
discard:
    barrier();
    incoming.length = 0;
}

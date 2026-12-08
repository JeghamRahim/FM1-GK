/* SPDX-License-Identifier: GPL-3.0-only WITH GPL-3.0-linking-exception */
/* Groove Keystone: the m-card's microSD (gk_sd.h). fm1-base's card layer (third_party/sd/sd.c) and file system
 * (third_party/sd/sd_fs.c, which brings FatFs) in one unit, on felucca-bsp's fm1_sd_hw.h, joined to GK's LCD:
 *   - a card session starts once the panel's DMA is done (lcd_sync: fm1_screen_pending) and gives SPI1 back as
 *     lcd.inc runs it (CON 0x4021, baud GK_LCD_BAUD, PC7 high, PC8 an output);
 *   - lcd.inc calls gk_sd_lend before it uses SPI1, which ends a card stream left open (none in phase 1).
 * GK_SD_HOST (tests/sd/run.sh): the modelled card of third_party/sd/tests in place of the hardware. */
#include "gk_sd.h"
#if GK_SD
#include <stdint.h>
#include <string.h>
#ifndef GK_SD_HOST
#include "fm1.h"
#include "fm1_device.h"
#endif

/* ---- what the fm1-base sources take from its platform ---- */
#define PLAT_POOL                          /* (fm1-base's pool section: GK's RAM is all DMA-capable main RAM) */
#define FM1B_MSC 0                         /* no USB drive: the SDK's USB stays MIDI */
#define GK_LCD_BAUD 4u                     /* lcd.inc's SPI1 divider (fm1_screen_init) */
#ifndef GK_SD_HOST
static uint32_t plat_ms(void) { return fm1_millis(); }
#define SD_TICKS() fm1_device_ticks()      /* TIMER4, 24 MHz (app/board/device.c) */
#define SD_TICKS_PER_US 24u
#endif
static int plat_cpu_396(void) { return 0; }
static uint32_t lcd_baud_run = GK_LCD_BAUD;

static void sd_bus_lend(void);
#ifdef GK_SD_HOST
#include "sd_card_model.h"                 /* third_party/sd/tests: the card, plat_ms's clock, fm1_wdt_feed */
static uint32_t plat_ms(void) { return sdm_ms; }
static void lcd_sync(void) { gk_test_lcd_sync(); }
#else
static void fm1_wdt_feed(void) {}           /* (no watchdog of GK's own: the calls are bounded by sd.c's budgets) */
#include "fm1_sd_hw.h"
static void lcd_sync(void)                 /* the panel's last DMA done, CS high: SPI1 free */
{
    while (fm1_screen_pending() > 0) {
    }
}
#endif

#include "../../third_party/sd/sd.c"
#include "../../third_party/sd/sd_fs.c"

void gk_sd_wake(unsigned lcd_baud) { sd_wake(lcd_baud); }
int gk_sd_mounted(void) { return sd_mounted && sd.state == 1; }
/* The card still there: the volume's window sector read again into the window (FatFs keeps it; a clean window only,
 * so nothing unwritten is lost). 0, or the read's SD_E_* (the card then taken for lost: plat_sd_state < 0). */
int gk_sd_ping(void)
{
    if (!gk_sd_mounted()) return SD_E_STATE;
    if (sd_fs.wflag || sd_fs.winsect >= sd.sectors) return 0;
    return plat_sd_read((uint32_t)sd_fs.winsect, sd_fs.win, 1);
}
void gk_sd_lend(void) { sd_bus_lend(); }

/* ---- phase 1: the check of a new m-card ---- */
/* The check moves whole sectors at sector offsets, so FatFs hands its buffer to sd.c directly, which DMAs into it
 * and never needs its bounce block: the check borrows that block, sd_blk (no RAM of its own). */
enum { CHECK_BYTES = 64u * 1024u, CHECK_CHUNK = 512u };
#define check_buf sd_blk

static uint8_t check_pattern(uint32_t at) { return (uint8_t)(at * 31u + (at >> 8) * 7u + 0x5Au); }

static char *put_text(char *p, char *end, const char *s)
{
    while (*s && p < end) {
        char c = *s++;
        *p++ = c >= 'a' && c <= 'z' ? (char)(c - 32) : c;   /* GK's font: capitals */
    }
    return p;
}

static char *put_number(char *p, char *end, uint32_t v)
{
    char digits[10];
    unsigned n = 0;
    do
        digits[n++] = (char)('0' + v % 10u);
    while ((v /= 10u) && n < sizeof digits);
    while (n && p < end)
        *p++ = digits[--n];
    return p;
}

static uint32_t check_kbs(uint32_t bytes, uint32_t ms) { return ms ? bytes / ms * 1000u / 1024u : bytes / 1024u * 1000u; }

static int check_files(gk_sd_report_t *r)
{
    FIL f;
    UINT n;
    uint32_t at, t0;
    FRESULT fr = f_mkdir("GK");
    if (fr != FR_OK && fr != FR_EXIST)
        return SD_E_WRITE;
    if (f_open(&f, "GK/SDTEST.BIN", FA_CREATE_ALWAYS | FA_WRITE) != FR_OK)
        return SD_E_WRITE;
    t0 = plat_ms();
    for (at = 0; at < CHECK_BYTES; at += CHECK_CHUNK) {
        for (n = 0; n < CHECK_CHUNK; n++)
            check_buf[n] = check_pattern(at + n);
        if (f_write(&f, check_buf, CHECK_CHUNK, &n) != FR_OK || n != CHECK_CHUNK) {
            f_close(&f);
            return SD_E_WRITE;
        }
    }
    fr = f_close(&f);                       /* (the FAT and the directory entry written too: in the time) */
    r->write_kbs = check_kbs(CHECK_BYTES, plat_ms() - t0);
    if (fr != FR_OK)
        return SD_E_WRITE;
    if (f_open(&f, "GK/SDTEST.BIN", FA_READ) != FR_OK)
        return SD_E_READ;
    t0 = plat_ms();
    for (at = 0; at < CHECK_BYTES; at += CHECK_CHUNK) {
        if (f_read(&f, check_buf, CHECK_CHUNK, &n) != FR_OK || n != CHECK_CHUNK) {
            f_close(&f);
            return SD_E_READ;
        }
        for (n = 0; n < CHECK_CHUNK; n++)
            if (check_buf[n] != check_pattern(at + n)) {
                f_close(&f);
                return 1;
            }
    }
    r->read_kbs = check_kbs(CHECK_BYTES, plat_ms() - t0);
    f_close(&f);
    return 0;
}

int gk_sd_check(gk_sd_report_t *r, char *line, unsigned size)
{
    plat_sd_info_t info;
    char *p = line, *end = line + (size ? size - 1u : 0u);
    memset(r, 0, sizeof *r);
    r->result = plat_sd_start();
    if (r->result == 0)
        r->result = check_files(r);
    plat_sd_info(&info);
    r->mb = info.sectors / 2048u;
    r->khz = info.khz;
    r->crc_errors = info.crc_errors;
    r->retries = info.retries;
    r->timeouts = info.timeouts;
    r->dma = info.dma;
    r->hc = info.hc;
    if (!size)
        return r->result;
    p = put_text(p, end, "SD ");            /* 38 characters at most: GK's hint line */
    if (r->result == 0) {
        p = put_text(p, end, "OK ");
        p = put_number(p, end, (r->khz + 500u) / 1000u);
        p = put_text(p, end, r->dma ? "MHZ DMA W" : "MHZ W");
        p = put_number(p, end, r->write_kbs);
        p = put_text(p, end, " R");
        p = put_number(p, end, r->read_kbs);
        p = put_text(p, end, " KB/S");
    } else {
        if (info.sectors) {
            p = put_number(p, end, r->mb);
            p = put_text(p, end, "MB ");
        }
        p = put_text(p, end, r->result == 1 ? "READ BACK WRONG" : plat_sd_what(r->result));
    }
    *p = 0;
    return r->result;
}
#endif

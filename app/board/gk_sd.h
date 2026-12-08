/* SPDX-License-Identifier: GPL-3.0-only WITH GPL-3.0-linking-exception */
/* Groove Keystone: a microSD card on the m-card board (github.com/jvitkauskas/m-card), which shares the LCD's SPI1.
 * The card layer and the file system are fm1-base's (third_party/sd: device/sd.c, lib/sd_fs.c, FatFs), on
 * felucca-bsp's fm1_sd_hw.h; app/board/sd_card.c joins them to GK's LCD driver (lcd.inc).
 *
 * Off unless GK_SD is 1: a firmware without it has none of this code and draws exactly as before.
 *
 * Control task only, never from audio, timer, MIDI or SysEx callbacks: every call borrows SPI1 between two LCD
 * transfers and blocks until it is done (a sector ~0.3 ms at 20 MHz, the start up to ~1 s, a card that's gone up to
 * ~1.5 s a call). FatFs (ff.h: f_open, f_read, ... on drive "") works once gk_sd_start has mounted the card. */
#ifndef GK_SD_H
#define GK_SD_H
#include <stdint.h>

#ifndef GK_SD
#define GK_SD 0
#endif

/* ---- fm1-base plat.h, the SD part (what device/sd.c and lib/sd_fs.c define and use) ---- */
enum { SD_E_NOCARD = -1,                               /* nothing answers */
       SD_E_INIT = -2,                                 /* a card, but it didn't start */
       SD_E_CARD = -3,                                 /* a card this doesn't take (an MMC, a voltage) */
       SD_E_TIMEOUT = -4, SD_E_CRC = -5,               /* the card stopped answering; data kept arriving damaged */
       SD_E_READ = -6, SD_E_WRITE = -7,                /* the card refused */
       SD_E_RANGE = -8,                                /* sectors past the card's end */
       SD_E_STATE = -9,                                /* not started (plat_sd_start) */
       SD_E_NOFS = -10,                                /* started, but no FAT file system: sectors only */
       SD_E_BUSY = -11 };                              /* a stream's block not ready yet: call again */
int plat_sd_start(void);           /* find the card, start it, mount its FAT: 0, or SD_E_* */
void plat_sd_stop(void);           /* files unmounted, the card let go */
int plat_sd_state(void);           /* 1 started, 0 not, < 0 the last start's SD_E_* */
const char *plat_sd_what(int e);   /* an SD_E_* (or 0, 1) in a few words */
uint32_t plat_sd_sectors(void);    /* 512-byte sectors (0: not started) */
int plat_sd_read(uint32_t sector, void *buf, uint32_t n);
int plat_sd_write(uint32_t sector, const void *buf, uint32_t n);
typedef struct {
    uint32_t sectors, khz;
    uint32_t crc_errors, retries, timeouts;
    uint8_t hc, dma, ver;
} plat_sd_info_t;
void plat_sd_info(plat_sd_info_t *i);
int plat_sd_read_open(uint32_t sector, uint32_t n);
int plat_sd_read_next(void *buf, uint32_t wait_us);
int plat_sd_write_open(uint32_t sector);
int plat_sd_write_next(const void *buf);
int plat_sd_close(void);

/* ---- GK ---- */
/* panel.c's fm1_screen_init, before the panel's first command: a card still in SD mode from power-on put in SPI
 * mode, where it hears only what it is selected for (fm1-base sd_wake, m-bootloader#44). Nothing without GK_SD */
/* the LCD about to use SPI1 (lcd.inc): a card stream left open ended first. Nothing without GK_SD */
#if GK_SD
void gk_sd_wake(unsigned lcd_baud);
void gk_sd_lend(void);
int gk_sd_mounted(void);           /* 1: the card started and its FAT mounted */
int gk_sd_ping(void);              /* one sector read to see the card's still there: 0, or SD_E_* (then it's lost) */
#else
static inline void gk_sd_wake(unsigned lcd_baud) { (void)lcd_baud; }
static inline void gk_sd_lend(void) {}
#endif

/* phase 1's check of a new m-card: start the card, write GK/SDTEST.BIN (64 KiB), read it back and compare, time
 * both. One line for the screen (38 characters at most), e.g. "SD OK 20MHZ DMA W980 R1310 KB/S", or
 * "SD 7580MB NO FAT FILE SYSTEM". 0 passed, else an SD_E_* or 1
 * (the data read back differed) */
typedef struct {
    int result;                      /* 0, SD_E_*, or 1: read back wrong */
    uint32_t mb, khz, write_kbs, read_kbs;
    uint32_t crc_errors, retries, timeouts;
    uint8_t dma, hc;
} gk_sd_report_t;
int gk_sd_check(gk_sd_report_t *r, char *line, unsigned size);
#endif

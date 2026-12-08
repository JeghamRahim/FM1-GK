/* SPDX-License-Identifier: GPL-3.0-only WITH GPL-3.0-linking-exception */
/* Groove Keystone's SD glue (app/board/sd_card.c) on the host, against fm1-base's modelled card
 * (third_party/sd/tests/sd_card_model.h): the check a new m-card gets (gk_sd_check), with no card, a card with no
 * file system, a formatted SDHC and SDSC card, a card that damages blocks above 12 MHz, and blocks damaged in
 * transit; and that every card call hands SPI1 back to the LCD (no session left open, none begun while the panel's
 * DMA runs). Run by tests/sd/run.sh. */
#define GK_SD 1
#define GK_SD_HOST 1
#define FF_USE_MKFS 1
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned lcd_syncs, lcd_busy;          /* the panel's DMA running (set by the test) */
static unsigned lcd_overlap;                  /* a card session open while the panel's DMA ran */
static void gk_test_lcd_sync(void);
#include "../../app/board/sd_card.c"

static void gk_test_lcd_sync(void)            /* as sd_card.c's lcd_sync: wait for the panel's DMA */
{
    lcd_syncs++;
    if (sdm.open)
        lcd_overlap++;
    lcd_busy = 0;                             /* (the DMA ends while it's waited for) */
}

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

static void card(uint32_t sectors, int hc, int v2)
{
    free(sdm.img);
    memset(&sdm, 0, sizeof sdm);
    sdm.img = calloc(sectors, 512);
    sdm.sectors = sectors;
    sdm.hc = hc;
    sdm.v2 = v2;
    sdm.idle = 1;
    sdm.init_left = 3;
    plat_sd_stop();
}

static void format(int fmt)
{
    static uint8_t work[4096];
    MKFS_PARM opt = {(BYTE)fmt, 0, 0, 0, 0};
    CHECK(plat_sd_start() == SD_E_NOFS);
    CHECK(f_mkfs("", &opt, work, sizeof work) == FR_OK);
}

static int file_ok(void)                      /* GK/SDTEST.BIN on the card as gk_sd_check wrote it */
{
    static uint8_t buf[CHECK_BYTES];
    FIL f;
    UINT n;
    uint32_t i;
    if (plat_sd_start() || f_open(&f, "GK/SDTEST.BIN", FA_READ) != FR_OK)
        return 0;
    if (f_read(&f, buf, sizeof buf, &n) != FR_OK || n != CHECK_BYTES || f_size(&f) != CHECK_BYTES)
        return f_close(&f), 0;
    f_close(&f);
    for (i = 0; i < CHECK_BYTES; i++)
        if (buf[i] != check_pattern(i))
            return 0;
    return 1;
}

static void run(const char *what, int expect, const char *line_starts)
{
    gk_sd_report_t r;
    char line[48];
    lcd_busy = 1;                             /* a band being drawn when the check begins */
    int rc = gk_sd_check(&r, line, sizeof line);
    printf("  %-28s %-46s (%u retries, %u crc)\n", what, line, r.retries, r.crc_errors);
    CHECK(rc == expect);
    CHECK(r.result == rc);
    CHECK(strncmp(line, line_starts, strlen(line_starts)) == 0);
    CHECK(strlen(line) <= 38);                 /* GK's hint line */
    CHECK(!sdm.open);                         /* SPI1 the LCD's again */
    CHECK(!lcd_busy);                         /* the panel's DMA waited for before the card's first byte */
    CHECK(lcd_overlap == 0);
}

int main(void)
{
    gk_sd_report_t r;
    char tiny[4];

    printf("gk sd: no card\n");
    card(1, 1, 1);
    sdm.absent = 1;
    run("no card", SD_E_NOCARD, "SD NO CARD");

    printf("gk sd: a card with no file system\n");
    card(131072, 1, 1);                        /* 64 MiB SDHC */
    run("unformatted", SD_E_NOFS, "SD 64MB NO FAT FILE SYSTEM");

    printf("gk sd: SDHC, FAT32\n");
    card(131072, 1, 1);
    format(FM_FAT32);
    run("check", 0, "SD OK 20MHZ DMA W");
    CHECK(file_ok());
    run("check again (file replaced)", 0, "SD OK 20MHZ DMA W");
    CHECK(file_ok());

    printf("gk sd: SDSC v1, FAT16\n");
    card(32768, 0, 0);                         /* 16 MiB */
    format(FM_FAT);
    run("check", 0, "SD OK 20MHZ DMA W");
    CHECK(file_ok());

    printf("gk sd: a card that damages blocks above 12 MHz\n");
    card(131072, 1, 1);
    format(FM_FAT32);
    sdm.max_khz = 12000;
    run("check", 0, "SD OK 10MHZ DMA W");
    CHECK(file_ok());

    printf("gk sd: blocks damaged in transit\n");
    card(131072, 1, 1);
    format(FM_FAT32);
    CHECK(plat_sd_start() == 0);
    sdm.flip_next = 2;                         /* the next two blocks read arrive damaged: read again */
    run("check", 0, "SD OK ");
    CHECK(file_ok());

    printf("gk sd: a short line buffer\n");
    gk_sd_check(&r, tiny, sizeof tiny);
    CHECK(strcmp(tiny, "SD ") == 0);
    CHECK(gk_sd_check(&r, tiny, 0) == 0);

    printf("gk sd: the card pulled\n");
    sdm.absent = 1;
    run("check", SD_E_NOCARD, "SD NO CARD");
    sdm.absent = 0;
    run("put back", 0, "SD OK ");

    printf("gk sd: lend with nothing open\n");
    gk_sd_lend();
    CHECK(!sdm.open);

    printf("gk sd: %u card calls waited for the LCD; %u commands, CRC7 bad %u, CRC16 bad %u\n", lcd_syncs, sdm.cmds,
           sdm.crc7_bad, sdm.crc16_bad);
    CHECK(sdm.crc7_bad == 0 && sdm.crc16_bad == 0);
    printf(fails ? "gk sd: %d FAILED\n" : "gk sd: ok\n", fails);
    return fails != 0;
}

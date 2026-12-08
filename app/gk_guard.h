/* SPDX-License-Identifier: GPL-3.0-only WITH GPL-3.0-linking-exception */
/* Groove Keystone boot-loop guard (app/board/gk_guard.c, the FM-1 only).
 * Each start marks how far it got (a stage); a start that runs for 20 s is a good one.
 * After 3 starts in a row that stopped early (a crash restarts the FM-1), the 4th saves
 * those stages in Flash (the user area's last sector, "GKGUARD1") and puts the FM-1 in the
 * chip's USB download mode, as M-Flasher's DOWNLOAD MODE does: firmware can be installed again
 * with no keys and no dongle. The next start after that runs the firmware again. */
#ifndef GK_GUARD_H
#define GK_GUARD_H
#include <stdint.h>
enum {
    GKG_MIDI_INIT = 1, GKG_SAMPLES_INIT, GKG_PROJECT_INIT, GKG_TRANSFER_INIT,
    GKG_SCREEN_INIT, GKG_GK_INIT_DONE, GKG_LCD_INIT_DONE, GKG_SCREEN_INIT_DONE,
    GKG_IO_START,                         /* the engine's USB / Bluetooth start (its first call: app/board/panel.c) */
    GKG_AUDIO_START, GKG_AUDIO_STARTED,   /* fm1_audio_start (app/board/audio.c), after the engine's USB start */
    GKG_FIRST_CONTROL, GKG_AUDIO_RUNNING, GKG_TWO_SECONDS
};
#if defined(FM1_OPEN_WEB) || defined(FM1_HOST_TEST)
#define gk_guard_boot() ((void)0)
#define gk_guard_stage(stage) ((void)(stage))
#define gk_guard_poll(now) ((void)(now))
#else
void gk_guard_boot(void);               /* the first app code of a start (groove_midi_init) */
void gk_guard_stage(unsigned stage);    /* how far this start got */
void gk_guard_poll(uint32_t now);       /* control task, each pass: audio running, 2 s, 20 s */
#endif
#endif

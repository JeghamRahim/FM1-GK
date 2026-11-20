/* SPDX-License-Identifier: GPL-3.0-only WITH GPL-3.0-linking-exception
 * Groove Keystone: every Flash write and erase of the app goes through gke, which
 * keeps the audio out of Flash while it runs (the sampled kit plays from Flash).
 * Include after fm1.h. */
#ifndef GK_FLASH_H
#define GK_FLASH_H
#include <stddef.h>
#include <stdint.h>
int gke_flash_write(uint32_t offset, const void *data, size_t bytes);
int gke_flash_erase(uint32_t offset);
#define fm1_flash_write gke_flash_write
#define fm1_flash_erase gke_flash_erase
#endif

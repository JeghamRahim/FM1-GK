/* Groove Keystone host tests (tests/gk/run.sh): the SDK and board calls gk.c makes, as Flash in RAM and no-ops. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stddef.h>
uint8_t flash[1 << 20];
uint32_t fm1_millis(void) { static uint32_t t; return t += 7; }
uint32_t fm1_flash_size(void) { return sizeof flash; }
int fm1_flash_read(uint32_t o, void *d, size_t n) { if (o + n > sizeof flash) return -1; memcpy(d, flash + o, n); return 0; }
int fm1_flash_write(uint32_t o, const void *d, size_t n) { if (o + n > sizeof flash) return -1; for (size_t i = 0; i < n; ++i) flash[o + i] &= ((const uint8_t *)d)[i]; return 0; }
int fm1_flash_erase(uint32_t o) { o &= ~4095u; memset(flash + o, 0xff, 4096); return 0; }
uint32_t groove_crc32(uint32_t c, const void *data, unsigned n) { const uint8_t *p = data; while (n--) { c ^= *p++; for (int k = 0; k < 8; ++k) c = c >> 1 ^ (0xEDB88320u & (0u - (c & 1u))); } return c; }
unsigned groove_samples_size(void) { return 0; }
#define Z(n) int n() { return 0; }
Z(fm1_audio_load) Z(fm1_audio_stats_read) Z(fm1_ble_connect) Z(fm1_ble_disconnect) Z(fm1_ble_get_device) Z(fm1_ble_get_status)
Z(fm1_ble_scan) Z(fm1_bluetooth_get_status) Z(fm1_control_request) Z(fm1_midi_input_ports) Z(fm1_midi_input_source)
Z(fm1_midi_output_ports) Z(fm1_midi_send) Z(fm1_midi_send_port) Z(groove_clock_mode) Z(groove_midi_clock) Z(groove_midi_gk)
Z(groove_midi_setting) Z(groove_midi_transport) Z(groove_samples_entry) Z(groove_samples_group_name) Z(groove_samples_groups) Z(groove_samples_pads)
Z(groove_samples_status) Z(groove_settings_clock) Z(groove_settings_midi) Z(groove_settings_radio) Z(groove_settings_radio_flags)
Z(groove_settings_role_value) Z(groove_samples_kit_name)

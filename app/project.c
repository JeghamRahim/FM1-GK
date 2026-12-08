/* SPDX-License-Identifier: GPL-3.0-only WITH GPL-3.0-linking-exception */
/* Groove Keystone: the device settings in Flash (Bluetooth, clock, MIDI routing), and the engine's project
 * hooks. GK keeps no engine projects (its songs are its own, gk.c): the user area starts with one settings
 * sector and its staging copy (instrument.h). A change commits in staging before the settings sector is
 * erased; boot finishes a copy an interruption left behind. Boot never writes or starts a BLE connection. */
#include "instrument.h"
#include "gk_guard.h"
#include <stddef.h>
#include <string.h>
#include "gk_flash.h"

enum { SETTINGS_MAGIC = 0x37534d46U /* "FMS7": the settings alone (older records were FMS4..FMS6) */,
       SETTINGS_SECTOR = 0, STAGING_SECTOR = 1 };
_Static_assert(GROOVE_SETTINGS_SECTORS == 2, "settings + staging");
struct header { uint32_t magic, generation, target, crc, commit; };
struct settings { uint8_t role, clock, radio_off, spare; struct groove_midi_config midi; };
static struct record { struct header header; struct settings settings; } record;
static struct settings settings;
static struct groove_project scratch;   /* the engine's (groove_project_scratch) */
static char project_name[12];
static unsigned restore_pending, role_pending, settings_dirty;
static uint32_t settings_changed;
static int settings_result;

struct groove_project *groove_project_scratch(void) { return &scratch; }
void groove_project_name(char name[13])
{
    memcpy(name, project_name, 12);
    name[12] = 0;
}
void groove_project_metadata(const struct groove_project *p) { memcpy(project_name, p->name, sizeof project_name); }

uint32_t groove_crc32(uint32_t crc, const void *data, unsigned bytes)
{
    static const uint32_t table[16] = {
        0x00000000U, 0x1db71064U, 0x3b6e20c8U, 0x26d930acU,
        0x76dc4190U, 0x6b6b51f4U, 0x4db26158U, 0x5005713cU,
        0xedb88320U, 0xf00f9344U, 0xd6d6a3e8U, 0xcb61b38cU,
        0x9b64c2b0U, 0x86d3d2d4U, 0xa00ae278U, 0xbdbdf21cU
    };
    const uint8_t *p = data;
    while (bytes--) {
        crc ^= *p++;
        crc = (crc >> 4) ^ table[crc & 15U];
        crc = (crc >> 4) ^ table[crc & 15U];
    }
    return crc;
}

static uint32_t checksum(void)
{
    uint32_t crc = groove_crc32(~0U, &record.header, offsetof(struct header, crc));
    return ~groove_crc32(crc, &record.settings, sizeof record.settings);
}
/* sector's record into record: 0, GROOVE_PROJECT_EMPTY (none valid there) or a Flash error. */
static int read_sector(unsigned sector)
{
    int r = fm1_flash_read(sector * FM1_FLASH_SECTOR_BYTES, &record, sizeof record);
    if (r) return r;
    const struct header *h = &record.header;
    const struct settings *s = &record.settings;
    if (h->magic != SETTINGS_MAGIC || h->commit || h->target != SETTINGS_SECTOR || h->crc != checksum() ||
        s->role > FM1_BLE_CENTRAL || s->clock > GROOVE_CLOCK_MIDI || (s->radio_off & ~GROOVE_RADIO_ALL) ||
        !groove_midi_config_valid(&s->midi))
        return GROOVE_PROJECT_EMPTY;
    return 0;
}
/* The newer of the settings sector and staging: its sector and generation. */
static int latest(unsigned *sector, uint32_t *generation)
{
    if (fm1_flash_size() < GROOVE_FLASH_BYTES) return FM1_FLASH_UNAVAILABLE;
    unsigned found = 0;
    for (unsigned i = 0; i < 2; ++i) {
        unsigned s = i ? STAGING_SECTOR : SETTINGS_SECTOR;
        int r = read_sector(s);
        if (r < 0) return r;
        uint32_t d = record.header.generation - *generation;
        if (!r && (!found || (d && d < 0x80000000U))) { *sector = s; *generation = record.header.generation; found = 1; }
    }
    return found ? 0 : GROOVE_PROJECT_EMPTY;
}
/* record holds a validated payload; its commit word goes last. */
static int program_record(unsigned sector)
{
    uint32_t address = sector * FM1_FLASH_SECTOR_BYTES, commit = 0;
    record.header.commit = ~0U;
    int r = fm1_flash_erase(address);
    if (!r) r = fm1_flash_write(address, &record, sizeof record);
    if (!r) r = fm1_flash_write(address + offsetof(struct header, commit), &commit, sizeof commit);
    if (!r) r = read_sector(sector);
    return r == GROOVE_PROJECT_EMPTY ? FM1_FLASH_IO : r;
}
/* A copy committed in staging but not yet in the settings sector: finish it. */
static int recover_staging(void)
{
    int r = read_sector(STAGING_SECTOR);
    if (r) return r == GROOVE_PROJECT_EMPTY ? 0 : r;
    const struct header staged = record.header;
    r = read_sector(SETTINGS_SECTOR);
    if (r < 0) return r;
    uint32_t d = record.header.generation - staged.generation;
    if (!r && ((!d && record.header.crc == staged.crc) || (d && d < 0x80000000U))) return 0;
    r = read_sector(STAGING_SECTOR);
    return r ? (r == GROOVE_PROJECT_EMPTY ? FM1_FLASH_IO : r) : program_record(SETTINGS_SECTOR);
}
static int settings_save(void)
{
    if (fm1_flash_size() < GROOVE_FLASH_BYTES) return FM1_FLASH_UNAVAILABLE;
    unsigned sector = SETTINGS_SECTOR;
    uint32_t generation = 0;
    int r = recover_staging();
    if (!r) r = latest(&sector, &generation);
    if (r < 0) return r;
    if (!r && !memcmp(&record.settings, &settings, sizeof settings)) return 0;   /* unchanged: no erase */
    memset(&record, 0, sizeof record);
    record.header.magic = SETTINGS_MAGIC;
    record.header.generation = generation + 1U;
    record.header.target = SETTINGS_SECTOR;
    record.settings = settings;
    record.header.crc = checksum();
    r = program_record(STAGING_SECTOR);
    return r ? r : program_record(SETTINGS_SECTOR);
}
static void settings_mark(void)
{
    settings_dirty = 1;
    settings_changed = fm1_millis();
    settings_result = 0;
}
/* BLE MIDI follows the radio master switch. */
unsigned groove_settings_radio_flags(void) { return (GROOVE_RADIO_ALL ^ settings.radio_off) | GROOVE_RADIO_MIDI; }
unsigned groove_settings_role_value(void) { return settings.role; }
int groove_settings_radio(unsigned flags, unsigned role)
{
    if ((flags & ~GROOVE_RADIO_ALL) || role > FM1_BLE_CENTRAL) return -1;
    flags |= GROOVE_RADIO_MIDI;
    if (flags == groove_settings_radio_flags() && role == settings.role) return 0;
    settings.radio_off = (uint8_t)(GROOVE_RADIO_ALL ^ flags);
    settings.role = (uint8_t)role;
    role_pending = 2;
    settings_mark();
    return 0;
}
void groove_settings_clock(unsigned mode)
{
    if (mode <= GROOVE_CLOCK_MIDI && settings.clock != mode) {
        groove_clock_set(mode);
        settings.clock = (uint8_t)mode;
        settings_mark();
    }
}
void groove_settings_midi(unsigned track, unsigned parameter, int delta)
{
    static const uint8_t limits[] = {2,15,7,1,1,1,3,2,7};
    if (track >= 8 || parameter >= sizeof limits || !delta) return;
    unsigned old = groove_midi_setting(track, parameter);
    unsigned limit=limits[parameter], low=0;
    unsigned port_shift=(parameter==2 || parameter==8) && !(fm1_midi_output_ports()&1U);
    if (port_shift) { old >>= 1; limit >>= 1; }
    if (!(fm1_midi_input_ports()&1U)) {
        if (parameter==6) limit=2;
        if (parameter==7) low=1;
    }
    int value = delta < (int)low - (int)old ? (int)low :
                delta > (int)limit - (int)old ? (int)limit : (int)old + delta;
    if ((unsigned)value == old) return;
    value <<= port_shift;
    struct groove_midi_config c; groove_midi_config_read(&c);
    if (!parameter) { unsigned shift = 2U * (track & 3U); c.mode[track >> 2] = (uint8_t)((c.mode[track >> 2] & ~(3U << shift)) | (unsigned)value << shift); }
    else if (parameter == 1) { unsigned shift = 4U * (track & 1U); c.channel[track >> 1] = (uint8_t)((c.channel[track >> 1] & ~(15U << shift)) | (unsigned)value << shift); }
    else if (parameter == 2) c.flags = (uint8_t)((c.flags & ~7U) | ((unsigned)value & fm1_midi_output_ports()));
    else if (parameter == 3) c.flags = (uint8_t)((c.flags & ~8U) | (value ? 0 : 8U));
    else if (parameter == 4) c.flags = (uint8_t)((c.flags & ~32U) | (value ? 32U : 0));
    else if (parameter == 5) c.flags = (uint8_t)((c.flags & ~16U) | (value ? 16U : 0));
    else if (parameter == 6) c.thru = (uint8_t)((c.thru & ~96U) | (unsigned)value << 5);
    else if (parameter == 7) c.thru = (uint8_t)((c.thru & ~24U) | (unsigned)value << 3);
    else c.thru = (uint8_t)((c.thru & ~7U) | ((unsigned)value & fm1_midi_output_ports()));
    if (!memcmp(&settings.midi, &c, sizeof c)) return;
    groove_midi_config_apply(&c); settings.midi = c;
    if (parameter == 6) groove_settings_clock(GROOVE_CLOCK_MIDI);
    settings_mark();
}
int groove_settings_status(void) { return settings_result; }
void groove_project_init(void)
{
    gk_guard_stage(GKG_PROJECT_INIT);
    memset(&settings, 0, sizeof settings);
    groove_midi_defaults(&settings.midi);
    memcpy(project_name, "GK          ", 12);
    restore_pending = role_pending = 2;
    settings_dirty = 0;
    settings_result = 0;
}
void groove_project_poll(void)
{
    if (restore_pending) {
        unsigned sector = SETTINGS_SECTOR;
        uint32_t generation = 0;
        int r = latest(&sector, &generation);
        if (!r) r = read_sector(sector);
        if (r == FM1_FLASH_BUSY) return;
        if (!r) {
            settings = record.settings;
            groove_midi_config_apply(&settings.midi);
            groove_clock_set(settings.clock);
        }
        restore_pending = 0;
        role_pending = 2;
    }
    if (role_pending == 2) {
        unsigned flags = groove_settings_radio_flags();
        unsigned features = flags & GROOVE_RADIO_ON ? flags >> 1 : 0;
        if (!fm1_bluetooth_configure(features)) role_pending = 1;
    }
    if (role_pending == 1) {
        int r = fm1_ble_set_role(settings.role);
        if (!r || (r != -2 && r != -3))
            role_pending = 0;
    }
    if (settings_dirty && fm1_millis() - settings_changed >= 1500U) {
        int r = settings_save();
        settings_result = r;
        if (!r) settings_dirty = 0;
        else settings_changed = fm1_millis();
    }
}

/*
 * smbios.c - reading the firmware's inventory: SMBIOS (DMTF DSP0134).
 *
 * WHAT SMBIOS IS
 * Every PC's firmware leaves a table in memory that says what the machine
 * is: who made it and what model it is, the BIOS version and date, the
 * board, the processor socket, each memory module (size, speed, maker,
 * part number), the battery's design capacity. Windows' "System
 * Information" and Linux's dmidecode read the same table. An "entry
 * point" structure (found through the bootloader: smbios_source.c) says
 * where the table is and how long.
 *
 * THE TABLE
 * A run of structures, each:
 *
 *     type (1 byte), length (1 byte), handle (2 bytes)   the header
 *     ... (length - 4) more bytes                        formatted fields
 *     "first\0second\0...\0" "\0"                        its strings
 *
 * A field that is text holds a string NUMBER (1 = the first string after
 * the formatted part, 0 = none). The string set ends with an empty string
 * (two NUL bytes in a row; a structure without strings has just the two).
 * Type 127 ends the table.
 *
 * TRUSTING NOTHING
 * The table comes from firmware, and firmware has bugs. So every length
 * is checked against what is left of the table before anything is read,
 * a structure whose strings do not end inside the table ends the walk
 * (keeping what was read before, with HWINFO_SMBIOS_DAMAGED), a field
 * beyond a structure's own length is "not there" (older SMBIOS versions
 * have shorter structures), strings are cut to their field and anything
 * not printable ASCII becomes '?'. The walk is bounded by the table's
 * length (every step moves forward by at least 6 bytes) and optionally
 * by the entry point's structure count. Pure C with no kernel services,
 * so the host fuzzer (tools/fuzz/storage/fuzz_smbios.c) runs it as is.
 */
#include "drivers/sensors/sensors.h"
#include "lib/string.h"

/* ------------------------------------------------------- entry points -- */

static uint8_t sum(const uint8_t *p, size_t n)
{
    uint8_t s = 0;
    for (size_t i = 0; i < n; i++)
        s = (uint8_t)(s + p[i]);
    return s;
}

static uint16_t get16(const uint8_t *p)
{
    return (uint16_t)(p[0] | p[1] << 8);
}

static uint32_t get32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint64_t get64(const uint8_t *p)
{
    return get32(p) | (uint64_t)get32(p + 4) << 32;
}

bool smbios_parse_entry(const void *entry, size_t size, struct smbios_entry *out)
{
    const uint8_t *e = entry;
    memset(out, 0, sizeof *out);
    /* SMBIOS 3: "_SM3_", 24 bytes (length at 6), 64-bit table address. */
    if (size >= 24 && memcmp(e, "_SM3_", 5) == 0) {
        uint8_t length = e[6];
        if (length < 24 || length > size || sum(e, length) != 0)
            return false;
        out->is_64bit = true;
        out->major = e[7];
        out->minor = e[8];
        out->table_length = get32(e + 12);              /* the maximum size */
        out->table_address = get64(e + 16);
        return out->table_length != 0 && out->table_address != 0;
    }
    /* SMBIOS 2: "_SM_", 31 bytes (length at 5), then "_DMI_" at 16 with
     * its own checksum over 15 bytes. */
    if (size >= 31 && memcmp(e, "_SM_", 4) == 0) {
        uint8_t length = e[5];
        if (length < 31 || length > size || sum(e, length) != 0)
            return false;
        if (memcmp(e + 16, "_DMI_", 5) != 0 || sum(e + 16, 15) != 0)
            return false;
        out->major = e[6];
        out->minor = e[7];
        out->table_length = get16(e + 22);
        out->table_address = get32(e + 24);
        out->structures = get16(e + 28);
        return out->table_length != 0 && out->table_address != 0;
    }
    return false;
}

/* --------------------------------------------------------- structures -- */

/* One structure: its formatted part and its strings, both inside the
 * table. */
struct record {
    const uint8_t *data;                /* the header, then the fields      */
    size_t         length;              /* of the formatted part (>= 4)     */
    const uint8_t *strings;             /* the first string                 */
    size_t         strings_length;      /* up to (not including) "\0\0"'s end */
};

/* A byte field at `offset`, or `missing` if the structure is too short. */
static uint8_t field8(const struct record *r, size_t offset, uint8_t missing)
{
    return offset < r->length ? r->data[offset] : missing;
}

static uint16_t field16(const struct record *r, size_t offset, uint16_t missing)
{
    return offset + 2 <= r->length ? get16(r->data + offset) : missing;
}

static uint32_t field32(const struct record *r, size_t offset, uint32_t missing)
{
    return offset + 4 <= r->length ? get32(r->data + offset) : missing;
}

/* Copy string number `n` (1-based) into out[size]: printable ASCII only,
 * leading and trailing spaces dropped, always terminated; "" for 0 or a
 * number beyond the string set. */
static void copy_string(const struct record *r, uint8_t n, char *out, size_t size)
{
    out[0] = '\0';
    if (n == 0 || size == 0)
        return;
    const uint8_t *p = r->strings, *end = r->strings + r->strings_length;
    for (uint8_t i = 1; i < n; i++) {
        while (p < end && *p != 0)
            p++;
        if (p >= end)
            return;
        p++;                            /* past this string's NUL */
        if (p >= end || *p == 0)
            return;                     /* the set ended: no string n */
    }
    while (p < end && *p == ' ')
        p++;
    size_t length = 0;
    while (p < end && *p != 0 && length + 1 < size) {
        uint8_t c = *p++;
        out[length++] = c >= 0x20 && c < 0x7F ? (char)c : '?';
    }
    while (length > 0 && out[length - 1] == ' ')
        length--;
    out[length] = '\0';
}

#define STRING(r, offset, field) copy_string((r), field8((r), (offset), 0), (field), sizeof (field))

static void parse_bios(const struct record *r, struct hwinfo_smbios *out)
{
    STRING(r, 0x04, out->bios_vendor);
    STRING(r, 0x05, out->bios_version);
    STRING(r, 0x08, out->bios_date);
    uint8_t rom = field8(r, 0x09, 0);
    if (rom == 0xFF) {
        /* SMBIOS 3.1: bits 13:0 the size, 15:14 the unit (MB, GB). */
        uint16_t ext = field16(r, 0x18, 0);
        uint64_t units = ext & 0x3FFF;
        /* In 64 bits: 16383 GB is more KiB than 32 bits hold (G6: the
         * product wrapped). Beyond 4 TiB of BIOS ROM the field saturates. */
        uint64_t kb = (ext >> 14) == 0 ? units * 1024 : (ext >> 14) == 1 ? units * 1024 * 1024 : 0;
        out->bios_rom_kb = kb > UINT32_MAX ? UINT32_MAX : (uint32_t)kb;
    } else if (r->length > 0x09) {
        out->bios_rom_kb = 64u * ((uint32_t)rom + 1);
    }
    out->bios_major = field8(r, 0x14, 0xFF);
    out->bios_minor = field8(r, 0x15, 0xFF);
    out->ec_major = field8(r, 0x16, 0xFF);
    out->ec_minor = field8(r, 0x17, 0xFF);
}

static void parse_system(const struct record *r, struct hwinfo_smbios *out)
{
    STRING(r, 0x04, out->system_manufacturer);
    STRING(r, 0x05, out->system_product);
    STRING(r, 0x06, out->system_version);
    STRING(r, 0x07, out->system_serial);
    if (r->length >= 0x18)
        memcpy(out->system_uuid, r->data + 0x08, 16);
    STRING(r, 0x19, out->system_sku);
    STRING(r, 0x1A, out->system_family);
}

static void parse_board(const struct record *r, struct hwinfo_smbios *out)
{
    STRING(r, 0x04, out->board_manufacturer);
    STRING(r, 0x05, out->board_product);
    STRING(r, 0x06, out->board_version);
    STRING(r, 0x07, out->board_serial);
}

static void parse_chassis(const struct record *r, struct hwinfo_smbios *out)
{
    STRING(r, 0x04, out->chassis_manufacturer);
    out->chassis_type = field8(r, 0x05, 0) & 0x7F;      /* bit 7: a lock */
    STRING(r, 0x07, out->chassis_serial);
}

static void parse_processor(const struct record *r, struct hwinfo_smbios *out)
{
    STRING(r, 0x04, out->cpu_socket);
    STRING(r, 0x07, out->cpu_manufacturer);
    STRING(r, 0x10, out->cpu_version);
    out->cpu_voltage_raw = field8(r, 0x11, 0);
    out->cpu_external_mhz = field16(r, 0x12, 0);
    out->cpu_max_mhz = field16(r, 0x14, 0);
    out->cpu_current_mhz = field16(r, 0x16, 0);
    out->cpu_cores = field8(r, 0x23, 0);
    out->cpu_enabled_cores = field8(r, 0x24, 0);
    out->cpu_threads = field8(r, 0x25, 0);
}

static void parse_memory(const struct record *r, struct hwinfo_smbios *out)
{
    out->memory_slots++;
    if (out->memory_count >= HWINFO_MEMORY_MAX)
        return;
    struct hwinfo_memory_device *m = &out->memory[out->memory_count++];
    m->total_width = field16(r, 0x08, 0xFFFF);
    m->data_width = field16(r, 0x0A, 0xFFFF);
    uint16_t size = field16(r, 0x0C, 0);
    if (size == 0x7FFF)
        m->size_mb = field32(r, 0x1C, 0) & 0x7FFFFFFF;  /* extended size, MB */
    else if (size == 0xFFFF)
        m->size_mb = 0;                                 /* unknown */
    else if (size & 0x8000)
        m->size_mb = (size & 0x7FFF) / 1024;            /* in KB */
    else
        m->size_mb = size;
    m->form_factor = field8(r, 0x0E, 0);
    STRING(r, 0x10, m->locator);
    STRING(r, 0x11, m->bank);
    m->memory_type = field8(r, 0x12, 0);
    m->speed_mts = field16(r, 0x15, 0);
    STRING(r, 0x17, m->manufacturer);
    STRING(r, 0x18, m->serial);
    STRING(r, 0x1A, m->part_number);
    m->configured_mts = field16(r, 0x20, 0);
    m->min_mv = field16(r, 0x22, 0);
    m->max_mv = field16(r, 0x24, 0);
    m->configured_mv = field16(r, 0x26, 0);
}

static void parse_battery(const struct record *r, struct hwinfo_smbios *out)
{
    if (out->flags & HWINFO_SMBIOS_BATTERY)
        return;                         /* the first battery only */
    out->flags |= HWINFO_SMBIOS_BATTERY;
    STRING(r, 0x05, out->battery_manufacturer);
    STRING(r, 0x08, out->battery_name);
    static const char *const chemistry[] = {
        "", "Other", "Unknown", "Lead acid", "Nickel cadmium", "Nickel metal hydride",
        "Lithium-ion", "Zinc air", "Lithium polymer",
    };
    uint8_t c = field8(r, 0x09, 0);
    if (c == 0x02 || c == 0) {
        /* "Unknown": the Smart Battery's own word, if it gave one. */
        STRING(r, 0x14, out->battery_chemistry);
    } else if (c < sizeof chemistry / sizeof chemistry[0]) {
        size_t i = 0;
        for (; chemistry[c][i] != '\0' && i + 1 < sizeof out->battery_chemistry; i++)
            out->battery_chemistry[i] = chemistry[c][i];
        out->battery_chemistry[i] = '\0';
    }
    uint32_t multiplier = field8(r, 0x15, 1);
    if (multiplier == 0)
        multiplier = 1;
    out->battery_design_mwh = (uint32_t)field16(r, 0x0A, 0) * multiplier;
    out->battery_design_mv = field16(r, 0x0C, 0);
}

/* The identity part of `out` (everything after the header). */
static void clear_identity(struct hwinfo_smbios *out)
{
    memset((uint8_t *)out + sizeof out->h, 0, sizeof *out - sizeof out->h);
}

void smbios_parse_table(const uint8_t *table, size_t length, uint16_t max_structures,
                        struct hwinfo_smbios *out)
{
    clear_identity(out);
    out->table_length = length > UINT32_MAX ? UINT32_MAX : (uint32_t)length;
    bool processor_seen = false;
    size_t at = 0;
    uint32_t count = 0;
    while (at + 4 <= length && (max_structures == 0 || count < max_structures)) {
        struct record r;
        r.data = table + at;
        r.length = table[at + 1];
        if (r.length < 4 || r.length > length - at) {
            out->flags |= HWINFO_SMBIOS_DAMAGED;
            break;
        }
        /* The string set: up to the first "\0\0" after the formatted part. */
        size_t s = at + r.length, end = s;
        while (end + 1 < length && !(table[end] == 0 && table[end + 1] == 0))
            end++;
        if (end + 1 >= length) {
            out->flags |= HWINFO_SMBIOS_DAMAGED;
            break;
        }
        r.strings = table + s;
        r.strings_length = end - s;
        count++;
        uint8_t type = table[at];
        switch (type) {
        case 0:  parse_bios(&r, out); break;
        case 1:  parse_system(&r, out); break;
        case 2:  if (out->board_product[0] == '\0') parse_board(&r, out); break;
        case 3:  if (out->chassis_type == 0) parse_chassis(&r, out); break;
        case 4:
            if (!processor_seen)
                parse_processor(&r, out);
            processor_seen = true;
            break;
        case 17: parse_memory(&r, out); break;
        case 22: parse_battery(&r, out); break;
        default: break;
        }
        at = end + 2;
        if (type == 127)
            break;                      /* end of table */
    }
    out->structures = count > UINT16_MAX ? UINT16_MAX : (uint16_t)count;
    if (count > 0)
        out->flags |= HWINFO_SMBIOS_PRESENT;
}

void smbios_mask(struct hwinfo_smbios *out)
{
    memset(out->system_serial, 0, sizeof out->system_serial);
    memset(out->system_uuid, 0, sizeof out->system_uuid);
    memset(out->board_serial, 0, sizeof out->board_serial);
    memset(out->chassis_serial, 0, sizeof out->chassis_serial);
    for (size_t i = 0; i < HWINFO_MEMORY_MAX; i++)
        memset(out->memory[i].serial, 0, sizeof out->memory[i].serial);
    out->h.flags |= HWINFO_FLAG_MASKED;
}

/*
 * fuzz_smbios.c - fuzz the SMBIOS entry point checks and the structure
 * table parser (drivers/sensors/smbios.c).
 *
 * The SMBIOS table is written by the machine's firmware - code nobody
 * reviews, sometimes buggy, sometimes damaged - and the System Monitor
 * reads it on every machine Kovalen boots. Input format:
 *
 *   u8 mode, u16 max_structures, then the bytes
 *     mode even: the bytes are an entry point ("_SM_" / "_SM3_")
 *     mode odd:  the bytes are a structure table
 *
 * The bytes sit in a buffer of exactly their size, so reading one byte
 * past them is caught. Every string must stay terminated inside its
 * field, every count inside its array.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "drivers/sensors/sensors.h"
#include "lib/panic.h"

static void terminated(const char *field, size_t size)
{
    if (memchr(field, 0, size) == NULL)
        abort();
    for (size_t i = 0; field[i] != '\0'; i++)
        if ((unsigned char)field[i] < 0x20 || (unsigned char)field[i] >= 0x7F)
            abort();                    /* unprintable got through */
}
#define TERMINATED(f) terminated((f), sizeof (f))

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (size < 3)
        return 0;
    uint8_t mode = data[0];
    uint16_t max_structures = (uint16_t)(data[1] | data[2] << 8);
    size -= 3;
    uint8_t *bytes = malloc(size ? size : 1);
    if (bytes == NULL)
        return 0;
    memcpy(bytes, data + 3, size);
    if (mode % 2 == 0) {
        struct smbios_entry entry;
        if (smbios_parse_entry(bytes, size, &entry) &&
            (entry.table_length == 0 || entry.table_address == 0))
            abort();                    /* "sound" but unusable */
    } else {
        static struct hwinfo_smbios s;
        memset(&s.h, 0x5A, sizeof s.h);
        smbios_parse_table(bytes, size, max_structures, &s);
        if (s.h.size != 0x5A5A5A5Au)
            abort();                    /* the header is the caller's */
        if (s.memory_count > HWINFO_MEMORY_MAX || s.memory_slots < s.memory_count)
            abort();
        if (max_structures != 0 && s.structures > max_structures)
            abort();
        TERMINATED(s.problem);
        TERMINATED(s.bios_vendor); TERMINATED(s.bios_version); TERMINATED(s.bios_date);
        TERMINATED(s.system_manufacturer); TERMINATED(s.system_product);
        TERMINATED(s.system_version); TERMINATED(s.system_serial);
        TERMINATED(s.system_sku); TERMINATED(s.system_family);
        TERMINATED(s.board_manufacturer); TERMINATED(s.board_product);
        TERMINATED(s.board_version); TERMINATED(s.board_serial);
        TERMINATED(s.chassis_manufacturer); TERMINATED(s.chassis_serial);
        TERMINATED(s.cpu_socket); TERMINATED(s.cpu_manufacturer); TERMINATED(s.cpu_version);
        TERMINATED(s.battery_name); TERMINATED(s.battery_manufacturer);
        TERMINATED(s.battery_chemistry);
        for (uint32_t i = 0; i < s.memory_count; i++) {
            TERMINATED(s.memory[i].locator); TERMINATED(s.memory[i].bank);
            TERMINATED(s.memory[i].manufacturer); TERMINATED(s.memory[i].part_number);
            TERMINATED(s.memory[i].serial);
        }
        smbios_mask(&s);
        if (s.system_serial[0] != '\0' || s.board_serial[0] != '\0' ||
            s.chassis_serial[0] != '\0' || s.system_uuid[0] != 0 ||
            !(s.h.flags & HWINFO_FLAG_MASKED))
            abort();
        for (uint32_t i = 0; i < HWINFO_MEMORY_MAX; i++)
            if (s.memory[i].serial[0] != '\0')
                abort();
    }
    free(bytes);
    return 0;
}

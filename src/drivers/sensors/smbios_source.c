/*
 * smbios_source.c - finding the machine's SMBIOS table and handing it to
 * the parser (smbios.c). See sensors.h.
 *
 * The bootloader tells us where the entry points are (boot_info.c asks
 * Limine). The 64-bit one ("_SM3_", SMBIOS 3) is preferred; the 32-bit
 * one ("_SM_") is the fallback. Each is mapped read-only and checked
 * (anchor, length, checksum) before its table address is believed.
 *
 * WHERE THE TABLE MAY BE
 * The table is firmware memory: the memory map calls it reserved, ACPI
 * or not RAM at all (the old BIOS area below 1 MiB). If the entry point
 * claims it lies in RAM that the kernel hands out - free memory, the
 * bootloader's (given back after the boot), the kernel's own image - the
 * claim is wrong or the memory has been reused since, and reading it
 * would show whatever a program keeps there. Such a table is refused
 * with a reason, not read.
 *
 * The table never changes while the machine runs, so it is parsed once
 * and the answer kept; every later call copies the kept answer.
 */
#include "drivers/sensors/sensors.h"
#include "boot/boot_info.h"
#include "mm/vmm.h"
#include "sync/mutex.h"
#include "lib/string.h"
#include "lib/kprintf.h"

#define TABLE_MAX (512u * 1024u)        /* larger is not a real table      */

static struct mutex lock = MUTEX_INIT(lock, "smbios");
/* Parsed once and kept (static, not the heap: a cache that appeared in
 * the middle of a leak check's measurement would look like a leak). */
static struct hwinfo_smbios kept;
static bool kept_ready;

/* Does [base, base + length) lie only in memory the kernel never hands
 * out? */
bool smbios_firmware_memory(uint64_t base, uint64_t length)
{
    /* A range that wraps is no range (G6: base + length could overflow
     * and look like it overlaps nothing). */
    if (length == 0 || base + length < base)
        return false;
    const struct boot_info *info = boot_info();
    for (size_t i = 0; i < info->memory_count; i++) {
        const struct boot_memory_region *r = &info->memory[i];
        uint64_t r_end = r->length > UINT64_MAX - r->base ? UINT64_MAX : r->base + r->length;
        if (base >= r_end || base + length <= r->base)
            continue;                   /* no overlap */
        switch (r->type) {
        case BOOT_MEMORY_RESERVED:
        case BOOT_MEMORY_ACPI_RECLAIMABLE:
        case BOOT_MEMORY_ACPI_NVS:
            break;
        default:
            return false;               /* RAM we use, the kernel, the screen */
        }
    }
    return true;
}

/* Read and check one entry point; true and *entry if it is sound. */
static bool read_entry(uint64_t physical, struct smbios_entry *entry)
{
    if (physical == 0 || !smbios_firmware_memory(physical, 32))
        return false;
    const void *e = vmm_map_physical(physical, 32, 0);
    if (e == NULL)
        return false;
    bool ok = smbios_parse_entry(e, 32, entry);
    vmm_unmap_physical((void *)e, 32);
    return ok;
}

static void parse_machine(struct hwinfo_smbios *out)
{
    const struct boot_info *info = boot_info();
    struct smbios_entry entry;
    bool found = read_entry(info->smbios_entry64_physical, &entry) ||
                 read_entry(info->smbios_entry32_physical, &entry);
    if (!found) {
        memset((uint8_t *)out + sizeof out->h, 0, sizeof *out - sizeof out->h);
        strlcpy(out->problem,
                info->smbios_entry64_physical == 0 && info->smbios_entry32_physical == 0
                    ? "the firmware has no SMBIOS table"
                    : "the SMBIOS entry point is damaged",
                sizeof out->problem);
        return;
    }
    uint32_t length = entry.table_length;
    if (length > TABLE_MAX)
        length = TABLE_MAX;             /* SMBIOS 3 gives only a maximum */
    if (!smbios_firmware_memory(entry.table_address, length)) {
        memset((uint8_t *)out + sizeof out->h, 0, sizeof *out - sizeof out->h);
        strlcpy(out->problem, "the SMBIOS table would lie in memory the kernel uses; not read",
                sizeof out->problem);
        return;
    }
    const uint8_t *table = vmm_map_physical(entry.table_address, length, 0);
    if (table == NULL) {
        memset((uint8_t *)out + sizeof out->h, 0, sizeof *out - sizeof out->h);
        strlcpy(out->problem, "the SMBIOS table could not be mapped", sizeof out->problem);
        return;
    }
    smbios_parse_table(table, length, entry.structures, out);
    vmm_unmap_physical((void *)table, length);
    out->major = entry.major;
    out->minor = entry.minor;
    if (entry.is_64bit)
        out->flags |= HWINFO_SMBIOS_64BIT;
    if (!(out->flags & HWINFO_SMBIOS_PRESENT))
        strlcpy(out->problem, "the SMBIOS table is empty", sizeof out->problem);
}

void smbios_read(struct hwinfo_smbios *out)
{
    mutex_lock(&lock);
    if (!kept_ready) {
        parse_machine(&kept);
        kept_ready = true;
    }
    memcpy((uint8_t *)out + sizeof out->h, (const uint8_t *)&kept + sizeof kept.h,
           sizeof *out - sizeof out->h);
    mutex_unlock(&lock);
}

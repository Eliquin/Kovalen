/*
 * fuzz_nvme.c - fuzz what an NVMe SSD says about itself
 * (drivers/nvme_identify.c): Identify Controller, Identify Namespace,
 * the SMART / Health log page, and the APST table built from the
 * controller's power states.
 *
 * The SSD writes these pages; a broken one, or a device built to attack
 * (PLAN threat 2), may put anything in them. Input format: u8 selector,
 * u32 max_latency_us (little-endian), then the page (up to 4096 bytes;
 * the rest of the page is 0xA5: what a bounce buffer holds is whatever
 * the last command left there).
 *   selector % 3 == 0: Identify Controller, then the APST table
 *   selector % 3 == 1: Identify Namespace
 *   selector % 3 == 2: the SMART page (its first 512 bytes)
 *
 * Checked: every string stays printable and terminated inside its field;
 * the transfer size is a whole number of pages from 4 KiB to the driver's
 * 128 KiB; at most 32 power states; an accepted namespace has blocks the
 * driver can count in bytes without overflow and 512-4096-byte blocks;
 * every APST entry targets a deeper non-operational state within the
 * latency limit, with an idle time that fits its 24 bits.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "drivers/nvme.h"
#include "abi/hwinfo.h"

static void printable(const char *field, size_t size)
{
    if (memchr(field, 0, size) == NULL)
        abort();
    for (size_t i = 0; field[i] != '\0'; i++)
        if ((unsigned char)field[i] < 0x20 || (unsigned char)field[i] >= 0x7F)
            abort();
}
#define PRINTABLE(f) printable((f), sizeof (f))

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (size < 5)
        return 0;
    uint8_t selector = data[0];
    uint32_t max_latency;
    memcpy(&max_latency, data + 1, 4);
    data += 5;
    size -= 5;
    /* The page as the driver has it: exactly 4096 bytes (a heap block of
     * that size, so ASan sees a read past it). */
    uint8_t *page = malloc(4096);
    if (page == NULL)
        return 0;
    memset(page, 0xA5, 4096);
    memcpy(page, data, size < 4096 ? size : 4096);

    switch (selector % 3) {
    case 0: {
        struct nvme_controller_id c;
        nvme_parse_identify_controller(page, &c);
        PRINTABLE(c.serial);
        PRINTABLE(c.model);
        PRINTABLE(c.firmware);
        if (c.max_transfer < 4096 || c.max_transfer > NVME_MAX_TRANSFER ||
            c.max_transfer % 4096 != 0)
            abort();
        if (c.power_states < 1 || c.power_states > NVME_POWER_STATES_MAX)
            abort();
        uint64_t table[NVME_APST_ENTRIES];
        uint32_t used = nvme_apst_table(&c, max_latency, table);
        uint32_t counted = 0;
        for (uint32_t i = 0; i < NVME_APST_ENTRIES; i++) {
            if (table[i] == 0)
                continue;
            counted++;
            uint32_t target = (uint32_t)(table[i] >> 3) & 0x1F;
            uint64_t idle = table[i] >> 8;
            if ((table[i] & 7) != 0 || idle > 0xFFFFFF || idle < 100)
                abort();
            if (!c.apst || target <= i || target >= c.power_states ||
                !c.states[target].non_operational)
                abort();
            uint64_t latency = (uint64_t)c.states[target].entry_latency_us +
                               c.states[target].exit_latency_us;
            if (latency > max_latency)
                abort();
        }
        if (counted != used)
            abort();
        break;
    }
    case 1: {
        struct nvme_namespace_id ns;
        int err = nvme_parse_identify_namespace(page, &ns);
        if (err == 0) {
            if (ns.block_shift < 9 || ns.block_shift > 12 || ns.metadata_bytes != 0 ||
                ns.blocks == 0)
                abort();
            /* sectors, then bytes: what the driver computes. */
            uint64_t sectors = ns.blocks << (ns.block_shift - 9);
            if (sectors >> (ns.block_shift - 9) != ns.blocks ||
                (sectors * 512) / 512 != sectors)
                abort();
        } else if (err >= 0 || ns.why == NULL) {
            abort();
        }
        break;
    }
    default: {
        struct hwinfo_nvme h;
        memset(&h, 0, sizeof h);
        nvme_parse_smart(page, &h);
        break;
    }
    }
    free(page);
    return 0;
}

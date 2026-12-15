/*
 * nvme_identify.c - what an NVMe SSD says about itself, read: Identify
 * Controller, Identify Namespace, the SMART / Health log page, and the
 * power state table the driver builds from them (nvme.c, POWER).
 *
 * Every byte here comes from the SSD - firmware nobody reviews, on a
 * device that may be broken or built to attack (PLAN.md section 5): each
 * field is bounded to what the driver can use before it is used. These
 * are pure functions over a buffer, so the kernel tests can feed them any
 * page and the host fuzzer (tools/fuzz/storage/fuzz_nvme.c) every page,
 * compiled exactly as the kernel compiles them.
 */
#include <stdint.h>
#include <stdbool.h>
#include "drivers/nvme.h"
#include "abi/hwinfo.h"
#include "lib/string.h"
#include "lib/errno.h"

/* Identify strings: ASCII padded with spaces; anything not printable
 * becomes '?'. */
static void copy_trimmed(char *out, size_t size, const uint8_t *in, size_t length)
{
    size_t end = length;
    while (end > 0 && (in[end - 1] == ' ' || in[end - 1] == 0))
        end--;
    size_t i = 0;
    for (; i < end && i + 1 < size; i++)
        out[i] = in[i] >= 0x20 && in[i] < 0x7F ? (char)in[i] : '?';
    out[i] = '\0';
}

static uint16_t le16(const uint8_t *p)
{
    return (uint16_t)(p[0] | p[1] << 8);
}

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

void nvme_parse_identify_controller(const uint8_t page[4096], struct nvme_controller_id *out)
{
    memset(out, 0, sizeof *out);
    out->vendor = le16(page + 0);
    out->subsystem_vendor = le16(page + 2);
    copy_trimmed(out->serial, sizeof out->serial, page + 4, 20);
    copy_trimmed(out->model, sizeof out->model, page + 24, 40);
    copy_trimmed(out->firmware, sizeof out->firmware, page + 64, 8);
    /* MDTS: the largest transfer, 2^mdts minimum pages (4 KiB: CAP.MPSMIN
     * is checked to be 0); 0 = no limit. Capped by our bounce buffer. */
    uint8_t mdts = page[77];
    out->max_transfer = NVME_MAX_TRANSFER;
    if (mdts != 0 && mdts < 20 && (4096u << mdts) < out->max_transfer)
        out->max_transfer = 4096u << mdts;
    out->warning_temp_k = le16(page + 266);
    out->critical_temp_k = le16(page + 268);
    out->apst = (page[265] & 1) != 0;
    /* NPSS is "0's based": npss + 1 states, at most 32 by the format. */
    out->power_states = (uint32_t)page[263] + 1;
    if (out->power_states > NVME_POWER_STATES_MAX)
        out->power_states = NVME_POWER_STATES_MAX;
    for (uint32_t i = 0; i < out->power_states; i++) {
        const uint8_t *d = page + 2048 + 32 * i;
        struct nvme_power_state *ps = &out->states[i];
        ps->max_power = le16(d + 0);
        ps->max_power_scale = (d[3] & 1) != 0;       /* MXPS: 0.0001 W, else 0.01 W */
        ps->non_operational = (d[3] & 2) != 0;       /* NOPS */
        ps->entry_latency_us = le32(d + 4);
        ps->exit_latency_us = le32(d + 8);
    }
}

int nvme_parse_identify_namespace(const uint8_t page[4096], struct nvme_namespace_id *out)
{
    memset(out, 0, sizeof *out);
    uint64_t blocks;
    memcpy(&blocks, page, 8);
    /* FLBAS bits 0-3: which LBA format is in use, one of NLBAF + 1. (The
     * 2.0 extension, bits 5-6 for formats 16-63, is not used.) */
    uint32_t format = page[26] & 0xF, formats = (uint32_t)page[25] + 1;
    if (format >= formats) {
        out->why = "its block format is not one it lists";
        return -ENODEV;
    }
    uint32_t lbaf = le32(page + 128 + 4 * format);
    out->metadata_bytes = lbaf & 0xFFFF;
    out->block_shift = (lbaf >> 16) & 0xFF;
    /* Metadata with each block (LBAF.MS): separate metadata would be
     * written by the device to an address we never gave it (MPTR 0), and
     * an extended block wouldn't match our transfers. Not used (audit 2). */
    if (out->metadata_bytes != 0) {
        out->why = "it keeps metadata with each block";
        return -ENODEV;
    }
    if (out->block_shift < 9 || out->block_shift > 12) {
        out->why = "its block size is not 512-4096 bytes";
        return -ENODEV;
    }
    /* blocks: from the device. Bounded so that sectors and bytes (blocks
     * << 3, then << 9) can't overflow. */
    if (blocks == 0 || blocks > (UINT64_MAX >> 12)) {
        out->why = "its size is 0 or impossibly large";
        return -ENODEV;
    }
    out->blocks = blocks;
    return 0;
}

/*
 * The table of autonomous power state transitions (APST, NVMe 1.4,
 * 5.21.1.12): entry i says what the controller does after a while idle in
 * state i - go to state ITPS (bits 3-7) after ITPT milliseconds (bits
 * 8-31). Kovalen's rule, from the controller's own descriptors: from each
 * state, go to the DEEPEST non-operational state below it whose entry and
 * exit latency together are at most `max_latency_us` (a deeper one would
 * stall the first read after idle too long), after 50 times that latency
 * idle (at least 100 ms, at most what 24 bits hold): a state that costs
 * 5 ms to leave is worth entering only after a pause well longer than
 * that. States with no such target get entry 0 (stay). Returns how many
 * entries have a target: 0 means APST is not worth enabling (or the
 * controller does not have it).
 */
uint32_t nvme_apst_table(const struct nvme_controller_id *c, uint32_t max_latency_us,
                         uint64_t table[NVME_APST_ENTRIES])
{
    memset(table, 0, NVME_APST_ENTRIES * sizeof table[0]);
    if (!c->apst || c->power_states < 2)
        return 0;
    uint32_t states = c->power_states <= NVME_APST_ENTRIES ? c->power_states
                                                           : NVME_APST_ENTRIES;
    uint32_t used = 0;
    for (uint32_t i = 0; i + 1 < states; i++) {
        for (uint32_t j = states - 1; j > i; j--) {
            const struct nvme_power_state *ps = &c->states[j];
            uint64_t latency = (uint64_t)ps->entry_latency_us + ps->exit_latency_us;
            if (!ps->non_operational || latency > max_latency_us)
                continue;
            uint64_t idle_ms = latency * 50 / 1000;
            if (idle_ms < 100)
                idle_ms = 100;
            if (idle_ms > 0xFFFFFF)
                idle_ms = 0xFFFFFF;
            table[i] = (uint64_t)j << 3 | idle_ms << 8;
            used++;
            break;
        }
    }
    return used;
}

static uint64_t le64_saturated(const uint8_t *p)
{
    /* A 128-bit little-endian counter: the low half, or "very many" if
     * the high half is in use (no laptop disk gets there). */
    uint64_t low, high;
    memcpy(&low, p, 8);
    memcpy(&high, p + 8, 8);
    return high != 0 ? UINT64_MAX : low;
}

void nvme_parse_smart(const uint8_t page[512], struct hwinfo_nvme *out)
{
    out->critical_warning = page[0];
    memcpy(&out->composite_temp_k, page + 1, 2);
    out->available_spare = page[3];
    out->spare_threshold = page[4];
    out->percentage_used = page[5];
    out->data_units_read = le64_saturated(page + 32);
    out->data_units_written = le64_saturated(page + 48);
    out->host_reads = le64_saturated(page + 64);
    out->host_writes = le64_saturated(page + 80);
    out->busy_minutes = le64_saturated(page + 96);
    out->power_cycles = le64_saturated(page + 112);
    out->power_on_hours = le64_saturated(page + 128);
    out->unsafe_shutdowns = le64_saturated(page + 144);
    out->media_errors = le64_saturated(page + 160);
    out->error_log_entries = le64_saturated(page + 176);
    memcpy(&out->warning_temp_minutes, page + 192, 4);
    memcpy(&out->critical_temp_minutes, page + 196, 4);
    for (int i = 0; i < 8; i++)
        memcpy(&out->temp_sensor_k[i], page + 200 + 2 * i, 2);
}


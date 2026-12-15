/*
 * ahci_identify.c - what a SATA disk says about itself in its IDENTIFY
 * DEVICE answer (ATA8-ACS, 7.16), read for ahci.c.
 *
 * The 512 bytes are the disk's to choose - a broken disk, or a device
 * built to attack (PLAN.md section 5), may put anything there. They are
 * read by a pure function, so the host fuzzer (tools/fuzz/storage/
 * fuzz_ahci.c) runs it, compiled exactly as the kernel compiles it, on
 * any input: strings become printable ASCII of a known length, the size
 * is bounded to what a command can address.
 */
#include <stdint.h>
#include <stdbool.h>
#include "drivers/ahci.h"
#include "lib/string.h"
#include "lib/errno.h"

/*
 * IDENTIFY strings are stored with the two bytes of each word swapped,
 * padded with spaces. The disk chooses every byte: anything that is not
 * printable ASCII (a control character would reach the log, the shell and
 * the Disks app) becomes '?', like nvme.c's copy_trimmed. Leading and
 * trailing spaces go.
 */
static void identify_string(const uint16_t *words, int first, int count, char *out,
                            size_t size)
{
    size_t n = 0;
    for (int i = 0; i < count && n + 2 < size; i++) {
        out[n++] = (char)(words[first + i] >> 8);
        out[n++] = (char)(words[first + i] & 0xFF);
    }
    for (size_t i = 0; i < n; i++)
        if ((unsigned char)out[i] < 0x20 || (unsigned char)out[i] >= 0x7F)
            out[i] = out[i] == '\0' ? ' ' : '?';
    while (n > 0 && out[n - 1] == ' ')
        n--;
    out[n] = '\0';
    size_t start = 0;
    while (out[start] == ' ')
        start++;
    memmove(out, out + start, n - start + 1);
}

int ahci_parse_identify(const uint16_t words[256], struct ahci_identity *out)
{
    memset(out, 0, sizeof *out);
    identify_string(words, 27, 20, out->model, sizeof out->model);
    identify_string(words, 10, 10, out->serial, sizeof out->serial);
    bool lba48 = words[83] & (1u << 10);
    /* Word 106: valid when bits 15-14 are 01; bit 12 = logical sectors
     * larger than 512 bytes. */
    bool big_sectors = (words[106] & 0xC000) == 0x4000 && (words[106] & (1u << 12));
    uint64_t sectors = (uint64_t)words[100] | (uint64_t)words[101] << 16 |
                       (uint64_t)words[102] << 32 | (uint64_t)words[103] << 48;
    if (!lba48) {
        out->why = "no 48-bit addressing";
        return -ENODEV;
    }
    if (big_sectors) {
        out->why = "sector size isn't 512 bytes";
        return -ENODEV;
    }
    if (sectors == 0) {
        out->why = "size 0";
        return -ENODEV;
    }
    /* A command carries 48 bits of address: a larger size would wrap
     * (audit 2), and every size computed from it (bytes: << 9) must fit. */
    if (sectors > (1ull << 48))
        sectors = 1ull << 48;
    out->sectors = sectors;
    return 0;
}


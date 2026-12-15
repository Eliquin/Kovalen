/*
 * fuzz_ahci.c - fuzz what a SATA disk says about itself in its IDENTIFY
 * DEVICE answer (drivers/ahci_identify.c, ahci_parse_identify).
 *
 * The 512 bytes are the disk's (PLAN threat 2: a device that lies). The
 * input is those bytes (shorter: the rest is 0xA5, as an answer that did
 * not fill the bounce buffer leaves it). Checked: the model and serial
 * stay printable and terminated in their fields, without leading or
 * trailing spaces; an accepted disk has between 1 and 2^48 sectors (what
 * a 48-bit command can address, and what keeps every byte count below
 * 2^57); a refused one says why.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "drivers/ahci.h"

static void printable(const char *field, size_t size)
{
    const char *end = memchr(field, 0, size);
    if (end == NULL)
        abort();
    size_t n = (size_t)(end - field);
    for (size_t i = 0; i < n; i++)
        if ((unsigned char)field[i] < 0x20 || (unsigned char)field[i] >= 0x7F)
            abort();
    if (n > 0 && (field[0] == ' ' || field[n - 1] == ' '))
        abort();
}
#define PRINTABLE(f) printable((f), sizeof (f))

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    uint16_t *words = malloc(512);
    if (words == NULL)
        return 0;
    memset(words, 0xA5, 512);
    memcpy(words, data, size < 512 ? size : 512);
    struct ahci_identity id;
    int err = ahci_parse_identify(words, &id);
    PRINTABLE(id.model);
    PRINTABLE(id.serial);
    if (err == 0) {
        if (id.sectors == 0 || id.sectors > (1ull << 48))
            abort();
    } else if (err >= 0 || id.why == NULL) {
        abort();
    }
    free(words);
    return 0;
}

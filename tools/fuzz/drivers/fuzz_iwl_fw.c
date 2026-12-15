/*
 * fuzz_iwl_fw.c - fuzz the Intel Wi-Fi firmware file parser
 * (drivers/net/iwl/iwl_fw.c).
 *
 * The firmware file comes from the boot medium; a damaged or hostile one
 * must be refused with a reason, never read past its end. The input is
 * the file. The seeds are the real linux-firmware files when firmware/
 * has them (make_seeds.py), and small made-up ones always.
 *
 * Checked: whatever iwl_fw_parse accepts points only into the input -
 * every section's bytes and the command version list are read here to
 * the last byte (AddressSanitizer: the input is a buffer of exactly its
 * size) - and the counts stay within their arrays.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "drivers/net/iwl/iwl_fw.h"

static volatile uint8_t sink;

static void touch(const uint8_t *base, size_t size, const struct iwl_fw_section *s, unsigned n)
{
    if (n > IWL_FW_MAX_SECTIONS)
        abort();
    for (unsigned i = 0; i < n; i++) {
        if (s[i].data < base || s[i].data + s[i].size > base + size)
            abort();                        /* a section outside the file */
        uint8_t x = 0;
        for (uint32_t b = 0; b < s[i].size; b += 64)
            x ^= s[i].data[b];
        if (s[i].size > 0)
            x ^= s[i].data[s[i].size - 1];
        sink = x;
    }
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    uint8_t *file = malloc(size ? size : 1);
    if (file == NULL)
        return 0;
    memcpy(file, data, size);
    static struct iwl_fw fw;
    char why[96];
    why[0] = '\0';
    if (iwl_fw_parse(file, size, &fw, why, sizeof why) == 0) {
        touch(file, size, fw.lmac, fw.lmac_count);
        touch(file, size, fw.umac, fw.umac_count);
        touch(file, size, fw.paging, fw.paging_count);
        if (fw.cmd_version_count > 0 &&
            (fw.cmd_versions < file || fw.cmd_versions + 4 * fw.cmd_version_count > file + size))
            abort();
        if (memchr(fw.human, '\0', sizeof fw.human) == NULL)
            abort();                        /* the name is a string */
        for (unsigned bit = 0; bit < 140; bit += 7)
            sink ^= (uint8_t)(iwl_fw_has_capa(&fw, bit) + iwl_fw_has_api(&fw, bit));
        sink ^= (uint8_t)iwl_fw_cmd_version(&fw, 0x1, 0x1e, 9);
        sink ^= (uint8_t)iwl_fw_notif_version(&fw, 0x0, 0xc1, 9);
    } else if (why[0] == '\0' || memchr(why, '\0', sizeof why) == NULL) {
        abort();                            /* a refusal says why */
    }
    free(file);
    return 0;
}

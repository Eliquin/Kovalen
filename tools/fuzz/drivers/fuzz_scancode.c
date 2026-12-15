/*
 * fuzz_scancode.c - fuzz the PS/2 scancode decoder (input/scancode.c),
 * as the keyboard driver runs it (drivers/keyboard.c, keyboard_decode:
 * the decoder, with a prefix dropped when its code comes too late).
 *
 * Every byte a keyboard - or a device pretending to be one - sends goes
 * through it, in interrupt context. Input: pairs of (byte, milliseconds
 * since the byte before). Checked: never more than two changes per byte,
 * every key inside the key table, the Pause key's press always followed
 * by its release, and the decoder's state always one it can be in.
 */
#include <stdlib.h>
#include "input/scancode.h"

/* keyboard.c's rule (A LOST BYTE), here without the rest of the driver. */
#define PREFIX_GAP_MS 10

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    struct scancode_decoder d;
    scancode_decoder_reset(&d);
    uint64_t now = 1000, last = 0;
    for (size_t i = 0; i + 1 < size; i += 2) {
        now += data[i + 1];
        if (d.prefix != 0 && now - last > PREFIX_GAP_MS)
            scancode_decoder_reset(&d);
        last = now;
        struct key_change out[3] = { { 0, false }, { 0, false }, { 0xFFFF, false } };
        int n = scancode_decode(&d, data[i], out);
        if (n < 0 || n > 2 || out[2].key != 0xFFFF)
            abort();
        for (int k = 0; k < n; k++)
            if (out[k].key == KEY_NONE || out[k].key >= 256)
                abort();
        if (n == 2 && !(out[0].key == KEY_PAUSE && out[0].pressed && out[1].key == KEY_PAUSE &&
                        !out[1].pressed))
            abort();
        if (d.prefix != 0 && d.prefix != 0xE0 && d.prefix != 0xE1)
            abort();
        if (d.prefix == 0xE1 && d.e1_count > 1)
            abort();
    }
    return 0;
}

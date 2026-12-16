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
 *
 * And the Pause rule (G8b): after E1 only E1 1D 45 (a Pause press and
 * release) and E1 9D C5 (nothing) mean anything. Any other byte after E1
 * must decode exactly as it would with no E1 before it (a fresh decoder
 * fed that one byte: the same changes, the same state after) - so E1
 * garbage can't make a phantom key, nor swallow a real one - and the
 * two-change Pause comes from nowhere but E1 1D 45.
 */
#include <stdlib.h>
#include <string.h>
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
        struct scancode_decoder before = d;
        int n = scancode_decode(&d, data[i], out);
        uint8_t byte = data[i];

        /* The Pause rule (see the top). */
        bool pause_press = before.prefix == 0xE1 && before.e1_count == 1 &&
                           before.e1_first == 0x1D && byte == 0x45;
        if (n == 2 && !pause_press)
            abort();                    /* a Pause out of nothing */
        if (before.prefix == 0xE1 && byte != 0x00 && byte != 0xFF) {
            bool expected = (before.e1_count == 0 && (byte == 0x1D || byte == 0x9D)) ||
                            pause_press ||
                            (before.e1_count == 1 && before.e1_first == 0x9D && byte == 0xC5);
            if (expected) {
                if (n != (pause_press ? 2 : 0))
                    abort();
            } else {
                /* Garbage after E1: as if the E1 had never come. */
                struct scancode_decoder fresh;
                scancode_decoder_reset(&fresh);
                struct key_change want[2] = { { 0, false }, { 0, false } };
                int m = scancode_decode(&fresh, byte, want);
                if (m != n || memcmp(&fresh, &d, sizeof fresh) != 0)
                    abort();
                for (int k = 0; k < n; k++)
                    if (want[k].key != out[k].key || want[k].pressed != out[k].pressed)
                        abort();
            }
        }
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

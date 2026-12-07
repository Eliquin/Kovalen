/*
 * fuzz_hid.c - fuzz the USB HID report descriptor parser and the report
 * decoder (drivers/usb/hid.c).
 *
 * A keyboard or mouse - or a USB stick pretending to be one, the classic
 * "BadUSB" attack - hands the kernel its report descriptor, a small
 * program of items the kernel interprets; afterwards every report it
 * sends is decoded with the layout found. Input format:
 *
 *   u16 descriptor length, the descriptor, then reports: u8 length, bytes
 *
 * The decoded keys must stay inside the key table, the key state inside
 * its array, and every key that went down must come up again when the
 * device goes away.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "drivers/usb/hid.h"
#include "abi/input.h"
#include "lib/panic.h"

static bool down[65536];

/* The input layer, as hid.c sees it. */
void input_report_key(uint16_t key, bool pressed)
{
    if (key == KEY_NONE)
        return;
    down[key] = pressed;                /* a repeat is another "pressed" */
}

void input_report_motion(int32_t dx, int32_t dy, int32_t wheel, int32_t hwheel,
                         uint32_t buttons)
{
    (void)dx; (void)dy; (void)wheel; (void)hwheel; (void)buttons;
}

/* The kernel's defaults (abi/input.h): 500 ms, then 20 a second. */
void input_repeat_timing(uint32_t *delay_ms, uint32_t *interval_ms)
{
    *delay_ms = INPUT_REPEAT_DELAY_DEFAULT;
    *interval_ms = 1000 / INPUT_REPEAT_RATE_DEFAULT;
}

uint64_t timer_uptime_ms(void)
{
    static uint64_t now;
    return now += 7;                    /* time passes: key repeat runs */
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (size < 2)
        return 0;
    size_t length = (size_t)data[0] | (size_t)data[1] << 8;
    if (length > size - 2)
        length = size - 2;
    /* The descriptor in a buffer of exactly its size: reading one byte
     * past it is caught. */
    uint8_t *descriptor = malloc(length ? length : 1);
    if (descriptor == NULL)
        return 0;
    memcpy(descriptor, data + 2, length);
    struct hid_layout layout;
    bool ok = hid_parse(descriptor, length, &layout);
    free(descriptor);
    if (!ok)
        return 0;
    if (layout.array_count > HID_MAX_ARRAYS || layout.bitmap_count > HID_MAX_BITMAPS)
        panic("layout tables overflowed");

    struct hid_state state;
    memset(&state, 0, sizeof state);
    memset(down, 0, sizeof down);
    size_t p = 2 + length;
    while (p < size) {
        size_t n = data[p++];
        if (n > size - p)
            n = size - p;
        uint8_t *report = malloc(n ? n : 1);
        if (report == NULL)
            break;
        memcpy(report, data + p, n);
        struct hid_report_result r;
        hid_decode_report(&layout, report, n, &r);
        if (r.key_count > HID_MAX_KEYS)
            panic("too many keys in one report");
        hid_decode(&layout, &state, report, n);
        hid_tick(&state);
        free(report);
        p += n;
        if (state.key_count > HID_MAX_KEYS)
            panic("key state overflowed");
    }
    hid_release_all(&state);
    for (size_t k = 0; k < 65536; k++)
        if (down[k])
            panic("key %zu still down after the device went away", k);
    return 0;
}

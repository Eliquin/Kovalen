/*
 * hid.h - Human Interface Device reports: keyboards and mice.
 *
 * A HID device (USB keyboard, mouse, and later the I2C touchpad) sends
 * "reports": a few bytes saying which keys are down, how far the mouse
 * moved. Where each value sits in those bytes is described by the
 * device's "report descriptor", a small program of items ("8 bits of
 * keyboard modifiers, then 6 bytes of key codes..."). hid_parse() runs
 * that program and records where the fields we care about are.
 *
 * Keyboards and mice also know a fixed "boot protocol" format, made for
 * BIOSes that can't parse descriptors: hid_boot_keyboard()/hid_boot_mouse()
 * fill in that layout without a descriptor.
 *
 * hid_decode() turns one report into calls to the input layer (pressed
 * and released keys, mouse movement). It keeps the keys that were down,
 * because a report says what IS down, not what changed.
 */
#ifndef DRIVERS_USB_HID_H
#define DRIVERS_USB_HID_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#define HID_MAX_ARRAYS   4
#define HID_MAX_BITMAPS  4
#define HID_MAX_KEYS     32      /* keys we track as down at once */

/* One field: `count` values of `size` bits each, from `offset` (bits,
 * after the report ID byte). size 0 = the field is absent. */
struct hid_field {
    uint8_t  report_id;
    uint16_t offset;
    uint8_t  size;
    uint16_t count;
    int32_t  logical_min;
    uint16_t usage_min;         /* usage of the first value (arrays: of value logical_min) */
};

struct hid_layout {
    bool uses_ids;              /* reports start with a report ID byte */

    /* Keyboard. */
    bool             keyboard;
    uint8_t          keyboard_id;
    struct hid_field modifiers;                 /* 8 one-bit fields, usages 0xE0-0xE7 */
    struct hid_field arrays[HID_MAX_ARRAYS];    /* "these keys are down" lists */
    size_t           array_count;
    struct hid_field bitmaps[HID_MAX_BITMAPS];  /* one bit per key */
    size_t           bitmap_count;

    /* Mouse (relative movement only). */
    bool             mouse;
    uint8_t          mouse_id;
    struct hid_field buttons;
    struct hid_field x, y, wheel, hwheel;
};

/* State that lives between reports: the keys that are down. */
struct hid_state {
    uint8_t  keys[HID_MAX_KEYS];    /* HID usages (page 7) */
    size_t   key_count;
    /* USB keyboards don't repeat a held key; we do (hid_tick). */
    uint8_t  repeat_usage;          /* 0 = nothing to repeat */
    uint64_t repeat_at;             /* uptime in ms */
};

#define HID_REPEAT_DELAY_MS 500
#define HID_REPEAT_RATE_MS  33      /* ~30 per second */

/* Parse a report descriptor. False if it is malformed or describes
 * neither a keyboard nor a mouse. */
bool hid_parse(const uint8_t *descriptor, size_t length, struct hid_layout *out);

void hid_boot_keyboard(struct hid_layout *out);
void hid_boot_mouse(struct hid_layout *out);

/* What one report means. Filled by hid_decode_report (no side effects);
 * hid_decode() also sends it to the input layer. */
struct hid_report_result {
    bool     has_keys;
    uint8_t  keys[HID_MAX_KEYS];    /* usages down after this report */
    size_t   key_count;
    bool     has_motion;
    int32_t  dx, dy, wheel, hwheel;
    uint32_t buttons;               /* BUTTON_* */
};
void hid_decode_report(const struct hid_layout *layout, const uint8_t *report,
                       size_t length, struct hid_report_result *out);

void hid_decode(const struct hid_layout *layout, struct hid_state *state,
                const uint8_t *report, size_t length);

/* Call every few milliseconds: repeats the last key held down. */
void hid_tick(struct hid_state *state);

/* Release every key still down (the device went away). */
void hid_release_all(struct hid_state *state);

/* The key_code (abi/input.h) for a HID keyboard usage, KEY_NONE if none. */
uint16_t hid_usage_to_key(uint8_t usage);

#endif

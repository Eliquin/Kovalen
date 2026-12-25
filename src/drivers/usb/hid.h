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
 *
 * MEDIA KEYS (K541): a keyboard's play/pause, next, previous, stop, mute
 * and volume keys come in a "consumer control" report (usage page 0x0C),
 * usually on a report ID or an interface of their own: as an array of
 * 16-bit usages (most keyboards) or one bit per key. They become the
 * KEY_MEDIA_* and KEY_VOLUME_* codes (abi/input.h); other consumer
 * usages (a browser's Home, a calculator key) are not keys Kovalen has
 * and are left out. An array's values are usages from a range (Usage
 * Minimum/Maximum) or indexes into the listed usages (Usage, Usage, ...),
 * as the HID spec says. A held Volume Up or Down repeats on the hub's
 * timing, as a PS/2 keyboard's does (the keyboard itself never repeats);
 * the other media keys don't.
 */
#ifndef DRIVERS_USB_HID_H
#define DRIVERS_USB_HID_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#define HID_MAX_ARRAYS   4
#define HID_MAX_BITMAPS  4
#define HID_MAX_KEYS     32      /* keys we track as down at once */
#define HID_MAX_CONSUMER_ARRAYS 2
#define HID_MAX_CONSUMER_BITS   16
#define HID_MAX_MEDIA    8       /* media keys we track as down at once */
#define HID_MAX_CONSUMER_LIST 64 /* listed usages an array's index can name:
                                  * all the parser keeps (MAX_USAGES) */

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

    /* Media keys (K541): consumer control, usage page 0x0C. */
    bool             consumer;
    uint8_t          consumer_id;
    struct hid_field consumer_arrays[HID_MAX_CONSUMER_ARRAYS];  /* usages down */
    size_t           consumer_array_count;
    /* An array whose usages were listed, not a range: value - logical_min
     * indexes this list (0 entries: a range from usage_min). */
    uint16_t         consumer_list[HID_MAX_CONSUMER_ARRAYS][HID_MAX_CONSUMER_LIST];
    uint8_t          consumer_list_count[HID_MAX_CONSUMER_ARRAYS];
    struct hid_field consumer_bits[HID_MAX_CONSUMER_BITS];      /* one bit each:
                                                   usage_min is its usage */
    size_t           consumer_bit_count;
};

/* State that lives between reports: the keys that are down. */
struct hid_state {
    uint8_t  keys[HID_MAX_KEYS];    /* HID usages (page 7) */
    size_t   key_count;
    /* USB keyboards don't repeat a held key; we do (hid_tick), with the
     * delay and rate of SYS_INPUT_CONFIG (input_repeat_timing). */
    uint8_t  repeat_usage;          /* 0 = nothing to repeat */
    uint64_t repeat_at;             /* uptime in ms */
    uint16_t media[HID_MAX_MEDIA];  /* media keys down (key codes, K541) */
    size_t   media_count;
    uint16_t media_repeat;          /* the volume key held, or 0      */
    uint64_t media_repeat_at;       /* uptime in ms */
};

/* Parse a report descriptor. False if it is malformed or describes
 * no keyboard, mouse or media keys. */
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
    bool     has_media;             /* a consumer report: media[] is all that is down */
    uint16_t media[HID_MAX_MEDIA];  /* KEY_MEDIA_* / KEY_VOLUME_* down */
    size_t   media_count;
};
void hid_decode_report(const struct hid_layout *layout, const uint8_t *report,
                       size_t length, struct hid_report_result *out);

void hid_decode(const struct hid_layout *layout, struct hid_state *state,
                const uint8_t *report, size_t length);

/* Call every few milliseconds: repeats the last key held down. */
void hid_tick(struct hid_state *state);

/* Release every key still down (the device went away). */
void hid_release_all(struct hid_state *state);
/* Does a held key need hid_tick soon (a key or a volume key repeating)? */
bool hid_repeating(const struct hid_state *state);

/* The key_code (abi/input.h) for a HID keyboard usage, KEY_NONE if none. */
uint16_t hid_usage_to_key(uint8_t usage);
/* The media key (abi/input.h, K541) for a consumer-page usage, KEY_NONE
 * if Kovalen has none. */
uint16_t hid_consumer_to_key(uint32_t usage);

#endif

/*
 * hid_test.c - tests for the HID report parser (drivers/usb/hid.c), with
 * descriptors shaped like real devices': QEMU's keyboard and mouse, a
 * gaming mouse with report IDs and 12-bit axes, an "N-key rollover"
 * keyboard with one bit per key.
 */
#include "test/ktest.h"
#include "drivers/usb/hid.h"
#include "abi/input.h"
#include "lib/string.h"

/* QEMU's usb-kbd (hw/usb/dev-hid.c): the standard boot-compatible one. */
static const uint8_t keyboard_descriptor[] = {
    0x05, 0x01, 0x09, 0x06, 0xA1, 0x01,             /* Generic Desktop, Keyboard, Application */
    0x75, 0x01, 0x95, 0x08, 0x05, 0x07,             /* 8 x 1 bit, Keyboard page */
    0x19, 0xE0, 0x29, 0xE7, 0x15, 0x00, 0x25, 0x01,
    0x81, 0x02,                                     /* Input (Data, Variable): modifiers */
    0x95, 0x01, 0x75, 0x08, 0x81, 0x01,             /* Input (Constant): reserved byte */
    0x95, 0x05, 0x75, 0x01, 0x05, 0x08, 0x19, 0x01, 0x29, 0x05,
    0x91, 0x02,                                     /* Output: LEDs */
    0x95, 0x01, 0x75, 0x03, 0x91, 0x01,
    0x95, 0x06, 0x75, 0x08, 0x15, 0x00, 0x25, 0xFF,
    0x05, 0x07, 0x19, 0x00, 0x29, 0xFF,
    0x81, 0x00,                                     /* Input (Data, Array): 6 keys */
    0xC0,
};

/* A mouse whose reports start with ID 2: 16 buttons, 12-bit X and Y,
 * an 8-bit wheel and a horizontal wheel (AC Pan) - like Logitech's. */
static const uint8_t mouse_descriptor[] = {
    0x05, 0x01, 0x09, 0x02, 0xA1, 0x01, 0x85, 0x02, /* Mouse, report ID 2 */
    0x09, 0x01, 0xA1, 0x00,                         /* Pointer, Physical */
    0x05, 0x09, 0x19, 0x01, 0x29, 0x10, 0x15, 0x00, 0x25, 0x01,
    0x95, 0x10, 0x75, 0x01, 0x81, 0x02,             /* 16 buttons */
    0x05, 0x01, 0x16, 0x01, 0xF8, 0x26, 0xFF, 0x07, /* logical -2047..2047 */
    0x75, 0x0C, 0x95, 0x02, 0x09, 0x30, 0x09, 0x31,
    0x81, 0x06,                                     /* X, Y: 12 bits, relative */
    0x15, 0x81, 0x25, 0x7F, 0x75, 0x08, 0x95, 0x01,
    0x09, 0x38, 0x81, 0x06,                         /* wheel */
    0x05, 0x0C, 0x0A, 0x38, 0x02, 0x95, 0x01,
    0x81, 0x06,                                     /* AC Pan */
    0xC0, 0xC0,
};

/* An NKRO keyboard: report ID 1, modifiers, then one bit per key for
 * usages 0x04-0x73. */
static const uint8_t nkro_descriptor[] = {
    0x05, 0x01, 0x09, 0x06, 0xA1, 0x01, 0x85, 0x01,
    0x05, 0x07, 0x19, 0xE0, 0x29, 0xE7, 0x15, 0x00, 0x25, 0x01,
    0x75, 0x01, 0x95, 0x08, 0x81, 0x02,
    0x19, 0x04, 0x29, 0x73, 0x95, 0x70, 0x81, 0x02, /* 112 one-bit keys */
    0xC0,
    /* A consumer-control report (media keys) we don't use. */
    0x05, 0x0C, 0x09, 0x01, 0xA1, 0x01, 0x85, 0x03,
    0x15, 0x00, 0x26, 0xFF, 0x03, 0x19, 0x00, 0x2A, 0xFF, 0x03,
    0x75, 0x10, 0x95, 0x01, 0x81, 0x00, 0xC0,
};

static bool has_key(const struct hid_report_result *r, uint8_t usage)
{
    for (size_t i = 0; i < r->key_count; i++)
        if (r->keys[i] == usage)
            return true;
    return false;
}

KTEST(hid_parses_a_standard_keyboard)
{
    struct hid_layout l;
    KCHECK(hid_parse(keyboard_descriptor, sizeof keyboard_descriptor, &l));
    KCHECK(l.keyboard && !l.mouse && !l.uses_ids);
    KCHECK_EQ(l.modifiers.offset, 0);
    KCHECK_EQ(l.array_count, 1);
    KCHECK_EQ(l.arrays[0].offset, 16);
    KCHECK_EQ(l.arrays[0].count, 6);

    /* Left Shift + 'a' + 'b'. */
    const uint8_t report[8] = { 0x02, 0, 0x04, 0x05, 0, 0, 0, 0 };
    struct hid_report_result r;
    hid_decode_report(&l, report, sizeof report, &r);
    KCHECK(r.has_keys);
    KCHECK_EQ(r.key_count, 3);
    KCHECK(has_key(&r, 0xE1) && has_key(&r, 0x04) && has_key(&r, 0x05));

    /* "Too many keys" (ErrorRollOver): says nothing about the keys. */
    const uint8_t rollover[8] = { 0, 0, 1, 1, 1, 1, 1, 1 };
    hid_decode_report(&l, rollover, sizeof rollover, &r);
    KCHECK(!r.has_keys);
}

KTEST(hid_boot_layouts_match_the_boot_reports)
{
    struct hid_layout k, m;
    hid_boot_keyboard(&k);
    hid_boot_mouse(&m);
    const uint8_t key_report[8] = { 0x10, 0, 0x28, 0, 0, 0, 0, 0 };    /* Right Ctrl + Enter */
    struct hid_report_result r;
    hid_decode_report(&k, key_report, sizeof key_report, &r);
    KCHECK(r.has_keys && has_key(&r, 0xE4) && has_key(&r, 0x28));
    KCHECK(!r.has_motion);

    const uint8_t mouse_report[4] = { 0x05, 0xFE, 0x03, 0xFF };        /* L+M, -2, 3, wheel -1 */
    hid_decode_report(&m, mouse_report, sizeof mouse_report, &r);
    KCHECK(r.has_motion && !r.has_keys);
    KCHECK_EQ(r.dx, -2);
    KCHECK_EQ(r.dy, 3);
    KCHECK_EQ(r.wheel, -1);
    KCHECK_EQ(r.buttons, BUTTON_LEFT | BUTTON_MIDDLE);

    /* A 3-byte boot report (no wheel byte) still moves. */
    hid_decode_report(&m, mouse_report, 3, &r);
    KCHECK(r.has_motion);
    KCHECK_EQ(r.wheel, 0);
}

KTEST(hid_parses_a_mouse_with_report_ids_and_12_bit_axes)
{
    struct hid_layout l;
    KCHECK(hid_parse(mouse_descriptor, sizeof mouse_descriptor, &l));
    KCHECK(l.mouse && !l.keyboard && l.uses_ids);
    KCHECK_EQ(l.mouse_id, 2);
    KCHECK_EQ(l.x.offset, 16);
    KCHECK_EQ(l.x.size, 12);
    KCHECK_EQ(l.y.offset, 28);
    KCHECK_EQ(l.wheel.offset, 40);
    KCHECK_EQ(l.hwheel.offset, 48);

    /* ID 2; right button; X = -5 (0xFFB), Y = +300 (0x12C); wheel +1; pan -1. */
    const uint8_t report[] = { 0x02, 0x02, 0x00, 0xFB, 0xCF, 0x12, 0x01, 0xFF };
    struct hid_report_result r;
    hid_decode_report(&l, report, sizeof report, &r);
    KCHECK(r.has_motion);
    KCHECK_EQ(r.buttons, BUTTON_RIGHT);
    KCHECK_EQ(r.dx, -5);
    KCHECK_EQ(r.dy, 300);
    KCHECK_EQ(r.wheel, 1);
    KCHECK_EQ(r.hwheel, -1);

    /* Another report ID: not the mouse's. */
    const uint8_t other[] = { 0x05, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
    hid_decode_report(&l, other, sizeof other, &r);
    KCHECK(!r.has_motion);
}

KTEST(hid_parses_an_nkro_keyboard)
{
    struct hid_layout l;
    KCHECK(hid_parse(nkro_descriptor, sizeof nkro_descriptor, &l));
    KCHECK(l.keyboard && l.uses_ids);
    KCHECK_EQ(l.keyboard_id, 1);
    KCHECK_EQ(l.array_count, 0);
    KCHECK_EQ(l.bitmap_count, 1);
    KCHECK_EQ(l.bitmaps[0].usage_min, 0x04);
    KCHECK_EQ(l.bitmaps[0].count, 0x70);

    /* ID 1; Left Alt; keys 0x04 ('a', bit 0) and 0x2C (space, bit 40). */
    uint8_t report[16];
    memset(report, 0, sizeof report);
    report[0] = 1;
    report[1] = 0x04;
    report[2] = 0x01;
    report[2 + 5] = 0x01;
    struct hid_report_result r;
    hid_decode_report(&l, report, sizeof report, &r);
    KCHECK(r.has_keys);
    KCHECK_EQ(r.key_count, 3);
    KCHECK(has_key(&r, 0xE2) && has_key(&r, 0x04) && has_key(&r, 0x2C));

    /* The media-key report (ID 3) leaves the keyboard alone. */
    const uint8_t media[3] = { 3, 0xE9, 0x00 };
    hid_decode_report(&l, media, sizeof media, &r);
    KCHECK(!r.has_keys);
}

KTEST(hid_rejects_bad_descriptors)
{
    struct hid_layout l;
    /* Cut in the middle of an item. */
    KCHECK(!hid_parse(keyboard_descriptor, 7, &l));
    /* A joystick-like device: absolute axes only - not a mouse. */
    static const uint8_t absolute[] = {
        0x05, 0x01, 0x09, 0x04, 0xA1, 0x01, 0x15, 0x00, 0x26, 0xFF, 0x00,
        0x75, 0x08, 0x95, 0x02, 0x09, 0x30, 0x09, 0x31, 0x81, 0x02, 0xC0,
    };
    KCHECK(!hid_parse(absolute, sizeof absolute, &l));
}

/* Found by the host fuzzer: a keyboard bitmap with a report count of
 * 0xFFFFFFFF made the parser loop 4 billion times (the USB thread hung
 * at plug-in). A report over 65535 bits is refused instead, at once. */
KTEST(hid_rejects_a_report_too_long_to_describe)
{
    static const uint8_t huge[] = {
        0x05, 0x01, 0x09, 0x06, 0xA1, 0x01, 0x05, 0x07,
        0x19, 0x04, 0x29, 0x70, 0x15, 0x00, 0x25, 0x01,
        0x75, 0x01, 0x97, 0xFF, 0xFF, 0xFF, 0xFF,       /* 1 bit x 0xFFFFFFFF */
        0x81, 0x02, 0xC0,
    };
    struct hid_layout l;
    KCHECK(!hid_parse(huge, sizeof huge, &l));
    /* 8 bits x 8192 = 65536 bits: one too many. */
    static const uint8_t just_over[] = {
        0x05, 0x01, 0x09, 0x06, 0xA1, 0x01, 0x05, 0x07, 0x19, 0x00, 0x29, 0x65,
        0x75, 0x08, 0x96, 0x00, 0x20, 0x81, 0x00,       /* array of 8192 bytes */
        0xC0,
    };
    KCHECK(!hid_parse(just_over, sizeof just_over, &l));
}

KTEST(hid_usages_map_to_keys)
{
    KCHECK_EQ(hid_usage_to_key(0x04), KEY_A);
    KCHECK_EQ(hid_usage_to_key(0x1D), KEY_Z);
    KCHECK_EQ(hid_usage_to_key(0x27), KEY_0);
    KCHECK_EQ(hid_usage_to_key(0x28), KEY_ENTER);
    KCHECK_EQ(hid_usage_to_key(0x45), KEY_F12);
    KCHECK_EQ(hid_usage_to_key(0x52), KEY_UP);
    KCHECK_EQ(hid_usage_to_key(0x63), KEY_KP_PERIOD);
    KCHECK_EQ(hid_usage_to_key(0x65), KEY_MENU);
    KCHECK_EQ(hid_usage_to_key(0xE0), KEY_LEFT_CTRL);
    KCHECK_EQ(hid_usage_to_key(0xE7), KEY_RIGHT_SUPER);
    KCHECK_EQ(hid_usage_to_key(0x00), KEY_NONE);
    KCHECK_EQ(hid_usage_to_key(0x90), KEY_NONE);
}

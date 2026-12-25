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
#include "input/input.h"
#include "mm/kheap.h"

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
    /* A consumer-control report (media keys, K541): an array of one
     * 16-bit usage. */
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

    /* The media-key report (ID 3) leaves the keyboard alone, and is
     * Volume Up (K541). */
    KCHECK(l.consumer);
    KCHECK_EQ(l.consumer_id, 3);
    KCHECK_EQ(l.consumer_array_count, 1);
    const uint8_t media[3] = { 3, 0xE9, 0x00 };
    hid_decode_report(&l, media, sizeof media, &r);
    KCHECK(!r.has_keys);
    KCHECK(r.has_media);
    KCHECK_EQ(r.media_count, 1);
    KCHECK_EQ(r.media[0], KEY_VOLUME_UP);
    /* Released: nothing down, still a media report. */
    const uint8_t none[3] = { 3, 0x00, 0x00 };
    hid_decode_report(&l, none, sizeof none, &r);
    KCHECK(r.has_media && r.media_count == 0);
    /* A usage Kovalen has no key for (AC Home, 0x223) is left out. */
    const uint8_t home[3] = { 3, 0x23, 0x02 };
    hid_decode_report(&l, home, sizeof home, &r);
    KCHECK(r.has_media && r.media_count == 0);
    /* Cut short: says nothing. */
    hid_decode_report(&l, media, 2, &r);
    KCHECK(!r.has_media);
}

/* K541: a media-keys interface of its own, one bit per key (as many
 * laptop keyboards and remotes describe it): parsed on its own (no
 * keyboard, no mouse), each bit its key. */
static const uint8_t media_bits_descriptor[] = {
    0x05, 0x0C, 0x09, 0x01, 0xA1, 0x01,             /* Consumer Control */
    0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x08,
    0x09, 0xCD, 0x09, 0xB5, 0x09, 0xB6, 0x09, 0xB7, /* play/pause, next, previous, stop */
    0x09, 0xE2, 0x09, 0xE9, 0x09, 0xEA, 0x0A, 0x23, 0x02, /* mute, up, down, AC Home */
    0x81, 0x02,                                     /* Input (Data, Variable) */
    0xC0,
};

KTEST(hid_parses_media_keys_as_bits)
{
    struct hid_layout l;
    KCHECK(hid_parse(media_bits_descriptor, sizeof media_bits_descriptor, &l));
    KCHECK(l.consumer && !l.keyboard && !l.mouse && !l.uses_ids);
    KCHECK_EQ(l.consumer_bit_count, 7);         /* AC Home is no key of ours */
    struct hid_report_result r;
    const uint8_t play_and_down[1] = { 0x41 };  /* bit 0 play/pause, bit 6 volume down */
    hid_decode_report(&l, play_and_down, sizeof play_and_down, &r);
    KCHECK(r.has_media && !r.has_keys && !r.has_motion);
    KCHECK_EQ(r.media_count, 2);
    KCHECK(r.media[0] == KEY_MEDIA_PLAY_PAUSE && r.media[1] == KEY_VOLUME_DOWN);
    const uint8_t home_only[1] = { 0x80 };
    hid_decode_report(&l, home_only, sizeof home_only, &r);
    KCHECK(r.has_media && r.media_count == 0);
    hid_decode_report(&l, play_and_down, 0, &r);
    KCHECK(!r.has_media);
    /* The keys' codes. */
    KCHECK_EQ(hid_consumer_to_key(0xB5), KEY_MEDIA_NEXT);
    KCHECK_EQ(hid_consumer_to_key(0xB6), KEY_MEDIA_PREVIOUS);
    KCHECK_EQ(hid_consumer_to_key(0xB7), KEY_MEDIA_STOP);
    KCHECK_EQ(hid_consumer_to_key(0xE2), KEY_VOLUME_MUTE);
    KCHECK_EQ(hid_consumer_to_key(0x223), KEY_NONE);
    KCHECK_EQ(hid_consumer_to_key(0), KEY_NONE);
    /* A huge array of consumer usages is bounded like any other. */
    static const uint8_t wild[] = {
        0x05, 0x0C, 0x09, 0x01, 0xA1, 0x01, 0x16, 0x00, 0x80, 0x26, 0xFF, 0x7F,
        0x19, 0x00, 0x2A, 0xFF, 0xFF, 0x75, 0x10, 0x95, 0xFF, 0x81, 0x00, 0xC0,
    };
    KCHECK(hid_parse(wild, sizeof wild, &l));
    uint8_t big[600];
    memset(big, 0xCD, sizeof big);
    hid_decode_report(&l, big, sizeof big, &r);
    KCHECK(r.has_media && r.media_count <= HID_MAX_MEDIA);
}

/* K541 review: a consumer array whose usages are LISTED (not a range),
 * as some remotes and laptop keyboards describe it: a value is an index
 * into the list (from the logical minimum), not an offset from the
 * first usage. Here 2 is Mute, not the usage after Play/Pause. */
static const uint8_t media_list_descriptor[] = {
    0x05, 0x0C, 0x09, 0x01, 0xA1, 0x01,             /* Consumer Control */
    0x15, 0x01, 0x25, 0x04, 0x75, 0x08, 0x95, 0x01, /* logical 1..4, one byte */
    0x09, 0xCD, 0x09, 0xE2, 0x09, 0xB5, 0x09, 0xE9, /* play/pause, mute, next, volume up */
    0x81, 0x00,                                     /* Input (Data, Array) */
    0xC0,
};

KTEST(hid_media_arrays_index_their_listed_usages)
{
    struct hid_layout l;
    KCHECK(hid_parse(media_list_descriptor, sizeof media_list_descriptor, &l));
    KCHECK(l.consumer && l.consumer_array_count == 1 && l.consumer_list_count[0] == 4);
    static const struct { uint8_t value; uint16_t key; } cases[] = {
        { 1, KEY_MEDIA_PLAY_PAUSE }, { 2, KEY_VOLUME_MUTE }, { 3, KEY_MEDIA_NEXT },
        { 4, KEY_VOLUME_UP }, { 0, KEY_NONE }, { 5, KEY_NONE }, { 0xFF, KEY_NONE },
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        struct hid_report_result r;
        hid_decode_report(&l, &cases[i].value, 1, &r);
        KCHECK(r.has_media);
        if (cases[i].key == KEY_NONE)
            KCHECK_EQ(r.media_count, 0);
        else
            KCHECK(r.media_count == 1 && r.media[0] == cases[i].key);
    }
}

/* Second review: a list longer than 16 usages (some remotes list every
 * key they have) still reaches its last ones. 19 consumer usages Kovalen
 * has no key for, then Volume Up as the 20th. */
KTEST(hid_media_arrays_reach_a_long_lists_last_usages)
{
    uint8_t d[96];
    size_t n = 0;
    static const uint8_t head[] = { 0x05, 0x0C, 0x09, 0x01, 0xA1, 0x01,
                                    0x15, 0x01, 0x25, 0x14, 0x75, 0x08, 0x95, 0x01 };
    memcpy(d, head, sizeof head);
    n = sizeof head;
    for (uint8_t u = 0x30; u < 0x30 + 19; u++) {    /* power, reset, sleep ...: none ours */
        d[n++] = 0x09;
        d[n++] = u;
    }
    d[n++] = 0x09;
    d[n++] = 0xE9;                                  /* the 20th: volume up */
    d[n++] = 0x81;
    d[n++] = 0x00;                                  /* Input (Data, Array) */
    d[n++] = 0xC0;
    struct hid_layout l;
    KCHECK(hid_parse(d, n, &l));
    KCHECK(l.consumer && l.consumer_list_count[0] == 20);
    struct hid_report_result r;
    const uint8_t twentieth = 20, first = 1;
    hid_decode_report(&l, &twentieth, 1, &r);
    KCHECK(r.has_media && r.media_count == 1 && r.media[0] == KEY_VOLUME_UP);
    hid_decode_report(&l, &first, 1, &r);
    KCHECK(r.has_media && r.media_count == 0);
}

static long take_events(struct input_client *c, struct input_event *out, size_t max)
{
    long n = 0;
    for (;;) {
        long got = input_read(c, out + n, max - (size_t)n, 0, false);
        if (got <= 0 || (n += got) >= (long)max)
            return n;
    }
}

/* K541 review: a held USB Volume Up repeats on the hub's timing, as a
 * PS/2 one does; Mute doesn't. */
KTEST(hid_volume_keys_repeat_when_held)
{
    struct input_client *client = kzalloc(sizeof *client);
    struct input_event *ev = kmalloc(8 * sizeof *ev);
    struct hid_layout *l = kzalloc(sizeof *l);
    struct hid_state *state = kzalloc(sizeof *state);
    KCHECK(client != NULL && ev != NULL && l != NULL && state != NULL);
    if (client == NULL || ev == NULL || l == NULL || state == NULL)
        goto out;
    KCHECK(hid_parse(media_list_descriptor, sizeof media_list_descriptor, l));
    input_reset_state();
    input_client_init(client, "ktest-hid");
    client->media_keys = true;
    KCHECK_EQ(input_grab(client), 0);

    const uint8_t up = 4, mute = 2, none = 0;
    hid_decode(l, state, &up, 1);
    KCHECK_EQ(state->media_repeat, KEY_VOLUME_UP);
    KCHECK(hid_repeating(state));
    state->media_repeat_at = 0;                     /* its time has come */
    hid_tick(state);
    hid_decode(l, state, &none, 1);
    KCHECK(!hid_repeating(state));
    hid_tick(state);                                /* released: nothing */
    KCHECK_EQ(take_events(client, ev, 8), 3);
    KCHECK(ev[0].key == KEY_VOLUME_UP && ev[0].action == KEY_ACTION_PRESS);
    KCHECK(ev[1].key == KEY_VOLUME_UP && ev[1].action == KEY_ACTION_REPEAT);
    KCHECK(ev[2].key == KEY_VOLUME_UP && ev[2].action == KEY_ACTION_RELEASE);

    hid_decode(l, state, &mute, 1);
    KCHECK(!hid_repeating(state));
    state->media_repeat_at = 0;
    hid_tick(state);
    hid_release_all(state);
    KCHECK_EQ(take_events(client, ev, 8), 2);
    KCHECK(ev[0].key == KEY_VOLUME_MUTE && ev[0].action == KEY_ACTION_PRESS);
    KCHECK(ev[1].key == KEY_VOLUME_MUTE && ev[1].action == KEY_ACTION_RELEASE);
    input_release(client);
out:
    input_reset_state();
    kfree(client);
    kfree(ev);
    kfree(l);
    kfree(state);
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

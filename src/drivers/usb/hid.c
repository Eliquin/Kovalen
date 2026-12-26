/*
 * hid.c - HID report descriptors and reports (see hid.h).
 *
 * REPORT DESCRIPTORS IN ONE MINUTE (HID spec 1.11, chapter 6.2.2)
 * Each item is one prefix byte, then 0, 1, 2 or 4 bytes of data:
 *   bits 0-1  data size (3 means 4 bytes)
 *   bits 2-3  type: 0 main, 1 global, 2 local
 *   bits 4-7  tag
 * Global items set values that stay until changed: usage page, logical
 * minimum/maximum, report size (bits per value), report count (how many
 * values), report ID. Local items (usage, usage minimum/maximum) apply to
 * the next main item only. A main "Input" item then says: here come
 * count x size bits, with flags: constant (padding), variable (one value
 * per usage) or array (each value is a usage number), relative or not.
 */
#include "drivers/usb/hid.h"
#include "input/input.h"
#include "abi/input.h"
#include "lib/string.h"
#include "drivers/timer.h"
#include "sync/mutex.h"

/* Usage pages. */
#define PAGE_GENERIC_DESKTOP 0x01
#define PAGE_KEYBOARD        0x07
#define PAGE_BUTTON          0x09
#define PAGE_CONSUMER        0x0C

#define USAGE_X       0x30
#define USAGE_Y       0x31
#define USAGE_WHEEL   0x38
#define USAGE_AC_PAN  0x238

#define MAX_USAGES 64
/* A consumer array can name every usage the parser keeps (second review:
 * a list past 16 lost its last keys). */
_Static_assert(HID_MAX_CONSUMER_LIST >= MAX_USAGES, "consumer list shorter than the usages kept");

struct parser {
    /* Globals. */
    uint16_t page;
    int32_t  logical_min, logical_max;
    uint32_t size, count;
    uint8_t  id;
    /* Locals. */
    uint32_t usages[MAX_USAGES];
    size_t   usage_count;
    uint32_t usage_min, usage_max;
    bool     have_min, have_max;
    /* Where the next input field starts, per report ID. */
    uint16_t offsets[256];
    /* A report longer than offsets can count (64 Kibit): the descriptor
     * is refused. */
    bool     too_long;
};

static void clear_locals(struct parser *p)
{
    p->usage_count = 0;
    p->have_min = p->have_max = false;
}

/* The full (page << 16 | usage) of the i-th value of a variable item. */
static uint32_t usage_of(const struct parser *p, uint32_t i)
{
    if (p->have_min && p->have_max) {
        uint32_t u = p->usage_min + i;
        return u > p->usage_max ? p->usage_max : u;
    }
    if (p->usage_count == 0)
        return 0;
    return p->usages[i < p->usage_count ? i : p->usage_count - 1];
}

static uint32_t full_usage(const struct parser *p, uint32_t usage, uint8_t item_size)
{
    /* A 4-byte usage carries its own page in the high 16 bits. */
    return item_size == 4 ? usage : (uint32_t)p->page << 16 | (usage & 0xFFFF);
}

static struct hid_field field(const struct parser *p, uint16_t offset, uint8_t size,
                              uint16_t count, uint16_t usage_min)
{
    struct hid_field f = {
        .report_id = p->id, .offset = offset, .size = size, .count = count,
        .logical_min = p->logical_min, .usage_min = usage_min,
    };
    return f;
}

static void note_keyboard(struct hid_layout *out, uint8_t id)
{
    if (!out->keyboard) {
        out->keyboard = true;
        out->keyboard_id = id;
    }
}

static void note_mouse(struct hid_layout *out, uint8_t id)
{
    if (!out->mouse) {
        out->mouse = true;
        out->mouse_id = id;
    }
}

static void note_consumer(struct hid_layout *out, uint8_t id)
{
    if (!out->consumer) {
        out->consumer = true;
        out->consumer_id = id;
    }
}

/* An Input item: record the fields we know. */
static void input_item(struct parser *p, uint32_t flags, struct hid_layout *out)
{
    uint16_t start = p->offsets[p->id];
    /* Size and count come from the device, up to 2^32 each. A real report
     * is a few dozen bytes; one past 65535 bits can't be described by our
     * 16-bit offsets, and a count of 4 billion would also have the loop
     * below run 4 billion times (a hang of the USB thread at plug-in). */
    uint64_t bits = (uint64_t)p->size * p->count;
    if (start + bits > 0xFFFF) {
        p->too_long = true;
        return;
    }
    p->offsets[p->id] = (uint16_t)(start + bits);
    if ((flags & 1) || p->size == 0 || p->size > 32 || p->count == 0)
        return;                         /* constant: padding */
    bool variable = (flags & 2) != 0;
    bool relative = (flags & 4) != 0;

    if (!variable) {
        /* An array: each value names a pressed key (or button). */
        uint32_t first = p->have_min ? p->usage_min : usage_of(p, 0);
        uint32_t page = first >> 16;            /* usages are stored with their page */
        if (page == PAGE_KEYBOARD && out->array_count < HID_MAX_ARRAYS &&
            (!out->keyboard || out->keyboard_id == p->id)) {
            note_keyboard(out, p->id);
            out->arrays[out->array_count++] =
                field(p, start, (uint8_t)p->size, (uint16_t)p->count, (uint16_t)(first & 0xFFFF));
        } else if (page == PAGE_CONSUMER && p->size <= 16 &&
                   out->consumer_array_count < HID_MAX_CONSUMER_ARRAYS &&
                   (!out->consumer || out->consumer_id == p->id)) {
            /* Media keys as a list of the usages down (K541): from a
             * range, or indexes into listed usages (K541 review). */
            size_t a = out->consumer_array_count++;
            note_consumer(out, p->id);
            out->consumer_arrays[a] =
                field(p, start, (uint8_t)p->size, (uint16_t)p->count, (uint16_t)(first & 0xFFFF));
            out->consumer_list_count[a] = 0;
            if (!p->have_min) {
                size_t n = p->usage_count < HID_MAX_CONSUMER_LIST ? p->usage_count
                                                                   : HID_MAX_CONSUMER_LIST;
                for (size_t k = 0; k < n; k++)
                    out->consumer_list[a][k] = (p->usages[k] >> 16) == PAGE_CONSUMER
                                               ? (uint16_t)(p->usages[k] & 0xFFFF) : 0;
                out->consumer_list_count[a] = (uint8_t)n;
            }
        }
        return;
    }

    for (uint32_t i = 0; i < p->count; i++) {
        uint32_t u = usage_of(p, i);
        uint16_t usage = (uint16_t)(u & 0xFFFF);
        uint16_t page = (uint16_t)(u >> 16);
        uint16_t at = (uint16_t)(start + i * p->size);
        if (page == PAGE_KEYBOARD && p->size == 1) {
            if (out->keyboard && out->keyboard_id != p->id)
                continue;
            if (usage >= 0xE0 && usage <= 0xE7) {
                if (out->modifiers.size == 0) {
                    note_keyboard(out, p->id);
                    out->modifiers = field(p, (uint16_t)(at - (usage - 0xE0)), 1, 8, 0xE0);
                }
            } else if (out->bitmap_count < HID_MAX_BITMAPS) {
                /* A run of one-bit keys: record it whole and skip it. */
                uint32_t run = p->count - i;
                note_keyboard(out, p->id);
                out->bitmaps[out->bitmap_count++] = field(p, at, 1, (uint16_t)run, usage);
                return;
            }
        } else if (page == PAGE_BUTTON && out->buttons.size == 0 && usage == 1 &&
                   (!out->mouse || out->mouse_id == p->id)) {
            uint32_t run = p->count - i;
            note_mouse(out, p->id);
            out->buttons = field(p, at, (uint8_t)p->size, (uint16_t)(run > 16 ? 16 : run), 1);
            i += run - 1;
        } else if (page == PAGE_CONSUMER && p->size == 1 && !relative &&
                   hid_consumer_to_key(usage) != KEY_NONE &&
                   out->consumer_bit_count < HID_MAX_CONSUMER_BITS &&
                   (!out->consumer || out->consumer_id == p->id)) {
            /* A media key as one bit of its own (K541). */
            note_consumer(out, p->id);
            out->consumer_bits[out->consumer_bit_count++] = field(p, at, 1, 1, usage);
        } else if (relative && (!out->mouse || out->mouse_id == p->id)) {
            struct hid_field *target = NULL;
            if (page == PAGE_GENERIC_DESKTOP && usage == USAGE_X)
                target = &out->x;
            else if (page == PAGE_GENERIC_DESKTOP && usage == USAGE_Y)
                target = &out->y;
            else if (page == PAGE_GENERIC_DESKTOP && usage == USAGE_WHEEL)
                target = &out->wheel;
            else if (page == PAGE_CONSUMER && usage == USAGE_AC_PAN)
                target = &out->hwheel;
            if (target != NULL && target->size == 0) {
                note_mouse(out, p->id);
                *target = field(p, at, (uint8_t)p->size, 1, usage);
            }
        }
    }
}

static int32_t sign_extend(uint32_t value, uint32_t bits)
{
    if (bits == 0 || bits >= 32)
        return (int32_t)value;
    uint32_t sign = 1u << (bits - 1);
    return (int32_t)((value ^ sign) - sign);
}

/* hid_parse's work, with parser_lock held. */
static bool parse_locked(const uint8_t *d, size_t length, struct hid_layout *out)
{
    /* ~800 bytes: kept off the (small) kernel stack, so there is one copy;
     * hid_parse's lock makes it one parse at a time. */
    static struct parser p;
    memset(&p, 0, sizeof p);
    memset(out, 0, sizeof *out);
    struct { uint16_t page; int32_t lmin, lmax; uint32_t size, count; uint8_t id; } stack[4];
    size_t depth = 0;

    size_t i = 0;
    while (i < length) {
        uint8_t prefix = d[i++];
        if (prefix == 0xFE) {                       /* long item: skip it */
            if (i + 2 > length)
                return false;
            i += 2 + d[i];
            continue;
        }
        uint8_t size = prefix & 3;
        if (size == 3)
            size = 4;
        if (i + size > length)
            return false;
        uint32_t value = 0;
        for (uint8_t b = 0; b < size; b++)
            value |= (uint32_t)d[i + b] << (8 * b);
        i += size;
        int32_t svalue = sign_extend(value, size * 8u);
        uint8_t type = (prefix >> 2) & 3, tag = prefix >> 4;

        if (type == 0) {                            /* main */
            if (tag == 0x8)
                input_item(&p, value, out);
            clear_locals(&p);
        } else if (type == 1) {                     /* global */
            switch (tag) {
            case 0x0: p.page = (uint16_t)value; break;
            case 0x1: p.logical_min = svalue; break;
            case 0x2: p.logical_max = svalue; break;
            case 0x7: p.size = value; break;
            case 0x8:
                p.id = (uint8_t)value;
                out->uses_ids = true;
                break;
            case 0x9: p.count = value; break;
            case 0xA:                               /* push */
                if (depth < 4) {
                    stack[depth].page = p.page;   stack[depth].lmin = p.logical_min;
                    stack[depth].lmax = p.logical_max; stack[depth].size = p.size;
                    stack[depth].count = p.count; stack[depth].id = p.id;
                    depth++;
                }
                break;
            case 0xB:                               /* pop */
                if (depth > 0) {
                    depth--;
                    p.page = stack[depth].page;   p.logical_min = stack[depth].lmin;
                    p.logical_max = stack[depth].lmax; p.size = stack[depth].size;
                    p.count = stack[depth].count; p.id = stack[depth].id;
                }
                break;
            }
        } else if (type == 2) {                     /* local */
            if (tag == 0x0 && p.usage_count < MAX_USAGES)
                p.usages[p.usage_count++] = full_usage(&p, value, size);
            else if (tag == 0x1) {
                p.usage_min = full_usage(&p, value, size);
                p.have_min = true;
            } else if (tag == 0x2) {
                p.usage_max = full_usage(&p, value, size);
                p.have_max = true;
            }
        }
    }
    if (p.too_long)
        return false;
    /* A mouse needs both axes. */
    if (out->mouse && (out->x.size == 0 || out->y.size == 0))
        out->mouse = false;
    return out->keyboard || out->mouse || out->consumer;
}

/* Each xHCI controller has its own thread, and a second controller (a
 * USB-C dock, Thunderbolt) can attach a keyboard at the same moment as
 * the first: the shared parser state needs a lock. */
static struct mutex parser_lock = MUTEX_INIT(parser_lock, "hid-parser");

bool hid_parse(const uint8_t *d, size_t length, struct hid_layout *out)
{
    mutex_lock(&parser_lock);
    bool ok = parse_locked(d, length, out);
    mutex_unlock(&parser_lock);
    return ok;
}

void hid_boot_keyboard(struct hid_layout *out)
{
    memset(out, 0, sizeof *out);
    out->keyboard = true;
    out->modifiers = (struct hid_field){ .offset = 0, .size = 1, .count = 8, .usage_min = 0xE0 };
    out->arrays[0] = (struct hid_field){ .offset = 16, .size = 8, .count = 6, .usage_min = 0 };
    out->array_count = 1;
}

void hid_boot_mouse(struct hid_layout *out)
{
    memset(out, 0, sizeof *out);
    out->mouse = true;
    out->buttons = (struct hid_field){ .offset = 0, .size = 1, .count = 5, .usage_min = 1 };
    out->x = (struct hid_field){ .offset = 8, .size = 8, .count = 1, .logical_min = -127 };
    out->y = (struct hid_field){ .offset = 16, .size = 8, .count = 1, .logical_min = -127 };
    /* Not in the boot format, but most mice send it as a 4th byte. */
    out->wheel = (struct hid_field){ .offset = 24, .size = 8, .count = 1, .logical_min = -127 };
}

/* ------------------------------------------------------------ reports -- */

static bool read_bits(const uint8_t *data, size_t length, uint32_t offset, uint32_t size,
                      uint32_t *out)
{
    if (size == 0 || size > 32 || offset + size > length * 8)
        return false;
    uint32_t value = 0;
    for (uint32_t b = 0; b < size; b++) {
        uint32_t bit = offset + b;
        if (data[bit / 8] & (1u << (bit % 8)))
            value |= 1u << b;
    }
    *out = value;
    return true;
}

static int32_t read_signed(const uint8_t *data, size_t length, const struct hid_field *f)
{
    uint32_t raw;
    if (f->size == 0 || !read_bits(data, length, f->offset, f->size, &raw))
        return 0;
    return f->logical_min < 0 ? sign_extend(raw, f->size) : (int32_t)raw;
}

static void add_key(struct hid_report_result *r, uint32_t usage)
{
    if (usage == 0 || usage > 0xFF)
        return;
    for (size_t i = 0; i < r->key_count; i++)
        if (r->keys[i] == usage)
            return;
    if (r->key_count < HID_MAX_KEYS)
        r->keys[r->key_count++] = (uint8_t)usage;
}

static void add_media(struct hid_report_result *r, uint32_t usage)
{
    uint16_t key = hid_consumer_to_key(usage);
    if (key == KEY_NONE)
        return;
    for (size_t i = 0; i < r->media_count; i++)
        if (r->media[i] == key)
            return;
    if (r->media_count < HID_MAX_MEDIA)
        r->media[r->media_count++] = key;
}

/* The consumer report (K541): which media keys are down. Every field is
 * read only as far as the report holds it; a report too short for its
 * first field says nothing (has_media stays false). */
static void decode_consumer(const struct hid_layout *l, const uint8_t *report, size_t length,
                            struct hid_report_result *r)
{
    const struct hid_field *first = l->consumer_array_count > 0 ? &l->consumer_arrays[0]
                                  : l->consumer_bit_count > 0 ? &l->consumer_bits[0] : NULL;
    if (first == NULL || first->offset + first->size > length * 8)
        return;
    uint32_t v;
    for (size_t a = 0; a < l->consumer_array_count; a++) {
        const struct hid_field *f = &l->consumer_arrays[a];
        for (uint32_t i = 0; i < f->count; i++) {
            if (!read_bits(report, length, f->offset + i * f->size, f->size, &v))
                break;
            int32_t value = f->logical_min < 0 ? sign_extend(v, f->size) : (int32_t)v;
            /* In 64 bits, as the keyboard's arrays: both numbers are the
             * device's. 0 is "nothing pressed". */
            int64_t index = (int64_t)value - f->logical_min;
            int64_t usage;
            if (l->consumer_list_count[a] > 0)          /* listed usages */
                usage = index >= 0 && index < l->consumer_list_count[a]
                        ? l->consumer_list[a][index] : 0;
            else
                usage = index + f->usage_min;
            if (usage > 0 && usage <= 0xFFFF)
                add_media(r, (uint32_t)usage);
        }
    }
    for (size_t b = 0; b < l->consumer_bit_count; b++) {
        const struct hid_field *f = &l->consumer_bits[b];
        if (read_bits(report, length, f->offset, 1, &v) && v)
            add_media(r, f->usage_min);
    }
    r->has_media = true;
}

void hid_decode_report(const struct hid_layout *l, const uint8_t *report, size_t length,
                       struct hid_report_result *r)
{
    memset(r, 0, sizeof *r);
    uint8_t id = 0;
    if (l->uses_ids) {
        if (length == 0)
            return;
        id = report[0];
        report++;
        length--;
    }

    if (l->keyboard && id == l->keyboard_id) {
        bool rollover = false;
        uint32_t v;
        if (l->modifiers.size && read_bits(report, length, l->modifiers.offset, 8, &v))
            for (int b = 0; b < 8; b++)
                if (v & (1u << b))
                    add_key(r, 0xE0u + (uint32_t)b);
        for (size_t a = 0; a < l->array_count; a++) {
            const struct hid_field *f = &l->arrays[a];
            for (uint32_t i = 0; i < f->count; i++) {
                if (!read_bits(report, length, f->offset + i * f->size, f->size, &v))
                    break;
                int32_t value = f->logical_min < 0 ? sign_extend(v, f->size) : (int32_t)v;
                /* In 64 bits: value and logical minimum both come from the
                 * device, and their difference can pass 2^31 (found by the
                 * fuzzer). A usage is 16 bits; anything larger is noise. */
                int64_t usage = (int64_t)value - f->logical_min + f->usage_min;
                if (usage >= 1 && usage <= 3)       /* "too many keys" / error codes */
                    rollover = true;
                else if (usage > 3 && usage <= 0xFFFF)
                    add_key(r, (uint32_t)usage);
            }
        }
        for (size_t m = 0; m < l->bitmap_count; m++) {
            const struct hid_field *f = &l->bitmaps[m];
            for (uint32_t i = 0; i < f->count; i++)
                if (read_bits(report, length, f->offset + i, 1, &v) && v)
                    add_key(r, f->usage_min + i);
        }
        /* A report too short to hold the keys says nothing about them. */
        r->has_keys = !rollover && (l->array_count == 0 ||
                      l->arrays[0].offset + l->arrays[0].size <= length * 8);
    }

    if (l->consumer && id == l->consumer_id)
        decode_consumer(l, report, length, r);

    if (l->mouse && id == l->mouse_id &&
        l->x.offset + l->x.size <= length * 8 && l->y.offset + l->y.size <= length * 8) {
        r->has_motion = true;
        r->dx = read_signed(report, length, &l->x);
        r->dy = read_signed(report, length, &l->y);
        r->wheel = read_signed(report, length, &l->wheel);
        r->hwheel = read_signed(report, length, &l->hwheel);
        uint32_t v;
        for (uint32_t b = 0; b < l->buttons.count && b < 5; b++)
            if (read_bits(report, length, l->buttons.offset + b * l->buttons.size, 1, &v) && v)
                r->buttons |= 1u << b;     /* HID buttons 1-5 = BUTTON_LEFT..FORWARD */
    }
}

static bool contains(const uint8_t *keys, size_t count, uint8_t usage)
{
    for (size_t i = 0; i < count; i++)
        if (keys[i] == usage)
            return true;
    return false;
}

void hid_decode(const struct hid_layout *layout, struct hid_state *state,
                const uint8_t *report, size_t length)
{
    struct hid_report_result r;
    hid_decode_report(layout, report, length, &r);
    if (r.has_keys) {
        for (size_t i = 0; i < state->key_count; i++)
            if (!contains(r.keys, r.key_count, state->keys[i]))
                input_report_key(hid_usage_to_key(state->keys[i]), false);
        if (state->repeat_usage != 0 && !contains(r.keys, r.key_count, state->repeat_usage))
            state->repeat_usage = 0;
        for (size_t i = 0; i < r.key_count; i++) {
            if (contains(state->keys, state->key_count, r.keys[i]))
                continue;
            input_report_key(hid_usage_to_key(r.keys[i]), true);
            if (r.keys[i] < 0xE0) {         /* modifiers don't repeat */
                uint32_t delay, interval;
                input_repeat_timing(&delay, &interval);     /* SYS_INPUT_CONFIG */
                state->repeat_usage = r.keys[i];
                state->repeat_at = timer_uptime_ms() + delay;
            }
        }
        memcpy(state->keys, r.keys, r.key_count);
        state->key_count = r.key_count;
    }
    if (r.has_media) {
        for (size_t i = 0; i < state->media_count; i++) {
            bool still = false;
            for (size_t j = 0; j < r.media_count; j++)
                still |= r.media[j] == state->media[i];
            if (!still)
                input_report_key(state->media[i], false);
        }
        for (size_t j = 0; j < r.media_count; j++) {
            bool was = false;
            for (size_t i = 0; i < state->media_count; i++)
                was |= r.media[j] == state->media[i];
            if (!was) {
                input_report_key(r.media[j], true);
                /* A volume key held repeats as a PS/2 one does. */
                if (r.media[j] == KEY_VOLUME_UP || r.media[j] == KEY_VOLUME_DOWN) {
                    uint32_t delay, interval;
                    input_repeat_timing(&delay, &interval);
                    state->media_repeat = r.media[j];
                    state->media_repeat_at = timer_uptime_ms() + delay;
                }
            }
        }
        if (state->media_repeat != 0) {
            bool held = false;
            for (size_t j = 0; j < r.media_count; j++)
                held |= r.media[j] == state->media_repeat;
            if (!held)
                state->media_repeat = 0;
        }
        memcpy(state->media, r.media, r.media_count * sizeof r.media[0]);
        state->media_count = r.media_count;
    }
    if (r.has_motion)
        input_report_motion(r.dx, r.dy, r.wheel, r.hwheel, r.buttons);
}

void hid_tick(struct hid_state *state)
{
    uint64_t now = timer_uptime_ms();
    uint32_t delay, interval;
    if (state->repeat_usage != 0 && now >= state->repeat_at) {
        input_report_key(hid_usage_to_key(state->repeat_usage), true);
        input_repeat_timing(&delay, &interval);
        state->repeat_at = now + interval;
    }
    if (state->media_repeat != 0 && now >= state->media_repeat_at) {
        input_report_key(state->media_repeat, true);
        input_repeat_timing(&delay, &interval);
        state->media_repeat_at = now + interval;
    }
}

bool hid_repeating(const struct hid_state *state)
{
    return state->repeat_usage != 0 || state->media_repeat != 0;
}

void hid_release_all(struct hid_state *state)
{
    state->repeat_usage = 0;
    state->media_repeat = 0;
    for (size_t i = 0; i < state->key_count; i++)
        input_report_key(hid_usage_to_key(state->keys[i]), false);
    state->key_count = 0;
    for (size_t i = 0; i < state->media_count; i++)
        input_report_key(state->media[i], false);
    state->media_count = 0;
}

/* HID usage tables, page 0x0C ("Consumer"), the keys Kovalen has (K541). */
uint16_t hid_consumer_to_key(uint32_t usage)
{
    switch (usage) {
    case 0xCD: return KEY_MEDIA_PLAY_PAUSE;
    case 0xB5: return KEY_MEDIA_NEXT;
    case 0xB6: return KEY_MEDIA_PREVIOUS;
    case 0xB7: return KEY_MEDIA_STOP;
    case 0xE2: return KEY_VOLUME_MUTE;
    case 0xE9: return KEY_VOLUME_UP;
    case 0xEA: return KEY_VOLUME_DOWN;
    default:   return KEY_NONE;
    }
}

/* HID usage tables, page 7 ("Keyboard/Keypad"). */
uint16_t hid_usage_to_key(uint8_t usage)
{
    static const uint16_t table[0x66] = {
        [0x04] = KEY_A, KEY_B, KEY_C, KEY_D, KEY_E, KEY_F, KEY_G, KEY_H, KEY_I, KEY_J,
        KEY_K, KEY_L, KEY_M, KEY_N, KEY_O, KEY_P, KEY_Q, KEY_R, KEY_S, KEY_T,
        KEY_U, KEY_V, KEY_W, KEY_X, KEY_Y, KEY_Z,
        [0x1E] = KEY_1, KEY_2, KEY_3, KEY_4, KEY_5, KEY_6, KEY_7, KEY_8, KEY_9, KEY_0,
        [0x28] = KEY_ENTER, KEY_ESCAPE, KEY_BACKSPACE, KEY_TAB, KEY_SPACE,
        KEY_MINUS, KEY_EQUAL, KEY_LEFT_BRACKET, KEY_RIGHT_BRACKET, KEY_BACKSLASH,
        [0x32] = KEY_BACKSLASH,         /* "Non-US #": ISO, left of Enter */
        KEY_SEMICOLON, KEY_APOSTROPHE, KEY_GRAVE, KEY_COMMA, KEY_PERIOD, KEY_SLASH,
        [0x39] = KEY_CAPS_LOCK,
        KEY_F1, KEY_F2, KEY_F3, KEY_F4, KEY_F5, KEY_F6,
        KEY_F7, KEY_F8, KEY_F9, KEY_F10, KEY_F11, KEY_F12,
        [0x46] = KEY_PRINT_SCREEN, KEY_SCROLL_LOCK, KEY_PAUSE,
        KEY_INSERT, KEY_HOME, KEY_PAGE_UP, KEY_DELETE, KEY_END, KEY_PAGE_DOWN,
        KEY_RIGHT, KEY_LEFT, KEY_DOWN, KEY_UP,
        [0x53] = KEY_NUM_LOCK, KEY_KP_SLASH, KEY_KP_STAR, KEY_KP_MINUS, KEY_KP_PLUS,
        KEY_KP_ENTER, KEY_KP_1, KEY_KP_2, KEY_KP_3, KEY_KP_4, KEY_KP_5,
        KEY_KP_6, KEY_KP_7, KEY_KP_8, KEY_KP_9, KEY_KP_0, KEY_KP_PERIOD,
        [0x64] = KEY_102ND, KEY_MENU,
    };
    static const uint16_t modifiers[8] = {
        KEY_LEFT_CTRL, KEY_LEFT_SHIFT, KEY_LEFT_ALT, KEY_LEFT_SUPER,
        KEY_RIGHT_CTRL, KEY_RIGHT_SHIFT, KEY_RIGHT_ALT, KEY_RIGHT_SUPER,
    };
    if (usage < sizeof table / sizeof table[0])
        return table[usage];
    if (usage >= 0xE0 && usage <= 0xE7)
        return modifiers[usage - 0xE0];
    return KEY_NONE;
}

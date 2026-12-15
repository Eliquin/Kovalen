/*
 * mouse_parser.c - the PS/2 mouse's packet parser and its reset watch:
 * bytes in, packets (and "the mouse was reset") out. No hardware, no
 * locks, no clock of its own - the time comes with each byte - so the
 * kernel tests and the host fuzzer (tools/fuzz/drivers) run it as it is.
 * What the bytes mean, how the parser stays in step and how a reset is
 * told from a packet: mouse.c, at the top.
 */
#include "drivers/mouse.h"
#include "drivers/ps2.h"
#include "abi/input.h"


/* ---------------------------------------------------------- parser -- */

void mouse_parser_init(struct mouse_parser *p, uint8_t id)
{
    p->count = 0;
    p->id = id;
    p->size = (id == MOUSE_ID_WHEEL || id == MOUSE_ID_5BUTTONS) ? 4 : 3;
    p->last_byte_ms = 0;
    p->resyncs = 0;
}

bool mouse_parser_feed(struct mouse_parser *p, uint8_t byte, uint64_t now_ms,
                       struct mouse_packet *out)
{
    if (p->count > 0 && now_ms - p->last_byte_ms > MOUSE_PACKET_GAP_MS) {
        p->count = 0;                   /* a stale half packet */
        p->resyncs++;
    }
    p->last_byte_ms = now_ms;

    if (p->count == 0 && (byte & 0x08) == 0) {
        p->resyncs++;                   /* can't be a first byte */
        return false;
    }
    p->bytes[p->count++] = byte;
    if (p->count < p->size)
        return false;
    p->count = 0;

    uint8_t flags = p->bytes[0];
    if (flags & 0xC0)
        return false;                   /* overflow: movement is garbage */

    /* 9-bit two's complement: the sign is in byte 0. */
    int32_t dx = p->bytes[1] - ((flags & 0x10) ? 256 : 0);
    int32_t dy = p->bytes[2] - ((flags & 0x20) ? 256 : 0);
    uint32_t buttons = 0;
    if (flags & 0x01) buttons |= BUTTON_LEFT;
    if (flags & 0x02) buttons |= BUTTON_RIGHT;
    if (flags & 0x04) buttons |= BUTTON_MIDDLE;

    /* The wheel byte counts DOWNWARD scrolling as positive; we report
     * "up" as positive (like most systems), hence the minus signs. */
    int32_t wheel = 0;
    if (p->id == MOUSE_ID_WHEEL) {
        wheel = -(int32_t)(int8_t)p->bytes[3];
    } else if (p->id == MOUSE_ID_5BUTTONS) {
        int32_t z = p->bytes[3] & 0x0F;
        if (z & 0x08)
            z -= 16;                    /* 4-bit two's complement */
        wheel = -z;
        if (p->bytes[3] & 0x10) buttons |= BUTTON_BACK;
        if (p->bytes[3] & 0x20) buttons |= BUTTON_FORWARD;
    }

    out->dx = dx;
    out->dy = dy;
    out->wheel = wheel;
    out->buttons = buttons;
    return true;
}

/* ------------------------------------------- WAS THE MOUSE RESET? -- */

void mouse_reset_watch_byte(struct mouse_reset_watch *w, uint8_t byte, uint8_t count_before,
                            uint64_t now_ms)
{
    w->bytes++;
    if (w->state == RESET_SUSPECT) {
        w->state = RESET_NONE;          /* a third byte: a real packet */
        return;
    }
    if (count_before == 0 && byte == PS2_SELF_TEST_PASSED) {
        w->state = RESET_SAW_AA;
    } else if (w->state == RESET_SAW_AA && count_before == 1 && byte == 0x00) {
        w->state = RESET_SUSPECT;
        w->suspect_ms = now_ms;
        w->suspect_bytes = w->bytes;
    } else {
        w->state = RESET_NONE;
    }
}

bool mouse_reset_watch_decide(struct mouse_reset_watch *w, uint64_t now_ms)
{
    if (w->state != RESET_SUSPECT || w->bytes != w->suspect_bytes ||
        now_ms - w->suspect_ms < MOUSE_RESET_SILENCE_MS)
        return false;
    w->state = RESET_NONE;
    return true;
}

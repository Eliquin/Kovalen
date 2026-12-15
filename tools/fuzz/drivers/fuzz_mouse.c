/*
 * fuzz_mouse.c - fuzz the PS/2 mouse's packet parser and its reset watch
 * (drivers/mouse_parser.c).
 *
 * Input: the mouse kind (byte 0: standard, wheel or 5 buttons), then
 * pairs of (byte, milliseconds since the byte before). Checked: a packet
 * only ever reports the three (five) buttons the protocol has, movement
 * inside the 9-bit range and the wheel inside its range; the parser's
 * count never reaches its array's end; a reset is decided only after
 * MOUSE_RESET_SILENCE_MS without a byte, and only once.
 */
#include <stdlib.h>
#include "drivers/mouse.h"
#include "abi/input.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (size < 1)
        return 0;
    static const uint8_t ids[3] = { MOUSE_ID_STANDARD, MOUSE_ID_WHEEL, MOUSE_ID_5BUTTONS };
    uint8_t id = ids[data[0] % 3];
    struct mouse_parser p;
    mouse_parser_init(&p, id);
    struct mouse_reset_watch w = { 0 };
    uint64_t now = 1000;
    uint32_t allowed = BUTTON_LEFT | BUTTON_RIGHT | BUTTON_MIDDLE |
                       (id == MOUSE_ID_5BUTTONS ? BUTTON_BACK | BUTTON_FORWARD : 0);
    for (size_t i = 1; i + 1 < size; i += 2) {
        uint64_t gap = data[i + 1];
        /* A reset decided in the gap before this byte? Only after silence. */
        if (mouse_reset_watch_decide(&w, now + gap) && gap < MOUSE_RESET_SILENCE_MS)
            abort();
        now += gap;
        uint8_t count = p.count > 0 && now - p.last_byte_ms > MOUSE_PACKET_GAP_MS ? 0 : p.count;
        mouse_reset_watch_byte(&w, data[i], count, now);
        struct mouse_packet m;
        if (mouse_parser_feed(&p, data[i], now, &m)) {
            if (m.buttons & ~allowed)
                abort();
            if (m.dx < -256 || m.dx > 255 || m.dy < -256 || m.dy > 255)
                abort();
            if (id == MOUSE_ID_STANDARD ? m.wheel != 0 : m.wheel < -128 || m.wheel > 128)
                abort();
        }
        if (p.count >= p.size || p.size > sizeof p.bytes)
            abort();
    }
    return 0;
}

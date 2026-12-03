/*
 * mouse.c - the PS/2 mouse.
 *
 * WHAT A PS/2 MOUSE SENDS
 * Whenever it moves or a button changes, a "packet" of 3 bytes:
 *
 *   byte 0   bit 0 left button     bit 4 X is negative (9th bit of X)
 *            bit 1 right button    bit 5 Y is negative (9th bit of Y)
 *            bit 2 middle button   bit 6 X overflowed (moved too far)
 *            bit 3 ALWAYS 1        bit 7 Y overflowed
 *   byte 1   X movement (low 8 bits; with bit 4 above: -256..255)
 *   byte 2   Y movement (+ = UP, the opposite of screen coordinates)
 *
 * A mouse with a scroll wheel adds a 4th byte, but only after a secret
 * knock: set the sample rate to 200, 100, 80 and ask for the device ID -
 * a plain mouse says 0, a wheel mouse ("IntelliMouse") says 3. Knocking
 * again with 200, 200, 80 unlocks the 5-button mode (ID 4), where the 4th
 * byte holds the wheel in its low 4 bits and buttons 4 and 5 in bits 4-5.
 *
 * STAYING IN STEP
 * Nothing in the bytes says "a packet starts here". If one byte is lost
 * (or we start listening mid-packet), every later packet would be read
 * shifted by one - the pointer would jump around wildly. Two defences:
 *   - bit 3 of byte 0 is always 1: a "first byte" without it is not one,
 *     so we skip bytes until we find a plausible start;
 *   - a packet's bytes arrive within a millisecond or so. If more than
 *     40 ms pass in the middle of a packet, we start over.
 * Packets with an overflow bit are dropped (their movement is garbage).
 *
 * IN VMWARE (and QEMU), the mouse can work in ABSOLUTE mode instead
 * (vmmouse.c): the pointer then follows the host's mouse exactly and you
 * don't have to "click into" the VM window. The PS/2 packets keep coming,
 * as wake-up calls only; the positions are fetched from VMware.
 */
#include "drivers/mouse.h"
#include "drivers/vmmouse.h"
#include "drivers/ps2.h"
#include "drivers/timer.h"
#include "input/input.h"
#include "lib/kprintf.h"
#include "lib/klog.h"

#define CMD_SET_RESOLUTION   0xE8
#define CMD_SET_SCALING_1_1  0xE6
#define CMD_GET_ID           0xF2
#define CMD_SET_SAMPLE_RATE  0xF3
#define CMD_ENABLE_REPORTING 0xF4
#define CMD_SET_DEFAULTS     0xF6
#define CMD_RESET            0xFF

#define RESOLUTION_8_PER_MM  3
#define PACKET_GAP_MS        40

static int device_id = -1;
static struct mouse_parser parser;

/* Reconnect detection: a mouse that was reset (unplugged, or by the VM)
 * sends 0xAA 0x00 and then sits silent until told to report again. */
static bool saw_reset_byte;
static bool expect_ack;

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
    if (p->count > 0 && now_ms - p->last_byte_ms > PACKET_GAP_MS) {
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

/* --------------------------------------------------------- driver -- */

/* Every byte the mouse sends (interrupt context). */
static void mouse_byte(uint8_t byte)
{
    if (expect_ack && byte == PS2_ACK) {
        expect_ack = false;
        return;
    }

    /* 0xAA 0x00 at a packet boundary: the mouse was reset. It is now a
     * plain 3-byte mouse with reporting off. Turn reporting back on. */
    if (parser.count == 0 && !saw_reset_byte && byte == PS2_SELF_TEST_PASSED) {
        saw_reset_byte = true;
        return;
    }
    if (saw_reset_byte) {
        saw_reset_byte = false;
        if (byte == 0x00) {
            device_id = MOUSE_ID_STANDARD;
            mouse_parser_init(&parser, MOUSE_ID_STANDARD);
            input_devices_remove(INPUT_DEVICE_WHEEL | INPUT_DEVICE_5BUTTONS);
            expect_ack = true;
            ps2_send_async(PS2_MOUSE, CMD_ENABLE_REPORTING);
            klog_info("Mouse was reset; it works again (without the wheel)");
            return;
        }
        /* It was a real packet's first byte after all. */
        struct mouse_packet ignored;
        mouse_parser_feed(&parser, PS2_SELF_TEST_PASSED, timer_uptime_ms(), &ignored);
    }

    if (vmmouse_active()) {
        /* The PS/2 bytes are only a doorbell. Keep the parser in step
         * anyway, in case VMware switches us back to relative mode. */
        struct mouse_packet ignored;
        mouse_parser_feed(&parser, byte, timer_uptime_ms(), &ignored);
        vmmouse_poll();
        return;
    }

    struct mouse_packet packet;
    if (mouse_parser_feed(&parser, byte, timer_uptime_ms(), &packet))
        input_report_motion(packet.dx, -packet.dy, packet.wheel, 0, packet.buttons);
}

static bool set_rate(uint8_t rate)
{
    return ps2_command_arg(PS2_MOUSE, CMD_SET_SAMPLE_RATE, rate) == 0;
}

static int read_id(void)
{
    if (ps2_command(PS2_MOUSE, CMD_GET_ID) < 0)
        return -1;
    return ps2_receive(PS2_MOUSE, 100);
}

bool mouse_init(void)
{
    if (!ps2_port_exists(PS2_MOUSE))
        return false;
    ps2_port_enable(PS2_MOUSE, true);

    /* Reset: ACK, then 0xAA (self test passed), then its ID (0). */
    bool ok = ps2_command(PS2_MOUSE, CMD_RESET) == 0 &&
              ps2_receive(PS2_MOUSE, 1000) == PS2_SELF_TEST_PASSED;
    if (ok)
        (void)ps2_receive(PS2_MOUSE, 200);
    if (!ok) {
        ps2_port_enable(PS2_MOUSE, false);
        klog_info("PS/2 mouse: none");
        return false;
    }

    /* The secret knocks (see the top of the file). */
    int id = MOUSE_ID_STANDARD;
    if (set_rate(200) && set_rate(100) && set_rate(80) && read_id() == MOUSE_ID_WHEEL) {
        id = MOUSE_ID_WHEEL;
        if (set_rate(200) && set_rate(200) && set_rate(80) &&
            read_id() == MOUSE_ID_5BUTTONS)
            id = MOUSE_ID_5BUTTONS;
    }

    /* 100 reports per second, 8 counts per mm, no acceleration. */
    set_rate(100);
    ps2_command_arg(PS2_MOUSE, CMD_SET_RESOLUTION, RESOLUTION_8_PER_MM);
    ps2_command(PS2_MOUSE, CMD_SET_SCALING_1_1);

    device_id = id;
    mouse_parser_init(&parser, (uint8_t)id);
    uint32_t devices = INPUT_DEVICE_MOUSE;
    if (id >= MOUSE_ID_WHEEL)
        devices |= INPUT_DEVICE_WHEEL;
    if (id == MOUSE_ID_5BUTTONS)
        devices |= INPUT_DEVICE_5BUTTONS;
    input_devices_add(devices);

    /* VMware's absolute pointer, if there is one. */
    vmmouse_enable();

    if (ps2_command(PS2_MOUSE, CMD_ENABLE_REPORTING) < 0)
        klog_warn("PS/2 mouse: could not switch reporting on");
    ps2_port_enable(PS2_MOUSE, false);      /* ps2_start turns it back on */
    ps2_set_handler(PS2_MOUSE, mouse_byte);
    return true;
}

int mouse_device_id(void)
{
    return device_id;
}

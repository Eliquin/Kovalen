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
 * shifted by one - the pointer would jump around wildly, and a movement
 * byte read as a first byte clicks buttons nobody pressed. Two defences:
 *   - bit 3 of byte 0 is always 1: a "first byte" without it is not one,
 *     so we skip bytes until we find a plausible start;
 *   - TIMING. A byte takes about 1.1 ms on the wire (11 bits at 10 kHz)
 *     and a packet's bytes follow each other at once, while packets come
 *     every 10 ms (100 reports a second, set below): about 6.7 ms of
 *     silence between two 3-byte packets. So a gap of more than
 *     MOUSE_PACKET_GAP_MS (5 ms) in the middle of a packet means the packet
 *     lost a byte: its start is thrown away and the byte after the gap
 *     starts afresh - in step again at the very next packet. (QEMU
 *     delivers a packet's bytes back to back, so the rule holds there
 *     too; a machine that keeps interrupts off for more than 5 ms in the
 *     middle of a packet only costs that packet.)
 * Packets with an overflow bit are dropped (their movement is garbage).
 *
 * WAS THE MOUSE RESET? A mouse that was reset (unplugged, or by the VM)
 * sends 0xAA 0x00 and then stays silent until told to report again. But
 * 0xAA, 0x00 can also start a real packet (0xAA: bit 3 set, right button,
 * Y negative and overflowed). The difference is the silence: a real
 * packet's third byte follows within milliseconds. So 0xAA 0x00 at a
 * packet's start only marks a SUSPECT; the mouse's thread waits
 * MOUSE_RESET_SILENCE_MS, and only if no byte came meanwhile is it a reset (the
 * driver then switches reporting on again, as a plain 3-byte mouse).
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
#include "sched/thread.h"
#include "sched/wait.h"
#include "sync/spinlock.h"
#include "lib/kprintf.h"
#include "lib/klog.h"
#include "lib/string.h"

#define CMD_SET_RESOLUTION   0xE8
#define CMD_SET_SCALING_1_1  0xE6
#define CMD_GET_ID           0xF2
#define CMD_SET_SAMPLE_RATE  0xF3
#define CMD_ENABLE_REPORTING 0xF4
#define CMD_SET_DEFAULTS     0xF6
#define CMD_RESET            0xFF

#define RESOLUTION_8_PER_MM  3

static int device_id = -1;
static struct mouse_parser parser;
static bool expect_ack;

/* WAS THE MOUSE RESET: the interrupt handler marks a suspect; the mouse's
 * thread decides after MOUSE_RESET_SILENCE_MS. Under mouse_lock (the handler
 * runs with interrupts off already). */
static struct spinlock mouse_lock = SPINLOCK_INIT("mouse");
static struct wait_queue reset_queue = WAIT_QUEUE_INIT(reset_queue, "mouse reset");
static struct mouse_reset_watch reset_watch;
static uint64_t resets_seen;

/* --------------------------------------------------------- driver -- */

/* Every byte the mouse sends (interrupt context). */
static void mouse_byte(uint8_t byte)
{
    spin_lock(&mouse_lock);             /* interrupts are off already */
    if (expect_ack && byte == PS2_ACK) {
        expect_ack = false;
        spin_unlock(&mouse_lock);
        return;
    }
    uint64_t now = timer_uptime_ms();
    /* The byte is a packet's as always; it may also make (or clear) a
     * suspected reset, which the thread decides on. After a gap the
     * parser starts afresh, so the byte is a packet's start then. */
    uint8_t count = parser.count > 0 && now - parser.last_byte_ms > MOUSE_PACKET_GAP_MS ? 0
                                                                                  : parser.count;
    mouse_reset_watch_byte(&reset_watch, byte, count, now);
    bool suspect = reset_watch.state == RESET_SUSPECT;

    struct mouse_packet packet;
    bool complete = mouse_parser_feed(&parser, byte, now, &packet);
    spin_unlock(&mouse_lock);
    if (suspect)
        wait_queue_wake_all(&reset_queue);

    if (vmmouse_active()) {
        /* The PS/2 bytes are only a doorbell (the parser is kept in step
         * anyway, in case VMware switches us back to relative mode). */
        vmmouse_poll();
        return;
    }
    if (complete)
        input_report_motion(packet.dx, -packet.dy, packet.wheel, 0, packet.buttons);
}

/* The mouse's thread: decides on suspected resets (WAS THE MOUSE RESET?).
 * Asleep unless 0xAA 0x00 started a packet. */
static int reset_thread(void *unused)
{
    (void)unused;
    for (;;) {
        uint64_t flags = spin_lock_irqsave(&mouse_lock);
        /* Idle (K509): asleep until 0xAA 0x00 comes, which may be never;
         * the watchdog's hung-thread check must leave it out. */
        while (reset_watch.state != RESET_SUSPECT)
            wait_queue_wait_idle(&reset_queue, &mouse_lock, WAIT_FOREVER);
        spin_unlock_irqrestore(&mouse_lock, flags);
        thread_sleep_ms(MOUSE_RESET_SILENCE_MS + 2);
        flags = spin_lock_irqsave(&mouse_lock);
        bool reset = mouse_reset_watch_decide(&reset_watch, timer_uptime_ms());
        if (reset) {
            /* It is now a plain 3-byte mouse with reporting off. */
            device_id = MOUSE_ID_STANDARD;
            mouse_parser_init(&parser, MOUSE_ID_STANDARD);
            expect_ack = true;
            resets_seen++;
        }
        spin_unlock_irqrestore(&mouse_lock, flags);
        if (reset) {
            input_devices_remove(INPUT_DEVICE_WHEEL | INPUT_DEVICE_5BUTTONS);
            ps2_send_async(PS2_MOUSE, CMD_ENABLE_REPORTING);
            klog_info("Mouse was reset; it works again (without the wheel)");
        }
    }
    return 0;
}

void mouse_test_restore(int id)
{
    uint64_t flags = spin_lock_irqsave(&mouse_lock);
    device_id = id;
    mouse_parser_init(&parser, (uint8_t)id);
    memset(&reset_watch, 0, sizeof reset_watch);
    expect_ack = false;
    spin_unlock_irqrestore(&mouse_lock, flags);
    uint32_t devices = INPUT_DEVICE_MOUSE;
    if (id >= MOUSE_ID_WHEEL)
        devices |= INPUT_DEVICE_WHEEL;
    if (id == MOUSE_ID_5BUTTONS)
        devices |= INPUT_DEVICE_5BUTTONS;
    input_devices_add(devices);
}

uint64_t mouse_resets_seen(void)
{
    return __atomic_load_n(&resets_seen, __ATOMIC_RELAXED);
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
    memset(&reset_watch, 0, sizeof reset_watch);
    struct thread *t = thread_create("mouse", reset_thread, NULL);
    if (t != NULL)
        thread_detach(t);
    else
        klog_warn("PS/2 mouse: no thread to notice a reset; unplugging it may stop it");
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

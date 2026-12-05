/*
 * vmmouse.c - VMware's absolute pointer.
 *
 * THE PROBLEM IT SOLVES
 * A PS/2 mouse only reports MOVEMENT ("3 pixels left"). So VMware has to
 * capture your host mouse inside the VM window, and you need Ctrl+Alt to
 * get it back. With the absolute pointer, VMware instead tells the guest
 * WHERE the host pointer is over the VM window, as two numbers from 0 to
 * 65535. The pointer then glides in and out of the window like in any
 * other application. QEMU implements the same interface ("vmport").
 *
 * THE BACKDOOR
 * We talk to VMware through its "backdoor": an `in` instruction on I/O
 * port 0x5658 ("VX") with the magic number 0x564D5868 ("VMXh") in EAX,
 * a command number in ECX and an argument in EBX. On real hardware that
 * port is empty and reads all ones; inside VMware the hypervisor catches
 * the instruction and puts its answers in EAX, EBX, ECX and EDX.
 *
 * THE PROTOCOL (the same one Linux and the X.org vmmouse driver use)
 *   GETVERSION              -> EBX = magic if VMware is there
 *   ABSPOINTER_COMMAND      ENABLE, then REQUEST_ABSOLUTE
 *   ABSPOINTER_STATUS       -> low 16 bits: how many 32-bit words wait
 *   ABSPOINTER_DATA (4)     -> one update: EAX buttons/flags, EBX x,
 *                              ECX y, EDX wheel
 * Updates come in groups of 4 words. VMware also sends a dummy PS/2
 * packet for every update, which is what gets us an interrupt.
 *
 * If VMware ever reports an error, we switch the absolute mode off and
 * the plain PS/2 mouse takes over: degraded, but never dead.
 */
#include <stdint.h>
#include "drivers/vmmouse.h"
#include "arch/x86_64/cpu.h"
#include "input/input.h"
#include "lib/kprintf.h"
#include "lib/klog.h"

#define BACKDOOR_MAGIC          0x564D5868u
#define BACKDOOR_PORT           0x5658

#define CMD_GETVERSION          10
#define CMD_ABSPOINTER_DATA     39
#define CMD_ABSPOINTER_STATUS   40
#define CMD_ABSPOINTER_COMMAND  41
#define CMD_ABSPOINTER_RESTRICT 86

#define ABSPOINTER_ENABLE           0x45414552u
#define ABSPOINTER_DISABLE          0x000000F5u
#define ABSPOINTER_REQUEST_ABSOLUTE 0x53424152u
#define ABSPOINTER_RESTRICT_CPL0    0x01

#define STATUS_ERROR            0xFFFF0000u
#define VERSION_ID              0x3442554Au
#define PACKET_RELATIVE         0x00010000u
#define VM_LEFT_BUTTON          0x20
#define VM_RIGHT_BUTTON         0x10
#define VM_MIDDLE_BUTTON        0x08

#define ABSOLUTE_RANGE          0xFFFF
/* At most this many updates per interrupt, so a flood can't keep us in
 * the interrupt handler; the rest waits for the next doorbell. */
#define MAX_UPDATES_PER_POLL    16

struct backdoor_regs {
    uint32_t eax, ebx, ecx, edx;
};

static volatile bool active;

static struct backdoor_regs backdoor(uint32_t command, uint32_t argument)
{
    struct backdoor_regs r = {
        .eax = BACKDOOR_MAGIC, .ebx = argument, .ecx = command, .edx = BACKDOOR_PORT,
    };
    uint32_t esi = 0, edi = 0;          /* some commands use these too */
    __asm__ volatile ("inl %%dx, %%eax"
                      : "+a"(r.eax), "+b"(r.ebx), "+c"(r.ecx), "+d"(r.edx),
                        "+S"(esi), "+D"(edi)
                      :
                      : "memory");
    return r;
}

/* Are we in a VM at all? CPUID leaf 1, ECX bit 31 is the "hypervisor
 * present" bit. On real hardware we don't poke unknown I/O ports. */
static bool in_virtual_machine(void)
{
    uint32_t eax, ebx, ecx, edx;
    cpuid(1, &eax, &ebx, &ecx, &edx);
    return (ecx >> 31) & 1;
}

bool vmmouse_enable(void)
{
    if (!in_virtual_machine())
        return false;
    struct backdoor_regs r = backdoor(CMD_GETVERSION, 0);
    if (r.ebx != BACKDOOR_MAGIC || r.eax == 0xFFFFFFFFu)
        return false;                   /* not VMware (or vmport is off) */

    backdoor(CMD_ABSPOINTER_COMMAND, ABSPOINTER_ENABLE);
    r = backdoor(CMD_ABSPOINTER_STATUS, 0);
    if ((r.eax & STATUS_ERROR) == STATUS_ERROR || (r.eax & 0xFFFF) == 0) {
        klog_info("VMware pointer: not available");
        return false;
    }
    /* After ENABLE, VMware queues one word: its version. */
    r = backdoor(CMD_ABSPOINTER_DATA, 1);
    if (r.eax != VERSION_ID) {
        klog_warn("VMware pointer: unknown version %x", r.eax);
        backdoor(CMD_ABSPOINTER_COMMAND, ABSPOINTER_DISABLE);
        return false;
    }
    /* Only the kernel may read the pointer (not user programs, should
     * they ever get I/O port access), then switch to absolute mode. */
    backdoor(CMD_ABSPOINTER_RESTRICT, ABSPOINTER_RESTRICT_CPL0);
    backdoor(CMD_ABSPOINTER_COMMAND, ABSPOINTER_REQUEST_ABSOLUTE);
    active = true;
    input_devices_add(INPUT_DEVICE_ABSOLUTE);
    return true;
}

bool vmmouse_active(void)
{
    return active;
}

void vmmouse_disable(void)
{
    if (!active)
        return;
    active = false;
    backdoor(CMD_ABSPOINTER_COMMAND, ABSPOINTER_DISABLE);
    input_devices_remove(INPUT_DEVICE_ABSOLUTE);
}

void vmmouse_poll(void)
{
    for (int i = 0; active && i < MAX_UPDATES_PER_POLL; i++) {
        struct backdoor_regs r = backdoor(CMD_ABSPOINTER_STATUS, 0);
        if ((r.eax & STATUS_ERROR) == STATUS_ERROR) {
            vmmouse_disable();
            klog_warn("VMware pointer failed; using the plain PS/2 mouse");
            return;
        }
        uint32_t queued = r.eax & 0xFFFF;
        if (queued == 0)
            return;
        if (queued % 4 != 0) {
            /* Out of step with VMware: we can't trust what follows. */
            vmmouse_disable();
            klog_warn("VMware pointer out of step; using the plain PS/2 mouse");
            return;
        }
        r = backdoor(CMD_ABSPOINTER_DATA, 4);
        uint32_t buttons = 0;
        if (r.eax & VM_LEFT_BUTTON)   buttons |= BUTTON_LEFT;
        if (r.eax & VM_RIGHT_BUTTON)  buttons |= BUTTON_RIGHT;
        if (r.eax & VM_MIDDLE_BUTTON) buttons |= BUTTON_MIDDLE;
        /* The wheel: a signed byte, + = down. We use + = up. */
        int32_t wheel = -(int32_t)(int8_t)(uint8_t)r.edx;
        if (r.eax & PACKET_RELATIVE) {
            /* Up is negative for VMware. Negated through 64 bits: the
             * hypervisor's value can be INT32_MIN, whose negation does
             * not fit (and is undefined in C). */
            int64_t dy = -(int64_t)(int32_t)r.ecx;
            input_report_motion((int32_t)r.ebx, dy > INT32_MAX ? INT32_MAX : (int32_t)dy,
                                wheel, 0, buttons);
        } else {
            input_report_position(r.ebx, r.ecx, ABSOLUTE_RANGE, wheel, buttons);
        }
    }
}

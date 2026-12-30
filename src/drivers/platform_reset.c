/*
 * platform_reset.c - reset the machine (platform_reset.h, K1052).
 *
 * WHY ONE CHAIN
 * Before K1052 there were two resets: the shell's restart, which tried
 * four ways, and the HPET NMI watchdog's, which called only the FADT's
 * reset register - and on firmware that gives none (or gives one in
 * memory space, or does not flag it) did nothing at all, after printing
 * "resetting the machine". A release machine that the watchdog judged
 * stuck then stayed stuck. Now both use this chain.
 *
 * THE WAYS, most standard first; each is tried only if the one before
 * returned (the machine is still running):
 *  1. the ACPI reset register from the FADT (ACPI 6.x, 4.8.3.6; what
 *     modern firmware and VMware advertise; usually port 0xCF9);
 *  2. the keyboard controller pulsing the CPU's reset line: command 0xFE
 *     on port 0x64, after waiting (bounded) for its input buffer to be
 *     empty. It works on almost every PC and virtual machine, but
 *     machines without an 8042 ignore it;
 *  3. the chipset's reset control register, port 0xCF9: 0x02 selects a
 *     hard reset, then 0x06 also sets "go" (Intel PCH datasheets, "Reset
 *     Control Register");
 *  4. a TRIPLE FAULT: an empty interrupt table, then an exception. The
 *     CPU cannot report the fault, nor the fault while reporting it, and
 *     shuts down - which every board turns into a reset.
 * The order is the one Linux's x86 reboot code uses by default (ACPI,
 * keyboard controller, 0xCF9, triple fault; arch/x86/kernel/reboot.c,
 * read for the behaviour only).
 *
 * NMI-SAFE: the HPET watchdog calls this from its NMI handler, where any
 * lock could be held by the code it interrupted. So: no locks, no
 * logging (the caller writes its line with serial_putc), no allocation;
 * the FADT's register is read from acpi.c's static copy.
 */
#include "drivers/platform_reset.h"
#include "drivers/acpi.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/io.h"

#define KBC_STATUS      0x64
#define KBC_INPUT_FULL  0x02
#define KBC_RESET       0xFE
#define CF9             0xCF9
#define CF9_HARD        0x02
#define CF9_GO          0x04
#define SETTLE_LOOPS    10000000u       /* tens of ms: a reset takes effect in µs */
#define KBC_WAIT_READS  100000          /* ~0.1 s of port reads, then send anyway */

void platform_reset_steps(const struct platform_reset_io *io, uint16_t reset_port,
                          uint8_t reset_value)
{
    /* 1. The FADT's register. */
    if (reset_port != 0) {
        io->out8(reset_port, reset_value);
        io->pause(SETTLE_LOOPS);
    }
    /* 2. The keyboard controller. A machine without one reads 0xFF (the
     * "full" bit set for ever): the wait is bounded. */
    for (int i = 0; i < KBC_WAIT_READS && (io->in8(KBC_STATUS) & KBC_INPUT_FULL); i++)
        ;
    io->out8(KBC_STATUS, KBC_RESET);
    io->pause(SETTLE_LOOPS);
    /* 3. The chipset's reset port. */
    io->out8(CF9, CF9_HARD);
    io->pause(1000);
    io->out8(CF9, CF9_HARD | CF9_GO);
    io->pause(SETTLE_LOOPS);
    /* 4. A triple fault. */
    io->triple_fault();
}

static void real_out8(uint16_t port, uint8_t value)
{
    outb(port, value);
}

static uint8_t real_in8(uint16_t port)
{
    return inb(port);
}

static void real_pause(uint32_t loops)
{
    for (volatile uint32_t i = 0; i < loops; i++)
        ;
}

static void real_triple_fault(void)
{
    static const struct __attribute__((packed)) {
        uint16_t limit;
        uint64_t base;
    } no_idt = { 0, 0 };
    __asm__ volatile ("lidt %0; int3" :: "m"(no_idt) : "memory");
}

_Noreturn void platform_reset_now(void)
{
    interrupts_disable();
    static const struct platform_reset_io io = {
        real_out8, real_in8, real_pause, real_triple_fault,
    };
    uint16_t port = 0;
    uint8_t value = 0;
    if (!acpi_reset_register(&port, &value))
        port = 0;
    platform_reset_steps(&io, port, value);
    for (;;)
        cpu_halt();
}

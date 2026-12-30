/*
 * platform_reset.h - reset the machine, by every way a PC offers, in one
 * place (K1052). shell/power.c's restart and the HPET NMI watchdog's
 * reset (sensors/hpet_nmi.c) both use it. platform_reset.c explains the
 * chain.
 */
#ifndef DRIVERS_PLATFORM_RESET_H
#define DRIVERS_PLATFORM_RESET_H

#include <stdint.h>

/*
 * Reset now: the FADT's reset register (if the firmware gives one in I/O
 * space), the keyboard controller, the chipset's reset port 0xCF9, and
 * last a triple fault - each tried only if the one before did not reset.
 * Never returns. Safe in an NMI and with interrupts off: no locks, no
 * memory allocated, nothing but port I/O and busy waits. Save data
 * first (power.c does; the watchdog cannot).
 */
_Noreturn void platform_reset_now(void);

/* ---- the chain itself, with its I/O handed in (for the tests) ---------- */

struct platform_reset_io {
    void    (*out8)(uint16_t port, uint8_t value);
    uint8_t (*in8)(uint16_t port);
    void    (*pause)(uint32_t loops);       /* a busy wait of about `loops` */
    void    (*triple_fault)(void);          /* the last way; the real one
                                               never returns              */
};

/* Run the chain through `io`; reset_port 0: the FADT gives no reset
 * register (acpi_reset_register). Returns only if every step returned. */
void platform_reset_steps(const struct platform_reset_io *io, uint16_t reset_port,
                          uint8_t reset_value);

#endif

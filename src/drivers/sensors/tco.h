/*
 * tco.h - a READ-ONLY look at the chipset's TCO watchdog (PLAN.md K371,
 * option 3A of the boot watchdog; G6). Nothing is written: the TCO timer
 * is not armed, fed, unlocked or stopped - the owner's rule for this
 * step. What is read is logged once at boot, so the Legion's log says
 * whether the hardware watchdog could be used later:
 *
 *   Intel PCHs from the 100 series on keep the TCO registers' I/O base in
 *   the SMBus controller's configuration space (00:1F.4): TCOBASE (0x50,
 *   bits 15:5) and TCOCTL (0x54: bit 8 TCO_BASE_EN - the I/O range is
 *   decoded; bit 0 TCO_BASE_LOCK). In that I/O range (when decoded):
 *     TCO1_STS (0x04), TCO2_STS (0x06: bit 1 SECOND_TO_STS, "the last
 *     reset was the TCO timer's second timeout"), TCO1_CNT (0x08: bit 11
 *     TCO_TMR_HALT, bit 12 TCO_LOCK, bit 0 NO_REBOOT on Cannon Lake and
 *     later PCHs - the Legion's Comet Lake PCH-H among them; Linux's
 *     iTCO_wdt, version 6, read for the layout), TCO_TMR (0x12, the
 *     timeout in 0.6 s units).
 * Reading these changes nothing (none is read-to-clear).
 */
#ifndef DRIVERS_SENSORS_TCO_H
#define DRIVERS_SENSORS_TCO_H

#include <stdint.h>
#include <stdbool.h>

struct tco_state {
    bool     smbus_found;       /* an Intel SMBus controller at 00:1F.4      */
    bool     decoded;           /* TCO_BASE_EN: its I/O range is decoded     */
    bool     base_locked;       /* TCO_BASE_LOCK                             */
    uint16_t base;              /* the I/O base (0: none)                    */
    uint16_t tco1_cnt, tco2_sts, tco1_sts, tco_tmr;
    bool     halted;            /* TCO_TMR_HALT: the timer does not count    */
    bool     locked;            /* TCO_LOCK                                  */
    bool     no_reboot;         /* NO_REBOOT: a timeout would not reset      */
    bool     last_reset_tco;    /* SECOND_TO_STS: the last reset was the TCO's */
    uint32_t timeout_ds;        /* TCO_TMR in tenths of a second             */
};

/* Decode the registers (pure, for the tests): `tcoctl` from 0x54 and
 * `tcobase` from 0x50 of the SMBus device, the four I/O registers. */
void tco_decode(uint32_t tcobase, uint32_t tcoctl, uint16_t tco1_cnt, uint16_t tco2_sts,
                uint16_t tco1_sts, uint16_t tco_tmr, struct tco_state *out);

/* Read it now (only reads) and say what it found in the log. */
void tco_probe(void);
/* The last tco_probe's answer. */
void tco_last(struct tco_state *out);

#endif

/*
 * acpi_test.c - the fallback power-off's PM1 control value (acpi.c,
 * K1070). The power-off itself can't be tested without ending the run;
 * what it writes can: SLP_TYP and SLP_EN go into the value read from the
 * register, every other bit kept (SCI_EN above all), the write-only ones
 * cleared. Before K1070 the write was SLP_TYP | SLP_EN alone, which
 * cleared SCI_EN mid-request.
 */
#include "test/ktest.h"
#include "drivers/acpi.h"

KTEST(acpi_power_off_keeps_the_pm1_control_bits_it_does_not_change)
{
    /* SCI_EN, BM_RLD, the ignored bit 9 and a reserved bit (3) set; the
     * write-only GBL_RLS and SLP_EN read as 1 (they read as anything);
     * an old sleep type 7. */
    uint16_t now = 0x0001 | 0x0002 | 0x0200 | 0x0008 | 0x0004 | 0x2000 | (7u << 10);

    /* First write: type 5, no SLP_EN; kept: 0x020B. */
    KCHECK_EQ(acpi_pm1_sleep_control(now, 5, false), (uint16_t)(0x020B | (5u << 10)));
    /* Second: the same with SLP_EN. */
    KCHECK_EQ(acpi_pm1_sleep_control(now, 5, true), (uint16_t)(0x020B | (5u << 10) | 0x2000));

    /* SCI_EN alone stays; type 0 clears the old type completely. */
    KCHECK_EQ(acpi_pm1_sleep_control(0x0001 | (7u << 10), 0, true), (uint16_t)(0x0001 | 0x2000));
    /* A type over 7 is cut to its three bits, never into SLP_EN. */
    KCHECK_EQ(acpi_pm1_sleep_control(0, 0xF, false), (uint16_t)(7u << 10));
    /* Reserved high bits 14-15 kept as read. */
    KCHECK_EQ(acpi_pm1_sleep_control(0xC001, 5, true), (uint16_t)(0xC001 | (5u << 10) | 0x2000));
}

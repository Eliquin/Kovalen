/*
 * platform_reset_test.c - the reset chain (platform_reset.c, K1052) with
 * its port I/O recorded instead of done: every way is reached, in order,
 * when the firmware gives no reset register - before K1052 the HPET NMI
 * watchdog's reset did nothing at all then.
 */
#include "test/ktest.h"
#include "drivers/platform_reset.h"
#include "lib/string.h"

#define WRITES_MAX 16

static struct {
    uint16_t port[WRITES_MAX];
    uint8_t  value[WRITES_MAX];
    unsigned writes;
    unsigned reads;
    bool     triple_fault;
    unsigned triple_fault_after;    /* writes before it */
    uint8_t  kbc_status;            /* what port 0x64 reads */
} seen;

static void rec_out8(uint16_t port, uint8_t value)
{
    if (seen.writes < WRITES_MAX) {
        seen.port[seen.writes] = port;
        seen.value[seen.writes] = value;
    }
    seen.writes++;
}

static uint8_t rec_in8(uint16_t port)
{
    seen.reads++;
    return port == 0x64 ? seen.kbc_status : 0xFF;
}

static void rec_pause(uint32_t loops)
{
    (void)loops;
}

static void rec_triple_fault(void)
{
    seen.triple_fault = true;
    seen.triple_fault_after = seen.writes;
}

static const struct platform_reset_io recorder = {
    rec_out8, rec_in8, rec_pause, rec_triple_fault,
};

KTEST(platform_reset_without_a_fadt_register_tries_every_other_way)
{
    memset(&seen, 0, sizeof seen);
    seen.kbc_status = 0xFF;             /* no 8042: its "full" bit never clears */
    platform_reset_steps(&recorder, 0, 0);
    KCHECK_EQ(seen.writes, 3u);
    KCHECK_EQ(seen.port[0], 0x64);      /* the keyboard controller */
    KCHECK_EQ(seen.value[0], 0xFE);
    KCHECK_EQ(seen.port[1], 0xCF9);     /* the chipset: hard reset, then go */
    KCHECK_EQ(seen.value[1], 0x02);
    KCHECK_EQ(seen.port[2], 0xCF9);
    KCHECK_EQ(seen.value[2], 0x06);
    KCHECK(seen.triple_fault);          /* and the last way */
    KCHECK_EQ(seen.triple_fault_after, 3u);
    KCHECK_EQ(seen.reads, 100000u);     /* the 8042 wait is bounded */
}

KTEST(platform_reset_starts_with_the_fadt_register)
{
    memset(&seen, 0, sizeof seen);
    seen.kbc_status = 0;                /* an 8042 that is ready */
    platform_reset_steps(&recorder, 0xCF9, 0x0E);
    KCHECK_EQ(seen.writes, 4u);
    KCHECK_EQ(seen.port[0], 0xCF9);     /* the FADT's port and value first */
    KCHECK_EQ(seen.value[0], 0x0E);
    KCHECK_EQ(seen.port[1], 0x64);
    KCHECK_EQ(seen.value[1], 0xFE);
    KCHECK_EQ(seen.reads, 1u);
    KCHECK(seen.triple_fault);
}

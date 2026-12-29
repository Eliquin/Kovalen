/*
 * mce_test.c - tests of arch/x86_64/mce.c (K873): CR4.MCE is on on every
 * CPU, the banks can be read (only read), and the #MC report says what
 * the registers say.
 */
#include <stdint.h>
#include "arch/x86_64/mce.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/percpu.h"
#include "arch/x86_64/smp.h"
#include "lib/string.h"
#include "test/ktest.h"

/* Every CPU that runs has CR4.MCE on - a machine check is a report, not a
 * silent reset - when the processor has machine checks (QEMU's has). */
KTEST(machine_checks_are_on_on_every_cpu)
{
    KCHECK(mce_supported());
    if (!mce_supported())
        return;
    uint64_t online = smp_active() ? smp_online_cpus() : 1ull << this_cpu_index();
    KCHECK((read_cr4() & CR4_MCE) != 0);
    KCHECK_EQ(mce_enabled_cpus() & online, online);
    for (uint32_t i = 0; i < 64; i++)
        if (online & (1ull << i)) {
            struct cpu *c = cpu_at(i);
            KCHECK(c != NULL);
            if (c != NULL)
                KCHECK((c->cr4 & CR4_MCE) != 0);        /* the CPU's own record */
        }
}

/* This CPU's banks read without a fault (QEMU emulates ten); a bank with
 * no error says nothing in the report. */
KTEST(machine_check_banks_are_read_and_quiet_ones_say_nothing)
{
    uint32_t banks = mce_bank_count();
    KCHECK(banks > 0 && banks <= MCE_MAX_BANKS);
    char line[200];
    for (uint32_t i = 0; i < banks; i++) {
        struct mce_bank b;
        mce_read_bank(i, &b);
        KCHECK(b.read);
        if (!(b.status & MCI_STATUS_VAL)) {
            KCHECK_EQ(mce_describe_bank(line, sizeof line, i, &b), 0u);
            KCHECK_EQ(line[0], '\0');
        }
    }
    struct mce_bank none;
    mce_read_bank(MCE_MAX_BANKS, &none);    /* past the end: nothing read */
    KCHECK(!none.read);
}

/* The report's text, from made-up registers. */
KTEST(machine_check_report_names_the_error_and_its_address)
{
    char t[200];
    mce_describe_global(t, sizeof t, 10, MCG_STATUS_MCIP | MCG_STATUS_EIPV);
    KCHECK(strstr(t, "MCG_STATUS=0x6") != NULL);
    KCHECK(strstr(t, "in progress") != NULL);
    KCHECK(strstr(t, "RIP is where it happened") != NULL);
    KCHECK(strstr(t, "can't be resumed") != NULL);
    KCHECK(strstr(t, "10 bank(s)") != NULL);
    KCHECK(strstr(t, "only read") != NULL);

    struct mce_bank b = {
        .status = MCI_STATUS_VAL | MCI_STATUS_UC | MCI_STATUS_EN | MCI_STATUS_PCC |
                  MCI_STATUS_ADDRV | (0x0123ull << 16) | 0x0150,
        .addr = 0x12345000, .misc = 0x99, .read = true,
    };
    KCHECK(mce_describe_bank(t, sizeof t, 3, &b) > 0);
    KCHECK(strstr(t, "bank 3") != NULL);
    KCHECK(strstr(t, "UNCORRECTED") != NULL);
    KCHECK(strstr(t, "processor context corrupt") != NULL);
    KCHECK(strstr(t, "error code 0x150") != NULL);
    KCHECK(strstr(t, "model 0x123") != NULL);
    KCHECK(strstr(t, "ADDR=0x12345000") != NULL);
    KCHECK(strstr(t, "MISC") == NULL);      /* MISCV clear: not shown */
    KCHECK(strstr(t, "not enabled") == NULL);

    b.status = MCI_STATUS_VAL | MCI_STATUS_OVER | MCI_STATUS_MISCV | 0x0001;
    KCHECK(mce_describe_bank(t, sizeof t, 0, &b) > 0);
    KCHECK(strstr(t, "corrected") != NULL);
    KCHECK(strstr(t, "UNCORRECTED") == NULL);
    KCHECK(strstr(t, "overflow") != NULL);
    KCHECK(strstr(t, "MISC=0x99") != NULL);
    KCHECK(strstr(t, "ADDR") == NULL);
    KCHECK(strstr(t, "not enabled") != NULL);

    char small[16];                         /* cut to fit, terminated */
    size_t n = mce_describe_bank(small, sizeof small, 0, &b);
    KCHECK_EQ(n, sizeof small - 1);
    KCHECK_EQ(strlen(small), sizeof small - 1);
}

/*
 * mce.c - machine checks (K873): CR4.MCE on every CPU, and the #MC
 * report. Read mce.h first: why only reads, and why CR4.MCE may be set
 * without touching the banks.
 */
#include "arch/x86_64/mce.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/percpu.h"
#include "drivers/sensors/sensors.h"
#include "lib/format.h"
#include "lib/klog.h"
#include "lib/kprintf.h"

static uint64_t enabled_cpus;   /* atomic: bit = CPU index */
static uint64_t firmware_cpus;  /* atomic: CR4.MCE was on before us */

bool mce_supported(void)
{
    uint32_t a, b, c, d;
    cpuid(1, &a, &b, &c, &d);
    return (d & (1u << 7)) && (d & (1u << 14));     /* MCE and MCA */
}

/* Returns whether the firmware had set it. */
static bool enable_here(void)
{
    uint64_t cr4 = read_cr4();
    bool had = (cr4 & CR4_MCE) != 0;
    if (!had)
        write_cr4(cr4 | CR4_MCE);
    this_cpu()->cr4 = read_cr4();
    uint32_t index = this_cpu_index();
    if (index < 64) {
        __atomic_or_fetch(&enabled_cpus, 1ull << index, __ATOMIC_RELAXED);
        if (had)
            __atomic_or_fetch(&firmware_cpus, 1ull << index, __ATOMIC_RELAXED);
    }
    return had;
}

void mce_init_boot(void)
{
    if (!mce_supported()) {
        klog_warn("CPU: no machine-check architecture: a hardware error resets the "
                  "machine without a report");
        return;
    }
    bool had = enable_here();
    klog_ok("Machine checks: on (CR4.MCE%s), %u bank(s); a hardware error is reported, "
            "the banks are only read", had ? ", already set by the firmware" : "",
            mce_bank_count());
}

void mce_init_cpu(void)
{
    if (mce_supported())
        enable_here();
}

uint64_t mce_enabled_cpus(void)
{
    return __atomic_load_n(&enabled_cpus, __ATOMIC_RELAXED);
}

uint64_t mce_firmware_enabled_cpus(void)
{
    return __atomic_load_n(&firmware_cpus, __ATOMIC_RELAXED);
}

uint32_t mce_bank_count(void)
{
    uint64_t cap;
    if (!mce_supported() || msr_read_safe(MSR_MCG_CAP, &cap) != 0)
        return 0;
    uint32_t n = (uint32_t)(cap & MCG_CAP_COUNT);
    return n < MCE_MAX_BANKS ? n : MCE_MAX_BANKS;
}

void mce_read_bank(uint32_t bank, struct mce_bank *out)
{
    out->status = out->addr = out->misc = 0;
    out->read = false;
    if (bank >= MCE_MAX_BANKS)
        return;
    uint32_t base = MSR_MC0_STATUS + 4 * bank;
    if (msr_read_safe(base, &out->status) != 0)
        return;
    out->read = true;
    if (!(out->status & MCI_STATUS_VAL))
        return;
    /* ADDR and MISC only when the status says they hold something: with
     * ADDRV/MISCV clear, a processor may not implement them (SDM 15.3.2.3,
     * 15.3.2.4) - a read could fault (msr_read_safe would catch it). */
    if ((out->status & MCI_STATUS_ADDRV) && msr_read_safe(base + 1, &out->addr) != 0)
        out->addr = 0;
    if ((out->status & MCI_STATUS_MISCV) && msr_read_safe(base + 2, &out->misc) != 0)
        out->misc = 0;
}

static size_t kept(size_t n, size_t size)
{
    return n < size ? n : (size > 0 ? size - 1 : 0);
}

size_t mce_describe_global(char *out, size_t size, uint64_t cap, uint64_t mcg_status)
{
    size_t n = ksnprintf(out, size,
                         "machine check: MCG_STATUS=%#lx (%s%s%s), %lu bank(s); %s",
                         mcg_status,
                         mcg_status & MCG_STATUS_MCIP ? "in progress" : "not in progress",
                         mcg_status & MCG_STATUS_EIPV ? ", RIP is where it happened" : "",
                         mcg_status & MCG_STATUS_RIPV ? ", RIP could resume"
                                                      : ", RIP can't be resumed",
                         (unsigned long)(cap & MCG_CAP_COUNT),
                         "the banks are left as they are (only read)");
    return kept(n, size);
}

size_t mce_describe_bank(char *out, size_t size, uint32_t bank, const struct mce_bank *b)
{
    if (size == 0)
        return 0;
    out[0] = '\0';
    if (!b->read || !(b->status & MCI_STATUS_VAL))
        return 0;
    uint64_t s = b->status;
    char addr[40] = "", misc[40] = "";
    if (s & MCI_STATUS_ADDRV)
        ksnprintf(addr, sizeof addr, ", ADDR=%#lx", b->addr);
    if (s & MCI_STATUS_MISCV)
        ksnprintf(misc, sizeof misc, ", MISC=%#lx", b->misc);
    size_t n = ksnprintf(out, size,
                         "  bank %u: STATUS=%#lx %s%s%s%s%s, error code %#lx, model %#lx%s%s",
                         bank, s, s & MCI_STATUS_UC ? "UNCORRECTED" : "corrected",
                         s & MCI_STATUS_PCC ? ", processor context corrupt" : "",
                         s & MCI_STATUS_OVER ? ", overflow (an earlier error lost)" : "",
                         s & MCI_STATUS_AR ? ", action required" : "",
                         s & MCI_STATUS_EN ? "" : ", not enabled",
                         s & 0xFFFF, (s >> 16) & 0xFFFF, addr, misc);
    return kept(n, size);
}

void mce_print_report(void)
{
    if (!mce_supported()) {
        kprintf_unlocked("  (no machine-check architecture: no error registers to read)\n");
        return;
    }
    char line[200];
    uint64_t cap = 0, status = 0;
    if (msr_read_safe(MSR_MCG_CAP, &cap) != 0 || msr_read_safe(MSR_MCG_STATUS, &status) != 0) {
        kprintf_unlocked("  (the machine-check registers could not be read)\n");
        return;
    }
    mce_describe_global(line, sizeof line, cap, status);
    kprintf_unlocked("  %s\n", line);
    uint32_t banks = mce_bank_count(), shown = 0;
    for (uint32_t i = 0; i < banks; i++) {
        struct mce_bank b;
        mce_read_bank(i, &b);
        if (mce_describe_bank(line, sizeof line, i, &b) > 0) {
            kprintf_unlocked("%s\n", line);
            shown++;
        }
    }
    if (shown == 0)
        kprintf_unlocked("  no bank of this CPU holds an error (another CPU's or the "
                         "package's may)\n");
}

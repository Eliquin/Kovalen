/*
 * cpu_power_test.c - the processor's power management (PLAN.md, K step
 * C). Every test's name starts with cpupm_ (make test-one KTEST=cpupm_).
 *
 *   - the MSR allowlist: every register but the three is refused, before
 *     anything is written; the fields are masked; a processor without
 *     HWP/EPP/EPB is refused; the #GP-safe write's exception table;
 *   - the profiles' arithmetic from HWP's capabilities;
 *   - the idle governor's choice, the prediction, the filter of states
 *     (hints against CPUID leaf 5, ARAT);
 *   - _OSC/_PDC and _CST on the test SSDT's fake processors
 *     (tests/acpi/ktest-ssdt.asl: \_SB.KCPU, KCP2, KCP3);
 *   - SYS_POWER_POLICY's profile operations, the HWINFO_POWER report;
 *   - the boot options idle=halt and nohwp, which a release build takes.
 */
#include "test/ktest.h"
#include "arch/x86_64/cpu_power.h"
#include "arch/x86_64/cpu_idle.h"
#include "arch/x86_64/cpu_info.h"
#include "arch/x86_64/probe.h"
#include "drivers/acpi/cstate.h"
#include "drivers/acpi/aml.h"
#include "proc/syscall_hwinfo.h"
#include "shell/power_cmds.h"
#include "boot/boot_info.h"
#include "boot/boot_policy.h"
#include "sched/thread.h"
#include "abi/syscall.h"
#include "mm/kheap.h"
#include "lib/errno.h"
#include "lib/string.h"
#include "lib/kprintf.h"

int64_t sys_power_policy(uint64_t op, uint64_t a, uint64_t b, uint64_t c, uint64_t d);

static const struct cpu_power_features comet_lake = { true, true, true, true };

/* ------------------------------------------------------------- the allowlist -- */

/* Registers the owner did NOT approve, among them every dangerous one. */
static const uint32_t forbidden[] = {
    0x610,          /* MSR_PKG_POWER_LIMIT (PL1/PL2)              */
    0x615, 0x638, 0x640, 0x618,     /* other power limits       */
    0x150,          /* the voltage / overclocking mailbox         */
    0x1FC,          /* MSR_POWER_CTL (PROCHOT, C1E)               */
    0x1AD, 0x1AE,   /* turbo ratio limits                         */
    0x1A2,          /* MSR_TEMPERATURE_TARGET (TjMax offset)      */
    0x1A0,          /* IA32_MISC_ENABLE                           */
    0x772,          /* IA32_HWP_REQUEST_PKG                       */
    0x773, 0x777,   /* HWP interrupt, HWP status                  */
    0x771,          /* HWP capabilities (read-only anyway)        */
    0x199,          /* IA32_PERF_CTL (legacy P-states)            */
    0x19A,          /* clock modulation                           */
    0xE2,           /* MSR_PKG_CST_CONFIG_CONTROL (has a lock bit) */
    0x3A,           /* IA32_FEATURE_CONTROL (lock bit)            */
    0x1B1, 0x19C,   /* thermal status                             */
    0x0, 0x1B, 0xC0000080, 0xFFFFFFFF,
};

KTEST(cpupm_allowlist_refuses_every_other_register)
{
    uint64_t masked;
    /* The pure check, over the whole low range and the AMD/long-mode one,
     * on a processor that has every feature. */
    for (uint32_t msr = 0; msr < 0x2000; msr++) {
        /* A valid value for each of the three (HWP_REQUEST: minimum 1,
         * maximum 1), so only the address decides. */
        uint64_t value = msr == MSR_IA32_HWP_REQUEST ? 0x0101 : 0x1;
        int rc = cpu_power_msr_check(&comet_lake, msr, value, &masked);
        if (msr == MSR_IA32_PM_ENABLE || msr == MSR_IA32_HWP_REQUEST ||
            msr == MSR_IA32_ENERGY_PERF_BIAS)
            KCHECK_EQ(rc, 0);
        else
            KCHECK_EQ(rc, -EPERM);
    }
    for (uint32_t msr = 0xC0000000u; msr < 0xC0001000u; msr++)
        KCHECK_EQ(cpu_power_msr_check(&comet_lake, msr, 0, &masked), -EPERM);
    /* The real write refuses them before anything reaches wrmsr, and
     * counts each refusal. */
    uint32_t refused0, faults0, refused1, faults1;
    cpu_power_test_counts(&refused0, &faults0);
    for (size_t i = 0; i < sizeof forbidden / sizeof forbidden[0]; i++)
        KCHECK_EQ(cpu_power_wrmsr(forbidden[i], 0), -EPERM);
    cpu_power_test_counts(&refused1, &faults1);
    KCHECK_EQ(refused1 - refused0, sizeof forbidden / sizeof forbidden[0]);
    KCHECK_EQ(faults1, faults0);
}

KTEST(cpupm_allowlist_masks_reserved_bits)
{
    uint64_t m;
    /* IA32_PM_ENABLE: only bit 0, and only ever 1. */
    KCHECK_EQ(cpu_power_msr_check(&comet_lake, 0x770, ~0ull, &m), 0);
    KCHECK_EQ(m, 1);
    KCHECK_EQ(cpu_power_msr_check(&comet_lake, 0x770, 0, &m), -EINVAL);
    KCHECK_EQ(cpu_power_msr_check(&comet_lake, 0x770, 0xFFFE, &m), -EINVAL);
    /* IA32_HWP_REQUEST: min, max, desired, EPP; the activity window (41:32),
     * package control (42) and the valid bits (63:59) are cleared. */
    KCHECK_EQ(cpu_power_msr_check(&comet_lake, 0x774, ~0ull, &m), 0);
    KCHECK_EQ(m, 0xFFFFFFFFull);
    KCHECK_EQ(cpu_power_msr_check(&comet_lake, 0x774, 1ull << 42 | 0x80002D08ull, &m), 0);
    KCHECK_EQ(m, 0x80002D08ull);
    KCHECK_EQ(cpu_power_msr_check(&comet_lake, 0x774, 0x3FFull << 32 | 0x2D08ull, &m), 0);
    KCHECK_EQ(m, 0x2D08ull);
    KCHECK_EQ(cpu_power_msr_check(&comet_lake, 0x774, 0x1Full << 59 | 0x2D08ull, &m), 0);
    KCHECK_EQ(m, 0x2D08ull);
    /* Minimum above the maximum: refused. */
    KCHECK_EQ(cpu_power_msr_check(&comet_lake, 0x774, 0x082D, &m), -EINVAL);
    /* Without the EPP field, its byte stays 0. */
    struct cpu_power_features no_epp = comet_lake;
    no_epp.epp = false;
    KCHECK_EQ(cpu_power_msr_check(&no_epp, 0x774, 0xC0002D08ull, &m), 0);
    KCHECK_EQ(m, 0x2D08ull);
    /* IA32_ENERGY_PERF_BIAS: bits 3:0. */
    KCHECK_EQ(cpu_power_msr_check(&comet_lake, 0x1B0, 0xFFFFFFFFFFFFFFF6ull, &m), 0);
    KCHECK_EQ(m, 6);
}

KTEST(cpupm_allowlist_refuses_a_processor_without_the_register)
{
    uint64_t m;
    struct cpu_power_features f = comet_lake;
    f.hwp = false;
    f.epp = false;
    KCHECK_EQ(cpu_power_msr_check(&f, 0x770, 1, &m), -ENODEV);
    KCHECK_EQ(cpu_power_msr_check(&f, 0x774, 0x2D08, &m), -ENODEV);
    KCHECK_EQ(cpu_power_msr_check(&f, 0x1B0, 6, &m), 0);
    f.epb = false;
    KCHECK_EQ(cpu_power_msr_check(&f, 0x1B0, 6, &m), -ENODEV);
    /* Not Intel (an AMD processor has its own CPPC registers): nothing. */
    f = comet_lake;
    f.intel = false;
    KCHECK_EQ(cpu_power_msr_check(&f, 0x770, 1, &m), -ENODEV);
    KCHECK_EQ(cpu_power_msr_check(&f, 0x774, 0x2D08, &m), -ENODEV);
    KCHECK_EQ(cpu_power_msr_check(&f, 0x1B0, 6, &m), -ENODEV);
    /* This (virtual) processor: what CPUID says decides. */
    struct cpu_power_features here;
    cpu_power_features_now(&here);
    if (!here.hwp) {
        KCHECK_EQ(cpu_power_wrmsr(MSR_IA32_HWP_REQUEST, 0x2D08), -ENODEV);
        KCHECK_EQ(cpu_power_wrmsr(MSR_IA32_PM_ENABLE, 1), -ENODEV);
    }
    if (!here.epb)
        KCHECK_EQ(cpu_power_wrmsr(MSR_IA32_ENERGY_PERF_BIAS, 6), -ENODEV);
}

/* The labels inside cpu_power_msr.asm. */
extern const char cpu_power_msr_write_access[], cpu_power_msr_write_fault[];

KTEST(cpupm_a_refused_write_is_an_error_not_a_crash)
{
    /* The exception table covers the wrmsr and leads to -EIO. */
    KCHECK_EQ(extable_find_fixup((uint64_t)cpu_power_msr_write_access),
              (uint64_t)cpu_power_msr_write_fault);
    int (*fault_path)(void) = (int (*)(void))(uintptr_t)cpu_power_msr_write_fault;
    KCHECK_EQ(fault_path(), -EIO);
    /* Under a hypervisor only: one of the three registers although CPUID
     * says the processor has none - a real #GP under KVM (caught: -EIO,
     * counted), ignored by QEMU's software CPU (0). On real hardware the
     * test write is refused outright. */
    uint32_t r0, f0, r1, f1;
    cpu_power_test_counts(&r0, &f0);
    int rc = cpu_power_test_write_unsupported(MSR_IA32_ENERGY_PERF_BIAS, 6);
    cpu_power_test_counts(&r1, &f1);
    if (!cpu_info()->hypervisor) {
        KCHECK_EQ(rc, -EPERM);
        return;
    }
    KCHECK(rc == 0 || rc == -EIO);
    KCHECK_EQ(f1 - f0, rc == -EIO ? 1u : 0u);
    /* The test switch does not lift the allowlist. */
    KCHECK_EQ(cpu_power_test_write_unsupported(0x610, 0), -EPERM);
}

/* --------------------------------------------------------------- the profiles -- */

/* i5-10500H-like: highest 45, guaranteed 25, most efficient 12, lowest 8. */
#define LEGION_CAPS 0x080C192Dull

KTEST(cpupm_profiles_from_the_capabilities)
{
    struct hwp_caps c;
    KCHECK(cpu_power_caps_decode(LEGION_CAPS, &c));
    KCHECK_EQ(c.highest, 45);
    KCHECK_EQ(c.guaranteed, 25);
    KCHECK_EQ(c.efficient, 12);
    KCHECK_EQ(c.lowest, 8);
    struct hwp_request r;
    KCHECK(cpu_power_profile_request(HWINFO_PROFILE_SAVER, &c, &r));
    KCHECK(r.min == 8 && r.max == 25 && r.desired == 0 && r.epp == 0xC0);
    KCHECK(cpu_power_profile_request(HWINFO_PROFILE_BALANCED, &c, &r));
    KCHECK(r.min == 8 && r.max == 45 && r.desired == 0 && r.epp == 0x80);
    KCHECK_EQ(cpu_power_request_value(&r), 0x80002D08ull);
    /* Performance: the minimum is the efficient point, not the maximum. */
    KCHECK(cpu_power_profile_request(HWINFO_PROFILE_PERFORMANCE, &c, &r));
    KCHECK(r.min == 12 && r.max == 45 && r.desired == 0 && r.epp == 0);
    KCHECK(!cpu_power_profile_request(HWINFO_PROFILE_COUNT, &c, &r));
    /* Every request passes the allowlist unchanged. */
    for (uint32_t p = 0; p < HWINFO_PROFILE_COUNT; p++) {
        uint64_t m;
        KCHECK(cpu_power_profile_request(p, &c, &r));
        KCHECK_EQ(cpu_power_msr_check(&comet_lake, 0x774, cpu_power_request_value(&r), &m), 0);
        KCHECK_EQ(m, cpu_power_request_value(&r));
    }
    KCHECK_EQ(cpu_power_profile_epb(HWINFO_PROFILE_SAVER), 8);
    KCHECK_EQ(cpu_power_profile_epb(HWINFO_PROFILE_BALANCED), 6);
    KCHECK_EQ(cpu_power_profile_epb(HWINFO_PROFILE_PERFORMANCE), 0);
    /* Odd capabilities are made consistent; none at all: unusable. */
    KCHECK(!cpu_power_caps_decode(0x080C1900ull, &c));
    KCHECK(cpu_power_caps_decode(0x0000002Dull, &c));          /* only highest */
    KCHECK(c.lowest >= 1 && c.lowest <= c.efficient && c.efficient <= c.guaranteed &&
           c.guaranteed == 45);
    KCHECK(cpu_power_caps_decode(0x30FF192Dull, &c));          /* efficient 255, lowest 48 */
    KCHECK(c.lowest <= c.efficient && c.efficient <= c.guaranteed && c.guaranteed <= c.highest);
    /* Which one is in force. */
    KCHECK_EQ(cpu_power_effective(HWINFO_PROFILE_PERFORMANCE, true, true), HWINFO_PROFILE_SAVER);
    KCHECK_EQ(cpu_power_effective(HWINFO_PROFILE_PERFORMANCE, true, false),
              HWINFO_PROFILE_PERFORMANCE);
    KCHECK_EQ(cpu_power_effective(HWINFO_PROFILE_PERFORMANCE, false, true),
              HWINFO_PROFILE_PERFORMANCE);
    KCHECK_EQ(cpu_power_effective(7, false, false), HWINFO_PROFILE_BALANCED);
}

/* ----------------------------------------------------------------- idle states -- */

static void state(struct idle_table *t, uint32_t hint, uint32_t latency, uint32_t target)
{
    struct idle_state *s = &t->states[t->count++];
    memset(s, 0, sizeof *s);
    s->hint = hint;
    s->latency_us = latency;
    s->target_us = target;
    cpu_idle_hint_name(hint, s->name, sizeof s->name);
}

KTEST(cpupm_idle_governor_picks_by_the_expected_sleep)
{
    struct idle_table t = { 0 };
    state(&t, 0x00, 1, 1);
    state(&t, 0x01, 10, 20);
    state(&t, 0x20, 85, 170);
    state(&t, 0x60, 1000, 2000);
    KCHECK_EQ(cpu_idle_choose(&t, 0), 0);
    KCHECK_EQ(cpu_idle_choose(&t, 19999), 0);
    KCHECK_EQ(cpu_idle_choose(&t, 20000), 1);
    KCHECK_EQ(cpu_idle_choose(&t, 170000), 2);
    KCHECK_EQ(cpu_idle_choose(&t, 1000000), 2);    /* the 1 ms tick: C6, not C10 */
    KCHECK_EQ(cpu_idle_choose(&t, 2000000), 3);
    KCHECK_EQ(cpu_idle_choose(&t, UINT64_MAX), 3);
    /* The prediction: the next timer event, unless the last sleeps were short. */
    uint64_t recent[IDLE_RECENT];
    for (int i = 0; i < IDLE_RECENT; i++)
        recent[i] = 30000;                          /* 30 us each */
    KCHECK_EQ(cpu_idle_predict(1000000, recent, IDLE_RECENT - 1), 1000000);
    KCHECK_EQ(cpu_idle_predict(1000000, recent, IDLE_RECENT), 60000);
    KCHECK_EQ(cpu_idle_choose(&t, cpu_idle_predict(1000000, recent, IDLE_RECENT)), 1);
    for (int i = 0; i < IDLE_RECENT; i++)
        recent[i] = 5000000;                        /* long sleeps */
    KCHECK_EQ(cpu_idle_predict(1000000, recent, IDLE_RECENT), 1000000);
    /* A table of one state: always it. */
    struct idle_table one = { 0 };
    state(&one, IDLE_HLT, 1, 1);
    KCHECK_EQ(cpu_idle_choose(&one, UINT64_MAX), 0);
}

/* Comet Lake's CPUID leaf 5: sub-states C0 0, C1 2, C2 1, C3 2, C4 4,
 * C5 1, C6 1, C7 1; extensions and the interrupt break listed. */
static const struct idle_features legion_idle = { true, true, 3, 0x11142120 };

KTEST(cpupm_idle_states_are_checked_against_cpuid)
{
    KCHECK(cpu_idle_hint_usable(&legion_idle, 0x00));
    KCHECK(cpu_idle_hint_usable(&legion_idle, 0x01));
    KCHECK(!cpu_idle_hint_usable(&legion_idle, 0x02));
    KCHECK(cpu_idle_hint_usable(&legion_idle, 0x20));
    KCHECK(cpu_idle_hint_usable(&legion_idle, 0x33));
    KCHECK(!cpu_idle_hint_usable(&legion_idle, 0x52));
    KCHECK(cpu_idle_hint_usable(&legion_idle, 0x60));
    KCHECK(!cpu_idle_hint_usable(&legion_idle, 0x70));
    KCHECK(!cpu_idle_hint_usable(&legion_idle, 0x100));
    struct idle_features none = { 0 };
    KCHECK(!cpu_idle_hint_usable(&none, 0x00));
    KCHECK(cpu_idle_hint_usable(&none, IDLE_HLT));
    char name[8];
    cpu_idle_hint_name(0x01, name, sizeof name);
    KCHECK_STR_EQ(name, "C1E");
    cpu_idle_hint_name(0x60, name, sizeof name);
    KCHECK_STR_EQ(name, "C10");
    cpu_idle_hint_name(0x33, name, sizeof name);
    KCHECK_STR_EQ(name, "C7.3");

    /* What CPUID alone gives: C1 and C1E, nothing deeper without latencies. */
    struct idle_table t;
    cpu_idle_from_cpuid(&legion_idle, &t);
    KCHECK_EQ(t.source, HWINFO_IDLE_CPUID);
    KCHECK_EQ(t.count, 2);
    KCHECK_EQ(t.states[0].hint, 0x00);
    KCHECK_EQ(t.states[1].hint, 0x01);
    cpu_idle_from_cpuid(&none, &t);
    KCHECK_EQ(t.source, HWINFO_IDLE_HLT);
    KCHECK_EQ(t.count, 1);
    KCHECK_EQ(t.states[0].hint, IDLE_HLT);

    /* The filter: out of order, a duplicate, an unknown hint. */
    struct idle_table c = { 0 };
    state(&c, 0x60, 1048, 2096);
    state(&c, 0x00, 1, 2);
    state(&c, 0x52, 2048, 4096);
    state(&c, 0x20, 151, 302);
    state(&c, 0x20, 151, 302);
    struct idle_table k = c;
    cpu_idle_filter(&legion_idle, &k);
    KCHECK_EQ(k.count, 3);
    KCHECK(k.states[0].hint == 0x00 && k.states[1].hint == 0x20 && k.states[2].hint == 0x60);
    /* No ARAT: nothing deeper than C1E (the APIC timer would stop). */
    struct idle_features no_arat = legion_idle;
    no_arat.arat = false;
    k = c;
    cpu_idle_filter(&no_arat, &k);
    KCHECK_EQ(k.count, 1);
    KCHECK_EQ(k.states[0].hint, 0x00);
    /* No MWAIT: C1 by hlt, the rest goes. */
    k = c;
    cpu_idle_filter(&none, &k);
    KCHECK_EQ(k.count, 1);
    KCHECK_EQ(k.states[0].hint, IDLE_HLT);
}

/* ------------------------------------------------------- _OSC, _PDC and _CST -- */

static bool aml_here(void)
{
    return acpi_aml_running();
}

static uint64_t aml_integer(const char *path)
{
    struct aml_result r;
    if (acpi_aml_evaluate(path, NULL, 0, &r) != 0 || r.value.type != AML_INTEGER)
        return ~0ull;
    return r.value.integer;
}

KTEST(cpupm_osc_and_pdc_tell_the_test_firmware)
{
    uint32_t caps = acpi_cstate_caps(true);
    KCHECK_EQ(caps, 0x31Au);
    KCHECK_EQ(acpi_cstate_caps(false), 0x1Au);
    if (!aml_here()) {
        KCHECK_EQ(acpi_cstate_tell("\\_SB.KCPU", caps), -ENODEV);
        return;
    }
    KCHECK_EQ(acpi_cstate_tell("\\_SB.KCPU", caps), 1);        /* _OSC */
    KCHECK_EQ(aml_integer("\\_SB.KCPU.OSCC"), caps);
    KCHECK_EQ(acpi_cstate_tell("\\_SB.KCP2", 0x1A), 2);        /* _PDC */
    KCHECK_EQ(aml_integer("\\_SB.KCP2.PDCC"), 0x1Au);
    KCHECK_EQ(acpi_cstate_tell("\\_SB.KCP3", caps), -EIO);     /* _OSC says failed */
    KCHECK_EQ(acpi_cstate_tell("\\_SB.KLID", caps), -ENOENT);  /* neither */
    KCHECK_EQ(acpi_cstate_tell("\\_SB.NONE", caps), -ENOENT);
    KCHECK_EQ(acpi_cstate_tell("", caps), -EINVAL);
}

KTEST(cpupm_cst_of_the_test_processor)
{
    struct idle_table t;
    uint32_t skipped = 0;
    if (!aml_here()) {
        KCHECK_EQ(acpi_cstate_read("\\_SB.KCPU", &t, &skipped), -ENODEV);
        return;
    }
    int n = acpi_cstate_read("\\_SB.KCPU", &t, &skipped);
    /* C1, C6, C10 and the 0x52 entry; the I/O-port one is skipped. */
    KCHECK_EQ(n, 4);
    KCHECK_EQ(skipped, 1);
    KCHECK_EQ(t.source, HWINFO_IDLE_CST);
    KCHECK(t.states[0].hint == 0x00 && t.states[0].latency_us == 1 && t.states[0].acpi_type == 1);
    KCHECK(t.states[1].hint == 0x20 && t.states[1].latency_us == 0x97 &&
           t.states[1].target_us == 2 * 0x97);
    KCHECK(t.states[2].hint == 0x60 && t.states[2].latency_us == 0x418 &&
           t.states[2].acpi_type == 3);
    KCHECK_STR_EQ(t.states[2].name, "C10");
    /* On the owner's processor: C1, C6, C10. */
    struct idle_table k = t;
    cpu_idle_filter(&legion_idle, &k);
    KCHECK_EQ(k.count, 3);
    KCHECK(k.states[0].hint == 0x00 && k.states[1].hint == 0x20 && k.states[2].hint == 0x60);
    /* No _CST at all; not a processor. */
    KCHECK_EQ(acpi_cstate_read("\\_SB.KCP2", &t, NULL), -ENOENT);
    KCHECK_EQ(acpi_cstate_read("\\_SB.NONE", &t, NULL), -ENOENT);
    /* The fake processors are not ACPI0007: the boot never used them. */
    struct hwinfo_cpu_power p;
    memset(&p, 0, sizeof p);
    cpu_idle_report(&p);
    KCHECK(p.idle_source != HWINFO_IDLE_CST);
}

/* ------------------------------------------------- the service, the system call -- */

KTEST(cpupm_idle_counts_every_sleep)
{
    struct hwinfo_cpu_power a, b;
    memset(&a, 0, sizeof a);
    cpu_idle_report(&a);
    thread_sleep_ms(30);
    memset(&b, 0, sizeof b);
    cpu_idle_report(&b);
    KCHECK(b.cstate_count >= 1);
    KCHECK(b.idle_entries > a.idle_entries);
    uint64_t ra = 0, rb = 0;
    for (uint32_t i = 0; i < b.cstate_count; i++) {
        ra += a.cstates[i].residency_us;
        rb += b.cstates[i].residency_us;
    }
    KCHECK(rb > ra);
    if (boot_cmdline_has("idle=halt")) {
        KCHECK_EQ(b.cstate_count, 1);
        KCHECK_EQ(b.cstates[0].mwait_hint, HWINFO_CSTATE_HLT);
    }
}

/* K508: HWINFO_POWER's idle counts (idle_entries, each state's usage and
 * residency) are one kept copy for anyone but root, read again at most
 * once every HWINFO_IDLE_KEPT_MS, with the moment it was read; root's are
 * read now. A key press ends an idle processor's sleep and its state's
 * residency grows by the whole sleep then, so a live answer timed it. */
static uint64_t power_slept_us(const struct hwinfo_power *p)
{
    uint64_t us = 0;
    for (uint32_t i = 0; i < p->cpu.cstate_count && i < HWINFO_CSTATES_MAX; i++)
        us += p->cpu.cstates[i].residency_us;
    return us;
}

KTEST(cpupm_idle_counts_are_a_kept_copy_for_others_and_live_for_root)
{
    struct hwinfo_power *a = kzalloc(sizeof *a), *b = kzalloc(sizeof *b);
    struct hwinfo_power *r = kzalloc(sizeof *r);
    KCHECK(a != NULL && b != NULL && r != NULL);
    if (a == NULL || b == NULL || r == NULL) {
        kfree(a);
        kfree(b);
        kfree(r);
        return;
    }
    hwinfo_idle_kept_forget();
    KCHECK_EQ(hwinfo_fill(HWINFO_POWER, 0, false, a), 0);
    thread_sleep_ms(200);       /* the processors idle meanwhile */
    KCHECK_EQ(hwinfo_fill(HWINFO_POWER, 0, false, b), 0);
    KCHECK_EQ(hwinfo_fill(HWINFO_POWER, 0, true, r), 0);
    KCHECK_EQ(b->h.version, 4);             /* K1101: the shutdown record */
    KCHECK(b->cpu.flags & HWINFO_CPUPM_IDLE_KEPT);
    KCHECK(!(r->cpu.flags & HWINFO_CPUPM_IDLE_KEPT));
    KCHECK(b->cpu.cstate_count >= 1);
    KCHECK_EQ(b->cpu.cstate_count, r->cpu.cstate_count);
    /* Anyone else: the same counts and the same moment, as long as b was
     * read within the kept second (root's r, read after b, bounds it). */
    if (r->cpu_idle_sampled_us - a->cpu_idle_sampled_us < (uint64_t)HWINFO_IDLE_KEPT_MS * 1000) {
        KCHECK_EQ(b->cpu_idle_sampled_us, a->cpu_idle_sampled_us);
        KCHECK_EQ(b->cpu.idle_entries, a->cpu.idle_entries);
        KCHECK(memcmp(b->cpu.cstates, a->cpu.cstates, sizeof a->cpu.cstates) == 0);
    } else {
        kprintf("      (this thread slept past the kept copy's second: not compared)\n");
    }
    /* The table itself is the live one. */
    for (uint32_t i = 0; i < b->cpu.cstate_count && i < HWINFO_CSTATES_MAX; i++)
        KCHECK_EQ(b->cpu.cstates[i].mwait_hint, r->cpu.cstates[i].mwait_hint);
    /* Root: read now, with the sleeps since. */
    KCHECK(r->cpu_idle_sampled_us >= a->cpu_idle_sampled_us + 200 * 1000);
    KCHECK(r->cpu.idle_entries > a->cpu.idle_entries);
    KCHECK(power_slept_us(r) > power_slept_us(a));
    /* Once the copy is a second old the next one is new, never behind. */
    thread_sleep_ms(HWINFO_IDLE_KEPT_MS);
    KCHECK_EQ(hwinfo_fill(HWINFO_POWER, 0, false, b), 0);
    KCHECK(b->cpu_idle_sampled_us >= a->cpu_idle_sampled_us + (uint64_t)HWINFO_IDLE_KEPT_MS * 1000);
    KCHECK(b->cpu.idle_entries >= r->cpu.idle_entries);
    for (uint32_t i = 0; i < b->cpu.cstate_count && i < HWINFO_CSTATES_MAX; i++) {
        KCHECK(b->cpu.cstates[i].residency_us >= r->cpu.cstates[i].residency_us);
        KCHECK(b->cpu.cstates[i].usage >= r->cpu.cstates[i].usage);
    }
    kfree(a);
    kfree(b);
    kfree(r);
}

KTEST(cpupm_profile_system_call_takes_only_profiles)
{
    /* Bad arguments: refused before anything else. */
    KCHECK_EQ(sys_power_policy(POWER_POLICY_CPU_PROFILE, HWINFO_PROFILE_COUNT, 0, 0, 0),
              -EINVAL);
    KCHECK_EQ(sys_power_policy(POWER_POLICY_CPU_PROFILE, 0x774, 0, 0, 0), -EINVAL);
    KCHECK_EQ(sys_power_policy(POWER_POLICY_CPU_PROFILE, 1ull << 32, 0, 0, 0), -EINVAL);
    KCHECK_EQ(sys_power_policy(POWER_POLICY_CPU_PROFILE, 1, 1, 0, 0), -EINVAL);
    KCHECK_EQ(sys_power_policy(POWER_POLICY_SAVER_ON_BATTERY, 2, 0, 0, 0), -EINVAL);
    KCHECK_EQ(sys_power_policy(POWER_POLICY_SAVER_ON_BATTERY, 1, 0, 0, 1), -EINVAL);
    KCHECK_EQ(sys_power_policy(POWER_POLICY_BACKLIGHT, 101, 0, 0, 0), -EINVAL);
    KCHECK_EQ(sys_power_policy(6, 0, 0, 0, 0), -EINVAL);
    /* A real change, seen in HWINFO_POWER, then back. */
    struct hwinfo_power *p = kzalloc(sizeof *p);
    KCHECK(p != NULL);
    KCHECK_EQ(hwinfo_fill(HWINFO_POWER, 0, true, p), 0);
    uint32_t before = p->cpu.profile_chosen, saver_before = p->cpu.saver_on_battery;
    KCHECK_EQ(p->h.version, 4);              /* K508 v3, K1101 v4: the shutdown */
    KCHECK_EQ(sys_power_policy(POWER_POLICY_CPU_PROFILE, HWINFO_PROFILE_PERFORMANCE, 0, 0, 0), 0);
    KCHECK_EQ(sys_power_policy(POWER_POLICY_SAVER_ON_BATTERY, 0, 0, 0, 0), 0);
    KCHECK_EQ(hwinfo_fill(HWINFO_POWER, 0, true, p), 0);
    KCHECK_EQ(p->cpu.profile_chosen, HWINFO_PROFILE_PERFORMANCE);
    KCHECK_EQ(p->cpu.profile, HWINFO_PROFILE_PERFORMANCE);     /* saver on battery off */
    KCHECK_EQ(p->cpu.saver_on_battery, 0);
    KCHECK_EQ(sys_power_policy(POWER_POLICY_SAVER_ON_BATTERY, 1, 0, 0, 0), 0);
    KCHECK_EQ(hwinfo_fill(HWINFO_POWER, 0, true, p), 0);
    KCHECK_EQ(p->cpu.profile, cpu_power_effective(HWINFO_PROFILE_PERFORMANCE, true,
                                                  (p->cpu.flags & HWINFO_CPUPM_ON_BATTERY) != 0));
    /* Every online processor takes it within a few ticks. */
    for (int i = 0; i < 50; i++) {
        KCHECK_EQ(hwinfo_fill(HWINFO_POWER, 0, true, p), 0);
        if (p->cpu.cpus_applied == p->cpu.cpus_online)
            break;
        thread_sleep_ms(2);
    }
    KCHECK_EQ(p->cpu.cpus_applied, p->cpu.cpus_online);
    KCHECK_EQ(sys_power_policy(POWER_POLICY_CPU_PROFILE, before, 0, 0, 0), 0);
    KCHECK_EQ(sys_power_policy(POWER_POLICY_SAVER_ON_BATTERY, saver_before, 0, 0, 0), 0);
    /* The old, shorter answer is version 1 (programs from before step C). */
    KCHECK_EQ(hwinfo_answer_version(HWINFO_POWER, HWINFO_POWER_V1_SIZE), 1);
    KCHECK_EQ(hwinfo_answer_version(HWINFO_POWER, HWINFO_POWER_V2_SIZE), 2);
    /* A version-3 program (K508's idle moment, no shutdown) still reads 3. */
    KCHECK_EQ(hwinfo_answer_version(HWINFO_POWER, HWINFO_POWER_V3_SIZE), 3);
    KCHECK_EQ(hwinfo_answer_version(HWINFO_POWER, sizeof *p), 4);
    kfree(p);
}

KTEST(cpupm_shell_power_command_runs)
{
    cmd_power("");
    cmd_power("nonsense");
    cmd_power("battery-saver maybe");
}

/* ------------------------------------------------------------------ boot options -- */

KTEST(cpupm_boot_options_are_taken_by_a_release_build)
{
    /* idle=halt and nohwp make the computer safer, not weaker: a release
     * build takes them (K155's filter only drops options that weaken). */
    char out[128];
    boot_policy_options_in_effect(BOOT_POLICY_RELEASE, "idle=halt nohwp iommu=off", out,
                                  sizeof out);
    KCHECK(boot_cmdline_contains(out, "idle=halt"));
    KCHECK(boot_cmdline_contains(out, "nohwp"));
    KCHECK(!boot_cmdline_contains(out, "iommu=off"));
    bool ignored;
    KCHECK(!boot_policy_takes_weakening(BOOT_POLICY_RELEASE, "nohwp", "iommu=off", &ignored));
    KCHECK(!boot_cmdline_contains("idle=halted", "idle=halt"));
    KCHECK(!boot_cmdline_contains("nohwpx", "nohwp"));
    /* This boot: the report says what the options did. */
    struct hwinfo_cpu_power p;
    memset(&p, 0, sizeof p);
    cpu_power_report(&p);
    cpu_idle_report(&p);
    KCHECK_EQ((p.flags & HWINFO_CPUPM_NOHWP) != 0, boot_cmdline_has("nohwp"));
    KCHECK_EQ((p.flags & HWINFO_CPUPM_IDLE_HALT) != 0, boot_cmdline_has("idle=halt"));
    if (boot_cmdline_has("nohwp")) {
        uint32_t r0, f0, r1, f1;
        cpu_power_test_counts(&r0, &f0);
        KCHECK_EQ(cpu_power_wrmsr(MSR_IA32_ENERGY_PERF_BIAS, 6), -EPERM);
        cpu_power_test_counts(&r1, &f1);
        KCHECK_EQ(r1 - r0, 1);
    }
}

/* The idle tables are read without a lock; an install waits until no
 * processor is reading (cpu_idle.c, `struct installed`), so tables can be
 * installed any number of times (K258; the old limit was two). Here
 * hundreds of installs, two tables in turn, while the other processors
 * sleep and wake on them all the time: each install is taken, nothing
 * is refused, and the last table is the one in force. */
KTEST(cpupm_idle_tables_can_be_installed_again_and_again)
{
    struct idle_table now;
    cpu_idle_table(&now);
    uint32_t done0, refused0, done1, refused1;
    cpu_idle_install_counts(&done0, &refused0);
    KCHECK(done0 >= 1);                 /* CPUID's table at boot */
    if (now.count == 0 || cpu_idle_halt_only()) {
        KCHECK(!cpu_idle_install(&now));
        cpu_idle_install_counts(&done1, &refused1);
        KCHECK_EQ(done1, done0);
        return;
    }
    struct idle_table other = now;
    other.count = 1;
    struct idle_table empty;
    memset(&empty, 0, sizeof empty);
    KCHECK(!cpu_idle_install(&empty));  /* refused: nothing to sleep with */
    struct idle_table too_long = now;
    too_long.count = IDLE_STATES_MAX + 1;
    KCHECK(!cpu_idle_install(&too_long));
    enum { ROUNDS = 400 };
    uint32_t taken = 0;
    for (uint32_t i = 0; i < ROUNDS; i++) {
        taken += cpu_idle_install(i % 2 == 0 ? &other : &now) ? 1 : 0;
        if (i % 50 == 0)
            thread_sleep_ms(1);         /* let the others sleep on it */
    }
    KCHECK_EQ(taken, (uint32_t)ROUNDS);
    cpu_idle_install_counts(&done1, &refused1);
    KCHECK_EQ(done1 - done0, (uint32_t)ROUNDS);
    KCHECK_EQ(refused1, refused0);
    struct idle_table after;
    cpu_idle_table(&after);
    KCHECK_EQ(after.count, now.count);
    KCHECK_EQ(after.states[0].hint, now.states[0].hint);
    /* And the processors still sleep on it, counted. */
    struct hwinfo_cpu_power p0, p1;
    memset(&p0, 0, sizeof p0);
    cpu_idle_report(&p0);
    thread_sleep_ms(20);
    memset(&p1, 0, sizeof p1);
    cpu_idle_report(&p1);
    KCHECK(p1.idle_entries > p0.idle_entries);
}

/* K258: the firmware's Notify 0x81 to a processor makes Kovalen read its
 * _CST again and put a different one in force; 0x80 reads _PPC. The test
 * SSDT's \_SB.KCPU stands in for the processor (SETM/SETP change its
 * _CST/_PPC and notify, as a laptop's firmware does on a charger change).
 * A broken _CST and one with nothing usable keep the table in force. */
static bool wait_counts(struct acpi_cstate_counts *c, uint64_t rereads, uint64_t ppc_notices)
{
    for (int waited = 0; waited < 3000; waited += 10) {
        acpi_cstate_counts(c);
        if (c->rereads >= rereads && c->ppc_notices >= ppc_notices)
            return true;
        thread_sleep_ms(10);
    }
    acpi_cstate_counts(c);
    return false;
}

static bool set_mode(const char *method, uint64_t mode)
{
    struct aml_result r;
    return acpi_aml_evaluate(method, &mode, 1, &r) == 0;
}

/* KCPU's _CST as Kovalen would use it here. */
static int expected_table(struct idle_table *t)
{
    int n = acpi_cstate_read("\\_SB.KCPU", t, NULL);
    if (n < 0)
        return n;
    struct idle_features f;
    cpu_idle_features_now(&f);
    cpu_idle_filter(&f, t);
    return (int)t->count;
}

static bool table_is(const struct idle_table *want)
{
    struct idle_table now;
    cpu_idle_table(&now);
    if (now.count != want->count || now.source != want->source)
        return false;
    for (uint32_t i = 0; i < now.count; i++)
        if (now.states[i].hint != want->states[i].hint ||
            now.states[i].latency_us != want->states[i].latency_us)
            return false;
    return true;
}

KTEST(cpupm_cst_is_read_again_when_the_firmware_says_so)
{
    if (!aml_here()) {
        KCHECK_EQ(acpi_cstate_test_source("\\_SB.KCPU"), -ENODEV);
        return;
    }
    if (cpu_idle_halt_only())
        return;                         /* no table is installed then */
    KCHECK_EQ(acpi_cstate_test_source("\\_SB.NONE"), -ENOENT);
    struct idle_table before;
    cpu_idle_table(&before);
    KCHECK_EQ(acpi_cstate_test_source("\\_SB.KCPU"), 0);
    struct acpi_cstate_counts c0, c;
    acpi_cstate_counts(&c0);

    /* On the battery: C1 and C6 (or what of them this processor has). */
    KCHECK(set_mode("\\_SB.KCPU.SETM", 1));
    KCHECK(wait_counts(&c, c0.rereads + 1, 0));
    KCHECK_EQ(c.notices, c0.notices + 1);
    struct idle_table battery;
    KCHECK(expected_table(&battery) >= 1);
    KCHECK(battery.count <= 2);
    KCHECK(table_is(&battery));
    KCHECK_EQ(c.installed + c.unchanged, c0.installed + c0.unchanged + 1);

    /* Broken, then nothing usable: counted as failed, the table stays. */
    KCHECK(set_mode("\\_SB.KCPU.SETM", 2));
    KCHECK(wait_counts(&c, c0.rereads + 2, 0));
    KCHECK_EQ(c.failed, c0.failed + 1);
    KCHECK(table_is(&battery));
    KCHECK(set_mode("\\_SB.KCPU.SETM", 3));
    KCHECK(wait_counts(&c, c0.rereads + 3, 0));
    KCHECK_EQ(c.failed, c0.failed + 2);
    KCHECK(table_is(&battery));

    /* Back on the charger: the full table again. */
    KCHECK(set_mode("\\_SB.KCPU.SETM", 0));
    KCHECK(wait_counts(&c, c0.rereads + 4, 0));
    struct idle_table charger;
    KCHECK(expected_table(&charger) >= 1);
    KCHECK(table_is(&charger));

    /* A burst, as the firmware notifies every processor: each notice is
     * heard, read at most once each, and the table is right after. */
    struct acpi_cstate_counts b0;
    acpi_cstate_counts(&b0);
    for (int i = 0; i < 6; i++)
        KCHECK(set_mode("\\_SB.KCPU.SETM", i % 2 == 0 ? 1 : 0));
    for (int waited = 0; waited < 3000; waited += 10) {
        acpi_cstate_counts(&c);
        if (c.notices >= b0.notices + 6 && c.rereads > b0.rereads)
            break;
        thread_sleep_ms(10);
    }
    thread_sleep_ms(100);               /* the last re-read, if one is queued */
    acpi_cstate_counts(&c);
    KCHECK_EQ(c.notices, b0.notices + 6);
    KCHECK(c.rereads > b0.rereads && c.rereads <= b0.rereads + 6);
    KCHECK(table_is(&charger));         /* the last mode was 0 */

    /* 0x80: _PPC read and kept, not followed. */
    KCHECK(set_mode("\\_SB.KCPU.SETP", 2));
    KCHECK(wait_counts(&c, 0, c0.ppc_notices + 1));
    KCHECK_EQ(c.ppc, 2);
    KCHECK(set_mode("\\_SB.KCPU.SETP", 0));
    KCHECK(wait_counts(&c, 0, c0.ppc_notices + 2));
    KCHECK_EQ(c.ppc, 0);

    /* Another notice value, or another object: not ours. */
    KCHECK(!acpi_cstate_notify(NULL, 0x81));

    /* As it was. */
    KCHECK_EQ(acpi_cstate_test_source(NULL), 0);
    if (before.count > 0)
        KCHECK(cpu_idle_install(&before));
    KCHECK(table_is(&before));
}

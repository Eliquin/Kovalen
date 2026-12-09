/*
 * cpu_power.c - Speed Shift (HWP), the energy hints and the power
 * profiles. See cpu_power.h; the owner's allowlist is there.
 */
#include "arch/x86_64/cpu_power.h"
#include "arch/x86_64/cpu_idle.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/cpu_info.h"
#include "arch/x86_64/percpu.h"
#include "drivers/sensors/sensors.h"    /* msr_read_safe: reads are fine */
#include "boot/boot_info.h"
#include "drivers/timer.h"              /* timer_kick_tickless */
#include "sync/spinlock.h"
#include "lib/klog.h"
#include "lib/errno.h"
#include "lib/string.h"

/* The #GP-safe wrmsr (cpu_power_msr.asm). Declared here and nowhere else:
 * cpu_power_wrmsr below is its only caller. */
int cpu_power_msr_write_raw(uint32_t msr, uint64_t value);

/* ------------------------------------------------------- the allowlist -- */

/* The fields that may be set in each register. */
#define PM_ENABLE_MASK      0x1ull                  /* HWP_ENABLE                  */
#define HWP_REQUEST_MASK    0xFFFFFFull             /* min, max, desired           */
#define HWP_REQUEST_EPP     0xFF000000ull           /* EPP (CPUID.06H:EAX bit 10)  */
#define EPB_MASK            0xFull                  /* the hint, 0-15              */

static const struct {
    uint32_t    msr;
    const char *name;
} allowed[] = {
    { MSR_IA32_PM_ENABLE,        "IA32_PM_ENABLE" },
    { MSR_IA32_HWP_REQUEST,      "IA32_HWP_REQUEST" },
    { MSR_IA32_ENERGY_PERF_BIAS, "IA32_ENERGY_PERF_BIAS" },
};
#define ALLOWED_COUNT (sizeof allowed / sizeof allowed[0])

static int allowed_index(uint32_t msr)
{
    for (size_t i = 0; i < ALLOWED_COUNT; i++)
        if (allowed[i].msr == msr)
            return (int)i;
    return -1;
}

int cpu_power_msr_check(const struct cpu_power_features *f, uint32_t msr, uint64_t value,
                        uint64_t *masked)
{
    *masked = 0;
    switch (msr) {
    case MSR_IA32_PM_ENABLE:
        if (!f->intel || !f->hwp)
            return -ENODEV;
        if (!(value & PM_ENABLE_MASK))
            return -EINVAL;             /* HWP can't be switched off again */
        *masked = value & PM_ENABLE_MASK;
        return 0;
    case MSR_IA32_HWP_REQUEST: {
        if (!f->intel || !f->hwp)
            return -ENODEV;
        /* Activity window, package control (which would hand the choice
         * to IA32_HWP_REQUEST_PKG) and the valid bits stay 0; EPP only
         * where the field exists. */
        uint64_t v = value & (HWP_REQUEST_MASK | (f->epp ? HWP_REQUEST_EPP : 0));
        if ((v & 0xFF) > ((v >> 8) & 0xFF))
            return -EINVAL;             /* minimum above the maximum */
        *masked = v;
        return 0;
    }
    case MSR_IA32_ENERGY_PERF_BIAS:
        if (!f->intel || !f->epb)
            return -ENODEV;
        *masked = value & EPB_MASK;
        return 0;
    }
    return -EPERM;
}

void cpu_power_features_now(struct cpu_power_features *out)
{
    uint32_t a, b, c, d;
    memset(out, 0, sizeof *out);
    out->intel = strcmp(cpu_info()->vendor, "GenuineIntel") == 0;
    cpuid(0, &a, &b, &c, &d);
    if (a < 6)
        return;
    cpuid(6, &a, &b, &c, &d);
    out->hwp = (a & (1u << 7)) != 0;
    out->epp = out->hwp && (a & (1u << 10)) != 0;
    out->epb = (c & (1u << 3)) != 0;
}

static bool nohwp;                      /* boot option: no write at all      */
static struct cpu_power_features features;
static bool features_known;
static uint32_t refused_count, fault_count;
static bool first_logged[ALLOWED_COUNT];
static bool test_unsupported;           /* cpu_power_test_write_unsupported  */

static const struct cpu_power_features *my_features(void)
{
    if (!features_known) {
        cpu_power_features_now(&features);
        features_known = true;
    }
    return &features;
}

int cpu_power_wrmsr(uint32_t msr, uint64_t value)
{
    int which = allowed_index(msr);
    if (which < 0 || nohwp) {
        __atomic_add_fetch(&refused_count, 1, __ATOMIC_RELAXED);
        if (which < 0)
            klog_warn("CPU power: a write of MSR 0x%x refused (not on the owner's allowlist)", msr);
        return -EPERM;
    }
    struct cpu_power_features f = *my_features();
    if (test_unsupported)               /* only ever set under a hypervisor */
        f = (struct cpu_power_features){ true, true, true, true };
    uint64_t masked;
    int rc = cpu_power_msr_check(&f, msr, value, &masked);
    if (rc < 0) {
        __atomic_add_fetch(&refused_count, 1, __ATOMIC_RELAXED);
        return rc;
    }
    rc = cpu_power_msr_write_raw(msr, masked);
    if (rc < 0) {
        uint32_t n = __atomic_add_fetch(&fault_count, 1, __ATOMIC_RELAXED);
        if (n <= 4)
            klog_warn("CPU power: processor %u refused %s (0x%x) = 0x%lx: left as it was",
                      this_cpu_index(), allowed[which].name, msr, masked);
        return rc;
    }
    if (!__atomic_exchange_n(&first_logged[which], true, __ATOMIC_RELAXED))
        klog_info("CPU power: first write of %s (0x%x) = 0x%lx on processor %u",
                  allowed[which].name, msr, masked, this_cpu_index());
    return 0;
}

int cpu_power_test_write_unsupported(uint32_t msr, uint64_t value)
{
    if (!cpu_info()->hypervisor)
        return -EPERM;
    uint64_t flags = irq_save();
    test_unsupported = true;
    int rc = cpu_power_wrmsr(msr, value);
    test_unsupported = false;
    irq_restore(flags);
    return rc;
}

void cpu_power_test_counts(uint32_t *refused, uint32_t *faults)
{
    *refused = __atomic_load_n(&refused_count, __ATOMIC_RELAXED);
    *faults = __atomic_load_n(&fault_count, __ATOMIC_RELAXED);
}

/* ------------------------------------------------------- the profiles -- */

bool cpu_power_caps_decode(uint64_t v, struct hwp_caps *out)
{
    struct hwp_caps c = {
        .highest = (uint8_t)v, .guaranteed = (uint8_t)(v >> 8),
        .efficient = (uint8_t)(v >> 16), .lowest = (uint8_t)(v >> 24),
    };
    memset(out, 0, sizeof *out);
    if (c.highest == 0)
        return false;
    if (c.lowest == 0 || c.lowest > c.highest)
        c.lowest = c.efficient != 0 && c.efficient <= c.highest ? c.efficient : 1;
    if (c.guaranteed == 0 || c.guaranteed > c.highest)
        c.guaranteed = c.highest;
    if (c.guaranteed < c.lowest)
        c.guaranteed = c.lowest;
    if (c.efficient < c.lowest || c.efficient > c.guaranteed)
        c.efficient = c.lowest;
    *out = c;
    return true;
}

bool cpu_power_profile_request(uint32_t profile, const struct hwp_caps *c, struct hwp_request *out)
{
    memset(out, 0, sizeof *out);
    switch (profile) {
    case HWINFO_PROFILE_SAVER:
        *out = (struct hwp_request){ c->lowest, c->guaranteed, 0, CPU_POWER_EPP_SAVER };
        return true;
    case HWINFO_PROFILE_BALANCED:
        *out = (struct hwp_request){ c->lowest, c->highest, 0, CPU_POWER_EPP_BALANCED };
        return true;
    case HWINFO_PROFILE_PERFORMANCE:
        *out = (struct hwp_request){ c->efficient, c->highest, 0, CPU_POWER_EPP_PERFORMANCE };
        return true;
    }
    return false;
}

uint64_t cpu_power_request_value(const struct hwp_request *r)
{
    return (uint64_t)r->min | (uint64_t)r->max << 8 | (uint64_t)r->desired << 16 |
           (uint64_t)r->epp << 24;
}

uint32_t cpu_power_profile_epb(uint32_t profile)
{
    switch (profile) {
    case HWINFO_PROFILE_SAVER:       return CPU_POWER_EPB_SAVER;
    case HWINFO_PROFILE_PERFORMANCE: return CPU_POWER_EPB_PERFORMANCE;
    default:                         return CPU_POWER_EPB_BALANCED;
    }
}

uint32_t cpu_power_effective(uint32_t chosen, bool saver_on_battery, bool on_battery)
{
    if (saver_on_battery && on_battery)
        return HWINFO_PROFILE_SAVER;
    return chosen < HWINFO_PROFILE_COUNT ? chosen : HWINFO_PROFILE_BALANCED;
}

const char *cpu_power_profile_name(uint32_t profile)
{
    switch (profile) {
    case HWINFO_PROFILE_SAVER:       return "Power saver";
    case HWINFO_PROFILE_BALANCED:    return "Balanced";
    case HWINFO_PROFILE_PERFORMANCE: return "Performance";
    default:                         return "?";
    }
}

/* -------------------------------------------------------- the service -- */

/* What is wanted (state_lock), and what each processor did with it. */
static struct spinlock state_lock = SPINLOCK_INIT("cpu power");
static uint32_t chosen = HWINFO_PROFILE_BALANCED;
static bool saver_on_battery = true;
static bool on_battery;
static volatile uint32_t in_force = HWINFO_PROFILE_BALANCED;
static volatile uint64_t generation;    /* 0: not started; +1 per change      */
static bool started;
static bool hwp_by_firmware;            /* HWP was on before Kovalen looked   */

struct cpu_slot {
    volatile uint64_t applied;          /* the generation this processor took */
    bool     hwp_on;
    bool     ok;                        /* its writes worked                  */
    struct hwp_caps caps;
    struct hwp_request request;
    uint32_t epb;                       /* HWINFO_POWER_UNKNOWN: not written  */
} __attribute__((aligned(64)));
static struct cpu_slot slots[MAX_CPUS];

/* On this processor, interrupts off: switch HWP on (if the firmware
 * didn't), read its capabilities, write the profile's request and hint. */
static void apply_here(uint64_t gen)
{
    uint32_t index = this_cpu_index();
    if (index >= MAX_CPUS)
        return;
    struct cpu_slot *s = &slots[index];
    const struct cpu_power_features *f = my_features();
    uint32_t profile = in_force;
    bool ok = true;
    s->epb = HWINFO_POWER_UNKNOWN;
    if (f->intel && f->hwp) {
        uint64_t pm = 0;
        bool read = msr_read_safe(MSR_IA32_PM_ENABLE, &pm) == 0;
        s->hwp_on = read && (pm & 1);
        if (read && !s->hwp_on && !nohwp)
            s->hwp_on = cpu_power_wrmsr(MSR_IA32_PM_ENABLE, 1) == 0;
        uint64_t caps_value = 0;
        if (s->hwp_on && !nohwp && msr_read_safe(MSR_IA32_HWP_CAPABILITIES, &caps_value) == 0 &&
            cpu_power_caps_decode(caps_value, &s->caps) &&
            cpu_power_profile_request(profile, &s->caps, &s->request)) {
            ok = cpu_power_wrmsr(MSR_IA32_HWP_REQUEST, cpu_power_request_value(&s->request)) == 0;
        } else if (s->hwp_on) {
            uint64_t now = 0;           /* nohwp, or no capabilities: as it is */
            if (msr_read_safe(MSR_IA32_HWP_CAPABILITIES, &caps_value) == 0)
                cpu_power_caps_decode(caps_value, &s->caps);
            if (msr_read_safe(MSR_IA32_HWP_REQUEST, &now) == 0)
                s->request = (struct hwp_request){ (uint8_t)now, (uint8_t)(now >> 8),
                                                   (uint8_t)(now >> 16), (uint8_t)(now >> 24) };
            ok = nohwp;
        } else {
            ok = nohwp;
        }
    }
    if (f->intel && f->epb && !nohwp) {
        uint32_t epb = cpu_power_profile_epb(profile);
        if (cpu_power_wrmsr(MSR_IA32_ENERGY_PERF_BIAS, epb) == 0)
            s->epb = epb;
        else
            ok = false;
    }
    s->ok = ok;
    __atomic_store_n(&s->applied, gen, __ATOMIC_RELEASE);
}

void cpu_power_tick(void)
{
    uint64_t gen = __atomic_load_n(&generation, __ATOMIC_ACQUIRE);
    uint32_t index = this_cpu_index();
    if (__builtin_expect(gen == 0 || index >= MAX_CPUS || slots[index].applied == gen, 1))
        return;
    apply_here(gen);
}

/* A new profile in force (state_lock held by the caller, released here):
 * a new generation for the others' ticks, and this processor now. */
static void changed_unlock(uint64_t flags)
{
    uint32_t want = cpu_power_effective(chosen, saver_on_battery, on_battery);
    bool moved = want != in_force || !started;
    if (moved && started)
        klog_info("CPU power: %s%s", cpu_power_profile_name(want),
                  want != chosen ? " (on battery)" : "");
    in_force = want;
    uint64_t gen = 0;
    if (moved && started)
        gen = __atomic_add_fetch(&generation, 1, __ATOMIC_ACQ_REL);
    spin_unlock_irqrestore(&state_lock, flags);
    if (gen != 0) {
        uint64_t f = irq_save();
        apply_here(gen);
        irq_restore(f);
        /* The others at their next tick - or now, for an idle one whose
         * tick is stopped (drivers/timer.c, TICKLESS IDLE). */
        timer_kick_tickless();
    }
}

int cpu_power_set_profile(uint32_t profile)
{
    if (profile >= HWINFO_PROFILE_COUNT)
        return -EINVAL;
    uint64_t flags = spin_lock_irqsave(&state_lock);
    chosen = profile;
    changed_unlock(flags);
    return 0;
}

int cpu_power_set_saver_on_battery(bool on)
{
    uint64_t flags = spin_lock_irqsave(&state_lock);
    saver_on_battery = on;
    changed_unlock(flags);
    return 0;
}

void cpu_power_set_on_battery(bool battery)
{
    uint64_t flags = spin_lock_irqsave(&state_lock);
    if (on_battery == battery) {
        spin_unlock_irqrestore(&state_lock, flags);
        return;
    }
    on_battery = battery;
    changed_unlock(flags);
}

void cpu_power_init(void)
{
    nohwp = boot_cmdline_has("nohwp");
    const struct cpu_power_features *f = my_features();
    uint64_t pm = 0;
    hwp_by_firmware = f->intel && f->hwp && msr_read_safe(MSR_IA32_PM_ENABLE, &pm) == 0 &&
                      (pm & 1);
    uint64_t flags = spin_lock_irqsave(&state_lock);
    started = true;
    in_force = cpu_power_effective(chosen, saver_on_battery, on_battery);
    uint64_t gen = __atomic_add_fetch(&generation, 1, __ATOMIC_ACQ_REL);
    spin_unlock_irqrestore(&state_lock, flags);
    flags = irq_save();
    apply_here(gen);
    irq_restore(flags);
    const struct cpu_slot *me = &slots[this_cpu_index()];
    if (nohwp) {
        klog_info("CPU power: boot option nohwp - no power register is written%s",
                  hwp_by_firmware ? " (the firmware has HWP on)" : "");
    } else if (f->intel && f->hwp) {
        klog_info("CPU power: Speed Shift (HWP) %s%s; performance %u-%u (efficient %u, "
                  "guaranteed %u); %s",
                  me->hwp_on ? "on" : "could not be switched on",
                  hwp_by_firmware ? " (the firmware had it on)" : "", me->caps.lowest,
                  me->caps.highest, me->caps.efficient, me->caps.guaranteed,
                  cpu_power_profile_name(in_force));
    } else {
        klog_detail("CPU power: no Speed Shift (HWP) here: the firmware keeps the clock%s",
                    f->intel && f->epb ? "; the energy hint (EPB) is set" : "");
    }
}

void cpu_power_report(struct hwinfo_cpu_power *out)
{
    const struct cpu_power_features *f = my_features();
    uint64_t flags = spin_lock_irqsave(&state_lock);
    out->profile = in_force;
    out->profile_chosen = chosen;
    out->saver_on_battery = saver_on_battery ? 1 : 0;
    if (on_battery)
        out->flags |= HWINFO_CPUPM_ON_BATTERY;
    uint64_t gen = generation;
    spin_unlock_irqrestore(&state_lock, flags);
    if (f->intel && f->hwp)
        out->flags |= HWINFO_CPUPM_HWP;
    if (f->intel && f->epp)
        out->flags |= HWINFO_CPUPM_EPP;
    if (f->intel && f->epb)
        out->flags |= HWINFO_CPUPM_EPB;
    if (hwp_by_firmware)
        out->flags |= HWINFO_CPUPM_HWP_FIRMWARE;
    if (nohwp)
        out->flags |= HWINFO_CPUPM_NOHWP;
    if (timer_nohz_somewhere())
        out->flags |= HWINFO_CPUPM_TICKLESS;
    if (boot_cmdline_has("nohz=off"))
        out->flags |= HWINFO_CPUPM_NOHZ_OFF;
    out->tickless_max_ms = (uint32_t)(timer_nohz_max_ns() / 1000000);
    out->epb = HWINFO_POWER_UNKNOWN;
    uint32_t online = 0, applied = 0;
    bool first = true;
    for (uint32_t i = 0; i < MAX_CPUS; i++) {
        struct cpu *c = cpu_at(i);
        if (c == NULL || !(c->online || i == 0))
            continue;
        online++;
        const struct cpu_slot *s = &slots[i];
        if (gen != 0 && __atomic_load_n(&s->applied, __ATOMIC_ACQUIRE) == gen && s->ok)
            applied++;
        if (first) {                    /* the boot processor's values */
            first = false;
            if (s->hwp_on)
                out->flags |= HWINFO_CPUPM_HWP_ON;
            out->hwp_highest = s->caps.highest;
            out->hwp_guaranteed = s->caps.guaranteed;
            out->hwp_efficient = s->caps.efficient;
            out->hwp_lowest = s->caps.lowest;
            out->req_min = s->request.min;
            out->req_max = s->request.max;
            out->req_desired = s->request.desired;
            out->req_epp = s->request.epp;
            out->epb = s->epb;
        }
    }
    out->cpus_online = online;
    out->cpus_applied = applied;
    out->msr_refused = __atomic_load_n(&refused_count, __ATOMIC_RELAXED);
    out->msr_faults = __atomic_load_n(&fault_count, __ATOMIC_RELAXED);
}

/*
 * power_cmds.c - `power`: the processor's power management (PLAN.md, K
 * step C): the profile, Speed Shift (HWP), the idle states with the time
 * spent in each, the tick (tickless idle: each processor's timer
 * interrupts per second and average sleep over half a second) and every
 * processor's clock over a quarter second.
 *
 *   power                            everything (anyone)
 *   power saver|balanced|performance the profile (root, or the person
 *                                    logged in - as SYS_POWER_POLICY)
 *   power battery-saver on|off       Power saver while on battery
 *   power report [seconds] [file]    record the power kit's figures
 *                                    (power_report.c, docs/POWER.md)
 *
 * A profile set here holds until it is set again; the desktop hands the
 * one in Settings > Power ([power] profile) to the kernel at each login.
 * Only a profile goes in: no register can be named (cpu_power.h).
 */
#include "shell/power_cmds.h"
#include "shell/power_report.h"
#include "arch/x86_64/cpu_power.h"
#include "arch/x86_64/cpu_idle.h"
#include "drivers/sensors/sensors.h"
#include "proc/cred.h"
#include "proc/syscall_audio.h"
#include "sched/thread.h"
#include "drivers/timer.h"
#include "arch/x86_64/percpu.h"
#include "arch/x86_64/smp.h"
#include "mm/kheap.h"
#include "lib/kprintf.h"
#include "lib/string.h"
#include "lib/errno.h"

static void report(struct hwinfo_cpu_power *out)
{
    memset(out, 0, sizeof *out);
    cpu_power_report(out);
    cpu_idle_report(out);
}

static void print_profile(const struct hwinfo_cpu_power *p)
{
    kprintf("Profile: %s", cpu_power_profile_name(p->profile));
    if (p->profile != p->profile_chosen)
        kprintf(" (on battery; chosen: %s)", cpu_power_profile_name(p->profile_chosen));
    kprintf("\n  Power saver on battery: %s%s\n", p->saver_on_battery ? "on" : "off",
            (p->flags & HWINFO_CPUPM_ON_BATTERY) ? " (running on the battery now)" : "");
}

static void print_hwp(const struct hwinfo_cpu_power *p)
{
    kprintf("Speed Shift (HWP): ");
    if (!(p->flags & HWINFO_CPUPM_HWP))
        kprintf("not on this processor: the firmware keeps the clock\n");
    else if (p->flags & HWINFO_CPUPM_HWP_ON)
        kprintf("on%s%s\n", (p->flags & HWINFO_CPUPM_HWP_FIRMWARE) ? " (the firmware had it on)"
                                                                   : " (switched on by Kovalen)",
                (p->flags & HWINFO_CPUPM_NOHWP) ? "; boot option nohwp: not changed" : "");
    else
        kprintf("off%s\n", (p->flags & HWINFO_CPUPM_NOHWP) ? " (boot option nohwp)" : "");
    if (p->hwp_highest != 0)
        kprintf("  Performance: lowest %u, most efficient %u, guaranteed %u, highest %u "
                "(x 100 MHz)\n", p->hwp_lowest, p->hwp_efficient, p->hwp_guaranteed,
                p->hwp_highest);
    if (p->flags & HWINFO_CPUPM_HWP_ON)
        kprintf("  Request: min %u, max %u, desired %s, EPP 0x%02x%s\n", p->req_min, p->req_max,
                p->req_desired ? "set" : "auto", p->req_epp,
                (p->flags & HWINFO_CPUPM_EPP) ? "" : " (no EPP field: EPB counts)");
    if (p->flags & HWINFO_CPUPM_EPB)
        kprintf("  Energy hint (EPB): %s%u\n", p->epb == HWINFO_POWER_UNKNOWN ? "not written" : "",
                p->epb == HWINFO_POWER_UNKNOWN ? 0 : p->epb);
    kprintf("  Processors running the profile: %u of %u", p->cpus_applied, p->cpus_online);
    if (p->msr_refused || p->msr_faults)
        kprintf("; writes refused: %u by the allowlist, %u by the processor", p->msr_refused,
                p->msr_faults);
    kprintf("\n");
}

static void print_idle(const struct hwinfo_cpu_power *p)
{
    static const char *const sources[] = { "hlt only", "CPUID leaf 5", "the firmware's _CST" };
    kprintf("Idle: %s; MWAIT %s, ARAT %s%s%s\n",
            p->idle_source < 3 ? sources[p->idle_source] : "?",
            (p->flags & HWINFO_CPUPM_MWAIT) ? "yes" : "no",
            (p->flags & HWINFO_CPUPM_ARAT) ? "yes" : "no",
            (p->flags & HWINFO_CPUPM_IDLE_HALT) ? "; boot option idle=halt" : "",
            (p->flags & HWINFO_CPUPM_OSC) ? "; _OSC/_PDC told" : "");
    uint64_t total = 0;
    for (uint32_t i = 0; i < p->cstate_count && i < HWINFO_CSTATES_MAX; i++)
        total += p->cstates[i].residency_us;
    kprintf("  %-6s %-6s %9s %9s %12s %14s %6s\n", "State", "Hint", "Latency", "Target",
            "Entered", "Time", "Share");
    for (uint32_t i = 0; i < p->cstate_count && i < HWINFO_CSTATES_MAX; i++) {
        const struct hwinfo_cstate *s = &p->cstates[i];
        char hint[8];
        if (s->mwait_hint == HWINFO_CSTATE_HLT)
            strlcpy(hint, "hlt", sizeof hint);
        else
            ksnprintf(hint, sizeof hint, "0x%02x", s->mwait_hint);
        uint64_t share = total ? s->residency_us * 1000 / total : 0;
        kprintf("  %-6s %-6s %6u us %6u us %12lu %11lu ms %3lu.%lu%%\n", s->name, hint,
                s->latency_us, s->target_us, s->usage, s->residency_us / 1000, share / 10,
                share % 10);
    }
}

/* Tickless idle (drivers/timer.c): each processor's timer interrupts per
 * second and its average idle sleep, over half a second. */
static void print_tickless(const struct hwinfo_cpu_power *p)
{
    kprintf("Tick: %s", (p->flags & HWINFO_CPUPM_TICKLESS) ? "tickless idle" : "1 ms on every "
            "processor");
    if (p->flags & HWINFO_CPUPM_TICKLESS)
        kprintf(" (an idle processor's tick waits for its next event, at most %u ms)",
                p->tickless_max_ms);
    else if (p->flags & HWINFO_CPUPM_NOHZ_OFF)
        kprintf(" (boot option nohz=off)");
    kprintf("\n");
    /* Every processor (audit 13: the first 16 only, in a static array a
     * second `power` could overwrite); the samples are this call's own. */
    enum { N = MAX_CPUS };
    struct sample {
        uint64_t irqs, sleeps, slept_ns, ticks;
    } *before = kzalloc(N * sizeof *before);
    if (before == NULL) {
        kprintf("  (out of memory for the per-processor figures)\n");
        return;
    }
    uint64_t online = smp_online_cpus();
    for (uint32_t i = 0; i < N; i++) {
        struct cpu *c = cpu_at(i);
        struct timer_cpu_stats ts;
        timer_cpu_stats(i, &ts);
        before[i].irqs = c != NULL ? c->timer_ticks : 0;
        before[i].ticks = ts.ticks;
        cpu_idle_cpu_totals(i, &before[i].sleeps, &before[i].slept_ns);
    }
    uint64_t start = timer_uptime_ns();
    thread_sleep_ms(500);
    uint64_t ms = (timer_uptime_ns() - start) / 1000000;
    if (ms == 0)
        ms = 1;
    kprintf("  Over %lu ms: timer interrupts (of them ticks) per second, average idle sleep\n",
            ms);
    for (uint32_t i = 0; i < N; i++) {
        struct cpu *c = cpu_at(i);
        if (c == NULL || !((online >> i) & 1))
            continue;
        struct timer_cpu_stats ts;
        timer_cpu_stats(i, &ts);
        uint64_t sleeps, slept_ns;
        cpu_idle_cpu_totals(i, &sleeps, &slept_ns);
        uint64_t irqs = (c->timer_ticks - before[i].irqs) * 1000 / ms;
        uint64_t ticks = (ts.ticks - before[i].ticks) * 1000 / ms;
        kprintf("  CPU %-2u %6lu/s (%lu/s ticks)", i, irqs, ticks);
        if (sleeps > before[i].sleeps) {
            uint64_t us = (slept_ns - before[i].slept_ns) / 1000 / (sleeps - before[i].sleeps);
            kprintf(", sleeps of %lu.%lu ms", us / 1000, us % 1000 / 100);
        } else {
            kprintf(", no sleep");
        }
        kprintf("%s\n", !ts.tickless ? " (always ticks)" : ts.stopped ? ", tick stopped now" : "");
    }
    kfree(before);
}

/* Each processor's clock: APERF/MPERF twice, a quarter second apart. */
static void print_clocks(void)
{
    struct hwinfo_cpu *a = kzalloc(sizeof *a), *b = kzalloc(sizeof *b);
    if (a == NULL || b == NULL) {
        kfree(a);
        kfree(b);
        return;
    }
    cpu_sensors_read(a);
    thread_sleep_ms(250);
    cpu_sensors_read(b);
    if (!(b->msr_valid & HWINFO_MSR_APERF_MPERF) || b->tsc_hz == 0) {
        kprintf("Clocks: this processor has no APERF/MPERF counters\n");
        goto out;
    }
    kprintf("Clocks over 0.25 s (APERF/MPERF): while running, and the share of time awake\n");
    for (uint32_t i = 0; i < b->core_count && i < HWINFO_CPUS_MAX; i++) {
        const struct hwinfo_core *n = &b->cores[i], *o = NULL;
        for (uint32_t k = 0; k < a->core_count && k < HWINFO_CPUS_MAX; k++)
            if (a->cores[k].index == n->index)
                o = &a->cores[k];
        kprintf("  CPU %-2u ", n->index);
        if (o == NULL || !(n->valid & HWINFO_CORE_ANSWERED) ||
            !(o->valid & HWINFO_CORE_APERF_MPERF) || n->mperf <= o->mperf ||
            n->tsc <= o->tsc || n->aperf < o->aperf) {
            kprintf("asleep the whole time, or no answer\n");
            continue;
        }
        uint64_t da = n->aperf - o->aperf, dm = n->mperf - o->mperf, dt = n->tsc - o->tsc;
        uint64_t mhz = (b->tsc_hz / 1000) * (da / 1000) / (dm / 1000 ? dm / 1000 : 1) / 1000;
        uint64_t awake = dm * 1000 / dt;
        kprintf("%5lu MHz, awake %3lu.%lu%%\n", mhz, awake / 10, awake % 10);
    }
out:
    kfree(a);
    kfree(b);
}

static int set(uint32_t op, uint32_t value)
{
    struct cred me = cred_current();
    if (!audio_may_change_volume(&me)) {
        kprintf("power: only root or the person logged in may change it\n");
        return -EPERM;
    }
    int rc = op == 0 ? cpu_power_set_profile(value) : cpu_power_set_saver_on_battery(value != 0);
    if (rc < 0)
        kprintf("power: %d\n", rc);
    return rc;
}

void cmd_power(const char *args)
{
    while (*args == ' ')
        args++;
    if (strcmp(args, "saver") == 0 || strcmp(args, "power-saver") == 0) {
        set(0, HWINFO_PROFILE_SAVER);
    } else if (strcmp(args, "balanced") == 0) {
        set(0, HWINFO_PROFILE_BALANCED);
    } else if (strcmp(args, "performance") == 0) {
        set(0, HWINFO_PROFILE_PERFORMANCE);
    } else if (strcmp(args, "battery-saver on") == 0) {
        set(1, 1);
    } else if (strcmp(args, "battery-saver off") == 0) {
        set(1, 0);
    } else if (strncmp(args, "report", 6) == 0 && (args[6] == '\0' || args[6] == ' ')) {
        power_report(args + 6);
        return;
    } else if (args[0] != '\0') {
        kprintf("Usage: power                       profile, Speed Shift, idle states, clocks\n"
                "       power saver|balanced|performance\n"
                "       power battery-saver on|off  Power saver while on battery\n"
                "       power report [seconds] [file]  record where the power goes "
                "(docs/POWER.md)\n");
        return;
    }
    struct hwinfo_cpu_power p;
    report(&p);
    print_profile(&p);
    if (args[0] != '\0')
        return;
    print_hwp(&p);
    print_idle(&p);
    print_tickless(&p);
    print_clocks();
}

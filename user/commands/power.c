/*
 * power - the processor's power management (G8d: the kernel shell's
 * `power`, as a program): the profile, Speed Shift (HWP), the idle states
 * with the time spent in each, the tick, and each processor's clock.
 *
 *   power                             everything (anyone)
 *   power saver|balanced|performance  the profile
 *   power battery-saver on|off        Power saver while on the battery
 *   power state                       a shutdown on its way (its phase and
 *                                     what it waits for) and how the last
 *                                     one ended (K1101, K1105)
 *
 * What it reads: HWINFO_POWER's processor part (the profile, HWP, the
 * idle states; for anyone but root their counts are a copy up to a
 * second old, K508), HWINFO_WAKEUPS twice half a second apart (each
 * processor's timer interrupts and idle sleeps per second) and HWINFO_CPU
 * twice a quarter second apart (APERF/MPERF: the clock while running and
 * the share of time awake). The kernel shell's version also showed the
 * ticks among the timer interrupts and the average sleep; those counters
 * are not in any answer, so the rates here are what the system calls say.
 *
 * Who may change it: the kernel decides (SYS_POWER_POLICY: root or the
 * person logged in; never an agent, docs/AGENTS.md). Only a profile goes
 * in: no register can be named.
 *
 * KEPT (K207): once the kernel has taken a change, it is saved where
 * Settings > Power and the battery flyout save it - [power] profile and
 * saver_on_battery in /config/desktop.conf, which the desktop hands to
 * the kernel at each login (and at once, when it sees the file change).
 * Only into the caller's own settings: /config must belong to the
 * account running the command (the person logged in, or root logged in
 * as root). Root through sudo in someone else's session changes the
 * running profile but does not write that person's file (it would leave
 * a file of root's among theirs); with nobody logged in there is no
 * /config. Both are said, and --json has "kept": false and why.
 *
 * `power report [seconds] [file]`: the power kit's recorder (docs/POWER.md),
 * in power_report.h.
 */
#include "command.h"
#include "settings.h"

static struct command c = {
    .name = "power",
    .group = HELP_GROUP_POWER,
    .usage = "power [saver|balanced|performance | battery-saver on|off | state | "
             "report [SECONDS] [FILE]]",
    .about = "Prints the processor's power management, or sets the profile.",
    .options = COMMAND_JSON | COMMAND_PREVIEW,
};

#include "power_report.h"

static const char *const profile_names[HWINFO_PROFILE_COUNT] = {
    [HWINFO_PROFILE_SAVER] = "Power saver",
    [HWINFO_PROFILE_BALANCED] = "Balanced",
    [HWINFO_PROFILE_PERFORMANCE] = "Performance",
};
static const char *const profile_words[HWINFO_PROFILE_COUNT] = {
    [HWINFO_PROFILE_SAVER] = "saver",
    [HWINFO_PROFILE_BALANCED] = "balanced",
    [HWINFO_PROFILE_PERFORMANCE] = "performance",
};

static const char *profile_name(uint32_t p)
{
    return p < HWINFO_PROFILE_COUNT ? profile_names[p] : "?";
}

/* ---------------------------------------------------------- reading -- */

static void print_profile(const struct hwinfo_cpu_power *p)
{
    if (c.json) {
        json_string(&c, "profile", p->profile < HWINFO_PROFILE_COUNT
                                       ? profile_words[p->profile] : "?");
        json_string(&c, "profile_chosen", p->profile_chosen < HWINFO_PROFILE_COUNT
                                              ? profile_words[p->profile_chosen] : "?");
        json_bool(&c, "saver_on_battery", p->saver_on_battery != 0);
        json_bool(&c, "on_battery", (p->flags & HWINFO_CPUPM_ON_BATTERY) != 0);
        return;
    }
    command_print(&c, "Profile: %s", profile_name(p->profile));
    if (p->profile != p->profile_chosen)
        command_print(&c, " (on battery; chosen: %s)", profile_name(p->profile_chosen));
    command_print(&c, "\n  Power saver on battery: %s%s\n", p->saver_on_battery ? "on" : "off",
                  (p->flags & HWINFO_CPUPM_ON_BATTERY) ? " (running on the battery now)" : "");
}

static void print_hwp(const struct hwinfo_cpu_power *p)
{
    bool has = (p->flags & HWINFO_CPUPM_HWP) != 0, on = (p->flags & HWINFO_CPUPM_HWP_ON) != 0;
    if (c.json) {
        json_object(&c, "hwp");
        json_bool(&c, "present", has);
        json_bool(&c, "on", on);
        json_bool(&c, "firmware_had_it_on", (p->flags & HWINFO_CPUPM_HWP_FIRMWARE) != 0);
        json_bool(&c, "nohwp", (p->flags & HWINFO_CPUPM_NOHWP) != 0);
        if (p->hwp_highest != 0) {
            json_uint(&c, "lowest", p->hwp_lowest);
            json_uint(&c, "efficient", p->hwp_efficient);
            json_uint(&c, "guaranteed", p->hwp_guaranteed);
            json_uint(&c, "highest", p->hwp_highest);
        }
        if (on) {
            json_uint(&c, "request_min", p->req_min);
            json_uint(&c, "request_max", p->req_max);
            json_uint(&c, "request_epp", p->req_epp);
        }
        json_end_object(&c);
        json_uint(&c, "cpus_applied", p->cpus_applied);
        json_uint(&c, "cpus_online", p->cpus_online);
        json_uint(&c, "writes_refused", p->msr_refused);
        json_uint(&c, "writes_faulted", p->msr_faults);
        return;
    }
    command_print(&c, "Speed Shift (HWP): ");
    if (!has)
        command_print(&c, "not on this processor: the firmware keeps the clock\n");
    else if (on)
        command_print(&c, "on%s%s\n", (p->flags & HWINFO_CPUPM_HWP_FIRMWARE)
                                          ? " (the firmware had it on)"
                                          : " (switched on by Kovalen)",
                      (p->flags & HWINFO_CPUPM_NOHWP) ? "; boot option nohwp: not changed" : "");
    else
        command_print(&c, "off%s\n", (p->flags & HWINFO_CPUPM_NOHWP) ? " (boot option nohwp)"
                                                                     : "");
    if (p->hwp_highest != 0)
        command_print(&c, "  Performance: lowest %u, most efficient %u, guaranteed %u, "
                          "highest %u (x 100 MHz)\n",
                      p->hwp_lowest, p->hwp_efficient, p->hwp_guaranteed, p->hwp_highest);
    if (on)
        command_print(&c, "  Request: min %u, max %u, desired %s, EPP 0x%02x%s\n", p->req_min,
                      p->req_max, p->req_desired ? "set" : "auto", p->req_epp,
                      (p->flags & HWINFO_CPUPM_EPP) ? "" : " (no EPP field: EPB counts)");
    if (p->flags & HWINFO_CPUPM_EPB) {
        if (p->epb == HWINFO_POWER_UNKNOWN)
            command_print(&c, "  Energy hint (EPB): not written\n");
        else
            command_print(&c, "  Energy hint (EPB): %u\n", p->epb);
    }
    command_print(&c, "  Processors running the profile: %u of %u", p->cpus_applied,
                  p->cpus_online);
    if (p->msr_refused || p->msr_faults)
        command_print(&c, "; writes refused: %u by the allowlist, %u by the processor",
                      p->msr_refused, p->msr_faults);
    command_print(&c, "\n");
}

static void print_idle(const struct hwinfo_power *pw)
{
    const struct hwinfo_cpu_power *p = &pw->cpu;
    /* K508: for anyone but root the counts are a copy read at most once a
     * second (version 3 says when). */
    bool kept = (p->flags & HWINFO_CPUPM_IDLE_KEPT) != 0;
    uint64_t now_us = uptime_ms() * 1000;
    uint64_t age_ms = pw->h.version >= 3 && now_us > pw->cpu_idle_sampled_us
                          ? (now_us - pw->cpu_idle_sampled_us) / 1000 : 0;
    static const char *const sources[] = {
        [HWINFO_IDLE_HLT] = "hlt only",
        [HWINFO_IDLE_CPUID] = "CPUID leaf 5",
        [HWINFO_IDLE_CST] = "the firmware's _CST",
    };
    const char *source = p->idle_source < 3 ? sources[p->idle_source] : "?";
    uint32_t count = p->cstate_count < HWINFO_CSTATES_MAX ? p->cstate_count
                                                          : HWINFO_CSTATES_MAX;
    uint64_t total = 0;
    for (uint32_t i = 0; i < count; i++)
        total += p->cstates[i].residency_us;
    if (c.json) {
        json_object(&c, "idle");
        json_string(&c, "source", source);
        json_bool(&c, "mwait", (p->flags & HWINFO_CPUPM_MWAIT) != 0);
        json_bool(&c, "arat", (p->flags & HWINFO_CPUPM_ARAT) != 0);
        json_bool(&c, "kept", kept);
        if (kept)
            json_uint(&c, "read_ms_ago", age_ms);
        json_array(&c, "states");
    } else {
        command_print(&c, "Idle: %s; MWAIT %s, ARAT %s%s%s\n", source,
                      (p->flags & HWINFO_CPUPM_MWAIT) ? "yes" : "no",
                      (p->flags & HWINFO_CPUPM_ARAT) ? "yes" : "no",
                      (p->flags & HWINFO_CPUPM_IDLE_HALT) ? "; boot option idle=halt" : "",
                      (p->flags & HWINFO_CPUPM_OSC) ? "; _OSC/_PDC told" : "");
        if (kept)
            command_print(&c, "  Counts read %lu ms ago (a copy taken at most once a second; "
                              "live for root)\n", (unsigned long)age_ms);
        command_print(&c, "  %-6s %-6s %9s %9s %12s %14s %6s\n", "State", "Hint", "Latency",
                      "Target", "Entered", "Time", "Share");
    }
    for (uint32_t i = 0; i < count; i++) {
        struct hwinfo_cstate s = p->cstates[i];
        s.name[sizeof s.name - 1] = '\0';
        char hint[12];
        if (s.mwait_hint == HWINFO_CSTATE_HLT)
            snprintf(hint, sizeof hint, "hlt");
        else
            snprintf(hint, sizeof hint, "0x%02x", s.mwait_hint);
        uint64_t share = total ? s.residency_us * 1000 / total : 0;
        if (c.json) {
            json_object(&c, NULL);
            json_string(&c, "name", s.name);
            json_string(&c, "hint", hint);
            json_uint(&c, "latency_us", s.latency_us);
            json_uint(&c, "target_us", s.target_us);
            json_uint(&c, "entered", s.usage);
            json_uint(&c, "residency_us", s.residency_us);
            json_end_object(&c);
        } else {
            command_print(&c, "  %-6s %-6s %6u us %6u us %12lu %11lu ms %3lu.%lu%%\n", s.name,
                          hint, s.latency_us, s.target_us, (unsigned long)s.usage,
                          (unsigned long)(s.residency_us / 1000), (unsigned long)(share / 10),
                          (unsigned long)(share % 10));
        }
    }
    if (c.json) {
        json_end_array(&c);
        json_end_object(&c);
    }
}

/* Each processor's timer interrupts and idle sleeps per second, over half
 * a second (HWINFO_WAKEUPS twice). */
static void print_tick(const struct hwinfo_cpu_power *p)
{
    bool tickless = (p->flags & HWINFO_CPUPM_TICKLESS) != 0;
    static struct hwinfo_wakeups before, after;
    bool read = hwinfo(HWINFO_WAKEUPS, &before, sizeof before, 0) >= 0;
    uint64_t start = uptime_ms();
    if (read) {
        sleep_ms(500);
        read = hwinfo(HWINFO_WAKEUPS, &after, sizeof after, 0) >= 0;
    }
    uint64_t ms = uptime_ms() - start;
    if (ms == 0)
        ms = 1;
    if (c.json) {
        json_object(&c, "tick");
        json_bool(&c, "tickless", tickless);
        json_bool(&c, "nohz_off", (p->flags & HWINFO_CPUPM_NOHZ_OFF) != 0);
        if (tickless)
            json_uint(&c, "longest_without_tick_ms", p->tickless_max_ms);
        json_uint(&c, "sampled_ms", ms);
        /* K494: anyone but root gets counts in steps of 16. */
        json_bool(&c, "coarse", read && (after.h.flags & HWINFO_FLAG_COARSE) != 0);
        json_array(&c, "cpus");
    } else {
        command_print(&c, "Tick: %s", tickless ? "tickless idle" : "1 ms on every processor");
        if (tickless)
            command_print(&c, " (an idle processor's tick waits for its next event, at most "
                              "%u ms)", p->tickless_max_ms);
        else if (p->flags & HWINFO_CPUPM_NOHZ_OFF)
            command_print(&c, " (boot option nohz=off)");
        command_print(&c, "\n");
        if (read)
            command_print(&c, "  Over %lu ms: timer interrupts and idle sleeps per second%s\n",
                          (unsigned long)ms,
                          (after.h.flags & HWINFO_FLAG_COARSE)
                              ? " (counted in steps of 16, exact for root)" : "");
        else
            command_print(&c, "  The kernel did not say how often each processor wakes\n");
    }
    uint32_t count = read ? (after.cpu_count < HWINFO_CPUS_MAX ? after.cpu_count
                                                               : HWINFO_CPUS_MAX)
                          : 0;
    for (uint32_t i = 0; i < count; i++) {
        const struct hwinfo_wakeup_cpu *n = &after.cpus[i], *o = NULL;
        for (uint32_t k = 0; k < before.cpu_count && k < HWINFO_CPUS_MAX; k++)
            if (before.cpus[k].index == n->index)
                o = &before.cpus[k];
        if (o == NULL || n->timer_interrupts < o->timer_interrupts ||
            n->idle_sleeps < o->idle_sleeps)
            continue;
        uint64_t irqs = (n->timer_interrupts - o->timer_interrupts) * 1000 / ms;
        uint64_t sleeps = (n->idle_sleeps - o->idle_sleeps) * 1000 / ms;
        if (c.json) {
            json_object(&c, NULL);
            json_uint(&c, "cpu", n->index);
            json_uint(&c, "timer_interrupts_per_s", irqs);
            json_uint(&c, "idle_sleeps_per_s", sleeps);
            json_end_object(&c);
        } else {
            command_print(&c, "  CPU %-2u %6lu/s timer, %6lu/s idle sleeps\n", n->index,
                          (unsigned long)irqs, (unsigned long)sleeps);
        }
    }
    if (c.json) {
        json_end_array(&c);
        json_end_object(&c);
    }
}

/* Each processor's clock: APERF/MPERF twice, a quarter second apart. */
static void print_clocks(void)
{
    static struct hwinfo_cpu a, b;
    bool read = hwinfo(HWINFO_CPU, &a, sizeof a, 0) >= 0;
    if (read) {
        sleep_ms(250);
        read = hwinfo(HWINFO_CPU, &b, sizeof b, 0) >= 0;
    }
    bool counters = read && (b.msr_valid & HWINFO_MSR_APERF_MPERF) && b.tsc_hz != 0;
    if (c.json) {
        json_object(&c, "clocks");
        json_bool(&c, "measured", counters);
        json_array(&c, "cpus");
    } else if (!read) {
        command_print(&c, "Clocks: the kernel did not answer\n");
    } else if (!counters) {
        command_print(&c, "Clocks: this processor has no APERF/MPERF counters\n");
    } else {
        command_print(&c, "Clocks over 0.25 s (APERF/MPERF): while running, and the share of "
                          "time awake\n");
    }
    uint32_t count = counters ? (b.core_count < HWINFO_CPUS_MAX ? b.core_count
                                                                : HWINFO_CPUS_MAX)
                              : 0;
    for (uint32_t i = 0; i < count; i++) {
        const struct hwinfo_core *n = &b.cores[i], *o = NULL;
        for (uint32_t k = 0; k < a.core_count && k < HWINFO_CPUS_MAX; k++)
            if (a.cores[k].index == n->index)
                o = &a.cores[k];
        bool asleep = o == NULL || !(n->valid & HWINFO_CORE_ANSWERED) ||
                      !(o->valid & HWINFO_CORE_APERF_MPERF) || n->mperf <= o->mperf ||
                      n->tsc <= o->tsc || n->aperf < o->aperf;
        uint64_t mhz = 0, awake = 0;
        if (!asleep) {
            uint64_t da = n->aperf - o->aperf, dm = n->mperf - o->mperf, dt = n->tsc - o->tsc;
            mhz = (b.tsc_hz / 1000) * (da / 1000) / (dm / 1000 ? dm / 1000 : 1) / 1000;
            awake = dm * 1000 / dt;
        }
        if (c.json) {
            json_object(&c, NULL);
            json_uint(&c, "cpu", n->index);
            if (asleep) {
                json_null(&c, "mhz");
            } else {
                json_uint(&c, "mhz", mhz);
                json_uint(&c, "awake_tenths", awake);
            }
            json_end_object(&c);
        } else if (asleep) {
            command_print(&c, "  CPU %-2u asleep the whole time, or no answer\n", n->index);
        } else {
            command_print(&c, "  CPU %-2u %5lu MHz, awake %3lu.%lu%%\n", n->index,
                          (unsigned long)mhz, (unsigned long)(awake / 10),
                          (unsigned long)(awake % 10));
        }
    }
    if (c.json) {
        json_end_array(&c);
        json_end_object(&c);
    }
}

static int show(void)
{
    static struct hwinfo_power p;
    int err = power_status(&p);
    if (err < 0) {
        command_error(&c, err, "can't read the power state");
        return 1;
    }
    if (p.h.size < HWINFO_POWER_V2_SIZE) {
        command_error(&c, -EINVAL, "this kernel does not report the processor's power "
                                   "management");
        return 1;
    }
    print_profile(&p.cpu);
    print_hwp(&p.cpu);
    print_idle(&p);
    print_tick(&p.cpu);
    print_clocks();
    return 0;
}

/* ------------------------------------------------------- the shutdown -- */

/* HWINFO_POWER version 4's `shutdown` (abi/hwinfo.h): the phase's words
 * are shell/power.c's power_phase_name. */
static const char *phase_name(uint32_t p)
{
    static const char *const names[] = {
        "nothing", "initk is stopping the services", "stopping programs",
        "waiting for disk work to end", "saying goodbye to the network",
        "writing and unmounting the volumes", "telling the disks",
        "showing the shutdown screen", "switching off or restarting",
    };
    return p < sizeof names / sizeof names[0] ? names[p] : "?";
}

static const char *phase_word(uint32_t p)
{
    static const char *const words[] = {
        "none", "asked", "programs", "work", "network", "storage", "disks", "hold", "off",
    };
    return p < sizeof words / sizeof words[0] ? words[p] : "?";
}

static const char *action_name(uint32_t a)
{
    return a == POWER_RESTART ? "restart" : a == POWER_OFF ? "switch-off" : "none";
}

static const char *last_word(uint32_t last)
{
    switch (last) {
    case HWINFO_LAST_SHUTDOWN_NOT_READ: return "not_read";
    case HWINFO_LAST_SHUTDOWN_NONE:     return "none";
    case HWINFO_LAST_SHUTDOWN_STOPPED:  return "stopped";
    case HWINFO_LAST_SHUTDOWN_SAVING:   return "saving";
    case HWINFO_LAST_SHUTDOWN_CUT:      return "cut";
    case HWINFO_LAST_SHUTDOWN_DONE:     return "done";
    case HWINFO_LAST_SHUTDOWN_DAMAGED:  return "damaged";
    default:                            return "?";
    }
}

static void print_last(const struct hwinfo_shutdown *s)
{
    const char *by = s->last_asked_by[0] ? s->last_asked_by : "?";
    switch (s->last) {
    case HWINFO_LAST_SHUTDOWN_NOT_READ:
        command_print(&c, "Last shutdown: not read yet (no system disk this start)\n");
        break;
    case HWINFO_LAST_SHUTDOWN_NONE:
        command_print(&c, "Last shutdown: no record (the first start that keeps one, or a "
                          "read-only system disk)\n");
        break;
    case HWINFO_LAST_SHUTDOWN_DAMAGED:
        command_print(&c, "Last shutdown: its record could not be read (see the boot log)\n");
        break;
    case HWINFO_LAST_SHUTDOWN_STOPPED:
        command_print(&c, "Last start: ended without a shutdown after %lu s (the power went, a "
                          "crash, a reset or the power button held)\n",
                      (unsigned long)(s->last_uptime_ms / 1000));
        break;
    case HWINFO_LAST_SHUTDOWN_SAVING:
        command_print(&c, "Last shutdown: the %s asked for by %s did not finish: it stopped "
                          "while %s%s%s (the power went, a reset, or its deadline)\n",
                      action_name(s->last_action), by, phase_name(s->last_phase),
                      s->last_waiting_for[0] ? ": " : "", s->last_waiting_for);
        break;
    case HWINFO_LAST_SHUTDOWN_CUT:
        command_print(&c, "Last shutdown: the %s asked for by %s was cut by its deadline after "
                          "%lu s, stuck %s%s%s\n", action_name(s->last_action), by,
                      (unsigned long)(s->last_save_ms / 1000), phase_name(s->last_phase),
                      s->last_waiting_for[0] ? ": " : "", s->last_waiting_for);
        break;
    case HWINFO_LAST_SHUTDOWN_DONE:
        if (s->last_flags & HWINFO_SHUTDOWN_UNWRITTEN)
            command_print(&c, "Last shutdown: the %s asked for by %s finished, but not "
                              "everything could be written (%s)\n", action_name(s->last_action),
                          by, s->last_unwritten[0] ? s->last_unwritten : "a disk refused");
        else
            command_print(&c, "Last shutdown: clean (the %s%s asked for by %s, saved in %lu ms%s)"
                              "\n", (s->last_flags & HWINFO_SHUTDOWN_URGENT) ? "urgent " : "",
                          action_name(s->last_action), by, (unsigned long)s->last_save_ms,
                          (s->last_flags & HWINFO_SHUTDOWN_IN_USE)
                              ? "; a volume stayed in use, written anyway" : "");
        break;
    default:
        command_print(&c, "Last shutdown: ? (%u)\n", s->last);
        break;
    }
}

static int show_state(void)
{
    static struct hwinfo_power p;
    int err = power_status(&p);
    if (err < 0) {
        command_error(&c, err, "can't read the power state");
        return 1;
    }
    if (p.h.size < sizeof p) {
        command_error(&c, -EINVAL, "this kernel does not report the shutdown's state");
        return 1;
    }
    const struct hwinfo_shutdown *s = &p.shutdown;
    if (c.json) {
        json_object(&c, "now");
        json_string(&c, "phase", phase_word(s->phase));
        json_string(&c, "action", action_name(s->action));
        json_bool(&c, "urgent", (s->flags & HWINFO_SHUTDOWN_URGENT) != 0);
        json_uint(&c, "phase_since_ms", s->phase_since_ms);
        json_uint(&c, "save_since_ms", s->save_since_ms);
        json_string(&c, "asked_by", s->asked_by);
        json_string(&c, "waiting_for", s->waiting_for);
        json_end_object(&c);
        json_object(&c, "last");
        json_string(&c, "ended", last_word(s->last));
        json_string(&c, "action", action_name(s->last_action));
        json_string(&c, "phase", phase_word(s->last_phase));
        json_bool(&c, "urgent", (s->last_flags & HWINFO_SHUTDOWN_URGENT) != 0);
        json_bool(&c, "unwritten", (s->last_flags & HWINFO_SHUTDOWN_UNWRITTEN) != 0);
        json_uint(&c, "volumes_in_use", s->last_busy);
        json_uint(&c, "uptime_ms", s->last_uptime_ms);
        json_uint(&c, "save_ms", s->last_save_ms);
        json_string(&c, "asked_by", s->last_asked_by);
        json_string(&c, "waiting_for", s->last_waiting_for);
        json_string(&c, "disks_unwritten", s->last_unwritten);
        json_end_object(&c);
        return 0;
    }
    if (s->phase == HWINFO_SHUTDOWN_PHASE_NONE)
        command_print(&c, "Shutdown: none on its way\n");
    else
        command_print(&c, "Shutdown: a%s %s asked for by %s; now %s%s%s\n",
                      (s->flags & HWINFO_SHUTDOWN_URGENT) ? "n urgent" : "",
                      action_name(s->action), s->asked_by, phase_name(s->phase),
                      s->waiting_for[0] ? ": waiting for " : "", s->waiting_for);
    print_last(s);
    return 0;
}

/* ---------------------------------------------------------- setting -- */

static int set(uint32_t op, uint32_t value, const char *what)
{
    if (c.preview) {
        if (c.json)
            json_string(&c, "would_set", what);
        else
            command_print(&c, "Would set %s.\n", what);
        return 0;
    }
    int err = power_policy(op, value);
    if (err == -EPERM) {
        command_error(&c, err, "only root or the person logged in may change it");
        return 1;
    }
    if (err < 0) {
        command_error(&c, err, "can't set %s", what);
        return 1;
    }
    if (c.json)
        json_string(&c, "set", what);
    else
        command_print(&c, "Set %s.\n", what);
    return 0;
}

/* The words desktop.conf's [power] profile takes (user/programs/settings/
 * page_power.c, desktop/battery.c read the same). */
static const char *const profile_keys[HWINFO_PROFILE_COUNT] = {
    [HWINFO_PROFILE_SAVER] = "saver",
    [HWINFO_PROFILE_BALANCED] = "balanced",
    [HWINFO_PROFILE_PERFORMANCE] = "performance",
};

/* Save what the kernel has just taken in the caller's own settings
 * (see KEPT at the top). 0 when kept or rightly not kept (said); 1 when
 * the save failed. */
static int keep(uint32_t op, uint32_t value)
{
    const char *why = NULL;
    struct file_info config;
    struct account_entry me;
    int err = file_stat(SETTINGS_FOLDER, &config);
    if (err == -ENOENT)
        why = "nobody is logged in, so there are no settings to keep it in";
    else if (err < 0)
        why = "the settings folder can't be read";
    else if (identity(&me) < 0 || me.uid != config.uid)
        why = "the settings in " SETTINGS_FOLDER " are another account's; choose it in "
              "Settings > Power to keep it";
    if (why == NULL) {
        struct settings *s = settings_open("desktop");
        if (s == NULL) {
            err = -ENOMEM;
        } else {
            err = op == POWER_POLICY_CPU_PROFILE
                      ? settings_set_string(s, "power", "profile", profile_keys[value])
                      : settings_set_bool(s, "power", "saver_on_battery", value != 0);
            if (err == 0)
                err = settings_save(s);
            settings_close(s);
        }
        if (err < 0) {
            command_error(&c, err, "set, but not kept for the next login: can't save the "
                                   "desktop's settings");
            if (c.json)
                json_bool(&c, "kept", false);
            return 1;
        }
    }
    if (c.json) {
        json_bool(&c, "kept", why == NULL);
        if (why != NULL)
            json_string(&c, "not_kept", why);
    } else if (why != NULL) {
        command_print(&c, "Not kept for the next login: %s.\n", why);
    }
    return 0;
}

/* --------------------------------------------------------- selftest -- */

static int selftest(void)
{
    int failures = 0;
    static char out[16384];
    const char *plain[] = { "power" };
    COMMAND_CHECK(failures, command_run_capture(plain, 1, out, sizeof out) == 0 &&
                            command_contains(out, "Profile: ") &&
                            command_contains(out, "Speed Shift (HWP): ") &&
                            command_contains(out, "Idle: ") && command_contains(out, "Tick: ") &&
                            command_contains(out, "Clocks"),
                  "the report");
    const char *json[] = { "power", "--json" };
    COMMAND_CHECK(failures, command_run_capture(json, 2, out, sizeof out) == 0 &&
                            command_contains(out, "\"profile\":\"") &&
                            command_contains(out, "\"idle\":{") &&
                            command_contains(out, "\"clocks\":{") &&
                            command_contains(out, "\"ok\":true"),
                  "--json");
    const char *preview[] = { "power", "--preview", "performance" };
    COMMAND_CHECK(failures, command_run_capture(preview, 3, out, sizeof out) == 0 &&
                            command_contains(out, "Would set the profile to Performance"),
                  "--preview");
    /* K1101, K1105: the shutdown's state, in words and as JSON. */
    const char *state[] = { "power", "state" };
    COMMAND_CHECK(failures, command_run_capture(state, 2, out, sizeof out) == 0 &&
                            command_contains(out, "Shutdown: none on its way") &&
                            (command_contains(out, "Last shutdown: ") ||
                             command_contains(out, "Last start: ")),
                  "state");
    const char *state_json[] = { "power", "--json", "state" };
    COMMAND_CHECK(failures, command_run_capture(state_json, 3, out, sizeof out) == 0 &&
                            command_contains(out, "\"now\":{\"phase\":\"none\"") &&
                            command_contains(out, "\"last\":{\"ended\":\"") &&
                            command_contains(out, "\"ok\":true"),
                  "state --json");
    const char *bad[] = { "power", "turbo" };
    COMMAND_CHECK(failures, command_run_capture(bad, 2, out, sizeof out) == 2, "usage");
    /* power report: two seconds into a scratch folder, read back. */
    const char *zero[] = { "power", "report", "0" };
    COMMAND_CHECK(failures, command_run_capture(zero, 3, out, sizeof out) == 2,
                  "report: 0 seconds is a usage error");
    const char *long_run[] = { "power", "report", "601" };
    COMMAND_CHECK(failures, command_run_capture(long_run, 3, out, sizeof out) == 2,
                  "report: at most 600 seconds");
    const char *peek[] = { "power", "--preview", "report", "5", "x.txt" };
    COMMAND_CHECK(failures, command_run_capture(peek, 5, out, sizeof out) == 0 &&
                            command_contains(out, "Would record 5 s"), "report --preview");
    char dir[FILE_PATH_MAX], file[FILE_PATH_MAX + 16];
    if (command_scratch("power", dir) == 0) {
        snprintf(file, sizeof file, "%s/r.txt", dir);
        const char *rec[] = { "power", "report", "2", file };
        COMMAND_CHECK(failures, command_run_capture(rec, 4, out, sizeof out) == 0 &&
                                command_contains(out, "Saved "), "report: 2 s recorded");
        static char text[8192];
        int h = file_open(file, FILE_READ);
        long n = h >= 0 ? file_read(h, text, sizeof text - 1) : -1;
        if (h >= 0)
            handle_close(h);
        text[n > 0 ? n : 0] = '\0';
        COMMAND_CHECK(failures, n > 0 && command_contains(text, "t_s,battery_mw,") &&
                                command_contains(text, "\n1.") &&
                                command_contains(text, "# PCI functions"),
                      "report: the file holds the rows and the sections");
        command_scratch_remove(dir);
    } else {
        COMMAND_CHECK(failures, false, "a scratch folder for the report");
    }
    printf("power selftest: %s\n", failures == 0 ? "passed" : "FAILED");
    return failures == 0 ? 0 : 1;
}

int main(int argc, char **argv)
{
    int r = command_begin(&c, &argc, argv);
    if (r != COMMAND_RUN)
        return r;
    if (c.selftest)
        return selftest();
    if (argc == 1) {
        if (c.preview)
            return command_usage(&c, "--preview needs a change");
        show();
        return command_end(&c);
    }
    if (argc == 2 && strcmp(argv[1], "state") == 0) {
        if (c.preview)
            return command_usage(&c, "'power state' changes nothing");
        show_state();
        return command_end(&c);
    }
    if (strcmp(argv[1], "report") == 0) {
        if (c.json)
            return command_usage(&c, "'power report' writes a file; it takes no --json");
        int code = power_report(argc - 1, argv + 1);
        return code != 0 ? code : command_end(&c);
    }
    for (uint32_t p = 0; p < HWINFO_PROFILE_COUNT && argc == 2; p++) {
        if (strcmp(argv[1], profile_words[p]) == 0 ||
            (p == HWINFO_PROFILE_SAVER && strcmp(argv[1], "power-saver") == 0)) {
            char what[48];
            snprintf(what, sizeof what, "the profile to %s", profile_names[p]);
            if (set(POWER_POLICY_CPU_PROFILE, p, what) == 0 && !c.preview)
                keep(POWER_POLICY_CPU_PROFILE, p);
            return command_end(&c);
        }
    }
    if (argc == 3 && strcmp(argv[1], "battery-saver") == 0 &&
        (strcmp(argv[2], "on") == 0 || strcmp(argv[2], "off") == 0)) {
        bool on = strcmp(argv[2], "on") == 0;
        if (set(POWER_POLICY_SAVER_ON_BATTERY, on, on ? "Power saver on battery: on"
                                                      : "Power saver on battery: off") == 0 &&
            !c.preview)
            keep(POWER_POLICY_SAVER_ON_BATTERY, on);
        return command_end(&c);
    }
    return command_usage(&c, "no such setting");
}

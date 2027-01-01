/*
 * diagnose.c - the diagnostics: what looks wrong, what looks right, and
 * what cannot be checked yet. See sysmon.h.
 *
 * Each check looks at numbers the sampler already has and adds one
 * finding: OK (checked, fine), INFO (worth knowing), ATTENTION (not
 * broken, but look), PROBLEM (something is wrong) or UNCHECKED (Kovalen
 * cannot see it yet, and says why). The verdict is the worst of them:
 * any problem makes "Problem", any attention "Attention", else "Healthy".
 * A check that has no data says so instead of guessing.
 */
#include "sysmon.h"

const char *verdict_name(enum verdict v)
{
    switch (v) {
    case VERDICT_PROBLEM:   return "Problem";
    case VERDICT_ATTENTION: return "Attention";
    default:                return "Healthy";
    }
}

const char *severity_name(enum severity s)
{
    switch (s) {
    case SEV_OK:        return "OK";
    case SEV_INFO:      return "Info";
    case SEV_ATTENTION: return "Attention";
    case SEV_PROBLEM:   return "Problem";
    default:            return "Cannot check yet";
    }
}

const char *verdict_key(enum verdict v)
{
    switch (v) {
    case VERDICT_PROBLEM:   return "problem";
    case VERDICT_ATTENTION: return "attention";
    default:                return "healthy";
    }
}

const char *severity_key(enum severity s)
{
    switch (s) {
    case SEV_OK:        return "ok";
    case SEV_INFO:      return "info";
    case SEV_ATTENTION: return "attention";
    case SEV_PROBLEM:   return "problem";
    default:            return "unchecked";
    }
}

static void add(struct snapshot *snap, enum severity sev, const char *area, const char *title,
                const char *format, ...) PRINTF_FORMAT(5, 6);

static void add(struct snapshot *snap, enum severity sev, const char *area, const char *title,
                const char *format, ...)
{
    if (snap->finding_count == FINDINGS_MAX)
        return;
    struct finding *f = &snap->findings[snap->finding_count++];
    f->severity = (uint8_t)sev;
    strlcpy(f->area, area, sizeof f->area);
    strlcpy(f->title, title, sizeof f->title);
    va_list args;
    va_start(args, format);
    vsnprintf(f->detail, sizeof f->detail, format, args);
    va_end(args);
}

static const struct sensor *find(const struct snapshot *s, const char *key)
{
    for (uint32_t i = 0; i < s->sensor_count; i++)
        if (strcmp(s->sensors[i].key, key) == 0)
            return &s->sensors[i];
    return NULL;
}

/* Does a line contain `word` (case-sensitive, inside [p, end))? */
static bool line_has(const char *p, const char *end, const char *word)
{
    size_t n = strlen(word);
    for (const char *q = p; q + n <= end; q++)
        if (memcmp(q, word, n) == 0)
            return true;
    return false;
}

void log_scan(const char *log, struct log_counts *out)
{
    memset(out, 0, sizeof *out);
    if (log == NULL)
        return;
    const char *p = log;
    while (*p != '\0') {
        const char *end = p;
        while (*end != '\0' && *end != '\n')
            end++;
        if (line_has(p, end, "[ WARN ]"))
            out->warnings++;
        if (line_has(p, end, "[FAILED]") || line_has(p, end, "[ERROR ]") ||
            line_has(p, end, "[ ERROR]")) {
            out->errors++;
            size_t n = (size_t)(end - p);
            if (n >= sizeof out->last_error)
                n = sizeof out->last_error - 1;
            memcpy(out->last_error, p, n);
            out->last_error[n] = '\0';
        }
        if (line_has(p, end, "KERNEL PANIC") || line_has(p, end, "kernel panic"))
            out->panics++;
        /* The kernel's own crash marker (lib/crash_report.h); not every
         * line that mentions crash reports ("...so crash reports show
         * names" at boot is one). */
        if (line_has(p, end, "*** KERNEL CRASH ***"))
            out->crashes++;
        if (line_has(p, end, "Program '") && line_has(p, end, ") crashed"))
            out->program_crashes++;
        if ((line_has(p, end, "Wi-Fi") || line_has(p, end, "iwl")) &&
            (line_has(p, end, "firmware error") || line_has(p, end, "firmware restart")))
            out->wifi_restarts++;
        p = *end ? end + 1 : end;
    }
}

static void check_temperatures(const struct diag_input *in, struct snapshot *s)
{
    const struct sensor *hot = find(s, "cpu.max.temp");
    if (hot == NULL)
        hot = find(s, "cpu.pkg.temp");
    const struct sensor *pkg = find(s, "cpu.pkg.temp");
    if (hot == NULL || !hot->valid) {
        if (pkg != NULL && pkg->valid)
            hot = pkg;
        else {
            add(s, SEV_UNCHECKED, "Processor", "Processor temperature not available",
                "%s", hot != NULL && hot->reason[0] ? hot->reason
                    : find(s, "cpu.cores.temp") ? find(s, "cpu.cores.temp")->reason
                                                : "no thermal sensor was read");
            return;
        }
    }
    char value[32], limit[32];
    format_value(UNIT_CELSIUS, hot->value, value, sizeof value);
    format_value(UNIT_CELSIUS, (int64_t)s->tjmax * 1000, limit, sizeof limit);
    int64_t headroom = (int64_t)s->tjmax * 1000 - hot->value;
    char room[32], two[32];
    format_temperature(headroom / 1000, true, room, sizeof room);
    format_temperature(2, true, two, sizeof two);
    if (hot->status == STATUS_BAD)
        add(s, SEV_PROBLEM, "Processor", "Processor at its temperature limit",
            "%s against TjMax %s: the processor is throttling to protect itself. "
            "Check the cooling (dust, fan, airflow).", value, limit);
    else if (hot->status == STATUS_WARN)
        add(s, SEV_ATTENTION, "Processor", "Processor close to its temperature limit",
            "%s, %s below TjMax %s.", value, room, limit);
    else
        add(s, SEV_OK, "Processor", "Processor temperature normal",
            "Hottest now %s; %s of headroom to TjMax %s.", value, room, limit);
    if (hot->has_stats && hot->max >= (int64_t)s->tjmax * 1000 - 2000 && hot->status == STATUS_OK)
        add(s, SEV_INFO, "Processor", "It reached its limit earlier",
            "The highest reading since the start (or reset) was within %s of TjMax.", two);
    (void)in;
}

static void check_throttling(const struct diag_input *in, struct snapshot *s)
{
    if (!in->cpu_valid || !(in->cpu->msr_valid & HWINFO_MSR_PKG_THERM)) {
        add(s, SEV_UNCHECKED, "Processor", "Throttling cannot be checked",
            "The package thermal status (MSR 0x1B1) was not read on this processor.");
        return;
    }
    uint64_t t = in->cpu->package_therm;
    char now[160] = "", earlier[160] = "";
    static const struct { unsigned bit; const char *name; } bits[] = {
        { 0, "thermal" }, { 2, "PROCHOT" }, { 4, "critical temperature" }, { 10, "power limit" },
    };
    for (size_t i = 0; i < sizeof bits / sizeof bits[0]; i++) {
        int st = flag_state(t, bits[i].bit);
        char *list = st == 2 ? now : st == 1 ? earlier : NULL;
        if (list == NULL)
            continue;
        size_t len = strlen(list);
        snprintf(list + len, 160 - len, "%s%s", len ? ", " : "", bits[i].name);
    }
    char reasons[160] = "", logged[160] = "";
    if (in->cpu->msr_valid & HWINFO_MSR_PERF_LIMITS) {
        perf_limit_names(in->cpu->perf_limit_reasons, false, reasons, sizeof reasons);
        perf_limit_names(in->cpu->perf_limit_reasons, true, logged, sizeof logged);
    }
    if (flag_state(t, 4) == 2)
        add(s, SEV_PROBLEM, "Processor", "Critical temperature reached",
            "The processor reports its critical temperature: it may shut down.");
    else if (now[0] != '\0')
        add(s, now[0] == 'p' && strcmp(now, "power limit") == 0 ? SEV_INFO : SEV_ATTENTION,
            "Processor", "The processor is throttling now",
            "Reason: %s.%s%s%s", now, reasons[0] ? " Limit reasons (MSR 0x64F): " : "",
            reasons, reasons[0] ? "." : "");
    else if (earlier[0] != '\0')
        add(s, SEV_INFO, "Processor", "It throttled earlier",
            "Logged since boot: %s%s%s. Not throttling now.", earlier,
            logged[0] ? "; limit reasons " : "", logged);
    else
        add(s, SEV_OK, "Processor", "No throttling", "No thermal, PROCHOT or power-limit "
            "throttling, now or logged since boot.");
}

static void check_clocks_and_power(const struct diag_input *in, struct snapshot *s)
{
    const struct sensor *eff = find(s, "cpu.clock.effective");
    const struct sensor *load = find(s, "load.total");
    if (eff != NULL && eff->valid && load != NULL && load->valid && s->ratio_base > 0) {
        int64_t base = (int64_t)s->ratio_base * 100000;
        if (load->value >= 80000 && eff->value < base * 8 / 10)
            add(s, SEV_ATTENTION, "Processor", "Slow under load",
                "Busy %ld %% but running at %ld MHz, below 80 %% of the base clock %u MHz: "
                "power or thermal limits, or a power-saving profile.",
                (long)(load->value / 1000), (long)(eff->value / 1000), s->ratio_base * 100);
        else
            add(s, SEV_OK, "Processor", "Clocks look normal",
                "Average effective clock %ld MHz at %ld %% load (base %u MHz, turbo up to %u MHz).",
                (long)(eff->value / 1000), (long)(load->value / 1000), s->ratio_base * 100,
                s->ratio_turbo * 100);
    } else if (in->cpu_valid && !(in->cpu->msr_valid & HWINFO_MSR_APERF_MPERF)) {
        add(s, SEV_UNCHECKED, "Processor", "Clocks cannot be checked",
            "The processor's APERF/MPERF counters were not read.");
    }
    if (in->cpu_valid && (in->cpu->msr_valid & HWINFO_MSR_MISC_ENABLE) &&
        ((in->cpu->misc_enable >> 38) & 1))
        add(s, SEV_INFO, "Processor", "Turbo boost is switched off",
            "IA32_MISC_ENABLE bit 38: the firmware (or a setting) disabled turbo.");
    const struct sensor *pkg = find(s, "cpu.power.pkg");
    if (pkg != NULL && pkg->valid && s->pl1_mw > 0) {
        char p[32], l1[32], l2[32];
        format_value(UNIT_WATT, pkg->value, p, sizeof p);
        format_value(UNIT_WATT, s->pl1_mw, l1, sizeof l1);
        format_value(UNIT_WATT, s->pl2_mw, l2, sizeof l2);
        if (s->pl2_mw > 0 && pkg->value > s->pl2_mw + s->pl2_mw / 20)
            add(s, SEV_ATTENTION, "Processor", "Power above its short-term limit",
                "Package %s against PL2 %s.", p, l2);
        else
            add(s, SEV_OK, "Processor", "Power within its limits",
                "Package %s; PL1 %s (long term), PL2 %s (short term).", p, l1,
                s->pl2_mw > 0 ? l2 : "off");
        if (s->tdp_mw > 0 && s->pl1_mw < s->tdp_mw * 3 / 4) {
            char tdp[32];
            format_value(UNIT_WATT, s->tdp_mw, tdp, sizeof tdp);
            add(s, SEV_INFO, "Processor", "Long-term power limit below the rated TDP",
                "PL1 %s is set below the processor's TDP %s (a quiet or battery profile).",
                l1, tdp);
        }
    } else if (pkg != NULL && !pkg->valid && pkg->reason[0] != '\0' &&
               strstr(pkg->reason, "waiting") == NULL) {
        add(s, SEV_UNCHECKED, "Processor", "Power cannot be checked", "%s", pkg->reason);
    }
}

static void check_nvme(const struct diag_input *in, struct snapshot *s)
{
    if (in->nvme_count == 0) {
        add(s, SEV_INFO, "Storage", "No NVMe disk", "No NVMe disk was found, so there is no "
            "SMART health to check (SATA and USB disks give none to Kovalen yet).");
        return;
    }
    for (uint32_t i = 0; i < in->nvme_count; i++) {
        const struct hwinfo_nvme *n = &in->nvme[i];
        char what[80];
        snprintf(what, sizeof what, "%s (%s)", n->name, n->model[0] ? n->model : "NVMe");
        if (!(n->flags & HWINFO_NVME_HEALTH)) {
            add(s, SEV_UNCHECKED, "Storage", "Disk health not available",
                "%s did not give its SMART page (status %d).", what, (int)n->health_status);
            continue;
        }
        bool bad = false;
        if (n->critical_warning != 0) {
            char names[120];
            nvme_warning_names(n->critical_warning, names, sizeof names);
            add(s, SEV_PROBLEM, "Storage", "The disk reports a critical warning",
                "%s: %s. Back up your data.", what, names);
            bad = true;
        }
        if (n->available_spare < n->spare_threshold) {
            add(s, SEV_PROBLEM, "Storage", "Spare blocks below the threshold",
                "%s: %u %% spare left, threshold %u %%. Replace the disk soon.", what,
                n->available_spare, n->spare_threshold);
            bad = true;
        }
        if (n->media_errors > 0) {
            add(s, SEV_PROBLEM, "Storage", "Media errors",
                "%s: %lu unrecovered data errors since it was made.", what, n->media_errors);
            bad = true;
        }
        if (n->percentage_used >= 90) {
            add(s, n->percentage_used >= 100 ? SEV_PROBLEM : SEV_ATTENTION, "Storage",
                "The disk is near the end of its rated life",
                "%s: %u %% of its rated endurance used.", what, n->percentage_used);
            bad = true;
        }
        int64_t temp = (int64_t)n->composite_temp_k - 273;
        if (n->warning_temp_k > 273 && temp >= (int64_t)n->warning_temp_k - 273) {
            char now_t[32], warn_t[32];
            format_temperature(temp, false, now_t, sizeof now_t);
            format_temperature((int64_t)n->warning_temp_k - 273, false, warn_t, sizeof warn_t);
            add(s, SEV_ATTENTION, "Storage", "The disk is hot",
                "%s at %s, at or above its warning temperature %s.", what, now_t, warn_t);
            bad = true;
        }
        if (n->critical_temp_minutes > 0 || n->warning_temp_minutes > 0)
            add(s, SEV_INFO, "Storage", "The disk was hot before",
                "%s spent %u min above its warning and %u min above its critical temperature.",
                what, n->warning_temp_minutes, n->critical_temp_minutes);
        if (!bad) {
            char now_t[32];
            format_temperature(temp, false, now_t, sizeof now_t);
            add(s, SEV_OK, "Storage", "Disk health good",
                "%s: no warnings, %u %% spare, %u %% of rated life used, %s.",
                what, n->available_spare, n->percentage_used, now_t);
        }
        if (n->error_log_entries > 0)
            add(s, SEV_INFO, "Storage", "The disk's error log has entries",
                "%s: %lu entries (newest error count %lu); often harmless (commands the "
                "disk did not support).", what, n->error_log_entries, n->error_count_latest);
    }
}

static void check_system(const struct diag_input *in, struct snapshot *s)
{
    /* Disks and USB. */
    uint64_t errors = 0;
    char which[80] = "";
    for (uint32_t i = 0; i < in->disk_count; i++)
        if (in->disks[i].io_errors > 0) {
            errors += in->disks[i].io_errors;
            size_t len = strlen(which);
            snprintf(which + len, sizeof which - len, "%s%.16s", len ? ", " : "",
                     in->disks[i].name);
        }
    if (errors > 0)
        add(s, SEV_ATTENTION, "Storage", "Disk transfers failed",
            "%lu failed transfers since boot (%s). A loose cable or a failing disk or USB stick.",
            errors, which);
    else if (in->disk_count > 0)
        add(s, SEV_OK, "Storage", "No disk errors", "None of the %u disks reported a failed "
            "transfer since boot (USB disks included).", in->disk_count);
    /* Network. */
    uint64_t rx = 0;
    for (uint32_t i = 0; i < in->net_count; i++)
        rx += in->net[i].rx_errors;
    if (rx > 100)
        add(s, SEV_ATTENTION, "Network", "Network receive errors",
            "%lu bad frames since boot: a bad cable or interference.", rx);
    /* Memory. */
    if (in->ram_total > 0) {
        uint64_t pct = in->ram_available * 100 / in->ram_total;
        if (pct < 5)
            add(s, SEV_PROBLEM, "Memory", "Almost out of memory",
                "Only %lu %% of RAM is free; programs may fail to start.", pct);
        else if (pct < 15)
            add(s, SEV_ATTENTION, "Memory", "Memory is getting low", "%lu %% of RAM free.", pct);
        else
            add(s, SEV_OK, "Memory", "Enough free memory", "%lu %% of RAM free.", pct);
    }
    if (in->failed_allocations > 0)
        add(s, SEV_ATTENTION, "Memory", "The kernel refused memory requests",
            "%lu allocations failed since boot.", in->failed_allocations);
    /* Programs. */
    if (in->hog_pid > 0)
        add(s, SEV_ATTENTION, "Programs", "A program keeps a processor busy",
            "%s (PID %ld) has used %ld %% of a processor for %lu s.", in->hog_name,
            (long)in->hog_pid, (long)(in->hog_permille / 10), in->hog_seconds);
    if (in->grow_pid > 0) {
        char a[32], b[32];
        format_bytes(in->grow_from, a, sizeof a);
        format_bytes(in->grow_to, b, sizeof b);
        add(s, SEV_ATTENTION, "Programs", "A program's memory keeps growing",
            "%s (PID %ld) grew from %s to %s in %lu minutes without ever shrinking: "
            "possibly a memory leak.", in->grow_name, (long)in->grow_pid, a, b,
            in->grow_minutes);
    }
    /* Interrupts. */
    if (in->irq_storm_name[0] != '\0')
        add(s, SEV_PROBLEM, "Interrupts", "Interrupt storm",
            "'%s' fires %lu times a second: a device keeps interrupting without being "
            "served.", in->irq_storm_name, in->irq_storm_rate);
    else if (in->irq_storm_line != 0xFF)
        add(s, SEV_PROBLEM, "Interrupts", "Interrupt storm",
            "IRQ %lu fires %lu times a second: a device keeps interrupting without being "
            "served.", in->irq_storm_line, in->irq_storm_rate);
    /* Clock synchronisation and the IOMMU. */
    if (in->system_valid) {
        const struct hwinfo_system *sy = in->system;
        uint32_t failed = 0, corrected = 0;
        for (uint32_t i = 0; i < sy->tsc_count; i++) {
            if (sy->tsc[i].state == HWINFO_TSC_FAILED)
                failed++;
            if (sy->tsc[i].state == HWINFO_TSC_CORRECTED)
                corrected++;
        }
        if (failed > 0)
            add(s, SEV_PROBLEM, "Clocks", "Processor clocks not synchronised",
                "%u processors did not answer the time-stamp counter check; their times "
                "are not trusted.", failed);
        else if (corrected > 0)
            add(s, SEV_INFO, "Clocks", "Time-stamp counters corrected",
                "%u processors' counters were off and are corrected by the kernel.", corrected);
        else
            add(s, SEV_OK, "Clocks", "Time-stamp counters in step",
                "All %u processors agree (clock source %s).", sy->tsc_count, sy->clock);
        if (sy->iommu_faults > 0)
            add(s, SEV_ATTENTION, "Devices", "The IOMMU stopped device accesses",
                "%lu refused DMA accesses since boot; the last: %s at %02x:%02x.%u, page %lx.",
                sy->iommu_faults, sy->iommu_last_fault_text, sy->iommu_last_fault_bus,
                sy->iommu_last_fault_devfn >> 3, sy->iommu_last_fault_devfn & 7,
                sy->iommu_last_fault_address);
        else if (sy->iommu_active)
            add(s, SEV_OK, "Devices", "No IOMMU faults",
                "DMA isolation is on and no device touched memory it may not.");
        /* How the boot was checked (Secure Boot, the files' hashes). */
        char value[96], detail[320];
        enum severity sev = boot_security(sy, value, sizeof value, detail, sizeof detail);
        add(s, sev, "Boot", sev == SEV_OK ? "Verified boot" : value, "%s", detail);
        char policy[96], policy_detail[320];
        enum severity psev = boot_policy_state(sy, policy, sizeof policy, policy_detail,
                                               sizeof policy_detail);
        if (psev != SEV_UNCHECKED)
            add(s, psev, "Boot", policy, "%s", policy_detail);
    }
    /* The kernel log. */
    if (in->log != NULL) {
        struct log_counts c;
        log_scan(in->log, &c);
        if (c.panics > 0 || c.crashes > 0)
            add(s, SEV_PROBLEM, "Kernel", "Crash reports in the kernel log",
                "%u panic and %u kernel crash report lines; see the log.", c.panics, c.crashes);
        if (c.program_crashes > 0)
            add(s, SEV_ATTENTION, "Programs", "Programs crashed",
                "%u program crash%s in the kernel log since boot (the kernel stopped them; "
                "it kept running).", c.program_crashes, c.program_crashes == 1 ? "" : "es");
        if (c.errors > 0)
            add(s, SEV_ATTENTION, "Kernel", "Errors in the kernel log",
                "%u error lines, %u warnings. Last: %s", c.errors, c.warnings, c.last_error);
        else if (c.warnings > 0)
            add(s, SEV_INFO, "Kernel", "Warnings in the kernel log", "%u warning lines.",
                c.warnings);
        else
            add(s, SEV_OK, "Kernel", "Kernel log clean", "No warnings or errors.");
        if (c.wifi_restarts > 0)
            add(s, SEV_ATTENTION, "Network", "Wi-Fi firmware restarted",
                "%u Wi-Fi firmware errors or restarts in the kernel log.", c.wifi_restarts);
    } else {
        if (in->log_failures > 0)
            add(s, SEV_ATTENTION, "Kernel", "Errors in the kernel log",
                "%u failures and %u warnings since boot (only root may read the log itself).",
                in->log_failures, in->log_warnings);
        else if (in->log_warnings > 0)
            add(s, SEV_INFO, "Kernel", "Warnings in the kernel log",
                "%u warnings since boot (only root may read the log itself).",
                in->log_warnings);
        else
            add(s, SEV_OK, "Kernel", "Kernel log clean", "No warnings or failures since boot.");
    }
}

/* The newest watchdog event of `kind` in the snapshot, or NULL. */
static const struct wd_event *last_wd(const struct snapshot *s, uint32_t kind)
{
    for (uint32_t i = s->wd_count; i-- > 0;)
        if (s->wd_events[i].kind == kind)
            return &s->wd_events[i];
    return NULL;
}

/* One finding per kind of thing the kernel watchdog noticed since the
 * start (src/drivers/sensors/watchdog.c), or one "nothing noticed". */
static void check_watchdog(struct snapshot *s)
{
    if (!s->wd_valid) {
        add(s, SEV_UNCHECKED, "Kernel", "Kernel watchdog", "This kernel does not answer "
            "HWINFO_WATCHDOG: lockups, hung threads and machine checks are not watched.");
        return;
    }
    static const struct {
        uint32_t kind;
        uint8_t  severity;
        const char *area, *title, *meaning;
    } kinds[] = {
        { HWINFO_WD_LOCKUP, SEV_PROBLEM, "Kernel", "Soft lockups",
          "a processor kept one thread without switching while others waited" },
        { HWINFO_WD_HUNG, SEV_PROBLEM, "Kernel", "Hung threads",
          "a thread waited uninterruptibly for something that did not come" },
        { HWINFO_WD_MCE, SEV_ATTENTION, "Processor", "Machine-check errors",
          "the processor reported errors it found (corrected ones are harmless once)" },
        { HWINFO_WD_STORM, SEV_ATTENTION, "Interrupts", "Interrupt storms seen",
          "a device interrupted far more often than any should" },
        { HWINFO_WD_NVME, SEV_ATTENTION, "Storage", "NVMe warning changed",
          "an SSD changed its critical warning" },
        { HWINFO_WD_THROTTLE, SEV_INFO, "Processor", "Throttling changes",
          "the thermal or power-limit throttle came on or went off" },
    };
    bool any = false;
    for (size_t k = 0; k < sizeof kinds / sizeof kinds[0]; k++) {
        uint64_t n = s->wd_counts[kinds[k].kind];
        if (n == 0)
            continue;
        any = true;
        const struct wd_event *e = last_wd(s, kinds[k].kind);
        uint8_t sev = kinds[k].severity;
        if (kinds[k].kind == HWINFO_WD_MCE && s->wd_mca_corrected == n)
            sev = n >= 10 ? SEV_ATTENTION : SEV_INFO;   /* only corrected ones */
        add(s, (enum severity)sev, kinds[k].area, kinds[k].title,
            "%lu since the start: %s. The last: %s", (unsigned long)n, kinds[k].meaning,
            e != NULL ? e->text : "(no longer in the watchdog's list)");
    }
    if (!any) {
        char throttle[40] = "throttling";
        if (!(s->wd_active & HWINFO_WD_ACTIVE(HWINFO_WD_THROTTLE)))
            strlcpy(throttle, "throttling (not readable here)", sizeof throttle);
        add(s, SEV_OK, "Kernel", "Kernel watchdog: nothing noticed",
            "%lu looks at %s, machine checks (%u banks), soft lockups (%u s), hung threads "
            "(%u s), interrupt storms (over %u a second) and NVMe warnings.",
            (unsigned long)s->wd_rounds, throttle, s->wd_mca_banks, s->wd_lockup_s,
            s->wd_hung_s, s->wd_storm_per_s);
    }
}

/* Intel's serial-IO (LPSS, DesignWare) I2C controllers in the PCI list:
 * vendor Intel, class "serial bus, other" (0x0C/0x80), at device 0x15
 * (I2C 0-3) or 0x19 functions 0-1 (I2C 4-5), where every Intel PCH since
 * Skylake puts them (the Legion: 00:15.0, 00:15.1). Their count, and
 * where (" 00:15.0, 00:15.1") in `where`. 0 when the list was not read. */
static uint32_t i2c_controllers(const struct snapshot *s, char *where, size_t size)
{
    uint32_t n = 0;
    size_t used = 0;
    where[0] = '\0';
    if (!s->devpower_valid)
        return 0;
    uint32_t count = s->devpower_count <= HWINFO_PCI_MAX ? s->devpower_count : HWINFO_PCI_MAX;
    for (uint32_t i = 0; i < count; i++) {
        const struct hwinfo_devpower_fn *f = &s->devpower[i];
        if (f->vendor != 0x8086 || f->class_code != 0x0C || f->subclass != 0x80)
            continue;
        if (!(f->slot == 0x15 || (f->slot == 0x19 && f->function <= 1)))
            continue;
        n++;
        if (used < size) {
            int w = snprintf(where + used, size - used, "%s%02x:%02x.%x", n > 1 ? ", " : "",
                             f->bus, f->slot, f->function);
            used = w < 0 ? size : used + (size_t)w;   /* cut short: stop adding */
        }
    }
    return n;
}

static void check_drivers(struct snapshot *s)
{
    if (!s->drivers_valid) {
        add(s, SEV_UNCHECKED, "Drivers", "Drivers", "This kernel does not answer "
            "HWINFO_DRIVERS: which drivers started their devices is not known.");
        return;
    }
    bool any = false;
    uint32_t running = 0;
    for (uint32_t i = 0; i < s->driver_count; i++) {
        const struct hwinfo_driver *d = &s->drivers[i];
        if (d->state == HWINFO_DRIVER_RUNNING)
            running++;
        if (d->state == HWINFO_DRIVER_FAILED && strcmp(d->name, "ps2mouse") == 0) {
            /* Nothing answering on the PS/2 port is normal, not a fault:
             * a desktop has a USB mouse, and most laptops of the last
             * years connect the touchpad over I2C (HID over I2C). When
             * the PCI list shows Intel's serial-IO I2C controllers, the
             * touchpad is most likely behind them (K256: the Legion). */
            any = true;
            char where[64];
            uint32_t i2c = i2c_controllers(s, where, sizeof where);
            if (i2c > 0)
                add(s, SEV_INFO, "Drivers", "The touchpad is probably on I2C",
                    "No PS/2 mouse or touchpad answers (%s), and this machine has %u I2C "
                    "serial bus controller%s (%s): the touchpad is probably on I2C, which "
                    "Kovalen has no driver for yet. A USB mouse works.", d->message, i2c,
                    i2c == 1 ? "" : "s", where);
            else
                add(s, SEV_INFO, "Drivers", "No PS/2 mouse or touchpad",
                    "%s (%s). A USB mouse works; a laptop's touchpad on I2C has no driver "
                    "in Kovalen yet.", d->what, d->message);
            continue;
        }
        if (d->state == HWINFO_DRIVER_FAILED) {
            any = true;
            char title[64];
            snprintf(title, sizeof title, "%s could not start its device", d->name);
            add(s, SEV_ATTENTION, "Drivers", title, "%s (%s). %s", d->what, d->message,
                "The device is not used; the rest of the system is not affected.");
        } else if (d->state == HWINFO_DRIVER_RUNNING && d->failures > 0) {
            any = true;
            char title[64];
            snprintf(title, sizeof title, "%s: %u device%s could not be started", d->name,
                     d->failures, d->failures == 1 ? "" : "s");
            add(s, SEV_INFO, "Drivers", title, "It runs %u other%s. The last failure: %s.",
                d->devices, d->devices == 1 ? "" : "s", d->message);
        }
    }
    if (!any)
        add(s, SEV_OK, "Drivers", "Every driver started its devices",
            "%u driver%s running; none found a device it could not start.", running,
            running == 1 ? "" : "s");
}

/* The battery: Attention when it is worn (over 40 % of its design
 * capacity lost) or the firmware says critical; the charger: told as it
 * is. Without the kernel's power service: cannot be checked. */
static void check_power(struct snapshot *s)
{
    if (!s->power_valid) {
        add(s, SEV_UNCHECKED, "Power", "Battery", "The firmware's power methods can't be read "
            "(no AML interpreter): charge, wear and the charger are unknown.");
        return;
    }
    const struct hwinfo_power *p = &s->power;
    const struct hwinfo_battery *b = NULL;
    for (uint32_t i = 0; i < p->battery_count && i < HWINFO_BATTERIES_MAX; i++)
        if (p->batteries[i].flags & HWINFO_BAT_PRESENT) {
            b = &p->batteries[i];
            break;
        }
    if (b == NULL) {
        add(s, SEV_INFO, "Power", "Battery", "No battery: %s.",
            (p->flags & HWINFO_POWER_AC_ONLINE) ? "running on mains power"
                                                : "a desktop, or a virtual machine");
        return;
    }
    char charge[24] = "unknown";
    if (p->percent != HWINFO_POWER_UNKNOWN)
        snprintf(charge, sizeof charge, "%u%%", (p->percent + 5) / 10);
    char wear[48] = "";
    if (b->wear != HWINFO_POWER_UNKNOWN)
        snprintf(wear, sizeof wear, ", %u.%u%% worn", b->wear / 10, b->wear % 10);
    const char *ac = !(p->flags & HWINFO_POWER_AC_PRESENT) ? ""
                     : (p->flags & HWINFO_POWER_AC_ONLINE) ? ", charger plugged in"
                                                           : ", on battery";
    if (b->flags & HWINFO_BAT_CRITICAL)
        add(s, SEV_ATTENTION, "Power", "Battery",
            "The firmware says the battery is critical (%s%s): plug in the charger.", charge, ac);
    else if (b->wear != HWINFO_POWER_UNKNOWN && b->wear > 400)
        add(s, SEV_ATTENTION, "Power", "Battery",
            "Worn: it holds %u.%u%% less than when new (%s%s). Expect much less time on "
            "battery; a replacement would help.", b->wear / 10, b->wear % 10, charge, ac);
    else
        add(s, SEV_OK, "Power", "Battery", "%s%s%s.", charge, wear, ac);
}

void diagnose(const struct diag_input *in, struct snapshot *s)
{
    s->finding_count = 0;
    check_temperatures(in, s);
    check_throttling(in, s);
    check_clocks_and_power(in, s);
    check_nvme(in, s);
    check_system(in, s);
    check_watchdog(s);
    check_drivers(s);
    check_power(s);
    /* What Kovalen cannot see yet. */
    char fan_value[96], fan_detail[240];
    fans_text(s, fan_value, sizeof fan_value, fan_detail, sizeof fan_detail);
    add(s, SEV_UNCHECKED, "Cooling", "Fans", "%s", fan_detail);
    add(s, SEV_UNCHECKED, "Chipset", "Chipset temperature", "The PCH thermal sensor has no "
        "register that is reliable without ACPI; not read.");
    if (in->log == NULL)
        add(s, SEV_UNCHECKED, "Kernel", "Kernel log details", "Only root may read the kernel "
            "log: start the System Monitor as root for crash reports and Wi-Fi restarts.");
    /* The verdict. */
    s->verdict = VERDICT_HEALTHY;
    for (uint32_t i = 0; i < s->finding_count; i++) {
        if (s->findings[i].severity == SEV_PROBLEM)
            s->verdict = VERDICT_PROBLEM;
        else if (s->findings[i].severity == SEV_ATTENTION && s->verdict == VERDICT_HEALTHY)
            s->verdict = VERDICT_ATTENTION;
    }
    /* Sensors out of range count too (a red sensor is a problem). */
    for (uint32_t i = 0; i < s->sensor_count; i++) {
        const struct sensor *sen = &s->sensors[i];
        if (sen->status == STATUS_BAD && s->verdict != VERDICT_PROBLEM) {
            char value[32];
            format_value((enum unit)sen->unit, sen->value, value, sizeof value);
            add(s, SEV_PROBLEM, s->groups[sen->group].name, "A sensor is out of range",
                "%s: %s (%s).", sen->name, value, sen->range.source);
            s->verdict = VERDICT_PROBLEM;
        }
    }
}

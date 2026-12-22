/*
 * power_report.h - `power report [seconds] [file]`: the power kit's
 * recorder (docs/POWER.md, "Measuring on the Legion"), part of the power
 * program (G8d stage 4: the kernel shell's power_report.c, as a program).
 * Header-only: included once, by power.c, after its `struct command c`.
 *
 * It records `seconds` (default 60, at most 600) of what the power kit
 * measures, one row a second, into a text file (default
 * power-report-<uptime>.txt in the working folder) and prints a summary:
 * the battery's power (MEASURED), the package and its parts (RAPL,
 * MEASURED, side by side, never added), the rest of the platform
 * (ESTIMATE: battery - package), the top 10 wake-up sources (COUNTS),
 * package C-state residency (MEASURED), devices awake and links without
 * ASPM (STATE), energy per program (ESTIMATE).
 *
 * WHAT IT READS. Only HWINFO answers, as any program: HWINFO_ENERGY once
 * a second (asking with HWINFO_ENERGY_FRESH_BATTERY every 5 s, so a
 * one-minute run has a dozen battery readings instead of two), and
 * HWINFO_CPU, _INTERRUPTS, _WAKEUPS, _APP_ENERGY and _DEVICE_POWER at the
 * start and the end. The kernel decides what an account sees: a person
 * sees their own programs and energies in 1/16 J steps; root sees all,
 * exactly. Ctrl+C ends the run early; what was recorded is still written
 * (file_save_atomic: a power cut leaves the old file or the new one).
 *
 * File format (UTF-8 text): '#' lines say what each part is; the rows
 * are comma-separated with a header line, ready for a spreadsheet.
 */
#ifndef COMMANDS_POWER_REPORT_H
#define COMMANDS_POWER_REPORT_H

#include "command.h"
#include <stdarg.h>

#define say(...) command_print(&c, __VA_ARGS__)

static volatile bool report_interrupted;

static void report_on_interrupt(int signal, struct signal_info *info,
                                struct signal_context *context)
{
    (void)signal;
    (void)info;
    (void)context;
    report_interrupted = true;
}

#define REPORT_DEFAULT_S    60u
#define REPORT_MAX_S        600u
#define BATTERY_EVERY_S     5u
#define TOP                 10u

/* ------------------------------------------------------------ the text -- */

struct text {
    char  *buf;
    size_t len, cap;
    bool   full;                        /* something did not fit            */
};

static void put(struct text *t, const char *format, ...)
{
    if (t->buf == NULL || t->len >= t->cap)
        return;
    va_list args;
    va_start(args, format);
    size_t n = vsnprintf(t->buf + t->len, t->cap - t->len, format, args);
    va_end(args);
    if (n >= t->cap - t->len) {
        t->full = true;
        t->len = t->cap - 1;
    } else {
        t->len += n;
    }
}

/* Milli-units as "12.345". */
static void milli(char *out, size_t size, uint64_t v)
{
    snprintf(out, size, "%lu.%03lu", v / 1000, v % 1000);
}

/* ----------------------------------------------------------- one moment -- */

struct moment {
    uint64_t ms;
    struct hwinfo_energy e;
};

struct ends {
    struct hwinfo_cpu       *cpu;
    struct hwinfo_interrupts *irq;
    struct hwinfo_wakeups   *wake;
    struct hwinfo_app_energy *apps;
};

static void ends_free(struct ends *x)
{
    free(x->cpu);
    free(x->irq);
    free(x->wake);
    free(x->apps);
}

static bool ends_take(struct ends *x)
{
    x->cpu = calloc(1, sizeof *x->cpu);
    x->irq = calloc(1, sizeof *x->irq);
    x->wake = calloc(1, sizeof *x->wake);
    x->apps = calloc(1, sizeof *x->apps);
    if (x->cpu == NULL || x->irq == NULL || x->wake == NULL || x->apps == NULL)
        return false;
    /* The kernel decides what an account sees (HWINFO: a person's own
     * programs, coarse energies unless root): the same rule as the rest. */
    return hwinfo(HWINFO_CPU, x->cpu, sizeof *x->cpu, 0) >= 0 &&
           hwinfo(HWINFO_INTERRUPTS, x->irq, sizeof *x->irq, 0) >= 0 &&
           hwinfo(HWINFO_WAKEUPS, x->wake, sizeof *x->wake, 0) >= 0 &&
           hwinfo(HWINFO_APP_ENERGY, x->apps, sizeof *x->apps, 0) >= 0;
}

/* -------------------------------------------------------------- top 10 -- */

struct source {
    char     kind[8];                   /* "irq", "timer", "ipi", "thread"  */
    char     name[48];
    uint64_t count;                     /* in the run                       */
};

static void consider(struct source *top, uint32_t *n, const char *kind, const char *name,
                     uint64_t count)
{
    if (count == 0)
        return;
    uint32_t at = *n < TOP ? (*n)++ : TOP;
    if (at == TOP) {
        uint32_t low = 0;
        for (uint32_t i = 1; i < TOP; i++)
            if (top[i].count < top[low].count)
                low = i;
        if (top[low].count >= count)
            return;
        at = low;
    }
    strlcpy(top[at].kind, kind, sizeof top[at].kind);
    strlcpy(top[at].name, name, sizeof top[at].name);
    top[at].count = count;
}

static void sort_top(struct source *top, uint32_t n)
{
    for (uint32_t i = 1; i < n; i++)
        for (uint32_t j = i; j > 0 && top[j].count > top[j - 1].count; j--) {
            struct source s = top[j];
            top[j] = top[j - 1];
            top[j - 1] = s;
        }
}

static void wakeup_sources(struct text *t, const struct ends *a, const struct ends *b,
                           uint64_t ms)
{
    struct source top[TOP];
    uint32_t n = 0;
    /* Interrupts by source (the same names as the System Monitor's). */
    for (uint32_t i = 0; i < b->irq->source_count && i < HWINFO_IRQ_SOURCES_MAX; i++) {
        const struct hwinfo_irq_source *s = &b->irq->sources[i];
        uint64_t before = 0;
        for (uint32_t k = 0; k < a->irq->source_count && k < HWINFO_IRQ_SOURCES_MAX; k++)
            if (a->irq->sources[k].vector == s->vector && a->irq->sources[k].cpu == s->cpu &&
                strcmp(a->irq->sources[k].name, s->name) == 0)
                before = a->irq->sources[k].count;
        consider(top, &n, "irq", s->name, s->count > before ? s->count - before : 0);
    }
    /* Per processor: its timer, and the IPIs it was sent. */
    for (uint32_t i = 0; i < b->wake->cpu_count && i < HWINFO_CPUS_MAX; i++) {
        const struct hwinfo_wakeup_cpu *c = &b->wake->cpus[i], *o = NULL;
        for (uint32_t k = 0; k < a->wake->cpu_count && k < HWINFO_CPUS_MAX; k++)
            if (a->wake->cpus[k].index == c->index)
                o = &a->wake->cpus[k];
        if (o == NULL)
            continue;
        char name[48];
        snprintf(name, sizeof name, "CPU %u local timer", c->index);
        consider(top, &n, "timer", name, c->timer_interrupts - o->timer_interrupts);
        snprintf(name, sizeof name, "CPU %u reschedule IPIs", c->index);
        consider(top, &n, "ipi", name, c->resched_ipis - o->resched_ipis);
        snprintf(name, sizeof name, "CPU %u TLB IPIs", c->index);
        consider(top, &n, "ipi", name, c->tlb_ipis - o->tlb_ipis);
    }
    /* Threads woken (kernel and the caller's programs). */
    for (uint32_t i = 0; i < b->wake->thread_count && i < HWINFO_WAKEUP_THREADS_MAX; i++) {
        const struct hwinfo_wakeup_thread *w = &b->wake->threads[i];
        uint64_t before = 0;
        for (uint32_t k = 0; k < a->wake->thread_count && k < HWINFO_WAKEUP_THREADS_MAX; k++)
            if (a->wake->threads[k].tid == w->tid)
                before = a->wake->threads[k].wakeups;
        char name[48];
        snprintf(name, sizeof name, "%s%s", w->pid == 0 ? "kernel: " : "", w->name);
        consider(top, &n, "thread", name, w->wakeups > before ? w->wakeups - before : 0);
    }
    sort_top(top, n);
    if (b->irq->h.flags & HWINFO_FLAG_COARSE)       /* K473, K494: not root */
        put(t, "\n# interrupt and processor wake-up counts in steps of %u (exact for root)\n",
            (unsigned)HWINFO_INTERRUPTS_COARSE);
    put(t, "\n# Top wake-up sources (per second over the run). Interrupts and thread\n"
           "# wake-ups overlap: an interrupt often wakes a thread.\nkind,source,per_second\n");
    say("\nTop %u wake-up sources (per second%s):\n", n,
        (b->irq->h.flags & HWINFO_FLAG_COARSE) ? "; counts in steps of 16, exact for root" : "");
    for (uint32_t i = 0; i < n; i++) {
        uint64_t per_s_milli = ms ? top[i].count * 1000000 / ms : 0;
        char v[24];
        milli(v, sizeof v, per_s_milli);
        put(t, "%s,%s,%s\n", top[i].kind, top[i].name, v);
        say("  %10s/s  %-6s %s\n", v, top[i].kind, top[i].name);
    }
}

/* ---------------------------------------------------- package C-states -- */

static void residency(struct text *t, const struct ends *a, const struct ends *b)
{
    const struct hwinfo_cpu *x = a->cpu, *y = b->cpu;
    put(t, "\n# Package C-state residency over the run (MEASURED: the processor's counters)\n");
    say("\nPackage C-states (time in each, over the run):\n");
    if (!(y->msr_valid & HWINFO_MSR_PKG_CSTATES) || !(x->msr_valid & HWINFO_MSR_PKG_CSTATES) ||
        y->package_tsc <= x->package_tsc) {
        const char *why = (y->msr_tried & HWINFO_MSR_PKG_CSTATES)
                              ? "the processor refused the counters"
                              : "not on this processor (or a virtual machine)";
        put(t, "unavailable,%s\n", why);
        say("  unavailable: %s\n", why);
        return;
    }
    uint64_t dt = y->package_tsc - x->package_tsc;
    const uint64_t a2[7] = { x->pkg_c2, x->pkg_c3, x->pkg_c6, x->pkg_c7, x->pkg_c8, x->pkg_c9,
                             x->pkg_c10 };
    const uint64_t b2[7] = { y->pkg_c2, y->pkg_c3, y->pkg_c6, y->pkg_c7, y->pkg_c8, y->pkg_c9,
                             y->pkg_c10 };
    static const char *const names[7] = { "PC2", "PC3", "PC6", "PC7", "PC8", "PC9", "PC10" };
    put(t, "state,percent\n");
    say("  ");
    for (int i = 0; i < 7; i++) {
        uint64_t d = b2[i] >= a2[i] ? b2[i] - a2[i] : 0;
        if (d > dt)
            d = dt;
        uint64_t pm = d * 100000 / dt;          /* milli-percent */
        put(t, "%s,%lu.%03lu\n", names[i], pm / 1000, pm % 1000);
        say("%s %lu.%lu%%  ", names[i], pm / 1000, pm % 1000 / 100);
    }
    say("\n");
}

static void cst_limit_line(struct text *t, const struct hwinfo_energy *e)
{
    char line[160];
    if (!(e->flags & HWINFO_ENERGY_CST_CONFIG))
        snprintf(line, sizeof line, "unavailable (MSR 0xE2 not read on this processor)");
    else if (e->cst_limit == HWINFO_PC_LIMIT_UNKNOWN)
        snprintf(line, sizeof line, "raw 0x%lx (encoding not known for this model)%s",
                  e->pkg_cst_config, e->cst_locked ? ", locked" : "");
    else if (e->cst_limit == 0)
        snprintf(line, sizeof line, "no package C-state allowed (C0/C1)%s",
                  e->cst_locked ? ", locked by the firmware" : "");
    else
        snprintf(line, sizeof line, "PC%u%s (raw 0x%lx)", e->cst_limit,
                  e->cst_locked ? ", locked by the firmware" : "", e->pkg_cst_config);
    put(t, "package_cstate_limit,%s\n", line);
    say("Package C-state limit (MSR 0xE2): %s\n", line);
}

/* -------------------------------------------------------- the devices -- */

static void devices(struct text *t)
{
    struct hwinfo_device_power *d = calloc(1, sizeof *d);
    if (d == NULL) {
        put(t, "\n# Devices: not enough memory to read them\n");
        return;
    }
    if (hwinfo(HWINFO_DEVICE_POWER, d, sizeof *d, 0) < 0) {
        put(t, "\n# Devices: could not be read\n");
        free(d);
        return;
    }
    put(t, "\n# PCI functions (STATE: configuration space). d_state 0 = awake (D0).\n"
           "address,vendor,device,class,driver,d_state,aspm_supported,aspm_enabled,link\n");
    uint32_t awake = 0, aspm_off = 0;
    for (uint32_t i = 0; i < d->count && i < HWINFO_PCI_MAX; i++) {
        const struct hwinfo_devpower_fn *f = &d->fns[i];
        char ds[8];
        if (f->status == HWINFO_DEVPOWER_SKIPPED)
            strlcpy(ds, "skipped", sizeof ds);
        else if (f->status == HWINFO_DEVPOWER_GONE)
            strlcpy(ds, "gone", sizeof ds);
        else if (f->d_state == 0xFF)
            strlcpy(ds, "no-pm", sizeof ds);
        else
            snprintf(ds, sizeof ds, "D%u", f->d_state);
        put(t, "%02x:%02x.%u,%04x,%04x,%02x%02x,%s,%s,%u,%u,%s\n", f->bus, f->slot, f->function,
            f->vendor, f->device, f->class_code, f->subclass, f->driver[0] ? f->driver : "-", ds,
            f->aspm_support, f->aspm_control,
            (f->link_flags & HWINFO_LINK_PCIE) && f->max_width ? "pcie" : "-");
        if (f->status == HWINFO_DEVPOWER_READ && f->d_state == 0)
            awake++;
        if ((f->link_flags & HWINFO_LINK_PCIE) && f->aspm_support != 0 && f->aspm_control == 0)
            aspm_off++;
    }
    say("\nDevices: %u of %u PCI functions awake (D0); %u PCIe links can save power "
            "(ASPM) but have it off:\n", awake, d->count, aspm_off);
    for (uint32_t i = 0; i < d->count && i < HWINFO_PCI_MAX; i++) {
        const struct hwinfo_devpower_fn *f = &d->fns[i];
        if ((f->link_flags & HWINFO_LINK_PCIE) && f->aspm_support != 0 && f->aspm_control == 0)
            say("  %02x:%02x.%u %04x:%04x %s (supports%s%s)\n", f->bus, f->slot,
                    f->function, f->vendor, f->device, f->driver[0] ? f->driver : "no driver",
                    (f->aspm_support & HWINFO_ASPM_L0S) ? " L0s" : "",
                    (f->aspm_support & HWINFO_ASPM_L1) ? " L1" : "");
        if (f->status == HWINFO_DEVPOWER_SKIPPED)
            say("  %02x:%02x.%u %04x:%04x: %s\n", f->bus, f->slot, f->function, f->vendor,
                    f->device, f->why);
    }
    free(d);
}

/* ------------------------------------------------------- per program -- */

static void programs(struct text *t, const struct ends *a, const struct ends *b)
{
    const struct hwinfo_app_energy *x = a->apps, *y = b->apps;
    put(t, "\n# Energy per program over the run (ESTIMATE: the package's energy split by CPU "
           "time; the screen, Wi-Fi and disks are not in it)\n");
    say("\nEnergy per program (estimate: package energy split by CPU time):\n");
    if (!(y->flags & HWINFO_APP_ENERGY_ON)) {
        put(t, "unavailable,%s\n", y->why);
        say("  unavailable: %s\n", y->why);
        return;
    }
    struct { int64_t pid; char name[32]; uint64_t uj, cpu_ns; } top[TOP];
    uint32_t n = 0;
    put(t, "pid,program,energy_mj,cpu_ms\n");
    for (uint32_t i = 0; i < y->count && i < HWINFO_APPS_MAX; i++) {
        const struct hwinfo_app_energy_entry *p = &y->apps[i];
        uint64_t uj = p->energy_uj, cpu = p->cpu_ns;
        for (uint32_t k = 0; k < x->count && k < HWINFO_APPS_MAX; k++)
            if (x->apps[k].pid == p->pid) {
                uj = uj > x->apps[k].energy_uj ? uj - x->apps[k].energy_uj : 0;
                cpu = cpu > x->apps[k].cpu_ns ? cpu - x->apps[k].cpu_ns : 0;
            }
        if (uj == 0 && cpu == 0)
            continue;
        put(t, "%ld,%s,%lu.%03lu,%lu\n", (long)p->pid, p->name, uj / 1000, uj % 1000,
            cpu / 1000000);
        uint32_t at = n < TOP ? n++ : TOP;
        if (at == TOP) {
            uint32_t low = 0;
            for (uint32_t k = 1; k < TOP; k++)
                if (top[k].uj < top[low].uj)
                    low = k;
            if (top[low].uj >= uj)
                continue;
            at = low;
        }
        top[at].pid = p->pid;
        strlcpy(top[at].name, p->name, sizeof top[at].name);
        top[at].uj = uj;
        top[at].cpu_ns = cpu;
    }
    for (uint32_t i = 1; i < n; i++)
        for (uint32_t j = i; j > 0 && top[j].uj > top[j - 1].uj; j--) {
            __typeof__(top[0]) s = top[j];
            top[j] = top[j - 1];
            top[j - 1] = s;
        }
    for (uint32_t i = 0; i < n; i++)
        say("  %8lu.%03lu J  %6lu ms CPU  %s (%ld)\n", top[i].uj / 1000000,
                top[i].uj / 1000 % 1000, top[i].cpu_ns / 1000000, top[i].name, (long)top[i].pid);
    uint64_t kernel = y->kernel_uj > x->kernel_uj ? y->kernel_uj - x->kernel_uj : 0;
    uint64_t others = y->others_uj > x->others_uj ? y->others_uj - x->others_uj : 0;
    uint64_t lost = y->unattributed_uj > x->unattributed_uj ? y->unattributed_uj - x->unattributed_uj
                                                            : 0;
    put(t, "0,(kernel threads),%lu.%03lu,\n0,(other accounts),%lu.%03lu,\n"
           "0,(programs that ended),%lu.%03lu,\n", kernel / 1000, kernel % 1000, others / 1000,
        others % 1000, lost / 1000, lost % 1000);
    say("  %8lu.%03lu J  the kernel's threads\n", kernel / 1000000, kernel / 1000 % 1000);
    if (others)
        say("  %8lu.%03lu J  other accounts' programs\n", others / 1000000,
                others / 1000 % 1000);
}

/* ---------------------------------------------------------- the meter -- */

/* Average power of a domain between two moments (mW), false if it did not
 * count over both. */
static bool domain_mw(const struct hwinfo_energy *a, const struct hwinfo_energy *b, uint32_t d,
                      uint64_t ms, uint64_t *mw)
{
    const struct hwinfo_energy_domain *x = &a->domains[d], *y = &b->domains[d];
    if (!(x->flags & HWINFO_EDOM_VALID) || !(y->flags & HWINFO_EDOM_VALID) ||
        (y->flags & HWINFO_EDOM_ZERO) || ms == 0 || y->energy_uj < x->energy_uj)
        return false;
    *mw = (y->energy_uj - x->energy_uj) / ms;           /* uJ / ms = mW */
    return true;
}

static const char *domain_why(const struct hwinfo_energy *e, uint32_t d)
{
    uint32_t f = e->domains[d].flags;
    if (e->flags & HWINFO_ENERGY_HYPERVISOR)
        return "a virtual machine has no RAPL";
    if (!(f & HWINFO_EDOM_TRIED))
        return "not on this processor";
    if (!(f & HWINFO_EDOM_VALID))
        return "the processor refused the register";
    if (f & HWINFO_EDOM_ZERO)
        return "reads 0: not enabled by the platform";
    return "needs two readings";
}

static const char *const domain_names[HWINFO_EDOMS] = {
    "package", "cores (part of package)", "graphics (part of package)", "DRAM",
    "platform (PSys)",
};

static void row(struct text *t, uint64_t t0, const struct moment *prev, const struct moment *m)
{
    uint64_t ms = m->ms - prev->ms;
    put(t, "%lu.%03lu", (m->ms - t0) / 1000, (m->ms - t0) % 1000);
    const struct hwinfo_battery_meter *bm = &m->e.battery;
    if ((bm->flags & HWINFO_BMETER_DISCHARGING) && (bm->flags & HWINFO_BMETER_RATE))
        put(t, ",%u,%lu", bm->rate_mw, m->ms >= bm->sample_ms ? (m->ms - bm->sample_ms) / 1000 : 0);
    else
        put(t, ",,");
    for (uint32_t d = 0; d < HWINFO_EDOMS; d++) {
        uint64_t mw;
        if (domain_mw(&prev->e, &m->e, d, ms, &mw))
            put(t, ",%lu", mw);
        else
            put(t, ",");
    }
    uint64_t acts = 0;
    for (uint32_t k = 0; k < HWINFO_ACT_KINDS; k++)
        if (k != HWINFO_ACT_NVME_BYTES && k != HWINFO_ACT_AHCI_BYTES && k != HWINFO_ACT_USB_BYTES)
            acts += m->e.activity[k] - prev->e.activity[k];
    put(t, ",%lu\n", acts);
}

static void summary(struct text *t, const struct moment *a, const struct moment *b, bool root)
{
    uint64_t ms = b->ms - a->ms;
    char v[24];
    put(t, "\n# Summary over %lu.%03lu s\n", ms / 1000, ms % 1000);
    say("\nOver %lu.%lu s:\n", ms / 1000, ms % 1000 / 100);
    /* The battery: both of its measures. */
    const struct hwinfo_battery_meter *x = &a->e.battery, *y = &b->e.battery;
    uint64_t bat_mw = 0;
    bool bat = false;
    uint64_t ims = y->integrated_ms - x->integrated_ms;
    if (!(y->flags & HWINFO_BMETER_PRESENT)) {
        put(t, "battery_mw,unavailable,no battery reported (the power service: needs ACPI)\n");
        say("  System (battery):  unavailable - no battery reported\n");
    } else if (ims == 0) {
        put(t, "battery_mw,unavailable,fewer than two readings while discharging\n");
        say("  System (battery):  unavailable - fewer than two readings while discharging "
                "(on the charger, or the run was too short)\n");
    } else {
        uint64_t uwh = y->integrated_uwh - x->integrated_uwh;
        bat_mw = uwh * 3600 / ims;                      /* uWh / ms * 3600 = mW */
        bat = true;
        milli(v, sizeof v, bat_mw);
        put(t, "battery_mw,%lu,MEASURED rate integrated over %lu ms, %lu readings\n", bat_mw, ims,
            y->samples - x->samples);
        say("  System (battery):  %s W   measured: the firmware's rate over %lu s, %lu "
                "readings\n", v, ims / 1000, y->samples - x->samples);
        uint64_t cms = y->capacity_ms - x->capacity_ms;
        if (cms > 0) {
            uint64_t mwh = y->capacity_drop_mwh - x->capacity_drop_mwh;
            milli(v, sizeof v, mwh * 3600000 / cms);
            put(t, "battery_gauge_mw,%lu,MEASURED remaining-capacity drop %lu mWh over %lu ms\n",
                mwh * 3600000 / cms, mwh, cms);
            say("  Fuel gauge:        %s W   (remaining capacity fell %lu mWh; coarse)\n", v,
                    mwh);
        }
    }
    /* The package and its parts, side by side. */
    uint64_t pkg_mw = 0;
    bool pkg = false;
    for (uint32_t d = 0; d < HWINFO_EDOMS; d++) {
        uint64_t mw;
        if (domain_mw(&a->e, &b->e, d, ms, &mw)) {
            milli(v, sizeof v, mw);
            put(t, "rapl_%s_mw,%lu,MEASURED\n", d == 0 ? "package" : d == 1 ? "cores"
                                                : d == 2 ? "graphics" : d == 3 ? "dram" : "psys",
                mw);
            say("  %-26s %s W   measured (RAPL)%s\n", domain_names[d], v,
                    root ? "" : ", in 1/16 J steps");
            if (d == HWINFO_EDOM_PKG) {
                pkg_mw = mw;
                pkg = true;
            }
        } else {
            put(t, "rapl_%u_mw,unavailable,%s\n", d, domain_why(&b->e, d));
            say("  %-26s unavailable - %s\n", domain_names[d], domain_why(&b->e, d));
        }
    }
    if (bat && pkg && bat_mw >= pkg_mw) {
        milli(v, sizeof v, bat_mw - pkg_mw);
        put(t, "rest_of_platform_mw,%lu,ESTIMATE battery - package\n", bat_mw - pkg_mw);
        say("  Rest of platform:  %s W   estimate: battery - package (screen, Wi-Fi, "
                "disks, dGPU, fans, regulators)\n", v);
    } else {
        put(t, "rest_of_platform_mw,unavailable,needs both the battery and the package\n");
        say("  Rest of platform:  unavailable - needs both the battery and the package\n");
    }
    cst_limit_line(t, &b->e);
    /* The display and the radios: states. */
    const struct hwinfo_energy *e = &b->e;
    put(t, "backlight_way,%u\nbacklight_percent,%u\nbacklight_duty,%u/%u\nwifi_power_save,%u\n"
           "audio_streams,%u\n", e->backlight_way, e->backlight_percent, e->backlight_duty,
        e->backlight_frequency, e->wifi_power_save, e->audio_streams);
    if (e->backlight_percent != HWINFO_POWER_UNKNOWN)
        say("Backlight: %u %%", e->backlight_percent);
    else
        say("Backlight: not set since boot (the firmware's level)");
    if (e->backlight_flags & HWINFO_BL_READ)
        say(" (PWM duty %u of %u, panel %s)", e->backlight_duty, e->backlight_frequency,
                (e->backlight_flags & HWINFO_BL_PANEL_ON) ? "on" : "off");
    say("; Wi-Fi power save: %s; sound streams open: %u\n",
            e->wifi_power_save == HWINFO_WIFI_PS_OFF ? "off (always awake)"
            : e->wifi_power_save == HWINFO_WIFI_PS_ON ? "on" : "unknown (no Wi-Fi driver said)",
            e->audio_streams);
    static const char *const act[HWINFO_ACT_KINDS] = {
        "nvme_commands", "nvme_bytes", "ahci_commands", "ahci_bytes", "usb_transfers",
        "usb_bytes", "wifi_tx_frames", "wifi_rx_frames", "audio_periods",
    };
    put(t, "\n# Device activity over the run (ACTIVITY ONLY)\n");
    say("Activity: ");
    for (uint32_t k = 0; k < HWINFO_ACT_KINDS; k++) {
        uint64_t d = b->e.activity[k] - a->e.activity[k];
        put(t, "%s,%lu\n", act[k], d);
        if (d != 0)
            say("%s %lu  ", act[k], d);
    }
    say("\n");
}

/* ------------------------------------------------------------ the run -- */

/* `power report [seconds] [file]` (argv[0] is "report"): 2 for a usage
 * error (said), else 0 (what failed is in c's status). */
static int power_report(int argc, char **argv)
{
    unsigned long seconds = REPORT_DEFAULT_S;
    char file[FILE_PATH_MAX] = "";
    int at = 1;
    if (at < argc && argv[at][0] >= '0' && argv[at][0] <= '9') {
        seconds = 0;
        for (const char *p = argv[at]; *p; p++) {
            if (*p < '0' || *p > '9' || seconds > REPORT_MAX_S) {
                seconds = 0;
                break;
            }
            seconds = seconds * 10 + (unsigned long)(*p - '0');
        }
        at++;
    }
    if (at < argc) {
        size_t n = strlen(argv[at]);
        if (n >= sizeof file) {
            command_error(&c, -ENAMETOOLONG, "the file name is too long");
            return 0;
        }
        memcpy(file, argv[at], n + 1);
        at++;
    }
    if (seconds == 0 || seconds > REPORT_MAX_S || at != argc) {
        return command_usage(&c, "power report [seconds] [file]: 1-%u seconds (default %u); "
                             "the file defaults to power-report-<uptime>.txt", REPORT_MAX_S,
                             REPORT_DEFAULT_S);
    }
    if (file[0] == '\0')
        snprintf(file, sizeof file, "power-report-%lu.txt", uptime_ms() / 1000);
    if (c.preview) {
        say("Would record %lu s of power figures into %s. (--preview: nothing was done.)\n",
            seconds, file);
        return 0;
    }
    struct account_entry me;
    bool root = identity(&me) == 0 && me.uid == 0;
    struct text t = { .cap = 64 * 1024 + seconds * 96 };
    t.buf = malloc(t.cap);
    struct moment *m = malloc(sizeof *m * 2);
    struct ends first = { 0 }, last = { 0 };
    if (t.buf == NULL || m == NULL || !ends_take(&first)) {
        command_error(&c, -ENOMEM, "not enough memory, or the figures could not be read");
        goto out;
    }
    if (signal_handle(SIGINT, report_on_interrupt, 0) < 0) {
        command_error(&c, -EIO, "can't take Ctrl+C");
        goto out;
    }
    say("Recording %lu s of power figures into %s (Ctrl+C ends it early)...\n", seconds,
        file);
    command_flush(&c);
    put(&t, "# Kovalen power report (docs/POWER.md). Values are MEASURED, ESTIMATE,\n"
            "# ACTIVITY ONLY or unavailable, as each section says.\n");
    put(&t, "# One row a second: the battery's rate (MEASURED, the reading's age in s), the\n"
            "# RAPL domains (MEASURED, mW; cores and graphics are PARTS of the package),\n"
            "# the drivers' commands, transfers, frames and sound periods (ACTIVITY ONLY).\n");
    put(&t, "t_s,battery_mw,battery_age_s,package_mw,cores_mw,graphics_mw,dram_mw,psys_mw,"
            "activity\n");

    struct moment *start = &m[0], *now = &m[1];
    start->ms = uptime_ms();
    if (hwinfo(HWINFO_ENERGY, &start->e, sizeof start->e, HWINFO_ENERGY_FRESH_BATTERY) < 0) {
        command_error(&c, -EIO, "the power kit's meters could not be read");
        goto out;
    }
    struct moment prev = *start;
    for (unsigned long s = 1; s <= seconds; s++) {
        /* Sleep to the next whole second from the start (no drift). */
        uint64_t due = start->ms + s * 1000;
        uint64_t now_ms = uptime_ms();
        if (due > now_ms)
            sleep_ms(due - now_ms);
        if (report_interrupted) {
            say("Stopped after %lu s.\n", s - 1);
            break;
        }
        now->ms = uptime_ms();
        if (hwinfo(HWINFO_ENERGY, &now->e, sizeof now->e,
                   s % BATTERY_EVERY_S == 0 ? HWINFO_ENERGY_FRESH_BATTERY : 0) < 0) {
            say("The meters could not be read after %lu s; stopped.\n", s - 1);
            break;
        }
        row(&t, start->ms, &prev, now);
        prev = *now;
    }
    if (prev.ms == start->ms) {
        command_error(&c, -ENODATA, "nothing recorded");
        goto out;
    }
    if (!ends_take(&last)) {
        command_error(&c, -ENOMEM, "not enough memory, or the figures could not be read");
        goto out;
    }
    summary(&t, start, &prev, root);
    residency(&t, &first, &last);
    wakeup_sources(&t, &first, &last, prev.ms - start->ms);
    devices(&t);
    programs(&t, &first, &last);
    if (t.full)
        say("power report: the file was cut short (more than %lu bytes)\n",
            (unsigned long)t.cap);
    say("\n");
    int err = file_save_atomic(file, t.buf, t.len);
    if (err < 0)
        command_error(&c, err, "can't save %s: %s", file, error_name(err));
    else
        say("Saved %s (%lu bytes).\n", file, (unsigned long)t.len);
out:
    ends_free(&first);
    ends_free(&last);
    free(m);
    free(t.buf);
    return 0;
}

#undef say
#endif

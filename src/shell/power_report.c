/*
 * power_report.c - `power report [seconds] [file]`: the power kit's
 * recorder (docs/POWER.md, "Measuring on the Legion").
 *
 * It records `seconds` (default 60, at most 600) of what the power kit
 * measures, one row a second, into a text file (default
 * power-report-<uptime>.txt in the working folder) and prints a summary:
 *
 *   system power from the battery   MEASURED (the firmware's rate,
 *                                   integrated, and the fuel gauge's drop)
 *   the package and its parts       MEASURED (RAPL) - side by side, never
 *                                   added: cores and graphics are parts of
 *                                   the package; DRAM and platform (PSys)
 *                                   when the machine reports them
 *   the rest of the platform        ESTIMATE: battery - package (the
 *                                   screen, Wi-Fi, disks, the NVIDIA GPU,
 *                                   the fans, the voltage regulators' loss)
 *   the top 10 wake-up sources /s   COUNTS: interrupts by source, timer
 *                                   interrupts, IPIs, thread wake-ups
 *   package C-state residency       MEASURED (the processor's counters)
 *   devices awake, links without ASPM  STATE (configuration space)
 *   energy per program              ESTIMATE (package energy split by
 *                                   CPU time)
 *
 * So the owner can compare runs: idle with the backlight at 100/50/the
 * floor, dgpu=off or not, Wi-Fi on or off.
 *
 * COST OF MEASURING. The recorder itself wakes once a second (a sleep in
 * this shell thread) and reads the meters then: a few MSR reads, no IPI.
 * The processor's C-state counters and the wake-up lists are read only at
 * the start and the end (cpu_sensors_read interrupts every processor).
 * The battery is read every 5 s instead of every 30 s (battery_poke: an
 * AML method through the embedded controller) so a one-minute run has a
 * dozen readings instead of two. Ctrl+C ends the run early; what was
 * recorded is still written.
 *
 * File format (UTF-8 text): '#' lines say what each part is; the rows
 * are comma-separated with a header line, ready for a spreadsheet.
 */
#include "shell/power_report.h"
#include "shell/common.h"
#include "drivers/power/power_meter.h"
#include "drivers/sensors/sensors.h"
#include "drivers/acpi/battery.h"
#include "proc/cred.h"
#include "sched/thread.h"
#include "drivers/timer.h"
#include "mm/kheap.h"
#include "lib/format.h"
#include "lib/kprintf.h"
#include "lib/string.h"
#include "lib/errno.h"
#include <stdarg.h>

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
    size_t n = kvsnprintf(t->buf + t->len, t->cap - t->len, format, args);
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
    ksnprintf(out, size, "%lu.%03lu", v / 1000, v % 1000);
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
    kfree(x->cpu);
    kfree(x->irq);
    kfree(x->wake);
    kfree(x->apps);
}

static bool ends_take(struct ends *x, bool root, uint32_t uid)
{
    x->cpu = kzalloc(sizeof *x->cpu);
    x->irq = kzalloc(sizeof *x->irq);
    x->wake = kzalloc(sizeof *x->wake);
    x->apps = kzalloc(sizeof *x->apps);
    if (x->cpu == NULL || x->irq == NULL || x->wake == NULL || x->apps == NULL)
        return false;
    cpu_sensors_read(x->cpu);
    inventory_interrupts(x->irq);
    power_wakeups_read(x->wake, uid, root);
    power_app_energy_read(x->apps, uid, root);
    return true;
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
        ksnprintf(name, sizeof name, "CPU %u local timer", c->index);
        consider(top, &n, "timer", name, c->timer_interrupts - o->timer_interrupts);
        ksnprintf(name, sizeof name, "CPU %u reschedule IPIs", c->index);
        consider(top, &n, "ipi", name, c->resched_ipis - o->resched_ipis);
        ksnprintf(name, sizeof name, "CPU %u TLB IPIs", c->index);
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
        ksnprintf(name, sizeof name, "%s%s", w->pid == 0 ? "kernel: " : "", w->name);
        consider(top, &n, "thread", name, w->wakeups > before ? w->wakeups - before : 0);
    }
    sort_top(top, n);
    put(t, "\n# Top wake-up sources (per second over the run). Interrupts and thread\n"
           "# wake-ups overlap: an interrupt often wakes a thread.\nkind,source,per_second\n");
    kprintf("\nTop %u wake-up sources (per second):\n", n);
    for (uint32_t i = 0; i < n; i++) {
        uint64_t per_s_milli = ms ? top[i].count * 1000000 / ms : 0;
        char v[24];
        milli(v, sizeof v, per_s_milli);
        put(t, "%s,%s,%s\n", top[i].kind, top[i].name, v);
        kprintf("  %10s/s  %-6s %s\n", v, top[i].kind, top[i].name);
    }
}

/* ---------------------------------------------------- package C-states -- */

static void residency(struct text *t, const struct ends *a, const struct ends *b)
{
    const struct hwinfo_cpu *x = a->cpu, *y = b->cpu;
    put(t, "\n# Package C-state residency over the run (MEASURED: the processor's counters)\n");
    kprintf("\nPackage C-states (time in each, over the run):\n");
    if (!(y->msr_valid & HWINFO_MSR_PKG_CSTATES) || !(x->msr_valid & HWINFO_MSR_PKG_CSTATES) ||
        y->package_tsc <= x->package_tsc) {
        const char *why = (y->msr_tried & HWINFO_MSR_PKG_CSTATES)
                              ? "the processor refused the counters"
                              : "not on this processor (or a virtual machine)";
        put(t, "unavailable,%s\n", why);
        kprintf("  unavailable: %s\n", why);
        return;
    }
    uint64_t dt = y->package_tsc - x->package_tsc;
    const uint64_t a2[7] = { x->pkg_c2, x->pkg_c3, x->pkg_c6, x->pkg_c7, x->pkg_c8, x->pkg_c9,
                             x->pkg_c10 };
    const uint64_t b2[7] = { y->pkg_c2, y->pkg_c3, y->pkg_c6, y->pkg_c7, y->pkg_c8, y->pkg_c9,
                             y->pkg_c10 };
    static const char *const names[7] = { "PC2", "PC3", "PC6", "PC7", "PC8", "PC9", "PC10" };
    put(t, "state,percent\n");
    kprintf("  ");
    for (int i = 0; i < 7; i++) {
        uint64_t d = b2[i] >= a2[i] ? b2[i] - a2[i] : 0;
        if (d > dt)
            d = dt;
        uint64_t pm = d * 100000 / dt;          /* milli-percent */
        put(t, "%s,%lu.%03lu\n", names[i], pm / 1000, pm % 1000);
        kprintf("%s %lu.%lu%%  ", names[i], pm / 1000, pm % 1000 / 100);
    }
    kprintf("\n");
}

static void cst_limit_line(struct text *t, const struct hwinfo_energy *e)
{
    char line[160];
    if (!(e->flags & HWINFO_ENERGY_CST_CONFIG))
        ksnprintf(line, sizeof line, "unavailable (MSR 0xE2 not read on this processor)");
    else if (e->cst_limit == HWINFO_PC_LIMIT_UNKNOWN)
        ksnprintf(line, sizeof line, "raw 0x%lx (encoding not known for this model)%s",
                  e->pkg_cst_config, e->cst_locked ? ", locked" : "");
    else if (e->cst_limit == 0)
        ksnprintf(line, sizeof line, "no package C-state allowed (C0/C1)%s",
                  e->cst_locked ? ", locked by the firmware" : "");
    else
        ksnprintf(line, sizeof line, "PC%u%s (raw 0x%lx)", e->cst_limit,
                  e->cst_locked ? ", locked by the firmware" : "", e->pkg_cst_config);
    put(t, "package_cstate_limit,%s\n", line);
    kprintf("Package C-state limit (MSR 0xE2): %s\n", line);
}

/* -------------------------------------------------------- the devices -- */

static void devices(struct text *t)
{
    struct hwinfo_device_power *d = kzalloc(sizeof *d);
    if (d == NULL) {
        put(t, "\n# Devices: not enough memory to read them\n");
        return;
    }
    power_devices_read(d);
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
            ksnprintf(ds, sizeof ds, "D%u", f->d_state);
        put(t, "%02x:%02x.%u,%04x,%04x,%02x%02x,%s,%s,%u,%u,%s\n", f->bus, f->slot, f->function,
            f->vendor, f->device, f->class_code, f->subclass, f->driver[0] ? f->driver : "-", ds,
            f->aspm_support, f->aspm_control,
            (f->link_flags & HWINFO_LINK_PCIE) && f->max_width ? "pcie" : "-");
        if (f->status == HWINFO_DEVPOWER_READ && f->d_state == 0)
            awake++;
        if ((f->link_flags & HWINFO_LINK_PCIE) && f->aspm_support != 0 && f->aspm_control == 0)
            aspm_off++;
    }
    kprintf("\nDevices: %u of %u PCI functions awake (D0); %u PCIe links can save power "
            "(ASPM) but have it off:\n", awake, d->count, aspm_off);
    for (uint32_t i = 0; i < d->count && i < HWINFO_PCI_MAX; i++) {
        const struct hwinfo_devpower_fn *f = &d->fns[i];
        if ((f->link_flags & HWINFO_LINK_PCIE) && f->aspm_support != 0 && f->aspm_control == 0)
            kprintf("  %02x:%02x.%u %04x:%04x %s (supports%s%s)\n", f->bus, f->slot,
                    f->function, f->vendor, f->device, f->driver[0] ? f->driver : "no driver",
                    (f->aspm_support & HWINFO_ASPM_L0S) ? " L0s" : "",
                    (f->aspm_support & HWINFO_ASPM_L1) ? " L1" : "");
        if (f->status == HWINFO_DEVPOWER_SKIPPED)
            kprintf("  %02x:%02x.%u %04x:%04x: %s\n", f->bus, f->slot, f->function, f->vendor,
                    f->device, f->why);
    }
    kfree(d);
}

/* ------------------------------------------------------- per program -- */

static void programs(struct text *t, const struct ends *a, const struct ends *b)
{
    const struct hwinfo_app_energy *x = a->apps, *y = b->apps;
    put(t, "\n# Energy per program over the run (ESTIMATE: the package's energy split by CPU "
           "time; the screen, Wi-Fi and disks are not in it)\n");
    kprintf("\nEnergy per program (estimate: package energy split by CPU time):\n");
    if (!(y->flags & HWINFO_APP_ENERGY_ON)) {
        put(t, "unavailable,%s\n", y->why);
        kprintf("  unavailable: %s\n", y->why);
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
        kprintf("  %8lu.%03lu J  %6lu ms CPU  %s (%ld)\n", top[i].uj / 1000000,
                top[i].uj / 1000 % 1000, top[i].cpu_ns / 1000000, top[i].name, (long)top[i].pid);
    uint64_t kernel = y->kernel_uj > x->kernel_uj ? y->kernel_uj - x->kernel_uj : 0;
    uint64_t others = y->others_uj > x->others_uj ? y->others_uj - x->others_uj : 0;
    uint64_t lost = y->unattributed_uj > x->unattributed_uj ? y->unattributed_uj - x->unattributed_uj
                                                            : 0;
    put(t, "0,(kernel threads),%lu.%03lu,\n0,(other accounts),%lu.%03lu,\n"
           "0,(programs that ended),%lu.%03lu,\n", kernel / 1000, kernel % 1000, others / 1000,
        others % 1000, lost / 1000, lost % 1000);
    kprintf("  %8lu.%03lu J  the kernel's threads\n", kernel / 1000000, kernel / 1000 % 1000);
    if (others)
        kprintf("  %8lu.%03lu J  other accounts' programs\n", others / 1000000,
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
    kprintf("\nOver %lu.%lu s:\n", ms / 1000, ms % 1000 / 100);
    /* The battery: both of its measures. */
    const struct hwinfo_battery_meter *x = &a->e.battery, *y = &b->e.battery;
    uint64_t bat_mw = 0;
    bool bat = false;
    uint64_t ims = y->integrated_ms - x->integrated_ms;
    if (!(y->flags & HWINFO_BMETER_PRESENT)) {
        put(t, "battery_mw,unavailable,no battery reported (the power service: needs ACPI)\n");
        kprintf("  System (battery):  unavailable - no battery reported\n");
    } else if (ims == 0) {
        put(t, "battery_mw,unavailable,fewer than two readings while discharging\n");
        kprintf("  System (battery):  unavailable - fewer than two readings while discharging "
                "(on the charger, or the run was too short)\n");
    } else {
        uint64_t uwh = y->integrated_uwh - x->integrated_uwh;
        bat_mw = uwh * 3600 / ims;                      /* uWh / ms * 3600 = mW */
        bat = true;
        milli(v, sizeof v, bat_mw);
        put(t, "battery_mw,%lu,MEASURED rate integrated over %lu ms, %lu readings\n", bat_mw, ims,
            y->samples - x->samples);
        kprintf("  System (battery):  %s W   measured: the firmware's rate over %lu s, %lu "
                "readings\n", v, ims / 1000, y->samples - x->samples);
        uint64_t cms = y->capacity_ms - x->capacity_ms;
        if (cms > 0) {
            uint64_t mwh = y->capacity_drop_mwh - x->capacity_drop_mwh;
            milli(v, sizeof v, mwh * 3600000 / cms);
            put(t, "battery_gauge_mw,%lu,MEASURED remaining-capacity drop %lu mWh over %lu ms\n",
                mwh * 3600000 / cms, mwh, cms);
            kprintf("  Fuel gauge:        %s W   (remaining capacity fell %lu mWh; coarse)\n", v,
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
            kprintf("  %-26s %s W   measured (RAPL)%s\n", domain_names[d], v,
                    root ? "" : ", in 1/16 J steps");
            if (d == HWINFO_EDOM_PKG) {
                pkg_mw = mw;
                pkg = true;
            }
        } else {
            put(t, "rapl_%u_mw,unavailable,%s\n", d, domain_why(&b->e, d));
            kprintf("  %-26s unavailable - %s\n", domain_names[d], domain_why(&b->e, d));
        }
    }
    if (bat && pkg && bat_mw >= pkg_mw) {
        milli(v, sizeof v, bat_mw - pkg_mw);
        put(t, "rest_of_platform_mw,%lu,ESTIMATE battery - package\n", bat_mw - pkg_mw);
        kprintf("  Rest of platform:  %s W   estimate: battery - package (screen, Wi-Fi, "
                "disks, dGPU, fans, regulators)\n", v);
    } else {
        put(t, "rest_of_platform_mw,unavailable,needs both the battery and the package\n");
        kprintf("  Rest of platform:  unavailable - needs both the battery and the package\n");
    }
    cst_limit_line(t, &b->e);
    /* The display and the radios: states. */
    const struct hwinfo_energy *e = &b->e;
    put(t, "backlight_way,%u\nbacklight_percent,%u\nbacklight_duty,%u/%u\nwifi_power_save,%u\n"
           "audio_streams,%u\n", e->backlight_way, e->backlight_percent, e->backlight_duty,
        e->backlight_frequency, e->wifi_power_save, e->audio_streams);
    if (e->backlight_percent != HWINFO_POWER_UNKNOWN)
        kprintf("Backlight: %u %%", e->backlight_percent);
    else
        kprintf("Backlight: not set since boot (the firmware's level)");
    if (e->backlight_flags & HWINFO_BL_READ)
        kprintf(" (PWM duty %u of %u, panel %s)", e->backlight_duty, e->backlight_frequency,
                (e->backlight_flags & HWINFO_BL_PANEL_ON) ? "on" : "off");
    kprintf("; Wi-Fi power save: %s; sound streams open: %u\n",
            e->wifi_power_save == HWINFO_WIFI_PS_OFF ? "off (always awake)"
            : e->wifi_power_save == HWINFO_WIFI_PS_ON ? "on" : "unknown (no Wi-Fi driver said)",
            e->audio_streams);
    static const char *const act[HWINFO_ACT_KINDS] = {
        "nvme_commands", "nvme_bytes", "ahci_commands", "ahci_bytes", "usb_transfers",
        "usb_bytes", "wifi_tx_frames", "wifi_rx_frames", "audio_periods",
    };
    put(t, "\n# Device activity over the run (ACTIVITY ONLY)\n");
    kprintf("Activity: ");
    for (uint32_t k = 0; k < HWINFO_ACT_KINDS; k++) {
        uint64_t d = b->e.activity[k] - a->e.activity[k];
        put(t, "%s,%lu\n", act[k], d);
        if (d != 0)
            kprintf("%s %lu  ", act[k], d);
    }
    kprintf("\n");
}

/* ------------------------------------------------------------ the run -- */

void power_report(const char *args)
{
    unsigned long seconds = REPORT_DEFAULT_S;
    char file[200] = "";
    while (*args == ' ')
        args++;
    if (*args >= '0' && *args <= '9') {
        seconds = 0;
        while (*args >= '0' && *args <= '9' && seconds <= REPORT_MAX_S)
            seconds = seconds * 10 + (unsigned long)(*args++ - '0');
        while (*args == ' ')
            args++;
    }
    strlcpy(file, args, sizeof file);
    size_t fl = strlen(file);
    while (fl > 0 && file[fl - 1] == ' ')
        file[--fl] = '\0';
    if (seconds == 0 || seconds > REPORT_MAX_S || strchr(file, ' ') != NULL) {
        kprintf("Usage: power report [seconds] [file]   1-%u seconds (default %u); the file "
                "defaults to power-report-<uptime>.txt\n", REPORT_MAX_S, REPORT_DEFAULT_S);
        return;
    }
    if (file[0] == '\0')
        ksnprintf(file, sizeof file, "power-report-%lu.txt", timer_uptime_ms() / 1000);

    struct cred me = cred_current();
    bool root = cred_is_root(&me);
    struct text t = { .cap = 64 * 1024 + seconds * 96 };
    t.buf = kmalloc(t.cap);
    struct moment *m = kmalloc(sizeof *m * 2);
    struct ends first = { 0 }, last = { 0 };
    if (t.buf == NULL || m == NULL || !ends_take(&first, root, me.uid)) {
        kprintf("power report: not enough memory\n");
        goto out;
    }
    kprintf("Recording %lu s of power figures into %s (Ctrl+C ends it early)...\n", seconds,
            file);
    put(&t, "# Kovalen power report (docs/POWER.md). Values are MEASURED, ESTIMATE,\n"
            "# ACTIVITY ONLY or unavailable, as each section says.\n");
    put(&t, "# One row a second: the battery's rate (MEASURED, the reading's age in s), the\n"
            "# RAPL domains (MEASURED, mW; cores and graphics are PARTS of the package),\n"
            "# the drivers' commands, transfers, frames and sound periods (ACTIVITY ONLY).\n");
    put(&t, "t_s,battery_mw,battery_age_s,package_mw,cores_mw,graphics_mw,dram_mw,psys_mw,"
            "activity\n");

    struct moment *start = &m[0], *now = &m[1];
    start->ms = timer_uptime_ms();
    power_meter_read(&start->e, root);
    struct moment prev = *start;
    uint64_t mark = shell_break_mark();
    battery_poke();
    for (unsigned long s = 1; s <= seconds; s++) {
        /* Sleep to the next whole second from the start (no drift). */
        uint64_t due = start->ms + s * 1000;
        uint64_t at = timer_uptime_ms();
        if (due > at)
            thread_sleep_ms(due - at);
        if (shell_break_pressed(mark)) {
            kprintf("Stopped after %lu s.\n", s - 1);
            break;
        }
        if (s % BATTERY_EVERY_S == 0)
            battery_poke();
        now->ms = timer_uptime_ms();
        power_meter_read(&now->e, root);
        row(&t, start->ms, &prev, now);
        prev = *now;
    }
    if (prev.ms == start->ms) {
        kprintf("power report: nothing recorded\n");
        goto out;
    }
    if (!ends_take(&last, root, me.uid)) {
        kprintf("power report: not enough memory\n");
        goto out;
    }
    summary(&t, start, &prev, root);
    residency(&t, &first, &last);
    wakeup_sources(&t, &first, &last, prev.ms - start->ms);
    devices(&t);
    programs(&t, &first, &last);
    if (t.full)
        kprintf("power report: the file was cut short (more than %lu bytes)\n", (unsigned long)t.cap);
    kprintf("\n");
    shell_write_file("power report", file, t.buf, t.len, false, "");
out:
    ends_free(&first);
    ends_free(&last);
    kfree(m);
    kfree(t.buf);
}

/*
 * power_test.c - the power kit (power_meter.h, docs/POWER.md).
 *
 * The pure model with made-up and hostile values (RAPL wraps, the
 * battery's stretches and its nonsense, MSR 0xE2, a configuration space
 * with a looping capability list); the drivers' counters from several
 * processors at once; the threads' wake-up counts; the four SYS_HWINFO
 * answers in QEMU (no RAPL there: each says why); and the per-program
 * estimate, driven by power_meter_test_round with a made-up energy -
 * shared by CPU time, charged to the resource group, nothing lost or
 * made up, and another account's programs hidden.
 */
#include "test/ktest.h"
#include "drivers/power/power_meter.h"
#include "drivers/power/power_model.h"
#include "drivers/power/power_activity.h"
#include "drivers/pci.h"
#include "proc/syscall_hwinfo.h"
#include "proc/process.h"
#include "proc/cred.h"
#include "sched/thread.h"
#include "sched/rgroup.h"
#include "sync/semaphore.h"
#include "arch/x86_64/smp.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/kprintf.h"
#include "lib/bits.h"
#include "fs/vfs.h"
#include "shell/power_report.h"

#define UNKNOWN HWINFO_POWER_UNKNOWN

/* ------------------------------------------------------- the model ---- */

KTEST(power_counter_adds_wraps_and_notices_gaps)
{
    struct power_counter c = { 0 };
    power_counter_feed(&c, 0xFFFFFF00u, 1000, 60000);
    KCHECK_EQ(c.total, 0);                          /* the first read: a mark */
    power_counter_feed(&c, 0x00000100u, 2000, 60000);
    KCHECK_EQ(c.total, 0x200);                      /* across the wrap */
    KCHECK_EQ(c.wraps, 1);
    KCHECK(c.moved);
    power_counter_feed(&c, 0xABCD000000000200ull, 3000, 60000);   /* reserved bits */
    KCHECK_EQ(c.total, 0x300);
    power_counter_feed(&c, 0x400, 2500, 60000);     /* out of order: ignored */
    KCHECK_EQ(c.total, 0x300);
    KCHECK(!c.gap);
    power_counter_feed(&c, 0x500, 3000 + 60001, 60000);
    KCHECK(c.gap);                                  /* a wrap may be missing */
    KCHECK_EQ(c.total, 0x600);                      /* + (0x500 - 0x200) */
}

KTEST(power_units_and_wrap_time)
{
    KCHECK_EQ(power_units_to_uj(16384, 14), 1000000);       /* the Legion's unit */
    KCHECK_EQ(power_units_to_uj(1, 14), 61);
    KCHECK_EQ(power_units_to_uj(UINT64_MAX, 0), UINT64_MAX); /* saturates */
    KCHECK_EQ(power_wrap_ms(14, 100000), 2621440);          /* 2^18 J at 100 W */
    KCHECK_EQ(power_wrap_ms(14, 0), power_wrap_ms(14, 1000));
    KCHECK(power_wrap_ms(31, UINT64_MAX) >= 1);             /* no overflow, never 0 */
}

static struct power_battery_sample sample(bool dis, uint32_t rate, uint32_t left, uint64_t ms)
{
    return (struct power_battery_sample){ .present = true, .discharging = dis, .rate_mw = rate,
                                          .remaining_mwh = left, .read_ms = ms,
                                          .poll_ms = 30000 };
}

KTEST(power_battery_integrates_only_discharging_stretches)
{
    struct power_battery b;
    power_battery_init(&b);
    KCHECK_EQ(b.meter.rate_min_mw, UNKNOWN);
    struct power_battery_sample s = sample(true, 10000, 50000, 1000);
    power_battery_feed(&b, &s);
    s = sample(true, 20000, 49875, 31000);
    power_battery_feed(&b, &s);
    /* 15 W (the trapezoid) for 30 s = 450 J = 125 mWh. */
    KCHECK_EQ(b.meter.integrated_uwh, 125000);
    KCHECK_EQ(b.meter.integrated_ms, 30000);
    KCHECK_EQ(b.meter.capacity_drop_mwh, 125);
    KCHECK_EQ(b.meter.capacity_ms, 30000);
    KCHECK_EQ(b.meter.samples, 2);
    KCHECK_EQ(b.meter.rate_min_mw, 10000);
    KCHECK_EQ(b.meter.rate_max_mw, 20000);
    power_battery_feed(&b, &s);                     /* the same reading again */
    KCHECK_EQ(b.meter.samples, 2);
    /* Charging: not system power; the stretch from it is not counted. */
    s = sample(false, 30000, 50000, 61000);
    power_battery_feed(&b, &s);
    s = sample(true, 12000, 49990, 91000);
    power_battery_feed(&b, &s);
    KCHECK_EQ(b.meter.integrated_ms, 30000);
    /* A stale 0 W while discharging is unknown: no trapezoid with it. */
    s = sample(true, 0, 49980, 121000);
    power_battery_feed(&b, &s);
    KCHECK_EQ(b.meter.integrated_ms, 30000);
    KCHECK_EQ(b.meter.rate_mw, UNKNOWN);
    KCHECK_EQ(b.meter.capacity_drop_mwh, 135);      /* the gauge still counts */
    /* A gauge that rises while discharging says nothing for that stretch. */
    s = sample(true, 12000, 50500, 151000);
    power_battery_feed(&b, &s);
    KCHECK_EQ(b.meter.capacity_drop_mwh, 135);
    KCHECK_EQ(b.meter.capacity_ms, 60000);
    /* Nonsense from the firmware: unknown. A gap of over 10 minutes: no
     * stretch. */
    s = sample(true, 900000, 50400, 181000);
    power_battery_feed(&b, &s);
    KCHECK_EQ(b.meter.rate_mw, UNKNOWN);
    s = sample(true, 12000, 50300, 181000 + POWER_BATTERY_MAX_GAP_MS + 1);
    power_battery_feed(&b, &s);
    KCHECK_EQ(b.meter.capacity_drop_mwh, 135 + 100);    /* only 181000's stretch */
    KCHECK_EQ(b.meter.integrated_ms, 30000);
    /* The battery taken out: nothing continues across it. */
    struct power_battery_sample gone = { .present = false };
    power_battery_feed(&b, &gone);
    KCHECK_EQ(b.meter.flags, 0);
    s = sample(true, 12000, 40000, 2000000);
    power_battery_feed(&b, &s);
    KCHECK_EQ(b.meter.integrated_ms, 30000);
    KCHECK(b.meter.flags & HWINFO_BMETER_DISCHARGING);
}

KTEST(power_share_conserves_and_clamps)
{
    KCHECK_EQ(power_share(1000000, 250, 1000), 250000);
    KCHECK_EQ(power_share(1000000, 2000, 1000), 1000000);  /* part > whole */
    KCHECK_EQ(power_share(1000000, 1, 0), 0);
    KCHECK_EQ(power_share(UINT64_MAX, UINT64_MAX, UINT64_MAX), UINT64_MAX);
    uint64_t a = power_share(999999, 1, 3), b = power_share(999999, 2, 3);
    KCHECK(a + b <= 999999);                                /* never made up */
}

KTEST(power_package_cstate_limit_decodes_the_skylake_table)
{
    KCHECK_EQ(power_pc_limit(0x0, true), 0);
    KCHECK_EQ(power_pc_limit(0x1, true), 2);
    KCHECK_EQ(power_pc_limit(0x3, true), 6);
    KCHECK_EQ(power_pc_limit(0x8008, true), 10);            /* locked, PC10 */
    KCHECK_EQ(power_pc_limit(0x9, true), HWINFO_PC_LIMIT_UNKNOWN);
    KCHECK_EQ(power_pc_limit(0x8, false), HWINFO_PC_LIMIT_UNKNOWN);
}

/* A configuration space in memory: a PM capability at 0x40 in D3hot, a
 * PCI Express endpoint at 0x50 with L1 enabled, and a list that loops
 * back to 0x40. */
static bool fake_read(void *ctx, uint8_t offset, uint32_t *value)
{
    const uint32_t *cfg = ctx;
    if (offset & 3)
        return false;
    *value = cfg[offset / 4];
    return true;
}

KTEST(power_decode_reads_pm_and_link_and_survives_a_loop)
{
    static uint32_t cfg[64];
    memset(cfg, 0, sizeof cfg);
    cfg[0] = 0x1234 | (0x5678u << 16);
    cfg[1] = 1u << (16 + 4);                        /* status: a capability list */
    cfg[0x34 / 4] = 0x40;
    cfg[0x40 / 4] = 0x01 | (0x50 << 8) | ((1u << 9 | 1u << 15) << 16);  /* PM, D1, PME D3cold */
    cfg[0x44 / 4] = 0x3 | (1u << 3) | (1u << 8);    /* D3hot, no soft reset, PME_En */
    cfg[0x50 / 4] = 0x10 | (0x40 << 8) | (0x0u << 20);  /* PCIe endpoint, next: 0x40 (a loop) */
    cfg[0x5C / 4] = 0x3 | (0x4 << 4) | (0x3 << 10) | (1u << 18) | (1u << 20);  /* LNKCAP */
    cfg[0x60 / 4] = 0x2 | (1u << 8) | ((0x3 | (0x4 << 4) | (1u << 13)) << 16);  /* CTL/STS */
    struct hwinfo_devpower_fn f;
    memset(&f, 0, sizeof f);
    KCHECK(power_decode_function(fake_read, cfg, &f));
    KCHECK_EQ(f.status, HWINFO_DEVPOWER_READ);
    KCHECK_EQ(f.d_state, 3);
    KCHECK(f.pm_flags & HWINFO_PM_CAP);
    KCHECK(f.pm_flags & HWINFO_PM_D1);
    KCHECK(!(f.pm_flags & HWINFO_PM_D2));
    KCHECK(f.pm_flags & HWINFO_PM_PME_D3COLD);
    KCHECK(f.pm_flags & HWINFO_PM_NO_SOFT_RESET);
    KCHECK(f.pm_flags & HWINFO_PM_PME_ENABLED);
    KCHECK_EQ(f.pcie_type, 0);
    KCHECK_EQ(f.aspm_support, HWINFO_ASPM_L0S | HWINFO_ASPM_L1);
    KCHECK_EQ(f.aspm_control, HWINFO_ASPM_L1);
    KCHECK_EQ(f.link_speed, 3);
    KCHECK_EQ(f.link_width, 4);
    KCHECK_EQ(f.max_width, 4);
    KCHECK(f.link_flags & HWINFO_LINK_CLKPM_ON);
    KCHECK(f.link_flags & HWINFO_LINK_ACTIVE);
    /* A root complex integrated endpoint (type 9) has no link. */
    cfg[0x50 / 4] = 0x10 | (0x00 << 8) | (0x9u << 20);
    memset(&f, 0, sizeof f);
    KCHECK(power_decode_function(fake_read, cfg, &f));
    KCHECK_EQ(f.pcie_type, 9);
    KCHECK_EQ(f.aspm_support, 0);
    KCHECK_EQ(f.link_width, 0);
    /* A pointer into the header (below 0x40), and a function that reads
     * all ones (off, or gone). */
    cfg[0x34 / 4] = 0x10;
    KCHECK(power_decode_function(fake_read, cfg, &f));
    KCHECK_EQ(f.d_state, 0xFF);
    memset(cfg, 0xFF, sizeof cfg);
    KCHECK(!power_decode_function(fake_read, cfg, &f));
    KCHECK_EQ(f.status, HWINFO_DEVPOWER_GONE);
}

/* ------------------------------------------------ activity counters --- */

static int add_activity(void *argument)
{
    (void)argument;
    for (int i = 0; i < 10000; i++) {
        power_activity(HWINFO_ACT_WIFI_TX, 1);
        if ((i & 255) == 0)
            thread_yield();             /* move between processors */
    }
    return 0;
}

KTEST(power_activity_counts_from_every_processor_without_losing_any)
{
    uint64_t before[HWINFO_ACT_MAX], after[HWINFO_ACT_MAX];
    power_activity_read(before);
    struct thread *t[4];
    for (int i = 0; i < 4; i++)
        t[i] = thread_create("power act", add_activity, NULL);
    for (int i = 0; i < 4; i++)
        if (t[i] != NULL)
            thread_join(t[i]);
    power_activity_read(after);
    for (int i = 0; i < 4; i++)
        KCHECK(t[i] != NULL);
    /* No Wi-Fi in QEMU: only ours. */
    KCHECK_EQ(after[HWINFO_ACT_WIFI_TX] - before[HWINFO_ACT_WIFI_TX], 40000);
    KCHECK_EQ(after[HWINFO_ACT_KINDS], 0);          /* unused entries stay 0 */
    power_activity(HWINFO_ACT_KINDS, 5);            /* out of range: ignored */
    power_activity_read(after);
    KCHECK_EQ(after[HWINFO_ACT_KINDS], 0);
}

/* ------------------------------------------------------- wake-ups ----- */

static struct semaphore wake_sem = SEMAPHORE_INIT(wake_sem, 0, "power test");

static struct semaphore leave_sem = SEMAPHORE_INIT(leave_sem, 0, "power test leave");

static int sleeper(void *argument)
{
    (void)argument;
    for (int i = 0; i < 5; i++)
        thread_sleep_ms(5);
    for (int i = 0; i < 3; i++)
        semaphore_down(&wake_sem);
    semaphore_down(&leave_sem);         /* stays alive to be looked at */
    return 0;
}

static bool find_kernel_thread(uint64_t id, struct kernel_thread_wakeups *out)
{
    size_t max = 256, total = 0;
    struct kernel_thread_wakeups *all = kmalloc(sizeof *all * max);
    if (all == NULL)
        return false;
    size_t n = thread_kernel_wakeups(all, max, &total);
    bool found = false;
    for (size_t i = 0; i < n; i++)
        if (all[i].id == id) {
            *out = all[i];
            found = true;
        }
    kfree(all);
    return found;
}

KTEST(power_threads_count_their_wakeups_by_kind)
{
    struct thread *t = thread_create("power sleeper", sleeper, NULL);
    KCHECK(t != NULL);
    if (t == NULL)
        return;
    uint64_t id = t->id;
    thread_sleep_ms(60);                /* its five sleeps are over */
    for (int i = 0; i < 3; i++) {
        semaphore_up(&wake_sem);
        thread_sleep_ms(5);
    }
    struct kernel_thread_wakeups w = { 0 };
    bool found = find_kernel_thread(id, &w);
    semaphore_up(&leave_sem);
    thread_join(t);
    KCHECK(found);
    if (!found)
        return;
    kprintf("(%lu wake-ups, %lu by its timer) ", w.wakeups, w.timer_wakeups);
    KCHECK(w.timer_wakeups >= 5);
    KCHECK(w.wakeups >= w.timer_wakeups + 2);       /* the semaphore's (one may
                                                       have found a permit) */
}

/* ------------------------------------------------- the four answers --- */

KTEST(power_hwinfo_answers_say_what_is_there_and_why_not)
{
    struct hwinfo_energy *e = kzalloc(sizeof *e);
    struct hwinfo_device_power *d = kzalloc(sizeof *d);
    struct hwinfo_wakeups *w = kzalloc(sizeof *w);
    KCHECK(e != NULL && d != NULL && w != NULL);
    if (e == NULL || d == NULL || w == NULL)
        goto out;
    KCHECK_EQ(hwinfo_fill(HWINFO_ENERGY, 0, true, e), 0);
    KCHECK_EQ(e->h.size, sizeof *e);
    KCHECK_EQ(e->h.version, 1);
    KCHECK(e->polls > 0);
    KCHECK_EQ(e->activity_kinds, HWINFO_ACT_KINDS);
    if (e->flags & HWINFO_ENERGY_HYPERVISOR) {
        /* QEMU: no RAPL; nothing claims to be measured. */
        for (uint32_t i = 0; i < HWINFO_EDOMS; i++)
            KCHECK(!(e->domains[i].flags & HWINFO_EDOM_VALID));
        KCHECK(!(e->flags & HWINFO_ENERGY_ATTRIBUTION));
    }
    KCHECK_EQ(hwinfo_fill(HWINFO_ENERGY, 0, false, e), 0);
    KCHECK(e->flags & HWINFO_ENERGY_COARSE);
    for (uint32_t i = 0; i < HWINFO_EDOMS; i++)
        KCHECK_EQ(e->domains[i].energy_uj % 62500, 0);

    KCHECK_EQ(hwinfo_fill(HWINFO_DEVICE_POWER, 0, true, d), 0);
    KCHECK(d->count > 0);
    KCHECK(d->count <= pci_device_count());
    bool host_bridge = false;
    for (uint32_t i = 0; i < d->count; i++) {
        KCHECK(d->fns[i].status == HWINFO_DEVPOWER_READ ||
               d->fns[i].status == HWINFO_DEVPOWER_SKIPPED);
        if (d->fns[i].bus == 0 && d->fns[i].slot == 0 && d->fns[i].function == 0)
            host_bridge = true;
        /* Every function with a PM capability is awake in QEMU. */
        if (d->fns[i].pm_flags & HWINFO_PM_CAP)
            KCHECK_EQ(d->fns[i].d_state, 0);
    }
    KCHECK(host_bridge);

    KCHECK_EQ(hwinfo_fill(HWINFO_WAKEUPS, 0, true, w), 0);
    uint64_t online = smp_active() ? smp_online_cpus() : 1;
    KCHECK_EQ(w->cpu_count, popcount64(online));
    bool watchdog = false;
    for (uint32_t i = 0; i < w->thread_count; i++)
        if (strcmp(w->threads[i].name, "watchdog") == 0) {
            watchdog = true;
            KCHECK(w->threads[i].flags & HWINFO_WAKE_KERNEL);
            KCHECK(w->threads[i].timer_wakeups > 0);    /* once a second */
        }
    KCHECK(watchdog);
    KCHECK(w->thread_count <= w->thread_total);
    /* Not root: kernel threads' counts are coarse. */
    KCHECK_EQ(hwinfo_fill(HWINFO_WAKEUPS, 0, false, w), 0);
    for (uint32_t i = 0; i < w->thread_count; i++)
        if (w->threads[i].flags & HWINFO_WAKE_KERNEL)
            KCHECK_EQ(w->threads[i].wakeups % 16, 0);
out:
    kfree(e);
    kfree(d);
    kfree(w);
}

/* ------------------------------------------- the per-program estimate - */

static struct process *spawn_spin(struct rgroup *g)
{
    const char *argv[] = { "spin" };
    struct cred root = CRED_ROOT;
    struct process *p = NULL;
    if (process_spawn_grouped("spin", argv, 1, NULL, "/", 0, &root, NULL, NULL, g, &p) < 0)
        return NULL;
    return p;
}

static void end(struct process *p)
{
    if (p == NULL)
        return;
    process_kill(p);
    int code;
    process_wait(p, &code, false, WAIT_FOREVER);
    process_release(p);
}

static const struct hwinfo_app_energy_entry *entry_of(const struct hwinfo_app_energy *a,
                                                      int64_t pid)
{
    for (uint32_t i = 0; i < a->count; i++)
        if (a->apps[i].pid == pid)
            return &a->apps[i];
    return NULL;
}

KTEST(power_estimate_shares_package_energy_by_cpu_time)
{
    struct rgroup *g = rgroup_create("power test");
    struct hwinfo_app_energy *a = kzalloc(sizeof *a);
    struct hwinfo_energy *e0 = kzalloc(sizeof *e0), *e1 = kzalloc(sizeof *e1);
    KCHECK(g != NULL && a != NULL && e0 != NULL && e1 != NULL);
    /* Two programs that never sleep, on a machine with at least two
     * processors: equal CPU time, so equal shares. */
    struct process *one = g != NULL ? spawn_spin(g) : NULL;
    struct process *two = g != NULL ? spawn_spin(NULL) : NULL;
    KCHECK(one != NULL && two != NULL);
    if (g == NULL || a == NULL || e0 == NULL || e1 == NULL || one == NULL || two == NULL)
        goto out;
    thread_sleep_ms(50);
    power_meter_test_round(0);          /* marks: shares from here */
    power_meter_read(e0, true);
    power_app_energy_read(a, 0, true);
    const struct hwinfo_app_energy_entry *s1 = entry_of(a, one->pid), *s2 = entry_of(a, two->pid);
    uint64_t before1 = s1 != NULL ? s1->energy_uj : 0, before2 = s2 != NULL ? s2->energy_uj : 0;
    thread_sleep_ms(300);
    const uint64_t energy = 1000000;    /* 1 J, made up */
    power_meter_test_round(energy);
    power_meter_read(e1, true);
    uint64_t apps = e1->attributed_apps_uj - e0->attributed_apps_uj;
    uint64_t kernel = e1->attributed_kernel_uj - e0->attributed_kernel_uj;
    uint64_t lost = e1->unattributed_uj - e0->unattributed_uj;
    kprintf("(programs %lu, kernel %lu, unattributed %lu uJ) ", apps, kernel, lost);
    KCHECK_EQ(apps + kernel + lost, energy);        /* nothing lost, nothing made up */

    memset(a, 0, sizeof *a);
    power_app_energy_read(a, 0, true);
    s1 = entry_of(a, one->pid);
    s2 = entry_of(a, two->pid);
    KCHECK(s1 != NULL && s2 != NULL);
    if (s1 != NULL && s2 != NULL) {
        uint64_t got1 = s1->energy_uj - before1, got2 = s2->energy_uj - before2;
        kprintf("(spins: %lu and %lu uJ) ", got1, got2);
        KCHECK(got1 > 0 && got2 > 0);
        KCHECK(got1 + got2 <= apps);
        /* Equal CPU time, equal share: within a quarter of each other
         * (the round's edges fall on different moments of their turns). */
        uint64_t hi = got1 > got2 ? got1 : got2, lo = got1 > got2 ? got2 : got1;
        if (smp_active() && popcount64(smp_online_cpus()) >= 2)
            KCHECK(lo * 4 >= hi * 3);
        KCHECK_EQ(s1->group_id, g->id);
        KCHECK_EQ(s2->group_id, 0);
        struct rgroup_stats st;
        rgroup_get_stats(g, &st);
        KCHECK_EQ(st.energy_uj, s1->energy_uj);     /* charged to its group too */
        bool listed = false;
        for (uint32_t i = 0; i < a->group_count; i++)
            if (a->groups[i].id == g->id) {
                listed = true;
                KCHECK_EQ(a->groups[i].energy_uj, st.energy_uj);
            }
        KCHECK(listed);
    }
    /* Another account sees none of root's programs, only their sum. */
    memset(a, 0, sizeof *a);
    power_app_energy_read(a, 4242, false);
    KCHECK(entry_of(a, one->pid) == NULL);
    KCHECK(a->others_cpu_ns > 0);
    KCHECK_EQ(a->others_uj % 62500, 0);
    if (!(a->flags & HWINFO_APP_ENERGY_ON))
        KCHECK(a->why[0] != '\0');                  /* QEMU: says why */
out:
    end(one);
    end(two);
    if (g != NULL)
        rgroup_put(g);
    kfree(a);
    kfree(e0);
    kfree(e1);
}

/* ------------------------------------------------------ power report -- */

/* `power report 2 FILE`: two rows, every section, what QEMU lacks said
 * as unavailable; refused arguments refused. */
KTEST(power_report_records_into_a_file)
{
    static const char *const path = "/tmp/power-report-ktest.txt";
    vfs_unlink(path);
    power_report("2 /tmp/power-report-ktest.txt");
    void *data = NULL;
    size_t size = 0;
    KCHECK_EQ(vfs_read_whole(path, 256 * 1024, &data, &size), 0);
    if (data == NULL)
        return;
    char *text = kmalloc(size + 1);
    KCHECK(text != NULL);
    if (text != NULL) {
        memcpy(text, data, size);
        text[size] = '\0';
        KCHECK(strstr(text, "t_s,battery_mw,battery_age_s,package_mw") != NULL);
        KCHECK(strstr(text, "\n1.") != NULL && strstr(text, "\n2.") != NULL);      /* two rows */
        KCHECK(strstr(text, "# Summary over") != NULL);
        KCHECK(strstr(text, "package_cstate_limit,") != NULL);
        KCHECK(strstr(text, "# Top wake-up sources") != NULL);
        KCHECK(strstr(text, "# PCI functions") != NULL);
        KCHECK(strstr(text, "# Energy per program") != NULL);
        KCHECK(strstr(text, "rest_of_platform_mw,unavailable") != NULL);    /* no battery */
        kfree(text);
    }
    kfree(data);
    vfs_unlink(path);
    /* Refused: 0 s, too long, junk after the file name. Nothing written. */
    power_report("0");
    power_report("601");
    power_report("2 a b");
    KCHECK(vfs_read_whole(path, 1024, &data, &size) < 0);
}

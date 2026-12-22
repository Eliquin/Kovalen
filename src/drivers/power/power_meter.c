/*
 * power_meter.c - the power kit's meters (see power_meter.h; what each
 * number means and how exact it is: docs/POWER.md).
 *
 * RAPL, THE PROCESSOR'S OWN ENERGY COUNTERS (Intel SDM vol. 3B, 15.10)
 * Five 32-bit registers count energy in units of 1/2^ESU joule (ESU:
 * MSR_RAPL_POWER_UNIT 0x606, bits 12:8; 14 on the Legion: 61 uJ):
 *   0x611 PKG    the whole package: cores, graphics, the ring, the memory
 *                controller - everything on the processor's die
 *   0x639 PP0    the cores alone      } both PARTS of PKG: never added to
 *   0x641 PP1    the graphics alone   } it (the page shows them side by side)
 *   0x619 DRAM   the memory, where the platform reports it (client parts
 *                often do not: it reads 0 or is refused)
 *   0x64D PSYS   the platform: what the processor's power delivery feeds,
 *                when the board and firmware enabled it (reads 0 if not)
 * Each wraps at 2^32 units (at 100 W: about 44 minutes); the meter keeps 64-bit totals (power_model.c) and is read
 * every second by the kernel watchdog's round, so no wrap is missed. A
 * register that reads 0 and never moves is reported as not enabled
 * (HWINFO_EDOM_ZERO), not as "0 W".
 *
 * THE PACKAGE C-STATE LIMIT (MSR 0xE2)
 * MSR_PKG_CST_CONFIG_CONTROL bits 3:0 cap the deepest package C-state
 * (Skylake and later client: 0 none ... 8 = PC10), bit 15 locks it until
 * reset (CFG Lock). Firmware that caps it at PC2/PC3 keeps the package
 * from its deep idle states whatever the OS does - the first thing to
 * look at when idle power is high. Read on one processor; the register is
 * per core, and firmware sets them alike.
 *
 * THE PER-PROGRAM ESTIMATE
 * Once a second the package energy since the last round is shared out by
 * CPU time (process_energy_round in proc/process.c); the kernel's threads
 * get the busy time no program had; programs freed during the round
 * leave theirs unattributed. abi/hwinfo.h (HWINFO_APP_ENERGY) says what
 * the estimate leaves out.
 *
 * LOCKS
 * poll_lock (a mutex) serializes polls - the MSR reads and the round;
 * state_lock (a spinlock, never held across anything that sleeps or
 * takes another lock) guards the numbers readers copy and the battery
 * service's hook writes.
 */
#include "drivers/power/power_meter.h"
#include "drivers/power/power_model.h"
#include "drivers/power/power_activity.h"
#include "drivers/sensors/sensors.h"
#include "drivers/backlight.h"
#include "drivers/audio/audio.h"
#include "drivers/timer.h"
#include "arch/x86_64/cpu_info.h"
#include "arch/x86_64/cpu_idle.h"
#include "arch/x86_64/percpu.h"
#include "arch/x86_64/smp.h"
#include "proc/process.h"
#include "sched/thread.h"
#include "sync/mutex.h"
#include "sync/spinlock.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/kprintf.h"

#define MSR_RAPL_POWER_UNIT         0x606
#define MSR_PKG_CST_CONFIG_CONTROL  0xE2

/* The highest power any domain is assumed to reach, for "could a wrap
 * have been missed between two reads" (power_wrap_ms): well above the
 * Legion's PL2 (107 W) and a desktop's. */
#define MAX_DOMAIN_MW       250000u
#define ROUND_MIN_MS        500u        /* rounds at most twice a second     */
#define COARSE_MS           500u        /* non-root: refreshed this often    */
#define COARSE_UJ           62500u      /* ... in 1/16 J steps               */

static const struct {
    uint64_t bit;
    uint32_t msr;
} domain_msr[HWINFO_EDOMS] = {
    [HWINFO_EDOM_PKG]   = { HWINFO_MSR_PKG_ENERGY,  0x611 },
    [HWINFO_EDOM_CORES] = { HWINFO_MSR_PP0_ENERGY,  0x639 },
    [HWINFO_EDOM_GFX]   = { HWINFO_MSR_PP1_ENERGY,  0x641 },
    [HWINFO_EDOM_DRAM]  = { HWINFO_MSR_DRAM_ENERGY, 0x619 },
    [HWINFO_EDOM_PSYS]  = { HWINFO_MSR_PSYS_ENERGY, 0x64D },
};

static struct mutex poll_lock = MUTEX_INIT(poll_lock, "power meter");
static struct spinlock state_lock = SPINLOCK_INIT("power meter state");

/* Set once by prepare() under poll_lock; read-only after `prepared`. */
static bool prepared;
static uint64_t plan;
static bool hypervisor;
static bool unit_ok;
static uint32_t unit_shift;
static uint64_t wrap_ms;

/* state_lock */
static struct power_counter counters[HWINFO_EDOMS];
static bool domain_valid[HWINFO_EDOMS];
static uint64_t polls, max_gap_ms, last_poll_ms;
static uint64_t cst_config;
static bool cst_ok;
static struct power_battery battery;
static bool battery_ready;
static uint64_t apps_uj, kernel_uj, unattributed_uj, rounds;
static struct hwinfo_energy_domain coarse[HWINFO_EDOMS];
static uint64_t coarse_ms;
static bool coarse_set;

/* poll_lock */
static bool round_primed;
static uint64_t round_pkg_units, round_busy_ns, round_ms;

static void prepare(void)
{
    if (prepared)
        return;
    plan = cpu_sensors_current_plan();
    hypervisor = cpu_info()->hypervisor;
    uint64_t unit;
    if ((plan & HWINFO_MSR_RAPL_UNIT) && msr_read_safe(MSR_RAPL_POWER_UNIT, &unit) == 0) {
        unit_ok = true;
        unit_shift = (uint32_t)((unit >> 8) & 0x1F);
        wrap_ms = power_wrap_ms(unit_shift, MAX_DOMAIN_MW);
    }
    uint64_t flags = spin_lock_irqsave(&state_lock);
    if (!battery_ready) {
        power_battery_init(&battery);
        battery_ready = true;
    }
    spin_unlock_irqrestore(&state_lock, flags);
    prepared = true;
}

/* poll_lock held: read the registers, feed the counters. */
static void read_meters(void)
{
    uint64_t raw[HWINFO_EDOMS];
    bool ok[HWINFO_EDOMS];
    for (uint32_t d = 0; d < HWINFO_EDOMS; d++)
        ok[d] = unit_ok && (plan & domain_msr[d].bit) &&
                msr_read_safe(domain_msr[d].msr, &raw[d]) == 0;
    uint64_t e2 = 0;
    bool e2_ok = (plan & HWINFO_MSR_PKG_CST_CONFIG) &&
                 msr_read_safe(MSR_PKG_CST_CONFIG_CONTROL, &e2) == 0;
    uint64_t now = timer_uptime_ms();

    uint64_t flags = spin_lock_irqsave(&state_lock);
    if (polls > 0 && now > last_poll_ms && now - last_poll_ms > max_gap_ms)
        max_gap_ms = now - last_poll_ms;
    polls++;
    last_poll_ms = now;
    for (uint32_t d = 0; d < HWINFO_EDOMS; d++) {
        domain_valid[d] = ok[d];
        if (ok[d])
            power_counter_feed(&counters[d], raw[d], now, wrap_ms);
    }
    cst_ok = e2_ok;
    if (e2_ok)
        cst_config = e2;
    spin_unlock_irqrestore(&state_lock, flags);
}

bool power_meter_attribution_on(void)
{
    uint64_t flags = spin_lock_irqsave(&state_lock);
    bool on = domain_valid[HWINFO_EDOM_PKG];
    spin_unlock_irqrestore(&state_lock, flags);
    return on;
}

/* poll_lock held: one estimate round with `energy_uj` since the last. */
static void round_with(uint64_t energy_uj)
{
    uint64_t busy = sched_busy_ns();
    uint64_t busy_d = round_primed && busy > round_busy_ns ? busy - round_busy_ns : 0;
    uint64_t programs_ns, ended_ns, whole_ns;
    uint64_t given = process_energy_round(round_primed ? energy_uj : 0, busy_d, &programs_ns,
                                          &ended_ns, &whole_ns);
    round_busy_ns = busy;
    round_ms = timer_uptime_ms();
    if (!round_primed) {
        round_primed = true;            /* the marks are set: shares from now */
        return;
    }
    uint64_t kernel_ns = whole_ns > programs_ns + ended_ns ? whole_ns - programs_ns - ended_ns : 0;
    uint64_t kernel = power_share(energy_uj, kernel_ns, whole_ns);
    uint64_t rest = energy_uj > given + kernel ? energy_uj - given - kernel : 0;
    uint64_t flags = spin_lock_irqsave(&state_lock);
    apps_uj += given;
    kernel_uj += kernel;
    unattributed_uj += rest;
    rounds++;
    spin_unlock_irqrestore(&state_lock, flags);
}

void power_meter_poll(bool round)
{
    mutex_lock(&poll_lock);
    prepare();
    read_meters();
    if (round && unit_ok) {
        uint64_t flags = spin_lock_irqsave(&state_lock);
        bool pkg = domain_valid[HWINFO_EDOM_PKG];
        uint64_t units = counters[HWINFO_EDOM_PKG].total;
        spin_unlock_irqrestore(&state_lock, flags);
        uint64_t now = timer_uptime_ms();
        if (pkg && (!round_primed || now - round_ms >= ROUND_MIN_MS)) {
            uint64_t d = round_primed && units > round_pkg_units ? units - round_pkg_units : 0;
            round_pkg_units = units;
            round_with(power_units_to_uj(d, unit_shift));
        }
    }
    mutex_unlock(&poll_lock);
}

void power_meter_test_round(uint64_t energy_uj)
{
    mutex_lock(&poll_lock);
    prepare();
    round_with(energy_uj);
    mutex_unlock(&poll_lock);
}

void power_meter_battery(const struct hwinfo_power *p, uint32_t poll_ms)
{
    /* All batteries as one: their rates and capacities add; the reading
     * is as new as the newest of them (they are read in one pass). */
    struct power_battery_sample s = { .rate_mw = HWINFO_POWER_UNKNOWN,
                                      .remaining_mwh = HWINFO_POWER_UNKNOWN,
                                      .poll_ms = poll_ms };
    bool rate_known = true, left_known = true;
    uint64_t rate = 0, left = 0;
    for (uint32_t i = 0; i < p->battery_count && i < HWINFO_BATTERIES_MAX; i++) {
        const struct hwinfo_battery *b = &p->batteries[i];
        if (!(b->flags & HWINFO_BAT_PRESENT))
            continue;
        s.present = true;
        if (b->state == HWINFO_POWER_STATE_DISCHARGING)
            s.discharging = true;
        if (b->updated_ms > s.read_ms)
            s.read_ms = b->updated_ms;
        if (b->rate_mw == HWINFO_POWER_UNKNOWN)
            rate_known = false;
        else
            rate += b->rate_mw;
        if (b->remaining_mwh == HWINFO_POWER_UNKNOWN)
            left_known = false;
        else
            left += b->remaining_mwh;
    }
    if (s.present && rate_known && rate < HWINFO_POWER_UNKNOWN)
        s.rate_mw = (uint32_t)rate;
    if (s.present && left_known && left < HWINFO_POWER_UNKNOWN)
        s.remaining_mwh = (uint32_t)left;
    uint64_t flags = spin_lock_irqsave(&state_lock);
    if (!battery_ready) {
        power_battery_init(&battery);
        battery_ready = true;
    }
    power_battery_feed(&battery, &s);
    spin_unlock_irqrestore(&state_lock, flags);
}

static uint64_t coarse_uj(uint64_t uj)
{
    return uj - uj % COARSE_UJ;
}

void power_meter_read(struct hwinfo_energy *out, bool root)
{
    power_meter_poll(false);
    struct backlight_report bl;
    backlight_report(&bl);
    struct audio_info ai;
    bool audio = audio_get_info(&ai) == 0;

    uint64_t now = timer_uptime_ms();
    uint64_t flags = spin_lock_irqsave(&state_lock);
    out->now_ms = now;
    out->polls = polls;
    out->max_gap_ms = max_gap_ms;
    out->flags = (unit_ok ? HWINFO_ENERGY_RAPL : 0) | (hypervisor ? HWINFO_ENERGY_HYPERVISOR : 0) |
                 (domain_valid[HWINFO_EDOM_PKG] ? HWINFO_ENERGY_ATTRIBUTION : 0);
    out->energy_unit_shift = unit_shift;
    for (uint32_t d = 0; d < HWINFO_EDOMS; d++) {
        struct hwinfo_energy_domain *e = &out->domains[d];
        const struct power_counter *c = &counters[d];
        e->flags = ((plan & domain_msr[d].bit) && unit_ok ? HWINFO_EDOM_TRIED : 0) |
                   (domain_valid[d] ? HWINFO_EDOM_VALID : 0) |
                   (domain_valid[d] && !c->moved && c->last == 0 ? HWINFO_EDOM_ZERO : 0) |
                   (c->gap ? HWINFO_EDOM_GAP : 0);
        e->energy_uj = power_units_to_uj(c->total, unit_shift);
        e->raw = c->last;
        e->wraps = c->wraps;
        e->read_ms = c->last_ms;
    }
    if (!root) {
        /* Coarse, and the same answer for COARSE_MS: abi/hwinfo.h. */
        if (!coarse_set || now - coarse_ms >= COARSE_MS) {
            for (uint32_t d = 0; d < HWINFO_EDOMS; d++) {
                coarse[d] = out->domains[d];
                coarse[d].energy_uj = coarse_uj(coarse[d].energy_uj);
                coarse[d].raw &= ~(uint64_t)0x3FF;
            }
            coarse_ms = now;
            coarse_set = true;
        }
        memcpy(out->domains, coarse, sizeof coarse);
        out->flags |= HWINFO_ENERGY_COARSE;
    }
    out->battery = battery.meter;
    if (!battery_ready) {
        out->battery.rate_mw = out->battery.remaining_mwh = HWINFO_POWER_UNKNOWN;
        out->battery.rate_min_mw = out->battery.rate_max_mw = HWINFO_POWER_UNKNOWN;
    }
    if (cst_ok) {
        out->flags |= HWINFO_ENERGY_CST_CONFIG;
        out->pkg_cst_config = cst_config;
        out->cst_locked = (cst_config >> 15) & 1;
        /* PSys is planned from Skylake on - the models whose 0xE2
         * encoding power_pc_limit knows. */
        out->cst_limit = power_pc_limit(cst_config, (plan & HWINFO_MSR_PSYS_ENERGY) != 0);
        if (out->cst_limit != HWINFO_PC_LIMIT_UNKNOWN)
            out->flags |= HWINFO_ENERGY_DECODED_CST;
    } else {
        out->cst_limit = HWINFO_PC_LIMIT_UNKNOWN;
    }
    out->attributed_apps_uj = root ? apps_uj : coarse_uj(apps_uj);
    out->attributed_kernel_uj = root ? kernel_uj : coarse_uj(kernel_uj);
    out->unattributed_uj = root ? unattributed_uj : coarse_uj(unattributed_uj);
    out->attribution_rounds = rounds;
    spin_unlock_irqrestore(&state_lock, flags);

    out->activity_kinds = HWINFO_ACT_KINDS;
    power_activity_read(out->activity);
    out->wifi_power_save = power_wifi_power_save();
    switch (bl.way) {
    case BACKLIGHT_UNDECIDED: out->backlight_way = HWINFO_BL_UNDECIDED; break;
    case BACKLIGHT_NONE:      out->backlight_way = HWINFO_BL_NONE; break;
    case BACKLIGHT_INTEL:     out->backlight_way = HWINFO_BL_INTEL; break;
    case BACKLIGHT_ACPI:      out->backlight_way = HWINFO_BL_ACPI; break;
    }
    out->backlight_flags = (bl.read ? HWINFO_BL_READ : 0) | (bl.panel_on ? HWINFO_BL_PANEL_ON : 0) |
                           (bl.pwm_on ? HWINFO_BL_PWM_ON : 0) | (bl.set ? HWINFO_BL_SET : 0);
    out->backlight_percent = bl.set ? bl.percent : HWINFO_POWER_UNKNOWN;
    out->backlight_duty = bl.duty;
    out->backlight_frequency = bl.frequency;
    out->audio_streams = audio_stream_count();
    out->audio_flags = (audio ? 1u : 0) | (audio_uses_null_output() ? 2u : 0);
}

/* ------------------------------------------------------------ wake-ups -- */

_Static_assert(HWINFO_INTERRUPTS_COARSE == 16, "one step for every coarse count");
#define COARSE_WAKEUPS(n) ((n) & ~(uint64_t)(HWINFO_INTERRUPTS_COARSE - 1))

void power_wakeups_read(struct hwinfo_wakeups *out, uint32_t uid, bool root)
{
    uint32_t n = 0;
    for (uint32_t i = 0; i < MAX_CPUS && n < HWINFO_CPUS_MAX; i++) {
        struct cpu *c = cpu_at(i);
        if (c == NULL || (i > 0 && !c->online))
            continue;
        struct hwinfo_wakeup_cpu *w = &out->cpus[n++];
        uint64_t ipis = __atomic_load_n(&c->ipis_received, __ATOMIC_RELAXED);
        uint64_t kicks = __atomic_load_n(&c->kicks_received, __ATOMIC_RELAXED);
        uint64_t slept_ns;
        w->index = i;
        w->timer_interrupts = __atomic_load_n(&c->timer_ticks, __ATOMIC_RELAXED);
        /* smp.c counts every IPI and, of them, the reschedule ones; the
         * rest are TLB shootdown IPIs (the only other vector sent). */
        w->resched_ipis = kicks;
        w->tlb_ipis = ipis > kicks ? ipis - kicks : 0;
        w->shootdowns = __atomic_load_n(&c->shootdowns, __ATOMIC_RELAXED);
        w->lazy_tlb_flushes = __atomic_load_n(&c->tlb_lazy_flushes, __ATOMIC_RELAXED);
        cpu_idle_cpu_totals(i, &w->idle_sleeps, &slept_ns);
        /* Anyone but root: rounded down, as HWINFO_INTERRUPTS' counts
         * (K473, K494; abi/hwinfo.h "WHO MAY"). Exact, an idle processor's
         * timer interrupts and sleeps step at each key press. */
        if (!root) {
            w->timer_interrupts = COARSE_WAKEUPS(w->timer_interrupts);
            w->resched_ipis = COARSE_WAKEUPS(w->resched_ipis);
            w->tlb_ipis = COARSE_WAKEUPS(w->tlb_ipis);
            w->shootdowns = COARSE_WAKEUPS(w->shootdowns);
            w->lazy_tlb_flushes = COARSE_WAKEUPS(w->lazy_tlb_flushes);
            w->idle_sleeps = COARSE_WAKEUPS(w->idle_sleeps);
        }
    }
    out->cpu_count = n;
    if (!root)
        out->h.flags |= HWINFO_FLAG_COARSE;

    /* The kernel's threads first (names public; counts coarse unless
     * root, as SYS_STATS's CPU times), then the programs'. */
    size_t kernel_total = 0, listed = 0;
    struct kernel_thread_wakeups *k = kmalloc(sizeof *k * HWINFO_WAKEUP_THREADS_MAX);
    if (k != NULL) {
        size_t got = thread_kernel_wakeups(k, HWINFO_WAKEUP_THREADS_MAX, &kernel_total);
        for (size_t i = 0; i < got; i++) {
            struct hwinfo_wakeup_thread *t = &out->threads[listed++];
            t->tid = k[i].id;
            t->pid = 0;
            t->uid = 0;
            t->flags = HWINFO_WAKE_KERNEL | (root ? 0 : HWINFO_WAKE_COARSE);
            t->wakeups = root ? k[i].wakeups : COARSE_WAKEUPS(k[i].wakeups);
            t->timer_wakeups = root ? k[i].timer_wakeups : COARSE_WAKEUPS(k[i].timer_wakeups);
            strlcpy(t->name, k[i].name, sizeof t->name);
        }
        kfree(k);
    } else {
        out->h.flags |= HWINFO_FLAG_TRUNCATED;      /* no memory: kernel's left out */
    }
    size_t program_total = 0;
    listed += process_wakeup_threads(&out->threads[listed], HWINFO_WAKEUP_THREADS_MAX - listed,
                                     uid, root, &program_total, &out->hidden_wakeups,
                                     &out->hidden_timer_wakeups);
    out->thread_count = (uint32_t)listed;
    out->thread_total = (uint32_t)(kernel_total + program_total);
    if (kernel_total + program_total > listed)
        out->h.flags |= HWINFO_FLAG_TRUNCATED;
}

/* ------------------------------------------------- per-program energy -- */

void power_app_energy_read(struct hwinfo_app_energy *out, uint32_t uid, bool root)
{
    power_meter_poll(false);
    uint64_t flags = spin_lock_irqsave(&state_lock);
    bool on = domain_valid[HWINFO_EDOM_PKG];
    out->rounds = rounds;
    out->kernel_uj = kernel_uj;
    out->unattributed_uj = unattributed_uj;
    spin_unlock_irqrestore(&state_lock, flags);
    if (on) {
        out->flags |= HWINFO_APP_ENERGY_ON;
    } else {
        strlcpy(out->why,
                hypervisor   ? "a virtual machine: no RAPL energy counter"
                : !unit_ok   ? "this processor has no RAPL energy counter Kovalen knows"
                             : "the processor refused its package energy counter",
                sizeof out->why);
    }
    process_energy_snapshot(out, uid, root);
    if (!root) {
        /* As HWINFO_ENERGY: the estimate comes from RAPL, so 1/16 J steps. */
        out->kernel_uj = coarse_uj(out->kernel_uj);
        out->unattributed_uj = coarse_uj(out->unattributed_uj);
        out->others_uj = coarse_uj(out->others_uj);
        for (uint32_t i = 0; i < out->count; i++)
            out->apps[i].energy_uj = coarse_uj(out->apps[i].energy_uj);
        for (uint32_t i = 0; i < out->group_count; i++)
            out->groups[i].energy_uj = coarse_uj(out->groups[i].energy_uj);
    }
}

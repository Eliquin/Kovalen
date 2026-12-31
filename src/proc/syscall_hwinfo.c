/*
 * syscall_hwinfo.c - SYS_HWINFO (81): read-only hardware inventory and
 * sensors for the System Monitor. abi/hwinfo.h describes every answer;
 * src/drivers/sensors/ produces them.
 *
 * This file only checks the arguments, decides what the caller may see,
 * and copies the answer out. Each answer is built completely in kernel
 * memory first (they are a few KiB, too big for the kernel stack), then
 * copied with copy_to_user - no lock is held while user memory is
 * touched. Serial numbers, UUIDs are blanked for anyone but root
 * (HWINFO_FLAG_MASKED); the kernel log only goes to root; interrupt
 * counts, energies and the random generator's counts are coarse for
 * anyone but root (or, for the generator, the person at the computer),
 * and the processors' idle times are a copy up to a second old.
 */
#include "drivers/backlight.h"
#include "proc/syscall_hwinfo.h"
#include "proc/cred.h"
#include "proc/uaccess.h"
#include "drivers/sensors/sensors.h"
#include "drivers/sensors/watchdog.h"
#include "mm/kheap.h"
#include "lib/klog.h"
#include "drivers/driver_list.h"
#include "fs/storage.h"
#include "lib/errno.h"
#include "lib/string.h"
#include "sync/spinlock.h"
#include "sync/mutex.h"
#include "drivers/timer.h"
#include "drivers/acpi/battery.h"
#include "arch/x86_64/cpu_power.h"
#include "arch/x86_64/cpu_idle.h"
#include "drivers/acpi/thermal.h"
#include "proc/syscall_audio.h"
#include "abi/syscall.h"
#include "drivers/power/power_meter.h"
#include "boot/boot_stage.h"
#include "lib/random.h"
#include "security/random_seed.h"
#include "arch/x86_64/cpu_info.h"
#include "boot/verified_boot.h"
#include "shell/power.h"

/* The full size of each answer (HWINFO_LOG: text, not listed). */
static size_t answer_size(uint64_t op)
{
    switch (op) {
    case HWINFO_CPU:        return sizeof(struct hwinfo_cpu);
    case HWINFO_SMBIOS:     return sizeof(struct hwinfo_smbios);
    case HWINFO_ACPI:       return sizeof(struct hwinfo_acpi);
    case HWINFO_PCI:        return sizeof(struct hwinfo_pci);
    case HWINFO_USB:        return sizeof(struct hwinfo_usb);
    case HWINFO_NVME:       return sizeof(struct hwinfo_nvme);
    case HWINFO_INTERRUPTS: return sizeof(struct hwinfo_interrupts);
    case HWINFO_SYSTEM:     return sizeof(struct hwinfo_system);
    case HWINFO_WATCHDOG:   return sizeof(struct hwinfo_watchdog);
    case HWINFO_DRIVERS:    return sizeof(struct hwinfo_drivers);
    case HWINFO_POWER:      return sizeof(struct hwinfo_power);
    case HWINFO_THERMAL:    return sizeof(struct hwinfo_thermal);
    case HWINFO_FIRMWARE:   return sizeof(struct hwinfo_firmware);
    case HWINFO_ENERGY:     return sizeof(struct hwinfo_energy);
    case HWINFO_DEVICE_POWER: return sizeof(struct hwinfo_device_power);
    case HWINFO_WAKEUPS:    return sizeof(struct hwinfo_wakeups);
    case HWINFO_APP_ENERGY: return sizeof(struct hwinfo_app_energy);
    case HWINFO_BOOT_STAGES: return sizeof(struct hwinfo_boot_stages);
    case HWINFO_LOG_ENTRIES: return sizeof(struct hwinfo_log_entries);
    case HWINFO_RANDOM:     return sizeof(struct hwinfo_random);
    case HWINFO_BOOT_CHECK: return sizeof(struct hwinfo_boot_check);
    }
    return 0;
}

uint32_t hwinfo_answer_version(uint64_t op, size_t written)
{
    /* abi/hwinfo.h, VERSIONS: the version the caller's size covers. */
    if (op == HWINFO_INTERRUPTS)
        return written >= sizeof(struct hwinfo_interrupts) ? 4
             : written >= HWINFO_INTERRUPTS_V3_SIZE      ? 3
             : written >= HWINFO_INTERRUPTS_V2_SIZE      ? 2 : 1;
    if (op == HWINFO_ACPI)
        return written >= sizeof(struct hwinfo_acpi) ? 2 : 1;
    if (op == HWINFO_POWER)
        return written >= sizeof(struct hwinfo_power) ? 4
             : written >= HWINFO_POWER_V3_SIZE        ? 3
             : written >= HWINFO_POWER_V2_SIZE        ? 2 : 1;
    if (op == HWINFO_SYSTEM)
        return written >= sizeof(struct hwinfo_system) ? 5
             : written >= HWINFO_SYSTEM_V4_SIZE      ? 4
             : written >= HWINFO_SYSTEM_V3_SIZE      ? 3
             : written >= HWINFO_SYSTEM_V2_SIZE      ? 2 : 1;
    return 1;
}

/* HWINFO_LOG: the kernel log's text, root only. */
static int64_t hwinfo_log(void *out, size_t size)
{
    struct cred me = cred_current();
    if (!cred_is_root(&me))
        return -EPERM;
    if (size > HWINFO_LOG_MAX)
        size = HWINFO_LOG_MAX;
    char *text = kmalloc(size);
    if (text == NULL)
        return -ENOMEM;
    size_t n = klog_history_text(text, size);
    if (n >= size)
        n = size - 1;
    text[n] = '\0';
    int rc = copy_to_user(out, text, n + 1);
    kfree(text);
    return rc < 0 ? rc : (int64_t)(n + 1);
}

/* HWINFO_LOG_ENTRIES: the kernel log as records (abi/hwinfo.h), root
 * only, from sequence `from` on. */
_Static_assert(KLOG_OK == HWINFO_LOG_OK && KLOG_INFO == HWINFO_LOG_INFO &&
               KLOG_WARN == HWINFO_LOG_WARN && KLOG_FAIL == HWINFO_LOG_FAIL &&
               KLOG_DETAIL == HWINFO_LOG_DETAIL, "the levels are the ABI's");
_Static_assert(KLOG_ENTRY_CUT == HWINFO_LOG_ENTRY_CUT && KLOG_ENTRY_BOOT == HWINFO_LOG_ENTRY_BOOT,
               "the flags are the ABI's");
_Static_assert(KLOG_SOURCE_MAX == HWINFO_LOG_SOURCE && KLOG_TEXT_MAX == HWINFO_LOG_TEXT,
               "the sizes are the ABI's");

static int hwinfo_log_entries(struct hwinfo_log_entries *answer, uint64_t from, bool root)
{
    if (!root)
        return -EPERM;
    /* klog's own records first (its layout is its own), then field by
     * field into the ABI's. */
    struct klog_entry *got = kmalloc(HWINFO_LOG_ENTRIES_MAX * sizeof *got);
    if (got == NULL)
        return -ENOMEM;
    struct klog_entries_info info;
    size_t count = klog_entries(from, got, HWINFO_LOG_ENTRIES_MAX, &info);
    for (size_t i = 0; i < count; i++) {
        struct hwinfo_log_entry *o = &answer->entries[i];
        o->sequence = got[i].sequence;
        o->time_ms = got[i].time_ms;
        o->level = got[i].level;
        o->flags = got[i].flags;
        memcpy(o->source, got[i].source, sizeof o->source);
        memcpy(o->text, got[i].text, sizeof o->text);
    }
    kfree(got);
    answer->first_kept = info.first_kept;
    answer->next = info.next;
    answer->boot_lost = info.boot_lost;
    answer->count = (uint32_t)count;
    return 0;
}

/*
 * HWINFO_RANDOM (abi/hwinfo.h, "the random generator"): counts from
 * lib/random.h and security/random_seed.h, never the generator's state.
 * Exact for root and the person at the computer; for anyone else the
 * answer made at most RANDOM_COARSE_MS ago, so event counts can't be read
 * fast enough to time someone's typing.
 */
#define RANDOM_COARSE_MS 1000
_Static_assert(ENTROPY_VERDICTS <= HWINFO_RANDOM_VERDICTS, "the verdicts fit");
_Static_assert(RANDOM_SOURCES <= HWINFO_RANDOM_SOURCES_MAX, "the sources fit");
_Static_assert(ENTROPY_CREDITED == HWINFO_RANDOM_VERDICT_EARNED &&
               ENTROPY_FIRST == HWINFO_RANDOM_VERDICT_FIRST &&
               ENTROPY_SAME_VALUE == HWINFO_RANDOM_VERDICT_SAME &&
               ENTROPY_STUCK == HWINFO_RANDOM_VERDICT_STUCK &&
               ENTROPY_REGULAR == HWINFO_RANDOM_VERDICT_REGULAR &&
               ENTROPY_UNHEALTHY == HWINFO_RANDOM_VERDICT_UNHEALTHY &&
               ENTROPY_RATE_CAPPED == HWINFO_RANDOM_VERDICT_CAPPED, "the verdicts are the ABI's");

static void random_answer(struct hwinfo_random *r)
{
    random_settle();                    /* input may have made it ready */
    struct random_stats *st = kmalloc(sizeof *st);
    if (st == NULL)
        return;                         /* (all zero: "not known") */
    random_get_stats(st);
    const struct cpu_info *cpu = cpu_info();
    bool seed = (cpu->features & CPU_FEATURE_RDSEED) != 0;
    bool rand = (cpu->features & CPU_FEATURE_RDRAND) != 0;
    r->cpu_source = seed ? HWINFO_RANDOM_CPU_RDSEED
                  : rand ? HWINFO_RANDOM_CPU_RDRAND : HWINFO_RANDOM_CPU_NONE;
    if (st->ready)
        r->flags |= HWINFO_RANDOM_READY;
    if (st->cpu_bits > 0)
        r->flags |= HWINFO_RANDOM_CPU_COUNTED;
    if (!st->trust_cpu)
        r->flags |= HWINFO_RANDOM_CPU_UNTRUSTED;
    if (!st->trust_jitter)
        r->flags |= HWINFO_RANDOM_JITTER_UNTRUSTED;
    if (st->cpu_broken)
        r->flags |= HWINFO_RANDOM_CPU_BROKEN;
    /* Not ready: the progress READY waits for - the pool's credit (READY
     * comes from one reseed of 256 bits in it) - not the sum since boot,
     * which counts bits earlier small reseeds already used. */
    uint64_t credited = (uint64_t)(st->ready ? st->credited_bits : st->pool_bits) +
                        st->pending_input_bits;
    r->credited_bits = credited > UINT32_MAX / 2 ? UINT32_MAX / 2 : (uint32_t)credited;
    r->ready_bits = HWINFO_RANDOM_READY_BITS;
    r->ready_ms = st->ready_ms;
    r->reseeds = st->reseeds;
    r->cpu_bits = st->cpu_bits;
    r->jitter_bits = st->jitter_bits_credited;
    r->input_bits = st->input_bits;
    r->seed_bits = st->seed_bits;
    r->folds = st->folds;
    r->last_fold_ms = st->last_fold_ms;
    r->source_count = RANDOM_SOURCES;
    for (int i = 0; i < RANDOM_SOURCES; i++) {
        const struct random_source_stats *s = &st->sources[i];
        struct hwinfo_random_source *o = &r->sources[i];
        strlcpy(o->name, random_source_name((enum random_source)i), sizeof o->name);
        o->events = s->samples;
        o->earned_eighths = s->credited_eighths;
        for (int v = 0; v < ENTROPY_VERDICTS; v++)
            o->verdicts[v] = s->verdicts[v];
        o->health_failures = s->rct_failures + s->apt_failures;
        o->health = s->unhealthy ? HWINFO_RANDOM_HEALTH_FAILED : HWINFO_RANDOM_HEALTH_GOOD;
        o->cap_bits_per_s = s->cap_bits_per_s;
    }
    kfree(st);
    random_seed_report(r);
}

static struct spinlock random_coarse_lock = SPINLOCK_INIT("hwinfo random");
static struct hwinfo_random random_coarse;
static uint64_t random_coarse_ms;
static bool random_coarse_set;

/* The answer for `exact` callers, else the kept one (made again once it
 * is RANDOM_COARSE_MS old). */
static void hwinfo_random(struct hwinfo_random *r, bool exact)
{
    if (exact) {
        random_answer(r);
        return;
    }
    uint64_t now = timer_uptime_ms();
    uint64_t flags = spin_lock_irqsave(&random_coarse_lock);
    bool fresh = random_coarse_set && now - random_coarse_ms < RANDOM_COARSE_MS;
    if (fresh)
        *r = random_coarse;
    spin_unlock_irqrestore(&random_coarse_lock, flags);
    if (!fresh) {
        random_answer(r);               /* (not under the spinlock: it allocates) */
        flags = spin_lock_irqsave(&random_coarse_lock);
        random_coarse = *r;
        random_coarse_ms = now;
        random_coarse_set = true;
        spin_unlock_irqrestore(&random_coarse_lock, flags);
    }
    r->flags |= HWINFO_RANDOM_COARSE;
}

/*
 * The energy counters (RAPL) for anyone but root, coarsely (audit 2):
 * read fast and finely they are a power side channel on what another
 * account or the kernel computes (Platypus, CVE-2020-8694 - Linux made
 * them root-only). A watt reading over a second keeps working: the
 * values are cut to 1/16 J steps (the unit is usually 1/16384 J) and
 * change at most twice a second.
 */
#define ENERGY_COARSE_MASK  (~(uint64_t)0x3FF)
#define ENERGY_COARSE_MS    500
/* The package block as it was at the last refresh: the energy, the
 * package C-state counters and the moment, all of one reading, so ratios
 * between two answers stay right. */
struct package_block {
    uint64_t pkg_energy, pp0_energy, pp1_energy, dram_energy;
    uint64_t pkg_c2, pkg_c3, pkg_c6, pkg_c7, pkg_c8, pkg_c9, pkg_c10;
    uint64_t package_tsc, package_ms;
};
static struct spinlock energy_lock = SPINLOCK_INIT("hwinfo energy");
static uint64_t coarse_ms;
static bool coarse_set;
static struct package_block coarse;

static void energy_coarsen(struct hwinfo_cpu *c)
{
    uint64_t now = timer_uptime_ms();
    uint64_t flags = spin_lock_irqsave(&energy_lock);
    if (!coarse_set || now - coarse_ms >= ENERGY_COARSE_MS) {
        coarse = (struct package_block){
            c->pkg_energy & ENERGY_COARSE_MASK, c->pp0_energy & ENERGY_COARSE_MASK,
            c->pp1_energy & ENERGY_COARSE_MASK, c->dram_energy & ENERGY_COARSE_MASK,
            c->pkg_c2, c->pkg_c3, c->pkg_c6, c->pkg_c7, c->pkg_c8, c->pkg_c9, c->pkg_c10,
            c->package_tsc, c->package_ms };
        coarse_ms = now;
        coarse_set = true;
    }
    c->pkg_energy = coarse.pkg_energy;   c->pp0_energy = coarse.pp0_energy;
    c->pp1_energy = coarse.pp1_energy;   c->dram_energy = coarse.dram_energy;
    c->pkg_c2 = coarse.pkg_c2; c->pkg_c3 = coarse.pkg_c3; c->pkg_c6 = coarse.pkg_c6;
    c->pkg_c7 = coarse.pkg_c7; c->pkg_c8 = coarse.pkg_c8; c->pkg_c9 = coarse.pkg_c9;
    c->pkg_c10 = coarse.pkg_c10;
    c->package_tsc = coarse.package_tsc;
    c->package_ms = coarse.package_ms;
    spin_unlock_irqrestore(&energy_lock, flags);
}

/*
 * HWINFO_BOOT_CHECK (abi/hwinfo.h): the boot files hashed again, root's
 * `bootcheck`. Root only - it hashes every file the kernel kept, so anyone
 * calling it in a loop would cost the machine - and never an agent's.
 */
_Static_assert(sizeof(((struct hwinfo_boot_check *)0)->policy_reason) ==
               BOOT_POLICY_REASON_MAX, "the reason fits");

static void boot_check_report(const char *path, enum boot_file_outcome outcome, bool critical,
                              void *context)
{
    struct hwinfo_boot_check *c = context;
    /* An optional file that isn't here is normal (the development list
     * names the test programs too): not reported, as the boot does. */
    if (outcome == BOOT_FILE_UNCHECKED && !critical)
        return;
    if (c->reported < HWINFO_BOOT_CHECK_FILES) {
        struct hwinfo_boot_check_file *f = &c->files[c->reported];
        strlcpy(f->path, path, sizeof f->path);
        f->outcome = outcome == BOOT_FILE_CHANGED  ? HWINFO_BOOT_FILE_CHANGED
                   : outcome == BOOT_FILE_UNLISTED ? HWINFO_BOOT_FILE_UNLISTED
                                                   : HWINFO_BOOT_FILE_NOT_LOADED;
        f->critical = critical ? 1 : 0;
    }
    c->reported++;
}

static int hwinfo_boot_check(struct hwinfo_boot_check *c, bool root)
{
    if (cred_current().agent != 0)
        return -EACCES;
    if (!root)
        return -EPERM;
    memset(c, 0, sizeof *c);
    struct verified_boot_recheck r;
    verified_boot_recheck(&r, boot_check_report, c);
    switch (r.list) {
    case BOOT_LIST_ABSENT:  c->list = HWINFO_BOOT_LIST_ABSENT; break;
    case BOOT_LIST_EMPTY:   c->list = HWINFO_BOOT_LIST_EMPTY; break;
    case BOOT_LIST_DAMAGED: c->list = HWINFO_BOOT_LIST_DAMAGED; break;
    case BOOT_LIST_FOREIGN: c->list = HWINFO_BOOT_LIST_FOREIGN; break;
    case BOOT_LIST_VALID:   c->list = HWINFO_BOOT_LIST_VALID; break;
    }
    c->checked = r.checked;
    c->changed = r.changed;
    c->unlisted = r.unlisted;
    c->not_loaded = r.not_loaded;
    c->critical_not_loaded = r.critical_not_loaded;
    const struct boot_policy_result *p = &verified_boot_status()->policy;
    c->fails_closed = p->fails_closed ? 1 : 0;
    strlcpy(c->policy_reason, p->reason, sizeof c->policy_reason);
    return 0;
}

/*
 * HWINFO_INTERRUPTS for anyone but root (K473; abi/hwinfo.h, "WHO MAY"):
 * every count rounded down to HWINFO_INTERRUPTS_COARSE. Exact and read in
 * a fast loop, the keyboard's line (IRQ 1, or the USB controller's
 * vector) and an idle CPU's wake-ups step at each key press, which times
 * someone's typing from another account. Rounding keeps the answer live
 * (no kept copy, as HWINFO_RANDOM has): System Monitor computes rates
 * from its own clock between two samples, and a copy up to a second old
 * would make those rates jump. Rounding down keeps every count monotonic
 * and keeps a <= b between two counts that had it.
 */
_Static_assert((HWINFO_INTERRUPTS_COARSE & (HWINFO_INTERRUPTS_COARSE - 1)) == 0,
               "the step is a power of two (a mask rounds down)");
#define IRQ_COARSE(n) ((n) & ~(uint64_t)(HWINFO_INTERRUPTS_COARSE - 1))

static void interrupts_coarsen(struct hwinfo_interrupts *q)
{
    for (int line = 0; line < 16; line++)
        q->irq[line] = IRQ_COARSE(q->irq[line]);
    q->spurious = IRQ_COARSE(q->spurious);
    /* All entries, not only cpu_count/source_count ones: the unused ones
     * are zero (hwinfo_fill cleared the answer), and so stay. */
    for (int i = 0; i < HWINFO_CPUS_MAX; i++) {
        q->cpus[i].timer_ticks = IRQ_COARSE(q->cpus[i].timer_ticks);
        q->cpus[i].ipis = IRQ_COARSE(q->cpus[i].ipis);
        q->cpus[i].shootdowns = IRQ_COARSE(q->cpus[i].shootdowns);
        q->cpu_idle[i].ticks = IRQ_COARSE(q->cpu_idle[i].ticks);
        q->cpu_idle[i].sleeps = IRQ_COARSE(q->cpu_idle[i].sleeps);
    }
    for (int i = 0; i < HWINFO_IRQ_SOURCES_MAX; i++)
        q->sources[i].count = IRQ_COARSE(q->sources[i].count);
    q->h.flags |= HWINFO_FLAG_COARSE;
}

/*
 * cpu_idle[] for anyone but root (K494; abi/hwinfo.h, "WHO MAY"): a copy
 * read at most once every HWINFO_IDLE_KEPT_MS, given to every such
 * caller until then. Rounding would not do here: an idle processor's
 * sleep_us grows by the whole sleep at the moment a key press ends it,
 * and its STOPPED flag clears then, so a reader in a fast loop sees the
 * press whatever the step. With a kept copy the reader learns only how
 * each processor slept in each second; idle_sampled_us says when the copy
 * was read, so a rate over it uses the right interval. The whole entry is
 * kept, not only the durations, so sleeps and sleep_us stay one sample
 * (System Monitor divides one by the other).
 *
 * The copy is read afresh, early, when the processors listed changed
 * (one came online): then the kept entries no longer line up with
 * cpus[]. That needs no key press, so it tells nothing.
 */
static struct mutex idle_kept_lock = MUTEX_INIT(idle_kept_lock, "hwinfo idle kept");
static struct hwinfo_cpu_idle idle_kept[HWINFO_CPUS_MAX];      /* under idle_kept_lock */
static uint32_t idle_kept_count;
static uint64_t idle_kept_us;                                  /* its idle_sampled_us */
static bool idle_kept_valid;

static void interrupts_keep_idle(struct hwinfo_interrupts *q)
{
    mutex_lock(&idle_kept_lock);
    /* q was read just now: its own idle_sampled_us is "now". */
    /* A copy newer than q (another caller read and kept one between
     * q's reading and this lock) is kept too: never step it back. */
    bool fresh = idle_kept_valid && idle_kept_count == q->cpu_count &&
                 (q->idle_sampled_us < idle_kept_us ||
                  q->idle_sampled_us - idle_kept_us < (uint64_t)HWINFO_IDLE_KEPT_MS * 1000);
    for (uint32_t i = 0; fresh && i < q->cpu_count && i < HWINFO_CPUS_MAX; i++)
        fresh = idle_kept[i].index == q->cpu_idle[i].index;
    if (fresh) {
        memcpy(q->cpu_idle, idle_kept, sizeof q->cpu_idle);
        q->idle_sampled_us = idle_kept_us;
    } else {
        memcpy(idle_kept, q->cpu_idle, sizeof idle_kept);
        idle_kept_count = q->cpu_count;
        idle_kept_us = q->idle_sampled_us;
        idle_kept_valid = true;
    }
    mutex_unlock(&idle_kept_lock);
}

/*
 * HWINFO_POWER's idle counts for anyone but root (K508; abi/hwinfo.h,
 * "WHO MAY"): kept as cpu_idle[] above, and for the same reason - each
 * idle state's residency_us grows by the whole sleep when a key press
 * ends it. Kept: idle_entries and each state's usage and residency_us,
 * read in one go (cpu_idle_report), so a share of time over two answers
 * is one sample's. The table itself (names, hints, latencies) and the
 * rest of `cpu` stay live. A different table (the kernel read _CST again:
 * new counts from 0) is read afresh at once; that needs no key press.
 */
static struct mutex power_kept_lock = MUTEX_INIT(power_kept_lock, "hwinfo power idle kept");
static struct {                                                /* under power_kept_lock */
    uint32_t source, count;
    uint32_t hint[HWINFO_CSTATES_MAX];
    uint64_t usage[HWINFO_CSTATES_MAX], residency_us[HWINFO_CSTATES_MAX];
    uint64_t entries, sampled_us;
    bool valid;
} power_kept;

static void power_keep_idle(struct hwinfo_power *p)
{
    struct hwinfo_cpu_power *c = &p->cpu;
    uint32_t n = c->cstate_count < HWINFO_CSTATES_MAX ? c->cstate_count : HWINFO_CSTATES_MAX;
    mutex_lock(&power_kept_lock);
    /* As interrupts_keep_idle: a copy newer than p (kept by another
     * caller after p was read) is given too, never stepped back. */
    bool fresh = power_kept.valid && power_kept.source == c->idle_source &&
                 power_kept.count == c->cstate_count &&
                 (p->cpu_idle_sampled_us < power_kept.sampled_us ||
                  p->cpu_idle_sampled_us - power_kept.sampled_us <
                      (uint64_t)HWINFO_IDLE_KEPT_MS * 1000);
    for (uint32_t i = 0; fresh && i < n; i++)
        fresh = power_kept.hint[i] == c->cstates[i].mwait_hint;
    if (fresh) {
        for (uint32_t i = 0; i < n; i++) {
            c->cstates[i].usage = power_kept.usage[i];
            c->cstates[i].residency_us = power_kept.residency_us[i];
        }
        c->idle_entries = power_kept.entries;
        p->cpu_idle_sampled_us = power_kept.sampled_us;
    } else {
        memset(&power_kept, 0, sizeof power_kept);
        power_kept.source = c->idle_source;
        power_kept.count = c->cstate_count;
        for (uint32_t i = 0; i < n; i++) {
            power_kept.hint[i] = c->cstates[i].mwait_hint;
            power_kept.usage[i] = c->cstates[i].usage;
            power_kept.residency_us[i] = c->cstates[i].residency_us;
        }
        power_kept.entries = c->idle_entries;
        power_kept.sampled_us = p->cpu_idle_sampled_us;
        power_kept.valid = true;
    }
    mutex_unlock(&power_kept_lock);
    c->flags |= HWINFO_CPUPM_IDLE_KEPT;
}

void hwinfo_idle_kept_forget(void)
{
    mutex_lock(&idle_kept_lock);
    idle_kept_valid = false;
    mutex_unlock(&idle_kept_lock);
    mutex_lock(&power_kept_lock);
    power_kept.valid = false;
    mutex_unlock(&power_kept_lock);
}

int hwinfo_fill(uint64_t op, uint64_t index, bool root, void *answer)
{
    size_t full = answer_size(op);
    if (full == 0)
        return -EINVAL;
    memset(answer, 0, full);
    int rc = 0;
    switch (op) {
    case HWINFO_CPU:
        cpu_sensors_read(answer);
        if (!root)
            energy_coarsen(answer);
        break;
    case HWINFO_SMBIOS:
        smbios_read(answer);
        if (!root)
            smbios_mask(answer);
        break;
    case HWINFO_ACPI:       inventory_acpi(answer); break;
    case HWINFO_PCI:        inventory_pci(answer); break;
    case HWINFO_USB:        inventory_usb(answer); break;
    case HWINFO_NVME: {
        struct hwinfo_nvme *n = answer;
        rc = inventory_nvme((uint32_t)index, n);
        if (rc == 0 && !root) {
            memset(n->serial, 0, sizeof n->serial);
            n->h.flags |= HWINFO_FLAG_MASKED;
        }
        break;
    }
    case HWINFO_INTERRUPTS:
        inventory_interrupts(answer);
        if (!root) {
            interrupts_keep_idle(answer);
            interrupts_coarsen(answer);
        }
        break;
    case HWINFO_SYSTEM:     inventory_system(answer); break;
    case HWINFO_WATCHDOG:   watchdog_read(answer); break;
    case HWINFO_DRIVERS:
        driver_list_report(answer);
        storage_driver_report(answer);
        break;
    case HWINFO_POWER: {
        struct hwinfo_power *p = answer;
        battery_read(p, root);
        /* The processor's part, whether or not the power service runs. */
        memset(&p->cpu, 0, sizeof p->cpu);
        cpu_power_report(&p->cpu);
        cpu_idle_report(&p->cpu);
        p->cpu_idle_sampled_us = timer_uptime_ns() / 1000;
        if (!root)
            power_keep_idle(p);
        /* Version 4: the shutdown, for anyone (K1101, K1105). */
        power_shutdown_report(&p->shutdown);
        break;
    }
    /* Both kept answers (no AML here) and the same for everyone:
     * abi/hwinfo.h says why nothing in them is root's. */
    case HWINFO_THERMAL:    thermal_read(answer); break;
    case HWINFO_FIRMWARE:   thermal_firmware_read(answer); break;
    /* The power kit (drivers/power/power_meter.h): whole-system figures
     * for anyone (energies coarse unless root); per-thread and
     * per-program ones only of the caller's account unless root. */
    case HWINFO_ENERGY:
        /* A recorder (`power report`) asks for the battery every few
         * seconds instead of every 30: battery_poke is rate-limited to
         * once a second by the driver, so asking costs nothing more. */
        if (index == HWINFO_ENERGY_FRESH_BATTERY)
            battery_poke();
        power_meter_read(answer, root);
        break;
    case HWINFO_DEVICE_POWER: power_devices_read(answer); break;
    case HWINFO_WAKEUPS:      power_wakeups_read(answer, cred_current().uid, root); break;
    case HWINFO_APP_ENERGY:   power_app_energy_read(answer, cred_current().uid, root); break;
    /* The boot's stages and workers (boot/boot_stage.h): for anyone, the
     * problem sentences only for root. */
    case HWINFO_BOOT_STAGES:  boot_stage_report(answer, root); break;
    case HWINFO_LOG_ENTRIES:  rc = hwinfo_log_entries(answer, index, root); break;
    case HWINFO_BOOT_CHECK:   rc = hwinfo_boot_check(answer, root); break;
    /* The random generator: counts for anyone, exact for the person at
     * the computer (see hwinfo_random). */
    case HWINFO_RANDOM: {
        struct cred me = cred_current();
        hwinfo_random(answer, me.agent == 0 && audio_may_change_volume(&me));
        break;
    }
    }
    if (rc < 0)
        return rc;
    struct hwinfo_header *h = answer;
    h->size = (uint32_t)full;
    h->version = hwinfo_answer_version(op, full);
    h->reserved = 0;
    return 0;
}

int64_t sys_hwinfo(uint64_t op, uint64_t out, uint64_t size, uint64_t index, uint64_t a5)
{
    /* The fifth register is past HWINFO's arguments and must be 0, as
     * abi/hwinfo.h says; one of the calls docs/APPS-SDK.md ("Reserved
     * fields and unused arguments") lists as refusing it (K461). */
    if (op >= HWINFO_OP_COUNT || a5 != 0)
        return -EINVAL;
    if (index != 0 && op != HWINFO_NVME && op != HWINFO_LOG_ENTRIES &&
        !(op == HWINFO_ENERGY && index == HWINFO_ENERGY_FRESH_BATTERY))
        return -EINVAL;
    if (op == HWINFO_NVME && index > 0xFFFFFFFFull)
        return -EINVAL;
    if (op == HWINFO_LOG) {
        if (size == 0)
            return -EINVAL;
        if (!user_range_ok((uintptr_t)out, size > HWINFO_LOG_MAX ? HWINFO_LOG_MAX : size))
            return -EFAULT;
        return hwinfo_log((void *)(uintptr_t)out, (size_t)size);
    }
    if (size < sizeof(struct hwinfo_header))
        return -EINVAL;
    size_t full = answer_size(op);
    size_t n = size < full ? (size_t)size : full;
    if (!user_range_ok((uintptr_t)out, n))
        return -EFAULT;
    void *answer = kmalloc(full);
    if (answer == NULL)
        return -ENOMEM;
    struct cred me = cred_current();
    int rc = hwinfo_fill(op, index, cred_is_root(&me), answer);
    if (rc == 0)
        ((struct hwinfo_header *)answer)->version = hwinfo_answer_version(op, n);
    if (rc == 0)
        rc = copy_to_user((void *)(uintptr_t)out, answer, n);
    kfree(answer);
    return rc < 0 ? rc : (int64_t)n;
}

/*
 * SYS_POWER_POLICY (88): the person at the computer answers the kernel's
 * power policy (abi/syscall.h; drivers/acpi/battery.h decides). The same
 * rule as the volume's: root, or a program of the logged-in account (with
 * nobody logged in, only the login screen: K976) - the desktop's dialog
 * and Settings run as that person.
 */
int64_t sys_power_policy(uint64_t op, uint64_t a, uint64_t b, uint64_t c, uint64_t d)
{
    if (b != 0 || c != 0 || d != 0)
        return -EINVAL;
    struct cred me = cred_current();
    if (op > POWER_POLICY_BACKLIGHT)
        return -EINVAL;
    if (op == POWER_POLICY_BACKLIGHT && a > 100)
        return -EINVAL;
    if (op == POWER_POLICY_CPU_PROFILE && a >= HWINFO_PROFILE_COUNT)
        return -EINVAL;
    if (op == POWER_POLICY_SAVER_ON_BATTERY && a > 1)
        return -EINVAL;
    if (!audio_may_change_volume(&me))
        return -EPERM;
    /* The processor's profile needs no AML (arch/x86_64/cpu_power.h). */
    if (op == POWER_POLICY_CPU_PROFILE)
        return cpu_power_set_profile((uint32_t)a);
    if (op == POWER_POLICY_SAVER_ON_BATTERY)
        return cpu_power_set_saver_on_battery(a != 0);
    /* The backlight: the Intel GPU's needs no AML (drivers/backlight.h). */
    if (op == POWER_POLICY_BACKLIGHT)
        return backlight_set((uint32_t)a);
    if (!battery_running())
        return -ENODEV;
    switch (op) {
    case POWER_POLICY_LID:
        if (a > 0xFFFFFFFFull)
            return -EINVAL;
        return battery_set_lid_action((uint32_t)a);
    case POWER_POLICY_BUTTON_SHOWN:
        return a != 0 ? -EINVAL : battery_button_shown();
    case POWER_POLICY_BUTTON_CANCEL:
        return a != 0 ? -EINVAL : battery_button_cancel();
    }
    return -EINVAL;
}

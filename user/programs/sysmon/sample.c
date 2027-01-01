/*
 * sample.c - the sampler thread: asks the kernel, keeps the statistics
 * and histories, and publishes finished snapshots. See sysmon.h.
 *
 * TWO THREADS, NO SHARED HALF-WRITTEN DATA
 * The sampler thread does every system call. It builds a whole snapshot
 * (every sensor's value, minimum, maximum, average, status, sparkline;
 * the diagnostics; the event log) in a buffer nobody else looks at, and
 * then publishes it with one assignment under the lock. There are three
 * buffers: the one being written, the latest published one, and the one
 * the window is reading (held from snapshot_acquire to _release). The
 * writer always takes a buffer that is neither of the other two, so the
 * window never sees a snapshot change under it and the sampler never
 * waits for the window to finish drawing. The inventory (slow, read once
 * and on demand) is published the same way, with three buffers too.
 * Releasing a buffer unmarks it only if it is the one marked as read
 * (audit 17, S1): the window takes the newer one before it gives back
 * the older, and the older's release must not unmark the newer, or the
 * writer would pick the buffer on the screen once `latest` moves on.
 *
 * The statistics and the 10-minute rings belong to this thread; the lock
 * is held only while they change (microseconds) so the window can copy
 * one sensor's history for its graph (sensor_history).
 *
 * COST
 * One sample is a handful of system calls: SYS_HWINFO for the processor
 * (each processor reads its own registers on its next timer tick), the
 * NVMe health (the kernel answers from its own copy unless a second has
 * passed), interrupts; the ordinary statistics calls. At most once per
 * refresh interval (default 1 s); the system information every 5 s and
 * the kernel log every 10 s. The services are two or three messages to
 * initk (its list a page at a time, and the selected one's details), at
 * most once a second, and again at once when the window selects another
 * service.
 */
#include "sysmon.h"

const uint32_t rate_ms[RATE_COUNT] = { 250, 500, 1000, 2000, 5000 };
const char *const rate_names[RATE_COUNT] = { "250 ms", "500 ms", "1 s", "2 s", "5 s" };

/* ------------------------------------------------------- shared state -- */

static mutex_t lock = MUTEX_INIT;
static cond_t wake = COND_INIT;
static struct snapshot buffers[3];
static int latest = -1, reading = -1;
static volatile uint64_t published_seq;
static struct inventory inventories[3];
static int inv_latest = -1, inv_reading = -1;
static volatile uint64_t inv_generation;

static uint32_t interval_ms = 1000;
static unsigned margin = 10;
static bool reset_wanted, inventory_wanted, stop_wanted, poke;
static thread_t thread;
static bool running;

/* ----------------------------------------------- sensor bookkeeping -- */

/* What the sampler remembers about a sensor between samples (by key). */
struct tracked {
    char     key[32];
    struct stats stats;
    struct ring ring;
    uint8_t  status;                /* last sample's                         */
    bool     seen_status;
    uint64_t seen_ms;               /* the last sample that had it           */
};
/* A key absent this long gives its slot to a new one when the table is
 * full (audit 17, S5): hot-plugged sticks, interfaces and interrupt
 * lines come and go, and a table that only grows would at last leave
 * new sensors with no history at all. */
#define TRACK_FORGET_MS (10ull * 60 * 1000)
static struct tracked tracked[SENSORS_MAX];
static uint32_t tracked_count;
static struct event events[EVENTS_MAX];
static uint32_t event_count;
static uint64_t events_total;

static struct tracked *track(const char *key, uint32_t hint, uint64_t now)
{
    struct tracked *t = NULL;
    if (hint < tracked_count && strcmp(tracked[hint].key, key) == 0)
        t = &tracked[hint];
    for (uint32_t i = 0; t == NULL && i < tracked_count; i++)
        if (strcmp(tracked[i].key, key) == 0)
            t = &tracked[i];
    if (t != NULL) {
        t->seen_ms = now;
        return t;
    }
    if (tracked_count < SENSORS_MAX) {
        t = &tracked[tracked_count++];
    } else {
        /* Full: the slot of the key gone longest, if gone long enough. */
        for (uint32_t i = 0; i < tracked_count; i++)
            if (now >= tracked[i].seen_ms + TRACK_FORGET_MS &&
                (t == NULL || tracked[i].seen_ms < t->seen_ms))
                t = &tracked[i];
        if (t == NULL)
            return NULL;
    }
    memset(t, 0, sizeof *t);
    t->seen_ms = now;
    strlcpy(t->key, key, sizeof t->key);
    stats_reset(&t->stats);
    ring_clear(&t->ring);
    return t;
}

static void event_add(const struct sensor *sen, const struct snapshot *snap, uint8_t from,
                      uint8_t to)
{
    if (event_count == EVENTS_MAX) {
        memmove(events, events + 1, sizeof events[0] * (EVENTS_MAX - 1));
        event_count--;
    }
    struct event *e = &events[event_count++];
    events_total++;
    e->uptime_ms = snap->uptime_ms;
    e->unix_time = snap->unix_time;
    e->from = from;
    e->to = to;
    e->unit = sen->unit;
    e->value = sen->value;
    snprintf(e->name, sizeof e->name, "%s: %s", snap->groups[sen->group].name, sen->name);
}

/* ------------------------------------------------- building a sample -- */

static int group_add(struct snapshot *s, const char *name, const char *detail)
{
    if (s->group_count == GROUPS_MAX)
        return GROUPS_MAX - 1;
    struct group *g = &s->groups[s->group_count];
    strlcpy(g->name, name, sizeof g->name);
    strlcpy(g->detail, detail != NULL ? detail : "", sizeof g->detail);
    return (int)s->group_count++;
}

static struct sensor scratch_sensor;     /* where an overflowing sensor goes */

static struct sensor *sensor_add(struct snapshot *s, int group, const char *key,
                                 const char *name, enum unit u)
{
    if (s->sensor_count == SENSORS_MAX) {
        s->sensors_dropped++;           /* not shown: said, never silent (S5) */
        memset(&scratch_sensor, 0, sizeof scratch_sensor);
        return &scratch_sensor;
    }
    struct sensor *sen = &s->sensors[s->sensor_count++];
    memset(sen, 0, sizeof *sen);
    strlcpy(sen->key, key, sizeof sen->key);
    strlcpy(sen->name, name, sizeof sen->name);
    sen->group = (uint8_t)group;
    sen->unit = (uint8_t)u;
    return sen;
}

static void sensor_set(struct sensor *sen, int64_t value)
{
    sen->valid = true;
    sen->value = value;
}

static void sensor_na(struct sensor *sen, const char *reason)
{
    sen->valid = false;
    strlcpy(sen->reason, reason, sizeof sen->reason);
}

/* After all sensors: statistics, rings, status, events, sparklines. */
static void finalize(struct snapshot *s, bool reset)
{
    mutex_lock(&lock);
    if (reset) {
        for (uint32_t i = 0; i < tracked_count; i++) {
            stats_reset(&tracked[i].stats);
            ring_clear(&tracked[i].ring);
            tracked[i].seen_status = false;
        }
        event_count = 0;
        events_total = 0;
    }
    for (uint32_t i = 0; i < s->sensor_count; i++) {
        struct sensor *sen = &s->sensors[i];
        struct tracked *t = track(sen->key, i, s->uptime_ms);
        sen->status = (uint8_t)classify(&sen->range, (enum unit)sen->unit, sen->valid,
                                        sen->value, margin);
        if (t == NULL) {
            s->sensors_untracked++;     /* said on the Sensors page and in --json */
            continue;
        }
        if (sen->valid)
            stats_add(&t->stats, sen->value);
        ring_push(&t->ring, sen->valid ? sen->value : VALUE_INVALID);
        sen->has_stats = t->stats.count > 0;
        if (sen->has_stats) {
            sen->min = t->stats.min;
            sen->max = t->stats.max;
            sen->avg = stats_average(&t->stats);
        }
        sen->spark_count = (uint16_t)ring_tail(&t->ring, sen->spark, SPARK_LENGTH);
        /* Events: entering amber or red, and coming back. */
        if (sen->valid && sen->status != STATUS_NONE) {
            uint8_t before = t->seen_status ? t->status : STATUS_OK;
            if (sen->status != before && (sen->status >= STATUS_WARN || before >= STATUS_WARN))
                event_add(sen, s, before, sen->status);
            t->status = sen->status;
            t->seen_status = true;
        }
    }
    s->event_count = event_count;
    memcpy(s->events, events, sizeof events[0] * event_count);
    s->events_total = events_total;
    mutex_unlock(&lock);
}

/* ----------------------------------------------------- the raw state -- */

static struct hwinfo_cpu cpu_now, cpu_prev;
static bool cpu_valid, cpu_prev_valid;
static char cpu_why[96];
static struct cpu_stats cs_now[CPU_STATS_MAX], cs_prev[CPU_STATS_MAX];
static long cs_count, cs_prev_count;
static struct hwinfo_interrupts irq_now, irq_prev;
static bool irq_valid, irq_prev_valid;
static struct hwinfo_watchdog wd;       /* the kernel watchdog            */
static bool wd_valid;
static struct hwinfo_drivers drivers_now;   /* the kernel's drivers       */
static bool drivers_valid;
static uint64_t irq_ms, irq_prev_ms;
/* The cpu_idle[] of the last sample before irq_now's own (K494): for
 * anyone but root the kernel gives one kept copy for up to a second
 * (HWINFO_IDLE_KEPT_MS, its moment in idle_sampled_us), so two samples
 * in a row may carry the same; the average sleep is taken between two
 * different ones instead of reading "no sleeps" every other time. */
static struct hwinfo_cpu_idle idle_older[HWINFO_CPUS_MAX];
static uint32_t idle_older_count;
static bool idle_older_valid;
static struct hwinfo_nvme nvme[NVME_MAX];
static char nvme_why[NVME_MAX][96];
static uint32_t nvme_count;
static struct disk_io disks_now[DISK_MAX], disks_prev[DISK_MAX];
static long disk_count, disk_prev_count;
static struct net_adapter_info net_now[NET_ADAPTERS_MAX], net_prev[NET_ADAPTERS_MAX];
static long net_count, net_prev_count;
static uint64_t io_ms, io_prev_ms;
static struct net_wifi_status wifi;
static bool wifi_valid;
static struct hwinfo_system system;
static bool system_valid;
static uint64_t system_ms;
static char log_text[HWINFO_LOG_MAX];
static bool log_valid;
static uint64_t log_ms;
static struct system_info sysinfo;
static struct memory_stats memory;
static bool memory_valid;
static bool am_root, identity_known;
static uint64_t sample_count;

/* The services: initk's last answers, copied into every snapshot. */
#define SERVICES_EVERY_MS 1000
static struct init_service_brief services[SERVICES_MAX];
static uint32_t service_count, service_total;
static int services_error;
static bool services_read;
static uint64_t services_ms;
static char service_wanted[INIT_SERVICE_NAME_SIZE];     /* under the lock */
static char service_asked[INIT_SERVICE_NAME_SIZE];      /* what detail is of */
static struct init_service_status service_detail;
static int service_detail_error;

/* Program trends. */
#define TRACK_PROCS 64
#define GROW_POINTS 11              /* one a minute: ten minutes of growth */
struct proc_track {
    int64_t  pid;
    char     name[64];
    uint64_t cpu_ms, seen_ms;
    uint64_t busy_ms;               /* continuously above 90 % of a CPU      */
    int64_t  permille;
    uint64_t mem[GROW_POINTS];
    uint32_t mem_count;
    uint64_t next_mem_ms;
    bool     alive;
};
static struct proc_track procs[TRACK_PROCS];
static struct process_entry plist[PROCESS_LIST_MAX];

static void read_processes(uint64_t now)
{
    long n = process_list(plist, PROCESS_LIST_MAX);
    if (n < 0)
        return;
    if (n > PROCESS_LIST_MAX)
        n = PROCESS_LIST_MAX;
    for (int k = 0; k < TRACK_PROCS; k++)
        procs[k].alive = false;
    for (long i = 0; i < n; i++) {
        const struct process_entry *p = &plist[i];
        if (p->state != PROCESS_ENTRY_RUNNING)
            continue;
        struct proc_track *t = NULL, *free_slot = NULL;
        for (int k = 0; k < TRACK_PROCS; k++) {
            if (procs[k].pid == p->pid)
                t = &procs[k];
            else if (procs[k].pid == 0 && free_slot == NULL)
                free_slot = &procs[k];
        }
        if (t == NULL) {
            if (free_slot == NULL)
                continue;
            t = free_slot;
            memset(t, 0, sizeof *t);
            t->pid = p->pid;
            t->cpu_ms = p->cpu_time_ms;
            t->seen_ms = now;
            t->next_mem_ms = now;
        }
        memcpy(t->name, p->name, sizeof t->name);
        TERMINATE(t->name);
        t->alive = true;
        uint64_t dt = now - t->seen_ms;
        if (dt > 0) {
            uint64_t dcpu = p->cpu_time_ms >= t->cpu_ms ? p->cpu_time_ms - t->cpu_ms : 0;
            t->permille = (int64_t)(dcpu * 1000 / dt);
            t->busy_ms = t->permille >= 900 ? t->busy_ms + dt : 0;
        }
        t->cpu_ms = p->cpu_time_ms;
        t->seen_ms = now;
        if (now >= t->next_mem_ms) {
            if (t->mem_count == GROW_POINTS) {
                memmove(t->mem, t->mem + 1, sizeof t->mem[0] * (GROW_POINTS - 1));
                t->mem_count--;
            }
            t->mem[t->mem_count++] = p->memory_bytes;
            t->next_mem_ms = now + 60000;
        }
    }
    for (int k = 0; k < TRACK_PROCS; k++)
        if (!procs[k].alive)
            procs[k].pid = 0;
}

static void read_raw(uint64_t now)
{
    if (!identity_known) {
        struct account_entry me;
        if (identity(&me) == 0) {
            am_root = me.uid == 0;
            identity_known = true;
        }
    }
    /* The processor. */
    cpu_prev = cpu_now;
    cpu_prev_valid = cpu_valid;
    long rc = hwinfo(HWINFO_CPU, &cpu_now, sizeof cpu_now, 0);
    cpu_valid = answer_ok(rc, &cpu_now, sizeof cpu_now, cpu_why, sizeof cpu_why);
    if (cpu_valid)
        cpu_answer_fix(&cpu_now);
    /* Load. */
    memcpy(cs_prev, cs_now, sizeof cs_now);
    cs_prev_count = cs_count;
    cs_count = cpu_stats(cs_now, CPU_STATS_MAX);
    if (cs_count > CPU_STATS_MAX)
        cs_count = CPU_STATS_MAX;
    /* Interrupts. */
    irq_prev = irq_now;
    irq_prev_valid = irq_valid;
    irq_prev_ms = irq_ms;
    char why[96];
    rc = hwinfo(HWINFO_INTERRUPTS, &irq_now, sizeof irq_now, 0);
    irq_valid = answer_ok_version(rc, &irq_now, sizeof irq_now, 4, why, sizeof why);
    if (irq_valid && irq_now.cpu_count > HWINFO_CPUS_MAX)
        irq_now.cpu_count = HWINFO_CPUS_MAX;
    /* A new kept cpu_idle[] (or a kernel without the moment: every
     * sample is new): the one before becomes the base. */
    if (!(irq_valid && irq_prev_valid && irq_now.h.version >= 4 && irq_prev.h.version >= 4 &&
          irq_now.idle_sampled_us == irq_prev.idle_sampled_us)) {
        memcpy(idle_older, irq_prev.cpu_idle, sizeof idle_older);
        idle_older_count = irq_prev.cpu_count;
        idle_older_valid = irq_prev_valid && irq_prev.h.version >= 3;
    }
    if (irq_valid && irq_now.h.version < 2)
        irq_now.source_count = irq_now.source_total = 0;   /* an older kernel */
    if (irq_valid && irq_now.source_count > HWINFO_IRQ_SOURCES_MAX)
        irq_now.source_count = HWINFO_IRQ_SOURCES_MAX;
    for (uint32_t i = 0; irq_valid && i < irq_now.source_count; i++)
        TERMINATE(irq_now.sources[i].name);
    irq_ms = now;
    /* The kernel watchdog (an older kernel: -EINVAL, not shown). */
    rc = hwinfo(HWINFO_WATCHDOG, &wd, sizeof wd, 0);
    wd_valid = answer_ok(rc, &wd, sizeof wd, why, sizeof why);
    if (wd_valid && wd.event_count > HWINFO_WD_EVENTS_MAX)
        wd.event_count = HWINFO_WD_EVENTS_MAX;
    for (uint32_t i = 0; wd_valid && i < wd.event_count; i++)
        TERMINATE(wd.events[i].text);
    /* The drivers (an older kernel: -EINVAL, the page says so). */
    rc = hwinfo(HWINFO_DRIVERS, &drivers_now, sizeof drivers_now, 0);
    drivers_valid = answer_ok(rc, &drivers_now, sizeof drivers_now, why, sizeof why);
    if (drivers_valid && drivers_now.count > HWINFO_DRIVERS_MAX)
        drivers_now.count = HWINFO_DRIVERS_MAX;
    for (uint32_t i = 0; drivers_valid && i < drivers_now.count; i++) {
        struct hwinfo_driver *d = &drivers_now.drivers[i];
        TERMINATE(d->name);
        TERMINATE(d->what);
        TERMINATE(d->message);
        for (size_t k = 0; k < HWINFO_DRIVER_DEVICES_MAX; k++)
            TERMINATE(d->device[k]);
    }
    /* NVMe health, every disk until -ENODEV. */
    nvme_count = 0;
    for (uint32_t i = 0; i < NVME_MAX; i++) {
        rc = hwinfo(HWINFO_NVME, &nvme[i], sizeof nvme[i], i);
        if (rc == -ENODEV)
            break;
        if (!answer_ok(rc, &nvme[i], sizeof nvme[i], nvme_why[i], sizeof nvme_why[i]))
            memset(&nvme[i], 0, sizeof nvme[i]);
        TERMINATE(nvme[i].name);
        TERMINATE(nvme[i].model);
        TERMINATE(nvme[i].serial);
        TERMINATE(nvme[i].firmware);
        TERMINATE(nvme[i].pci);
        nvme_count++;
    }
    /* Disks and the network. */
    memcpy(disks_prev, disks_now, sizeof disks_now);
    disk_prev_count = disk_count;
    disk_count = disk_io(disks_now, DISK_MAX);
    if (disk_count > DISK_MAX)
        disk_count = DISK_MAX;
    memcpy(net_prev, net_now, sizeof net_now);
    net_prev_count = net_count;
    net_count = net_info(net_now, NET_ADAPTERS_MAX);
    if (net_count > NET_ADAPTERS_MAX)
        net_count = NET_ADAPTERS_MAX;
    io_prev_ms = io_ms;
    io_ms = now;
    wifi_valid = wifi_status(&wifi) == 0;
    if (wifi_valid) {
        TERMINATE(wifi.ssid);
        TERMINATE(wifi.device);
        TERMINATE(wifi.message);
    }
    /* Memory and the log counters. */
    memory_valid = stats_memory(&memory) == 0;
    if (system_info(&sysinfo) != 0)
        memset(&sysinfo, 0, sizeof sysinfo);
    /* Slower: the kernel's facts every 5 s, its log every 10 s. */
    if (!system_valid || now - system_ms >= 5000) {
        rc = hwinfo(HWINFO_SYSTEM, &system, sizeof system, 0);
        /* Version 2 adds Secure Boot and the boot files' check, version
         * 3 the boot options, 4 the boot's steps; an older kernel leaves
         * them zero. */
        system_valid = answer_ok_version(rc, &system, sizeof system, 4, why, sizeof why);
        if (system_valid && system.tsc_count > HWINFO_CPUS_MAX)
            system.tsc_count = HWINFO_CPUS_MAX;
        if (system_valid) {
            TERMINATE(system.secure_boot_note);
            TERMINATE(system.boot_first_problem);
            TERMINATE(system.boot_options);
        }
        system_ms = now;
    }
    if (am_root && (!log_valid || now - log_ms >= 10000)) {
        rc = hwinfo(HWINFO_LOG, log_text, sizeof log_text, 0);
        log_valid = rc > 0;
        if (log_valid)
            log_text[sizeof log_text - 1] = '\0';
        log_ms = now;
    }
    read_processes(now);
}

/* Why a processor register gives no value, in words. */
static void msr_reason(uint64_t bit, unsigned msr, char *out, size_t size)
{
    if (!cpu_valid) {
        snprintf(out, size, "the processor could not be read: %s", cpu_why);
    } else if (cpu_now.msr_tried & bit) {
        snprintf(out, size, "the processor refused MSR 0x%X", msr);
    } else if (strcmp(cpu_now.vendor, "GenuineIntel") != 0) {
        snprintf(out, size, "not supported on this processor yet (Intel only)");
    } else if (cpu_now.hypervisor[0] != '\0' &&
               (bit & (HWINFO_MSR_PLATFORM_INFO | HWINFO_MSR_TURBO_RATIOS |
                       HWINFO_MSR_TEMP_TARGET | HWINFO_MSR_RAPL_UNIT | HWINFO_MSR_PKG_ENERGY |
                       HWINFO_MSR_PP0_ENERGY | HWINFO_MSR_PP1_ENERGY | HWINFO_MSR_DRAM_ENERGY |
                       HWINFO_MSR_PKG_POWER_LIMIT | HWINFO_MSR_PKG_POWER_INFO |
                       HWINFO_MSR_PKG_CSTATES | HWINFO_MSR_PERF_LIMITS))) {
        snprintf(out, size, "virtual machine (%s): not read", cpu_now.hypervisor);
    } else {
        snprintf(out, size, "the processor does not report it (CPUID)");
    }
}

/* -------------------------------------------------------- the sensors -- */

static void build_cpu(struct snapshot *s, uint64_t now)
{
    (void)now;
    int g = group_add(s, "Processor", cpu_valid ? cpu_now.brand : "");
    char reason[96], text[96];
    if (!cpu_valid) {
        struct sensor *sen = sensor_add(s, g, "cpu.all", "Processor sensors", UNIT_NONE);
        snprintf(reason, sizeof reason, "unavailable: %s", cpu_why);
        sensor_na(sen, reason);
        return;
    }
    const struct hwinfo_cpu *c = &cpu_now, *p = &cpu_prev;
    int tjmax = 0, offset = 0;
    bool have_tjmax = cpu_tjmax(c, &tjmax, &offset);
    struct range temp_range;
    memset(&temp_range, 0, sizeof temp_range);
    if (have_tjmax) {
        char limit[32];
        format_temperature(tjmax, false, limit, sizeof limit);
        if (offset > 0)
            snprintf(text, sizeof text, "TjMax %s - TCC offset %d (MSR 0x1A2)", limit, offset);
        else
            snprintf(text, sizeof text, "TjMax %s (MSR 0x1A2)", limit);
        range_set(&temp_range, RANGE_HIGH | RANGE_WARN_HIGH, 0,
                  (int64_t)(tjmax - offset) * 1000, text);
    }

    /* Package temperature. */
    struct sensor *sen = sensor_add(s, g, "cpu.pkg.temp", "Package temperature", UNIT_CELSIUS);
    int64_t v;
    if (!(c->msr_valid & HWINFO_MSR_PKG_THERM)) {
        msr_reason(HWINFO_MSR_PKG_THERM, 0x1B1, reason, sizeof reason);
        sensor_na(sen, reason);
    } else if (!have_tjmax) {
        msr_reason(HWINFO_MSR_TEMP_TARGET, 0x1A2, text, sizeof text);
        snprintf(reason, sizeof reason, "TjMax unknown (%s)", text);
        sensor_na(sen, reason);
    } else if (!therm_celsius_milli(c->package_therm, tjmax, &v)) {
        sensor_na(sen, "the sensor's reading is not valid right now");
    } else {
        sensor_set(sen, v);
    }
    sen->range = temp_range;

    /* Per processor: temperature, clock, (voltage on the first). */
    bool any_temp = false, any_clock = false;
    for (uint32_t i = 0; i < c->core_count; i++)
        if ((c->cores[i].valid & HWINFO_CORE_THERM) && have_tjmax)
            any_temp = true;
    for (uint32_t i = 0; i < c->core_count; i++)
        if (c->cores[i].valid & HWINFO_CORE_APERF_MPERF)
            any_clock = true;
    int64_t hottest = INT64_MIN;
    if (any_temp) {
        for (uint32_t i = 0; i < c->core_count; i++) {
            const struct hwinfo_core *core = &c->cores[i];
            char key[32], name[48];
            if (core->topology != HWINFO_TOPOLOGY_UNKNOWN) {
                /* One row per core: its threads read the same register
                 * (K108). The first thread that answered stands for it. */
                bool listed = false;
                for (uint32_t k = 0; k < c->core_count && !listed; k++) {
                    const struct hwinfo_core *o = &c->cores[k];
                    if (k == i || o->package != core->package || o->core != core->core)
                        continue;
                    bool o_first = (o->valid & HWINFO_CORE_ANSWERED) &&
                                   !(core->valid & HWINFO_CORE_ANSWERED) ? true
                                 : ((o->valid ^ core->valid) & HWINFO_CORE_ANSWERED) ? false
                                 : k < i;
                    listed = o_first;
                }
                if (listed)
                    continue;
                char label[40];
                core_name(c, core, label, sizeof label);
                snprintf(key, sizeof key, "core.%u.%u.temp", core->package, core->core);
                snprintf(name, sizeof name, "%s temperature", label);
            } else {
                snprintf(key, sizeof key, "cpu.%u.temp", core->index);
                snprintf(name, sizeof name, "CPU %u temperature", core->index);
            }
            sen = sensor_add(s, g, key, name, UNIT_CELSIUS);
            sen->range = temp_range;
            if (!(core->valid & HWINFO_CORE_ANSWERED))
                sensor_na(sen, "it did not answer in time (busy with interrupts off?)");
            else if (!therm_celsius_milli(core->therm_status, tjmax, &v))
                sensor_na(sen, "the sensor's reading is not valid right now");
            else {
                sensor_set(sen, v);
                if (v > hottest)
                    hottest = v;
            }
        }
        sen = sensor_add(s, g, "cpu.max.temp", "Hottest processor", UNIT_CELSIUS);
        sen->range = temp_range;
        if (hottest != INT64_MIN)
            sensor_set(sen, hottest);
        else
            sensor_na(sen, "no processor answered");
    } else {
        sen = sensor_add(s, g, "cpu.cores.temp", "Core temperatures", UNIT_CELSIUS);
        if (!(c->msr_tried & HWINFO_MSR_THERM_STATUS) || !(c->msr_valid & HWINFO_MSR_THERM_STATUS))
            msr_reason(HWINFO_MSR_THERM_STATUS, 0x19C, reason, sizeof reason);
        else {
            msr_reason(HWINFO_MSR_TEMP_TARGET, 0x1A2, text, sizeof text);
            snprintf(reason, sizeof reason, "TjMax unknown (%s)", text);
        }
        sensor_na(sen, reason);
    }

    /* Clocks: the active clock of each processor (APERF/MPERF x TSC). */
    unsigned rbase = (c->msr_valid & HWINFO_MSR_PLATFORM_INFO) ? ratio_base(c->platform_info) : 0;
    unsigned rmin = (c->msr_valid & HWINFO_MSR_PLATFORM_INFO) ? ratio_min(c->platform_info) : 0;
    unsigned rturbo = (c->msr_valid & HWINFO_MSR_TURBO_RATIOS)
                    ? ratio_turbo_1core(c->turbo_ratio_limit) : 0;
    bool turbo_off = (c->msr_valid & HWINFO_MSR_MISC_ENABLE) && (c->misc_enable >> 38) & 1;
    if (turbo_off && rbase > 0)
        rturbo = rbase;
    struct range clock_range;
    memset(&clock_range, 0, sizeof clock_range);
    if (rmin > 0 && rturbo >= rmin) {
        snprintf(text, sizeof text, "ratios %u-%u x 100 MHz (MSR 0xCE, 0x1AD%s)", rmin, rturbo,
                 turbo_off ? "; turbo off" : "");
        /* A measuring margin both ways: the counters' rounding gives 799
         * MHz for a processor at its lowest ratio of 800 (130 false
         * "out of range" events in ten minutes on the Legion, K255).
         * Throttling below the lowest ratio shows in its own sensors. */
        range_set(&clock_range, RANGE_LOW | RANGE_HIGH, (int64_t)rmin * 100000 - 25000,
                  (int64_t)rturbo * 100000 + 50000, text);
    }
    if (any_clock && cpu_prev_valid) {
        int64_t sum = 0;
        uint32_t n = 0;
        for (uint32_t i = 0; i < c->core_count; i++) {
            const struct hwinfo_core *core = &c->cores[i], *old = NULL;
            for (uint32_t k = 0; k < p->core_count; k++)
                if (p->cores[k].index == core->index)
                    old = &p->cores[k];
            char key[32], name[48];
            snprintf(key, sizeof key, "cpu.%u.clock", core->index);
            snprintf(name, sizeof name, "CPU %u clock (active)", core->index);
            sen = sensor_add(s, g, key, name, UNIT_MHZ);
            sen->range = clock_range;
            int64_t eff;
            if (!(core->valid & HWINFO_CORE_ANSWERED) || old == NULL ||
                !(old->valid & HWINFO_CORE_APERF_MPERF)) {
                sensor_na(sen, "needs two answers in a row");
            } else if (!clock_active_milli(old->aperf, core->aperf, old->mperf, core->mperf,
                                           c->tsc_hz, &v)) {
                sensor_na(sen, "the processor slept the whole interval");
            } else {
                sensor_set(sen, v);
            }
            if (old != NULL && (core->valid & HWINFO_CORE_ANSWERED) &&
                clock_effective_milli(old->aperf, core->aperf, old->tsc, core->tsc, c->tsc_hz,
                                      &eff)) {
                sum += eff;
                n++;
            }
        }
        sen = sensor_add(s, g, "cpu.clock.effective", "Average effective clock", UNIT_MHZ);
        if (n > 0) {
            sensor_set(sen, sum / n);
            if (rturbo > 0)
                range_set(&sen->range, RANGE_HIGH, 0, (int64_t)rturbo * 100000 + 50000,
                          "up to the turbo ratio; sleep counts as 0 MHz");
        } else {
            sensor_na(sen, "needs two answers in a row");
        }
    } else {
        sen = sensor_add(s, g, "cpu.clocks", "Processor clocks", UNIT_MHZ);
        if (!(c->msr_valid & HWINFO_MSR_APERF_MPERF) && cpu_prev_valid) {
            msr_reason(HWINFO_MSR_APERF_MPERF, 0xE8, reason, sizeof reason);
            sensor_na(sen, reason);
        } else {
            sensor_na(sen, "waiting for the second sample");
        }
    }

    /* Core voltage (the boot processor's IA32_PERF_STATUS). */
    sen = sensor_add(s, g, "cpu.vid", "Core voltage (VID)", UNIT_VOLT);
    range_set(&sen->range, RANGE_LOW | RANGE_HIGH | RANGE_WARN_HIGH, 500, 1520,
              "table: Intel Core VID range 0.50-1.52 V (datasheet)");
    if (c->core_count > 0 && (c->cores[0].valid & HWINFO_CORE_PERF_STATUS)) {
        int64_t mv = perf_status_millivolts(c->cores[0].perf_status);
        if (mv > 0)
            sensor_set(sen, mv);
        else
            sensor_na(sen, "this processor does not report its voltage there (0)");
    } else {
        msr_reason(HWINFO_MSR_PERF_STATUS, 0x198, reason, sizeof reason);
        sensor_na(sen, reason);
    }

    /* Power (RAPL) and the limits. */
    int64_t pl1 = 0, pl2 = 0, tdp = 0;
    bool pl1_on = false, pl2_on = false;
    bool have_unit = (c->msr_valid & HWINFO_MSR_RAPL_UNIT) != 0;
    if (have_unit && (c->msr_valid & HWINFO_MSR_PKG_POWER_LIMIT))
        rapl_limits(c->rapl_unit, c->pkg_power_limit, &pl1, &pl1_on, &pl2, &pl2_on);
    if (have_unit && (c->msr_valid & HWINFO_MSR_PKG_POWER_INFO))
        tdp = rapl_tdp(c->rapl_unit, c->pkg_power_info);
    s->pl1_mw = pl1_on ? pl1 : 0;
    s->pl2_mw = pl2_on ? pl2 : 0;
    s->tdp_mw = tdp;
    static const struct { const char *key, *name; uint64_t bit; unsigned msr; size_t off; } rapl[] = {
        { "cpu.power.pkg", "Package power", HWINFO_MSR_PKG_ENERGY, 0x611,
          __builtin_offsetof(struct hwinfo_cpu, pkg_energy) },
        { "cpu.power.cores", "Cores power", HWINFO_MSR_PP0_ENERGY, 0x639,
          __builtin_offsetof(struct hwinfo_cpu, pp0_energy) },
        { "cpu.power.gfx", "Graphics power", HWINFO_MSR_PP1_ENERGY, 0x641,
          __builtin_offsetof(struct hwinfo_cpu, pp1_energy) },
        { "cpu.power.dram", "Memory power (DRAM)", HWINFO_MSR_DRAM_ENERGY, 0x619,
          __builtin_offsetof(struct hwinfo_cpu, dram_energy) },
    };
    for (size_t k = 0; k < sizeof rapl / sizeof rapl[0]; k++) {
        bool valid = have_unit && (c->msr_valid & rapl[k].bit);
        if (!valid && k >= 2 && (c->msr_tried & rapl[k].bit))
            continue;                   /* graphics/DRAM: often absent; no row */
        sen = sensor_add(s, g, rapl[k].key, rapl[k].name, UNIT_WATT);
        if (k == 0 && pl2_on && pl2 > 0) {
            snprintf(text, sizeof text, "PL2 %ld W (MSR 0x610)", (long)(pl2 / 1000));
            range_set(&sen->range, RANGE_HIGH | RANGE_WARN_HIGH, 0, pl2, text);
        }
        uint64_t e1 = *(const uint64_t *)((const uint8_t *)c + rapl[k].off);
        uint64_t e0 = *(const uint64_t *)((const uint8_t *)p + rapl[k].off);
        if (!valid) {
            msr_reason(have_unit ? rapl[k].bit : HWINFO_MSR_RAPL_UNIT,
                       have_unit ? rapl[k].msr : 0x606, reason, sizeof reason);
            sensor_na(sen, reason);
        } else if (!cpu_prev_valid || !(p->msr_valid & rapl[k].bit)) {
            sensor_na(sen, "waiting for the second sample");
        } else if (!rapl_milliwatts(c->rapl_unit, e0, e1, p->package_tsc, c->package_tsc,
                                    c->tsc_hz, &v)) {
            sensor_na(sen, "no time passed between the samples");
        } else {
            sensor_set(sen, v);
        }
    }
    if (pl1 > 0 || pl2 > 0) {
        sen = sensor_add(s, g, "cpu.pl1", "Power limit 1 (long term)", UNIT_WATT);
        if (pl1_on) sensor_set(sen, pl1); else sensor_na(sen, "not enabled");
        sen = sensor_add(s, g, "cpu.pl2", "Power limit 2 (short term)", UNIT_WATT);
        if (pl2_on) sensor_set(sen, pl2); else sensor_na(sen, "not enabled");
    }

    /* Throttling (the package's thermal status). */
    static const struct { const char *key, *name; unsigned bit; } flags[] = {
        { "cpu.thr.thermal", "Thermal throttling", 0 },
        { "cpu.thr.prochot", "PROCHOT (external throttle)", 2 },
        { "cpu.thr.critical", "Critical temperature", 4 },
        { "cpu.thr.power", "Power limit throttling", 10 },
    };
    for (size_t k = 0; k < sizeof flags / sizeof flags[0]; k++) {
        sen = sensor_add(s, g, flags[k].key, flags[k].name, UNIT_FLAG);
        range_set(&sen->range, RANGE_HIGH, 0, 0, "expected: no (sticky bits show 'earlier')");
        if (c->msr_valid & HWINFO_MSR_PKG_THERM) {
            sensor_set(sen, (int64_t)flag_state(c->package_therm, flags[k].bit) * 1000);
        } else {
            msr_reason(HWINFO_MSR_PKG_THERM, 0x1B1, reason, sizeof reason);
            sensor_na(sen, reason);
        }
    }

    /* Package C-states: residency as a share of the time between samples. */
    if ((c->msr_valid & HWINFO_MSR_PKG_CSTATES) && cpu_prev_valid &&
        (p->msr_valid & HWINFO_MSR_PKG_CSTATES) && c->package_tsc > p->package_tsc) {
        static const struct { const char *key, *name; size_t off; } cs[] = {
            { "cpu.pc2", "Package C2 residency", __builtin_offsetof(struct hwinfo_cpu, pkg_c2) },
            { "cpu.pc3", "Package C3 residency", __builtin_offsetof(struct hwinfo_cpu, pkg_c3) },
            { "cpu.pc6", "Package C6 residency", __builtin_offsetof(struct hwinfo_cpu, pkg_c6) },
            { "cpu.pc7", "Package C7 residency", __builtin_offsetof(struct hwinfo_cpu, pkg_c7) },
            { "cpu.pc8", "Package C8 residency", __builtin_offsetof(struct hwinfo_cpu, pkg_c8) },
            { "cpu.pc9", "Package C9 residency", __builtin_offsetof(struct hwinfo_cpu, pkg_c9) },
            { "cpu.pc10", "Package C10 residency", __builtin_offsetof(struct hwinfo_cpu, pkg_c10) },
        };
        uint64_t dt = c->package_tsc - p->package_tsc;
        for (size_t k = 0; k < sizeof cs / sizeof cs[0]; k++) {
            uint64_t a = *(const uint64_t *)((const uint8_t *)p + cs[k].off);
            uint64_t b = *(const uint64_t *)((const uint8_t *)c + cs[k].off);
            if (b == 0 && a == 0)
                continue;               /* that state's counter is not there */
            sen = sensor_add(s, g, cs[k].key, cs[k].name, UNIT_PERCENT);
            range_set(&sen->range, RANGE_LOW | RANGE_HIGH, 0, 100000, "by definition");
            uint64_t d = b >= a ? b - a : 0;
            if (d > dt)
                d = dt;
            sensor_set(sen, (int64_t)(d * 100000 / dt));
        }
    }

    /* For the Summary. */
    s->ratio_base = rbase;
    s->ratio_min = rmin;
    s->ratio_turbo = rturbo;
    s->tjmax = have_tjmax ? tjmax : 0;
}

static void build_load(struct snapshot *s)
{
    int g = group_add(s, "Processor load", "share of the time each processor was busy");
    char key[32], name[48];
    if (cs_count <= 0) {
        struct sensor *sen = sensor_add(s, g, "load.all", "Processor load", UNIT_PERCENT);
        sensor_na(sen, cs_count < 0 ? error_name((int)-cs_count) : "no processors listed");
        return;
    }
    uint64_t t0 = 0, i0 = 0, t1 = 0, i1 = 0;
    struct sensor *total = sensor_add(s, g, "load.total", "All processors", UNIT_PERCENT);
    range_set(&total->range, RANGE_LOW | RANGE_HIGH, 0, 100000, "by definition");
    for (long i = 0; i < cs_count; i++) {
        snprintf(key, sizeof key, "load.%u", cs_now[i].index);
        snprintf(name, sizeof name, "CPU %u", cs_now[i].index);
        struct sensor *sen = sensor_add(s, g, key, name, UNIT_PERCENT);
        range_set(&sen->range, RANGE_LOW | RANGE_HIGH, 0, 100000, "by definition");
        const struct cpu_stats *old = NULL;
        for (long k = 0; k < cs_prev_count; k++)
            if (cs_prev[k].index == cs_now[i].index)
                old = &cs_prev[k];
        if (old == NULL || cs_now[i].total_ticks <= old->total_ticks) {
            sensor_na(sen, "waiting for the second sample");
            continue;
        }
        sensor_set(sen, load_percent_milli(old->total_ticks, old->idle_ticks,
                                           cs_now[i].total_ticks, cs_now[i].idle_ticks));
        t0 += old->total_ticks; i0 += old->idle_ticks;
        t1 += cs_now[i].total_ticks; i1 += cs_now[i].idle_ticks;
    }
    if (t1 > t0)
        sensor_set(total, load_percent_milli(t0, i0, t1, i1));
    else
        sensor_na(total, "waiting for the second sample");
}

static void build_memory(struct snapshot *s)
{
    char detail[80], size_text[32];
    format_bytes(memory_valid ? memory.managed : 0, size_text, sizeof size_text);
    snprintf(detail, sizeof detail, "%s usable by Kovalen", size_text);
    int g = group_add(s, "Memory", memory_valid ? detail : "");
    struct sensor *used = sensor_add(s, g, "mem.used", "RAM in use", UNIT_PERCENT);
    range_set(&used->range, RANGE_HIGH | RANGE_WARN_HIGH, 0, 100000,
              "by definition; amber within the margin of full");
    struct sensor *avail = sensor_add(s, g, "mem.available", "RAM available", UNIT_BYTES);
    struct sensor *failed = sensor_add(s, g, "mem.failed", "Refused allocations", UNIT_COUNT);
    /* A count since boot, not a level: no colour here (it would stay red
     * until the next boot); Diagnostics reports it as needing attention. */
    range_set(&failed->range, 0, 0, 0, "none: a count since boot (see Diagnostics)");
    if (!memory_valid || memory.managed == 0) {
        sensor_na(used, "SYS_STATS failed");
        sensor_na(avail, "SYS_STATS failed");
        sensor_na(failed, "SYS_STATS failed");
        return;
    }
    uint64_t in_use = memory.managed - (memory.available <= memory.managed ? memory.available : 0);
    sensor_set(used, (int64_t)(in_use * 100000 / memory.managed));
    sensor_set(avail, (int64_t)memory.available * 1000);
    sensor_set(failed, (int64_t)memory.failed_allocations * 1000);
    s->ram_total = memory.managed;
    s->ram_available = memory.available;
}

static void build_nvme(struct snapshot *s)
{
    for (uint32_t d = 0; d < nvme_count; d++) {
        const struct hwinfo_nvme *n = &nvme[d];
        char gname[48], key[32], name[48], text[96];
        snprintf(gname, sizeof gname, "NVMe %s", n->name[0] ? n->name : "disk");
        int g = group_add(s, gname, n->model);
        struct sensor *sen;
#define NKEY(suffix) (snprintf(key, sizeof key, "nvme%u." suffix, d), key)
        if (!(n->flags & HWINFO_NVME_HEALTH)) {
            sen = sensor_add(s, g, NKEY("health"), "Health (SMART)", UNIT_NONE);
            if (nvme_why[d][0] != '\0')
                snprintf(text, sizeof text, "unavailable: %s", nvme_why[d]);
            else if (n->flags & HWINFO_NVME_DEAD)
                snprintf(text, sizeof text, "the disk stopped answering");
            else
                snprintf(text, sizeof text, "the disk did not give its health page (status %d)",
                         (int)n->health_status);
            sensor_na(sen, text);
            continue;
        }
        sen = sensor_add(s, g, NKEY("temp"), "Composite temperature", UNIT_CELSIUS);
        if (n->warning_temp_k > 273) {
            snprintf(text, sizeof text, "WCTEMP %d \xC2\xB0" "C%s (NVMe Identify)",
                     n->warning_temp_k - 273, n->critical_temp_k > 273 ? ", CCTEMP shown in details" : "");
            if (n->critical_temp_k > 273)
                snprintf(text, sizeof text, "WCTEMP %d, CCTEMP %d \xC2\xB0" "C (NVMe Identify)",
                         n->warning_temp_k - 273, n->critical_temp_k - 273);
            range_set(&sen->range, RANGE_HIGH | RANGE_WARN_HIGH, 0,
                      (int64_t)(n->warning_temp_k - 273) * 1000, text);
        } else {
            range_set(&sen->range, RANGE_HIGH | RANGE_WARN_HIGH, 0, 70000,
                      "table: 70 \xC2\xB0" "C, typical SSD warning (the disk gives none)");
        }
        if (n->composite_temp_k > 0)
            sensor_set(sen, ((int64_t)n->composite_temp_k - 273) * 1000);
        else
            sensor_na(sen, "not reported");
        /* The drive's own sensors share the composite's limits: kept here,
         * not found again by position (audit 17, S6). */
        const struct range composite_range = sen->range;
        for (int k = 0; k < 8; k++) {
            if (n->temp_sensor_k[k] == 0)
                continue;
            snprintf(key, sizeof key, "nvme%u.t%d", d, k + 1);
            snprintf(name, sizeof name, "Temperature sensor %d", k + 1);
            sen = sensor_add(s, g, key, name, UNIT_CELSIUS);
            sen->range = composite_range;
            sensor_set(sen, ((int64_t)n->temp_sensor_k[k] - 273) * 1000);
        }
        sen = sensor_add(s, g, NKEY("spare"), "Available spare", UNIT_PERCENT);
        /* A drive that sets no threshold (QEMU's: 0 %) gets no amber band:
         * 0 % spare is then only "at least 0". */
        if (n->spare_threshold > 0)
            snprintf(text, sizeof text, "at least the spare threshold %u %% (SMART)",
                     n->spare_threshold);
        else
            snprintf(text, sizeof text, "the drive sets no spare threshold (SMART: 0 %%)");
        range_set(&sen->range, RANGE_LOW | RANGE_HIGH |
                  (n->spare_threshold > 0 ? RANGE_WARN_LOW : 0),
                  (int64_t)n->spare_threshold * 1000, 100000, text);
        sensor_set(sen, (int64_t)n->available_spare * 1000);
        sen = sensor_add(s, g, NKEY("used"), "Rated life used", UNIT_PERCENT);
        range_set(&sen->range, RANGE_HIGH | RANGE_WARN_HIGH, 0, 100000,
                  "SMART percentage used: 100 % = rated endurance");
        sensor_set(sen, (int64_t)n->percentage_used * 1000);
        sen = sensor_add(s, g, NKEY("warn"), "Critical warnings", UNIT_COUNT);
        range_set(&sen->range, RANGE_HIGH, 0, 0, "SMART critical warning: expected none");
        sensor_set(sen, (int64_t)bit_count(n->critical_warning) * 1000);
        sen = sensor_add(s, g, NKEY("media"), "Media errors", UNIT_COUNT);
        range_set(&sen->range, RANGE_HIGH, 0, 0, "SMART: expected none");
        sensor_set(sen, n->media_errors > INT64_MAX / 1000 ? INT64_MAX : (int64_t)n->media_errors * 1000);
        sen = sensor_add(s, g, NKEY("errlog"), "Error log entries", UNIT_COUNT);
        sensor_set(sen, n->error_log_entries > INT64_MAX / 1000 ? INT64_MAX
                                                                : (int64_t)n->error_log_entries * 1000);
        sen = sensor_add(s, g, NKEY("wtime"), "Time above warning temp.", UNIT_MINUTES);
        range_set(&sen->range, RANGE_HIGH, 0, 0, "SMART: expected none");
        sensor_set(sen, (int64_t)n->warning_temp_minutes * 1000);
        sen = sensor_add(s, g, NKEY("ctime"), "Time above critical temp.", UNIT_MINUTES);
        range_set(&sen->range, RANGE_HIGH, 0, 0, "SMART: expected none");
        sensor_set(sen, (int64_t)n->critical_temp_minutes * 1000);
        sen = sensor_add(s, g, NKEY("unsafe"), "Unsafe shutdowns", UNIT_COUNT);
        sensor_set(sen, (int64_t)(n->unsafe_shutdowns > 1000000000ull ? 1000000000ull
                                                                      : n->unsafe_shutdowns) * 1000);
        sen = sensor_add(s, g, NKEY("hours"), "Power-on time", UNIT_HOURS);
        sensor_set(sen, (int64_t)(n->power_on_hours > 1000000000ull ? 1000000000ull
                                                                    : n->power_on_hours) * 1000);
        sen = sensor_add(s, g, NKEY("read"), "Data read", UNIT_BYTES);
        uint64_t bytes = n->data_units_read > UINT64_MAX / 512000 / 1000 ? UINT64_MAX / 1000
                                                                         : n->data_units_read * 512000;
        sensor_set(sen, (int64_t)(bytes > INT64_MAX / 1000 ? INT64_MAX / 1000 : bytes) * 1000);
        sen = sensor_add(s, g, NKEY("written"), "Data written", UNIT_BYTES);
        bytes = n->data_units_written > UINT64_MAX / 512000 / 1000 ? UINT64_MAX / 1000
                                                                   : n->data_units_written * 512000;
        sensor_set(sen, (int64_t)(bytes > INT64_MAX / 1000 ? INT64_MAX / 1000 : bytes) * 1000);
#undef NKEY
    }
}

static int64_t rate_per_second(uint64_t a, uint64_t b, uint64_t ms)
{
    if (ms == 0 || b < a)
        return 0;
    uint64_t d = b - a;
    if (d > UINT64_MAX / 1000000)
        return INT64_MAX;
    return (int64_t)(d * 1000000 / ms);     /* milli-units per second */
}

static void build_io(struct snapshot *s)
{
    uint64_t ms = io_ms - io_prev_ms;
    char key[32], name[48];
    if (disk_count > 0) {
        int g = group_add(s, "Disks", "traffic and errors per disk");
        for (long i = 0; i < disk_count; i++) {
            const struct disk_io *d = &disks_now[i], *old = NULL;
            for (long k = 0; k < disk_prev_count; k++)
                if (strcmp(disks_prev[k].name, d->name) == 0)
                    old = &disks_prev[k];
            char dname[DISK_NAME_MAX + 1];
            memcpy(dname, d->name, DISK_NAME_MAX);
            dname[DISK_NAME_MAX] = '\0';
            snprintf(key, sizeof key, "disk.%s.read", dname);
            snprintf(name, sizeof name, "%s read", dname);
            struct sensor *r = sensor_add(s, g, key, name, UNIT_BYTES_PER_SECOND);
            snprintf(key, sizeof key, "disk.%s.write", dname);
            snprintf(name, sizeof name, "%s write", dname);
            struct sensor *w = sensor_add(s, g, key, name, UNIT_BYTES_PER_SECOND);
            snprintf(key, sizeof key, "disk.%s.err", dname);
            snprintf(name, sizeof name, "%s I/O errors", dname);
            struct sensor *e = sensor_add(s, g, key, name, UNIT_COUNT);
            range_set(&e->range, RANGE_HIGH, 0, 0, "expected: none");
            sensor_set(e, (int64_t)d->io_errors * 1000);
            if (old == NULL || ms == 0) {
                sensor_na(r, "waiting for the second sample");
                sensor_na(w, "waiting for the second sample");
            } else {
                sensor_set(r, rate_per_second(old->sectors_read * 512, d->sectors_read * 512, ms));
                sensor_set(w, rate_per_second(old->sectors_written * 512,
                                              d->sectors_written * 512, ms));
            }
        }
    }
    if (net_count > 0 || wifi_valid) {
        int g = group_add(s, "Network", "traffic and errors per adapter");
        for (long i = 0; i < net_count; i++) {
            const struct net_adapter_info *a = &net_now[i], *old = NULL;
            for (long k = 0; k < net_prev_count; k++)
                if (net_prev[k].index == a->index)
                    old = &net_prev[k];
            char ifname[9];
            memcpy(ifname, a->ifname, 8);
            ifname[8] = '\0';
            snprintf(key, sizeof key, "net.%s.rx", ifname);
            snprintf(name, sizeof name, "%s received", ifname);
            struct sensor *rx = sensor_add(s, g, key, name, UNIT_BYTES_PER_SECOND);
            snprintf(key, sizeof key, "net.%s.tx", ifname);
            snprintf(name, sizeof name, "%s sent", ifname);
            struct sensor *tx = sensor_add(s, g, key, name, UNIT_BYTES_PER_SECOND);
            snprintf(key, sizeof key, "net.%s.err", ifname);
            snprintf(name, sizeof name, "%s receive errors", ifname);
            struct sensor *e = sensor_add(s, g, key, name, UNIT_COUNT);
            range_set(&e->range, RANGE_HIGH, 0, 0, "expected: none (bad frames)");
            sensor_set(e, (int64_t)a->rx_errors * 1000);
            if (old == NULL || ms == 0) {
                sensor_na(rx, "waiting for the second sample");
                sensor_na(tx, "waiting for the second sample");
            } else {
                sensor_set(rx, rate_per_second(old->rx_bytes, a->rx_bytes, ms));
                sensor_set(tx, rate_per_second(old->tx_bytes, a->tx_bytes, ms));
            }
        }
        if (wifi_valid && wifi.state != NET_WIFI_NO_DEVICE) {
            struct sensor *sig = sensor_add(s, g, "wifi.signal", "Wi-Fi signal", UNIT_DBM);
            range_set(&sig->range, RANGE_LOW | RANGE_WARN_LOW, -85000, 0,
                      "table: below -85 dBm a link is barely usable");
            if (wifi.state == NET_WIFI_CONNECTED)
                sensor_set(sig, (int64_t)wifi.signal_dbm * 1000);
            else
                sensor_na(sig, wifi.message[0] ? wifi.message : "not connected");
        }
    }
}

/* The same source in the previous answer (by vector and name), or NULL. */
static const struct hwinfo_irq_source *previous_source(const struct hwinfo_irq_source *now)
{
    if (!irq_prev_valid)
        return NULL;
    for (uint32_t i = 0; i < irq_prev.source_count && i < HWINFO_IRQ_SOURCES_MAX; i++)
        if (irq_prev.sources[i].vector == now->vector &&
            strcmp(irq_prev.sources[i].name, now->name) == 0)
            return &irq_prev.sources[i];
    return NULL;
}

/* Message-signalled sources (MSI, MSI-X, the IOMMU's): a sensor each and
 * the snapshot's list of every source. A storm here is judged by the
 * kernel watchdog's threshold - an NVMe SSD at full speed rightly takes
 * tens of thousands a second. */
static void build_irq_sources(struct snapshot *s, int g, uint64_t ms, char *storm_name,
                              uint64_t *storm_line, uint64_t *storm_rate)
{
    s->irq_source_count = irq_now.source_count;
    s->irq_source_total = irq_now.source_total;
    int64_t storm_limit = (int64_t)(wd_valid && wd.storm_per_s ? wd.storm_per_s : 100000) * 1000;
    for (uint32_t i = 0; i < irq_now.source_count; i++) {
        const struct hwinfo_irq_source *src = &irq_now.sources[i];
        struct irq_source *out = &s->irq_sources[i];
        memset(out, 0, sizeof *out);
        strlcpy(out->name, src->name, sizeof out->name);
        out->kind = src->kind;
        out->vector = src->vector;
        out->cpu = src->cpu;
        out->count = src->count;
        const struct hwinfo_irq_source *old = previous_source(src);
        out->rate = old != NULL && ms > 0 ? rate_per_second(old->count, src->count, ms) : -1;
        if (src->kind == HWINFO_IRQ_LEGACY)
            continue;                   /* already a sensor: "IRQ n" above */
        char key[32], name[48];
        snprintf(key, sizeof key, "irq.v%u", src->vector);
        snprintf(name, sizeof name, "%s", src->name);
        struct sensor *sen = sensor_add(s, g, key, name, UNIT_PER_SECOND);
        range_set(&sen->range, RANGE_HIGH | RANGE_WARN_HIGH, 0, storm_limit,
                  "the kernel watchdog's interrupt storm threshold");
        if (out->rate < 0) {
            sensor_na(sen, "waiting for the second sample");
            continue;
        }
        sensor_set(sen, out->rate);
        if (out->rate > storm_limit && (uint64_t)out->rate / 1000 > *storm_rate) {
            strlcpy(storm_name, src->name, 32);
            *storm_rate = (uint64_t)out->rate / 1000;
            *storm_line = 0xFF;             /* the bigger storm is told */
        }
    }
}

static void build_interrupts(struct snapshot *s, uint64_t *storm_line, uint64_t *storm_rate,
                             char *storm_name)
{
    *storm_line = 0xFF;
    *storm_rate = 0;
    storm_name[0] = '\0';
    s->irq_source_count = s->irq_source_total = 0;
    /* Anyone but root gets every count rounded down to 16 (abi/hwinfo.h,
     * K473): the rates below are then right to within 16 a second, and
     * the group says so rather than show a quiet line as 0 unexplained. */
    s->irq_coarse = irq_valid && (irq_now.h.flags & HWINFO_FLAG_COARSE) != 0;
    int g = group_add(s, "Interrupts",
                      s->irq_coarse ? "legacy lines, MSI, MSI-X, IPIs; in steps of 16 "
                                      "(exact for root)"       /* fits group.detail */
                                    : "legacy lines, device messages (MSI, MSI-X), IPIs");
    char key[32], name[48];
    if (!irq_valid) {
        struct sensor *sen = sensor_add(s, g, "irq.all", "Interrupt counters", UNIT_PER_SECOND);
        sensor_na(sen, "SYS_HWINFO interrupts failed");
        return;
    }
    uint64_t ms = irq_ms - irq_prev_ms;
    for (int line = 0; line < 16; line++) {
        if (!(irq_now.handled_mask & (1u << line)) && irq_now.irq[line] == 0)
            continue;
        snprintf(key, sizeof key, "irq.%d", line);
        snprintf(name, sizeof name, "IRQ %d", line);
        struct sensor *sen = sensor_add(s, g, key, name, UNIT_PER_SECOND);
        range_set(&sen->range, RANGE_HIGH | RANGE_WARN_HIGH, 0, 10000000,
                  "table: above 10,000/s suggests an interrupt storm");
        if (!irq_prev_valid || ms == 0) {
            sensor_na(sen, "waiting for the second sample");
            continue;
        }
        int64_t r = rate_per_second(irq_prev.irq[line], irq_now.irq[line], ms);
        sensor_set(sen, r);
        if (r > 10000000 && (uint64_t)r / 1000 > *storm_rate) {
            *storm_line = (uint64_t)line;
            *storm_rate = (uint64_t)r / 1000;
        }
    }
    uint64_t ipi0 = 0, ipi1 = 0, sd0 = 0, sd1 = 0;
    for (uint32_t i = 0; i < irq_now.cpu_count; i++) {
        ipi1 += irq_now.cpus[i].ipis;
        sd1 += irq_now.cpus[i].shootdowns;
    }
    for (uint32_t i = 0; i < irq_prev.cpu_count && i < HWINFO_CPUS_MAX; i++) {
        ipi0 += irq_prev.cpus[i].ipis;
        sd0 += irq_prev.cpus[i].shootdowns;
    }
    struct sensor *ipi = sensor_add(s, g, "irq.ipi", "Inter-processor interrupts",
                                    UNIT_PER_SECOND);
    struct sensor *sd = sensor_add(s, g, "irq.shootdown", "TLB shootdowns", UNIT_PER_SECOND);
    if (irq_prev_valid && ms > 0) {
        sensor_set(ipi, rate_per_second(ipi0, ipi1, ms));
        sensor_set(sd, rate_per_second(sd0, sd1, ms));
    } else {
        sensor_na(ipi, "waiting for the second sample");
        sensor_na(sd, "waiting for the second sample");
    }
    struct sensor *sp = sensor_add(s, g, "irq.spurious", "Spurious interrupts", UNIT_COUNT);
    sensor_set(sp, (int64_t)irq_now.spurious * 1000);
    build_irq_sources(s, g, irq_prev_valid ? ms : 0, storm_name, storm_line, storm_rate);
}

/* The kernel watchdog's answer into the snapshot (newest events last). */
static void build_watchdog(struct snapshot *s)
{
    s->wd_valid = wd_valid;
    s->wd_count = 0;
    if (!wd_valid)
        return;
    s->wd_active = wd.active;
    s->wd_total = wd.total;
    s->wd_rounds = wd.rounds;
    memcpy(s->wd_counts, wd.counts, sizeof s->wd_counts);
    s->wd_mca_banks = wd.mca_banks;
    s->wd_mca_corrected = 0;
    for (uint32_t b = 0; b < HWINFO_WD_BANKS_MAX; b++)
        s->wd_mca_corrected += wd.mca_corrected[b];
    s->wd_lockup_s = wd.lockup_s;
    s->wd_hung_s = wd.hung_s;
    s->wd_storm_per_s = wd.storm_per_s;
    uint32_t first = wd.event_count > WD_EVENTS_MAX ? wd.event_count - WD_EVENTS_MAX : 0;
    for (uint32_t i = first; i < wd.event_count; i++) {
        struct wd_event *e = &s->wd_events[s->wd_count++];
        e->uptime_ms = wd.events[i].uptime_ms;
        e->value = wd.events[i].value;
        e->kind = wd.events[i].kind;
        e->cpu = wd.events[i].cpu;
        strlcpy(e->text, wd.events[i].text, sizeof e->text);
    }
}

/* Tickless idle (HWINFO_INTERRUPTS version 3): each processor's timer
 * interrupts per second - 1000 and more while it is busy or ticks, a
 * handful while it idles with its tick stopped - and the average idle
 * sleep over all of them since the last different cpu_idle[] (for anyone
 * but root a kept copy, up to a second old: version 4, K494). */
static void build_tickless(struct snapshot *s, int g)
{
    bool have = irq_valid && irq_now.h.version >= 3;
    bool two = have && irq_prev_valid && irq_prev.h.version >= 3 && irq_ms > irq_prev_ms;
    uint64_t ms = irq_ms - irq_prev_ms;
    uint64_t sleeps0 = 0, sleeps1 = 0, us0 = 0, us1 = 0;
    for (uint32_t i = 0; have && i < irq_now.cpu_count && i < HWINFO_CPUS_MAX; i++) {
        const struct hwinfo_cpu_idle *n = &irq_now.cpu_idle[i];
        char key[32], name[48];
        snprintf(key, sizeof key, "cpu.timer.%u", n->index);
        snprintf(name, sizeof name, "Timer interrupts, CPU %u%s", n->index,
                 (n->flags & HWINFO_CPU_IDLE_TICKLESS) ? "" : " (always ticks)");
        struct sensor *sen = sensor_add(s, g, key, name, UNIT_PER_SECOND);
        /* The timer's rate from the live counts (irq_prev's cpus[] line
         * up with its cpu_idle[]); the sleeps from the last different
         * cpu_idle[] (idle_older above). */
        int prev = -1;
        for (uint32_t k = 0; two && k < irq_prev.cpu_count && k < HWINFO_CPUS_MAX; k++)
            if (irq_prev.cpu_idle[k].index == n->index)
                prev = (int)k;
        if (prev < 0) {
            sensor_na(sen, "needs two samples");
            continue;
        }
        sensor_set(sen, rate_per_second(irq_prev.cpus[prev].timer_ticks,
                                        irq_now.cpus[i].timer_ticks, ms));
        const struct hwinfo_cpu_idle *o = NULL;
        for (uint32_t k = 0; idle_older_valid && k < idle_older_count && k < HWINFO_CPUS_MAX; k++)
            if (idle_older[k].index == n->index)
                o = &idle_older[k];
        if (o != NULL && n->sleeps >= o->sleeps && n->sleep_us >= o->sleep_us) {
            sleeps0 += o->sleeps;
            sleeps1 += n->sleeps;
            us0 += o->sleep_us;
            us1 += n->sleep_us;
        }
    }
    struct sensor *avg = sensor_add(s, g, "cpu.idle.sleep", "Average idle sleep",
                                    UNIT_MILLISECONDS);
    if (!have)
        sensor_na(avg, "an older kernel");
    else if (!two || sleeps1 <= sleeps0)
        sensor_na(avg, "needs two samples with sleeps");
    else
        sensor_set(avg, (int64_t)((us1 - us0) / (sleeps1 - sleeps0)));  /* us = milli-ms */
}

/* HWINFO_POWER, asked once per sample (audit 17, S3) and checked as
 * every answer is: build_cpu_power and build_power both read this copy. */
static struct hwinfo_power sample_power;
static bool sample_power_ok;

static void read_power(void)
{
    char why[96];
    long rc = hwinfo(HWINFO_POWER, &sample_power, sizeof sample_power, 0);
    sample_power_ok = power_answer_ok(rc, &sample_power, why, sizeof why);
}

/* The processor's power management (HWINFO_POWER version 2): the
 * profile and Speed Shift in the group's line, each idle state's share
 * of the processors' time between the last two different readings of the
 * idle counts. For anyone but root they are a kept copy, up to a second
 * old, with its own moment (version 3, K508): two samples in a row may
 * carry the same one, so the share is taken from the copy before it
 * (`base`) over the copies' own interval, not this program's clock. */
static void build_cpu_power(struct snapshot *s, uint64_t now)
{
    const struct hwinfo_power *pw = &sample_power;
    static struct hwinfo_cpu_power prev, base;
    static uint64_t prev_us, base_us;
    static bool prev_valid, base_valid;
    s->cpu_power_valid = sample_power_ok && pw->h.size >= HWINFO_POWER_V2_SIZE &&
                         pw->h.version >= 2;
    if (!s->cpu_power_valid) {
        prev_valid = base_valid = false;
        return;
    }
    const struct hwinfo_cpu_power *c = &pw->cpu;
    uint64_t moment = power_idle_moment_us(pw->h.version, pw->cpu_idle_sampled_us, now);
    if (!(prev_valid && moment == prev_us)) {
        /* A new reading: the one before becomes the base. */
        base = prev;
        base_us = prev_us;
        base_valid = prev_valid;
    }
    s->cpu_power = *c;
    char detail[128];
    snprintf(detail, sizeof detail, "%s%s; Speed Shift %s; idle: %s, %s",
             cpu_profile_name(c->profile), c->profile != c->profile_chosen ? " (on battery)" : "",
             (c->flags & HWINFO_CPUPM_HWP_ON) ? "on" : (c->flags & HWINFO_CPUPM_HWP) ? "off"
                                                                                  : "none",
             c->idle_source == HWINFO_IDLE_CST ? "firmware _CST"
             : c->idle_source == HWINFO_IDLE_CPUID ? "CPUID" : "hlt",
             (c->flags & HWINFO_CPUPM_TICKLESS) ? "tickless"
             : (c->flags & HWINFO_CPUPM_NOHZ_OFF) ? "1 ms tick (nohz=off)" : "1 ms tick");
    int g = group_add(s, "Processor power", detail);
    /* A new table (the kernel read _CST) restarts the counts. */
    bool same = base_valid && base.cstate_count == c->cstate_count && moment > base_us;
    for (uint32_t i = 0; same && i < c->cstate_count && i < HWINFO_CSTATES_MAX; i++)
        same = base.cstates[i].mwait_hint == c->cstates[i].mwait_hint &&
               base.cstates[i].residency_us <= c->cstates[i].residency_us;
    for (uint32_t i = 0; i < c->cstate_count && i < HWINFO_CSTATES_MAX; i++) {
        char key[32], name[48], cs[8];
        memcpy(cs, c->cstates[i].name, sizeof cs);
        cs[sizeof cs - 1] = '\0';
        snprintf(key, sizeof key, "cpu.idle.%u", i);
        snprintf(name, sizeof name, "Time in %s (%u us to wake)", cs, c->cstates[i].latency_us);
        struct sensor *sen = sensor_add(s, g, key, name, UNIT_PERCENT);
        int64_t v;
        if (same && cstate_share_milli(base.cstates[i].residency_us, c->cstates[i].residency_us,
                                       moment - base_us, c->cpus_online ? c->cpus_online : 1,
                                       &v))
            sensor_set(sen, v);
        else
            sensor_na(sen, "needs two samples");
    }
    build_tickless(s, g);
    prev = *c;
    prev_us = moment;
    prev_valid = true;
}

/* The battery and the charger, as the kernel's power service read them
 * (HWINFO_POWER: _BST, _BIX/_BIF, _PSR through the AML interpreter). */
static void build_power(struct snapshot *s)
{
    const struct hwinfo_power *pw = &sample_power;
    s->power_valid = sample_power_ok && (pw->flags & HWINFO_POWER_SERVICE);
    if (s->power_valid)
        s->power = *pw;
    const struct hwinfo_battery *b = NULL;
    for (uint32_t i = 0; s->power_valid && i < pw->battery_count && i < HWINFO_BATTERIES_MAX; i++)
        if (pw->batteries[i].flags & HWINFO_BAT_PRESENT) {
            b = &pw->batteries[i];
            break;
        }
    const char *detail = !s->power_valid ? "fans, battery, charger"
                         : !(pw->flags & HWINFO_POWER_AC_PRESENT) ? "fans, battery"
                         : (pw->flags & HWINFO_POWER_AC_ONLINE) ? "charger plugged in"
                                                               : "charger not plugged in";
    int g = group_add(s, "Cooling and power", detail);
    char fan_value[96], fan_detail[240], fan_reason[80];
    fans_text(s, fan_value, sizeof fan_value, fan_detail, sizeof fan_detail);
    snprintf(fan_reason, sizeof fan_reason, "%s; Kovalen never drives them (K105)", fan_value);
    sensor_na(sensor_add(s, g, "acpi.fan", "Fan speed", UNIT_NONE), fan_reason);
    struct sensor *sen = sensor_add(s, g, "acpi.battery", "Battery charge", UNIT_PERCENT);
    if (!s->power_valid) {
        sensor_na(sen, "the firmware's power methods can't be read (no AML interpreter)");
    } else if (b == NULL) {
        sensor_na(sen, "no battery (a desktop, or a virtual machine)");
    } else {
        if (pw->percent != HWINFO_POWER_UNKNOWN)
            sensor_set(sen, (int64_t)pw->percent * 100);
        else
            sensor_na(sen, "the battery doesn't say");
        sen = sensor_add(s, g, "acpi.battery.rate",
                         pw->state == HWINFO_POWER_STATE_CHARGING ? "Charging power"
                                                                 : "Battery power drawn",
                         UNIT_WATT);
        /* Only a rate that means something: while it charges or
         * discharges, and not the 0 some firmware reports for a few
         * seconds after the charger comes or goes. A missing sample is
         * left out of the graph's average and its time-left estimate. */
        if (b->rate_mw == HWINFO_POWER_UNKNOWN)
            sensor_na(sen, "the battery doesn't say");
        else if (pw->state != HWINFO_POWER_STATE_CHARGING &&
                 pw->state != HWINFO_POWER_STATE_DISCHARGING)
            sensor_na(sen, "neither charging nor discharging");
        else if (b->rate_mw == 0)
            sensor_na(sen, "the battery reports no rate yet");
        else
            sensor_set(sen, (int64_t)b->rate_mw);       /* mW: thousandths of a W */
        sen = sensor_add(s, g, "acpi.battery.time",
                         pw->state == HWINFO_POWER_STATE_CHARGING ? "Time to full" : "Time left",
                         UNIT_MINUTES);
        if (pw->minutes != HWINFO_POWER_UNKNOWN)
            sensor_set(sen, (int64_t)pw->minutes * 1000);
        else
            sensor_na(sen, pw->state == HWINFO_POWER_STATE_DISCHARGING ||
                                   pw->state == HWINFO_POWER_STATE_CHARGING
                               ? "the battery reports no rate yet"
                               : "not charging or discharging");
        sen = sensor_add(s, g, "acpi.battery.wear", "Battery wear", UNIT_PERCENT);
        if (b->wear != HWINFO_POWER_UNKNOWN)
            sensor_set(sen, (int64_t)b->wear * 100);
        else
            sensor_na(sen, "the battery doesn't give its design capacity");
        sen = sensor_add(s, g, "acpi.battery.cycles", "Charge cycles", UNIT_COUNT);
        if (b->cycles != HWINFO_POWER_UNKNOWN && b->cycles != 0)
            sensor_set(sen, (int64_t)b->cycles * 1000);
        else
            sensor_na(sen, (b->flags & HWINFO_BAT_BIX) ? "the battery doesn't count them"
                                                       : "only _BIX has them (this one has _BIF)");
    }
    if (!s->power_valid)
        sensor_na(sensor_add(s, g, "acpi.ac", "AC adapter", UNIT_NONE),
                  "the firmware's power methods can't be read (no AML interpreter)");
}

/* The firmware's own temperature sensors (HWINFO_THERMAL: ACPI thermal
 * zones and Intel INT3403 sensors the kernel reads every 2 s) and the
 * firmware view (HWINFO_FIRMWARE: the AML counts, the device list, the
 * events, the backlight) - both kept answers, a copy each. */
static void build_thermal(struct snapshot *s)
{
    static struct hwinfo_thermal th;
    static struct hwinfo_firmware fw;
    char why[96];
    long rc = hwinfo(HWINFO_FIRMWARE, &fw, sizeof fw, 0);
    s->firmware_valid = answer_ok(rc, &fw, sizeof fw, why, sizeof why);
    if (s->firmware_valid) {
        TERMINATE(fw.why);
        TERMINATE(fw.ec);
        TERMINATE(fw.backlight_path);
        if (fw.device_count > HWINFO_FW_DEVICES_MAX)
            fw.device_count = HWINFO_FW_DEVICES_MAX;
        if (fw.event_count > HWINFO_FW_EVENTS_MAX)
            fw.event_count = HWINFO_FW_EVENTS_MAX;
        for (uint32_t i = 0; i < HWINFO_FW_DEVICES_MAX; i++) {
            TERMINATE(fw.devices[i].kind);
            TERMINATE(fw.devices[i].path);
        }
        for (uint32_t i = 0; i < HWINFO_FW_EVENTS_MAX; i++)
            TERMINATE(fw.events[i].path);
        s->firmware = fw;
    }
    rc = hwinfo(HWINFO_THERMAL, &th, sizeof th, 0);
    s->thermal_valid = answer_ok(rc, &th, sizeof th, why, sizeof why) &&
                       (th.flags & HWINFO_THERMAL_SERVICE);
    if (s->thermal_valid) {
        if (th.count > HWINFO_THERMAL_MAX)
            th.count = HWINFO_THERMAL_MAX;
        for (uint32_t i = 0; i < HWINFO_THERMAL_MAX; i++) {
            TERMINATE(th.sensors[i].path);
            TERMINATE(th.sensors[i].name);
        }
        s->thermal = th;
    } else {
        memset(&s->thermal, 0, sizeof s->thermal);
    }
    char detail[80];
    if (!s->thermal_valid)
        snprintf(detail, sizeof detail, "none read (the AML interpreter is off)");
    else
        snprintf(detail, sizeof detail, "%u from ACPI, read by the kernel every %u s",
                 s->thermal.count, s->thermal.poll_ms / 1000);
    int g = group_add(s, "Firmware sensors", detail);
    if (!s->thermal_valid || s->thermal.count == 0) {
        sensor_na(sensor_add(s, g, "acpi.temp", "Firmware temperatures", UNIT_CELSIUS),
                  !s->thermal_valid ? "the firmware's sensors need the AML interpreter"
                                    : "none: no ACPI thermal zone, no INT3403 sensor");
        return;
    }
    for (uint32_t i = 0; i < s->thermal.count; i++) {
        const struct hwinfo_thermal_sensor *t = &s->thermal.sensors[i];
        char key[32];
        snprintf(key, sizeof key, "acpi.temp.%u", i);
        struct sensor *sen = sensor_add(s, g, key, t->name[0] ? t->name : "Sensor",
                                        UNIT_CELSIUS);
        if (t->flags & HWINFO_THERMAL_HAS_CRT) {
            range_set(&sen->range, RANGE_HIGH | RANGE_WARN_HIGH, 0,
                      decikelvin_milli(t->critical_dk), "the firmware's critical level (_CRT)");
        } else {
            /* No limit from the firmware: Kovalen's for a sensor inside a
             * laptop (skin, charger, memory, VR: they run 30-60 C). */
            range_set(&sen->range, RANGE_HIGH | RANGE_WARN_HIGH, 0, 90000,
                      "no _CRT: Kovalen's limit for a board sensor");
        }
        if (t->flags & HWINFO_THERMAL_VALID)
            sensor_set(sen, decikelvin_milli(t->current_dk));
        else
            sensor_na(sen, thermal_reason(t));
    }
}

/* ------------------------------------------------------- the power kit -- */

/* One wake-up source into the top list (the busiest WAKE_TOP kept). */
static void wake_consider(struct snapshot *s, const char *kind, const char *name, uint64_t count,
                          uint64_t ms)
{
    if (count == 0 || ms == 0)
        return;
    int64_t per_s = (int64_t)(count * 1000000 / ms);       /* x 1000 */
    s->wake_total_milli += (uint64_t)per_s;
    uint32_t at = s->wake_count;
    if (at == WAKE_TOP) {
        uint32_t low = 0;
        for (uint32_t i = 1; i < WAKE_TOP; i++)
            if (s->wake[i].per_s_milli < s->wake[low].per_s_milli)
                low = i;
        if (s->wake[low].per_s_milli >= per_s)
            return;
        at = low;
    } else {
        s->wake_count++;
    }
    strlcpy(s->wake[at].kind, kind, sizeof s->wake[at].kind);
    strlcpy(s->wake[at].name, name, sizeof s->wake[at].name);
    s->wake[at].per_s_milli = per_s;
}

static void wake_sort(struct snapshot *s)
{
    for (uint32_t i = 1; i < s->wake_count; i++)
        for (uint32_t j = i; j > 0 && s->wake[j].per_s_milli > s->wake[j - 1].per_s_milli; j--) {
            struct wake_source t = s->wake[j];
            s->wake[j] = s->wake[j - 1];
            s->wake[j - 1] = t;
        }
}

/*
 * The power kit (docs/POWER.md): HWINFO_ENERGY's meters, the busiest
 * wake-up sources (interrupts from HWINFO_INTERRUPTS, the processors'
 * timers and IPIs and the threads' wake-ups from HWINFO_WAKEUPS, all per
 * second between two samples), the PCI functions' power states (every
 * 5 s: configuration space reads), and the estimate per program. Three
 * sensors: the system's power from the battery (measured), the platform
 * (PSys, measured where enabled) and the rest of the platform (an
 * estimate: battery - package).
 */
static void build_power_kit(struct snapshot *s, uint64_t now)
{
    static struct hwinfo_energy e_now, e_prev;
    static bool e_valid, e_prev_valid;
    static uint64_t e_ms, e_prev_ms;
    static struct hwinfo_wakeups w_now, w_prev;
    static bool w_valid, w_prev_valid;
    static struct hwinfo_app_energy a_now, a_prev;
    static bool a_valid, a_prev_valid;
    static struct hwinfo_device_power dp;
    static bool dp_valid;
    static uint64_t dp_ms;
    char why[96];

    /* The last sample's answers (statics: the snapshot buffer `s` is one
     * of three, so its own fields are from an older sample). */
    e_prev = e_now;
    e_prev_valid = e_valid;
    e_prev_ms = e_ms;
    long rc = hwinfo(HWINFO_ENERGY, &e_now, sizeof e_now, 0);
    e_valid = answer_ok(rc, &e_now, sizeof e_now, why, sizeof why);
    e_ms = now;
    if (!e_valid) {
        s->kit_valid = s->wake_valid = s->apps_valid = s->devpower_valid = false;
        w_valid = a_valid = false;
        return;
    }
    s->kit_valid = true;
    s->energy = e_now;
    if (s->energy.activity_kinds > HWINFO_ACT_MAX)
        s->energy.activity_kinds = HWINFO_ACT_MAX;
    uint64_t ms = e_prev_valid && e_ms > e_prev_ms ? e_ms - e_prev_ms : 0;
    s->kit_ms = ms;

    int g = group_add(s, "Where the power goes", "the power kit: measured, estimated, said which");
    /* The system, from the battery: the rate integrated between this
     * sample and the last if two readings fell in between, else the
     * firmware's last rate. */
    const struct hwinfo_battery_meter *b = &e_now.battery, *bp = &e_prev.battery;
    struct sensor *sys = sensor_add(s, g, "power.system", "System power (battery)", UNIT_WATT);
    int64_t system_mw = -1;
    if (!(b->flags & HWINFO_BMETER_PRESENT)) {
        sensor_na(sys, "no battery reported (needs the ACPI power service)");
    } else if (!(b->flags & HWINFO_BMETER_DISCHARGING)) {
        sensor_na(sys, "on the charger: the battery's rate is not the system's power");
    } else if (e_prev_valid && b->integrated_ms > bp->integrated_ms) {
        system_mw = (int64_t)((b->integrated_uwh - bp->integrated_uwh) * 3600 /
                              (b->integrated_ms - bp->integrated_ms));
        sensor_set(sys, system_mw);
    } else if (b->flags & HWINFO_BMETER_RATE) {
        system_mw = b->rate_mw;
        sensor_set(sys, system_mw);
    } else {
        sensor_na(sys, "the battery reports no rate yet");
    }
    /* The platform (PSys) and the package, from the meters. */
    const struct hwinfo_energy_domain *ps = &e_now.domains[HWINFO_EDOM_PSYS],
                                      *ps0 = &e_prev.domains[HWINFO_EDOM_PSYS];
    struct sensor *psys = sensor_add(s, g, "cpu.power.psys", "Platform power (PSys)", UNIT_WATT);
    if (e_now.flags & HWINFO_ENERGY_HYPERVISOR)
        sensor_na(psys, "a virtual machine has no RAPL");
    else if (!(ps->flags & HWINFO_EDOM_TRIED))
        sensor_na(psys, "not on this processor (PSys: Skylake and later)");
    else if (!(ps->flags & HWINFO_EDOM_VALID))
        sensor_na(psys, "the processor refused MSR 0x64D");
    else if (ps->flags & HWINFO_EDOM_ZERO)
        sensor_na(psys, "reads 0: the platform did not enable PSys");
    else if (ms == 0 || !(ps0->flags & HWINFO_EDOM_VALID) || ps->energy_uj < ps0->energy_uj)
        sensor_na(psys, "waiting for the second sample");
    else
        sensor_set(psys, (int64_t)((ps->energy_uj - ps0->energy_uj) / ms));
    const struct hwinfo_energy_domain *pk = &e_now.domains[HWINFO_EDOM_PKG],
                                      *pk0 = &e_prev.domains[HWINFO_EDOM_PKG];
    struct sensor *rest = sensor_add(s, g, "power.rest", "Rest of the platform (estimate)",
                                     UNIT_WATT);
    if (system_mw < 0)
        sensor_na(rest, "needs the system's power from the battery");
    else if (!(pk->flags & HWINFO_EDOM_VALID) || ms == 0 || !(pk0->flags & HWINFO_EDOM_VALID) ||
             pk->energy_uj < pk0->energy_uj)
        sensor_na(rest, "needs the package's power (RAPL)");
    else {
        int64_t pkg_mw = (int64_t)((pk->energy_uj - pk0->energy_uj) / ms);
        if (pkg_mw > system_mw)
            sensor_na(rest, "the package read more than the battery (different moments)");
        else
            sensor_set(rest, system_mw - pkg_mw);
    }

    /* Wake-ups per second: interrupts by source, each processor's timer
     * and IPIs, threads. Interrupts and thread wake-ups overlap (an
     * interrupt often wakes a thread): the page says so. */
    w_prev = w_now;
    w_prev_valid = w_valid;
    rc = hwinfo(HWINFO_WAKEUPS, &w_now, sizeof w_now, 0);
    w_valid = answer_ok(rc, &w_now, sizeof w_now, why, sizeof why);
    if (w_valid) {
        if (w_now.cpu_count > HWINFO_CPUS_MAX)
            w_now.cpu_count = HWINFO_CPUS_MAX;
        if (w_now.thread_count > HWINFO_WAKEUP_THREADS_MAX)
            w_now.thread_count = HWINFO_WAKEUP_THREADS_MAX;
        for (uint32_t i = 0; i < w_now.thread_count; i++)
            TERMINATE(w_now.threads[i].name);
    }
    s->wake_count = 0;
    s->wake_total_milli = 0;
    s->wake_valid = w_valid && w_prev_valid && ms > 0;
    if (s->wake_valid) {
        char name[48];
        for (uint32_t i = 0; irq_valid && irq_prev_valid && i < irq_now.source_count; i++) {
            const struct hwinfo_irq_source *n = &irq_now.sources[i];
            for (uint32_t k = 0; k < irq_prev.source_count && k < HWINFO_IRQ_SOURCES_MAX; k++) {
                const struct hwinfo_irq_source *o = &irq_prev.sources[k];
                if (o->vector == n->vector && o->cpu == n->cpu && n->count >= o->count &&
                    strcmp(o->name, n->name) == 0) {
                    wake_consider(s, "interrupt", n->name, n->count - o->count, irq_ms - irq_prev_ms);
                    break;
                }
            }
        }
        for (uint32_t i = 0; i < w_now.cpu_count; i++) {
            const struct hwinfo_wakeup_cpu *n = &w_now.cpus[i];
            for (uint32_t k = 0; k < w_prev.cpu_count && k < HWINFO_CPUS_MAX; k++) {
                const struct hwinfo_wakeup_cpu *o = &w_prev.cpus[k];
                if (o->index != n->index)
                    continue;
                snprintf(name, sizeof name, "CPU %u: its timer", n->index);
                if (n->timer_interrupts >= o->timer_interrupts)
                    wake_consider(s, "timer", name, n->timer_interrupts - o->timer_interrupts, ms);
                snprintf(name, sizeof name, "CPU %u: reschedule", n->index);
                if (n->resched_ipis >= o->resched_ipis)
                    wake_consider(s, "IPI", name, n->resched_ipis - o->resched_ipis, ms);
                snprintf(name, sizeof name, "CPU %u: TLB shootdown", n->index);
                if (n->tlb_ipis >= o->tlb_ipis)
                    wake_consider(s, "IPI", name, n->tlb_ipis - o->tlb_ipis, ms);
            }
        }
        for (uint32_t i = 0; i < w_now.thread_count; i++) {
            const struct hwinfo_wakeup_thread *n = &w_now.threads[i];
            for (uint32_t k = 0; k < w_prev.thread_count; k++) {
                const struct hwinfo_wakeup_thread *o = &w_prev.threads[k];
                if (o->tid != n->tid || n->wakeups < o->wakeups)
                    continue;
                snprintf(name, sizeof name, "%s%s", n->pid == 0 ? "kernel: " : "", n->name);
                wake_consider(s, "thread", name, n->wakeups - o->wakeups, ms);
                break;
            }
        }
        wake_sort(s);
    }

    /* The estimate per program: mW over the last sample. */
    a_prev = a_now;
    a_prev_valid = a_valid;
    rc = hwinfo(HWINFO_APP_ENERGY, &a_now, sizeof a_now, 0);
    a_valid = answer_ok(rc, &a_now, sizeof a_now, why, sizeof why);
    s->apps_valid = a_valid;
    s->app_count = 0;
    s->apps_kernel_mw = s->apps_others_mw = -1;
    if (a_valid) {
        if (a_now.count > HWINFO_APPS_MAX)
            a_now.count = HWINFO_APPS_MAX;
        if (a_now.group_count > HWINFO_GROUPS_MAX)
            a_now.group_count = HWINFO_GROUPS_MAX;
        TERMINATE(a_now.why);
        for (uint32_t i = 0; i < a_now.count; i++) {
            TERMINATE(a_now.apps[i].name);
            TERMINATE(a_now.apps[i].group);
        }
        s->apps_flags = a_now.flags;
        s->apps_truncated = (a_now.h.flags & HWINFO_FLAG_TRUNCATED) != 0;
        strlcpy(s->apps_why, a_now.why, sizeof s->apps_why);
    }
    if (a_valid && a_prev_valid && ms > 0 && (a_now.flags & HWINFO_APP_ENERGY_ON)) {
        if (a_now.kernel_uj >= a_prev.kernel_uj)
            s->apps_kernel_mw = (int64_t)((a_now.kernel_uj - a_prev.kernel_uj) / ms);
        if (a_now.others_uj >= a_prev.others_uj)
            s->apps_others_mw = (int64_t)((a_now.others_uj - a_prev.others_uj) / ms);
        for (uint32_t i = 0; i < a_now.count; i++) {
            const struct hwinfo_app_energy_entry *n = &a_now.apps[i];
            /* Listed for the first time: no interval to take a rate over
             * yet (its energy since it started is not this sample's), so
             * it says "measuring" until the next sample (audit 17, S4). */
            bool measuring = true;
            uint64_t before = n->energy_uj;
            for (uint32_t k = 0; k < a_prev.count && k < HWINFO_APPS_MAX; k++)
                if (a_prev.apps[k].pid == n->pid) {
                    before = a_prev.apps[k].energy_uj;
                    measuring = false;
                }
            int64_t mw = n->energy_uj >= before ? (int64_t)((n->energy_uj - before) / ms) : 0;
            uint32_t at = s->app_count;
            if (at == APP_TOP) {
                uint32_t low = 0;
                for (uint32_t j = 1; j < APP_TOP; j++)
                    if (s->apps[j].energy_uj < s->apps[low].energy_uj)
                        low = j;
                if (s->apps[low].energy_uj >= n->energy_uj)
                    continue;
                at = low;
            } else {
                s->app_count++;
            }
            s->apps[at].pid = n->pid;
            strlcpy(s->apps[at].name, n->name, sizeof s->apps[at].name);
            s->apps[at].mw = mw;
            s->apps[at].measuring = measuring;
            s->apps[at].energy_uj = n->energy_uj;
        }
        /* Most energy since it started first. */
        for (uint32_t i = 1; i < s->app_count; i++)
            for (uint32_t j = i; j > 0 && s->apps[j].energy_uj > s->apps[j - 1].energy_uj; j--) {
                struct app_power t = s->apps[j];
                s->apps[j] = s->apps[j - 1];
                s->apps[j - 1] = t;
            }
    }

    /* The devices' power states: configuration space reads, every 5 s. */
    if (!dp_valid || now - dp_ms >= 5000) {
        rc = hwinfo(HWINFO_DEVICE_POWER, &dp, sizeof dp, 0);
        dp_valid = answer_ok(rc, &dp, sizeof dp, why, sizeof why);
        if (dp_valid && dp.count > HWINFO_PCI_MAX)
            dp.count = HWINFO_PCI_MAX;
        for (uint32_t i = 0; dp_valid && i < dp.count; i++) {
            TERMINATE(dp.fns[i].driver);
            TERMINATE(dp.fns[i].why);
        }
        dp_ms = now;
    }
    s->devpower_valid = dp_valid;
    s->devpower_count = dp_valid ? dp.count : 0;
    s->devpower_flags = dp_valid ? dp.flags : 0;
    if (dp_valid)
        memcpy(s->devpower, dp.fns, sizeof dp.fns[0] * dp.count);
}

static void build_unreadable(struct snapshot *s)
{
    build_thermal(s);
    build_power(s);
    int g = group_add(s, "Chipset", "the platform controller hub (PCH)");
    sensor_na(sensor_add(s, g, "pch.temp", "PCH temperature", UNIT_CELSIUS),
              "not read: no register reliable without ACPI");
}

/* ------------------------------------------------------------ services -- */

/* Ask initk for the list and the selected service, unless that was done
 * less than a second ago for the same selection. Without initk (-ENOENT:
 * no process 1) the snapshot says so and the page explains it. */
static void read_services(uint64_t now)
{
    char wanted[INIT_SERVICE_NAME_SIZE];
    mutex_lock(&lock);
    memcpy(wanted, service_wanted, sizeof wanted);
    mutex_unlock(&lock);
    bool other = strcmp(wanted, service_asked) != 0;
    if (services_read && !other && now - services_ms < SERVICES_EVERY_MS)
        return;
    size_t total = 0;
    int n = init_client_list(services, SERVICES_MAX, &total);
    services_error = n < 0 ? n : 0;
    service_count = n < 0 ? 0 : (uint32_t)n;
    service_total = n < 0 ? 0 : (uint32_t)(total > UINT32_MAX ? UINT32_MAX : total);
    memcpy(service_asked, wanted, sizeof service_asked);
    if (wanted[0] == '\0')
        service_detail_error = -ENOENT;
    else if (n < 0)
        service_detail_error = n;
    else
        service_detail_error = init_client_status(wanted, &service_detail);
    if (service_detail_error < 0)
        memset(&service_detail, 0, sizeof service_detail);
    services_read = true;
    services_ms = now;
}

static void copy_services(struct snapshot *s)
{
    s->services_read = services_read;
    s->services_error = services_error;
    s->services_ms = services_ms;
    s->service_count = service_count;
    s->service_total = service_total;
    memcpy(s->services, services, sizeof services[0] * service_count);
    memcpy(s->service_asked, service_asked, sizeof s->service_asked);
    s->service_detail_error = service_detail_error;
    s->service_detail = service_detail;
    s->drivers_valid = drivers_valid;
    s->driver_count = drivers_valid ? drivers_now.count : 0;
    memcpy(s->drivers, drivers_now.drivers, sizeof s->drivers[0] * s->driver_count);
}

/* ------------------------------------------------- publish and sample -- */

struct snapshot *snapshot_begin_write(void)
{
    mutex_lock(&lock);
    int w = 0;
    while (w == latest || w == reading)
        w++;
    mutex_unlock(&lock);
    return &buffers[w];
}

void snapshot_publish(struct snapshot *s)
{
    mutex_lock(&lock);
    latest = (int)(s - buffers);
    s->seq = published_seq + 1;
    published_seq = s->seq;
    mutex_unlock(&lock);
}

const struct snapshot *snapshot_acquire(void)
{
    mutex_lock(&lock);
    reading = latest;
    const struct snapshot *s = latest >= 0 ? &buffers[latest] : NULL;
    mutex_unlock(&lock);
    return s;
}

void snapshot_release(const struct snapshot *s)
{
    mutex_lock(&lock);
    if (s != NULL && reading >= 0 && s == &buffers[reading])
        reading = -1;
    mutex_unlock(&lock);
}

uint64_t snapshot_latest_seq(void)
{
    return published_seq;
}

bool sampler_track_for_test(const char *key, uint64_t now_ms)
{
    mutex_lock(&lock);
    bool ok = track(key, UINT32_MAX, now_ms) != NULL;
    mutex_unlock(&lock);
    return ok;
}

uint32_t sensor_history(const char *key, int64_t *out, uint32_t max)
{
    if (scene_active)
        return scene_history(key, out, max);   /* the made-up machine's (scene.c) */
    uint32_t n = 0;
    mutex_lock(&lock);
    for (uint32_t i = 0; i < tracked_count; i++)
        if (strcmp(tracked[i].key, key) == 0) {
            n = ring_tail(&tracked[i].ring, out, max);
            break;
        }
    mutex_unlock(&lock);
    return n;
}

size_t sampler_log_copy(char *out, size_t size)
{
    if (size == 0)
        return 0;
    out[0] = '\0';
    if (!log_valid)
        return 0;
    return strlcpy(out, log_text, size);
}

static void take_sample(bool reset)
{
    uint64_t start = uptime_ms();
    read_raw(start);
    read_services(start);
    sample_count++;
    struct snapshot *s = snapshot_begin_write();
    /* Everything but the per-sensor arrays is rewritten; the arrays are
     * written up to their counts. */
    s->group_count = 0;
    s->sensor_count = 0;
    s->sensors_untracked = s->sensors_dropped = 0;
    s->finding_count = 0;
    s->uptime_ms = start;
    if (unix_time(&s->unix_time) != 0)
        s->unix_time = 0;
    s->interval_ms = interval_ms;
    s->root = am_root;
    memset(s->cpu_brand, 0, sizeof s->cpu_brand);
    strlcpy(s->cpu_brand, cpu_valid ? cpu_now.brand : "", sizeof s->cpu_brand);
    strlcpy(s->cpu_vendor, cpu_valid ? cpu_now.vendor : "", sizeof s->cpu_vendor);
    strlcpy(s->hypervisor, cpu_valid ? cpu_now.hypervisor : "", sizeof s->hypervisor);
    strlcpy(s->cpu_error, cpu_valid ? "" : cpu_why, sizeof s->cpu_error);
    s->cpus = cpu_valid ? cpu_now.cpus : (uint32_t)(cs_count > 0 ? cs_count : 0);
    s->cpu_layout[0] = '\0';
    if (cpu_valid)
        cpu_layout_text(&cpu_now, s->cpu_layout, sizeof s->cpu_layout);
    s->microcode_valid = cpu_valid && (cpu_now.msr_valid & HWINFO_MSR_MICROCODE);
    s->microcode = s->microcode_valid ? cpu_now.microcode >> 32 : 0;
    s->ram_total = s->ram_available = 0;
    s->uptime_system_ms = sysinfo.uptime_ms;
    s->ratio_base = s->ratio_min = s->ratio_turbo = 0;
    s->tjmax = 0;
    s->pl1_mw = s->pl2_mw = s->tdp_mw = 0;

    build_cpu(s, start);
    build_load(s);
    build_memory(s);
    build_nvme(s);
    build_io(s);
    uint64_t storm_line, storm_rate;
    char storm_name[32];
    build_interrupts(s, &storm_line, &storm_rate, storm_name);
    build_watchdog(s);
    read_power();
    build_cpu_power(s, start);
    build_unreadable(s);
    build_power_kit(s, start);
    copy_services(s);
    finalize(s, reset);

    /* Diagnostics. */
    static struct diag_input in;
    memset(&in, 0, sizeof in);
    in.snap = s;
    in.cpu = &cpu_now;
    in.cpu_valid = cpu_valid;
    in.system = &system;
    in.system_valid = system_valid;
    in.nvme = nvme;
    in.nvme_count = nvme_count;
    in.disks = disks_now;
    in.disk_count = disk_count > 0 ? (uint32_t)disk_count : 0;
    in.net = net_now;
    in.net_count = net_count > 0 ? (uint32_t)net_count : 0;
    in.log = am_root && log_valid ? log_text : NULL;
    in.log_warnings = sysinfo.log_warnings;
    in.log_failures = sysinfo.log_failures;
    in.ram_total = memory_valid ? memory.managed : 0;
    in.ram_available = memory_valid ? memory.available : 0;
    in.failed_allocations = memory_valid ? memory.failed_allocations : 0;
    in.irq_storm_line = storm_line;
    in.irq_storm_rate = storm_rate;
    strlcpy(in.irq_storm_name, storm_name, sizeof in.irq_storm_name);
    in.hog_pid = 0;
    in.grow_pid = 0;
    for (int k = 0; k < TRACK_PROCS; k++) {
        const struct proc_track *t = &procs[k];
        if (t->pid == 0)
            continue;
        if (t->busy_ms >= 60000 && t->busy_ms / 1000 > in.hog_seconds && t->pid != getpid()) {
            in.hog_seconds = t->busy_ms / 1000;
            in.hog_pid = t->pid;
            in.hog_permille = t->permille;
            strlcpy(in.hog_name, t->name, sizeof in.hog_name);
        }
        if (t->mem_count == GROW_POINTS) {
            bool rising = true;
            for (uint32_t m = 1; m < t->mem_count; m++)
                if (t->mem[m] < t->mem[m - 1])
                    rising = false;
            uint64_t first = t->mem[0], last = t->mem[t->mem_count - 1];
            if (rising && last >= first + first / 2 && last - first >= 8u * 1024 * 1024 &&
                last - first > in.grow_to - in.grow_from) {
                in.grow_pid = t->pid;
                in.grow_from = first;
                in.grow_to = last;
                in.grow_minutes = GROW_POINTS - 1;
                strlcpy(in.grow_name, t->name, sizeof in.grow_name);
            }
        }
    }
    diagnose(&in, s);
    uint64_t end = uptime_ms();
    s->sample_cost_us = (uint32_t)((end - start) * 1000);
    snapshot_publish(s);
}

/* ------------------------------------------------------- the inventory -- */

/* The inventory buffer to write: neither the latest nor the one read. */
static int inventory_pick_locked(void)
{
    int w = 0;
    while (w == inv_latest || w == inv_reading)
        w++;
    return w;
}

struct inventory *inventory_begin_write(void)
{
    mutex_lock(&lock);
    int w = inventory_pick_locked();
    mutex_unlock(&lock);
    return &inventories[w];
}

void inventory_publish(struct inventory *inv)
{
    mutex_lock(&lock);
    inv->generation = inv_generation + 1;
    inv_generation = inv->generation;
    inv_latest = (int)(inv - inventories);
    mutex_unlock(&lock);
}

static void read_inventory(void)
{
    struct inventory *inv = inventory_begin_write();
    memset(inv, 0, sizeof *inv);
    inv->read_ms = uptime_ms();
    inv->root = am_root;
    long rc;
#define READ(op, field, error, newest) \
    rc = hwinfo((op), &inv->field, sizeof inv->field, 0); \
    if (!answer_ok_version(rc, &inv->field, sizeof inv->field, (newest), inv->error, \
                           sizeof inv->error)) \
        memset(&inv->field, 0, sizeof inv->field);
    READ(HWINFO_SMBIOS, smbios, smbios_error, 1);
    READ(HWINFO_ACPI, acpi, acpi_error, 2);
    READ(HWINFO_PCI, pci, pci_error, 1);
    READ(HWINFO_USB, usb, usb_error, 1);
    READ(HWINFO_SYSTEM, system, system_error, 5);
    READ(HWINFO_CPU, cpu, cpu_error, 1);
    /* An older kernel has no such op (-EINVAL): the error says so. */
    READ(HWINFO_BOOT_STAGES, boot_stages, boot_stages_error, 1);
    boot_stages_fix(&inv->boot_stages);
#undef READ
    /* Every string the kernel gave must end inside its field; counts
     * must stay inside their arrays. */
    struct hwinfo_smbios *sm = &inv->smbios;
    char *strings[] = {
        sm->problem, sm->bios_vendor, sm->bios_version, sm->bios_date, sm->system_manufacturer,
        sm->system_product, sm->system_version, sm->system_serial, sm->system_sku,
        sm->system_family, sm->board_manufacturer, sm->board_product, sm->board_version,
        sm->board_serial, sm->chassis_manufacturer, sm->chassis_serial, sm->cpu_socket,
        sm->cpu_manufacturer, sm->cpu_version, sm->battery_name, sm->battery_manufacturer,
        sm->battery_chemistry,
    };
    size_t sizes[] = {
        sizeof sm->problem, sizeof sm->bios_vendor, sizeof sm->bios_version, sizeof sm->bios_date,
        sizeof sm->system_manufacturer, sizeof sm->system_product, sizeof sm->system_version,
        sizeof sm->system_serial, sizeof sm->system_sku, sizeof sm->system_family,
        sizeof sm->board_manufacturer, sizeof sm->board_product, sizeof sm->board_version,
        sizeof sm->board_serial, sizeof sm->chassis_manufacturer, sizeof sm->chassis_serial,
        sizeof sm->cpu_socket, sizeof sm->cpu_manufacturer, sizeof sm->cpu_version,
        sizeof sm->battery_name, sizeof sm->battery_manufacturer, sizeof sm->battery_chemistry,
    };
    for (size_t i = 0; i < sizeof strings / sizeof strings[0]; i++)
        terminate(strings[i], sizes[i]);
    if (sm->memory_count > HWINFO_MEMORY_MAX)
        sm->memory_count = HWINFO_MEMORY_MAX;
    for (uint32_t i = 0; i < HWINFO_MEMORY_MAX; i++) {
        struct hwinfo_memory_device *m = &sm->memory[i];
        TERMINATE(m->locator); TERMINATE(m->bank); TERMINATE(m->manufacturer);
        TERMINATE(m->part_number); TERMINATE(m->serial);
    }
    if (inv->acpi.count > HWINFO_ACPI_TABLES_MAX)
        inv->acpi.count = HWINFO_ACPI_TABLES_MAX;
    TERMINATE(inv->acpi.rsdp_oem);
    if (inv->pci.count > HWINFO_PCI_MAX)
        inv->pci.count = HWINFO_PCI_MAX;
    for (uint32_t i = 0; i < HWINFO_PCI_MAX; i++) {
        struct hwinfo_pci_device *p = &inv->pci.devices[i];
        TERMINATE(p->class_name); TERMINATE(p->vendor_name); TERMINATE(p->driver);
        TERMINATE(p->enabled_by);
    }
    if (inv->usb.count > HWINFO_USB_MAX)
        inv->usb.count = HWINFO_USB_MAX;
    for (uint32_t i = 0; i < HWINFO_USB_MAX; i++) {
        TERMINATE(inv->usb.devices[i].disk);
        TERMINATE(inv->usb.devices[i].controller_pci);
    }
    struct hwinfo_system *sy = &inv->system;
    TERMINATE(sy->kernel_name); TERMINATE(sy->build_date); TERMINATE(sy->bootloader);
    TERMINATE(sy->bootloader_version); TERMINATE(sy->clock); TERMINATE(sy->tsc_source);
    TERMINATE(sy->iommu_last_fault_text);
    TERMINATE(sy->secure_boot_note); TERMINATE(sy->boot_first_problem);
    TERMINATE(sy->boot_options); TERMINATE(sy->build_commit);
    if (sy->tsc_count > HWINFO_CPUS_MAX)
        sy->tsc_count = HWINFO_CPUS_MAX;
    cpu_answer_fix(&inv->cpu);
    for (uint32_t i = 0; i < NVME_MAX; i++) {
        char why[96];
        rc = hwinfo(HWINFO_NVME, &inv->nvme[i], sizeof inv->nvme[i], i);
        if (rc == -ENODEV)
            break;
        if (!answer_ok(rc, &inv->nvme[i], sizeof inv->nvme[i], why, sizeof why))
            memset(&inv->nvme[i], 0, sizeof inv->nvme[i]);
        TERMINATE(inv->nvme[i].name); TERMINATE(inv->nvme[i].model);
        TERMINATE(inv->nvme[i].serial); TERMINATE(inv->nvme[i].firmware);
        TERMINATE(inv->nvme[i].pci);
        inv->nvme_count++;
    }
    long n = disk_io(inv->disks, DISK_MAX);
    if (n < 0)
        snprintf(inv->disks_error, sizeof inv->disks_error, "%s", error_name((int)-n));
    inv->disk_count = n < 0 ? 0 : n > DISK_MAX ? DISK_MAX : (uint32_t)n;
    n = net_info(inv->net, NET_ADAPTERS_MAX);
    if (n < 0)
        snprintf(inv->net_error, sizeof inv->net_error, "%s", error_name((int)-n));
    inv->net_count = n < 0 ? 0 : n > NET_ADAPTERS_MAX ? NET_ADAPTERS_MAX : (uint32_t)n;
    for (uint32_t i = 0; i < inv->net_count; i++) {
        TERMINATE(inv->net[i].ifname); TERMINATE(inv->net[i].name);
        TERMINATE(inv->net[i].driver); TERMINATE(inv->net[i].location);
        if (!am_root)
            memset(inv->net[i].mac, 0, sizeof inv->net[i].mac);    /* root only */
    }
    int err = audio_info(&inv->audio);
    inv->audio_present = err == 0;
    if (err < 0)
        snprintf(inv->audio_error, sizeof inv->audio_error, "%s", error_name(-err));
    TERMINATE(inv->audio.name);
    TERMINATE(inv->audio.output);
    err = display_info(&inv->display);
    if (err < 0)
        snprintf(inv->display_error, sizeof inv->display_error, "%s", error_name(-err));
    err = wifi_status(&inv->wifi);
    if (err < 0)
        snprintf(inv->wifi_error, sizeof inv->wifi_error, "%s", error_name(-err));
    TERMINATE(inv->wifi.ssid); TERMINATE(inv->wifi.device); TERMINATE(inv->wifi.message);
    if (!am_root)
        memset(inv->wifi.bssid, 0, sizeof inv->wifi.bssid);
    {
        char why[96];
        long prc = hwinfo(HWINFO_POWER, &inv->power, sizeof inv->power, 0);
        inv->power_valid = power_answer_ok(prc, &inv->power, why, sizeof why) &&
                           (inv->power.flags & HWINFO_POWER_SERVICE);
    }
    inventory_publish(inv);
}

const struct inventory *inventory_acquire(void)
{
    mutex_lock(&lock);
    inv_reading = inv_latest;
    const struct inventory *inv = inv_latest >= 0 ? &inventories[inv_latest] : NULL;
    mutex_unlock(&lock);
    return inv;
}

void inventory_release(const struct inventory *inv)
{
    mutex_lock(&lock);
    if (inv != NULL && inv_reading >= 0 && inv == &inventories[inv_reading])
        inv_reading = -1;
    mutex_unlock(&lock);
}

uint64_t inventory_latest_generation(void)
{
    return inv_generation;
}

/* --------------------------------------------------------- the thread -- */

static int sampler_main(void *argument)
{
    (void)argument;
    bool first = true;
    while (true) {
        mutex_lock(&lock);
        bool stop = stop_wanted, reset = reset_wanted, inv = inventory_wanted;
        reset_wanted = inventory_wanted = false;
        poke = false;
        mutex_unlock(&lock);
        if (stop)
            break;
        uint64_t start = uptime_ms();
        take_sample(reset);
        if (inv || first)
            read_inventory();
        first = false;
        /* Sleep until the next sample, or until woken (a new rate, reset,
         * refresh, quit). */
        mutex_lock(&lock);
        uint64_t due = start + interval_ms;
        while (!poke && !stop_wanted) {
            uint64_t now = uptime_ms();
            if (now >= due)
                break;
            cond_wait_timeout(&wake, &lock, due - now);
        }
        mutex_unlock(&lock);
    }
    return 0;
}

static void poke_sampler(void)
{
    poke = true;
    cond_signal(&wake);
}

int sampler_start(uint32_t interval, unsigned margin_percent)
{
    interval_ms = interval;
    margin = margin_percent;
    stop_wanted = false;
    int err = thread_create_sized(&thread, sampler_main, NULL, 256 * 1024);
    running = err == 0;
    return err;
}

void sampler_stop(void)
{
    if (!running)
        return;
    mutex_lock(&lock);
    stop_wanted = true;
    poke_sampler();
    mutex_unlock(&lock);
    thread_join(thread, NULL);
    running = false;
}

void sampler_set_interval(uint32_t interval)
{
    mutex_lock(&lock);
    interval_ms = interval;
    poke_sampler();
    mutex_unlock(&lock);
}

void sampler_set_margin(unsigned margin_percent)
{
    mutex_lock(&lock);
    margin = margin_percent;
    poke_sampler();
    mutex_unlock(&lock);
}

void sampler_reset_stats(void)
{
    mutex_lock(&lock);
    reset_wanted = true;
    poke_sampler();
    mutex_unlock(&lock);
}

void sampler_refresh_inventory(void)
{
    mutex_lock(&lock);
    inventory_wanted = true;
    poke_sampler();
    mutex_unlock(&lock);
}

void sampler_select_service(const char *name)
{
    mutex_lock(&lock);
    strlcpy(service_wanted, name != NULL ? name : "", sizeof service_wanted);
    poke_sampler();
    mutex_unlock(&lock);
}

void sampler_run_once(void)
{
    take_sample(false);
}

void sampler_read_inventory_now(void)
{
    read_inventory();
}

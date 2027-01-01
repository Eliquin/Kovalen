/*
 * sample.c - measuring: at every tick of the update speed, ask the kernel
 * how things are and turn the answers into the tables and histories the
 * pages draw.
 *
 * The system calls, each answered from a consistent snapshot:
 *   SYS_PROCESS_LIST  every program: name, memory, handles, CPU time...
 *   SYS_CPU_STATS     every processor's tick counters (total and idle)
 *   SYS_SYSTEM_INFO   memory totals and the uptime
 *   SYS_STATS         where the memory is (programs, cache, kernel...),
 *                     the scheduler's counters, the kernel's own threads
 *                     (K145), a new program's path and
 *                     command line (asked ONCE per program: they never
 *                     change, and a hundred programs must not mean a
 *                     hundred extra calls every second) - and, only
 *                     while the Disk or Network column shows, each
 *                     program's file and socket traffic (K14; one call
 *                     per program per sample, measured in the self-test),
 *                     and only while the Memory band column shows, its
 *                     memory band (K835; the same call when both show)
 *   SYS_DISK          the disks' traffic counters (DISK_IO, every time);
 *                     their models and volumes (DISK_LIST / DISK_LAYOUT,
 *                     only when DISK_STATUS says the description changed)
 *   SYS_NET           the adapters: counters, link, addresses
 *   SYS_AUDIO         the sound device and how much it has played
 * And two CPU instructions any program may run: CPUID (the processor's
 * name, once) and RDTSC (its time-stamp counter, to measure its speed).
 *
 * The kernel only gives COUNTERS that grow; rates need two samples
 * (taskmgr.h explains why). So the previous values are kept, and each new
 * sample is compared with them. Each kind keeps its own baseline and its
 * own time stamp: if one call fails for a while, the others carry on, and
 * when it works again its next rate covers the real time since its last
 * good sample.
 *
 * Nothing here allocates memory: every buffer is a static array sized by
 * the kernel's limits, so sampling can't fail for lack of memory in this
 * program - only the kernel's answer can be an error, which is recorded
 * for the window to show while the old numbers stay up.
 */
#include "taskmgr.h"

/* The raw answers (static: 32 KiB is too much for the stack). */
static struct process_entry raw_list[PROCESS_LIST_MAX];
static struct cpu_stats     raw_cpus[CPU_STATS_MAX];
static struct disk_io       raw_disks[DISK_MAX];
static struct disk_info     raw_disk_info[DISK_MAX];
static struct disk_layout   raw_layout;             /* ~15 KiB, one at a time */
static struct net_adapter_info raw_adapters[NET_ADAPTERS_MAX];

/* When each kind was last read successfully (0 = never). */
static uint64_t list_ms, cpus_ms, sched_ms, disks_ms, net_ms, audio_ms;

uint64_t speed_interval_ms(enum speed speed)
{
    switch (speed) {
    case SPEED_FAST:   return 500;
    case SPEED_NORMAL: return 1000;
    case SPEED_SLOW:   return 4000;
    case SPEED_PAUSED:
    case SPEED_COUNT:  break;
    }
    return 0;
}

/* -------------------------------------------- the time-stamp counter -- */

/*
 * RDTSC: the processor counts its clock cycles (on every CPU made in the
 * last 15 years at a constant rate, whatever power-saving does). Two
 * readings a known time apart give its speed in MHz, and once that is
 * known the counter is a microsecond clock - finer than SYS_UPTIME's
 * milliseconds, for timing how long a sample or a redraw takes.
 */
static inline uint64_t rdtsc(void)
{
    uint32_t low, high;
    __asm__ volatile ("rdtsc" : "=a"(low), "=d"(high));
    return (uint64_t)high << 32 | low;
}

static uint64_t tsc_per_us;             /* 0: not measured yet           */
static uint64_t tsc_mark, tsc_mark_ms;  /* the reading of the last sample */

uint64_t monitor_micros(void)
{
    return tsc_per_us > 0 ? rdtsc() / tsc_per_us : 0;
}

static void measure_speed(struct monitor *m, uint64_t now)
{
    uint64_t tsc = rdtsc();
    /* Over at least 200 ms: the millisecond clock's rounding is then
     * below half a percent. */
    if (tsc_mark_ms != 0 && now >= tsc_mark_ms + 200 && tsc > tsc_mark) {
        uint64_t mhz = (tsc - tsc_mark) / ((now - tsc_mark_ms) * 1000);
        if (mhz > 0 && mhz < 100000) {      /* sane: 1 MHz .. 100 GHz */
            m->cpu_mhz = (uint32_t)mhz;
            /* The microsecond clock keeps its first calibration: the
             * counter's reading is huge, so even a 1 MHz change of the
             * divisor would make "now" jump by many milliseconds, and a
             * duration measured across it would be nonsense. */
            if (tsc_per_us == 0)
                tsc_per_us = mhz;
        }
    }
    tsc_mark = tsc;
    tsc_mark_ms = now;
}

/* ----------------------------------------------------------------- CPUID -- */

static void cpuid(uint32_t leaf, uint32_t out[4])
{
    __asm__ volatile ("cpuid" : "=a"(out[0]), "=b"(out[1]), "=c"(out[2]), "=d"(out[3])
                      : "a"(leaf), "c"(0));
}

void monitor_identify_cpu(struct monitor *m)
{
    uint32_t r[4];
    cpuid(0, r);
    uint32_t max_leaf = r[0];
    memcpy(m->cpu_vendor, &r[1], 4);        /* "Genu" "ineI" "ntel" */
    memcpy(m->cpu_vendor + 4, &r[3], 4);
    memcpy(m->cpu_vendor + 8, &r[2], 4);
    m->cpu_vendor[12] = '\0';
    if (max_leaf >= 1) {
        cpuid(1, r);
        m->cpu_virtual = (r[2] >> 31) & 1;  /* "hypervisor present" */
    }
    if (max_leaf >= 0x16) {
        cpuid(0x16, r);                     /* base frequency, MHz (Intel) */
        m->cpu_base_mhz = r[0] & 0xFFFF;
    }
    /* The brand string: 48 bytes from three extended leaves. */
    m->cpu_brand[0] = '\0';
    cpuid(0x80000000u, r);
    if (r[0] >= 0x80000004u) {
        char brand[49];
        for (uint32_t i = 0; i < 3; i++) {
            cpuid(0x80000002u + i, r);
            memcpy(brand + 16 * i, r, 16);
        }
        brand[48] = '\0';
        const char *start = brand;          /* some pad with spaces in front */
        while (*start == ' ')
            start++;
        strlcpy(m->cpu_brand, start, sizeof m->cpu_brand);
        size_t length = strlen(m->cpu_brand);
        while (length > 0 && m->cpu_brand[length - 1] == ' ')
            m->cpu_brand[--length] = '\0';
    }
}

/* ------------------------------------------------------------ accounts -- */

static struct account_entry accounts[ACCOUNT_LIST_MAX];
static size_t account_count;
#define ACCOUNTS_EVERY 30               /* samples between two reads (below) */
static bool accounts_read_this_sample;
static uint32_t samples_since_accounts;
/* uids the last read didn't name (audit 17 review L-7, K1699): a program
 * of a deleted account, say. Each reads the table again only once, not
 * every sample while it runs; every read clears them. */
#define UNKNOWN_UIDS_MAX 16
static uint32_t unknown_uids[UNKNOWN_UIDS_MAX];
static size_t unknown_uid_count;
static uint32_t account_reads;          /* SYS_ACCOUNT_LIST calls (tests) */

/* The rows point at these names (proc_row.user), so the table is kept a
 * slot per uid: read again, a known uid's name is written in place (a
 * renamed account shows its new name), a new uid takes a free slot, and
 * no slot ever changes to another uid - a row's pointer never names
 * another account. A full table leaves a new uid out ("uid N"). */
static struct account_entry fresh[ACCOUNT_LIST_MAX];

size_t accounts_merge(struct account_entry *table, size_t count, size_t max,
                      struct account_entry *fresh, size_t n)
{
    for (size_t k = 0; k < n; k++) {
        fresh[k].name[sizeof fresh[k].name - 1] = '\0';
        size_t i = 0;
        while (i < count && table[i].uid != fresh[k].uid)
            i++;
        if (i == count) {
            if (count == max)
                continue;
            count++;
        }
        table[i] = fresh[k];
    }
    return count;
}

void monitor_load_accounts(void)
{
    samples_since_accounts = 0;
    unknown_uid_count = 0;
    account_reads++;
    long n = account_list(fresh, ACCOUNT_LIST_MAX);
    size_t count = n > 0 ? (size_t)(n > ACCOUNT_LIST_MAX ? ACCOUNT_LIST_MAX : n) : 0;
    account_count = accounts_merge(accounts, account_count, ACCOUNT_LIST_MAX, fresh, count);
}

/* Accounts come and go while the window is open (audit 17 L3: a new
 * account's programs showed no user; a server makes accounts often). A
 * uid not in the table reads the table again, at most once a sample
 * (sample_programs clears the flag), and every ACCOUNTS_EVERY samples it
 * is read anyway, so a renamed account is not shown by its old name for
 * long. Still unknown: "" (the table shows "uid N", --json ""). */

const char *monitor_user_name(uint32_t uid)
{
    for (int pass = 0; pass < 2; pass++) {
        for (size_t i = 0; i < account_count; i++)
            if (accounts[i].uid == uid)
                return accounts[i].name;
        for (size_t i = 0; i < unknown_uid_count; i++)
            if (unknown_uids[i] == uid)
                return "";              /* not named by the last read */
        if (accounts_read_this_sample)
            break;
        monitor_load_accounts();
        accounts_read_this_sample = true;
    }
    /* Still unknown after this sample's read: not asked again until the
     * next read (a new uid, or ACCOUNTS_EVERY). A full list asks again. */
    if (accounts_read_this_sample && unknown_uid_count < UNKNOWN_UIDS_MAX)
        unknown_uids[unknown_uid_count++] = uid;
    return "";
}

void monitor_accounts_new_sample(void)
{
    accounts_read_this_sample = false;
    if (++samples_since_accounts >= ACCOUNTS_EVERY) {
        monitor_load_accounts();
        accounts_read_this_sample = true;
    }
}

uint32_t monitor_account_reads(void)
{
    return account_reads;
}

/* ----------------------------------------- extra facts, once per pid -- */

/*
 * A program's path and command line never change, so they are asked for
 * once, when its pid first appears, and kept in this table - one slot
 * per program, freed when the program is gone. The rows point into it.
 */
static struct proc_extra extras[PROCESS_LIST_MAX];

/* The kernel's answer about one program: static, 864 bytes, used by one
 * sample at a time. */
static struct process_details details;

/* Keep the path and command line of a STATS_PROCESS answer in e. */
static void keep_details(struct proc_extra *e, const struct process_details *d)
{
    e->known = true;
    /* The kernel terminates its texts; strlcpy stops at the buffer's end
     * all the same, and the sizes are the same. */
    strlcpy(e->path, d->path, sizeof e->path);
    strlcpy(e->command_line, d->command_line, sizeof e->command_line);
}

static void ask_details(struct proc_extra *e)
{
    if (process_details(e->pid, &details) == 0)
        keep_details(e, &details);
    else
        e->known = false;
}

/* The slot for `pid`, asking the kernel if it is new (unless `answer`, a
 * STATS_PROCESS answer for this pid taken this sample, already has it).
 * NULL if the table is full (it can't be: it has a slot for every
 * program there can be). */
static const struct proc_extra *extra_for(int64_t pid, const struct process_details *answer)
{
    struct proc_extra *free_slot = NULL;
    for (size_t i = 0; i < PROCESS_LIST_MAX; i++) {
        if (extras[i].pid == pid) {
            if (!extras[i].known) {         /* the kernel couldn't say: again */
                if (answer != NULL)
                    keep_details(&extras[i], answer);
                else
                    ask_details(&extras[i]);
            }
            return &extras[i];
        }
        if (extras[i].pid == 0 && free_slot == NULL)
            free_slot = &extras[i];
    }
    if (free_slot == NULL)
        return NULL;
    free_slot->pid = pid;
    if (answer != NULL)
        keep_details(free_slot, answer);
    else
        ask_details(free_slot);
    return free_slot;
}

/* A program's traffic counters (K14) and its memory band (K835), when
 * the caller wants them (`io`, `band`). One STATS_PROCESS call for both;
 * its answer also serves extra_for. Returns the answer, or NULL if the
 * kernel said no (the program ended between the two calls, or the call
 * failed): the row then shows no traffic and no band. */
static const struct process_details *sample_details(struct proc_row *r, bool io, bool band)
{
    r->io_known = false;
    r->disk_bytes = r->net_bytes = 0;
    r->band_known = false;
    r->band = 0;
    if (r->finished || process_details(r->pid, &details) != 0 || details.pid != r->pid)
        return NULL;
    if (band) {
        r->band = (uint8_t)band_from_detail_flags(details.flags);
        r->band_known = true;
    }
    if (io && (details.flags & PROCESS_DETAIL_IO_HIDDEN) == 0) {
        r->io_known = true;
        /* Counters of bytes moved: they can't come near 2^63 each, but
         * add with a ceiling all the same rather than wrap. */
        uint64_t disk = details.file_read_bytes + details.file_written_bytes;
        r->disk_bytes = disk < details.file_read_bytes ? UINT64_MAX : disk;
        uint64_t net = details.net_received_bytes + details.net_sent_bytes;
        r->net_bytes = net < details.net_received_bytes ? UINT64_MAX : net;
    }
    return &details;
}

/* Free the slots of programs that are gone (rows are in pid order). */
static void forget_extras(const struct proc_row *rows, size_t count)
{
    for (size_t i = 0; i < PROCESS_LIST_MAX; i++) {
        if (extras[i].pid == 0)
            continue;
        bool present = false;
        size_t lo = 0, hi = count;          /* binary search by pid */
        while (lo < hi) {
            size_t mid = (lo + hi) / 2;
            if (rows[mid].pid == extras[i].pid) {
                present = true;
                break;
            }
            if (rows[mid].pid < extras[i].pid)
                lo = mid + 1;
            else
                hi = mid;
        }
        if (!present)
            extras[i].pid = 0;
    }
}

/* ------------------------------------------------------------ programs -- */

static void sample_programs(struct monitor *m, uint64_t now)
{
    monitor_accounts_new_sample();
    long n = process_list(raw_list, PROCESS_LIST_MAX);
    if (n < 0) {
        m->list_error = (int)n;         /* keep showing the last good list */
        return;
    }
    m->list_error = 0;
    if (n > PROCESS_LIST_MAX)
        n = PROCESS_LIST_MAX;           /* never, but never trust a count */

    /* The current table becomes the baseline for CPU %. */
    bool have_old = list_ms != 0;
    memcpy(m->old_rows, m->rows, m->row_count * sizeof m->rows[0]);
    m->old_count = m->row_count;

    m->running = 0;
    m->threads = 0;
    m->handles = 0;
    for (long i = 0; i < n; i++) {
        const struct process_entry *e = &raw_list[i];
        struct proc_row *r = &m->rows[i];
        r->pid = e->pid;
        r->parent_pid = e->parent_pid;
        /* The kernel terminates names, but a program never relies on
         * another party for that: copy with a guaranteed terminator. */
        memcpy(r->name, e->name, sizeof r->name);
        r->name[sizeof r->name - 1] = '\0';
        r->finished = e->state == PROCESS_ENTRY_FINISHED;
        r->exit_code = e->exit_code;
        r->flags = e->flags;
        r->uid = e->uid;
        r->memory_bytes = e->memory_bytes;
        r->threads = e->threads;
        r->handles = e->handles;
        r->cpu_time_ms = e->cpu_time_ms;
        r->start_ms = e->start_ms;
        r->user = monitor_user_name(e->uid);
        const struct process_details *answer = NULL;
        if (m->want_io || m->want_band) {
            answer = sample_details(r, m->want_io, m->want_band);
        } else {
            r->io_known = false;
            r->band_known = false;
        }
        r->extra = extra_for(e->pid, answer);
        if (!r->finished)
            m->running++;
        m->threads += e->threads;
        m->handles += e->handles;
    }
    m->row_count = (size_t)n;
    m->list_full = n >= PROCESS_LIST_MAX;
    forget_extras(m->rows, m->row_count);

    uint32_t cpus = m->cpu_count > 0 ? (uint32_t)m->cpu_count : 1;
    rows_compute_cpu(m->rows, m->row_count, have_old ? m->old_rows : NULL, m->old_count,
                     have_old ? now - list_ms : 0, cpus);
    rows_compute_io(m->rows, m->row_count, have_old ? m->old_rows : NULL, m->old_count,
                    have_old ? now - list_ms : 0);
    list_ms = now;
}

/* ---------------------------------------------------------- processors -- */

/* Did the set of processors change (one came online)? Then the old
 * counters can't be compared position by position. */
static bool same_processors(const struct monitor *m, size_t count)
{
    if (count != m->old_cpu_count)
        return false;
    for (size_t i = 0; i < count; i++)
        if (raw_cpus[i].index != m->old_cpus[i].index)
            return false;
    return true;
}

static void sample_processors(struct monitor *m, uint64_t now)
{
    long n = cpu_stats(raw_cpus, CPU_STATS_MAX);
    if (n <= 0) {
        /* No answer: the graphs keep moving with the last values, so time
         * on the screen stays honest; the window shows the error. */
        m->cpu_error = n < 0 ? (int)n : -EIO;
        if (cpus_ms != 0) {
            for (size_t i = 0; i < m->cpu_count; i++)
                ring_push(&m->cpu_history[i], m->cpu_permille[i]);
            ring_push(&m->total_history, m->total_permille);
        }
        return;
    }
    m->cpu_error = 0;
    size_t count = (size_t)n > CPU_STATS_MAX ? CPU_STATS_MAX : (size_t)n;

    bool comparable = cpus_ms != 0 && same_processors(m, count);
    if (!comparable) {
        /* A new baseline. Nothing to measure yet: no history either, the
         * graphs start filling from the next sample. */
        for (size_t i = 0; i < CPU_STATS_MAX; i++) {
            ring_clear(&m->cpu_history[i]);
            m->cpu_permille[i] = 0;
        }
        ring_clear(&m->total_history);
        m->total_permille = 0;
    } else {
        uint64_t elapsed = now - cpus_ms;
        uint64_t sum_total = 0, sum_idle = 0;
        for (size_t i = 0; i < count; i++) {
            struct cpu_delta d;
            enum cpu_delta_result result = cpu_delta(
                m->old_cpus[i].total_ticks, m->old_cpus[i].idle_ticks,
                raw_cpus[i].total_ticks, raw_cpus[i].idle_ticks,
                cpu_max_ticks(elapsed, raw_cpus[i].ticks_per_second), &d);
            if (result == CPU_DELTA_OK) {
                m->cpu_permille[i] = (uint16_t)cpu_busy_permille(&d);
                sum_total += d.total;
                sum_idle += d.idle;
            }
            /* STALE (its counter didn't move) or RESET (it restarted):
             * no measurement for this processor this time. It keeps its
             * last value on its own graph and is left out of the total,
             * which is then the average of the processors that did report
             * - better than counting a silent processor as 0% or 100%. */
            ring_push(&m->cpu_history[i], m->cpu_permille[i]);
        }
        if (sum_total > 0) {
            struct cpu_delta all = { .total = sum_total, .idle = sum_idle };
            m->total_permille = cpu_busy_permille(&all);
        }
        ring_push(&m->total_history, m->total_permille);
    }
    memcpy(m->old_cpus, raw_cpus, count * sizeof raw_cpus[0]);
    m->old_cpu_count = count;
    memcpy(m->cpus, raw_cpus, count * sizeof raw_cpus[0]);
    m->cpu_count = count;
    cpus_ms = now;
}

/* The kernel's own threads (K145): each one's CPU share, from two samples
 * matched by thread id. An older kernel says -EINVAL: the kernel's line
 * stays one line, as before. */
static struct kernel_thread_entry raw_kthreads[KTHREAD_ROWS_MAX];
static uint64_t kthreads_ms;

static void sample_kernel_threads(struct monitor *m, uint64_t now)
{
    long n = kernel_threads(raw_kthreads, KTHREAD_ROWS_MAX);
    if (n < 0) {
        if (n == -EINVAL)
            m->kthreads_known = false;
        return;                         /* else keep the last rows */
    }
    size_t got = (size_t)n > KTHREAD_ROWS_MAX ? KTHREAD_ROWS_MAX : (size_t)n;
    bool have_old = kthreads_ms != 0 && m->kthreads_known;
    memcpy(m->old_kthreads, m->kthreads, m->kthread_count * sizeof m->kthreads[0]);
    m->old_kthread_count = m->kthread_count;
    m->kthread_count = kthreads_build(raw_kthreads, got, m->kthreads, KTHREAD_ROWS_MAX);
    uint32_t cpus = m->cpu_count > 0 ? (uint32_t)m->cpu_count : 1;
    kthreads_compute_cpu(m->kthreads, m->kthread_count, have_old ? m->old_kthreads : NULL,
                         m->old_kthread_count, have_old ? now - kthreads_ms : 0, cpus);
    m->kthreads_known = true;
    kthreads_ms = now;
}

static void sample_scheduler(struct monitor *m, uint64_t now)
{
    sample_kernel_threads(m, now);
    struct sched_summary s;
    if (stats_sched(&s) < 0)
        return;                         /* keep the last rates */
    if (sched_ms != 0) {
        m->switch_rate = counter_rate(m->sched.context_switches, s.context_switches,
                                      now - sched_ms);
        m->ipi_rate = counter_rate(m->sched.ipis, s.ipis, now - sched_ms);
    }
    m->sched = s;
    sched_ms = now;
}

/* -------------------------------------------------------------- memory -- */

static void sample_memory(struct monitor *m)
{
    struct system_info info;
    int err = system_info(&info);
    if (err < 0) {
        m->system_error = err;
        if (m->samples > 0)
            ring_push(&m->memory_history, m->memory_permille);
        return;
    }
    m->system_error = 0;
    m->system = info;
    /* Available can't exceed managed in a consistent snapshot; if it ever
     * did, show 0 in use rather than a wrapped-around enormous number. */
    m->memory_used = info.ram_managed > info.ram_available
                   ? info.ram_managed - info.ram_available : 0;
    m->memory_permille = info.ram_managed > 0
        ? (uint32_t)(m->memory_used * PERMILLE_MAX / info.ram_managed) : 0;
    ring_push(&m->memory_history, m->memory_permille);
    /* The breakdown: without it the page shows the totals only. */
    m->have_memory_stats = stats_memory(&m->memory) == 0;
}

static void sample_memory_part(struct monitor *m, uint64_t now)
{
    (void)now;
    sample_memory(m);
}

/* --------------------------------------------------------------- disks -- */

static struct disk_row *find_disk(struct monitor *m, const char *name)
{
    for (size_t i = 0; i < m->disk_count; i++)
        if (strcmp(m->disks[i].name, name) == 0)
            return &m->disks[i];
    return NULL;
}

static const char *fs_name(uint32_t fs)
{
    switch (fs) {
    case DISK_FS_FAT32:     return "FAT32";
    case DISK_FS_FAT16:     return "FAT16";
    case DISK_FS_FAT12:     return "FAT12";
    case DISK_FS_NTFS:      return "NTFS";
    case DISK_FS_EXFAT:     return "exFAT";
    case DISK_FS_EXT4:      return "ext4";
    case DISK_FS_BITLOCKER: return "BitLocker";
    case DISK_FS_OTHER:     return "Unknown";
    default:                return "";
    }
}

/* Model, size and volumes of every disk: only when the disk manager's
 * description changed (it is a few KiB per disk, and never changes while
 * nothing happens). */
static void describe_disks(struct monitor *m)
{
    struct disk_status status;
    if (disk_status(&status) < 0 || status.serial == m->disk_serial)
        return;
    long n = disk_list(raw_disk_info, DISK_MAX);
    if (n < 0)
        return;                         /* try again next time */
    if (n > DISK_MAX)
        n = DISK_MAX;
    for (long i = 0; i < n; i++) {
        struct disk_info *info = &raw_disk_info[i];
        info->name[sizeof info->name - 1] = '\0';
        struct disk_row *d = find_disk(m, info->name);
        if (d == NULL)
            continue;
        strlcpy(d->model, info->model, sizeof d->model);
        strlcpy(d->read_only_reason, info->read_only_reason, sizeof d->read_only_reason);
        d->flags = info->flags;
        d->volume_count = 0;
        if (disk_layout(info->name, &raw_layout) < 0)
            continue;
        uint32_t parts = raw_layout.info.partition_count;
        for (uint32_t p = 0; p < parts && p < DISK_PART_MAX &&
                             d->volume_count < VOLUMES_PER_DISK; p++) {
            const struct disk_part *part = &raw_layout.parts[p];
            if (part->flags & DPART_EXTENDED)
                continue;               /* a container, not a volume */
            struct volume_row *v = &d->volumes[d->volume_count++];
            strlcpy(v->device, part->device, sizeof v->device);
            strlcpy(v->mount, part->mount, sizeof v->mount);
            strlcpy(v->label, part->label, sizeof v->label);
            strlcpy(v->kind, fs_name(part->fs), sizeof v->kind);
            v->bytes = part->fs_bytes > 0 ? part->fs_bytes : part->sectors * DISK_SECTOR;
            v->free_known = (part->flags & DPART_FREE_KNOWN) != 0;
            v->free = v->free_known && part->fs_free <= v->bytes ? part->fs_free : 0;
        }
    }
    m->disk_serial = status.serial;
}

static void sample_disks(struct monitor *m, uint64_t now)
{
    long n = disk_io(raw_disks, DISK_MAX);
    if (n < 0) {
        m->disk_error = (int)n;
        return;
    }
    m->disk_error = 0;
    if (n > DISK_MAX)
        n = DISK_MAX;
    uint64_t elapsed = disks_ms != 0 ? now - disks_ms : 0;
    for (size_t i = 0; i < m->disk_count; i++)
        m->disks[i].seen = false;
    bool added = false;
    for (long i = 0; i < n; i++) {
        struct disk_io *io = &raw_disks[i];
        io->name[sizeof io->name - 1] = '\0';
        struct disk_row *d = find_disk(m, io->name);
        if (d == NULL) {
            /* A disk we have not seen: a new baseline, no rate yet. */
            if (m->disk_count == DISK_MAX)
                continue;
            d = &m->disks[m->disk_count++];
            memset(d, 0, sizeof *d);
            strlcpy(d->name, io->name, sizeof d->name);
            d->sectors_read = io->sectors_read;
            d->sectors_written = io->sectors_written;
            added = true;
        } else if (elapsed > 0) {
            d->read_rate = counter_rate(d->sectors_read, io->sectors_read, elapsed) * DISK_SECTOR;
            d->write_rate = counter_rate(d->sectors_written, io->sectors_written, elapsed)
                          * DISK_SECTOR;
            d->have_rate = true;
            ring_push(&d->read_history, d->read_rate);
            ring_push(&d->write_history, d->write_rate);
        }
        d->sectors_read = io->sectors_read;
        d->sectors_written = io->sectors_written;
        d->io_errors = io->io_errors;
        d->sectors = io->sectors;
        d->bus = io->bus;
        if (d->model[0] == '\0')
            d->flags = io->flags;
        d->seen = true;
    }
    /* Disks that went away (a USB stick pulled out): drop them, keeping
     * the order of the others. */
    size_t kept = 0;
    for (size_t i = 0; i < m->disk_count; i++)
        if (m->disks[i].seen) {
            if (kept != i)
                m->disks[kept] = m->disks[i];
            kept++;
        }
    m->disk_count = kept;
    if (added)
        m->disk_serial = 0;             /* describe the new one now */
    describe_disks(m);
    disks_ms = now;
}

/* ------------------------------------------------------------- network -- */

static void sample_network(struct monitor *m, uint64_t now)
{
    if (net_status(&m->net) < 0)
        memset(&m->net, 0, sizeof m->net);
    int n = net_info(raw_adapters, NET_ADAPTERS_MAX);
    if (n < 0) {
        m->net_error = n;
        return;
    }
    m->net_error = 0;
    if (n > NET_ADAPTERS_MAX)
        n = NET_ADAPTERS_MAX;
    uint64_t elapsed = net_ms != 0 ? now - net_ms : 0;
    for (int i = 0; i < n; i++) {
        struct net_adapter_info *info = &raw_adapters[i];
        info->ifname[sizeof info->ifname - 1] = '\0';
        info->name[sizeof info->name - 1] = '\0';
        info->driver[sizeof info->driver - 1] = '\0';
        info->location[sizeof info->location - 1] = '\0';
        struct net_row *a = &m->adapters[i];
        /* The same adapter as last time (same place, same address)? Then
         * its counters continue; otherwise start a new baseline. */
        bool same = (size_t)i < m->adapter_count && a->info.index == info->index &&
                    memcmp(a->info.mac, info->mac, 6) == 0;
        if (!same) {
            memset(a, 0, sizeof *a);
        } else if (elapsed > 0) {
            /* Bytes to BITS: networks are measured in bits per second. */
            a->rx_rate = counter_rate(a->info.rx_bytes, info->rx_bytes, elapsed) * 8;
            a->tx_rate = counter_rate(a->info.tx_bytes, info->tx_bytes, elapsed) * 8;
            a->have_rate = true;
            ring_push(&a->rx_history, a->rx_rate);
            ring_push(&a->tx_history, a->tx_rate);
        }
        a->info = *info;
        a->seen = true;
    }
    m->adapter_count = (size_t)n;
    net_ms = now;
}

/* --------------------------------------------------------------- sound -- */

/*
 * SYS_AUDIO's AUDIO_INFO may wait up to 2 seconds right after boot, while
 * the driver starts the hardware (abi/audio.h). By the time anyone can
 * log in and open the Task Manager that is long over, so asking here
 * never stalls the window in practice.
 */
static void sample_audio(struct monitor *m, uint64_t now)
{
    struct audio_info info;
    if (audio_info(&info) < 0) {
        m->audio_present = false;
        audio_ms = 0;
        return;
    }
    info.name[sizeof info.name - 1] = '\0';
    info.output[sizeof info.output - 1] = '\0';
    if (audio_ms != 0 && m->audio_present) {
        m->audio_rate = counter_rate(m->audio.played_bytes, info.played_bytes, now - audio_ms);
        ring_push(&m->audio_history, m->audio_rate);
    }
    m->audio = info;
    m->audio_present = true;
    audio_ms = now;
}

void monitor_sample(struct monitor *m)
{
    /* Each part is timed (Settings, Diagnostics): if a sample is ever
     * slow, it says which system call to look at. */
    static void (*const parts[SAMPLE_PARTS])(struct monitor *, uint64_t) = {
        sample_processors, sample_scheduler, sample_programs, sample_memory_part,
        sample_disks, sample_network, sample_audio,
    };
    uint64_t start = monitor_micros();
    uint64_t now = uptime_ms();
    /* Processors first: the program table's CPU % divides by their count. */
    uint64_t before = start;
    for (int i = 0; i < SAMPLE_PARTS; i++) {
        parts[i](m, now);
        uint64_t after = monitor_micros();
        m->part_cost_us[i] = before > 0 && after >= before ? after - before : 0;
        before = after;
    }
    measure_speed(m, now);
    m->sample_ms = now;
    m->samples++;
    uint64_t end = monitor_micros();
    m->sample_cost_us = start > 0 && end >= start ? end - start : 0;
}

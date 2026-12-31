/*
 * disk_cmds.c - `disk`: partitions from the console. See disk_cmds.h.
 *
 * WHO DECIDES
 * The shell runs in the kernel, but it changes disks only through the
 * same door as the Disks app: diskman_start() with the shell's account,
 * which refuses everyone but root and checks every job against the disk
 * as it is at that moment (fs/diskman.c, the rules in abi/disk.h). The
 * checks here are for clear words before anything is asked or started -
 * never the protection. A disk the boot options keep read-only
 * (nvme=rw / sata=rw / usbdisk=rw missing) is refused here with the reason, and
 * would be refused by the kernel anyway.
 *
 * CONFIRMING
 * What destroys data (new-table, create, delete, format, merge, repair)
 * first says exactly what will be lost, then asks for the DISK's name
 * typed back, as `format` does. A protected partition (another system's:
 * Windows, EFI, Linux, ...) also needs its own name typed: that is what
 * the kernel itself asks for in the job's `confirm`.
 */
#include "shell/disk_cmds.h"
#include "shell/common.h"
#include "fs/diskman.h"
#include "block/block.h"
#include "abi/disk.h"
#include "proc/cred.h"
#include "sched/thread.h"
#include "mm/kheap.h"
#include "lib/kprintf.h"
#include "lib/string.h"
#include "lib/errno.h"

#define MAX_WORDS      8
#define MIB            2048ull              /* sectors */
#define SETTLE_MS      3000                 /* waiting for a fresh description */
#define POLL_MS        100                  /* following a job */

/* ------------------------------------------------------------ parsing -- */

static const struct {
    const char           *word;
    enum disk_subcommand  sub;
} subcommands[] = {
    { "help", DISK_SUB_HELP },         { "list", DISK_SUB_LIST },
    { "show", DISK_SUB_SHOW },         { "new-table", DISK_SUB_NEW_TABLE },
    { "create", DISK_SUB_CREATE },     { "delete", DISK_SUB_DELETE },
    { "format", DISK_SUB_FORMAT },     { "merge", DISK_SUB_MERGE },
    { "resize", DISK_SUB_RESIZE },     { "label", DISK_SUB_LABEL },
    { "name", DISK_SUB_NAME },         { "type", DISK_SUB_TYPE },
    { "check", DISK_SUB_CHECK },       { "repair", DISK_SUB_REPAIR },
    { "jobs", DISK_SUB_JOBS },         { "cancel", DISK_SUB_CANCEL },
    { "grow", DISK_SUB_GROW },         { "retry", DISK_SUB_RETRY },
    { "discard", DISK_SUB_DISCARD },
};

enum disk_subcommand disk_parse_subcommand(const char *word)
{
    for (size_t i = 0; i < sizeof subcommands / sizeof subcommands[0]; i++)
        if (strcmp(word, subcommands[i].word) == 0)
            return subcommands[i].sub;
    return DISK_SUB_UNKNOWN;
}

bool disk_subcommand_changes(enum disk_subcommand sub)
{
    switch (sub) {
    case DISK_SUB_UNKNOWN: case DISK_SUB_HELP: case DISK_SUB_LIST: case DISK_SUB_SHOW:
    case DISK_SUB_JOBS:
        return false;
    default:
        return true;
    }
}

bool disk_parse_size(const char *text, uint64_t *sectors)
{
    const char *p = text;
    uint64_t whole = 0, frac = 0, frac_div = 1;
    bool digits = false;
    while (*p >= '0' && *p <= '9') {
        if (whole > 100000000ull)
            return false;
        whole = whole * 10 + (uint64_t)(*p++ - '0');
        digits = true;
    }
    if (*p == '.') {
        p++;
        while (*p >= '0' && *p <= '9') {
            if (frac_div < 1000000) {
                frac = frac * 10 + (uint64_t)(*p - '0');
                frac_div *= 10;
            }
            p++;
            digits = true;
        }
    }
    if (!digits)
        return false;
    uint64_t mib_per_unit;
    switch (*p) {
    case '\0':
    case 'm': case 'M': mib_per_unit = 1; break;
    case 'g': case 'G': mib_per_unit = 1024; break;
    case 't': case 'T': mib_per_unit = 1024 * 1024; break;
    default: return false;                  /* K, bytes, words: not whole MiB */
    }
    if (*p != '\0')
        p++;
    if (*p == 'i' || *p == 'I')
        p++;
    if (*p == 'b' || *p == 'B')
        p++;
    if (*p != '\0')
        return false;
    uint64_t mib = whole * mib_per_unit + frac * mib_per_unit / frac_div;
    if (mib == 0 || mib > (1ull << 32))
        return false;
    *sectors = mib * MIB;
    return true;
}

bool disk_split_part(const char *device, char *disk, size_t size, uint32_t *number)
{
    size_t n = strlen(device);
    size_t i = n;
    while (i > 0 && device[i - 1] >= '0' && device[i - 1] <= '9')
        i--;
    /* digits at the end, a 'p' before them, a disk name before that */
    if (i == n || n - i > 4 || i < 2 || device[i - 1] != 'p' || i - 1 >= size)
        return false;
    uint32_t value = 0;
    for (size_t k = i; k < n; k++)
        value = value * 10 + (uint32_t)(device[k] - '0');
    if (value == 0)
        return false;
    memcpy(disk, device, i - 1);
    disk[i - 1] = '\0';
    *number = value;
    return true;
}

static bool same_word(const char *a, const char *b)
{
    for (; *a && *b; a++, b++) {
        char x = *a >= 'A' && *a <= 'Z' ? (char)(*a + 32) : *a;
        char y = *b >= 'A' && *b <= 'Z' ? (char)(*b + 32) : *b;
        if (x != y)
            return false;
    }
    return *a == *b;
}

static int hex_digit(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

bool disk_parse_type(const char *word, bool gpt, uint32_t *mbr_type, uint8_t guid[16])
{
    static const uint8_t basic[16] = DISK_GUID_BASIC_DATA;
    static const uint8_t linux_data[16] = DISK_GUID_LINUX_DATA;
    static const uint8_t efi[16] = DISK_GUID_EFI_SYSTEM;
    const uint8_t *g = NULL;
    uint32_t byte = 0;
    if (same_word(word, "basic") || same_word(word, "data") || same_word(word, "fat32")) {
        g = basic;
        byte = DISK_MBR_FAT32;
    } else if (same_word(word, "linux")) {
        g = linux_data;
        byte = DISK_MBR_LINUX;
    } else if (same_word(word, "efi")) {
        g = efi;
        byte = DISK_MBR_EFI;
    } else if (same_word(word, "ntfs") || same_word(word, "exfat")) {
        byte = DISK_MBR_NTFS_EXFAT;         /* GPT: that is "basic" */
    } else if (word[0] == '0' && (word[1] == 'x' || word[1] == 'X') && word[2] != '\0' &&
               strlen(word) <= 4) {
        for (const char *p = word + 2; *p; p++) {
            int d = hex_digit(*p);
            if (d < 0)
                return false;
            byte = byte * 16 + (uint32_t)d;
        }
        if (byte == 0 || byte == 0x05 || byte == 0x0F || byte == 0x85 || byte == 0xEE)
            return false;                   /* empty, extended, GPT protective */
    } else {
        return false;
    }
    if (gpt) {
        if (g == NULL)
            return false;
        memcpy(guid, g, 16);
    } else {
        *mbr_type = byte;
    }
    return true;
}

/* -------------------------------------------------------------- words -- */

/* "512 MiB", "1.5 GiB" (binary units, like the Disks app). */
static void size_words(uint64_t bytes, char *out, size_t size)
{
    static const char *const units[] = { "bytes", "KiB", "MiB", "GiB", "TiB" };
    int u = 0;
    uint64_t whole = bytes, tenths = 0;
    while (whole >= 1024 && u < 4) {
        tenths = (whole % 1024) * 10 / 1024;
        whole /= 1024;
        u++;
    }
    if (u == 0 || whole >= 100 || tenths == 0)
        ksnprintf(out, size, "%lu %s", whole, units[u]);
    else
        ksnprintf(out, size, "%lu.%lu %s", whole, tenths, units[u]);
}

static const char *table_words(uint32_t table)
{
    switch (table) {
    case DISK_TABLE_MBR:   return "MBR";
    case DISK_TABLE_GPT:   return "GPT";
    case DISK_TABLE_WHOLE: return "no table (one volume)";
    case DISK_TABLE_NONE:  return "empty";
    default:               return "unknown contents";
    }
}

static const char *bus_words(uint32_t bus)
{
    switch (bus) {
    case DISK_BUS_SATA:   return "SATA";
    case DISK_BUS_NVME:   return "NVMe";
    case DISK_BUS_USB:    return "USB";
    case DISK_BUS_MEMORY: return "RAM";
    default:              return "disk";
    }
}

static const char *fs_words(uint32_t fs)
{
    switch (fs) {
    case DISK_FS_FAT32:     return "FAT32";
    case DISK_FS_FAT16:     return "FAT16";
    case DISK_FS_FAT12:     return "FAT12";
    case DISK_FS_NTFS:      return "NTFS";
    case DISK_FS_EXFAT:     return "exFAT";
    case DISK_FS_EXT4:      return "ext4";
    case DISK_FS_BITLOCKER: return "BitLocker";
    case DISK_FS_OTHER:     return "unknown";
    default:                return "-";
    }
}

static const char *op_words(uint32_t op)
{
    switch (op) {
    case DISK_OP_NEW_TABLE:    return "new table";
    case DISK_OP_CREATE:       return "create";
    case DISK_OP_DELETE:       return "delete";
    case DISK_OP_FORMAT:       return "format";
    case DISK_OP_SET:          return "change";
    case DISK_OP_RESIZE:       return "resize";
    case DISK_OP_MERGE:        return "merge";
    case DISK_OP_CHECK:        return "check";
    case DISK_OP_MOUNT:        return "mount";
    case DISK_OP_UNMOUNT:      return "unmount";
    case DISK_OP_REPAIR_TABLE: return "repair table";
    case DISK_OP_RETRY_WRITES: return "retry writes";
    case DISK_OP_DISCARD_WRITES: return "discard unwritten data";
    default:                   return "?";
    }
}

static const char *state_words(uint32_t state)
{
    switch (state) {
    case DISK_JOB_QUEUED:    return "waiting";
    case DISK_JOB_RUNNING:   return "running";
    case DISK_JOB_DONE:      return "done";
    case DISK_JOB_FAILED:    return "failed";
    case DISK_JOB_CANCELLED: return "cancelled";
    default:                 return "?";
    }
}

/* "usb0p1 (300 MiB, FAT32 "DATA", 12 MiB used)" */
static void part_words(const struct disk_part *p, char *out, size_t size)
{
    char total[24], used[48] = "", label[48] = "";
    size_words(p->sectors * DISK_SECTOR, total, sizeof total);
    if ((p->flags & DPART_FREE_KNOWN) && p->fs_bytes >= p->fs_free) {
        char amount[24];
        size_words(p->fs_bytes - p->fs_free, amount, sizeof amount);
        ksnprintf(used, sizeof used, ", %s used", amount);
    }
    if (p->label[0] != '\0')
        ksnprintf(label, sizeof label, " \"%s\"", p->label);
    ksnprintf(out, size, "%s (%s, %s%s%s)", p->device[0] ? p->device : "the partition", total,
              p->fs == DISK_FS_NONE ? "no file system" : fs_words(p->fs), label, used);
}

/* ------------------------------------------------------ the description -- */

/*
 * A description, and which disk it describes: the device's plug number
 * (block.h; new at every block_register). The job is bound to it
 * (diskman_start_on), so a stick unplugged while the question is on the
 * screen and another put in under the same name is never written (audit
 * 13). `l` is first: a struct disk_layout * of one is this struct's.
 */
struct seen_layout {
    struct disk_layout l;
    uint64_t           plug;
};

static uint64_t plug_of(const char *disk)
{
    struct block_device *dev = block_get(disk);
    uint64_t plug = dev != NULL ? dev->plug : 0;
    block_put(dev);
    return plug;
}

/* The disk as the disk manager describes it right now (a fresh look),
 * or NULL with the reason said. kfree() it. */
static struct disk_layout *layout_of(const char *disk)
{
    struct seen_layout *seen = kmalloc(sizeof *seen);
    if (seen == NULL) {
        kprintf("disk: out of memory\n");
        return NULL;
    }
    diskman_settle(SETTLE_MS);
    /* The plug before and after: the same, or it changed while we looked. */
    seen->plug = plug_of(disk);
    if (diskman_layout(disk, &seen->l) < 0 || seen->plug == 0) {
        kprintf("disk: there is no disk '%s' ('disk list' shows them)\n", disk);
        kfree(seen);
        return NULL;
    }
    if (plug_of(disk) != seen->plug) {
        kprintf("disk: %s was unplugged and plugged in while it was looked at; try again\n",
                disk);
        kfree(seen);
        return NULL;
    }
    return &seen->l;
}

static uint64_t plug_seen(const struct disk_layout *l)
{
    return ((const struct seen_layout *)l)->plug;
}

/* A partition by its device name ("usb0p2"), or a whole-disk volume by
 * the disk's name; its disk's description in *layout (kfree it). */
static const struct disk_part *find_part(const char *word, struct disk_layout **layout)
{
    char disk[DISK_NAME_MAX];
    uint32_t number = 0;
    bool partition = disk_split_part(word, disk, sizeof disk, &number);
    *layout = layout_of(partition ? disk : word);
    struct disk_layout *l = *layout;
    if (l == NULL)
        return NULL;
    for (uint32_t i = 0; i < l->info.partition_count && i < DISK_PART_MAX; i++) {
        const struct disk_part *p = &l->parts[i];
        bool match = partition ? p->number == number
                               : (p->flags & DPART_WHOLE_DISK) != 0;
        if (match && !(p->flags & DPART_EXTENDED))
            return p;
    }
    if (partition)
        kprintf("disk: %s has no partition %u ('disk show %s' lists them)\n", disk, number,
                disk);
    else
        kprintf("disk: %s is a disk, not a partition; name one like %sp1 ('disk show %s')\n",
                word, word, word);
    kfree(l);
    *layout = NULL;
    return NULL;
}

/* May this disk be written at all? If not, says why. */
static bool writable(const struct disk_layout *l)
{
    const struct disk_info *d = &l->info;
    if (d->flags & DISK_READ_ONLY) {
        kprintf("disk: %s is read-only (%s), so nothing on it can be changed.\n", d->name,
                d->read_only_reason[0] ? d->read_only_reason : "the device");
        return false;
    }
    if (d->flags & DISK_BUSY) {
        kprintf("disk: %s is being changed right now; try again when that is done "
                "('disk jobs').\n", d->name);
        return false;
    }
    struct disk_status status;
    diskman_status(&status);
    if (status.job != 0) {
        kprintf("disk: another disk job (%lu) is still running; 'disk jobs' shows it.\n",
                status.job);
        return false;
    }
    return true;
}

/* Volumes the job will unmount first (all on the disk, or only `only`):
 * said, and the request told it may. */
static void unmount_first(const struct disk_layout *l, const struct disk_part *only,
                          struct disk_request *r)
{
    bool any = false;
    for (uint32_t i = 0; i < l->info.partition_count && i < DISK_PART_MAX; i++) {
        const struct disk_part *p = &l->parts[i];
        if (!(p->flags & DPART_MOUNTED) || (only != NULL && p != only))
            continue;
        kprintf("%s %s (at %s)", any ? "," : "First unmounted:", p->device, p->mount);
        any = true;
    }
    if (any) {
        kprintf(".\n");
        r->flags |= DISK_REQ_UNMOUNT_FIRST;
    }
}

/* The request for one partition, with what we saw of it. */
static struct disk_request request_for(uint32_t op, const struct disk_layout *l,
                                       const struct disk_part *p)
{
    struct disk_request r;
    memset(&r, 0, sizeof r);
    r.op = op;
    strlcpy(r.disk, l->info.name, sizeof r.disk);
    if (p != NULL) {
        r.number = p->number;
        if (!(p->flags & DPART_WHOLE_DISK)) {
            r.expect_start = p->start;
            r.expect_sectors = p->sectors;
        }
    }
    return r;
}

/* ------------------------------------------------------------ asking -- */

/* Ask for `name` to be typed back; true if it was. */
static bool typed_back(const char *question, const char *name)
{
    kprintf("%s (%s) to continue, anything else to cancel: ", question, name);
    char answer[SHELL_LINE_MAX];
    shell_read_line(answer, sizeof answer);
    if (strcmp(answer, name) == 0)
        return true;
    kprintf("Cancelled; nothing was changed.\n");
    return false;
}

/* A protected partition (another system's) needs its own name typed,
 * which goes into the request's `confirm`: what the kernel asks for. */
static bool protected_ok(const struct disk_part *p, struct disk_request *r)
{
    if (!(p->flags & DPART_PROTECTED))
        return true;
    kprintf("%s is protected: it is %s.\n", p->device,
            p->why_protected[0] ? p->why_protected : "another system's");
    if (!typed_back("Type the partition's name", p->device))
        return false;
    strlcpy(r->confirm, p->device, sizeof r->confirm);
    return true;
}

/*
 * The confirmation for a destructive job: the disk's name typed back;
 * for a protected partition (`guarded`, may be NULL) also its own name,
 * which goes into the request's `confirm` as the kernel asks.
 */
static bool confirmed(const struct disk_layout *l, const struct disk_part *guarded,
                      struct disk_request *r)
{
    if (!typed_back("Type the disk's name", l->info.name))
        return false;
    strlcpy(r->confirm, l->info.name, sizeof r->confirm);
    if (guarded != NULL && (guarded->flags & DPART_PROTECTED))
        return protected_ok(guarded, r);
    return true;
}

/* ------------------------------------------------------ running a job -- */

/* The highest job id seen, for `disk jobs` (jobs are the whole system's,
 * not one shell's). */
static uint64_t newest_job;

static void print_job(const struct disk_job *j)
{
    char where[2 * DISK_NAME_MAX + 2];
    ksnprintf(where, sizeof where, "%s%s%s", j->disk, j->device[0] ? " " : "", j->device);
    if (j->state <= DISK_JOB_RUNNING)
        kprintf("  %-4lu %-13s %-22s %-9s %3u%%  %s\n", j->id, op_words(j->op), where,
                state_words(j->state), j->progress / 10, j->phase);
    else
        kprintf("  %-4lu %-13s %-22s %-9s       %s\n", j->id, op_words(j->op), where,
                state_words(j->state), j->message);
}

int disk_cancel_job(uint64_t id)
{
    struct cred me = cred_current();
    if (id == 0) {
        struct disk_status status;
        diskman_status(&status);
        id = status.job;
        if (id == 0) {
            kprintf("No disk job is running.\n");
            return -ENOENT;
        }
    }
    int err = diskman_cancel(id, &me);
    if (err == 0)
        kprintf("Job %lu is being stopped.\n", id);
    else if (err == -EBUSY)
        kprintf("Job %lu is writing to the disk and can't be stopped safely now; it will "
                "finish by itself.\n", id);
    else if (err == -ENOENT)
        kprintf("Job %lu isn't running ('disk jobs' shows the jobs).\n", id);
    else if (err == -EPERM)
        kprintf("disk: only root can stop disk jobs.\n");
    else
        kprintf("disk: job %lu: %s\n", id, error_name(err));
    return err;
}

/* Follow job `id` to its end, a line whenever its phase changes or it
 * gets 20% further. Ctrl+C asks it to stop; one that can't be stopped
 * now is left running in the background, and so is one still stopping
 * at a second Ctrl+C. */
static int follow(uint64_t id)
{
    uint64_t mark = shell_break_mark();
    bool stopping = false;
    char phase[64] = "";
    uint32_t shown = 0;
    struct disk_job job;
    for (;;) {
        if (diskman_job(id, &job) < 0) {
            kprintf("disk: job %lu is no longer known.\n", id);
            return -ENOENT;
        }
        if (job.state >= DISK_JOB_DONE)
            break;
        if (job.state == DISK_JOB_RUNNING && job.phase[0] != '\0' &&
            (strcmp(job.phase, phase) != 0 || job.progress >= shown + 200)) {
            kprintf("  %s... %u%%\n", job.phase, job.progress / 10);
            strlcpy(phase, job.phase, sizeof phase);
            shown = job.progress;
        }
        if (stopping && shell_break_pressed(mark)) {
            /* Ctrl+C again while it stops (audit 13: a job slow to stop
             * held the console): leave it, it ends by itself. */
            kprintf("Job %lu goes on stopping in the background: 'disk jobs' shows it.\n", id);
            return -EINPROGRESS;
        }
        if (!stopping && shell_break_pressed(mark)) {
            int err = disk_cancel_job(id);
            if (err == -EBUSY) {
                kprintf("It goes on in the background: 'disk jobs' shows how far it is.\n");
                return -EINPROGRESS;
            }
            stopping = true;
            mark = shell_break_mark();
        }
        thread_sleep_ms(POLL_MS);
    }
    if (job.state == DISK_JOB_DONE)
        kprintf("%s\n", job.message);
    else if (job.state == DISK_JOB_CANCELLED)
        kprintf("Stopped: %s\n", job.message);
    else
        kprintf("disk: %s\n", job.message[0] ? job.message : error_name(job.result));
    return job.state == DISK_JOB_DONE ? 0 : job.state == DISK_JOB_CANCELLED ? -EINTR
         : job.result < 0 ? job.result : -EIO;
}

/* Hand the job to the disk manager as this shell's account, for the disk
 * `l` described (its plug), and follow it. */
static int start(struct disk_request *r, const struct disk_layout *l)
{
    struct cred me = cred_current();
    uint64_t id = 0;
    char reply[sizeof r->reply];
    int err = diskman_start_on(r, &me, plug_seen(l), &id, reply, sizeof reply);
    if (err < 0) {
        kprintf("disk: %s\n", reply[0] ? reply : error_name(err));
        return err;
    }
    if (id > newest_job)
        newest_job = id;
    return follow(id);
}

/* -------------------------------------------------------- looking -- */

static void show_list(void)
{
    struct disk_info *list = kmalloc(DISK_MAX * sizeof *list);
    if (list == NULL) {
        kprintf("disk: out of memory\n");
        return;
    }
    diskman_settle(SETTLE_MS);
    size_t count = diskman_list(list, DISK_MAX);
    if (count == 0)
        kprintf("No disks found.\n");
    for (size_t i = 0; i < count && i < DISK_MAX; i++) {
        const struct disk_info *d = &list[i];
        char size[24];
        size_words(d->sectors * DISK_SECTOR, size, sizeof size);
        kprintf("  %-8s %-5s %10s  %-22s %s", d->name, bus_words(d->bus), size,
                table_words(d->table), d->model);
        if (d->flags & DISK_SYSTEM)
            kprintf(", holds /home");
        if (d->flags & DISK_BUSY)
            kprintf(", being changed");
        if (d->flags & DISK_READ_ONLY)
            kprintf(", read-only (%s)", d->read_only_reason);
        if (d->flags & DISK_UNWRITTEN) {
            char kept[24];
            size_words(d->unwritten_bytes, kept, sizeof kept);
            kprintf(", %s unwritten", kept);
        }
        if (d->state != DISK_STATE_OK && d->note[0])
            kprintf(", %s", d->note);
        kprintf("\n");
    }
    kfree(list);
}

static void show_gap(const struct disk_gap *g)
{
    char at[24], size[24];
    size_words(g->start * DISK_SECTOR, at, sizeof at);
    size_words(g->sectors * DISK_SECTOR, size, sizeof size);
    kprintf("  %-9s %10s %10s  free space\n", "-", at, size);
}

static void show_disk(const char *name)
{
    struct disk_layout *l = layout_of(name);
    if (l == NULL)
        return;
    const struct disk_info *d = &l->info;
    char size[24];
    size_words(d->sectors * DISK_SECTOR, size, sizeof size);
    kprintf("%s: %s %s, %s, %s", d->name, bus_words(d->bus), d->model, size,
            table_words(d->table));
    if (d->max_entries)
        kprintf(" (%u of %u entries used)", d->used_entries, d->max_entries);
    kprintf(".\n");
    if (d->flags & DISK_READ_ONLY)
        kprintf("Read-only: %s.\n", d->read_only_reason);
    if (d->flags & DISK_UNWRITTEN) {
        char kept[24];
        size_words(d->unwritten_bytes, kept, sizeof kept);
        kprintf("Unwritten data: %s, kept in memory - 'disk retry %s' writes it again, "
                "'disk discard %s' drops it.\n", kept, d->name, d->name);
    }
    if (d->flags & DISK_BUSY)
        kprintf("Being changed right now (what it was before is shown).\n");
    if (d->state != DISK_STATE_OK || d->note[0])
        kprintf("Table: %s.\n", d->note[0] ? d->note : "not healthy");
    if (d->partition_count == 0 && d->gap_count == 0) {
        kprintf("Nothing on it.\n");
        kfree(l);
        return;
    }
    kprintf("  %-9s %10s %10s  %-22s %-10s %s\n", "Device", "Start", "Size", "Type",
            "Volume", "Mounted on");
    uint32_t gi = 0;
    for (uint32_t i = 0; i < d->partition_count && i < DISK_PART_MAX; i++) {
        const struct disk_part *p = &l->parts[i];
        for (; gi < d->gap_count && gi < DISK_GAP_MAX && l->gaps[gi].start < p->start; gi++)
            show_gap(&l->gaps[gi]);
        char at[24], psize[24], volume[40];
        size_words(p->start * DISK_SECTOR, at, sizeof at);
        size_words(p->sectors * DISK_SECTOR, psize, sizeof psize);
        ksnprintf(volume, sizeof volume, "%s%s%s%s", fs_words(p->fs), p->label[0] ? " \"" : "",
                  p->label, p->label[0] ? "\"" : "");
        kprintf("  %-9s %10s %10s  %-22s %-10s %s\n",
                p->device[0] ? p->device : "?", at, psize,
                p->type_name[0] ? p->type_name : "unknown", volume, p->mount[0] ? p->mount : "-");
        if (p->name[0])
            kprintf("            name \"%s\"\n", p->name);
        if (p->flags & DPART_PROTECTED)
            kprintf("            protected: %s\n", p->why_protected);
        if (p->flags & (DPART_LOGICAL | DPART_EXTENDED))
            kprintf("            %s\n", p->flags & DPART_LOGICAL ? "logical (only shown)"
                                                                 : "extended (holds others)");
        if (p->flags & DPART_FS_DIRTY)
            kprintf("            not unmounted cleanly: 'disk check %s repair'\n", p->device);
    }
    for (; gi < d->gap_count && gi < DISK_GAP_MAX; gi++)
        show_gap(&l->gaps[gi]);
    kfree(l);
}

static void show_jobs(void)
{
    struct disk_status status;
    diskman_status(&status);
    if (status.job > newest_job)
        newest_job = status.job;
    /* Jobs the Disks app started after the last we saw: look further. */
    struct disk_job job;
    for (uint64_t id = newest_job + 1; id < newest_job + 4096; id++)
        if (diskman_job(id, &job) == 0)
            newest_job = id;
        else if (newest_job != 0)
            break;
    bool any = false;
    uint64_t first = newest_job > 16 ? newest_job - 15 : 1;
    for (uint64_t id = first; id <= newest_job && newest_job != 0; id++) {
        if (diskman_job(id, &job) < 0)
            continue;
        if (!any)
            kprintf("  %-4s %-13s %-22s %-9s %4s  %s\n", "Job", "What", "Disk", "State", "",
                    "Now / outcome");
        any = true;
        print_job(&job);
    }
    if (!any)
        kprintf("No disk jobs since the computer started.\n");
}

/* ------------------------------------------------------- the changes -- */

static void say_what_is_lost(const struct disk_layout *l);

static void do_new_table(const char *name, const char *kind)
{
    uint32_t table = same_word(kind, "gpt") ? DISK_TABLE_GPT
                   : same_word(kind, "mbr") ? DISK_TABLE_MBR : DISK_TABLE_NONE;
    if (table == DISK_TABLE_NONE) {
        kprintf("disk: a new table is gpt or mbr ('disk new-table %s gpt')\n", name);
        return;
    }
    struct disk_layout *l = layout_of(name);
    if (l == NULL || !writable(l)) {
        kfree(l);
        return;
    }
    say_what_is_lost(l);
    struct disk_request r = request_for(DISK_OP_NEW_TABLE, l, NULL);
    r.table = table;
    unmount_first(l, NULL, &r);
    if (confirmed(l, NULL, &r))
        start(&r, l);
    kfree(l);
}

/* What a new table on `l`'s disk erases, said. */
static void say_what_is_lost(const struct disk_layout *l)
{
    const struct disk_info *d = &l->info;
    char size[24];
    size_words(d->sectors * DISK_SECTOR, size, sizeof size);
    uint32_t parts = 0;
    for (uint32_t i = 0; i < d->partition_count && i < DISK_PART_MAX; i++)
        if (!(l->parts[i].flags & DPART_EXTENDED))
            parts++;
    if (d->table == DISK_TABLE_NONE)
        kprintf("%s (%s, %s) is empty; nothing is lost.\n", d->name, size, d->model);
    else if (d->table == DISK_TABLE_WHOLE || parts == 0)
        kprintf("This ERASES EVERYTHING on %s (%s, %s): %s.\n", d->name, size, d->model,
                d->table == DISK_TABLE_WHOLE ? "the volume on the whole disk is lost"
                                             : "its partition table is replaced");
    else
        kprintf("This ERASES EVERYTHING on %s (%s, %s): all %u partition%s and their "
                "files.\n", d->name, size, d->model, parts, parts == 1 ? "" : "s");
    for (uint32_t i = 0; i < d->partition_count && i < DISK_PART_MAX; i++) {
        char what[160];
        part_words(&l->parts[i], what, sizeof what);
        if (!(l->parts[i].flags & DPART_EXTENDED))
            kprintf("  lost: %s%s%s\n", what, l->parts[i].flags & DPART_PROTECTED ? ", " : "",
                    l->parts[i].flags & DPART_PROTECTED ? l->parts[i].why_protected : "");
    }
}

static void do_create(const char *name, const char *size_word, const char *kind,
                      const char *label)
{
    bool all = same_word(size_word, "all");
    uint64_t sectors = 0;
    if (!all && !disk_parse_size(size_word, &sectors)) {
        kprintf("disk: '%s' isn't a size; say e.g. 512M, 2G or all\n", size_word);
        return;
    }
    struct disk_layout *l = layout_of(name);
    if (l == NULL || !writable(l)) {
        kfree(l);
        return;
    }
    const struct disk_info *d = &l->info;
    if (d->table != DISK_TABLE_GPT && d->table != DISK_TABLE_MBR) {
        kprintf("disk: %s has no partition table; make one first: 'disk new-table %s gpt'\n",
                d->name, d->name);
    } else if (!(d->flags & DISK_EDITABLE)) {
        kprintf("disk: the partition table of %s can't be changed: %s\n", d->name,
                d->note[0] ? d->note : "it is damaged");
    } else if (d->flags & DISK_TABLE_FULL) {
        kprintf("disk: the partition table of %s is full%s\n", d->name,
                d->table == DISK_TABLE_MBR ? " (an MBR holds 4 partitions)" : "");
    } else {
        /* The first free space it fits in ("all": the biggest). */
        const struct disk_gap *gap = NULL;
        uint64_t biggest = 0;
        for (uint32_t i = 0; i < d->gap_count && i < DISK_GAP_MAX; i++) {
            uint64_t room = l->gaps[i].sectors / MIB * MIB;
            if (all ? room > biggest : (room >= sectors && gap == NULL))
                gap = &l->gaps[i];
            if (room > biggest)
                biggest = room;
        }
        if (all)
            sectors = biggest;
        if (gap == NULL || sectors == 0) {
            char want[24], most[24];
            size_words(sectors * DISK_SECTOR, want, sizeof want);
            size_words(biggest * DISK_SECTOR, most, sizeof most);
            if (all || biggest == 0)
                kprintf("disk: %s has no free space left\n", d->name);
            else
                kprintf("disk: %s has no free space of %s (the most in one place is %s)\n",
                        d->name, want, most);
        } else {
            struct disk_request r = request_for(DISK_OP_CREATE, l, NULL);
            r.start = gap->start;
            r.sectors = sectors;
            bool format = kind == NULL || same_word(kind, "fat32");
            if (kind != NULL && !format && !same_word(kind, "raw")) {
                label = kind;               /* 'disk create usb0 1G PHOTOS' */
                format = true;
            }
            if (format) {
                r.flags |= DISK_REQ_FORMAT | DISK_REQ_MOUNT;
                strlcpy(r.label, label != NULL ? label : "DATA", sizeof r.label);
                if (label != NULL && strlen(label) >= sizeof r.label) {
                    kprintf("disk: a FAT32 label has at most 11 characters\n");
                    kfree(l);
                    return;
                }
            }
            char want[24], at[24];
            size_words(sectors * DISK_SECTOR, want, sizeof want);
            size_words(gap->start * DISK_SECTOR, at, sizeof at);
            kprintf("This creates a %s partition on %s (%s), in the free space at %s%s%s%s. "
                    "Nothing else on the disk changes.\n", want, d->name, d->model, at,
                    format ? ", formatted FAT32 as \"" : ", not formatted",
                    format ? r.label : "", format ? "\"" : "");
            unmount_first(l, NULL, &r);
            if (confirmed(l, NULL, &r))
                start(&r, l);
        }
    }
    kfree(l);
}

static void do_delete(const char *word)
{
    struct disk_layout *l;
    const struct disk_part *p = find_part(word, &l);
    if (p == NULL || !writable(l)) {
        kfree(l);
        return;
    }
    if (p->flags & DPART_WHOLE_DISK) {
        kprintf("disk: %s holds one volume on the whole disk, not a partition; "
                "'disk new-table %s gpt' erases it\n", word, l->info.name);
        kfree(l);
        return;
    }
    char what[160];
    part_words(p, what, sizeof what);
    kprintf("%s will be deleted. Everything on it is lost.\n", what);
    struct disk_request r = request_for(DISK_OP_DELETE, l, p);
    unmount_first(l, NULL, &r);
    if (confirmed(l, p, &r))
        start(&r, l);
    kfree(l);
}

static void do_format(const char *word, const char *label)
{
    struct disk_layout *l;
    const struct disk_part *p = find_part(word, &l);
    if (p == NULL || !writable(l)) {
        kfree(l);
        return;
    }
    struct disk_request r = request_for(DISK_OP_FORMAT, l, p);
    const char *chosen = label != NULL ? label : p->label[0] ? p->label : "DATA";
    if (strlen(chosen) >= sizeof r.label) {
        kprintf("disk: a FAT32 label has at most 11 characters\n");
        kfree(l);
        return;
    }
    strlcpy(r.label, chosen, sizeof r.label);
    r.flags |= DISK_REQ_MOUNT;
    char what[160];
    part_words(p, what, sizeof what);
    kprintf("Everything on %s will be erased; it becomes an empty FAT32 volume \"%s\".\n",
            what, r.label);
    unmount_first(l, p, &r);
    if (confirmed(l, p, &r))
        start(&r, l);
    kfree(l);
}

static void do_merge(const char *first, const char *second)
{
    struct disk_layout *l, *l2;
    const struct disk_part *b = find_part(second, &l2);
    if (b == NULL)
        return;
    const struct disk_part *a = find_part(first, &l);
    if (a == NULL) {
        kfree(l2);
        return;
    }
    if (strcmp(l->info.name, l2->info.name) != 0) {
        kprintf("disk: %s and %s are on different disks\n", first, second);
    } else if (a == NULL || b->number == a->number) {
        kprintf("disk: merging needs two different partitions\n");
    } else if ((a->flags & DPART_PROTECTED) && (b->flags & DPART_PROTECTED)) {
        kprintf("disk: %s and %s are both protected (another system's); they can't be "
                "merged\n", first, second);
    } else if (writable(l)) {
        /* b is looked up again in l: the same description as a. */
        const struct disk_part *gone = NULL;
        for (uint32_t i = 0; i < l->info.partition_count && i < DISK_PART_MAX; i++)
            if (l->parts[i].number == b->number)
                gone = &l->parts[i];
        char what[160];
        part_words(gone != NULL ? gone : b, what, sizeof what);
        kprintf("%s will be deleted, everything on it lost; %s grows into its space and "
                "keeps its files.\n", what, a->device);
        struct disk_request r = request_for(DISK_OP_MERGE, l, a);
        r.number2 = b->number;
        unmount_first(l, NULL, &r);
        if (confirmed(l, (b->flags & DPART_PROTECTED) ? b : a, &r))
            start(&r, l);
    }
    kfree(l);
    kfree(l2);
}

static void do_resize(const char *word, const char *size_word)
{
    uint64_t sectors;
    if (!disk_parse_size(size_word, &sectors)) {
        kprintf("disk: '%s' isn't a size; say e.g. 512M or 2G\n", size_word);
        return;
    }
    struct disk_layout *l;
    const struct disk_part *p = find_part(word, &l);
    if (p == NULL || !writable(l)) {
        kfree(l);
        return;
    }
    if (sectors == p->sectors) {
        kprintf("%s has that size already; nothing to do.\n", p->device);
        kfree(l);
        return;
    }
    char now[24], want[24];
    size_words(p->sectors * DISK_SECTOR, now, sizeof now);
    size_words(sectors * DISK_SECTOR, want, sizeof want);
    kprintf("%s goes from %s to %s and keeps its files: it only grows into free space "
            "right after it, or shrinks where nothing is stored.\n", p->device, now, want);
    struct disk_request r = request_for(DISK_OP_RESIZE, l, p);
    r.sectors = sectors;
    unmount_first(l, NULL, &r);
    if (protected_ok(p, &r))
        start(&r, l);
    kfree(l);
}

/* `disk grow PART`: the ext4 volume on it grows to fill the partition
 * (after the partition was made bigger elsewhere, or growing it failed). */
static void do_grow(const char *word)
{
    struct disk_layout *l;
    const struct disk_part *p = find_part(word, &l);
    if (p == NULL || !writable(l)) {
        kfree(l);
        return;
    }
    char part[24], now[24];
    size_words(p->sectors * DISK_SECTOR, part, sizeof part);
    size_words(p->fs_bytes, now, sizeof now);
    if (p->fs != DISK_FS_EXT4) {
        kprintf("disk: 'disk grow' is for ext4 volumes; %s holds %s. To make a FAT32 "
                "partition bigger, use 'disk resize %s SIZE'.\n", p->device,
                p->fs == DISK_FS_FAT32 ? "FAT32" : "no ext4", p->device);
    } else if (p->fs_bytes != 0 && p->fs_bytes / DISK_SECTOR >= p->sectors) {
        kprintf("The ext4 volume on %s already fills its partition (%s); nothing to do.\n",
                p->device, part);
    } else {
        if (p->fs_bytes != 0)
            kprintf("The ext4 volume on %s (%s) grows to fill its partition (%s) and keeps "
                    "its files.\n", p->device, now, part);
        else
            kprintf("The ext4 volume on %s grows to fill its partition (%s) and keeps its "
                    "files.\n", p->device, part);
        struct disk_request r = request_for(DISK_OP_RESIZE, l, p);
        r.sectors = p->sectors;
        unmount_first(l, NULL, &r);
        if (protected_ok(p, &r))
            start(&r, l);
    }
    kfree(l);
}

/* label / name / type: one property of a partition. */
static void do_set(enum disk_subcommand sub, const char *word, const char *value)
{
    struct disk_layout *l;
    const struct disk_part *p = find_part(word, &l);
    if (p == NULL || !writable(l)) {
        kfree(l);
        return;
    }
    bool gpt = l->info.table == DISK_TABLE_GPT;
    struct disk_request r = request_for(DISK_OP_SET, l, p);
    bool ok = true;
    if (sub == DISK_SUB_LABEL) {
        r.flags |= DISK_REQ_SET_LABEL;
        ok = strlen(value) < sizeof r.label;
        if (!ok)
            kprintf("disk: a FAT32 label has at most 11 characters\n");
        strlcpy(r.label, value, sizeof r.label);
    } else if (sub == DISK_SUB_NAME) {
        r.flags |= DISK_REQ_SET_NAME;
        ok = gpt && strlen(value) <= 36;
        if (!ok)
            kprintf(gpt ? "disk: a partition name has at most 36 characters\n"
                        : "disk: only GPT partitions have names\n");
        strlcpy(r.name, value, sizeof r.name);
    } else {
        r.flags |= DISK_REQ_SET_TYPE;
        ok = disk_parse_type(value, gpt, &r.mbr_type, r.type_guid);
        if (!ok)
            kprintf("disk: '%s' isn't a partition type for %s; say basic, linux, efi%s\n",
                    value, gpt ? "a GPT" : "an MBR", gpt ? "" : ", ntfs or 0xNN");
    }
    if (ok) {
        /* The table changes with the whole disk unmounted; a label only
         * needs its own volume unmounted. */
        unmount_first(l, sub == DISK_SUB_LABEL ? p : NULL, &r);
        if (sub != DISK_SUB_TYPE || protected_ok(p, &r))
            start(&r, l);
    }
    kfree(l);
}

static void do_check(const char *word, bool repair)
{
    struct disk_layout *l;
    const struct disk_part *p = find_part(word, &l);
    if (p == NULL || (repair && !writable(l))) {
        kfree(l);
        return;
    }
    struct disk_request r = request_for(DISK_OP_CHECK, l, p);
    if (repair) {
        r.flags |= DISK_REQ_REPAIR;
        kprintf("Lost space on %s is freed and broken files are cut where they break; what "
                "was beyond the break is lost.\n", p->device);
        if (!protected_ok(p, &r)) {
            kfree(l);
            return;
        }
    }
    start(&r, l);
    kfree(l);
}

static void do_repair_table(const char *name)
{
    struct disk_layout *l = layout_of(name);
    if (l == NULL || !writable(l)) {
        kfree(l);
        return;
    }
    const struct disk_info *d = &l->info;
    if (d->table != DISK_TABLE_GPT ||
        (d->state != DISK_STATE_PRIMARY_BAD && d->state != DISK_STATE_BACKUP_BAD)) {
        kprintf("disk: %s needs no repair: only a GPT with one damaged copy is repaired "
                "this way%s%s\n", d->name, d->note[0] ? " (it says: " : "", d->note[0] ?
                d->note : "");
        if (d->note[0])
            kprintf(")\n");
        kfree(l);
        return;
    }
    kprintf("%s. The good copy of the GPT of %s is written over the damaged one; no "
            "partition changes.\n", d->note, d->name);
    struct disk_request r = request_for(DISK_OP_REPAIR_TABLE, l, NULL);
    unmount_first(l, NULL, &r);
    if (confirmed(l, NULL, &r))
        start(&r, l);
    kfree(l);
}

/*
 * The data a failing disk refused, kept in memory (block.h, WHEN WRITES
 * FAIL): write it once more, or drop it. Dropping destroys data, so the
 * disk's name is typed back first (and goes to the kernel as `confirm`).
 */
static void do_unwritten(const char *name, bool retry)
{
    struct disk_layout *l = layout_of(name);
    if (l == NULL)
        return;
    const struct disk_info *d = &l->info;
    if (!(d->flags & DISK_UNWRITTEN)) {
        kprintf("%s has no unwritten data.\n", d->name);
        kfree(l);
        return;
    }
    char kept[24];
    size_words(d->unwritten_bytes, kept, sizeof kept);
    struct disk_request r = request_for(retry ? DISK_OP_RETRY_WRITES : DISK_OP_DISCARD_WRITES,
                                        l, NULL);
    if (!retry) {
        kprintf("%s of data written to %s could not be written and is kept in memory. "
                "Discarding it loses it for good: files saved there may be incomplete.\n",
                kept, d->name);
        if (!typed_back("Type the disk's name", d->name)) {
            kfree(l);
            return;
        }
        strlcpy(r.confirm, d->name, sizeof r.confirm);
    } else {
        kprintf("Writing %s of unwritten data to %s again.\n", kept, d->name);
    }
    start(&r, l);
    kfree(l);
}

/* ------------------------------------------------------------ format -- */

/* The new partition `format DISK` made: number 1, as the job's layout
 * shows it (NULL with the reason said). */
static const struct disk_part *first_part(const struct disk_layout *l)
{
    for (uint32_t i = 0; i < l->info.partition_count && i < DISK_PART_MAX; i++)
        if (l->parts[i].number == 1)
            return &l->parts[i];
    kprintf("format: the new partition of %s didn't appear\n", l->info.name);
    return NULL;
}

void disk_format_device(const char *word, const char *label, bool ext4)
{
    const char *fs = ext4 ? "ext4" : "FAT32";
    if (label == NULL)
        label = "KOVALEN";
    struct disk_request r;
    if (strlen(label) >= sizeof r.label) {
        kprintf("format: a label has at most %u characters\n", (unsigned)sizeof r.label - 1);
        return;
    }
    char disk[DISK_NAME_MAX];
    uint32_t number = 0;
    if (disk_split_part(word, disk, sizeof disk, &number)) {
        /* A partition: formatted as it is (`disk format`, with ext4). */
        struct disk_layout *l;
        const struct disk_part *p = find_part(word, &l);
        if (p == NULL || !writable(l)) {
            kfree(l);
            return;
        }
        r = request_for(DISK_OP_FORMAT, l, p);
        strlcpy(r.label, label, sizeof r.label);
        r.flags |= DISK_REQ_MOUNT | (ext4 ? DISK_REQ_EXT4 : 0);
        char what[160];
        part_words(p, what, sizeof what);
        kprintf("This ERASES EVERYTHING on %s; it becomes an empty %s volume \"%s\".\n", what,
                fs, r.label);
        unmount_first(l, p, &r);
        if (confirmed(l, p, &r))
            start(&r, l);
        kfree(l);
        return;
    }
    /* A whole disk: a new table with one partition over all of it, as
     * Windows does - two jobs, both bound to this very disk. */
    struct disk_layout *l = layout_of(word);
    if (l == NULL || !writable(l)) {
        kfree(l);
        return;
    }
    say_what_is_lost(l);
    kprintf("It gets one partition over the whole disk, an empty %s volume \"%s\".\n", fs,
            label);
    r = request_for(DISK_OP_NEW_TABLE, l, NULL);
    /* MBR (what most other systems read) unless the disk is past the 2 TiB
     * an MBR can describe. */
    r.table = l->info.sectors * DISK_SECTOR > (2ull << 40) ? DISK_TABLE_GPT : DISK_TABLE_MBR;
    unmount_first(l, NULL, &r);
    if (!confirmed(l, NULL, &r) || start(&r, l) < 0) {
        kfree(l);
        return;
    }
    uint64_t plug = plug_seen(l);
    kfree(l);
    l = layout_of(word);
    if (l == NULL)
        return;
    if (plug_seen(l) != plug) {
        kprintf("format: %s is another disk now; nothing more was done\n", word);
        kfree(l);
        return;
    }
    /* The biggest free space, in whole MiB (do_create's "all"). */
    const struct disk_gap *gap = NULL;
    for (uint32_t i = 0; i < l->info.gap_count && i < DISK_GAP_MAX; i++)
        if (gap == NULL || l->gaps[i].sectors > gap->sectors)
            gap = &l->gaps[i];
    uint64_t sectors = gap != NULL ? gap->sectors / MIB * MIB : 0;
    if (sectors == 0) {
        kprintf("format: %s has no room for a partition\n", word);
        kfree(l);
        return;
    }
    r = request_for(DISK_OP_CREATE, l, NULL);
    r.start = gap->start;
    r.sectors = sectors;
    if (!ext4) {
        r.flags |= DISK_REQ_FORMAT | DISK_REQ_MOUNT;
        strlcpy(r.label, label, sizeof r.label);
    } else {
        disk_parse_type("linux", l->info.table == DISK_TABLE_GPT, &r.mbr_type, r.type_guid);
    }
    if (start(&r, l) < 0 || !ext4) {
        kfree(l);
        return;
    }
    kfree(l);
    l = layout_of(word);
    const struct disk_part *p = l != NULL && plug_seen(l) == plug ? first_part(l) : NULL;
    if (p != NULL) {
        r = request_for(DISK_OP_FORMAT, l, p);
        strlcpy(r.label, label, sizeof r.label);
        r.flags |= DISK_REQ_MOUNT | DISK_REQ_EXT4;
        start(&r, l);
    } else if (l != NULL && plug_seen(l) != plug) {
        kprintf("format: %s is another disk now; nothing more was done\n", word);
    }
    kfree(l);
}

/* ---------------------------------------------------------- the command -- */

static void usage(void)
{
    kprintf("Usage: disk list | show DISK | jobs | cancel [JOB]\n"
            "       disk new-table DISK gpt|mbr     disk create DISK SIZE|all [fat32|raw] "
            "[LABEL]\n"
            "       disk delete PART    disk format PART [LABEL]    disk merge PART NEXT\n"
            "       disk resize PART SIZE    disk grow PART (ext4: fill the partition)\n"
            "       disk label|name|type PART TEXT\n"
            "       disk check PART [repair]    disk repair DISK (a GPT with one bad copy)\n"
            "       disk retry DISK | discard DISK  (data a failing disk refused)\n"
            "  DISK is like usb0, PART like usb0p1; SIZE like 512M or 2G. Types: basic, "
            "linux, efi, ntfs, 0xNN.\n");
}

void cmd_disk(const char *args)
{
    char line[SHELL_LINE_MAX];
    const char *w[MAX_WORDS];
    strlcpy(line, args, sizeof line);
    int count = shell_split(line, w, MAX_WORDS);
    if (count < 0) {
        kprintf("disk: too many arguments, or a missing \"\n");
        return;
    }
    enum disk_subcommand sub = count == 0 ? DISK_SUB_LIST : disk_parse_subcommand(w[0]);
    if (sub == DISK_SUB_UNKNOWN || sub == DISK_SUB_HELP) {
        if (sub == DISK_SUB_UNKNOWN)
            kprintf("disk: no subcommand '%s'\n", w[0]);
        usage();
        return;
    }
    struct cred me = cred_current();
    if (disk_subcommand_changes(sub) && !cred_is_root(&me)) {
        kprintf("disk: only root can change disks.\n");
        return;
    }
    int n = count - 1;                      /* words after the subcommand */
    bool fits;
    switch (sub) {
    case DISK_SUB_LIST:      fits = n == 0; break;
    case DISK_SUB_SHOW:      fits = n == 1; break;
    case DISK_SUB_JOBS:      fits = n == 0; break;
    case DISK_SUB_CANCEL:    fits = n <= 1; break;
    case DISK_SUB_NEW_TABLE: fits = n == 2; break;
    case DISK_SUB_CREATE:    fits = n >= 2 && n <= 4; break;
    case DISK_SUB_DELETE:    fits = n == 1; break;
    case DISK_SUB_FORMAT:    fits = n == 1 || n == 2; break;
    case DISK_SUB_MERGE:     fits = n == 2; break;
    case DISK_SUB_RESIZE:    fits = n == 2; break;
    case DISK_SUB_GROW:      fits = n == 1; break;
    case DISK_SUB_CHECK:     fits = n == 1 || (n == 2 && strcmp(w[2], "repair") == 0); break;
    case DISK_SUB_REPAIR:    fits = n == 1; break;
    case DISK_SUB_RETRY:     fits = n == 1; break;
    case DISK_SUB_DISCARD:   fits = n == 1; break;
    default:                 fits = n == 2; break;      /* label, name, type */
    }
    if (!fits) {
        usage();
        return;
    }
    switch (sub) {
    case DISK_SUB_LIST:      show_list(); break;
    case DISK_SUB_SHOW:      show_disk(w[1]); break;
    case DISK_SUB_JOBS:      show_jobs(); break;
    case DISK_SUB_CANCEL: {
        uint64_t id = 0;
        for (const char *p = n == 1 ? w[1] : ""; *p; p++) {
            if (*p < '0' || *p > '9') {
                kprintf("disk: '%s' isn't a job number ('disk jobs' shows them)\n", w[1]);
                return;
            }
            id = id * 10 + (uint64_t)(*p - '0');
        }
        disk_cancel_job(id);
        break;
    }
    case DISK_SUB_NEW_TABLE: do_new_table(w[1], w[2]); break;
    case DISK_SUB_CREATE:
        do_create(w[1], w[2], n >= 3 ? w[3] : NULL, n >= 4 ? w[4] : NULL);
        break;
    case DISK_SUB_DELETE:    do_delete(w[1]); break;
    case DISK_SUB_FORMAT:    do_format(w[1], n == 2 ? w[2] : NULL); break;
    case DISK_SUB_MERGE:     do_merge(w[1], w[2]); break;
    case DISK_SUB_RESIZE:    do_resize(w[1], w[2]); break;
    case DISK_SUB_GROW:      do_grow(w[1]); break;
    case DISK_SUB_CHECK:     do_check(w[1], n == 2); break;
    case DISK_SUB_REPAIR:    do_repair_table(w[1]); break;
    case DISK_SUB_RETRY:     do_unwritten(w[1], true); break;
    case DISK_SUB_DISCARD:   do_unwritten(w[1], false); break;
    default:                 do_set(sub, w[1], w[2]); break;
    }
}

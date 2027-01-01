/*
 * disk - the partition editor of the console, what the Disks app does,
 * typed (G8d stage 4: the kernel shell's `disk`, as a program; SYS_DISK).
 *
 *   disk list                        the disks: size, table, state
 *   disk show DISK                   its partitions and free space
 *   disk new-table DISK gpt|mbr      a new, empty table (erases the disk)
 *   disk create DISK SIZE|all [fat32|raw] [LABEL]
 *                                    a partition in the first free space
 *                                    that fits (formatted FAT32 unless raw)
 *   disk delete PART                 delete a partition ("usb0p2")
 *   disk format PART [fat32|exfat|ext4] [LABEL]
 *                                    erase it, a new FAT32 (or exFAT, ext4) volume
 *   disk merge PART NEXT             NEXT is deleted, PART grows into it
 *   disk resize PART SIZE            grow or shrink a FAT32 partition, grow
 *                                    an ext4 one
 *   disk grow PART                   an ext4 volume grows to fill its partition
 *   disk label PART TEXT             the FAT32 label
 *   disk name PART TEXT              the GPT partition name
 *   disk type PART TYPE              basic, linux, efi, ntfs or 0xNN (MBR)
 *   disk check PART [repair]         check (and fix) a volume: FAT32, exFAT
 *                                    (repaired unmounted), ext4 (checked only)
 *   disk repair DISK                 rewrite a GPT from its one good copy
 *   disk retry DISK                  write the data a failing disk refused,
 *                                    kept in memory, once more
 *   disk discard DISK                drop that data (it is lost)
 *   disk jobs, disk cancel [JOB]     the disk jobs; stop one
 *
 * WHO DECIDES
 * Every change is a job of the kernel's disk manager (fs/diskman.c), the
 * same the Disks app starts (DISK_START): the kernel checks it against
 * the disk as it is (root only, never an agent, read-only disks never
 * written, protected partitions only with their name in `confirm`) and
 * runs it in the background. The checks here are for clear words before
 * anything is asked or started - never the protection.
 *
 * CONFIRMING
 * What destroys data (new-table, create, delete, format, merge, repair)
 * first says exactly what will be lost, then asks for the DISK's name to
 * be typed back at the keyboard (never from a pipe or a file); a protected
 * partition also needs its own name. --preview says what would be done
 * and stops there. The job is then followed to its end; Ctrl+C asks it to
 * stop if it can safely, or leaves it running ('disk jobs').
 *
 * list, show and jobs take --json.
 */
#include "command.h"
#include "lib/errno.h"

#define MAX_WORDS      8
#define MIB            2048ull              /* sectors */
#define POLL_MS        100                  /* following a job */

static struct command c = {
    .name = "disk",
    .group = HELP_GROUP_STORAGE,
    .usage = "disk list | show DISK | jobs | cancel [JOB] | new-table DISK gpt|mbr | "
             "create DISK SIZE|all [fat32|raw] [LABEL] | delete PART | format PART [fat32|exfat|ext4] [LABEL] | "
             "merge PART NEXT | resize PART SIZE | grow PART | label|name|type PART TEXT | "
             "check PART [repair] | repair DISK | retry DISK | discard DISK",
    .about = "Lists the disks and changes their partitions, as the Disks app does. Changes\n"
             "are root's, confirmed by typing the disk's name. DISK is like usb0, PART like\n"
             "usb0p1; SIZE like 512M or 2G. Types: basic, linux, efi, ntfs, 0xNN.",
    .options = COMMAND_JSON | COMMAND_PREVIEW,
};

#define say(...)  command_print(&c, __VA_ARGS__)
#define fail(...) command_error(&c, -EINVAL, __VA_ARGS__)

/* The disk service's running job (0: none) into *job, or its error, said:
 * a failed DISK_STATUS used to leave stack garbage as the job's id - a
 * false "another job runs", a cancel of a random job (audit 16, L12). */
static int current_job(uint64_t *job)
{
    struct disk_status status;
    memset(&status, 0, sizeof status);
    int err = disk_status(&status);
    *job = err < 0 ? 0 : status.job;
    if (err < 0)
        command_error(&c, err, "can't ask the disk service for its jobs: %s",
                      error_name(err));
    return err;
}

static volatile bool interrupted;   /* Ctrl+C while a job is followed */

static void on_interrupt(int signal, struct signal_info *info, struct signal_context *context)
{
    (void)signal;
    (void)info;
    (void)context;
    interrupted = true;
}

/* A fresh description: everything changed so far described, as the kernel
 * shell's diskman_settle did - ask for one (DISK_REFRESH), then wait while
 * DISK_STATUS says it is being made, at most SETTLE_MS. An older one is
 * still right to show if the wait runs out (its words say what it saw). */
#define SETTLE_MS 3000
static void settle(void)
{
    if (disk_refresh() < 0)
        return;
    for (int waited = 0; waited < SETTLE_MS; waited += 10) {
        struct disk_status status;
        if (disk_status(&status) < 0 || status.refreshing == 0)
            return;
        sleep_ms(10);
    }
}

enum disk_subcommand {
    DISK_SUB_UNKNOWN, DISK_SUB_HELP, DISK_SUB_LIST, DISK_SUB_SHOW, DISK_SUB_NEW_TABLE,
    DISK_SUB_CREATE, DISK_SUB_DELETE, DISK_SUB_FORMAT, DISK_SUB_MERGE, DISK_SUB_RESIZE,
    DISK_SUB_LABEL, DISK_SUB_NAME, DISK_SUB_TYPE, DISK_SUB_CHECK, DISK_SUB_REPAIR,
    DISK_SUB_JOBS, DISK_SUB_CANCEL, DISK_SUB_GROW, DISK_SUB_RETRY, DISK_SUB_DISCARD,
};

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

static enum disk_subcommand disk_parse_subcommand(const char *word)
{
    for (size_t i = 0; i < sizeof subcommands / sizeof subcommands[0]; i++)
        if (strcmp(word, subcommands[i].word) == 0)
            return subcommands[i].sub;
    return DISK_SUB_UNKNOWN;
}

static bool disk_subcommand_changes(enum disk_subcommand sub)
{
    switch (sub) {
    case DISK_SUB_UNKNOWN: case DISK_SUB_HELP: case DISK_SUB_LIST: case DISK_SUB_SHOW:
    case DISK_SUB_JOBS:
        return false;
    default:
        return true;
    }
}

static bool disk_parse_size(const char *text, uint64_t *sectors)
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

static bool disk_split_part(const char *device, char *disk, size_t size, uint32_t *number)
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

static bool disk_parse_type(const char *word, bool gpt, uint32_t *mbr_type, uint8_t guid[16])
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
        snprintf(out, size, "%lu %s", whole, units[u]);
    else
        snprintf(out, size, "%lu.%lu %s", whole, tenths, units[u]);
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
        snprintf(used, sizeof used, ", %s used", amount);
    }
    if (p->label[0] != '\0')
        snprintf(label, sizeof label, " \"%s\"", p->label);
    snprintf(out, size, "%s (%s, %s%s%s)", p->device[0] ? p->device : "the partition", total,
              p->fs == DISK_FS_NONE ? "no file system" : fs_words(p->fs), label, used);
}

/* ------------------------------------------------------ the description -- */

/* The disk the last description was of, and its plug number (abi/disk.h,
 * THAT VERY DISK; review r3, finding 16): a job is started for that very
 * disk, so a stick swapped meanwhile under the same name is refused
 * (-ESTALE), never written. */
static char looked_disk[DISK_NAME_MAX];
static uint64_t looked_plug;

/* The disk as the disk manager describes it right now (a fresh look),
 * or NULL with the reason said. free() it. */
static struct disk_layout *layout_of(const char *disk)
{
    struct disk_layout *l = malloc(sizeof *l);
    if (l == NULL) {
        fail("out of memory");
        return NULL;
    }
    settle();
    long plug = disk_plug(disk);
    int err = plug < 0 ? (int)plug : disk_layout(disk, l);
    if (err == 0 && disk_plug(disk) != plug) {
        command_error(&c, -ESTALE, "%s was unplugged and plugged in while it was looked at; "
                      "try again", disk);
        free(l);
        return NULL;
    }
    if (err < 0) {
        if (err == -ENODEV || err == -EINVAL)
            command_error(&c, err, "there is no disk '%s' ('disk list' shows them)", disk);
        else
            command_error(&c, err, "can't describe %s: %s", disk, error_name(err));
        free(l);
        return NULL;
    }
    strlcpy(looked_disk, disk, sizeof looked_disk);
    looked_plug = (uint64_t)plug;
    return l;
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
        fail("%s has no partition %u ('disk show %s' lists them)", disk, number,
                disk);
    else
        fail("%s is a disk, not a partition; name one like %sp1 ('disk show %s')",
                word, word, word);
    free(l);
    *layout = NULL;
    return NULL;
}

/* May this disk be written at all? If not, says why. */
static bool writable(const struct disk_layout *l)
{
    const struct disk_info *d = &l->info;
    if (d->flags & DISK_READ_ONLY) {
        fail("%s is read-only (%s), so nothing on it can be changed.", d->name,
                d->read_only_reason[0] ? d->read_only_reason : "the device");
        return false;
    }
    if (d->flags & DISK_BUSY) {
        fail("%s is being changed right now; try again when that is done "
                "('disk jobs').", d->name);
        return false;
    }
    uint64_t running;
    if (current_job(&running) < 0)
        return false;                   /* not known: no new job (said) */
    if (running != 0) {
        fail("another disk job (%lu) is still running; 'disk jobs' shows it.", running);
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
        say("%s %s (at %s)", any ? "," : "First unmounted:", p->device, p->mount);
        any = true;
    }
    if (any) {
        say(".\n");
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

/* Ask for `name` to be typed back at the keyboard (never a pipe or a
 * file: command_confirm); true if it was. --preview stops here: what
 * would be done has been said, and nothing is. */
static bool typed_back(const char *question, const char *name)
{
    if (c.preview) {
        say("(--preview: nothing was changed.)\n");
        return false;
    }
    char prompt[160];
    safe_format(prompt, sizeof prompt, "%s (%s) to continue, anything else to cancel: ",
                question, name);
    return command_confirm(&c, prompt, name);
}

/* A protected partition (another system's) needs its own name typed,
 * which goes into the request's `confirm`: what the kernel asks for. */
static bool protected_ok(const struct disk_part *p, struct disk_request *r)
{
    if (!(p->flags & DPART_PROTECTED))
        return true;
    say("%s is protected: it is %s.\n", p->device,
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
    snprintf(where, sizeof where, "%s%s%s", j->disk, j->device[0] ? " " : "", j->device);
    if (j->state <= DISK_JOB_RUNNING)
        say("  %-4lu %-13s %-22s %-9s %3u%%  %s\n", j->id, op_words(j->op), where,
                state_words(j->state), j->progress / 10, j->phase);
    else
        say("  %-4lu %-13s %-22s %-9s       %s\n", j->id, op_words(j->op), where,
                state_words(j->state), j->message);
}

static int disk_cancel_job(uint64_t id)
{
    if (id == 0) {
        int err = current_job(&id);
        if (err < 0)
            return err;
        if (id == 0) {
            say("No disk job is running.\n");
            return -ENOENT;
        }
    }
    int err = disk_cancel(id);
    if (err == 0)
        say("Job %lu is being stopped.\n", id);
    else if (err == -EBUSY)
        say("Job %lu is writing to the disk and can't be stopped safely now; it will "
            "finish by itself.\n", id);
    else if (err == -ENOENT)
        command_error(&c, err, "job %lu isn't running ('disk jobs' shows the jobs)", id);
    else if (err == -EPERM)
        command_error(&c, err, "only root can stop disk jobs");
    else if (err == -EACCES)
        command_error(&c, err, "an agent may not touch disks");
    else
        command_error(&c, err, "job %lu: %s", id, error_name(err));
    return err;
}

/* Follow job `id` to its end, a line whenever its phase changes or it
 * gets 20% further. Ctrl+C asks it to stop; one that can't be stopped
 * now is left running in the background. */
static void follow(uint64_t id)
{
    bool stopping = false;
    char phase[64] = "";
    uint32_t shown = 0;
    struct disk_job job;
    for (;;) {
        if (disk_job(id, &job) < 0) {
            command_error(&c, -ENOENT, "job %lu is no longer known", id);
            return;
        }
        if (job.state >= DISK_JOB_DONE)
            break;
        if (job.state == DISK_JOB_RUNNING && job.phase[0] != '\0' &&
            (strcmp(job.phase, phase) != 0 || job.progress >= shown + 200)) {
            say("  %s... %u%%\n", job.phase, job.progress / 10);
            strlcpy(phase, job.phase, sizeof phase);
            shown = job.progress;
        }
        if (!stopping && interrupted) {
            int err = disk_cancel_job(id);
            if (err == -EBUSY) {
                say("It goes on in the background: 'disk jobs' shows how far it is.\n");
                return;
            }
            stopping = true;
        }
        command_flush(&c);
        sleep_ms(POLL_MS);
    }
    job.message[sizeof job.message - 1] = '\0';
    if (job.state == DISK_JOB_DONE)
        say("%s\n", job.message);
    else if (job.state == DISK_JOB_CANCELLED)
        command_error(&c, -ECANCELED, "stopped: %s", job.message);
    else
        command_error(&c, job.result < 0 ? job.result : -EIO, "%s",
                      job.message[0] ? job.message : error_name(job.result));
}

/* Hand the job to the kernel's disk manager (DISK_START: root's, checked
 * there against the disk as it is) and follow it. */
static void start(struct disk_request *r)
{
    if (c.preview) {                    /* what would be done has been said */
        say("(--preview: nothing was changed.)\n");
        return;
    }
    /* The disk described (and asked about), or - when none was - the one
     * that has the name now. */
    r->disk[sizeof r->disk - 1] = '\0';
    long plug = strcmp(r->disk, looked_disk) == 0 && looked_plug != 0 ? (long)looked_plug
                                                                     : disk_plug(r->disk);
    long id = plug < 0 ? plug : disk_start_on(r, (uint64_t)plug);
    if (id < 0) {
        r->reply[sizeof r->reply - 1] = '\0';
        command_error(&c, (int)id, "%s", r->reply[0] ? r->reply : error_name((int)id));
        return;
    }
    if ((uint64_t)id > newest_job)
        newest_job = (uint64_t)id;
    follow((uint64_t)id);
}

/* -------------------------------------------------------- looking -- */

static void show_list(void)
{
    struct disk_info *list = malloc(DISK_MAX * sizeof *list);
    if (list == NULL) {
        fail("out of memory");
        return;
    }
    settle();
    long listed = disk_list(list, DISK_MAX);
    if (listed < 0) {
        command_error(&c, (int)listed, "can't list the disks: %s", error_name((int)listed));
        free(list);
        return;
    }
    size_t count = (size_t)listed;
    if (count == 0)
        say("No disks found.\n");
    for (size_t i = 0; i < count && i < DISK_MAX; i++) {
        const struct disk_info *d = &list[i];
        char size[24];
        size_words(d->sectors * DISK_SECTOR, size, sizeof size);
        say("  %-8s %-5s %10s  %-22s %s", d->name, bus_words(d->bus), size,
                table_words(d->table), d->model);
        if (d->flags & DISK_SYSTEM)
            say(", holds /home");
        if (d->flags & DISK_BUSY)
            say(", being changed");
        if (d->flags & DISK_READ_ONLY)
            say(", read-only (%s)", d->read_only_reason);
        if (d->flags & DISK_UNWRITTEN) {
            char kept[24];
            size_words(d->unwritten_bytes, kept, sizeof kept);
            say(", %s unwritten", kept);
        }
        if (d->state != DISK_STATE_OK && d->note[0])
            say(", %s", d->note);
        say("\n");
    }
    free(list);
}

static void show_gap(const struct disk_gap *g)
{
    char at[24], size[24];
    size_words(g->start * DISK_SECTOR, at, sizeof at);
    size_words(g->sectors * DISK_SECTOR, size, sizeof size);
    say("  %-9s %10s %10s  free space\n", "-", at, size);
}

static void show_disk(const char *name)
{
    struct disk_layout *l = layout_of(name);
    if (l == NULL)
        return;
    const struct disk_info *d = &l->info;
    char size[24];
    size_words(d->sectors * DISK_SECTOR, size, sizeof size);
    say("%s: %s %s, %s, %s", d->name, bus_words(d->bus), d->model, size,
            table_words(d->table));
    if (d->max_entries)
        say(" (%u of %u entries used)", d->used_entries, d->max_entries);
    say(".\n");
    if (d->flags & DISK_READ_ONLY)
        say("Read-only: %s.\n", d->read_only_reason);
    if (d->flags & DISK_UNWRITTEN) {
        char kept[24];
        size_words(d->unwritten_bytes, kept, sizeof kept);
        say("Unwritten data: %s, kept in memory - 'disk retry %s' writes it again, "
                "'disk discard %s' drops it.\n", kept, d->name, d->name);
    }
    if (d->flags & DISK_BUSY)
        say("Being changed right now (what it was before is shown).\n");
    if (d->state != DISK_STATE_OK || d->note[0])
        say("Table: %s.\n", d->note[0] ? d->note : "not healthy");
    if (d->partition_count == 0 && d->gap_count == 0) {
        say("Nothing on it.\n");
        free(l);
        return;
    }
    say("  %-9s %10s %10s  %-22s %-10s %s\n", "Device", "Start", "Size", "Type",
            "Volume", "Mounted on");
    uint32_t gi = 0;
    for (uint32_t i = 0; i < d->partition_count && i < DISK_PART_MAX; i++) {
        const struct disk_part *p = &l->parts[i];
        for (; gi < d->gap_count && gi < DISK_GAP_MAX && l->gaps[gi].start < p->start; gi++)
            show_gap(&l->gaps[gi]);
        char at[24], psize[24], volume[40];
        size_words(p->start * DISK_SECTOR, at, sizeof at);
        size_words(p->sectors * DISK_SECTOR, psize, sizeof psize);
        snprintf(volume, sizeof volume, "%s%s%s%s", fs_words(p->fs), p->label[0] ? " \"" : "",
                  p->label, p->label[0] ? "\"" : "");
        say("  %-9s %10s %10s  %-22s %-10s %s\n",
                p->device[0] ? p->device : "?", at, psize,
                p->type_name[0] ? p->type_name : "unknown", volume, p->mount[0] ? p->mount : "-");
        if (p->name[0])
            say("            name \"%s\"\n", p->name);
        if (p->flags & DPART_PROTECTED)
            say("            protected: %s\n", p->why_protected);
        if (p->flags & (DPART_LOGICAL | DPART_EXTENDED))
            say("            %s\n", p->flags & DPART_LOGICAL ? "logical (only shown)"
                                                                 : "extended (holds others)");
        if (p->flags & DPART_FS_DIRTY)
            say("            not unmounted cleanly: 'disk check %s repair'\n", p->device);
    }
    for (; gi < d->gap_count && gi < DISK_GAP_MAX; gi++)
        show_gap(&l->gaps[gi]);
    free(l);
}

static void show_jobs(void)
{
    uint64_t running;
    if (current_job(&running) == 0 && running > newest_job)
        newest_job = running;           /* failing: said; the jobs known are shown */
    /* Jobs the Disks app started after the last we saw: look further. */
    struct disk_job job;
    for (uint64_t id = newest_job + 1; id < newest_job + 4096; id++)
        if (disk_job(id, &job) == 0)
            newest_job = id;
        else if (newest_job != 0)
            break;
    bool any = false;
    uint64_t first = newest_job > 16 ? newest_job - 15 : 1;
    for (uint64_t id = first; id <= newest_job && newest_job != 0; id++) {
        if (disk_job(id, &job) < 0)
            continue;
        if (!any)
            say("  %-4s %-13s %-22s %-9s %4s  %s\n", "Job", "What", "Disk", "State", "",
                    "Now / outcome");
        any = true;
        print_job(&job);
    }
    if (!any)
        say("No disk jobs since the computer started.\n");
}

/* ------------------------------------------------------- the changes -- */

static void do_new_table(const char *name, const char *kind)
{
    uint32_t table = same_word(kind, "gpt") ? DISK_TABLE_GPT
                   : same_word(kind, "mbr") ? DISK_TABLE_MBR : DISK_TABLE_NONE;
    if (table == DISK_TABLE_NONE) {
        fail("a new table is gpt or mbr ('disk new-table %s gpt')", name);
        return;
    }
    struct disk_layout *l = layout_of(name);
    if (l == NULL || !writable(l)) {
        free(l);
        return;
    }
    const struct disk_info *d = &l->info;
    char size[24];
    size_words(d->sectors * DISK_SECTOR, size, sizeof size);
    uint32_t parts = 0;
    for (uint32_t i = 0; i < d->partition_count && i < DISK_PART_MAX; i++)
        if (!(l->parts[i].flags & DPART_EXTENDED))
            parts++;
    if (d->table == DISK_TABLE_NONE)
        say("%s (%s, %s) is empty; nothing is lost.\n", d->name, size, d->model);
    else if (d->table == DISK_TABLE_WHOLE || parts == 0)
        say("This ERASES EVERYTHING on %s (%s, %s): %s.\n", d->name, size, d->model,
                d->table == DISK_TABLE_WHOLE ? "the volume on the whole disk is lost"
                                             : "its partition table is replaced");
    else
        say("This ERASES EVERYTHING on %s (%s, %s): all %u partition%s and their "
                "files.\n", d->name, size, d->model, parts, parts == 1 ? "" : "s");
    for (uint32_t i = 0; i < d->partition_count && i < DISK_PART_MAX; i++) {
        char what[160];
        part_words(&l->parts[i], what, sizeof what);
        if (!(l->parts[i].flags & DPART_EXTENDED))
            say("  lost: %s%s%s\n", what, l->parts[i].flags & DPART_PROTECTED ? ", " : "",
                    l->parts[i].flags & DPART_PROTECTED ? l->parts[i].why_protected : "");
    }
    struct disk_request r = request_for(DISK_OP_NEW_TABLE, l, NULL);
    r.table = table;
    unmount_first(l, NULL, &r);
    if (confirmed(l, NULL, &r))
        start(&r);
    free(l);
}

static void do_create(const char *name, const char *size_word, const char *kind,
                      const char *label)
{
    bool all = same_word(size_word, "all");
    uint64_t sectors = 0;
    if (!all && !disk_parse_size(size_word, &sectors)) {
        fail("'%s' isn't a size; say e.g. 512M, 2G or all", size_word);
        return;
    }
    /* The kinds `disk format` knows are never a label here: 'create usb0
     * 1G ext4' made a FAT32 volume called "ext4" (audit 16, L13). */
    if (kind != NULL && (same_word(kind, "exfat") || same_word(kind, "ext4") ||
                         same_word(kind, "ntfs"))) {
        fail("create makes FAT32 or raw partitions; for %s, create it raw and then "
             "'disk format PARTITION %s'", kind, kind);
        return;
    }
    /* A label is the third word, or the fourth after fat32: never both,
     * never one after raw - a word not used is refused, not dropped. */
    bool kind_is_label = kind != NULL && !same_word(kind, "fat32") && !same_word(kind, "raw");
    if (label != NULL && kind != NULL && (kind_is_label || same_word(kind, "raw"))) {
        fail("'%s' isn't used: 'disk create DISK SIZE [fat32 [LABEL] | raw | LABEL]'", label);
        return;
    }
    struct disk_layout *l = layout_of(name);
    if (l == NULL || !writable(l)) {
        free(l);
        return;
    }
    const struct disk_info *d = &l->info;
    if (d->table != DISK_TABLE_GPT && d->table != DISK_TABLE_MBR) {
        fail("%s has no partition table; make one first: 'disk new-table %s gpt'",
                d->name, d->name);
    } else if (!(d->flags & DISK_EDITABLE)) {
        fail("the partition table of %s can't be changed: %s", d->name,
                d->note[0] ? d->note : "it is damaged");
    } else if (d->flags & DISK_TABLE_FULL) {
        fail("the partition table of %s is full%s", d->name,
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
                fail("%s has no free space left", d->name);
            else
                fail("%s has no free space of %s (the most in one place is %s)",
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
                    fail("a FAT32 label has at most 11 characters");
                    free(l);
                    return;
                }
            }
            char want[24], at[24];
            size_words(sectors * DISK_SECTOR, want, sizeof want);
            size_words(gap->start * DISK_SECTOR, at, sizeof at);
            say("This creates a %s partition on %s (%s), in the free space at %s%s%s%s. "
                    "Nothing else on the disk changes.\n", want, d->name, d->model, at,
                    format ? ", formatted FAT32 as \"" : ", not formatted",
                    format ? r.label : "", format ? "\"" : "");
            unmount_first(l, NULL, &r);
            if (confirmed(l, NULL, &r))
                start(&r);
        }
    }
    free(l);
}

static void do_delete(const char *word)
{
    struct disk_layout *l;
    const struct disk_part *p = find_part(word, &l);
    if (p == NULL || !writable(l)) {
        free(l);
        return;
    }
    if (p->flags & DPART_WHOLE_DISK) {
        fail("%s holds one volume on the whole disk, not a partition; "
                "'disk new-table %s gpt' erases it", word, l->info.name);
        free(l);
        return;
    }
    char what[160];
    part_words(p, what, sizeof what);
    say("%s will be deleted. Everything on it is lost.\n", what);
    struct disk_request r = request_for(DISK_OP_DELETE, l, p);
    unmount_first(l, NULL, &r);
    if (confirmed(l, p, &r))
        start(&r);
    free(l);
}

/* `disk format PART [fat32|ext4|exfat] [LABEL]`: the kind, if the word
 * after PART names one; else that word is the label (FAT32). */
static void do_format(const char *word, const char *kind, const char *label)
{
    uint32_t flags = 0;
    const char *kind_name = "FAT32";
    if (kind != NULL && (same_word(kind, "ext4") || same_word(kind, "fat32") ||
                         same_word(kind, "exfat"))) {
        if (same_word(kind, "ext4")) {
            flags = DISK_REQ_EXT4;
            kind_name = "ext4";
        } else if (same_word(kind, "exfat")) {
            flags = DISK_REQ_EXFAT;
            kind_name = "exFAT";
        }
    } else if (kind != NULL) {
        if (label != NULL) {
            fail("'%s' isn't a kind of volume; say fat32, exfat or ext4", kind);
            return;
        }
        label = kind;                       /* 'disk format usb0p1 PHOTOS' */
    }
    struct disk_layout *l;
    const struct disk_part *p = find_part(word, &l);
    if (p == NULL || !writable(l)) {
        free(l);
        return;
    }
    struct disk_request r = request_for(DISK_OP_FORMAT, l, p);
    const char *chosen = label != NULL ? label : p->label[0] ? p->label : "DATA";
    if (strlen(chosen) >= sizeof r.label) {
        fail("a volume label has at most 11 characters");
        free(l);
        return;
    }
    strlcpy(r.label, chosen, sizeof r.label);
    r.flags |= DISK_REQ_MOUNT | flags;
    char what[160];
    part_words(p, what, sizeof what);
    say("Everything on %s will be erased; it becomes an empty %s volume \"%s\".\n",
            what, kind_name, r.label);
    unmount_first(l, p, &r);
    if (confirmed(l, p, &r))
        start(&r);
    free(l);
}

static void do_merge(const char *first, const char *second)
{
    struct disk_layout *l, *l2;
    const struct disk_part *b = find_part(second, &l2);
    if (b == NULL)
        return;
    const struct disk_part *a = find_part(first, &l);
    if (a == NULL) {
        free(l2);
        return;
    }
    if (strcmp(l->info.name, l2->info.name) != 0) {
        fail("%s and %s are on different disks", first, second);
    } else if (a == NULL || b->number == a->number) {
        fail("merging needs two different partitions");
    } else if ((a->flags & DPART_PROTECTED) && (b->flags & DPART_PROTECTED)) {
        fail("%s and %s are both protected (another system's); they can't be "
                "merged", first, second);
    } else if (writable(l)) {
        /* b is looked up again in l: the same description as a. */
        const struct disk_part *gone = NULL;
        for (uint32_t i = 0; i < l->info.partition_count && i < DISK_PART_MAX; i++)
            if (l->parts[i].number == b->number)
                gone = &l->parts[i];
        char what[160];
        part_words(gone != NULL ? gone : b, what, sizeof what);
        say("%s will be deleted, everything on it lost; %s grows into its space and "
                "keeps its files.\n", what, a->device);
        struct disk_request r = request_for(DISK_OP_MERGE, l, a);
        r.number2 = b->number;
        unmount_first(l, NULL, &r);
        if (confirmed(l, (b->flags & DPART_PROTECTED) ? b : a, &r))
            start(&r);
    }
    free(l);
    free(l2);
}

static void do_resize(const char *word, const char *size_word)
{
    uint64_t sectors;
    if (!disk_parse_size(size_word, &sectors)) {
        fail("'%s' isn't a size; say e.g. 512M or 2G", size_word);
        return;
    }
    struct disk_layout *l;
    const struct disk_part *p = find_part(word, &l);
    if (p == NULL || !writable(l)) {
        free(l);
        return;
    }
    if (sectors == p->sectors) {
        say("%s has that size already; nothing to do.\n", p->device);
        free(l);
        return;
    }
    char now[24], want[24];
    size_words(p->sectors * DISK_SECTOR, now, sizeof now);
    size_words(sectors * DISK_SECTOR, want, sizeof want);
    say("%s goes from %s to %s and keeps its files: it only grows into free space "
            "right after it, or shrinks where nothing is stored.\n", p->device, now, want);
    struct disk_request r = request_for(DISK_OP_RESIZE, l, p);
    r.sectors = sectors;
    unmount_first(l, NULL, &r);
    if (protected_ok(p, &r))
        start(&r);
    free(l);
}

/* `disk grow PART`: the ext4 volume on it grows to fill the partition
 * (after the partition was made bigger elsewhere, or growing it failed). */
static void do_grow(const char *word)
{
    struct disk_layout *l;
    const struct disk_part *p = find_part(word, &l);
    if (p == NULL || !writable(l)) {
        free(l);
        return;
    }
    char part[24], now[24];
    size_words(p->sectors * DISK_SECTOR, part, sizeof part);
    size_words(p->fs_bytes, now, sizeof now);
    if (p->fs != DISK_FS_EXT4) {
        fail("'disk grow' is for ext4 volumes; %s holds %s. To make a FAT32 "
                "partition bigger, use 'disk resize %s SIZE'.", p->device,
                p->fs == DISK_FS_FAT32 ? "FAT32" : "no ext4", p->device);
    } else if (p->fs_bytes != 0 && p->fs_bytes / DISK_SECTOR >= p->sectors) {
        say("The ext4 volume on %s already fills its partition (%s); nothing to do.\n",
                p->device, part);
    } else {
        if (p->fs_bytes != 0)
            say("The ext4 volume on %s (%s) grows to fill its partition (%s) and keeps "
                    "its files.\n", p->device, now, part);
        else
            say("The ext4 volume on %s grows to fill its partition (%s) and keeps its "
                    "files.\n", p->device, part);
        struct disk_request r = request_for(DISK_OP_RESIZE, l, p);
        r.sectors = p->sectors;
        unmount_first(l, NULL, &r);
        if (protected_ok(p, &r))
            start(&r);
    }
    free(l);
}

/* label / name / type: one property of a partition. */
static void do_set(enum disk_subcommand sub, const char *word, const char *value)
{
    struct disk_layout *l;
    const struct disk_part *p = find_part(word, &l);
    if (p == NULL || !writable(l)) {
        free(l);
        return;
    }
    bool gpt = l->info.table == DISK_TABLE_GPT;
    struct disk_request r = request_for(DISK_OP_SET, l, p);
    bool ok = true;
    if (sub == DISK_SUB_LABEL) {
        r.flags |= DISK_REQ_SET_LABEL;
        ok = strlen(value) < sizeof r.label;
        if (!ok)
            fail("a FAT32 label has at most 11 characters");
        strlcpy(r.label, value, sizeof r.label);
    } else if (sub == DISK_SUB_NAME) {
        r.flags |= DISK_REQ_SET_NAME;
        ok = gpt && strlen(value) <= 36;
        if (!ok)                        /* a refusal: exit 1 (audit 16, L11) */
            fail(gpt ? "a partition name has at most 36 characters"
                     : "only GPT partitions have names");
        strlcpy(r.name, value, sizeof r.name);
    } else {
        r.flags |= DISK_REQ_SET_TYPE;
        ok = disk_parse_type(value, gpt, &r.mbr_type, r.type_guid);
        if (!ok)
            fail("'%s' isn't a partition type for %s; say basic, linux, efi%s",
                    value, gpt ? "a GPT" : "an MBR", gpt ? "" : ", ntfs or 0xNN");
    }
    if (ok) {
        /* The table changes with the whole disk unmounted; a label only
         * needs its own volume unmounted. */
        unmount_first(l, sub == DISK_SUB_LABEL ? p : NULL, &r);
        if (sub != DISK_SUB_TYPE || protected_ok(p, &r))
            start(&r);
    }
    free(l);
}

static void do_check(const char *word, bool repair)
{
    struct disk_layout *l;
    const struct disk_part *p = find_part(word, &l);
    if (p == NULL || (repair && !writable(l))) {
        free(l);
        return;
    }
    if (repair && p->fs == DISK_FS_EXT4) {
        fail("%s holds ext4: Kovalen checks ext4 volumes but doesn't repair them (Linux's "
             "e2fsck does)", p->device);
        free(l);
        return;
    }
    struct disk_request r = request_for(DISK_OP_CHECK, l, p);
    if (!repair)
        say("Checking %s (only reading).\n", p->device);
    if (repair) {
        r.flags |= DISK_REQ_REPAIR;
        say("Lost space on %s is freed and broken files are cut where they break; what "
                "was beyond the break is lost.\n", p->device);
        if (p->fs == DISK_FS_EXFAT)         /* repaired unmounted, then mounted again */
            unmount_first(l, p, &r);
        if (!protected_ok(p, &r)) {
            free(l);
            return;
        }
    }
    start(&r);
    free(l);
}

static void do_repair_table(const char *name)
{
    struct disk_layout *l = layout_of(name);
    if (l == NULL || !writable(l)) {
        free(l);
        return;
    }
    const struct disk_info *d = &l->info;
    if (d->table != DISK_TABLE_GPT ||
        (d->state != DISK_STATE_PRIMARY_BAD && d->state != DISK_STATE_BACKUP_BAD)) {
        fail("%s needs no repair: only a GPT with one damaged copy is repaired "
                "this way%s%s%s", d->name, d->note[0] ? " (it says: " : "", d->note[0] ?
                d->note : "", d->note[0] ? ")" : "");   /* one message (L11) */
        free(l);
        return;
    }
    say("%s. The good copy of the GPT of %s is written over the damaged one; no "
            "partition changes.\n", d->note, d->name);
    struct disk_request r = request_for(DISK_OP_REPAIR_TABLE, l, NULL);
    unmount_first(l, NULL, &r);
    if (confirmed(l, NULL, &r))
        start(&r);
    free(l);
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
        say("%s has no unwritten data.\n", d->name);
        free(l);
        return;
    }
    char kept[24];
    size_words(d->unwritten_bytes, kept, sizeof kept);
    struct disk_request r = request_for(retry ? DISK_OP_RETRY_WRITES : DISK_OP_DISCARD_WRITES,
                                        l, NULL);
    if (!retry) {
        say("%s of data written to %s could not be written and is kept in memory. "
                "Discarding it loses it for good: files saved there may be incomplete.\n",
                kept, d->name);
        if (!typed_back("Type the disk's name", d->name)) {
            free(l);
            return;
        }
        strlcpy(r.confirm, d->name, sizeof r.confirm);
    } else {
        say("Writing %s of unwritten data to %s again.\n", kept, d->name);
    }
    free(l);
    start(&r);
}

/* ----------------------------------------------------------- --json -- */

static void json_disk_info(const struct disk_info *d)
{
    json_string(&c, "name", d->name);
    json_string(&c, "model", d->model);
    json_string(&c, "bus", bus_words(d->bus));
    json_uint(&c, "bytes", d->sectors * DISK_SECTOR);
    json_string(&c, "table", table_words(d->table));
    json_bool(&c, "read_only", (d->flags & DISK_READ_ONLY) != 0);
    json_string(&c, "read_only_reason", d->read_only_reason);
    json_bool(&c, "holds_home", (d->flags & DISK_SYSTEM) != 0);
    json_bool(&c, "busy", (d->flags & DISK_BUSY) != 0);
    json_uint(&c, "unwritten_bytes", (d->flags & DISK_UNWRITTEN) ? d->unwritten_bytes : 0);
    json_string(&c, "note", d->note);
}

static void json_list(void)
{
    struct disk_info *list = malloc(DISK_MAX * sizeof *list);
    if (list == NULL) {
        fail("out of memory");
        return;
    }
    settle();
    long n = disk_list(list, DISK_MAX);
    if (n < 0) {
        command_error(&c, (int)n, "can't list the disks: %s", error_name((int)n));
        free(list);
        return;
    }
    json_array(&c, "disks");
    for (long i = 0; i < n && i < DISK_MAX; i++) {
        json_object(&c, NULL);
        json_disk_info(&list[i]);
        json_end_object(&c);
    }
    json_end_array(&c);
    free(list);
}

static void json_show(const char *name)
{
    struct disk_layout *l = layout_of(name);
    if (l == NULL)
        return;
    json_object(&c, "disk");
    json_disk_info(&l->info);
    json_end_object(&c);
    json_array(&c, "partitions");
    for (uint32_t i = 0; i < l->info.partition_count && i < DISK_PART_MAX; i++) {
        const struct disk_part *p = &l->parts[i];
        json_object(&c, NULL);
        json_string(&c, "device", p->device);
        json_uint(&c, "number", p->number);
        json_uint(&c, "start_bytes", p->start * DISK_SECTOR);
        json_uint(&c, "bytes", p->sectors * DISK_SECTOR);
        json_string(&c, "type", p->type_name);
        json_string(&c, "file_system", p->fs == DISK_FS_NONE ? "" : fs_words(p->fs));
        json_string(&c, "label", p->label);
        json_string(&c, "name", p->name);
        json_string(&c, "mounted_on", p->mount);
        json_bool(&c, "protected", (p->flags & DPART_PROTECTED) != 0);
        json_string(&c, "why_protected", p->why_protected);
        json_bool(&c, "not_unmounted_cleanly", (p->flags & DPART_FS_DIRTY) != 0);
        if (p->flags & DPART_FREE_KNOWN)
            json_uint(&c, "free_bytes", p->fs_free);
        json_end_object(&c);
    }
    json_end_array(&c);
    json_array(&c, "free_space");
    for (uint32_t i = 0; i < l->info.gap_count && i < DISK_GAP_MAX; i++) {
        json_object(&c, NULL);
        json_uint(&c, "start_bytes", l->gaps[i].start * DISK_SECTOR);
        json_uint(&c, "bytes", l->gaps[i].sectors * DISK_SECTOR);
        json_end_object(&c);
    }
    json_end_array(&c);
    free(l);
}

static void json_jobs(void)
{
    uint64_t newest;
    if (current_job(&newest) < 0)
        newest = 0;                     /* said; the scan still runs */
    struct disk_job job;
    for (uint64_t id = newest + 1; id < newest + 4096; id++)
        if (disk_job(id, &job) == 0)
            newest = id;
        else if (newest != 0)
            break;
    json_array(&c, "jobs");
    uint64_t first = newest > 16 ? newest - 15 : 1;
    for (uint64_t id = first; id <= newest && newest != 0; id++) {
        if (disk_job(id, &job) < 0)
            continue;
        job.phase[sizeof job.phase - 1] = '\0';
        job.message[sizeof job.message - 1] = '\0';
        json_object(&c, NULL);
        json_uint(&c, "id", job.id);
        json_string(&c, "what", op_words(job.op));
        json_string(&c, "disk", job.disk);
        json_string(&c, "device", job.device);
        json_string(&c, "state", state_words(job.state));
        json_uint(&c, "progress_permille", job.progress);
        json_string(&c, "phase", job.phase);
        json_string(&c, "message", job.message);
        json_end_object(&c);
    }
    json_end_array(&c);
}

/* ---------------------------------------------------------- the command -- */

static int selftest(void)
{
    int failures = 0;
    static char out[16384];
    uint64_t s = 0;
    COMMAND_CHECK(failures, disk_parse_size("512M", &s) && s == 512 * MIB &&
                            disk_parse_size("1.5G", &s) && s == 1536 * MIB &&
                            disk_parse_size("300", &s) && s == 300 * MIB &&
                            disk_parse_size("2GiB", &s) && s == 2048 * MIB &&
                            !disk_parse_size("0", &s) && !disk_parse_size("12K", &s) &&
                            !disk_parse_size("G", &s) && !disk_parse_size("1Gx", &s),
                  "sizes");
    char name[16];
    uint32_t number = 0;
    COMMAND_CHECK(failures, disk_split_part("usb0p2", name, sizeof name, &number) &&
                            strcmp(name, "usb0") == 0 && number == 2 &&
                            !disk_split_part("usb0", name, sizeof name, &number) &&
                            !disk_split_part("p1", name, sizeof name, &number) &&
                            !disk_split_part("usb0p0", name, sizeof name, &number),
                  "partition names");
    uint32_t mbr = 0;
    uint8_t guid[16];
    COMMAND_CHECK(failures, disk_parse_type("linux", false, &mbr, guid) && mbr == DISK_MBR_LINUX &&
                            disk_parse_type("0x83", false, &mbr, guid) && mbr == 0x83 &&
                            !disk_parse_type("0x05", false, &mbr, guid) &&
                            !disk_parse_type("ntfs", true, &mbr, guid) &&
                            disk_parse_type("efi", true, &mbr, guid),
                  "partition types");
    COMMAND_CHECK(failures, disk_parse_subcommand("show") == DISK_SUB_SHOW &&
                            disk_parse_subcommand("nope") == DISK_SUB_UNKNOWN &&
                            disk_subcommand_changes(DISK_SUB_FORMAT) &&
                            !disk_subcommand_changes(DISK_SUB_JOBS), "subcommands");
    const char *list[] = { "disk" };
    COMMAND_CHECK(failures, command_run_capture(list, 1, out, sizeof out) == 0 &&
                            command_contains(out, "iB"), "the list");
    const char *json[] = { "disk", "--json", "list" };
    COMMAND_CHECK(failures, command_run_capture(json, 3, out, sizeof out) == 0 &&
                            command_contains(out, "\"disks\":[{\"name\":\""), "list --json");
    const char *none[] = { "disk", "show", "nosuchdisk9" };
    COMMAND_CHECK(failures, command_run_capture(none, 3, out, sizeof out) == 1 &&
                            command_contains(out, "no disk 'nosuchdisk9'"), "an unknown disk");
    /* Audit 16, L13: a kind `create` doesn't make is refused by name, and
     * a word it wouldn't use too - before the disk is looked at (with
     * --preview: no root needed, nothing done either way). */
    const char *ext4[] = { "disk", "--preview", "create", "nosuchdisk9", "1G", "ext4" };
    COMMAND_CHECK(failures, command_run_capture(ext4, 6, out, sizeof out) == 1 &&
                            command_contains(out, "create makes FAT32 or raw"),
                  "create: ext4 isn't a label");
    const char *two[] = { "disk", "--preview", "create", "nosuchdisk9", "1G", "PHOTOS", "MORE" };
    COMMAND_CHECK(failures, command_run_capture(two, 7, out, sizeof out) == 1 &&
                            command_contains(out, "'MORE' isn't used"),
                  "create: a word not used is refused");
    const char *gone[] = { "disk", "delete", "nosuchdisk9p1" };
    COMMAND_CHECK(failures, command_run_capture(gone, 3, out, sizeof out) == 1,
                  "delete: an unknown partition, refused before asking");
    const char *jobs[] = { "disk", "jobs" };
    COMMAND_CHECK(failures, command_run_capture(jobs, 2, out, sizeof out) == 0, "jobs");
    const char *bad[] = { "disk", "frobnicate" };
    COMMAND_CHECK(failures, command_run_capture(bad, 2, out, sizeof out) == 2, "usage");
    printf("disk selftest: %s\n", failures == 0 ? "passed" : "FAILED");
    return failures == 0 ? 0 : 1;
}

int main(int argc, char **argv)
{
    int r = command_begin(&c, &argc, argv);
    if (r != COMMAND_RUN)
        return r;
    if (c.selftest)
        return selftest();
    const char **w = (const char **)argv + 1;
    int count = argc - 1;
    if (count > MAX_WORDS)
        return command_usage(&c, "too many words");
    enum disk_subcommand sub = count == 0 ? DISK_SUB_LIST : disk_parse_subcommand(w[0]);
    if (sub == DISK_SUB_UNKNOWN)
        return command_usage(&c, "no subcommand '%s'", w[0]);
    if (sub == DISK_SUB_HELP)
        return command_usage(&c, "the subcommands");
    int n = count - 1;                      /* words after the subcommand */
    bool fits;
    switch (sub) {
    case DISK_SUB_LIST:      fits = n <= 0; break;
    case DISK_SUB_SHOW:      fits = n == 1; break;
    case DISK_SUB_JOBS:      fits = n == 0; break;
    case DISK_SUB_CANCEL:    fits = n <= 1; break;
    case DISK_SUB_NEW_TABLE: fits = n == 2; break;
    case DISK_SUB_CREATE:    fits = n >= 2 && n <= 4; break;
    case DISK_SUB_DELETE:    fits = n == 1; break;
    case DISK_SUB_FORMAT:    fits = n >= 1 && n <= 3; break;
    case DISK_SUB_MERGE:     fits = n == 2; break;
    case DISK_SUB_RESIZE:    fits = n == 2; break;
    case DISK_SUB_GROW:      fits = n == 1; break;
    case DISK_SUB_CHECK:     fits = n == 1 || (n == 2 && strcmp(w[2], "repair") == 0); break;
    case DISK_SUB_REPAIR:    fits = n == 1; break;
    case DISK_SUB_RETRY:     fits = n == 1; break;
    case DISK_SUB_DISCARD:   fits = n == 1; break;
    default:                 fits = n == 2; break;      /* label, name, type */
    }
    if (!fits)
        return command_usage(&c, "not the words 'disk %s' takes", w[0]);
    bool changes = disk_subcommand_changes(sub);
    if (c.json && changes)
        return command_usage(&c, "--json is for list, show and jobs");
    if (c.preview && !changes)
        return command_usage(&c, "--preview is for the subcommands that change a disk");
    if (changes && !c.preview) {
        struct account_entry me;
        if (identity(&me) != 0 || me.uid != 0) {
            command_error(&c, -EPERM, "only root can change disks ('sudo disk %s ...')", w[0]);
            return command_end(&c);
        }
    }
    /* Ctrl+C while a job is followed: asked to stop, or left running. */
    if (signal_handle(SIGINT, on_interrupt, 0) < 0) {
        command_error(&c, -EIO, "can't take Ctrl+C");
        return command_end(&c);
    }
    if (c.json) {
        if (sub == DISK_SUB_LIST)
            json_list();
        else if (sub == DISK_SUB_SHOW)
            json_show(w[1]);
        else
            json_jobs();
        return command_end(&c);
    }
    switch (sub) {
    case DISK_SUB_LIST:      show_list(); break;
    case DISK_SUB_SHOW:      show_disk(w[1]); break;
    case DISK_SUB_JOBS:      show_jobs(); break;
    case DISK_SUB_CANCEL: {
        uint64_t id = 0;
        for (const char *p = n == 1 ? w[1] : ""; *p; p++) {
            if (*p < '0' || *p > '9' || id > 1000000000000ull) {
                fail("'%s' isn't a job number ('disk jobs' shows them)", w[1]);
                return command_end(&c);
            }
            id = id * 10 + (uint64_t)(*p - '0');
        }
        if (c.preview) {
            say("Would ask job %lu to stop. (--preview: nothing was changed.)\n", id);
            break;
        }
        disk_cancel_job(id);
        break;
    }
    case DISK_SUB_NEW_TABLE: do_new_table(w[1], w[2]); break;
    case DISK_SUB_CREATE:
        do_create(w[1], w[2], n >= 3 ? w[3] : NULL, n >= 4 ? w[4] : NULL);
        break;
    case DISK_SUB_DELETE:    do_delete(w[1]); break;
    case DISK_SUB_FORMAT:
        do_format(w[1], n >= 2 ? w[2] : NULL, n >= 3 ? w[3] : NULL);
        break;
    case DISK_SUB_MERGE:     do_merge(w[1], w[2]); break;
    case DISK_SUB_RESIZE:    do_resize(w[1], w[2]); break;
    case DISK_SUB_GROW:      do_grow(w[1]); break;
    case DISK_SUB_CHECK:     do_check(w[1], n == 2); break;
    case DISK_SUB_REPAIR:    do_repair_table(w[1]); break;
    case DISK_SUB_RETRY:     do_unwritten(w[1], true); break;
    case DISK_SUB_DISCARD:   do_unwritten(w[1], false); break;
    default:                 do_set(sub, w[1], w[2]); break;
    }
    return command_end(&c);
}

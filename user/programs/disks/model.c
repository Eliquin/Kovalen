/*
 * model.c - the Disks app's logic, with no system calls and no drawing:
 * sizes in words, the order of what is on a disk, the map's geometry,
 * which action is possible for the selection (and why not), and what a
 * confirmation says. Everything takes the kernel's description
 * (abi/disk.h) as it came, so `disks --selftest` can feed it made-up
 * layouts and check every answer.
 *
 * MIRRORING THE KERNEL'S RULES
 * action_allowed() and typed_confirmation() follow the rules the kernel
 * enforces (src/fs/diskman.c). They exist so the app can grey a button
 * out and say why BEFORE someone tries; if they ever disagree with the
 * kernel, the kernel wins - its refusal is shown as the job's message -
 * and no disk is harmed either way.
 */
#include "disks.h"

/* ----------------------------------------------------------------- words -- */

void format_size(uint64_t bytes, char *out, size_t size)
{
    static const char *const units[] = { "bytes", "KiB", "MiB", "GiB", "TiB", "PiB" };
    unsigned u = 0;
    uint64_t whole = bytes, rest = 0;           /* rest: the remainder, in 1/1024 */
    while (whole >= 1024 && u < 5) {
        rest = whole % 1024;
        whole /= 1024;
        u++;
    }
    uint64_t tenths = rest * 10 / 1024;
    if (u == 0 || whole >= 100 || tenths == 0)
        snprintf(out, size, "%lu %s", (unsigned long)whole, units[u]);
    else
        snprintf(out, size, "%lu.%lu %s", (unsigned long)whole, (unsigned long)tenths,
                 units[u]);
}

const char *bus_name(uint32_t bus)
{
    switch (bus) {
    case DISK_BUS_SATA:   return "SATA";
    case DISK_BUS_NVME:   return "NVMe";
    case DISK_BUS_USB:    return "USB";
    case DISK_BUS_MEMORY: return "RAM";
    default:              return "Disk";
    }
}

const char *table_name(uint32_t table)
{
    switch (table) {
    case DISK_TABLE_MBR:   return "MBR";
    case DISK_TABLE_GPT:   return "GPT";
    case DISK_TABLE_WHOLE: return "No partition table (one volume)";
    case DISK_TABLE_NONE:  return "Empty (no partition table)";
    default:               return "Unknown contents";
    }
}

const char *fs_name(uint32_t fs)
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
    default:                return "-";
    }
}

const char *const action_names[ACT_COUNT] = {
    [ACT_CREATE] = "Create",          [ACT_DELETE] = "Delete",
    [ACT_FORMAT] = "Format",          [ACT_RESIZE] = "Resize",
    [ACT_MERGE] = "Merge",            [ACT_CHECK] = "Check",
    [ACT_REPAIR] = "Repair",          [ACT_EDIT] = "Properties",
    [ACT_MOUNT] = "Mount",            [ACT_UNMOUNT] = "Unmount",
    [ACT_NEW_TABLE] = "New partition table",
    [ACT_REPAIR_TABLE] = "Repair partition table",
    [ACT_RETRY_WRITES] = "Retry writes",
    [ACT_DISCARD_WRITES] = "Discard",
};

const struct type_choice type_choices_gpt[TYPE_CHOICES_GPT] = {
    { "Basic data (FAT32, Windows)", 0, DISK_GUID_BASIC_DATA },
    { "Linux data", 0, DISK_GUID_LINUX_DATA },
    { "EFI system", 0, DISK_GUID_EFI_SYSTEM },
};
const struct type_choice type_choices_mbr[TYPE_CHOICES_MBR] = {
    { "FAT32 (LBA)", DISK_MBR_FAT32, { 0 } },
    { "NTFS / exFAT", DISK_MBR_NTFS_EXFAT, { 0 } },
    { "Linux", DISK_MBR_LINUX, { 0 } },
    { "EFI system", DISK_MBR_EFI, { 0 } },
};

uint64_t parse_size(const char *text)
{
    /* digits [. digits] [space] [unit: K/M/G/T with optional "iB"/"B"] */
    const char *p = text;
    while (*p == ' ')
        p++;
    uint64_t whole = 0, frac = 0, frac_div = 1;
    bool digits = false;
    while (*p >= '0' && *p <= '9') {
        if (whole > 100000000ull)
            return 0;
        whole = whole * 10 + (uint64_t)(*p++ - '0');
        digits = true;
    }
    if (*p == '.' || *p == ',') {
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
        return 0;
    while (*p == ' ')
        p++;
    uint64_t mib_per_unit = 1;          /* default unit: MiB */
    switch (*p) {
    case 'k': case 'K': mib_per_unit = 0; p++; break;
    case 'm': case 'M': p++; break;
    case 'g': case 'G': mib_per_unit = 1024; p++; break;
    case 't': case 'T': mib_per_unit = 1024 * 1024; p++; break;
    case '\0': break;
    default: return 0;
    }
    if (*p == 'i' || *p == 'I')
        p++;
    if (*p == 'b' || *p == 'B')
        p++;
    while (*p == ' ')
        p++;
    if (*p != '\0' || mib_per_unit == 0)
        return 0;                       /* KiB: less than the 1 MiB unit */
    uint64_t mib = whole * mib_per_unit + frac * mib_per_unit / frac_div;
    if (mib == 0 || mib > (1ull << 32))
        return 0;
    return mib * MIB_SECTORS;
}

/* ----------------------------------------------------------- the items -- */

size_t layout_items(const struct disk_layout *l, bool for_map, struct item *out, size_t max)
{
    size_t n = 0;
    uint32_t parts = l->info.partition_count < DISK_PART_MAX ? l->info.partition_count
                                                             : DISK_PART_MAX;
    uint32_t gaps = l->info.gap_count < DISK_GAP_MAX ? l->info.gap_count : DISK_GAP_MAX;
    uint32_t pi = 0, gi = 0;
    /* Two lists already sorted by start: merge them. */
    while ((pi < parts || gi < gaps) && n < max) {
        bool take_part = gi >= gaps ||
                         (pi < parts && l->parts[pi].start <= l->gaps[gi].start);
        if (take_part) {
            const struct disk_part *p = &l->parts[pi];
            if (!(for_map && (p->flags & DPART_EXTENDED))) {
                out[n].kind = ITEM_PART;
                out[n].index = pi;
                out[n].start = p->start;
                out[n].sectors = p->sectors;
                n++;
            }
            pi++;
        } else {
            out[n].kind = ITEM_GAP;
            out[n].index = gi;
            out[n].start = l->gaps[gi].start;
            out[n].sectors = l->gaps[gi].sectors;
            n++;
            gi++;
        }
    }
    return n;
}

void map_geometry(const uint64_t *sizes, size_t count, int32_t width, int32_t min_w,
                  int32_t gap, int32_t *x, int32_t *w)
{
    if (count == 0)
        return;
    int32_t avail = width - gap * (int32_t)(count - 1);
    if (avail < (int32_t)count)
        avail = (int32_t)count;
    /* Too many to give each the minimum: equal widths. */
    bool fixed[ITEM_MAX];
    size_t n = count < ITEM_MAX ? count : ITEM_MAX;
    if ((int64_t)min_w * (int64_t)n > avail) {
        for (size_t i = 0; i < n; i++)
            w[i] = avail / (int32_t)n;
    } else {
        /* Proportional; those below the minimum get it, and the rest share
         * what is left in proportion - repeated until stable (at most n
         * rounds, since each round fixes at least one more). */
        for (size_t i = 0; i < n; i++)
            fixed[i] = false;
        for (size_t round = 0; round <= n; round++) {
            uint64_t total = 0;
            int32_t space = avail;
            for (size_t i = 0; i < n; i++) {
                if (fixed[i])
                    space -= min_w;
                else
                    total += sizes[i] > 0 ? sizes[i] : 1;
            }
            bool changed = false;
            for (size_t i = 0; i < n; i++) {
                if (fixed[i]) {
                    w[i] = min_w;
                    continue;
                }
                uint64_t size = sizes[i] > 0 ? sizes[i] : 1;
                /* size * space must fit 64 bits: scale both down first
                 * (space < 2^20, so below 2^43 is safe). */
                uint64_t t = total;
                while (t >= (1ull << 43)) {
                    t >>= 1;
                    size >>= 1;
                }
                w[i] = t > 0 ? (int32_t)(size * (uint64_t)(space > 0 ? space : 0) / t) : 0;
                if (w[i] < min_w) {
                    fixed[i] = true;
                    changed = true;
                }
            }
            if (!changed)
                break;
        }
    }
    /* Rounding leaves a few pixels: give them to the widest, so the whole
     * row is exactly `width`. */
    int32_t used = 0;
    size_t widest = 0;
    for (size_t i = 0; i < n; i++) {
        used += w[i];
        if (w[i] > w[widest])
            widest = i;
    }
    w[widest] += avail - used;
    int32_t at = 0;
    for (size_t i = 0; i < n; i++) {
        x[i] = at;
        at += w[i] + gap;
    }
}

/* ----------------------------------------------------------- the rules -- */

const struct disk_part *context_part(const struct context *c)
{
    if (c->layout == NULL || c->item == NULL || c->item->kind != ITEM_PART ||
        c->item->index >= DISK_PART_MAX)
        return NULL;
    return &c->layout->parts[c->item->index];
}

static bool say(char *why, size_t size, const char *text)
{
    if (why != NULL && size > 0)
        strlcpy(why, text, size);
    return false;
}

/* Does anything on the disk hold /home? */
static bool disk_holds_home(const struct disk_layout *l)
{
    return (l->info.flags & DISK_SYSTEM) != 0;
}

const struct disk_part *merge_partner(const struct disk_layout *l, const struct item *item)
{
    if (item == NULL || item->kind != ITEM_PART)
        return NULL;
    struct item items[ITEM_MAX];
    size_t n = layout_items(l, true, items, ITEM_MAX);
    for (size_t i = 0; i < n; i++) {
        if (items[i].kind != ITEM_PART || items[i].index != item->index)
            continue;
        size_t k = i + 1;
        if (k < n && items[k].kind == ITEM_GAP)
            k++;
        if (k < n && items[k].kind == ITEM_PART)
            return &l->parts[items[k].index];
        return NULL;
    }
    return NULL;
}

uint64_t room_after(const struct disk_layout *l, const struct item *item)
{
    if (item == NULL || item->kind != ITEM_PART)
        return 0;
    uint64_t end = item->start + item->sectors;
    for (uint32_t g = 0; g < l->info.gap_count && g < DISK_GAP_MAX; g++) {
        /* Gaps are aligned to 1 MiB; a partition that ends unaligned has
         * a few unusable sectors before its gap. */
        if (l->gaps[g].start >= end && l->gaps[g].start - end < MIB_SECTORS)
            return l->gaps[g].start + l->gaps[g].sectors - end;
    }
    return 0;
}

bool ext4_smaller_than_partition(const struct disk_part *p)
{
    /* Known only unmounted: then fs_bytes is the volume's own size (a
     * mounted one's is what statfs counts). */
    return p->fs == DISK_FS_EXT4 && !(p->flags & DPART_MOUNTED) && p->fs_bytes != 0 &&
           p->fs_bytes / DISK_SECTOR < p->sectors;
}

uint64_t resize_min_sectors(const struct disk_part *p)
{
    if (p->fs == DISK_FS_EXT4)
        return ext4_smaller_than_partition(p) ? p->sectors
                                              : p->sectors + MIB_SECTORS;  /* only grows */
    return FAT32_MIN_SECTORS;
}

bool action_destroys(enum action a)
{
    return a == ACT_DELETE || a == ACT_FORMAT || a == ACT_MERGE || a == ACT_NEW_TABLE ||
           a == ACT_DISCARD_WRITES;
}

static bool may_do(const struct context *c, enum action a, char *why, size_t size)
{
    const struct disk_layout *l = c->layout;
    if (l == NULL)
        return say(why, size, "Choose a disk first");
    const struct disk_info *d = &l->info;
    const struct disk_part *p = context_part(c);
    bool gap = c->item != NULL && c->item->kind == ITEM_GAP;
    /* Retry and discard are what a disk made read-only by failed writes
     * is for: the read-only check does not apply to them. */
    bool writes = a != ACT_CHECK && a != ACT_MOUNT && a != ACT_UNMOUNT &&
                  a != ACT_RETRY_WRITES && a != ACT_DISCARD_WRITES;

    if (!c->root)
        return say(why, size, "Only root can change disks");
    if (c->job_running)
        return say(why, size, "Another disk operation is still running");
    if (d->flags & DISK_BUSY)
        return say(why, size, "This disk is being changed right now");
    if (writes && (d->flags & DISK_READ_ONLY)) {
        char text[96];
        snprintf(text, sizeof text, "Read-only: %s", d->read_only_reason);
        return say(why, size, text);
    }
    bool editable = (d->flags & DISK_EDITABLE) != 0;
    bool table_op = a == ACT_CREATE || a == ACT_DELETE || a == ACT_RESIZE || a == ACT_MERGE ||
                    a == ACT_NEW_TABLE || a == ACT_REPAIR_TABLE;
    if (table_op && a != ACT_NEW_TABLE && disk_holds_home(l))
        return say(why, size, "This disk holds /home: its table can't change while in use");

    switch (a) {
    case ACT_RETRY_WRITES:
    case ACT_DISCARD_WRITES:
        if (!(d->flags & DISK_UNWRITTEN))
            return say(why, size, "This disk has no unwritten data");
        return true;
    case ACT_NEW_TABLE:
        if (disk_holds_home(l))
            return say(why, size, "This disk holds /home: it can't be erased while in use");
        return true;
    case ACT_REPAIR_TABLE:
        if (d->table != DISK_TABLE_GPT ||
            (d->state != DISK_STATE_PRIMARY_BAD && d->state != DISK_STATE_BACKUP_BAD))
            return say(why, size, "Only a GPT with one damaged copy needs repair");
        return true;
    case ACT_CREATE:
        if (!editable)
            return say(why, size, d->table == DISK_TABLE_NONE || d->table == DISK_TABLE_WHOLE
                                      ? "Create a partition table first"
                                      : "This partition table can't be changed");
        if (d->flags & DISK_TABLE_FULL)
            return say(why, size, d->table == DISK_TABLE_MBR
                                      ? "The table is full (MBR holds 4 partitions)"
                                      : "The table is full");
        if (!gap)
            return say(why, size, "Select free space");
        if (c->item->sectors < MIB_SECTORS)
            return say(why, size, "Too little free space");
        return true;
    default:
        break;
    }

    /* Everything else is about one partition (or whole-disk volume). */
    if (p == NULL)
        return say(why, size, gap ? "Select a partition, not free space"
                                  : "Select a partition");
    if (p->flags & DPART_EXTENDED)
        return say(why, size, "An extended partition only holds others");
    bool whole = (p->flags & DPART_WHOLE_DISK) != 0;
    bool fat = p->fs == DISK_FS_FAT32;
    bool any_fat = fat || p->fs == DISK_FS_FAT16 || p->fs == DISK_FS_FAT12;
    bool ext4 = p->fs == DISK_FS_EXT4;
    bool mounted = (p->flags & DPART_MOUNTED) != 0;
    bool system = (p->flags & DPART_SYSTEM) != 0;

    if (table_op && (p->flags & DPART_LOGICAL))
        return say(why, size, "Logical partitions are shown, not changed");
    if (table_op && (whole || !editable))
        return say(why, size, whole ? "There is no partition table"
                                    : "This partition table can't be changed");
    if (system && a != ACT_CHECK && a != ACT_MOUNT && a != ACT_EDIT)
        return say(why, size, "Holds /home: it can't change while in use");

    switch (a) {
    case ACT_DELETE:
        return true;
    case ACT_FORMAT:
        if (p->sectors < FAT32_MIN_SECTORS)
            return say(why, size, "Too small for FAT32 (33 MiB at least)");
        return true;
    case ACT_RESIZE:
        if (!fat && !ext4)
            return say(why, size, "Only FAT32 and ext4 volumes can be resized");
        if (p->flags & DPART_FS_DIRTY)
            return say(why, size, "Not unmounted cleanly: check and repair it first");
        if (ext4 && !ext4_smaller_than_partition(p)) {
            /* ext4 only grows here: into free space right after it. */
            if (p->fs_max_sectors != 0 && p->fs_max_sectors <= p->sectors)
                return say(why, size, "This ext4 volume can't grow any further");
            if (room_after(l, c->item) < MIB_SECTORS)
                return say(why, size, "ext4 only grows, and no free space follows it");
        }
        return true;
    case ACT_MERGE: {
        if (!fat && !ext4)
            return say(why, size, "Only into a FAT32 or ext4 volume");
        if (p->flags & DPART_FS_DIRTY)
            return say(why, size, "Not unmounted cleanly: check and repair it first");
        const struct disk_part *next = merge_partner(l, c->item);
        if (next == NULL)
            return say(why, size, "No partition after this one to merge");
        if (next->flags & (DPART_LOGICAL | DPART_EXTENDED))
            return say(why, size, "The next partition is a logical one");
        if (next->flags & DPART_SYSTEM)
            return say(why, size, "The next partition holds /home");
        if ((next->flags & DPART_PROTECTED) && (p->flags & DPART_PROTECTED))
            return say(why, size, "Both partitions are protected");
        if (p->fs_max_sectors != 0 &&
            next->start + next->sectors - p->start > p->fs_max_sectors) {
            char max[24], text[96];
            format_size(p->fs_max_sectors * DISK_SECTOR, max, sizeof max);
            snprintf(text, sizeof text, "Its %s can only grow to %s", fs_name(p->fs), max);
            return say(why, size, text);
        }
        return true;
    }
    case ACT_CHECK:
        if (!any_fat)
            return say(why, size, "Only FAT volumes can be checked");
        return true;
    case ACT_REPAIR:
        if (!any_fat)
            return say(why, size, "Only FAT volumes can be repaired");
        return true;
    case ACT_EDIT:
        if (d->flags & DISK_READ_ONLY)
            return say(why, size, "Read-only disk");
        if (system)
            return say(why, size, "Holds /home: it can't change while in use");
        return true;
    case ACT_MOUNT:
        if (mounted)
            return say(why, size, "Already mounted");
        if (!any_fat && p->fs != DISK_FS_NTFS && p->fs != DISK_FS_EXFAT &&
            p->fs != DISK_FS_EXT4)
            return say(why, size, "No file system Kovalen can read");
        return true;
    case ACT_UNMOUNT:
        if (!mounted)
            return say(why, size, "Not mounted");
        if (system)
            return say(why, size, "Holds /home of the person logged in");
        return true;
    default:
        return say(why, size, "Not possible");
    }
}

/* Properties only LOOK, so they open for anyone, on any disk - read-only,
 * busy or not - as long as a partition (or whole-disk volume) is chosen.
 * Whether the dialog may also CHANGE something is properties_editable. */
bool action_allowed(const struct context *c, enum action a, char *why, size_t size)
{
    if (a != ACT_EDIT)
        return may_do(c, a, why, size);
    if (c->layout == NULL)
        return say(why, size, "Choose a disk first");
    if (context_part(c) == NULL)
        return say(why, size, c->item != NULL && c->item->kind == ITEM_GAP
                                  ? "Select a partition, not free space"
                                  : "Select a partition");
    return true;
}

bool properties_editable(const struct context *c, char *why, size_t size)
{
    return may_do(c, ACT_EDIT, why, size);
}

/* ------------------------------------------------------- confirmations -- */

static void part_words(const struct disk_part *p, char *out, size_t size)
{
    char total[24];
    format_size(p->sectors * DISK_SECTOR, total, sizeof total);
    char used[48] = "";
    if ((p->flags & DPART_FREE_KNOWN) && p->fs_bytes >= p->fs_free) {
        char amount[24];
        format_size(p->fs_bytes - p->fs_free, amount, sizeof amount);
        snprintf(used, sizeof used, ", %s used", amount);
    }
    char label[48] = "";
    if (p->label[0] != '\0')
        snprintf(label, sizeof label, " \"%s\"", p->label);
    const char *fs = p->fs == DISK_FS_NONE ? "no file system" : fs_name(p->fs);
    snprintf(out, size, "%s (%s, %s%s%s)", p->device[0] ? p->device : "the partition", total,
             fs, label, used);
}

void loss_text(const struct context *c, enum action a, const struct disk_part *other,
               char *out, size_t size)
{
    const struct disk_part *p = context_part(c);
    char what[160], second[160];
    out[0] = '\0';
    if (c->layout == NULL)
        return;
    switch (a) {
    case ACT_DELETE:
        if (p == NULL)
            return;
        part_words(p, what, sizeof what);
        snprintf(out, size, "%s will be deleted. Everything on it is lost.", what);
        break;
    case ACT_FORMAT:
        if (p == NULL)
            return;
        part_words(p, what, sizeof what);
        snprintf(out, size, "Everything on %s will be erased.", what);
        break;
    case ACT_MERGE:
        if (p == NULL || other == NULL)
            return;
        part_words(other, second, sizeof second);
        snprintf(out, size, "%s will be deleted, everything on it lost; %s grows into its "
                 "space and keeps its files.", second, p->device);
        break;
    case ACT_NEW_TABLE: {
        const struct disk_info *d = &c->layout->info;
        char total[24];
        format_size(d->sectors * DISK_SECTOR, total, sizeof total);
        uint32_t n = 0;
        for (uint32_t i = 0; i < d->partition_count && i < DISK_PART_MAX; i++)
            if (!(c->layout->parts[i].flags & DPART_EXTENDED))
                n++;
        if (d->table == DISK_TABLE_NONE)
            snprintf(out, size, "%s (%s) is empty; nothing is lost.", d->name, total);
        else if (d->table == DISK_TABLE_WHOLE)
            snprintf(out, size, "Everything on %s (%s) will be erased: the volume on the "
                     "whole disk is lost.", d->name, total);
        else if (n > 0)
            snprintf(out, size, "Everything on %s (%s) will be erased: all %u partition%s "
                     "and their files.", d->name, total, n, n == 1 ? "" : "s");
        else
            snprintf(out, size, "The partition table of %s (%s) will be replaced; it has "
                     "no partitions.", d->name, total);
        break;
    }
    case ACT_RESIZE:
        if (p == NULL)
            return;
        if (p->fs == DISK_FS_EXT4)
            snprintf(out, size, "%s keeps its files. ext4 volumes only grow here, into free "
                     "space right after it; Kovalen never shrinks them (Linux's resize2fs "
                     "can).", p->device);
        else
            snprintf(out, size, "%s keeps its files. Nothing is ever moved: it can only grow "
                     "into free space right after it, or shrink where nothing is stored.",
                     p->device);
        break;
    case ACT_REPAIR:
        if (p == NULL)
            return;
        snprintf(out, size, "Lost space is freed and broken files are cut where they "
                 "break; what was beyond the break is lost.");
        break;
    case ACT_DISCARD_WRITES: {
        const struct disk_info *d = &c->layout->info;
        char kept[24];
        format_size(d->unwritten_bytes, kept, sizeof kept);
        snprintf(out, size, "%s written to %s could not be written and is kept in memory. "
                 "Discarding it loses it for good: files saved there may be incomplete. "
                 "The disk stays read-only until it is plugged in again.", kept, d->name);
        break;
    }
    default:
        break;
    }
}

const char *typed_confirmation(const struct context *c, enum action a,
                               const struct disk_part *other)
{
    if (c->layout == NULL)
        return NULL;
    const struct disk_part *p = context_part(c);
    switch (a) {
    case ACT_NEW_TABLE: {
        const struct disk_info *d = &c->layout->info;
        bool data = d->table == DISK_TABLE_WHOLE || d->table == DISK_TABLE_UNKNOWN ||
                    d->partition_count > 0 ||
                    (d->table == DISK_TABLE_GPT && d->state != DISK_STATE_OK);
        return data ? d->name : NULL;
    }
    case ACT_DELETE:
    case ACT_FORMAT:
    case ACT_RESIZE:
    case ACT_REPAIR:
        return p != NULL && (p->flags & DPART_PROTECTED) ? p->device : NULL;
    case ACT_DISCARD_WRITES:
        return c->layout->info.name;    /* the kernel asks for it */
    case ACT_MERGE:
        /* The kernel asks the second's name for deleting it, and the
         * first's for resizing it: both protected is not offered. */
        if (other != NULL && (other->flags & DPART_PROTECTED))
            return other->device;
        return p != NULL && (p->flags & DPART_PROTECTED) ? p->device : NULL;
    default:
        return NULL;
    }
}

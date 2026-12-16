/*
 * disks.h - the Disks app: what its parts share.
 *
 * Disks shows every disk with its partitions - a proportional map and a
 * table - and partitions, formats, resizes, checks, mounts and unmounts
 * them. All the real work and every safety check is the kernel's
 * (SYS_DISK, abi/disk.h, src/fs/diskman.c): the app asks, the kernel's
 * disk worker decides and does it in the background. The app only
 * MIRRORS the rules - it greys out what the kernel would refuse and says
 * why - so a mistake here can make the app less helpful, never make a
 * disk less safe.
 *
 *   model.c     pure logic, no system calls, no drawing: sizes in words,
 *               the map's geometry (proportional, with a minimum width),
 *               the list of what is on a disk in order, which action is
 *               possible for what is selected (and why not), what a
 *               confirmation must say will be lost, whether the name has
 *               to be typed. `disks --selftest` (selftest.c) checks it.
 *   ui.c        fonts, icons (bus kinds, lock, actions), the hatched free
 *               space, small drawing helpers.
 *   main.c      the window, the layout, the drawing, input, the dialogs,
 *               the jobs, and the event loop.
 *
 * THE LOOP NEVER WAITS FOR A DISK
 * SYS_DISK's look calls only copy the kernel's description (kept by its
 * watcher thread), and jobs run in the kernel's worker thread: the app
 * asks "how far?" ten times a second and draws a progress bar. A format
 * of a whole disk can take minutes; the window keeps moving, redrawing
 * and answering meanwhile.
 */
#ifndef DISKS_H
#define DISKS_H

#include "kovalen.h"
#include "gfx/gfx.h"
#include "gfx/font.h"
#include "wm/wm.h"
#include "look/look.h"

#define MIB_SECTORS 2048ull         /* 1 MiB, in 512-byte sectors           */
#define FAT32_MIN_SECTORS (33 * MIB_SECTORS)    /* roughly the smallest FAT32 */

/* ------------------------------------------------------------- model.c -- */

/* "512 MiB", "1.5 GiB", "931 GiB" (binary units, at most 3 digits + 1). */
void format_size(uint64_t bytes, char *out, size_t size);

/* What is on a disk, in order: partitions and free gaps. */
enum item_kind { ITEM_PART, ITEM_GAP };
struct item {
    enum item_kind kind;
    uint32_t index;                 /* into layout->parts or layout->gaps   */
    uint64_t start, sectors;
};
#define ITEM_MAX (DISK_PART_MAX + DISK_GAP_MAX)

/*
 * The disk's items by start sector: its partitions (an MBR extended
 * container left out when `for_map`: its logical partitions show instead)
 * and its gaps. A whole-disk volume is one item. Returns how many.
 */
size_t layout_items(const struct disk_layout *l, bool for_map, struct item *out, size_t max);

/*
 * The map's geometry: `count` segments of `sizes` side by side in `width`
 * pixels with `gap` pixels between them. Each is proportional to its size
 * but at least `min_w` wide (if they all fit at that; otherwise equal),
 * and together they fill the width exactly. x[i] and w[i] are filled in.
 */
void map_geometry(const uint64_t *sizes, size_t count, int32_t width, int32_t min_w,
                  int32_t gap, int32_t *x, int32_t *w);

/* The actions, in toolbar order. */
enum action {
    ACT_CREATE, ACT_DELETE, ACT_FORMAT, ACT_RESIZE, ACT_MERGE, ACT_CHECK, ACT_REPAIR,
    ACT_EDIT, ACT_MOUNT, ACT_UNMOUNT, ACT_NEW_TABLE, ACT_REPAIR_TABLE,
    /* The data a failing disk refused, kept in memory (DISK_UNWRITTEN):
     * write it once more, or drop it. */
    ACT_RETRY_WRITES, ACT_DISCARD_WRITES, ACT_COUNT
};
extern const char *const action_names[ACT_COUNT];

/* What the action is applied to (selection) and who asks. */
struct context {
    const struct disk_layout *layout;   /* NULL: no disk selected           */
    const struct item *item;            /* NULL: nothing on it selected      */
    bool root;
    bool job_running;
};

/*
 * Can `a` be done now? If not, `why` gets a short reason ("Only root can
 * change disks", "Read-only: started without the boot option nvme=rw",
 * "Holds /home: log out first"). The kernel checks all of it again.
 */
bool action_allowed(const struct context *c, enum action a, char *why, size_t size);

/* Properties (ACT_EDIT) always open to look; this says whether they may
 * also change the label, name or type now - and if not, why (not root,
 * a read-only disk, a job running...). */
bool properties_editable(const struct context *c, char *why, size_t size);

/* The partition after `item` on the disk (skipping one free gap), or
 * NULL: what MERGE would swallow. */
const struct disk_part *merge_partner(const struct disk_layout *l, const struct item *item);

/* The free space right after the partition (0 if none): how far it can
 * grow. */
uint64_t room_after(const struct disk_layout *l, const struct item *item);

/* An unmounted ext4 volume smaller than its partition (another tool made
 * the partition bigger): it can grow to fill it, at the same size. */
bool ext4_smaller_than_partition(const struct disk_part *p);
/* The smallest size RESIZE may ask for: FAT32's minimum; for ext4, which
 * only grows, a MiB more than now (or the same, to fill its partition). */
uint64_t resize_min_sectors(const struct disk_part *p);

/*
 * What a confirmation must say will be lost, in one sentence, e.g.
 * "Everything on sata1p2 (300 MiB, FAT32 "PHOTOS", 120 MiB used) will be
 * erased." `other` is MERGE's second partition (else NULL).
 */
void loss_text(const struct context *c, enum action a, const struct disk_part *other,
               char *out, size_t size);

/* The name that must be typed to confirm, or NULL if a click will do:
 * a protected partition's device name; the disk's name for a new table
 * over data. Mirrors the kernel's rule (abi/disk.h). */
const char *typed_confirmation(const struct context *c, enum action a,
                               const struct disk_part *other);

/* Is this action one that destroys data (the red button)? */
bool action_destroys(enum action a);

/* The selected partition (NULL for a gap or nothing). */
const struct disk_part *context_part(const struct context *c);

/* The partition types offered (create / change type). */
struct type_choice {
    const char *name;
    uint32_t    mbr_type;
    uint8_t     guid[16];
};
#define TYPE_CHOICES_GPT 3
#define TYPE_CHOICES_MBR 4
extern const struct type_choice type_choices_gpt[TYPE_CHOICES_GPT];
extern const struct type_choice type_choices_mbr[TYPE_CHOICES_MBR];

/* A size typed in MiB ("512", "1.5G", "2 GiB", "300M"): sectors, or 0 if
 * it can't be read. Whole MiB (rounded down). */
uint64_t parse_size(const char *text);

/* The bus as a word ("SATA", "NVMe", "USB", "RAM", "Disk"). */
const char *bus_name(uint32_t bus);
/* The table as a word ("GPT", "MBR", "No partition table", ...). */
const char *table_name(uint32_t table);
/* The file system as a word ("FAT32", "NTFS", "BitLocker", "-"). */
const char *fs_name(uint32_t fs);

/* selftest.c: 0 if every check passed. */
int selftest_run(const char *disk);
/* The whole window drawn into `s` for the given disks and the first one's
 * layout (main.c; the reference pictures). 0 or -EINVAL. */
int disks_picture(struct gfx_surface *s, const struct disk_info *disks, size_t count,
                  const struct disk_layout *layout, int item);

/* -------------------------------------------------------------- ui.c -- */

#define COLOR_TEXT      LOOK_TEXT
#define COLOR_TEXT_2    LOOK_TEXT_2
#define COLOR_TEXT_3    LOOK_TEXT_3
#define COLOR_ACCENT    LOOK_ACCENT
#define COLOR_DANGER    LOOK_DANGER
#define COLOR_WARNING   LOOK_WARNING
#define COLOR_GOOD      LOOK_GOOD

struct fonts {
    const struct gfx_font *small;   /* 11 */
    const struct gfx_font *normal;  /* 13 */
    const struct gfx_font *bold;    /* 13 semibold */
    const struct gfx_font *medium;  /* 16 semibold */
    const struct gfx_font *title;   /* 20 semibold */
};
extern struct fonts fonts;
void ui_init(void);

/* The colour of a partition in the map, by file system and kind. */
uint32_t part_color(const struct disk_part *p);
/* Free space: diagonal hatching over a dark ground. */
void draw_hatched(struct gfx_surface *s, struct gfx_rect r, uint32_t ground, uint32_t line);

/* Icons, size x size at (x, y). */
void icon_bus(struct gfx_surface *s, int32_t x, int32_t y, int32_t size, uint32_t bus,
              uint32_t color);
void icon_lock(struct gfx_surface *s, int32_t x, int32_t y, int32_t size, uint32_t color);
void icon_shield(struct gfx_surface *s, int32_t x, int32_t y, int32_t size, uint32_t color);
void icon_action(struct gfx_surface *s, int32_t x, int32_t y, int32_t size, enum action a,
                 uint32_t color);
void icon_close(struct gfx_surface *s, int32_t x, int32_t y, int32_t size, uint32_t color);

#endif

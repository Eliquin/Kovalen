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
 *               the list of what is on a disk in order, which action is
 *               possible for what is selected (and why not), what a
 *               confirmation must say will be lost, whether the name has
 *               to be typed. `disks --selftest` (selftest.c) checks it.
 *   ui.c        the map's colours and the icons (bus kinds, lock,
 *               actions).
 *   view.c      the window through the toolkit (kui, TK4c): the tool bar
 *               of tool buttons, the disks as a list, the partition map as
 *               a share bar, the table as a list, the dialogs and the menu;
 *               Disks' own looks (its disk items, banners, map faces) are
 *               painters and a style class.
 *   main.c      the state, what the kernel says, the jobs, the dialogs'
 *               rules, update (every message) and main.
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
#include "kui/kui.h"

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
/* The kernel's answers as hostile input (audit 17, D2): the counts cut to
 * the arrays they index and every string ended, so no later loop or %s
 * can run past them. disk_clean_info for one disk of disk_list. */
void disk_clean_info(struct disk_info *d);
void disk_clean_layout(struct disk_layout *l);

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
 * layout, through the toolkit without a screen (main.c; the reference
 * pictures). 0, -EINVAL, or the toolkit's error. */
int disks_picture(struct gfx_surface *s, const struct disk_info *disks, size_t count,
                  const struct disk_layout *layout, int item,
                  const struct kui_choices *choices);

/* ------------------------------------------------ the app (main, view) -- */

#define TOOLBAR_H      48
#define SIDEBAR_W      250
#define STATUS_H       28
#define DISK_ROW_H     58
#define HEADER_H       76
#define BANNER_H       34
#define MAP_H          64
#define ROW_H          30
#define WINDOW_W       1020
#define WINDOW_H       660
#define DIALOG_W       500

enum dialog_kind { DLG_NONE, DLG_CONFIRM, DLG_CREATE, DLG_RESIZE, DLG_EDIT, DLG_NEW_TABLE };

#define FIELD_MAX 4
struct field {
    const char *label;
    char        text[80];
    size_t      max;                /* bytes allowed (< sizeof text)        */
    bool        typed_name;         /* the "type the name" field            */
};

struct dialog {
    enum dialog_kind kind;
    enum action action;
    uint32_t generation;            /* a new dialog gets new keys (focus)   */
    char   title[96];
    char   body[1024];
    char   hint[160];               /* under the fields (ranges, ...)       */
    char   error[160];              /* what's wrong with what was typed     */
    struct field fields[FIELD_MAX];
    int    field_count;
    bool   format, mount;           /* CREATE's switches                     */
    bool   show_switches;
    bool   show_type;
    int    type_index, type_count, type_original;
    bool   gpt;                     /* NEW_TABLE's choice                    */
    bool   view_only;               /* Properties that may only be looked at:
                                       no OK button, Cancel says "Close"  */
    const char *typed;              /* the name to type, or NULL             */
    char   typed_buf[DISK_NAME_MAX];
    /* What it applies to, as seen when it opened. */
    struct disk_request req;
    uint64_t plug;                  /* the disk's plug number when it opened
                                     * (abi/disk.h, THAT VERY DISK; 0 none):
                                     * OK sends this one, never the plug of
                                     * whatever disk has the name by then */
    uint64_t min_sectors, max_sectors;
    bool   same_size_ok;            /* RESIZE: an ext4 volume smaller than its
                                       partition grows to fill it          */
};

/* Everything the window shows; main.c changes it, view.c only reads it. */
struct disks_app {
    bool     root;
    bool     standalone;            /* no desktop: our own title and close  */

    struct disk_status status;
    bool     have_status;
    struct disk_info disks[DISK_MAX];
    size_t   disk_count;
    int      disk;                  /* selected disk (index), -1             */
    char     disk_name[DISK_NAME_MAX];
    struct disk_layout layout;
    bool     have_layout;
    uint64_t layout_plug;           /* the described disk's plug number
                                     * (abi/disk.h, THAT VERY DISK): jobs
                                     * go to that disk only (review r3) */
    /* The last read's plug number even when its layout couldn't be read
     * (the same before and after; 0: no answer, or the disk is gone), and
     * that read's error (0: read). A dialog whose disk still has its plug
     * stays open through a read that failed (audit 17 review L-4, K1696). */
    uint64_t read_plug;
    int      read_error;
    struct item items[ITEM_MAX];    /* table rows (with extended containers) */
    size_t   item_count;
    int      item;                  /* selected row, -1                      */
    uint64_t item_start;            /* ... remembered by where it starts     */
    struct item map[ITEM_MAX];      /* the map's shares (logical ones instead
                                       of their extended container)       */
    size_t   map_count;

    /* The job running (started by us). */
    uint64_t job_id;
    struct disk_job job;
    bool     job_active;
    int      job_timer;             /* kui timer id, 0 none                  */

    char     message[300];
    bool     message_error;
    int      message_timer;

    /* The context menu: what it offers, where it opens (window pixels). */
    bool     menu_open;
    uint32_t menu_generation;
    int32_t  menu_x, menu_y;
    enum action menu_items[ACT_COUNT];
    int      menu_count;

    struct dialog dlg;
    uint64_t version;               /* the painters' drawings changed       */
};
extern struct disks_app app;

/* Messages (kui_msg's .msg). */
enum {
    MSG_KEYS = 1,                   /* keys no element used                  */
    MSG_START,                      /* posted by setup: after the first frame */
    MSG_CLOSE,                      /* the window's X                        */
    MSG_QUIT,                       /* Ctrl+Q, the standalone close button   */
    MSG_POLL,                       /* the timer: has anything changed?      */
    MSG_JOB,                        /* the timer while a job runs            */
    MSG_MESSAGE_GONE,               /* the timer: the message has been read  */
    MSG_REFRESH,                    /* F5                                    */
    MSG_CHOICES,                    /* the person's theme or scale changed   */
    MSG_ACTION,                     /* a tool button, banner button, command
                                       or menu item: .value the action     */
    MSG_DISK,                       /* the disk list                         */
    MSG_PART,                       /* the map: .value the share's place     */
    MSG_ROW,                        /* the table                             */
    MSG_MENU,                       /* the menu layer (dismissed)            */
    MSG_DLG,                        /* the dialog layer (Esc)                */
    MSG_DLG_OK, MSG_DLG_CANCEL, MSG_DLG_FORMAT, MSG_DLG_MOUNT, MSG_DLG_TYPE,
    MSG_DLG_GPT, MSG_DLG_MBR,
    MSG_DLG_FIELD,                  /* + the field's index                   */
};

/* main.c, for view.c */
struct context disks_context(void);
bool disks_allowed(enum action a, char *why, size_t size);
const struct disk_part *disks_selected_part(void);
enum action disks_mount_action(void);
bool disks_job_running(void);
const char *disks_ok_label(enum action a);
/* The app's update (kui's), and for the self-test: the state filled from
 * made-up disks (no system calls; 0 or -EINVAL) and a setup with the
 * looks but no poll. */
void disks_update(kui_app *a, void *state, const struct kui_msg *m, void *user);
int  disks_fill(const struct disk_info *disks, size_t count, const struct disk_layout *layout,
                int item);
int  disks_picture_setup(kui_app *a, void *user);
/* The plug number disks_fill gives its made-up disk (the self-test moves
 * app.layout_plug off it to play a stick swapped under an open dialog),
 * and what load_layout runs after every read: an open dialog whose disk
 * is no longer the one it was opened on is closed, nothing done. */
#define DISKS_FILL_PLUG 0x4b0000000001ull
void disks_layout_loaded(void);
/* view.c */
void disks_view(kui_ui *ui, const void *state, void *user);
int  disks_templates(kui_app *a);
void disks_view_free(void);
/* The ids the self-test and the focus need: path of keys from the root. */
kui_id disks_id(const char *const *path, size_t count);

/* -------------------------------------------------------------- ui.c -- */

/* The colour of a partition in the map, by file system and kind. */
uint32_t part_color(const struct disk_part *p);

/* Icons, size x size at (x, y). */
void icon_bus(struct gfx_surface *s, int32_t x, int32_t y, int32_t size, uint32_t bus,
              uint32_t color);
void icon_lock(struct gfx_surface *s, int32_t x, int32_t y, int32_t size, uint32_t color);
void icon_shield(struct gfx_surface *s, int32_t x, int32_t y, int32_t size, uint32_t color);
void icon_action(struct gfx_surface *s, int32_t x, int32_t y, int32_t size, enum action a,
                 uint32_t color);
void icon_close(struct gfx_surface *s, int32_t x, int32_t y, int32_t size, uint32_t color);

#endif

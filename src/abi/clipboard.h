/*
 * abi/clipboard.h - the system clipboard, as programs see it (the system
 * calls SYS_CLIPBOARD_*; proc/clipboard.h explains the design, and
 * user/include/clipboard.h has the easy functions programs use).
 *
 * Shared by the kernel and the programs: only fixed-size types.
 */
#ifndef ABI_CLIPBOARD_H
#define ABI_CLIPBOARD_H

#include <stdint.h>

/* Formats. A clip holds each at most once. */
#define CLIPBOARD_TEXT      1u      /* UTF-8 text, no NUL bytes               */
#define CLIPBOARD_FILES     2u      /* absolute paths, '\n' between them      */
#define CLIPBOARD_IMAGE     3u      /* a picture: a whole BMP file ("BM...")  */
#define CLIPBOARD_FORMATS   3u      /* the highest format number              */

/* Flags of a clip. */
#define CLIPBOARD_CUT       (1u << 0)   /* the files are to be MOVED (Cut)    */
#define CLIPBOARD_FLAGS     CLIPBOARD_CUT   /* v1's flags (frozen in its lock)    */
/* Never kept in the clipboard history: what a program copies that must
 * not be remembered (a password it shows, a key). kui's password fields
 * never copy at all (user/kui/edit.c). New code checks against
 * CLIPBOARD_FLAGS_KNOWN. */
#define CLIPBOARD_PRIVATE   (1u << 1)
#define CLIPBOARD_FLAGS_KNOWN (CLIPBOARD_CUT | CLIPBOARD_PRIVATE)

/* Limits. The clipboard holds the bytes of text and pictures; files of
 * any size (a 4 GB film, an archive) go by their paths (CLIPBOARD_FILES)
 * and Paste copies the files themselves.
 *
 * What the kernel holds: CLIPBOARD_ITEM_LIMIT per format (a 4K screen as
 * a BMP is 25 MB; owner, 25 December 2026) and CLIPBOARD_TOTAL_LIMIT per
 * clip - and only while the machine has the memory for it: all clips,
 * old ones still being read included, may hold a quarter of RAM at most
 * (proc/clipboard.c), else -ENOMEM.
 *
 * CLIPBOARD_ITEM_MAX / _TOTAL_MAX are version 1's limits, frozen in its
 * lock (src/abi/interface/v1.lock): an app built before the raise never
 * stores more, and its library reads clips of any size. New code uses
 * the _LIMIT names. */
#define CLIPBOARD_ITEM_MAX  (4u << 20)  /* v1: bytes per format               */
#define CLIPBOARD_TOTAL_MAX (8u << 20)  /* v1: bytes per clip, all formats    */
#define CLIPBOARD_ITEM_LIMIT  (64u << 20)   /* bytes per format               */
#define CLIPBOARD_TOTAL_LIMIT (128u << 20)  /* bytes per clip, all formats    */

/* One format to store (SYS_CLIPBOARD_SET takes an array of them). */
struct clipboard_item {
    uint32_t format;                /* CLIPBOARD_TEXT, ...                    */
    uint32_t reserved;              /* 0                                      */
    uint64_t data;                  /* the program's address of the bytes     */
    uint64_t size;                  /* how many                               */
};

/* What is on the clipboard (SYS_CLIPBOARD_INFO). */
struct clipboard_info {
    uint64_t sequence;              /* grows with every change; 0 = never set */
    uint32_t formats;               /* bit (1 << format) for each one there   */
    uint32_t flags;                 /* CLIPBOARD_CUT, ...                     */
    uint64_t size[CLIPBOARD_FORMATS + 1];   /* bytes of each format (by number) */
    int64_t  owner_pid;             /* who set it (0: the kernel or the shell) */
    uint32_t owner_uid;             /* ...as which account                    */
    uint32_t reserved;
};

/*
 * THE HISTORY (SYS_CLIPBOARD_HISTORY; Settings > Clipboard; proc/clipboard.c
 * "THE HISTORY"). Off unless the person turns it on. While on, each clip
 * the person copies is kept - the same immutable bytes, no copy - newest
 * first, up to `max_items` (pinned ones besides, at most
 * CLIPBOARD_HISTORY_PINS_MAX), so it can be pasted again. Never kept: a
 * clip marked CLIPBOARD_PRIVATE, one bigger than CLIPBOARD_HISTORY_ITEM_MAX
 * in all (it is still copied and pasted as usual), anything copied while
 * the history is off. All of it together holds at most
 * CLIPBOARD_HISTORY_BYTES_MAX; the oldest unpinned items go first. Each
 * item belongs to the account that copied it, and every call sees only the
 * caller's own; like the clipboard, only the person logged in may use it,
 * and agents not at all (the agent gate). At log-out the history is
 * switched off, and - with `clear_at_logout` - the items not pinned are
 * forgotten; pinned items stay (in memory: a restart forgets them).
 *
 * Ops (arguments a call does not use must be 0, else -EINVAL):
 *   CONFIG_GET (struct clipboard_history_config *out)            -> 0
 *   CONFIG_SET (const struct clipboard_history_config *in)       -> 0
 *              enabled and clear_at_logout 0 or 1, max_items 1 to
 *              CLIPBOARD_HISTORY_MAX; turning it off forgets the items
 *              not pinned
 *   LIST       (struct clipboard_history_entry *out, uint64_t max)
 *              -> how many items there are (newest first; at most `max`
 *              copied; max 0 counts)
 *   RESTORE    (uint64_t id) -> the new clip's sequence: the item is the
 *              clip again ("paste again"; a cut comes back as a copy) and
 *              moves to the top, as the newest
 *   PIN        (uint64_t id, uint64_t on)  -> 0; -ENOSPC past the pins' limit
 *   DELETE     (uint64_t id)               -> 0
 *   CLEAR      (uint64_t pinned_too)       -> how many were forgotten
 * An id is the clip's sequence number when it was copied (RESTORE gives a
 * new one); -ENOENT if the caller has no item with that id.
 */
#define CLIPBOARD_HISTORY_CONFIG_GET 0u
#define CLIPBOARD_HISTORY_CONFIG_SET 1u
#define CLIPBOARD_HISTORY_LIST       2u
#define CLIPBOARD_HISTORY_RESTORE    3u
#define CLIPBOARD_HISTORY_PIN        4u
#define CLIPBOARD_HISTORY_DELETE     5u
#define CLIPBOARD_HISTORY_CLEAR      6u
#define CLIPBOARD_HISTORY_OP_COUNT   7u

#define CLIPBOARD_HISTORY_MAX       100u        /* items not pinned, at most   */
#define CLIPBOARD_HISTORY_PINS_MAX  25u
#define CLIPBOARD_HISTORY_ITEM_MAX  (4u << 20)  /* one clip, all formats       */
#define CLIPBOARD_HISTORY_BYTES_MAX (64u << 20) /* every item together         */
#define CLIPBOARD_HISTORY_PREVIEW   128u        /* with its '\0'               */

struct clipboard_history_config {
    uint32_t enabled;               /* 0 or 1                                 */
    uint32_t max_items;             /* 1 to CLIPBOARD_HISTORY_MAX             */
    uint32_t clear_at_logout;       /* 0 or 1                                 */
    uint32_t reserved;              /* 0                                      */
};

struct clipboard_history_entry {
    uint64_t id;                    /* the clip's sequence                    */
    int64_t  copied;                /* when, Unix time (0: the clock unknown) */
    uint64_t size[CLIPBOARD_FORMATS + 1];   /* bytes of each format           */
    uint32_t formats;               /* bit (1 << format) for each one there   */
    uint32_t flags;                 /* CLIPBOARD_CUT as it was copied         */
    uint32_t pinned;                /* 0 or 1                                 */
    uint32_t reserved;
    /* The text's (or the files') start: control characters as spaces, a
     * UTF-8 character never cut in half, '\0'-ended. "" for a picture. */
    char     preview[CLIPBOARD_HISTORY_PREVIEW];
};

_Static_assert(sizeof(struct clipboard_item) == 24, "ABI: clipboard_item");
_Static_assert(sizeof(struct clipboard_history_config) == 16, "ABI: clipboard_history_config");
_Static_assert(sizeof(struct clipboard_history_entry) == 192, "ABI: clipboard_history_entry");
_Static_assert(sizeof(struct clipboard_info) == 64, "ABI: clipboard_info");

#endif

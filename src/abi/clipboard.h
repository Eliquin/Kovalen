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
#define CLIPBOARD_FLAGS     CLIPBOARD_CUT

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

_Static_assert(sizeof(struct clipboard_item) == 24, "ABI: clipboard_item");
_Static_assert(sizeof(struct clipboard_info) == 64, "ABI: clipboard_info");

#endif

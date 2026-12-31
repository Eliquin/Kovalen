/*
 * clipboard.h - Cut, Copy and Paste between programs: the system
 * clipboard, made easy.
 *
 *     clipboard_put_text("hello", 5);             Copy
 *     char *text = clipboard_get_text(&length);   Paste (free() it)
 *     if (clipboard_has(CLIPBOARD_TEXT)) ...      may Paste be offered?
 *
 *     const char *paths[] = { "/disk/a.txt", "/disk/pics" };
 *     clipboard_put_files(paths, 2, true);        Cut two items
 *     struct clipboard_files f;
 *     clipboard_get_files(&f);                    ...and paste them
 *     clipboard_files_free(&f);
 *
 *     clipboard_put_image(bmp, size);             Copy a picture (BMP bytes)
 *     void *bmp = clipboard_get_image(&size, &e); ...and paste it (free() it)
 *
 * There is one clipboard for the whole computer, kept by the kernel (see
 * src/proc/clipboard.h for why): what one program copies, every other can
 * paste - also after the copying program has quit, and also after the
 * desktop restarted. Copying files stores them as text too, so pasting
 * into Notepad gives their paths, as in Linux file managers.
 *
 * Every function is safe to call at any time: on any problem (no memory,
 * the clipboard changed while reading, nothing there) it says so with its
 * return value and leaves the clipboard as it was.
 */
#ifndef KOVALEN_CLIPBOARD_H
#define KOVALEN_CLIPBOARD_H

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include "kovalen.h"

/* Replace the clipboard with this text (UTF-8, no NUL bytes; `length`
 * bytes). 0, or -EINVAL (a NUL byte), -EFBIG (over CLIPBOARD_ITEM_LIMIT, 64 MB),
 * -ENOMEM. */
int   clipboard_put_text(const char *text, size_t length);

/* The clipboard's text, NUL-terminated, in memory from malloc() - free()
 * it. *length (may be NULL) gets its length. NULL if there is no text
 * (errno-style reason in *error if not NULL: -ENOENT nothing, -ENOMEM). */
char *clipboard_get_text(size_t *length, int *error);

/* Replace the clipboard with these files and folders (absolute paths),
 * to be moved if `cut`, else copied. Also stores them as text, one per
 * line. 0, or -EINVAL (no paths, one not absolute or too long), -EFBIG,
 * -ENOMEM. Returns the clip's sequence number in *sequence if not NULL. */
int   clipboard_put_files(const char *const *paths, size_t count, bool cut,
                          uint64_t *sequence);

/* Files from the clipboard. */
struct clipboard_files {
    char   **paths;             /* `count` absolute paths                   */
    size_t   count;
    bool     cut;               /* to be moved (Cut), not copied            */
    uint64_t sequence;          /* the clip they came from (clipboard_clear) */
    char    *storage_;          /* (the paths point into this)              */
};
/* 0 and *out filled in (clipboard_files_free() it), or -ENOENT (no
 * files on the clipboard), -ENOMEM, -EIO, -EAGAIN (it kept changing), or
 * -EINVAL: the clip is not a list of absolute paths (some program put an
 * empty or relative entry, a NUL, or one of FILE_PATH_MAX or longer). */
int   clipboard_get_files(struct clipboard_files *out);
void  clipboard_files_free(struct clipboard_files *files);

/* Replace the clipboard with a picture: the bytes of a BMP file (Paint
 * makes them with gfx_bmp_encode). 0, or -EINVAL (not a BMP), -EFBIG
 * (over CLIPBOARD_ITEM_LIMIT, 64 MB: copy a smaller part), -ENOMEM. */
int   clipboard_put_image(const void *bmp, size_t size);

/* The clipboard's picture, as BMP file bytes in memory from malloc() -
 * free() it; *size gets their number. NULL if there is none (-ENOENT in
 * *error), or -ENOMEM. Decode it as untrusted (gfx_bmp_info first). */
void *clipboard_get_image(size_t *size, int *error);

/* Is there something in `format` (CLIPBOARD_TEXT, CLIPBOARD_FILES,
 * CLIPBOARD_IMAGE)? */
bool  clipboard_has(uint32_t format);
/* The current sequence number: changes whenever the clipboard does. */
uint64_t clipboard_sequence(void);
/* Empty the clipboard if it still holds the clip `sequence` (0: always).
 * 0, or -EAGAIN when something else was copied since. */
int   clipboard_clear(uint64_t sequence);

/* The same as clipboard_put_text, marked CLIPBOARD_PRIVATE: pasted as
 * usual, never kept in the clipboard's history (a password a program
 * shows on purpose, a key). */
int   clipboard_put_text_private(const char *text, size_t length);

/* THE HISTORY (abi/clipboard.h): the person's own, off unless they turn
 * it on (Settings > Clipboard). Each returns what the op does, or a
 * negative errno (-EPERM: not the person logged in; -EACCES: an agent). */
int   clipboard_history_config(struct clipboard_history_config *out);
int   clipboard_history_configure(const struct clipboard_history_config *in);
/* Newest first, at most `max` into `out`: how many there are. */
long  clipboard_history_list(struct clipboard_history_entry *out, size_t max);
/* Make item `id` the clip again (paste again): the new sequence. */
int64_t clipboard_history_restore(uint64_t id);
int   clipboard_history_pin(uint64_t id, bool on);
int   clipboard_history_delete(uint64_t id);
/* Forget the items (the pinned ones too if `pinned_too`): how many. */
long  clipboard_history_clear(bool pinned_too);

#endif

/*
 * clipboard.h - the system clipboard: one place every program shares for
 * Cut, Copy and Paste.
 *
 * WHERE IT LIVES, AND WHY IN THE KERNEL
 * On Windows the clipboard is part of the window system (win32k), on
 * Linux the X server or Wayland compositor keeps track of it. Kovalen
 * keeps it in the kernel, behind four system calls, because that makes it
 * the most robust choice here:
 *   - it works with and without the desktop (console programs, the shell);
 *   - it survives the desktop crashing and being restarted - what you
 *     copied is still there;
 *   - no program has to stay alive to "own" it: X11's clipboard is gone
 *     when the program that copied quits; this one isn't.
 *
 * WHAT IT HOLDS
 * One CLIP at a time, in one or more FORMATS - the same thing said in
 * different ways, like Windows' clipboard formats. Copying files in Files
 * stores CLIPBOARD_FILES (the paths, for pasting files) AND CLIPBOARD_TEXT
 * (the same paths as text, for pasting into Notepad). Every Cut or Copy
 * replaces the whole clip, all formats at once, atomically: a program that
 * reads never sees half of an old clip and half of a new one.
 *
 *   CLIPBOARD_TEXT    UTF-8 text without NUL bytes
 *   CLIPBOARD_FILES   absolute paths, one per line ('\n' between them)
 *   CLIPBOARD_IMAGE   a picture, as the bytes of a BMP file (Paint's Copy).
 *                     The kernel only checks it starts like one; the
 *                     programs that paste it decode it as untrusted data
 *                     (gfx/bmp.h), exactly like a file from the disk.
 *
 * The clip has FLAGS (CLIPBOARD_CUT: the files are to be moved, not
 * copied) and a SEQUENCE number that grows with every change - a program
 * can tell "is this still what I put there?" (Files clears the clip after
 * pasting what was cut - but only if nobody copied something new in the
 * meantime: clipboard_clear(sequence)).
 *
 * The data is immutable once stored and reference-counted: a Paste copies
 * it out WITHOUT holding the clipboard's lock, so a slow reader (or one
 * whose buffer faults) never holds up a Copy elsewhere.
 *
 * Limits: CLIPBOARD_ITEM_LIMIT (64 MB) per format, CLIPBOARD_TOTAL_LIMIT
 * (128 MB) per clip, and all clips alive together a quarter of RAM
 * (clipboard.c, THE MEMORY). Files of any size go by their paths.
 */
#ifndef PROC_CLIPBOARD_H
#define PROC_CLIPBOARD_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "abi/clipboard.h"

/* One format of a clip to store, from kernel memory. */
struct clipboard_part {
    uint32_t    format;         /* CLIPBOARD_TEXT, ... */
    const void *data;
    size_t      size;
};

/* May account `uid` use the clipboard? Only the person logged in: the
 * clip is theirs (it is emptied when they log out), and no program of
 * another account - a service, another user's background program, an
 * account reached with `su` - may read or replace it. With nobody logged
 * in, root only. The syscalls and the shell's `clip` ask this first. */
bool clipboard_may_use(uint32_t uid);

/*
 * Replace the clip with `count` parts (each format at most once; count 0
 * empties the clipboard) and `flags`. `pid` and `uid` say who did it
 * (shown by clipboard_info; pid 0 = the kernel or the shell). Returns the
 * new sequence number (> 0), or -EINVAL (unknown format or flag, a format
 * twice, text with a NUL byte, file lines that aren't absolute paths, an
 * image that isn't a BMP),
 * -EFBIG (over the limits), -ENOMEM (no room: a quarter of RAM held by
 * clips already, or kmalloc failed); -EFAULT if `from_user` (the parts' data are
 * a program's addresses) and one can't be read.
 */
int64_t clipboard_set(const struct clipboard_part *parts, size_t count, uint32_t flags,
                      int64_t pid, uint32_t uid, bool from_user);

/*
 * Copy format `format` of the clip into `buffer` (at most `capacity`
 * bytes; buffer may be NULL with capacity 0 to ask the size). Returns the
 * FULL size of that format - larger than `capacity` means the buffer was
 * too small and only the start was copied - or -ENOENT (the clip has no
 * such format), -EINVAL (no such format at all). *sequence_out (may be
 * NULL) gets the sequence of the clip it came from.
 *
 * `to_user`: `buffer` is a program's address (copied with copy_to_user,
 * -EFAULT if that fails).
 */
int64_t clipboard_get(uint32_t format, void *buffer, size_t capacity, uint64_t *sequence_out,
                      bool to_user);

/* What is on the clipboard now (struct clipboard_info, abi/clipboard.h). */
void clipboard_info(struct clipboard_info *out);

/*
 * Empty the clipboard - if its sequence is still `expected` (0: whatever
 * it is). 0, or -EAGAIN if something else was copied meanwhile (then it
 * stays). Emptying counts as a change: the sequence grows.
 */
int clipboard_clear(uint64_t expected);

/* Bytes held by every blob alive now (the clip, old ones still being
 * read, new ones being made). For tests and `clip`. */
uint64_t clipboard_held(void);

/* THE HISTORY (abi/clipboard.h). Every call is about account `uid`'s
 * items only; the system call checks clipboard_may_use first. Same
 * returns as the ops there. `out` of LIST is kernel memory. */
int     clipboard_history_config_get(struct clipboard_history_config *out, uint32_t uid);
int     clipboard_history_config_set(const struct clipboard_history_config *in, uint32_t uid);
int64_t clipboard_history_list(struct clipboard_history_entry *out, size_t max, uint32_t uid);
int64_t clipboard_history_restore(uint64_t id, int64_t pid, uint32_t uid);
int     clipboard_history_pin(uint64_t id, bool on, uint32_t uid);
int     clipboard_history_delete(uint64_t id, uint32_t uid);
int64_t clipboard_history_clear(uint32_t uid, bool pinned_too);
/* The session of `uid` ends: the history is switched off, and its
 * unpinned items are forgotten if the person chose so. */
void    clipboard_history_logout(uint32_t uid);
/* `uid`'s session begins (session.c): every item that isn't theirs is
 * forgotten, pinned ones too. */
void    clipboard_history_login(uint32_t uid);
/* Bytes the history's items hold (tests, `clip`). */
uint64_t clipboard_history_bytes(void);

/* Tests only: cap what all blobs may hold at `cap` bytes (0: a quarter
 * of RAM again). */
void clipboard_test_held_cap(uint64_t cap);

#endif

/*
 * choose.h - checking the file chooser's messages (wm/protocol.h, "THE
 * SYSTEM FILE CHOOSER"; TK5a).
 *
 * The same checks run on every side of a request: the desktop on what a
 * program asks (WM_CHOOSE, WM_CHOOSE_PATH) and on what its portal
 * answers (WM_PORTAL_PATH, WM_PORTAL_ANSWER), and the wm library on what
 * the desktop hands back (WM_EV_CHOSEN_PATH, WM_EV_CHOSEN). Pure: no
 * system calls, so the host fuzzer runs them as they are
 * (tools/fuzz/kui/fuzz_kui_choose.c).
 */
#ifndef WM_CHOOSE_H
#define WM_CHOOSE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "wm/protocol.h"

/* One piece of a path (a struct wm_path_piece of `size` bytes as it
 * came) into path[FILE_PATH_MAX]; *got is how far the path reaches so
 * far. False, with nothing written, for a piece that is cut short, longer
 * than WM_PATH_PIECE or would reach past the path's last byte. */
bool wm_path_piece_take(const struct wm_path_piece *m, size_t size, char *path, uint32_t *got);

/* Is the path in path[FILE_PATH_MAX] whole: `length` bytes announced,
 * exactly that many arrived (got), absolute, no '\0' inside? On true the
 * path is ended with '\0' at `length`. */
bool wm_path_piece_whole(char *path, uint32_t got, uint32_t length);

/* A WM_CHOOSE's own fields: a known mode, the reserved bytes 0, the name
 * and types each ended inside their field with no control characters,
 * types "txt md" (lowercase letters and digits, single spaces between),
 * and a name that is a name ("" for none; no '/', not "." or "..").
 * WM_CHOOSE_ROOT: a known action, an option only where it has one, no
 * types, the name an app's or an account's, a start path exactly for an
 * install (protocol.h "ROOT WORK"). The window and the start path are
 * the desktop's to check. */
bool wm_choose_fields_ok(const struct wm_choose *m);

#endif

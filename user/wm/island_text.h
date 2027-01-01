/*
 * island_text.h - inside the window library only: copying an island's or
 * a media session's text into its message field (island_build.c). Not
 * part of wm.h's interface.
 */
#ifndef WM_ISLAND_TEXT_H
#define WM_ISLAND_TEXT_H

#include <stddef.h>

/* Copy `text` (NULL: "") into a field of `size` bytes, the rest left as it
 * was (the callers zero the message first): -E2BIG if it doesn't fit
 * whole (an island's texts are refused, never cut silently). */
int wm_island_text(char *field, size_t size, const char *text);

#endif

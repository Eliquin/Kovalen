/*
 * keymap.h - keyboard layouts: which character each key types.
 * See keymap.c. Pure code with no hardware, so it is easy to test.
 */
#ifndef INPUT_KEYMAP_H
#define INPUT_KEYMAP_H

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

struct keymap;

/* The layouts we know: "us", "uk", "de", "fr", "es". */
size_t               keymap_count(void);
const struct keymap *keymap_at(size_t index);
const struct keymap *keymap_find(const char *name);    /* NULL if unknown */
const struct keymap *keymap_default(void);             /* "us"            */
const char          *keymap_name(const struct keymap *map);
const char          *keymap_description(const struct keymap *map);
/* Does right Alt work as "AltGr" (a third level of characters)? */
bool                 keymap_has_altgr(const struct keymap *map);
/* What keypad "." types with Num Lock (',' on German, French, Spanish). */
uint32_t             keymap_keypad_decimal(const struct keymap *map);
/* What is printed on a key (the on-screen keyboard's labels, December
 * 2026): the character at `level` (0 plain, 1 Shift, 2 AltGr, 3 Shift +
 * AltGr), 0 for none or a bad key or level. A dead accent is given as its
 * spacing character with *dead set (dead may be NULL). */
uint32_t             keymap_level(const struct keymap *map, uint16_t key, unsigned level,
                                  bool *dead);

/* Remembers a DEAD KEY: an accent key (like ^ on a German keyboard) that
 * types nothing by itself, but changes the next letter: ^ then e = ê. */
struct keymap_state {
    uint32_t dead;          /* the pending accent, or 0 */
};

/*
 * What a key PRESS types, given the modifiers (MOD_*, including the lock
 * keys) at that moment. Sets *codepoint (0 = no character) and *accent
 * (a dead accent that didn't combine with this character, to be typed
 * first; usually 0). Updates `state` for dead keys.
 *
 * With Ctrl or Alt held, dead keys are not dead: shortcuts get the plain
 * character, and the pending accent is kept for later. A key that types
 * nothing (arrows, F-keys, Enter, Esc, the keypad without Num Lock)
 * forgets a pending accent; a keypad character types it first.
 */
void keymap_translate(const struct keymap *map, struct keymap_state *state,
                      uint16_t key, uint32_t modifiers,
                      uint32_t *codepoint, uint32_t *accent);

/* Upper case of a Latin-1 letter (others are returned unchanged). */
uint32_t keymap_upper(uint32_t c);

#endif

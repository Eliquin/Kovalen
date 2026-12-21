/*
 * golden.h - reference pictures ("golden images") for the apps' self-tests
 * (docs/TOOLKIT.md section 6a; PLAN.md TK1).
 *
 * Before an app moves to the toolkit, its windows are drawn headless in a
 * fixed state and their pixels hashed; the hash is kept in the app's
 * source (the owner chose hashes over picture files in git, December
 * 2026). When the app later draws through kui, the same state must give
 * the same picture - or the difference is listed and accepted by the
 * owner.
 *
 *   golden_set_output("/disk/Kovalen Golden");   // optional: save pictures
 *   if (golden_check("calc", "standard", &surface, 0x1234...ull) < 0)
 *       failures++;
 *
 * The hash is FNV-1a (64 bits) over every pixel's four bytes, lowest byte
 * first, row by row - the one Settings' and the login screen's pictures
 * already use, so their numbers stay valid.
 *
 * With an output folder set (`--golden-out DIR` on an app's command line),
 * every checked picture is also written there as APP-NAME.bmp (32-bit,
 * top-down), so a person can see exactly what was hashed: tests/run-
 * tests.sh copies them to build/golden/ and makes PNGs of them.
 */
#ifndef USER_GOLDEN_H
#define USER_GOLDEN_H

#include <stdint.h>
#include "gfx/gfx.h"

/* The hash of every pixel of `s` (its width x height, not its stride). */
uint64_t golden_hash(const struct gfx_surface *s);

/* Where golden_check also saves the pictures (NULL: nowhere). The text is
 * kept by pointer: it must live as long as the checks run (argv does). */
void golden_set_output(const char *folder);

/* Hash `s` and compare it with `expected`. On a difference, prints
 * "APP golden NAME: 0x<got>, expected 0x<expected>" (the line to paste
 * once the new picture has been looked at). Saves the picture when an
 * output folder is set; a failed save is printed, and counts as a
 * failure. 0 if the hash matched (and any save worked), else -1. `app`
 * and `name` are short ASCII words (letters, digits, '-'). */
int golden_check(const char *app, const char *name, const struct gfx_surface *s,
                 uint64_t expected);

/* Pick up "--golden-out DIR" from a command line: if argv[*i] is that
 * option and a folder follows, set the output, step *i past the folder
 * and return true. For an app's own argument loop. */
bool golden_option(int argc, char **argv, int *i);

#endif

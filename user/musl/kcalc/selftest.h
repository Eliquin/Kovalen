/*
 * selftest.h - `kcalc --selftest` (selftest.c), shared by main.c on
 * Kovalen and tests/host/kcalc_test.c on the build machine.
 */
#ifndef KCALC_SELFTEST_H
#define KCALC_SELFTEST_H

#include "kui/kui.h"

/* A reference picture: compare s's hash with `expected` (and save it when
 * asked); 0 when it matches. */
typedef int (*kcalc_picture_fn)(const char *name, const struct gfx_surface *s,
                                uint64_t expected);

/* Run every check; `light` is the system's light theme. The number of
 * failures. */
int kcalc_selftest(const struct kui_theme *light, kcalc_picture_fn picture);

#endif

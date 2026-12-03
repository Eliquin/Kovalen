/*
 * selftest.h - `calc --selftest` (selftest.c): the engine's and the number
 * code's tests, run without a window. Returns 0 if everything passed,
 * else the number of failures (at most 100); each failure is printed.
 */
#ifndef CALC_SELFTEST_H
#define CALC_SELFTEST_H

int calc_selftest(void);

#endif

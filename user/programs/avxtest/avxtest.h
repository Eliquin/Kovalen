/*
 * avxtest.h - between avxtest's two halves: main.c (ordinary flags, runs
 * on any processor) and avx.c (built with -mavx2: only called once main.c
 * has seen that programs may use AVX2).
 */
#ifndef AVXTEST_H
#define AVXTEST_H

#include "kovalen.h"

#define YMM_COUNT  16
#define YMM_BYTES  (YMM_COUNT * 32)

/* What the frame said, seen by the handlers (avx.c). */
extern volatile int handler_problem;    /* 0: fine, else a line number */

/* avx.c ------------------------------------------------------------------ */

/* Vector arithmetic against the same done one number at a time: 0 if equal. */
int avx_compute_check(void);

/* Load ymm0-15 from `in`, make the system call `number` (a1..a3), store
 * ymm0-15 into `out`: the registers must survive whatever the call did. */
int64_t ymm_hold_call(const uint8_t *in, uint8_t *out, int64_t number, int64_t a1, int64_t a2,
                      int64_t a3);
/* Load, count down `iterations` without a system call (time for a
 * preemption, a move to another processor or a signal), store. */
void ymm_hold_spin(const uint8_t *in, uint8_t *out, uint64_t iterations);
/* The registers as they are now: ymm0-15, MXCSR, the x87 control word. */
void ymm_snapshot(uint8_t *out, uint32_t *mxcsr, uint16_t *fcw);

/* The checks (each 0 if it passed, else a line number). */
int avx_threads_check(int threads, int rounds);
int avx_signal_check(void);
int avx_async_signal_check(int signals);
int avx_new_thread_is_clean(void);
int avx_spawn_is_clean(void);
/* `avxtest clean`: the registers this program started with are clean. */
int avx_started_clean(void);
/* `avxtest ud`: an AVX instruction (for a processor or kernel without it). */
int avx_execute_one(void);

/* Every ymm register set to `byte`, MXCSR and the x87 control word to
 * something else than the default (a signal handler's mess). */
void avx_scribble(uint8_t byte);

/* storm.c (plain flags: runs on any processor) ---------------------------- */

/* `avxtest storm`: THREADS workers for MS ms (see storm.c); `ymm` only when
 * programs may use AVX2. 0 if every check passed, else a line number. */
int storm_check(int threads, int milliseconds, bool ymm, bool churn, bool hold);

/* Fill `buffer` with a pattern no other (seed, round) gives. */
void ymm_pattern(uint8_t *buffer, uint32_t seed, uint32_t round);

#endif

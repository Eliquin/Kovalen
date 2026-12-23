/*
 * musl_test.h - what the tests of programs built with Kovalen's musl
 * share (musl_test.c, rust_test.c).
 */
#ifndef PROC_MUSL_TEST_H
#define PROC_MUSL_TEST_H

#include "test/ktest.h"
#include <stddef.h>

/* Run argv (a program that waits for random bytes) as a user, on a
 * generator made not ready: it must still be running after 3 s, and exit
 * 0 once the generator is ready again (K466, K584). */
void ktest_run_waiting_for_randomness(struct ktest_context *ktest_ctx,
                                      const char *const *argv, size_t argc);

#endif

/*
 * syscall_test_fault.h - the user-space fault switch of the test kernel
 * (K1448): a kernel test makes the next COUNT system calls NUMBER (and,
 * if given, operation OP - the first argument) of the programs named
 * PROGRAM fail with ERROR, without running them. How a program's own
 * error paths are proved - an account list, a disk service status that
 * fails - which the real services never fail on cue.
 *
 * Optionally the failed call's output is POISONED first: `poison_bytes`
 * bytes of 0xA5 written at the address in argument `poison_arg` (1-5),
 * as if the failed call had left stale bytes there. A real call never
 * writes on failure, but a program that reads its output after a failure
 * reads whatever was on its stack; the poison makes that reading show,
 * every time, instead of now and then.
 *
 * TEST KERNELS ONLY: a release kernel compiles syscall.c again with
 * KOVALEN_RELEASE=1, without any of this (GNUmakefile's
 * RELEASE_VARIANT_SOURCES), and tools/check_release_kernel.sh refuses a
 * release kernel holding a syscall_test_fault_ symbol. The test runner
 * switches it off after every test (src/test/ktest_knobs.c).
 */
#ifndef PROC_SYSCALL_TEST_FAULT_H
#define PROC_SYSCALL_TEST_FAULT_H

#ifndef KOVALEN_RELEASE
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#define SYSCALL_TEST_FAULT_ANY_OP  UINT64_MAX

/* Arm it (replacing any earlier arming). `error` a negative errno;
 * `count` at least 1; poison_arg 0 for none, else 1-5 with poison_bytes
 * at most 4096. */
void syscall_test_fault_arm(const char *program, uint64_t number, uint64_t op, int error,
                            unsigned count, unsigned poison_arg, size_t poison_bytes);
/* How many calls it failed since it was armed. */
unsigned syscall_test_fault_hits(void);
/* Off; true if it was still armed (calls left). */
bool syscall_test_fault_disarm(void);
#endif

#endif

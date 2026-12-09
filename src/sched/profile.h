/*
 * profile.h - a sampling profiler: where the processors spend their time
 * (PLAN Foundation 2 item 5, "measuring before optimising").
 *
 * HOW
 * While a profile runs, every busy processor's timer interrupt (1000 a
 * second, TIMER_HZ) notes what it interrupted: the instruction's address,
 * kernel or program, which program. Idle processors are not sampled
 * (their tick is stopped: tickless idle); the idle share is their idle
 * time as the scheduler measured it, one "sample" per millisecond. Nothing is
 * added to a path that isn't sampled but one load of a flag. At the end
 * the samples are counted up: the kernel's by function (its symbol table,
 * lib/elf_symbols.h), the programs' by program - a function that shows in
 * 30% of the samples took about 30% of the time.
 *
 * `profile [seconds]` in the shell (root) runs one and prints the top of
 * each list; profile_run is the same for the kernel's tests.
 */
#ifndef SCHED_PROFILE_H
#define SCHED_PROFILE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct interrupt_frame;

#define PROFILE_SECONDS_MAX 60
#define PROFILE_TOP         16

/* From the timer interrupt (idt.c, timer.c): one sample, if a profile runs. */
void profile_sample(const struct interrupt_frame *frame);

struct profile_entry {
    char     name[48];                  /* function or program            */
    uint64_t samples;
};

struct profile_result {
    uint64_t samples, idle, kernel, user, dropped;
    unsigned cpus;                      /* processors that took samples   */
    uint64_t ms;                        /* how long it ran                */
    size_t   kernel_count, user_count;
    struct profile_entry kernel_top[PROFILE_TOP];   /* most first         */
    struct profile_entry user_top[PROFILE_TOP];
};

/*
 * Sample for `ms` milliseconds (the caller sleeps meanwhile), then count
 * up into *out. -EBUSY if another profile runs, -ENOMEM, -EINVAL for 0
 * or more than PROFILE_SECONDS_MAX seconds.
 */
int profile_run(uint64_t ms, struct profile_result *out);

/* Print a result (the shell's `profile`). */
void profile_print(const struct profile_result *r);

#endif

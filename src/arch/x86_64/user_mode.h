/*
 * user_mode.h - CPU setup for running user programs (ring 3).
 * See user_mode.c and user_entry.asm.
 */
#ifndef ARCH_X86_64_USER_MODE_H
#define ARCH_X86_64_USER_MODE_H

#include <stdint.h>
#include <stdbool.h>

/* Set up: the FPU/SSE unit, SMEP/SMAP, and the syscall instruction. */
void user_mode_init(void);
/* The same for each further CPU, after the boot CPU's user_mode_init(). */
void user_mode_init_cpu(void);
/* Clear the CR4 bits Kovalen doesn't use but firmware may have left on
 * (FSGSBASE, PCE, PKE, PKS, CET; K876) on this CPU, and note its CR4.
 * Both init calls do it; the tests call it again. */
void user_mode_drop_unused_cr4(void);

/* Which protections the CPU offers (for `info` and the boot log). */
bool cpu_has_smep(void);
bool cpu_has_smap(void);
bool cpu_has_umip(void);   /* programs can't use sgdt, sidt, sldt, smsw, str */

/* The kernel stack used when the running thread enters the kernel from
 * user mode (by interrupt or syscall). Called on every thread switch. */
void user_mode_set_kernel_stack(uint64_t stack_top);

/* Jump into ring 3: run `entry` on `user_stack` with two arguments.
 * Never returns (the program comes back only via syscalls/interrupts). */
__attribute__((noreturn))
void user_enter(uint64_t entry, uint64_t user_stack, uint64_t arg0, uint64_t arg1,
                uint64_t fs_base);

/*
 * SMAP ("Supervisor Mode Access Prevention") makes the CPU refuse kernel
 * accesses to user memory - except inside a stac ... clac window. That
 * turns a whole class of kernel bugs (following a pointer a program gave
 * us without the proper checks) into immediate, visible crashes. The
 * copy functions in proc/uaccess.c open the window for exactly as long
 * as they need. On CPUs without SMAP these instructions don't exist, so
 * they are skipped.
 */
extern bool smap_enabled;

static inline void user_access_begin(void)
{
    if (smap_enabled)
        __asm__ volatile ("stac" ::: "memory");
}

static inline void user_access_end(void)
{
    if (smap_enabled)
        __asm__ volatile ("clac" ::: "memory");
}

/* The FPU/SSE/AVX registers: arch/x86_64/fpu.h. */
#include "arch/x86_64/fpu.h"

#endif

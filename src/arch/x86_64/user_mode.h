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

/* FPU/SSE register state: 512 bytes, saved with fxsave (16-byte aligned). */
#define FPU_STATE_SIZE 512
void fpu_init_state(void *state);       /* clean state for a new program */
/* The MXCSR bits this processor accepts (its own fxsave's MXCSR_MASK,
 * 0xFFBF if it gave 0): an FPU image from a program must be cut to these
 * before fxrstor, or the restore faults in the kernel. */
uint32_t fpu_mxcsr_mask(void);
void fpu_save(void *state);
void fpu_restore(const void *state);

#endif

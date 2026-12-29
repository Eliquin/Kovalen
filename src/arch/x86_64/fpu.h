/*
 * fpu.h - the programs' floating point and vector registers (x87, SSE,
 *         AVX, AVX-512): turning them on, and saving and restoring them.
 *         See fpu.c.
 *
 * The kernel itself never uses these registers (GNUmakefile: -mno-sse
 * ...), so the registers in a CPU always belong to the last program thread
 * that ran there. A program thread has a save area ("FPU state") of
 * fpu_state_size() bytes, 64-byte aligned, from fpu_state_alloc().
 */
#ifndef ARCH_X86_64_FPU_H
#define ARCH_X86_64_FPU_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

/* The legacy (fxsave) image: x87, MXCSR, xmm0-15. Every save image starts
 * with it; bytes 464..511 are left to software (abi/signal.h puts the
 * signal frame's description there). */
#define FPU_LEGACY_SIZE   512
/* The XSAVE header follows it: XSTATE_BV, XCOMP_BV, reserved. */
#define FPU_XSAVE_HEADER  512
#define FPU_XSAVE_HEADER_SIZE 64

/* XCR0 / XSTATE_BV bits (state components). */
#define XFEATURE_X87      (1ull << 0)
#define XFEATURE_SSE      (1ull << 1)
#define XFEATURE_AVX      (1ull << 2)   /* the upper halves of ymm0-15    */
#define XFEATURE_OPMASK   (1ull << 5)   /* AVX-512 k0-7                   */
#define XFEATURE_ZMM_HI256 (1ull << 6)  /* the upper halves of zmm0-15    */
#define XFEATURE_HI16_ZMM (1ull << 7)   /* zmm16-31                       */
#define XFEATURE_AVX512   (XFEATURE_OPMASK | XFEATURE_ZMM_HI256 | XFEATURE_HI16_ZMM)

/* How the state is saved (decided once, at boot, for every CPU). */
enum fpu_mode {
    FPU_MODE_FXSAVE = 0,    /* no XSAVE (or `noxsave`): 512 bytes, SSE only */
    FPU_MODE_XSAVE,         /* xsave64 / xrstor64                         */
    FPU_MODE_XSAVEOPT,      /* xsaveopt64 / xrstor64: skips what didn't change */
};

/* The boot CPU, once: choose the mode, set CR0/CR4 (and XCR0), record the
 * clean state. The heap must exist (nothing is allocated, but the boot
 * log is written). */
void fpu_init_boot(void);
/* Every further CPU, after fpu_init_boot: the same settings. */
void fpu_init_cpu(void);
/* Every further CPU, before fpu_init_cpu: NULL if it can use the boot
 * CPU's choice (XSAVE, the components in XCR0, the save area fitting the
 * size every thread's area has), or why not - then it must not run
 * threads (the outside review of src/arch: hybrid and mixed machines). */
const char *fpu_check_this_cpu(void);
/* The rule fpu_check_this_cpu applies, apart (a test checks it): a CPU
 * with XSAVE (`has_xsave`), `supported` components (CPUID 0Dh) and, once
 * XCR0 is set, a save area of `area` bytes, against the boot CPU's mode,
 * XCR0 and per-thread size. */
const char *fpu_cpu_mismatch(enum fpu_mode mode, uint64_t xcr0, size_t state_size,
                             bool has_xsave, uint64_t supported, bool has_xsaveopt,
                             size_t area);

enum fpu_mode fpu_mode(void);
const char *fpu_mode_name(void);            /* "xsaveopt", "xsave", "fxsave" */
bool fpu_xsave_enabled(void);
uint64_t fpu_xcr0(void);                    /* 0 without XSAVE               */
size_t fpu_state_size(void);                /* bytes of one save image       */
size_t fpu_state_cost(void);                /* heap bytes per program thread */
/* Why XSAVE is not used ("" if it is): "noxsave", "not supported", ... */
const char *fpu_xsave_off_reason(void);
/* One line for the boot log and the hardware report, e.g. "XSAVE on
 * (xsaveopt), state 832 bytes, AVX AVX2". */
size_t fpu_describe(char *out, size_t size);

/* A program thread's save area, initialised to the clean state; *raw is
 * what to give fpu_state_free. NULL if memory ran out. */
void *fpu_state_alloc(void **raw);
void fpu_state_free(void *raw);
/* The clean state: as after a reset (x87 control word 0x37F, MXCSR 0x1F80
 * - all exceptions masked, round to nearest - all registers zero). */
void fpu_init_state(void *state);

/* Save the registers into / load them from a save area of
 * fpu_state_size() bytes, 64-byte aligned (16 in fxsave mode). Preemption
 * must be off unless the area is the running thread's own. */
void fpu_save(void *state);
void fpu_restore(const void *state);

/* Load the clean state (preemption off): a signal handler's start. */
void fpu_restore_clean(void);
/* Load an image from a program, after fpu_check_user_image accepted it
 * (preemption off). Should the processor still refuse it (#GP), that is
 * caught (probe.asm's exception table): -EFAULT, nothing loaded - never a
 * kernel crash. */
int fpu_restore_user(const void *state);

/* Only the legacy part (x87, MXCSR, xmm0-15), 512 bytes, 16-byte aligned:
 * for the kernel's own short uses of the xmm registers with legacy SSE
 * instructions (lib/aes_xts.c), which leave every other part alone. */
void fpu_save_legacy(void *state);
void fpu_restore_legacy(const void *state);

/* The MXCSR bits this processor accepts (its own MXCSR_MASK, 0xFFBF if it
 * gave 0): an FPU image from a program must be cut to these before it is
 * loaded, or the restore faults in the kernel. */
uint32_t fpu_mxcsr_mask(void);

/*
 * Make an FPU image a PROGRAM wrote (a signal frame) safe to load: MXCSR
 * cut to the processor's mask (MXCSR_MASK set to it); with XSAVE, the
 * header checked - XSTATE_BV only components in XCR0, XCOMP_BV and the
 * reserved bytes zero - because xrstor would fault in the kernel on
 * anything else. 0, or -EINVAL with *why saying what was wrong (the image
 * must then not be loaded). `size` must be fpu_state_size().
 */
int fpu_check_user_image(void *image, size_t size, const char **why);

/* Counters for the tests: restores, and restores because the thread had
 * moved to another CPU since its registers were last saved. */
uint64_t fpu_restores(void);
uint64_t fpu_migration_restores(void);
void fpu_count_restore(bool migrated);

#endif

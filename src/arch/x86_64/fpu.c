/*
 * fpu.c - the programs' floating point and vector registers.
 *
 * WHAT THERE IS TO SAVE
 * A program's registers are more than rax...r15: the x87 stack, MXCSR,
 * xmm0-15 (SSE) - and on newer processors the upper halves of ymm0-15
 * (AVX, AVX2), and with AVX-512 eight mask registers, the upper halves of
 * zmm0-15 and sixteen more zmm registers. Each group is a "state
 * component", numbered: 0 x87, 1 SSE, 2 AVX, 5-7 AVX-512.
 *
 * TWO WAYS TO SAVE THEM
 *  - fxsave/fxrstor (since the Pentium III): x87 and SSE only, 512 bytes.
 *    A program that used an AVX instruction would get an invalid-opcode
 *    fault: the processor refuses AVX until the system says it saves it.
 *  - XSAVE (since 2008): the system tells the processor which components
 *    it saves - XCR0, an "extended control register" written with xsetbv
 *    (not an MSR) - and sets CR4.OSXSAVE. xsave/xrstor then save and load
 *    exactly those, into an area whose size CPUID leaf 0Dh gives for the
 *    chosen XCR0 (832 bytes for x87+SSE+AVX, 2688 with AVX-512). The area
 *    starts with the fxsave image, then a 64-byte header whose XSTATE_BV
 *    says which components the image holds (a 0 bit: "in its initial
 *    state", loaded as zeros), then the components at fixed offsets.
 *    xsaveopt skips writing components that are still in their initial
 *    state or that did not change since this area was last loaded - most
 *    switches then write little more than the header.
 *
 * WHAT WE CHOOSE
 * With XSAVE: XCR0 = x87 | SSE | AVX, plus the three AVX-512 components
 * if the processor supports all three, cut to what CPUID 0Dh says it can
 * save. xsaveopt if CPUID 0Dh.1 has it, else xsave; xrstor to load.
 * Always the STANDARD layout (xsavec's compacted one would save nothing
 * for these components and would make signal frames harder to read).
 * Without XSAVE, or with the boot option `noxsave`: fxsave as before,
 * programs get SSE only (and CPUID tells them so: OSXSAVE stays 0).
 *
 * THE XSAVEOPT RULE
 * xsaveopt may leave a component unwritten if it is unchanged since the
 * last xrstor FROM THE SAME ADDRESS. That is only right if nothing wrote
 * the area in between. So a program thread's registers are only ever
 * loaded from its own area or from the clean image (a static buffer):
 *  - fpu_init_state fills an area before its thread ever runs, and the
 *    first switch-in loads it;
 *  - a signal handler starts from the clean image (fpu_restore_clean);
 *  - SIGNAL_RETURN copies the checked image into the thread's area with
 *    preemption off and loads it from there at once.
 * Nothing else writes an area while its thread lives, and an area is
 * freed only when its thread is dead (whose registers no longer matter).
 * A buffer loaded from and then freed could come back as someone's new
 * area while a CPU still remembers its address: that is why no
 * temporary buffer is ever loaded from.
 *
 * Every CPU gets the same XCR0 (fpu_init_cpu), before any program runs
 * on it: a thread may move to any CPU and its area must fit everywhere.
 */
#include <stdint.h>
#include <stdbool.h>
#include "arch/x86_64/fpu.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/cpu_info.h"
#include "boot/boot_info.h"
#include "mm/kheap.h"
#include "mm/memory.h"
#include "lib/errno.h"
#include "lib/format.h"
#include "lib/string.h"
#include "lib/panic.h"

/* The largest save area we accept (2688 with AVX-512; more would mean
 * components we never enabled). */
#define CLEAN_MAX 4096

static enum fpu_mode mode = FPU_MODE_FXSAVE;
static uint64_t xcr0;
static size_t state_size = FPU_LEGACY_SIZE;
static size_t state_cost;
static const char *off_reason = "not decided yet";
static bool decided;

/* What the registers look like right after a reset: the starting state
 * of every program thread. */
static uint8_t clean_state[CLEAN_MAX] __attribute__((aligned(64)));

static uint64_t restores, migration_restores;

enum fpu_mode fpu_mode(void) { return mode; }
bool fpu_xsave_enabled(void) { return mode != FPU_MODE_FXSAVE; }
uint64_t fpu_xcr0(void) { return xcr0; }
size_t fpu_state_size(void) { return state_size; }
size_t fpu_state_cost(void) { return state_cost; }
const char *fpu_xsave_off_reason(void) { return mode != FPU_MODE_FXSAVE ? "" : off_reason; }

const char *fpu_mode_name(void)
{
    switch (mode) {
    case FPU_MODE_XSAVEOPT: return "xsaveopt";
    case FPU_MODE_XSAVE:    return "xsave";
    default:                return "fxsave";
    }
}

/* ------------------------------------------------- the instructions -- */

void fpu_save(void *state)
{
    uint32_t low = (uint32_t)xcr0, high = (uint32_t)(xcr0 >> 32);
    switch (mode) {
    case FPU_MODE_XSAVEOPT:
        __asm__ volatile ("xsaveopt64 (%0)" : : "r"(state), "a"(low), "d"(high) : "memory");
        break;
    case FPU_MODE_XSAVE:
        __asm__ volatile ("xsave64 (%0)" : : "r"(state), "a"(low), "d"(high) : "memory");
        break;
    default:
        __asm__ volatile ("fxsave64 (%0)" : : "r"(state) : "memory");
        break;
    }
}

void fpu_restore(const void *state)
{
    if (mode != FPU_MODE_FXSAVE)
        __asm__ volatile ("xrstor64 (%0)" : : "r"(state), "a"((uint32_t)xcr0),
                          "d"((uint32_t)(xcr0 >> 32)) : "memory");
    else
        __asm__ volatile ("fxrstor64 (%0)" : : "r"(state) : "memory");
}

void fpu_restore_clean(void)
{
    fpu_restore(clean_state);
}

int fpu_restore_user(const void *state)
{
    /* The restore instruction, with an exception table entry (see
     * probe.asm): a #GP continues at 3:, which returns -EFAULT. */
    int result;
    if (mode != FPU_MODE_FXSAVE)
        __asm__ volatile ("1:  xrstor64 (%[s])\n"
                          "    xor %k[r], %k[r]\n"
                          "2:\n"
                          "    .pushsection .extable, \"a\"\n"
                          "    .balign 8\n"
                          "    .quad 1b, 3f\n"
                          "    .popsection\n"
                          "    .pushsection .text.fpu_fixup, \"ax\"\n"
                          "3:  mov %[fault], %k[r]\n"
                          "    jmp 2b\n"
                          "    .popsection\n"
                          : [r] "=&r"(result)
                          : [s] "r"(state), "a"((uint32_t)xcr0), "d"((uint32_t)(xcr0 >> 32)),
                            [fault] "i"(-EFAULT)
                          : "memory");
    else
        __asm__ volatile ("1:  fxrstor64 (%[s])\n"
                          "    xor %k[r], %k[r]\n"
                          "2:\n"
                          "    .pushsection .extable, \"a\"\n"
                          "    .balign 8\n"
                          "    .quad 1b, 3f\n"
                          "    .popsection\n"
                          "    .pushsection .text.fpu_fixup, \"ax\"\n"
                          "3:  mov %[fault], %k[r]\n"
                          "    jmp 2b\n"
                          "    .popsection\n"
                          : [r] "=&r"(result)
                          : [s] "r"(state), [fault] "i"(-EFAULT)
                          : "memory");
    return result;
}

void fpu_save_legacy(void *state)
{
    __asm__ volatile ("fxsave64 (%0)" : : "r"(state) : "memory");
}

void fpu_restore_legacy(const void *state)
{
    __asm__ volatile ("fxrstor64 (%0)" : : "r"(state) : "memory");
}

uint32_t fpu_mxcsr_mask(void)
{
    uint32_t mask;
    memcpy(&mask, clean_state + 28, 4);
    return mask != 0 ? mask : 0xFFBF;   /* 0: the architectural default */
}

void fpu_init_state(void *state)
{
    memcpy(state, clean_state, state_size);
}

void fpu_count_restore(bool migrated)
{
    __atomic_add_fetch(&restores, 1, __ATOMIC_RELAXED);
    if (migrated)
        __atomic_add_fetch(&migration_restores, 1, __ATOMIC_RELAXED);
}

uint64_t fpu_restores(void) { return __atomic_load_n(&restores, __ATOMIC_RELAXED); }
uint64_t fpu_migration_restores(void)
{
    return __atomic_load_n(&migration_restores, __ATOMIC_RELAXED);
}

/* ------------------------------------------------------- save areas -- */

static size_t area_alignment(void)
{
    return mode != FPU_MODE_FXSAVE ? 64 : 16;
}

void *fpu_state_alloc(void **raw)
{
    /* kmalloc aligns to 16: up to 48 bytes more find a 64-byte boundary. */
    size_t align = area_alignment();
    uint8_t *block = kmalloc(state_size + align - 16);
    *raw = block;
    if (block == NULL)
        return NULL;
    void *state = (void *)ALIGN_UP((uintptr_t)block, align);
    fpu_init_state(state);
    return state;
}

void fpu_state_free(void *raw)
{
    kfree(raw);
}

/* -------------------------------------------- checking a program's -- */

int fpu_check_user_image(void *image, size_t size, const char **why)
{
    uint8_t *p = image;
    *why = "";
    if (size != state_size) {
        *why = "wrong size";
        return -EINVAL;
    }
    /* Reserved MXCSR bits would make the restore fault (in the kernel):
     * cut with the PROCESSOR's mask - never the one in the image, which
     * the program wrote (audit 2: a mask of all ones kept them and
     * panicked the kernel). */
    uint32_t mxcsr, mask = fpu_mxcsr_mask();
    memcpy(&mxcsr, p + 24, 4);
    mxcsr &= mask;
    memcpy(p + 24, &mxcsr, 4);
    memcpy(p + 28, &mask, 4);
    if (mode == FPU_MODE_FXSAVE)
        return 0;

    /* xrstor (standard form) faults on: XSTATE_BV naming a component
     * outside XCR0, XCOMP_BV != 0 (bit 63 would ask for the compacted
     * form), other header bytes set. The kernel never writes any of
     * them, so a frame that has them was changed: refused, whole. */
    uint64_t xstate_bv, xcomp_bv;
    memcpy(&xstate_bv, p + FPU_XSAVE_HEADER, 8);
    memcpy(&xcomp_bv, p + FPU_XSAVE_HEADER + 8, 8);
    if (xstate_bv & ~xcr0) {
        *why = "XSTATE_BV names a state component that is not enabled";
        return -EINVAL;
    }
    if (xcomp_bv != 0) {
        *why = "XCOMP_BV is set";
        return -EINVAL;
    }
    for (size_t i = 16; i < FPU_XSAVE_HEADER_SIZE; i++)
        if (p[FPU_XSAVE_HEADER + i] != 0) {
            *why = "reserved bytes of the XSAVE header are set";
            return -EINVAL;
        }
    return 0;
}

/* ------------------------------------------------------- the set-up -- */

static void decide(void)
{
    uint32_t a, b, c, d;
    decided = true;
    cpuid(0, &a, &b, &c, &d);
    uint32_t max_basic = a;
    cpuid(1, &a, &b, &c, &d);
    if (!(c & (1u << 26))) {
        off_reason = "not supported by this processor";
        return;
    }
    if (boot_cmdline_has("noxsave")) {
        off_reason = "turned off (boot option noxsave)";
        return;
    }
    if (max_basic < 0xD) {
        off_reason = "no CPUID leaf 0Dh";
        return;
    }
    cpuid_count(0xD, 0, &a, &b, &c, &d);
    uint64_t supported = ((uint64_t)d << 32) | a;
    uint64_t want = XFEATURE_X87 | XFEATURE_SSE | XFEATURE_AVX;
    if ((supported & XFEATURE_AVX512) == XFEATURE_AVX512)
        want |= XFEATURE_AVX512;
    want &= supported;
    if ((want & (XFEATURE_X87 | XFEATURE_SSE)) != (XFEATURE_X87 | XFEATURE_SSE)) {
        off_reason = "CPUID 0Dh offers no x87/SSE state";
        return;
    }
    /* AVX-512 needs AVX's component too (the processor refuses XCR0
     * otherwise). */
    if (!(want & XFEATURE_AVX))
        want &= ~XFEATURE_AVX512;

    write_cr4(read_cr4() | CR4_OSXSAVE);
    xsetbv(0, want);
    cpuid_count(0xD, 0, &a, &b, &c, &d);
    if (b < FPU_LEGACY_SIZE + FPU_XSAVE_HEADER_SIZE || b > CLEAN_MAX) {
        write_cr4(read_cr4() & ~CR4_OSXSAVE);
        off_reason = "CPUID 0Dh gives an impossible save area size";
        return;
    }
    xcr0 = want;
    state_size = ALIGN_UP(b, 64);
    cpuid_count(0xD, 1, &a, &b, &c, &d);
    mode = (a & 1u) ? FPU_MODE_XSAVEOPT : FPU_MODE_XSAVE;
    off_reason = "";
}

/* This CPU's control bits. */
static void enable(void)
{
    /* EM off (use the real unit), MP on, TS off (no trap on first use). */
    uint64_t cr0 = read_cr0();
    cr0 &= ~(CR0_EM | CR0_TS);
    /* NE: x87 errors raise #MF (a clean crash report for the program), not
     * the legacy FERR#/IRQ 13 route, which we don't handle. */
    cr0 |= CR0_MP | CR0_NE;
    write_cr0(cr0);
    /* We save SSE state properly and handle SSE errors; with XSAVE, also
     * the components in XCR0. */
    uint64_t cr4 = read_cr4() | CR4_OSFXSR | CR4_OSXMMEXCPT;
    if (mode != FPU_MODE_FXSAVE)
        cr4 |= CR4_OSXSAVE;
    write_cr4(cr4);
    if (mode != FPU_MODE_FXSAVE)
        xsetbv(0, xcr0);
}

/* Registers to their reset state: fninit, MXCSR 0x1F80 (all SSE
 * exceptions masked, round to nearest: results become infinity/NaN
 * instead of trapping); with XSAVE, everything else zero. */
static void reset_registers(void)
{
    uint32_t mxcsr = 0x1F80;
    __asm__ volatile ("fninit\n"
                      "ldmxcsr %0" : : "m"(mxcsr));
    if (mode != FPU_MODE_FXSAVE) {
        /* An image saying "x87 and SSE as written here, the rest in its
         * initial state": control word 0x37F, MXCSR 0x1F80, all else 0. */
        static uint8_t init[CLEAN_MAX] __attribute__((aligned(64)));
        memset(init, 0, state_size);
        uint16_t fcw = 0x37F;
        memcpy(init, &fcw, 2);
        memcpy(init + 24, &mxcsr, 4);
        uint64_t bv = XFEATURE_X87 | XFEATURE_SSE;
        memcpy(init + FPU_XSAVE_HEADER, &bv, 8);
        fpu_restore(init);
    }
}

void fpu_init_boot(void)
{
    KASSERT(!decided);
    decide();
    enable();
    reset_registers();
    /* Saved with plain xsave (xsaveopt's shortcuts would leave parts of
     * this image unwritten - zeros here anyway, but nothing to rely on).
     * xsave writes only XSTATE_BV of the header: the rest stays zero. */
    memset(clean_state, 0, sizeof clean_state);
    if (mode != FPU_MODE_FXSAVE)
        __asm__ volatile ("xsave64 (%0)" : : "r"(clean_state), "a"((uint32_t)xcr0),
                          "d"((uint32_t)(xcr0 >> 32)) : "memory");
    else
        fpu_save_legacy(clean_state);

    /* What one program thread's area costs on the heap. */
    void *raw = NULL;
    if (fpu_state_alloc(&raw) != NULL)
        state_cost = ksize(raw);
    fpu_state_free(raw);
}

const char *fpu_cpu_mismatch(enum fpu_mode m, uint64_t want, size_t size, bool has_xsave,
                             uint64_t supported, bool has_xsaveopt, size_t area)
{
    if (m == FPU_MODE_FXSAVE)
        return NULL;                    /* fxsave: every x86-64 CPU has it */
    if (!has_xsave)
        return "it has no XSAVE, which the boot processor uses";
    if ((supported & want) != want)
        return "it lacks state components the boot processor saves (XCR0)";
    if (m == FPU_MODE_XSAVEOPT && !has_xsaveopt)
        return "it has no XSAVEOPT, which the boot processor uses";
    if (area > size)
        return "its save area is larger than every thread's";
    return NULL;
}

const char *fpu_check_this_cpu(void)
{
    KASSERT(decided);
    if (mode == FPU_MODE_FXSAVE)
        return NULL;
    uint32_t a, b, c, d;
    cpuid(0, &a, &b, &c, &d);
    uint32_t max_basic = a;
    cpuid(1, &a, &b, &c, &d);
    bool has_xsave = (c & (1u << 26)) && max_basic >= 0xD;
    uint64_t supported = 0;
    bool has_xsaveopt = false;
    if (has_xsave) {
        cpuid_count(0xD, 0, &a, &b, &c, &d);
        supported = ((uint64_t)d << 32) | a;
        cpuid_count(0xD, 1, &a, &b, &c, &d);
        has_xsaveopt = (a & 1u) != 0;
    }
    const char *why = fpu_cpu_mismatch(mode, xcr0, state_size, has_xsave, supported,
                                       has_xsaveopt, 0);
    if (why != NULL)
        return why;
    /* Its area for these components: only known once XCR0 is set (safe
     * now: it has them all). */
    write_cr4(read_cr4() | CR4_OSXSAVE);
    xsetbv(0, xcr0);
    cpuid_count(0xD, 0, &a, &b, &c, &d);
    return fpu_cpu_mismatch(mode, xcr0, state_size, true, supported, has_xsaveopt, b);
}

void fpu_init_cpu(void)
{
    KASSERT(decided);
    enable();
    reset_registers();
}

size_t fpu_describe(char *out, size_t size)
{
    if (mode == FPU_MODE_FXSAVE)
        return ksnprintf(out, size, "XSAVE off (%s): fxsave, state %lu bytes, SSE only",
                         off_reason, (unsigned long)state_size);
    const struct cpu_info *info = cpu_info();
    bool avx = (xcr0 & XFEATURE_AVX) && (info->features & CPU_FEATURE_AVX);
    bool avx2 = avx && (info->features & CPU_FEATURE_AVX2);
    bool avx512 = (xcr0 & XFEATURE_AVX512) == XFEATURE_AVX512 &&
                  (info->features & CPU_FEATURE_AVX512F);
    return ksnprintf(out, size, "XSAVE on (%s), state %lu bytes, XCR0 0x%lx,%s%s%s%s",
                     fpu_mode_name(), (unsigned long)state_size, (unsigned long)xcr0,
                     avx ? " AVX" : "", avx2 ? " AVX2" : "", avx512 ? " AVX-512" : "",
                     avx ? "" : " SSE only");
}

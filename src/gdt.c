/*
 * gdt.c - set up the Global Descriptor Table (GDT).
 *
 * WHAT IS IT?
 * A leftover from the 1980s. On old x86 CPUs, memory was split into
 * "segments", and the GDT was a table describing each one (start, size,
 * permissions). In 64-bit mode segmentation is almost completely switched
 * off: start and size are ignored. But the CPU STILL requires a GDT, because
 * each entry also says:
 *   - is this code or data?
 *   - is it for the kernel (ring 0) or user programs (ring 3)?
 *   - is it 64-bit code?
 *
 * Limine already gave us a working GDT, but it lives in bootloader memory
 * that we may want to reuse later, and making our own is a classic first step.
 *
 * Each entry is 8 bytes. We need three:
 *   0x00  the "null" entry - must exist, must be all zeros
 *   0x08  kernel code      - ring 0, executable, 64-bit
 *   0x10  kernel data      - ring 0, writable
 * (Later, for user programs, you would add user code/data and a TSS.)
 */
#include <stdint.h>
#include "gdt.h"

/*
 * The 8-byte entries, pre-computed. Broken down for the code entry
 * 0x00AF9A000000FFFF:
 *   0xFFFF / 0x0000 ......... limit and base (ignored in 64-bit mode)
 *   0x9A = 1001 1010 ........ present, ring 0, code, executable, readable
 *   0xA  = 1010 ............. "granularity" + "L" bit: L means 64-bit code
 * And the data entry has 0x92 = present, ring 0, data, writable.
 *
 * WARNING - lesson learned the hard way: this table must NOT be "const".
 * When the CPU loads a segment register, it WRITES an "accessed" bit into the
 * table entry. A const table lives in read-only memory, so that write causes
 * a page fault... while the IDT isn't set up yet, which becomes a double
 * fault, then a "triple fault", and the computer instantly resets.
 */
static uint64_t gdt[] = {
    0x0000000000000000,     /* 0x00: null           */
    0x00AF9A000000FFFF,     /* 0x08: kernel code    */
    0x00CF92000000FFFF,     /* 0x10: kernel data    */
};

/*
 * The CPU instruction LGDT ("load GDT") does not take the table itself but a
 * small 10-byte structure: the table size minus one, and its address.
 * "packed" stops the compiler from adding padding bytes between the fields.
 */
struct __attribute__((packed)) gdt_pointer {
    uint16_t limit;
    uint64_t base;
};

void gdt_init(void)
{
    struct gdt_pointer ptr = {
        .limit = sizeof(gdt) - 1,
        .base  = (uint64_t)&gdt,
    };

    __asm__ volatile (
        /* Tell the CPU where the new table is. */
        "lgdt %0\n"

        /*
         * The data segment registers must be reloaded with the new data
         * selector (0x10). They are just loaded with a normal "mov".
         */
        "mov %1, %%ax\n"
        "mov %%ax, %%ds\n"
        "mov %%ax, %%es\n"
        "mov %%ax, %%ss\n"
        "xor %%ax, %%ax\n"          /* fs and gs are unused for now: set 0 */
        "mov %%ax, %%fs\n"
        "mov %%ax, %%gs\n"

        /*
         * The code segment register CS cannot be set with "mov". The trick:
         * push the new CS and a return address on the stack, then do a "far
         * return" (lretq). It pops both, loading CS = 0x08 and jumping to
         * label 1 just below - so execution continues normally.
         */
        "pushq %2\n"
        "lea 1f(%%rip), %%rax\n"
        "pushq %%rax\n"
        "lretq\n"
        "1:\n"
        :
        : "m"(ptr), "i"(KERNEL_DATA_SELECTOR), "i"(KERNEL_CODE_SELECTOR)
        : "rax", "memory"
    );
}

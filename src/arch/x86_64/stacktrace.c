/*
 * stacktrace.c - find out which functions led to a crash.
 *
 * HOW THE STACK REMEMBERS CALLS
 * We compile with -fno-omit-frame-pointer, so every function starts with:
 *     push rbp          ; save the caller's frame pointer
 *     mov  rbp, rsp     ; rbp now points at that saved value
 * That builds a linked list on the stack:
 *
 *     rbp ──► [ caller's rbp ] ──► [ caller's caller's rbp ] ──► ... ──► 0
 *             [ return addr  ]     [ return addr          ]
 *
 * The 8 bytes right after each saved rbp hold the "return address": where
 * that function will continue after the call - i.e. an address inside the
 * CALLER. Walking the list gives us every function in the call chain.
 *
 * SAFETY
 * We're usually running this because something is ALREADY broken, maybe
 * the stack itself. Following a garbage pointer would cause a second crash.
 * So every pointer is checked before use, and we stop at the first one that
 * looks wrong.
 */
#include <stdint.h>
#include "arch/x86_64/stacktrace.h"
#include "arch/x86_64/probe.h"
#include "lib/kprintf.h"
#include "lib/elf_symbols.h"

/* Start/end of our machine code, defined in linker.ld. */
extern const char __kernel_text_start[];
extern const char __kernel_text_end[];

/* At most this many lines are printed... */
#define MAX_PRINTED_FRAMES 32
/* ...but runaway recursion can be thousands of frames deep: we walk this
 * far, so the "repeated N times" count is meaningful. */
#define MAX_WALKED_FRAMES 100000

/* Kernel stacks are in the upper half of the address space. */
#define KERNEL_SPACE_START 0xffff800000000000ull

static int is_kernel_code(uint64_t address)
{
    return address >= (uint64_t)__kernel_text_start &&
           address <  (uint64_t)__kernel_text_end;
}

/* "  #3  0xffffffff80012345  vfs_open+0x45": the function's name comes
 * from kernel.elf's symbol table (lib/elf_symbols.h). */
static void print_frame(int number, uint64_t address, uint64_t repeats)
{
    char where[96];
    elf_symbol_format(NULL, 0, address, where, sizeof where);
    if (repeats == 0)
        kprintf_unlocked("  #%-2d %p  %s\n", number, (void *)address, where);
    else
        kprintf_unlocked("  #%-2d %p  %s  (repeated %lu more times: recursion?)\n",
                         number, (void *)address, where, repeats);
}

void stacktrace_print(uint64_t rbp)
{
    kprintf_unlocked("Stack trace (most recent call first):\n");

    int printed = 0;
    uint64_t pending = 0;        /* address shown on the line not yet printed */
    uint64_t repeats = 0;        /* how often it appeared again in a row      */

    for (int walked = 0; walked < MAX_WALKED_FRAMES; walked++) {
        /* A frame pointer must be in kernel memory and 8-byte aligned. */
        if (rbp < KERNEL_SPACE_START || (rbp & 7) != 0)
            break;

        /*
         * Read the frame with the fault-safe probes (probe.asm): after a
         * crash, rbp may point anywhere, and faulting INSIDE the crash
         * report would lose the report. A failed read simply ends the trace.
         */
        uint64_t next_rbp, return_address;
        if (probe_read_u64((const void *)rbp, &next_rbp) != 0 ||
            probe_read_u64((const void *)(rbp + 8), &return_address) != 0)
            break;

        if (!is_kernel_code(return_address))
            break;

        /*
         * The return address points AFTER the call instruction. Subtracting
         * 1 lands inside the call itself, so addr2line reports the line of
         * the call, not the line after it.
         */
        uint64_t address = return_address - 1;

        /* The same caller again and again is recursion: count it, and
         * print it once instead of filling the screen. */
        if (walked > 0 && address == pending) {
            repeats++;
        } else {
            if (walked > 0) {
                if (printed == MAX_PRINTED_FRAMES)
                    break;
                print_frame(printed++, pending, repeats);
            }
            pending = address;
            repeats = 0;
        }

        /* Stacks grow down, so each older frame is at a HIGHER address.
         * If not, the chain is corrupted (or loops): stop. */
        if (next_rbp <= rbp)
            break;
        rbp = next_rbp;
    }
    if (pending != 0 && printed < MAX_PRINTED_FRAMES)
        print_frame(printed, pending, repeats);
}

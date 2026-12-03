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
#include "lib/kprintf.h"

/* Start/end of our machine code, defined in linker.ld. */
extern const char __kernel_text_start[];
extern const char __kernel_text_end[];

#define MAX_FRAMES 32

/* Kernel stacks are in the upper half of the address space. */
#define KERNEL_SPACE_START 0xffff800000000000ull

static int is_kernel_code(uint64_t address)
{
    return address >= (uint64_t)__kernel_text_start &&
           address <  (uint64_t)__kernel_text_end;
}

void stacktrace_print(uint64_t rbp)
{
    kprintf_unlocked("Stack trace (most recent call first):\n");

    for (int depth = 0; depth < MAX_FRAMES; depth++) {
        /* A frame pointer must be in kernel memory and 8-byte aligned. */
        if (rbp < KERNEL_SPACE_START || (rbp & 7) != 0)
            break;

        uint64_t *frame = (uint64_t *)rbp;
        uint64_t next_rbp = frame[0];
        uint64_t return_address = frame[1];

        if (!is_kernel_code(return_address))
            break;

        /*
         * The return address points AFTER the call instruction. Subtracting
         * 1 lands inside the call itself, so addr2line reports the line of
         * the call, not the line after it.
         */
        kprintf_unlocked("  #%-2d %p\n", depth, (void *)(return_address - 1));

        /* Stacks grow down, so each older frame is at a HIGHER address.
         * If not, the chain is corrupted (or loops): stop. */
        if (next_rbp <= rbp)
            break;
        rbp = next_rbp;
    }
}

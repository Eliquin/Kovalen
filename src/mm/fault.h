/*
 * fault.h - page faults on program memory: where memory on demand begins.
 *
 * Called by the exception handler (arch/x86_64/idt.c) for every page
 * fault, before anything else. See fault.c.
 */
#ifndef MM_FAULT_H
#define MM_FAULT_H

#include <stdbool.h>
#include <stdint.h>

struct interrupt_frame;

/*
 * A page fault at `address` (CR2). Returns true if it was a page of
 * program memory that has now been given RAM: the faulting instruction
 * just runs again. False: the fault is not ours to fix (a real bad access
 * by the program, a fault in the kernel that the exception table or a
 * panic must handle, or one that could not be handled here because the
 * kernel holds a spinlock) and the caller goes on as before. A program
 * that touched a page no RAM could be found for is ended here (does not
 * return).
 */
bool mm_page_fault(struct interrupt_frame *frame, uint64_t address);

#endif

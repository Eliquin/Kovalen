/*
 * uaccess.h - reading and writing user memory from the kernel, SAFELY.
 *
 * THE GOLDEN RULE OF SYSTEM CALLS
 * A pointer that comes from a user program is NOT a pointer the kernel may
 * simply use. It can be:
 *   - NULL, or garbage                -> would crash the kernel
 *   - pointing into KERNEL memory     -> the program could make the kernel
 *                                        read secrets or overwrite itself!
 *   - pointing at read-only memory    -> a write would fault
 *   - partly valid, running off the end of the program's memory
 * So the kernel NEVER dereferences user pointers directly. It copies data
 * in and out with these functions, which
 *   1. check that the whole range lies in the user half of memory, and
 *   2. do the copy with instructions that are allowed to fault (see the
 *      exception table in probe.asm): a bad address returns -EFAULT
 *      instead of crashing.
 */
#ifndef PROC_UACCESS_H
#define PROC_UACCESS_H

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

/* Is [address, address + size) entirely inside user space? */
bool user_range_ok(uintptr_t address, size_t size);

/* 0 or -EFAULT. */
int copy_from_user(void *kernel_destination, const void *user_source, size_t size);
int copy_to_user(void *user_destination, const void *kernel_source, size_t size);

/*
 * Copy a '\0'-terminated string of at most capacity - 1 characters.
 * Returns its length, -EFAULT, or -ENAMETOOLONG if it doesn't fit.
 */
long copy_string_from_user(char *kernel_destination, const char *user_source,
                           size_t capacity);

#endif

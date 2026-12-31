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

/* 0 or -EFAULT.
 *
 * MEMORY ON DEMAND: a program page may not have RAM yet; touching it
 * makes the page-fault handler give it some (mm/fault.c), which may sleep
 * - so these copies may sleep too, and must NOT be called with a spinlock
 * held or interrupts off. If they are, a page that isn't present simply
 * fails the copy with -EFAULT (the handler refuses to sleep there), and a
 * warning names the caller once. */
int copy_from_user(void *kernel_destination, const void *user_source, size_t size);
int copy_to_user(void *user_destination, const void *kernel_source, size_t size);

/*
 * For the rare reader that must look at program memory under a spinlock
 * (sync/futex.c): never sleeps, and fails with -EFAULT for a page that
 * isn't present yet as well as for a bad address. On -EFAULT drop the
 * lock, copy_from_user the same bytes (that faults the page in, or tells
 * a really bad address), and try again.
 */
int copy_from_user_atomic(void *kernel_destination, const void *user_source, size_t size);

/*
 * For a reader holding a MUTEX that others must get quickly (the
 * display's present: Ctrl+Alt+Backspace waits on its lock; audit 7,
 * K962). Never sleeps: a page not present yet fails the copy (-EFAULT),
 * as does a bad address or a no-access page (K93, checked as
 * copy_from_user does). On -EFAULT drop the mutex, call
 * user_fault_in_readable on the same bytes (it brings the pages in,
 * sleeping as needed, or says the address is really bad), take the mutex
 * again, check what may have changed meanwhile, and try again.
 * Preemption is off only for the copy itself: keep `size` small (a row).
 */
int copy_from_user_nosleep(void *kernel_destination, const void *user_source, size_t size);

/* Fault every page of [user_source, user_source + size) in for reading;
 * may sleep. 0, or -EFAULT where the program has no readable memory. */
int user_fault_in_readable(const void *user_source, size_t size);

/* Fault every page of [user_destination, user_destination + size) in for
 * writing, changing nothing (K1071): one atomic no-change write per page
 * (a locked OR with 0), so a byte another thread of the program writes at
 * the same moment is never put back to an older value. May sleep. 0, or
 * -EFAULT where the program has no writable memory. For a caller that must
 * know a buffer takes its data before it takes the data from somewhere it
 * can't put back (a socket's receive queue). */
int user_fault_in_writable(void *user_destination, size_t size);

/*
 * Copy a '\0'-terminated string of at most capacity - 1 characters.
 * Returns its length, -EFAULT, or -ENAMETOOLONG if it doesn't fit.
 */
long copy_string_from_user(char *kernel_destination, const char *user_source,
                           size_t capacity);

/*
 * Copy text of at most `size` bytes that a '\0' may end early (K889:
 * LOG_WRITE copied `size` bytes past a '\0', so text ending just before
 * an unmapped page failed with -EFAULT). Nothing after the '\0' is read.
 * Returns the bytes before the '\0' (or `size` without one), or -EFAULT.
 * Not terminated: the caller adds its own '\0' at the returned length.
 */
long copy_text_from_user(char *kernel_destination, const char *user_source, size_t size);

#endif

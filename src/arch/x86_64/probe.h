/*
 * probe.h - access memory that might fault, safely. See probe.asm for how
 *           the "exception table" makes this work.
 */
#ifndef ARCH_X86_64_PROBE_H
#define ARCH_X86_64_PROBE_H

#include <stdint.h>

/* Read 8 bytes from `address`. Returns 0, or -EFAULT if it isn't readable. */
int probe_read_u64(const void *address, uint64_t *value_out);

/* Write 8 bytes to `address`. Returns 0, or -EFAULT if it isn't writable. */
int probe_write_u64(void *address, uint64_t value);

/*
 * For the exception handler: if `rip` is a registered risky instruction,
 * return the address to continue at. Otherwise return 0.
 */
uint64_t extable_find_fixup(uint64_t rip);

#endif

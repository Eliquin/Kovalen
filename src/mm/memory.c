/*
 * memory.c - global memory variables (see memory.h).
 */
#include "mm/memory.h"

/* Where all of physical RAM is mapped in virtual memory. Set by kmain(). */
uint64_t hhdm_offset;

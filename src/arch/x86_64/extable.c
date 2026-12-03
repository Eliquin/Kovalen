/*
 * extable.c - look up the exception table built by probe.asm.
 */
#include <stdint.h>
#include <stddef.h>
#include "arch/x86_64/probe.h"

/* One entry: a risky instruction and where to go if it faults. */
struct extable_entry {
    uint64_t instruction;
    uint64_t fixup;
};

/* Collected by the linker from every .extable section (see linker.ld). */
extern const struct extable_entry __extable_start[];
extern const struct extable_entry __extable_end[];

uint64_t extable_find_fixup(uint64_t rip)
{
    /* The table is tiny (a handful of entries), so a simple scan is the
     * fastest option. A big kernel like Linux sorts it and uses binary
     * search. */
    for (const struct extable_entry *e = __extable_start; e < __extable_end; e++) {
        if (e->instruction == rip)
            return e->fixup;
    }
    return 0;
}

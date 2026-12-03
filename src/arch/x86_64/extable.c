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
     * search. The entry count comes from the two linker addresses as
     * INTEGERS: to C they are separate objects, which pointers may not be
     * compared or subtracted across. */
    size_t count = (size_t)((uintptr_t)__extable_end - (uintptr_t)__extable_start) /
                   sizeof(struct extable_entry);
    for (size_t i = 0; i < count; i++) {
        if (__extable_start[i].instruction == rip)
            return __extable_start[i].fixup;
    }
    return 0;
}

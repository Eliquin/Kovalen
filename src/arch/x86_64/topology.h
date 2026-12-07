/*
 * topology.h - where each logical processor sits: package, core, thread,
 * and on hybrid parts whether its core is a performance or an efficient
 * one (K108).
 *
 * WHY
 * A "CPU" to the scheduler is a logical processor. With hyper-threading
 * two of them share one core - its temperature sensor, its C-state
 * counters, its caches - and on hybrid parts (Alder Lake and later) the
 * cores themselves differ. The System Monitor needs this to show one
 * temperature per core instead of the same one twice, and a scheduler
 * that knows it can later spread work over cores before threads.
 *
 * HOW
 * Each processor asks CPUID about itself, on itself, while it starts
 * (topology_identify): leaf 0x1F if the processor has it, else 0x0B
 * (extended topology: its x2APIC ID and the width of each level's field
 * in it), else leaves 1 and 4 (Intel's older way: logical processors and
 * cores per package), else nothing is known and each processor counts as
 * a core of its own. Hybrid: CPUID 7 EDX bit 15, then leaf 0x1A gives
 * the core type of the asking processor. Read only, nothing programmed.
 */
#ifndef ARCH_X86_64_TOPOLOGY_H
#define ARCH_X86_64_TOPOLOGY_H

#include <stdint.h>
#include <stdbool.h>

/* Where the answer came from (abi/hwinfo.h, HWINFO_TOPOLOGY_*). */
enum topology_source {
    TOPOLOGY_UNKNOWN  = 0,
    TOPOLOGY_LEAF_1F  = 1,
    TOPOLOGY_LEAF_0B  = 2,
    TOPOLOGY_LEGACY   = 3,      /* CPUID 1 and 4                          */
    TOPOLOGY_ALONE    = 4,      /* nothing said: one processor, one core  */
};

/* The core's kind on a hybrid part (abi/hwinfo.h, HWINFO_CORE_TYPE_*). */
enum core_type {
    CORE_TYPE_SAME        = 0,  /* not a hybrid part: all cores alike     */
    CORE_TYPE_PERFORMANCE = 1,  /* "P-core" (leaf 0x1A type 0x40)         */
    CORE_TYPE_EFFICIENT   = 2,  /* "E-core" (leaf 0x1A type 0x20)         */
    CORE_TYPE_OTHER       = 3,  /* hybrid, a type we don't know           */
};

struct cpu_topology {
    uint32_t apic_id;           /* the x2APIC (or initial APIC) ID it read  */
    uint32_t package;           /* which package (socket)                   */
    uint32_t core;              /* which core within the package            */
    uint32_t thread;            /* which thread within the core (0, 1)      */
    uint8_t  source;            /* enum topology_source                     */
    uint8_t  core_type;         /* enum core_type                           */
    uint8_t  smt_shift;         /* bits of the ID that number the thread    */
    uint8_t  package_shift;     /* bits below the package number            */
};

/* What the CALLING processor is: CPUID on itself, nothing else. */
void topology_identify(struct cpu_topology *out);

/*
 * The arithmetic, apart from CPUID, so tests can feed it the answers of
 * other processors: split an APIC ID with the two shifts.
 */
void topology_split(uint32_t apic_id, uint8_t smt_shift, uint8_t package_shift,
                    struct cpu_topology *out);

/* The core type from leaf 0x1A's EAX (the hybrid flag already checked). */
enum core_type topology_core_type(uint32_t leaf_1a_eax);

/* Smallest n with (1 << n) >= count (count 0 or 1: 0). */
uint8_t topology_bits_for(uint32_t count);

#endif

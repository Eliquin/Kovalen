/*
 * kovalen_dotnet_gc.c - linked into every C# program for Kovalen by
 * tools/kovalen-dotnet-link (docs/CSHARP.md section 4, "The GC's range").
 *
 * Why: .NET's GC sets aside one range of addresses for its heap at start
 * (System.GC.RegionRange; by default 256 GiB or twice the RAM) and can
 * never commit more heap than that range holds. Kovalen allows one
 * mapping of at most 4 GiB (MEMORY_MAP_MAX_BYTES, src/abi/memory.h) and a
 * program at most eight times its memory limit in all (the limit: half
 * the RAM, at least 256 MiB, at most 8 GiB; src/proc/process.h), so the
 * GC's default fails at start. Kovalen.props used to bake a fixed 1 GiB
 * range in, which fits the smallest machine but held every C# heap under
 * 1 GiB on a machine whose programs may use 8 GiB (audit 14, r3-langs M2).
 *
 * What: before main (a constructor, so before RhInitialize's
 * InitializeGC reads its settings), when neither the environment
 * (DOTNET_GCRegionRange, COMPlus_GCRegionRange) nor the program's own
 * project (the System.GC.RegionRange knob baked into it) names a range,
 * the range is set for this machine: the RAM, at least 1 GiB, at most
 * 4 GiB, in whole MiB. That is twice the program's memory limit, which is
 * what .NET's documentation advises ("two times the amount of physical
 * memory available to your process"), held to what one mapping may be.
 * It always fits the eight-times rule: 8 x limit >= 4 x RAM for RAM up to
 * 16 GiB, and >= 64 GiB above; on the smallest machine 1 GiB of 2 GiB.
 *
 * How it reaches the GC: through the environment variable the GC reads
 * itself (the runtime's RhConfig, at InitializeGC). It is set here and
 * taken away again right after InitializeGC (kovalen_gc_range_read(),
 * called by tools/kovalen_dotnet_cookie.c from RhInitialize's cookie
 * step, which comes after InitializeGC), so the program's children never
 * inherit it as if it were their own setting.
 *
 * A range given by the environment or the project is left alone: if it
 * does not fit, the GC stops the program at start with its message
 * (csharp_hostile_input_is_refused_cleanly), never anything worse.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysinfo.h>

/* The runtime's (src/coreclr/nativeaot/Runtime/RhConfig.cpp): the knobs
 * baked into the program from its runtimeconfig, static data that is
 * there before the runtime starts. Returns their count. */
uint32_t RhGetKnobValues(char ***keys, char ***values);

void kovalen_gc_range_read(void);
uint64_t kovalen_gc_range_chosen(void);

#define KV_MIB              (1ull << 20)
#define KV_GC_RANGE_LEAST   (1ull << 30)  /* fits the 256 MiB machine (2 GiB) */
#define KV_GC_RANGE_MOST    (1ull << 32)  /* MEMORY_MAP_MAX_BYTES             */
#define KV_GC_VARIABLE      "DOTNET_GCRegionRange"

static uint64_t chosen;     /* the range set here; 0: none (given elsewhere) */

static int knob_names_a_range(void)
{
    char **keys = NULL, **values = NULL;
    uint32_t n = RhGetKnobValues(&keys, &values);
    for (uint32_t i = 0; keys && i < n; i++)
        if (keys[i] && strcmp(keys[i], "System.GC.RegionRange") == 0)
            return 1;
    return 0;
}

/* The range for a machine with `ram` bytes (0: unknown). */
static uint64_t range_for(uint64_t ram)
{
    uint64_t r = ram;
    if (r < KV_GC_RANGE_LEAST)
        r = KV_GC_RANGE_LEAST;      /* (unknown RAM too: the least always fits) */
    if (r > KV_GC_RANGE_MOST)
        r = KV_GC_RANGE_MOST;
    return r & ~(KV_MIB - 1);
}

__attribute__((constructor))
static void kovalen_gc_range_choose(void)
{
    if (getenv(KV_GC_VARIABLE) || getenv("COMPlus_GCRegionRange") || knob_names_a_range())
        return;
    struct sysinfo si;
    uint64_t ram = 0;
    if (sysinfo(&si) == 0)
        ram = (uint64_t)si.totalram * (si.mem_unit ? si.mem_unit : 1);
    uint64_t r = range_for(ram);
    char text[24];
    /* The GC reads its environment variables as hexadecimal. */
    snprintf(text, sizeof text, "%llx", (unsigned long long)r);
    if (setenv(KV_GC_VARIABLE, text, 1) == 0)
        chosen = r;
    /* (If setenv fails - no memory before main - the GC uses its default,
     * which does not fit, and stops the program at start with its
     * message: a clean refusal, not a smaller heap in silence.) */
}

/* RhInitialize's InitializeGC has read its settings: the variable goes. */
void kovalen_gc_range_read(void)
{
    if (chosen)
        unsetenv(KV_GC_VARIABLE);
}

/* The range chosen here (0: the environment's or the project's), for
 * cstests' check (src/proc/csharp_test.c). */
uint64_t kovalen_gc_range_chosen(void)
{
    return chosen;
}

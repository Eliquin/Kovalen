/*
 * mem - how the memory is used (G8d: the kernel shell's `mem`, as a
 * program; STATS_MEMORY and SYS_PROCESS_LIST, which anyone may read).
 *
 * RAM (the firmware's, the kernel's to hand out, free, the largest free
 * piece), what holds it (programs, shared memory, the file cache, the
 * kernel's heap and page tables), and each program's share.
 *
 *   mem map     root: the physical memory map the boot loader gave, and
 *               the paging features (STATS_MEMORY_MAP)
 *   mem check   root: the page allocator's and the heap's own data walked
 *               for damage, read-only (STATS_MEMORY_CHECK)
 *   mem strict on|off
 *               root: strict memory promises (MEMORY_POLICY, K851,
 *               docs/COMPRESSED_MEMORY.md): with it on, the RAM that
 *               compression saves is not promised to programs
 *
 * Compressed memory (STATS_COMPRESSED, K851) is shown with the rest.
 */
#include "command.h"
#include "lib/errno.h"
#include "abi/stats.h"

static struct command c = {
    .name = "mem",
    .group = HELP_GROUP_SYSTEM,
    .usage = "mem [map | check | strict on|off]",
    .about = "Shows how the memory is used, and each program's share ('ps' shows the\n"
             "programs in detail). Root: 'map' the physical memory map, 'check' the\n"
             "kernel's allocators checked for damage, 'strict on' promises programs\n"
             "only real RAM (not what compression saves), 'strict off' the default.",
    .options = COMMAND_JSON,
};

static void line(const char *label, uint64_t bytes, const char *note)
{
    char text[24];
    command_size_text(bytes, text, sizeof text);
    command_print(&c, "%-22s %10s%s%s\n", label, text, note[0] ? "  " : "", note);
}

/* The kernel's refusal of a root diagnostic, in words. */
static void refused(const char *what, int err)
{
    if (err == -EPERM)
        command_error(&c, err, "only root may read %s ('sudo mem %s')", what, what);
    else if (err == -EACCES)
        command_error(&c, err, "an agent may not read %s", what);
    else
        command_error(&c, err, "can't read %s: %s", what, error_name(err));
}

static int show_memory_map(void)
{
    static struct stats_memory_map m;
    int err = stats_memory_map(&m);
    if (err < 0) {
        refused("map", err);
        return command_end(&c);
    }
    uint32_t shown = m.shown <= STATS_MAP_ENTRIES ? m.shown : STATS_MAP_ENTRIES;
    if (c.json) {
        json_array(&c, "regions");
        for (uint32_t i = 0; i < shown; i++) {
            json_object(&c, NULL);
            json_uint(&c, "base", m.entries[i].base);
            json_uint(&c, "length", m.entries[i].length);
            json_string(&c, "type", m.entries[i].type_name);
            json_end_object(&c);
        }
        json_end_array(&c);
        json_uint(&c, "regions_total", m.count);
        json_uint(&c, "dropped", m.dropped);
        json_uint(&c, "lost_pages", m.lost_pages);
        json_bool(&c, "no_execute", (m.paging & STATS_PAGING_NX) != 0);
        json_bool(&c, "page_attribute_table", (m.paging & STATS_PAGING_PAT) != 0);
        json_bool(&c, "global_pages", (m.paging & STATS_PAGING_GLOBAL) != 0);
        json_uint(&c, "kernel_area_used_pages", m.kva_used_pages);
        json_uint(&c, "kernel_area_pages", m.kva_total_pages);
        return command_end(&c);
    }
    command_print(&c, "Physical memory map (from the boot loader):\n");
    command_print(&c, "  %-18s %-18s %10s  %s\n", "Start", "End", "Size KiB", "Type");
    for (uint32_t i = 0; i < shown; i++) {
        const struct stats_map_entry *e = &m.entries[i];
        command_print(&c, "  %016llx   %016llx   %10llu  %s\n", (unsigned long long)e->base,
                      (unsigned long long)(e->base + e->length),
                      (unsigned long long)(e->length / 1024), e->type_name);
    }
    if (m.count > shown)
        command_print(&c, "  ... and %u more regions\n", m.count - shown);
    if (m.dropped > 0)
        command_print(&c, "  WARNING: %llu memory map entries were ignored\n",
                      (unsigned long long)m.dropped);
    if (m.lost_pages > 0)
        command_print(&c, "  WARNING: %llu usable pages ignored (too many regions)\n",
                      (unsigned long long)m.lost_pages);
    command_print(&c, "  no-execute protection: %s\n",
                  (m.paging & STATS_PAGING_NX) ? "on" : "NOT SUPPORTED by this CPU");
    command_print(&c, "  caching: %s; global pages: %s\n",
                  (m.paging & STATS_PAGING_PAT) ? "own page attribute table (write-combining "
                                                  "screen)" : "CPU defaults (NO page attribute "
                                                  "table)",
                  (m.paging & STATS_PAGING_GLOBAL) ? "on" : "not supported");
    command_print(&c, "  kernel area: %llu of %llu pages, %llu blocks (%llu device mappings)\n",
                  (unsigned long long)m.kva_used_pages, (unsigned long long)m.kva_total_pages,
                  (unsigned long long)m.kva_allocations,
                  (unsigned long long)m.kva_device_mappings);
    return command_end(&c);
}

static int show_memory_check(void)
{
    struct stats_memory_check m;
    int err = stats_memory_check(&m);
    if (err < 0) {
        refused("check", err);
        return command_end(&c);
    }
    m.pages_problem[sizeof m.pages_problem - 1] = '\0';
    m.heap_problem[sizeof m.heap_problem - 1] = '\0';
    if (c.json) {
        json_bool(&c, "page_allocator_ok", m.pages_ok != 0);
        json_string(&c, "page_allocator_problem", m.pages_problem);
        json_bool(&c, "kernel_heap_ok", m.heap_ok != 0);
        json_string(&c, "kernel_heap_problem", m.heap_problem);
    } else {
        command_print(&c, "Page allocator: %s%s\n", m.pages_ok ? "consistent" : "PROBLEM: ",
                      m.pages_ok ? "" : m.pages_problem);
        command_print(&c, "Kernel heap:    %s%s\n", m.heap_ok ? "consistent" : "PROBLEM: ",
                      m.heap_ok ? "" : m.heap_problem);
    }
    int end = command_end(&c);
    return end != 0 ? end : (m.pages_ok && m.heap_ok ? 0 : 1);
}

/* A program's compressed bytes, 0 if none or unknown. */
static uint64_t compressed_of(const struct stats_compressed *z, int zerr, int64_t pid)
{
    if (zerr < 0)
        return 0;
    for (uint32_t i = 0; i < z->processes && i < STATS_COMPRESSED_PROCESSES; i++)
        if (z->process[i].pid == pid)
            return z->process[i].bytes;
    return 0;
}

/* `mem strict on|off` (root). */
static int set_strict(const char *value)
{
    int on = strcmp(value, "on") == 0 ? 1 : strcmp(value, "off") == 0 ? 0 : -1;
    if (on < 0)
        return command_usage(&c, "strict takes on or off, not %s", value);
    int err = memory_set_strict(on);
    if (err == -EPERM)
        command_error(&c, err, "only root may change it ('sudo mem strict %s')", value);
    else if (err < 0)
        command_error(&c, err, "can't change it: %s", error_name(err));
    else if (c.json)
        json_bool(&c, "strict", on == 1);
    else
        command_print(&c, "Strict memory promises: %s\n", on ? "on" : "off");
    return command_end(&c);
}

static int selftest(void)
{
    int failures = 0;
    /* A UEFI memory map can have a few hundred regions (70 bytes each). */
    static char out[65536];
    const char *plain[] = { "mem" };
    COMMAND_CHECK(failures, command_run_capture(plain, 1, out, sizeof out) == 0 &&
                            command_contains(out, "RAM (firmware)") &&
                            command_contains(out, "Programs:"), "the lines");
    const char *json[] = { "mem", "--json" };
    COMMAND_CHECK(failures, command_run_capture(json, 2, out, sizeof out) == 0 &&
                            command_contains(out, "\"available_bytes\":") &&
                            command_contains(out, "\"programs\":[{\"pid\":"), "--json");
    struct account_entry me;
    bool root = identity(&me) == 0 && me.uid == 0;
    const char *check[] = { "mem", "check" };
    int r = command_run_capture(check, 2, out, sizeof out);
    COMMAND_CHECK(failures, root ? r == 0 && command_contains(out, "Page allocator: consistent") &&
                                       command_contains(out, "Kernel heap:    consistent")
                                 : r == 1 && command_contains(out, "only root"),
                  "check: consistent (root), or refused");
    const char *map[] = { "mem", "map" };
    r = command_run_capture(map, 2, out, sizeof out);
    COMMAND_CHECK(failures, root ? r == 0 && command_contains(out, "usable") &&
                                       command_contains(out, "no-execute protection: on")
                                 : r == 1 && command_contains(out, "only root"),
                  "map: the regions (root), or refused");
    const char *strict_bad[] = { "mem", "strict", "maybe" };
    COMMAND_CHECK(failures, command_run_capture(strict_bad, 3, out, sizeof out) != 0,
                  "strict: on or off only");
    int was = memory_strict();
    const char *strict_same[] = { "mem", "strict", was == 1 ? "on" : "off" };
    r = command_run_capture(strict_same, 3, out, sizeof out);
    COMMAND_CHECK(failures, root ? r == 0 && command_contains(out, "Strict memory promises")
                                 : r == 1 && command_contains(out, "only root"),
                  "strict: set (root), or refused");
    COMMAND_CHECK(failures, memory_strict() == was, "strict: unchanged");
    COMMAND_CHECK(failures, command_run_capture(plain, 1, out, sizeof out) == 0 &&
                            command_contains(out, "Compressed"), "the compressed line");
    const char *map_json[] = { "mem", "--json", "map" };
    if (root)
        COMMAND_CHECK(failures, command_run_capture(map_json, 3, out, sizeof out) == 0 &&
                                command_contains(out, "\"regions\":[{\"base\":"),
                      "map --json");
    printf("mem selftest: %s\n", failures == 0 ? "passed" : "FAILED");
    return failures == 0 ? 0 : 1;
}

int main(int argc, char **argv)
{
    int r = command_begin(&c, &argc, argv);
    if (r != COMMAND_RUN)
        return r;
    if (c.selftest)
        return selftest();
    if (argc == 2 && strcmp(argv[1], "map") == 0)
        return show_memory_map();
    if (argc == 2 && strcmp(argv[1], "check") == 0)
        return show_memory_check();
    if (argc == 3 && strcmp(argv[1], "strict") == 0)
        return set_strict(argv[2]);
    if (argc > 1)
        return command_usage(&c, "no option %s", argv[1]);
    struct memory_stats m;
    int err = stats_memory(&m);
    if (err < 0) {
        command_error(&c, err, "the kernel did not say: %s", error_name(err));
        return command_end(&c);
    }
    static struct stats_compressed z;
    int zerr = stats_compressed(&z);
    struct process_entry *list = malloc(PROCESS_LIST_MAX * sizeof *list);
    long n = list != NULL ? process_list(list, PROCESS_LIST_MAX) : -ENOMEM;
    if (c.json) {
        json_uint(&c, "reported_bytes", m.reported);
        json_uint(&c, "managed_bytes", m.managed);
        json_uint(&c, "available_bytes", m.available);
        json_uint(&c, "largest_free_bytes", m.largest_free);
        json_uint(&c, "peak_used_bytes", m.peak_used);
        json_uint(&c, "programs_bytes", m.programs);
        json_uint(&c, "promised_bytes", m.promised);
        json_uint(&c, "shared_bytes", m.shared);
        json_uint(&c, "file_cache_bytes", m.file_cache);
        json_uint(&c, "file_cache_dirty_bytes", m.file_cache_dirty);
        json_uint(&c, "page_cache_bytes", m.page_cache);
        json_uint(&c, "kernel_heap_bytes", m.kernel_heap);
        json_uint(&c, "kernel_heap_used_bytes", m.kernel_heap_used);
        json_uint(&c, "page_tables_bytes", m.page_tables);
        json_uint(&c, "failed_allocations", m.failed_allocations);
        json_uint(&c, "reclaim_low_bytes", m.reclaim_low);
        json_uint(&c, "reclaim_high_bytes", m.reclaim_high);
        json_uint(&c, "reclaimed_background_bytes", m.reclaimed_background);
        json_uint(&c, "reclaimed_direct_bytes", m.reclaimed_direct);
        if (zerr == 0) {
            json_uint(&c, "compressed_bytes", z.pages_bytes);
            json_uint(&c, "compressed_pool_bytes", z.pool_bytes);
            json_uint(&c, "compressed_counted_bytes", z.counted_bytes);
            json_bool(&c, "strict", z.strict != 0);
        }
        json_array(&c, "programs");
        for (long i = 0; i < n; i++) {
            if (list[i].state != PROCESS_ENTRY_RUNNING)
                continue;
            json_object(&c, NULL);
            json_int(&c, "pid", list[i].pid);
            json_string(&c, "name", list[i].name);
            json_uint(&c, "memory_bytes", list[i].memory_bytes);
            json_uint(&c, "compressed_bytes", compressed_of(&z, zerr, list[i].pid));
            json_end_object(&c);
        }
        json_end_array(&c);
    } else {
        char note[64];
        line("RAM (firmware)", m.reported, "");
        line("Managed by Kovalen", m.managed, "");
        line("Free", m.available, "");
        command_size_text(m.largest_free, note, sizeof note);
        line("Largest free piece", m.largest_free, "");
        line("Most ever in use", m.peak_used, "");
        line("Programs", m.programs, "");
        if (m.promised)
            line("Promised to programs", m.promised, "(asked for, not touched yet)");
        line("Shared memory", m.shared, "(window pictures and the like)");
        command_size_text(m.file_cache_dirty, note, sizeof note);
        char dirty[80];
        snprintf(dirty, sizeof dirty, "(%s not yet on the disk)", note);
        line("File cache", m.file_cache, dirty);
        line("Files kept for mapping", m.page_cache, "");
        line("Kernel heap", m.kernel_heap, "");
        line("Page tables", m.page_tables, "");
        if (m.reclaim_low) {
            command_size_text(m.reclaim_high, note, sizeof note);
            char keep[96];
            snprintf(keep, sizeof keep, "(cache given back up to %s when free goes below)", note);
            line("Kept free", m.reclaim_low, keep);
            line("Cache given back early", m.reclaimed_background, "(by the memory keeper)");
            line("Cache given back late", m.reclaimed_direct, "(inside a request for memory)");
        }
        if (zerr == 0) {
            char pool[24], why[96];
            command_size_text(z.pool_bytes, pool, sizeof pool);
            snprintf(why, sizeof why, "(cold program pages, in %s of RAM)", pool);
            line("Compressed", z.pages_bytes, why);
            command_print(&c, "Strict memory promises: %s\n", z.strict ? "on" : "off");
        }
        if (m.failed_allocations)
            command_print(&c, "%lu request(s) for memory were refused since the start.\n",
                          (unsigned long)m.failed_allocations);
        long running = 0;
        for (long i = 0; i < n; i++)
            running += list[i].state == PROCESS_ENTRY_RUNNING;
        command_print(&c, "Programs: %ld running", running);
        bool first = true;
        for (long i = 0; i < n; i++) {
            if (list[i].state != PROCESS_ENTRY_RUNNING)
                continue;
            command_print(&c, "%s %s %lu KiB", first ? ":" : ",", list[i].name,
                          (unsigned long)(list[i].memory_bytes / 1024));
            uint64_t packed = compressed_of(&z, zerr, list[i].pid);
            if (packed)
                command_print(&c, " (+%lu KiB compressed)", (unsigned long)(packed / 1024));
            first = false;
        }
        command_print(&c, "\n");
    }
    if (n < 0)
        command_error(&c, (int)n, "the programs could not be listed: %s", error_name((int)n));
    free(list);
    return command_end(&c);
}

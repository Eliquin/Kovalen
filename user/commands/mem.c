/*
 * mem - how the memory is used (G8d: the kernel shell's `mem`, as a
 * program; STATS_MEMORY and SYS_PROCESS_LIST, which anyone may read).
 *
 * RAM (the firmware's, the kernel's to hand out, free, the largest free
 * piece), what holds it (programs, shared memory, the file cache, the
 * kernel's heap and page tables), and each program's share.
 *
 * 'mem map' and 'mem check' read the kernel's own tables; a program can't
 * yet (G8d stage 4: the diagnostics call): until then they are typed in
 * the kernel's console, and this says so.
 */
#include "command.h"
#include "lib/errno.h"
#include "abi/stats.h"

static struct command c = {
    .name = "mem",
    .usage = "mem",
    .about = "Shows how the memory is used, and each program's share ('ps' shows the\n"
             "programs in detail).",
    .options = COMMAND_JSON,
};

static void line(const char *label, uint64_t bytes, const char *note)
{
    char text[24];
    command_size_text(bytes, text, sizeof text);
    command_print(&c, "%-22s %10s%s%s\n", label, text, note[0] ? "  " : "", note);
}

static int selftest(void)
{
    int failures = 0;
    static char out[8192];
    const char *plain[] = { "mem" };
    COMMAND_CHECK(failures, command_run_capture(plain, 1, out, sizeof out) == 0 &&
                            command_contains(out, "RAM (firmware)") &&
                            command_contains(out, "Programs:"), "the lines");
    const char *json[] = { "mem", "--json" };
    COMMAND_CHECK(failures, command_run_capture(json, 2, out, sizeof out) == 0 &&
                            command_contains(out, "\"available_bytes\":") &&
                            command_contains(out, "\"programs\":[{\"pid\":"), "--json");
    const char *check[] = { "mem", "check" };
    COMMAND_CHECK(failures, command_run_capture(check, 2, out, sizeof out) == 1 &&
                            command_contains(out, "kernel's console"), "check: said where");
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
    if (argc == 2 && (strcmp(argv[1], "map") == 0 || strcmp(argv[1], "check") == 0)) {
        command_error(&c, -ENOSYS, "'mem %s' reads the kernel's own tables, which a program "
                      "can't read yet: type it in the kernel's console", argv[1]);
        return command_end(&c);
    }
    if (argc > 1)
        return command_usage(&c, "no option %s", argv[1]);
    struct memory_stats m;
    int err = stats_memory(&m);
    if (err < 0) {
        command_error(&c, err, "the kernel did not say: %s", error_name(err));
        return command_end(&c);
    }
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
        json_array(&c, "programs");
        for (long i = 0; i < n; i++) {
            if (list[i].state != PROCESS_ENTRY_RUNNING)
                continue;
            json_object(&c, NULL);
            json_int(&c, "pid", list[i].pid);
            json_string(&c, "name", list[i].name);
            json_uint(&c, "memory_bytes", list[i].memory_bytes);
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
            first = false;
        }
        command_print(&c, "\n");
    }
    if (n < 0)
        command_error(&c, (int)n, "the programs could not be listed: %s", error_name((int)n));
    free(list);
    return command_end(&c);
}

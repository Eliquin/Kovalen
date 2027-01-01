/*
 * status - the computer at a glance, once (K1785, owner's request of 1
 * January 2027): a few short paragraphs a person can read in one look,
 * not a live view.
 *
 *   Memory      RAM in use of what Kovalen manages, and what is free;
 *               the file cache and compressed memory inside "in use"
 *               (STATS_MEMORY, STATS_COMPRESSED - as `mem`)
 *   Processors  how busy, measured over 250 ms (cpu_use.h: the Task
 *               Manager's arithmetic, shared)
 *   Storage     used and total of each mounted volume on a real disk
 *               (volumes in memory, /tmp, and bind mounts left out - `df`
 *               shows every mount)
 *   Up for      as `uptime` says it (command_duration_text)
 *   Programs    the caller's running programs with their pids (the same
 *               list `ps` gets: the kernel decides what may be seen), then
 *               how to stop one with `kill`
 *
 * No new kernel interface: every call here is one anyone may make. A part
 * the kernel doesn't answer is said as such, the rest still shown, and
 * the exit code is 1. --json gives the same facts for programs and agents
 * (docs/AI.md 3.1).
 */
#include "command.h"
#include "cpu_use.h"
#include "lib/errno.h"
#include "abi/stats.h"

#define SAMPLE_MS   250
#define MOUNTS_MAX  64

static struct command c = {
    .name = "status",
    .group = HELP_GROUP_SYSTEM,
    .usage = "status",
    .about = "Prints, once, how the computer is doing: memory in use and free, how busy\n"
             "the processors are (measured over 250 ms), the space on each disk volume,\n"
             "how long it has been up, and your running programs with their process\n"
             "numbers (PIDs), so you can stop one with 'kill PID'.",
    .options = COMMAND_JSON,
};

static void size_text(uint64_t bytes, char *out, size_t size)
{
    command_size_text(bytes, out, size);
}

static void memory_part(void)
{
    struct memory_stats m;
    int err = stats_memory(&m);
    if (err < 0) {
        command_error(&c, err, "the kernel did not say how memory is used: %s",
                      error_name(err));
        return;
    }
    static struct stats_compressed z;
    int zerr = stats_compressed(&z);
    uint64_t available = m.available < m.managed ? m.available : m.managed;
    uint64_t used = m.managed - available;
    if (c.json) {
        json_object(&c, "memory");
        json_uint(&c, "total_bytes", m.managed);
        json_uint(&c, "used_bytes", used);
        json_uint(&c, "available_bytes", available);
        json_uint(&c, "firmware_bytes", m.reported);
        json_uint(&c, "file_cache_bytes", m.file_cache);
        json_uint(&c, "file_cache_dirty_bytes", m.file_cache_dirty);
        if (zerr == 0) {
            json_uint(&c, "compressed_bytes", z.pages_bytes);
            json_uint(&c, "compressed_pool_bytes", z.pool_bytes);
        } else {
            json_null(&c, "compressed_bytes");
        }
        json_end_object(&c);
        return;
    }
    char used_text[24], total_text[24], free_text[24], cache[24];
    size_text(used, used_text, sizeof used_text);
    size_text(m.managed, total_text, sizeof total_text);
    size_text(available, free_text, sizeof free_text);
    size_text(m.file_cache, cache, sizeof cache);
    command_print(&c, "Memory: %s of %s in use, %s free. The file cache holds %s of it "
                  "(its clean part is given back when programs need the room)",
                  used_text, total_text, free_text, cache);
    if (zerr == 0 && z.pages_bytes > 0) {
        char packed[24], pool[24];
        size_text(z.pages_bytes, packed, sizeof packed);
        size_text(z.pool_bytes, pool, sizeof pool);
        command_print(&c, "; %s of cold program memory is compressed into %s", packed, pool);
    } else if (zerr == 0) {
        command_print(&c, "; nothing is compressed");
    }
    command_print(&c, ".\n");
}

static void processor_part(void)
{
    uint32_t permille = 0, processors = 0;
    int err = cpu_use_sample(SAMPLE_MS, &permille, &processors);
    if (err < 0) {
        command_error(&c, err, "the processors could not be measured: %s", error_name(err));
        return;
    }
    if (c.json) {
        json_object(&c, "processors");
        json_uint(&c, "count", processors);
        json_uint(&c, "busy_permille", permille);
        json_uint(&c, "sample_ms", SAMPLE_MS);
        json_end_object(&c);
        return;
    }
    command_print(&c, "Processors: %u.%u%% busy across %u processor%s (measured over %u ms).\n",
                  permille / 10, permille % 10, processors, processors == 1 ? "" : "s",
                  SAMPLE_MS);
}

static void storage_part(void)
{
    static struct volume_mount mounts[MOUNTS_MAX];
    long n = volume_mounts(mounts, MOUNTS_MAX);
    if (n < 0) {
        command_error(&c, (int)n, "can't list the mounted volumes: %s", error_name((int)n));
        return;
    }
    long listed = n < MOUNTS_MAX ? n : MOUNTS_MAX;
    unsigned shown = 0;
    if (c.json)
        json_array(&c, "storage");
    for (long i = 0; i < listed; i++) {
        const struct volume_mount *m = &mounts[i];
        if (m->flags & VOLUME_MOUNT_BIND)
            continue;                   /* a folder shown elsewhere: no volume */
        struct fs_info info;
        if (fs_info(m->path, &info) < 0)
            continue;                   /* unmounted meanwhile, or not ours to see */
        info.device[sizeof info.device - 1] = '\0';
        info.type[sizeof info.type - 1] = '\0';
        if (info.device[0] == '\0')
            continue;                   /* a volume in memory (/, /bin, /tmp) */
        uint64_t free_bytes = info.free_bytes < info.total_bytes ? info.free_bytes
                                                                 : info.total_bytes;
        if (c.json) {
            json_object(&c, NULL);
            json_string(&c, "path", m->path);
            json_string(&c, "type", info.type);
            json_string(&c, "device", info.device);
            json_uint(&c, "total_bytes", info.total_bytes);
            json_uint(&c, "used_bytes", info.total_bytes - free_bytes);
            json_uint(&c, "free_bytes", free_bytes);
            json_bool(&c, "read_only", info.read_only != 0);
            json_end_object(&c);
        } else {
            char used[24], total[24], free_text[24];
            size_text(info.total_bytes - free_bytes, used, sizeof used);
            size_text(info.total_bytes, total, sizeof total);
            size_text(free_bytes, free_text, sizeof free_text);
            if (shown == 0)
                command_print(&c, "Storage:\n");
            command_print(&c, "  %s (%s on %s): %s used of %s, %s free%s\n", m->path,
                          info.type, info.device, used, total, free_text,
                          info.read_only ? " (read-only)" : "");
        }
        shown++;
    }
    if (c.json) {
        json_end_array(&c);
        json_bool(&c, "storage_cut", n > MOUNTS_MAX);
        return;
    }
    if (shown == 0)
        command_print(&c, "Storage: no volume on a disk is mounted (only volumes in memory; "
                      "'df' shows them).\n");
    if (n > MOUNTS_MAX)
        command_print(&c, "  (only the first %d mounts were read; 'df' shows them all)\n",
                      MOUNTS_MAX);
}

static void uptime_part(void)
{
    uint64_t ms = uptime_ms();
    if (c.json) {
        json_uint(&c, "uptime_ms", ms);
        return;
    }
    char span[48];
    command_duration_text(ms, span, sizeof span);
    command_print(&c, "Up for %s.\n", span);
}

/* A program of the caller's to list: running, the caller's own account,
 * not a system service (nor process 1), and not this very status. */
static bool listed_program(const struct process_entry *p, uint32_t uid, int64_t self)
{
    return p->state == PROCESS_ENTRY_RUNNING && p->uid == uid && p->pid != self &&
           !(p->flags & (PROCESS_ENTRY_SERVICE | PROCESS_ENTRY_INIT));
}

static void programs_part(void)
{
    struct account_entry me;
    int err = identity(&me);
    if (err < 0) {
        command_error(&c, err, "can't tell whose programs to list: %s", error_name(err));
        return;
    }
    me.name[sizeof me.name - 1] = '\0';
    if (me.name[0] == '\0')                     /* an account with no entry */
        snprintf(me.name, sizeof me.name, "uid %u", me.uid);
    struct process_entry *list = malloc(PROCESS_LIST_MAX * sizeof *list);
    if (list == NULL) {
        command_error(&c, -ENOMEM, "out of memory");
        return;
    }
    long n = process_list(list, PROCESS_LIST_MAX);
    if (n < 0) {
        command_error(&c, (int)n, "can't list the programs: %s", error_name((int)n));
        free(list);
        return;
    }
    if (n > PROCESS_LIST_MAX)
        n = PROCESS_LIST_MAX;
    int64_t self = getpid();
    unsigned count = 0;
    for (long i = 0; i < n; i++)
        count += listed_program(&list[i], me.uid, self);
    if (c.json) {
        json_string(&c, "account", me.name);
        json_array(&c, "programs");
    } else {
        command_print(&c, "Your programs (%s): %u running%s\n", me.name, count,
                      count > 0 ? "" : ".");
        if (count > 0)
            command_print(&c, "    PID  %-16s %10s\n", "PROGRAM", "MEMORY");
    }
    for (long i = 0; i < n; i++) {
        const struct process_entry *p = &list[i];
        if (!listed_program(p, me.uid, self))
            continue;
        char name[sizeof p->name];
        memcpy(name, p->name, sizeof name);
        name[sizeof name - 1] = '\0';
        bool fg = p->flags & PROCESS_ENTRY_FOREGROUND;
        bool suspended = p->flags & PROCESS_ENTRY_SUSPENDED;
        if (c.json) {
            json_object(&c, NULL);
            json_int(&c, "pid", p->pid);
            json_string(&c, "name", name);
            json_uint(&c, "memory_bytes", p->memory_bytes);
            json_bool(&c, "foreground", fg);
            json_bool(&c, "suspended", suspended);
            json_end_object(&c);
            continue;
        }
        char memory[24];
        size_text(p->memory_bytes, memory, sizeof memory);
        command_print(&c, "  %5ld  %-16s %10s%s%s\n", (long)p->pid, name, memory,
                      fg ? "  [has the keyboard]" : "", suspended ? "  [suspended]" : "");
    }
    if (c.json)
        json_end_array(&c);
    else if (count > 0)
        command_print(&c, "To stop one: kill PID ('kill -9 PID' if it won't stop)\n");
    free(list);
}

static int selftest(void)
{
    int failures = 0;
    static char out[16384];
    const char *plain[] = { "status" };
    COMMAND_CHECK(failures, command_run_capture(plain, 1, out, sizeof out) == 0,
                  "runs, exit 0");
    COMMAND_CHECK(failures, command_contains(out, "Memory: ") &&
                            command_contains(out, " in use, ") &&
                            command_contains(out, " free. The file cache holds "),
                  "the memory paragraph");
    COMMAND_CHECK(failures, command_contains(out, "Processors: ") &&
                            command_contains(out, "(measured over 250 ms)"),
                  "the processors paragraph");
    COMMAND_CHECK(failures, command_contains(out, "Storage"), "the storage paragraph");
    COMMAND_CHECK(failures, command_contains(out, "Up for "), "the uptime line");
    COMMAND_CHECK(failures, command_contains(out, "Your programs ("), "the programs");
    /* This self-test is itself one of the caller's programs: listed, with
     * its pid, and the hint after the list. */
    char mine[48];
    snprintf(mine, sizeof mine, "  %5ld  status", (long)getpid());
    COMMAND_CHECK(failures, command_contains(out, mine), "this program listed with its pid");
    COMMAND_CHECK(failures,
                  command_contains(out, "To stop one: kill PID ('kill -9 PID' if it won't stop)"),
                  "the hint how to stop one");
    const char *json[] = { "status", "--json" };
    COMMAND_CHECK(failures, command_run_capture(json, 2, out, sizeof out) == 0 &&
                            command_json_whole(out) &&
                            command_contains(out, "\"memory\":{\"total_bytes\":") &&
                            command_contains(out, "\"processors\":{\"count\":") &&
                            command_contains(out, "\"storage\":[") &&
                            command_contains(out, "\"uptime_ms\":") &&
                            command_contains(out, "\"programs\":[{\"pid\":") &&
                            command_contains(out, "\"ok\":true"),
                  "--json: whole, every part");
    const char *extra[] = { "status", "now" };
    COMMAND_CHECK(failures, command_run_capture(extra, 2, out, sizeof out) == 2,
                  "arguments: the usage, exit 2");
    const char *help[] = { "status", "--help" };
    COMMAND_CHECK(failures, command_run_capture(help, 2, out, sizeof out) == 0 &&
                            command_contains(out, "Group: system"), "--help and its group");
    /* The shared measurement's refusals. */
    uint32_t permille, processors;
    COMMAND_CHECK(failures, cpu_use_sample(0, &permille, &processors) == -EINVAL &&
                            cpu_use_sample(CPU_USE_SAMPLE_MAX_MS + 1, &permille,
                                           &processors) == -EINVAL,
                  "cpu_use_sample: a sample out of range refused");
    COMMAND_CHECK(failures, cpu_use_sample(50, &permille, &processors) == 0 &&
                            permille <= CPU_USE_PERMILLE_MAX && processors >= 1,
                  "cpu_use_sample: a share and a count");
    char span[48];
    command_duration_text(90061000, span, sizeof span);
    COMMAND_CHECK(failures, strcmp(span, "1d 1h 01m 01s") == 0, "a day and more");
    command_duration_text(3723000, span, sizeof span);
    COMMAND_CHECK(failures, strcmp(span, "1h 02m 03s") == 0, "an hour and more");
    printf("status selftest: %s\n", failures == 0 ? "passed" : "FAILED");
    return failures == 0 ? 0 : 1;
}

int main(int argc, char **argv)
{
    int r = command_begin(&c, &argc, argv);
    if (r != COMMAND_RUN)
        return r;
    if (c.selftest)
        return selftest();
    if (argc > 1)
        return command_usage(&c, "status takes no arguments");
    memory_part();
    processor_part();
    storage_part();
    uptime_part();
    programs_part();
    return command_end(&c);
}

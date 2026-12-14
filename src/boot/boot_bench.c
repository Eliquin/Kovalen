/*
 * boot_bench.c - benchmarks of the boot folder (src/test/kbench.h).
 * `make bench KBENCH=boot` runs them; they are the "before" and "after"
 * of every change to src/boot (PLAN.md, the gardening pass G3).
 *
 *   boot.stages   how long each boot stage took on THIS boot (boot_stage.h:
 *                 the stage's own counter readings), in microseconds, and
 *                 the kernel's whole part in ms. Values, not judged: one
 *                 boot of QEMU without KVM varies a lot, but a stage that
 *                 grows by a large factor shows here first.
 *   boot.hash     BLAKE2B over 1 MiB and over 4 KiB: the real cost of the
 *                 verified boot (every boot file is hashed once).
 *   boot.verify   the whole check of the loaded files, run again
 *                 (verified_boot_recheck: every module hashed and looked up
 *                 in the list, as at boot); and the list alone - read,
 *                 sorted and bound (boot_list_read, boot_list_bind) into a
 *                 table of its own - and one lookup in it.
 *   boot.modules  boot_module_add: one bootloader path split into folder
 *                 and name (its checks included), as done for every file
 *                 at boot.
 *
 * Every suite leaves the kernel as it found it: the recheck takes the
 * same lock as the rescue console's `bootcheck`, and the list is read into
 * a table of the benchmark's own, never the boot's.
 */
#include <stdint.h>
#include "test/kbench.h"
#include "boot/boot_info.h"
#include "boot/boot_policy.h"
#include "boot/boot_stage.h"
#include "boot/verified_boot.h"
#include "drivers/timer.h"
#include "lib/blake2b.h"
#include "lib/format.h"
#include "lib/string.h"
#include "mm/kheap.h"
#include "mm/memory.h"

/* ------------------------------------------------------------ stages -- */

/* Counter ticks to microseconds at `hz`, without overflowing. */
static uint64_t ticks_to_us(uint64_t ticks, uint64_t hz)
{
    return ticks / hz * 1000000 + ticks % hz * 1000000 / hz;
}

KBENCH(boot_stages)
{
    uint64_t hz = timer_tsc_hz();
    if (hz == 0) {
        kbench_fail(kb, "the counter's rate is not known: the stages were not timed");
        return;
    }
    char label[48];
    for (unsigned s = 0; s < BOOT_STAGES; s++) {
        struct boot_stage_record r;
        boot_stage_record_get((enum boot_stage)s, &r);
        const struct boot_stage_info *i = boot_stage_info((enum boot_stage)s);
        if (r.start_tsc == 0 || r.end_tsc == 0) {
            kbench_fail(kb, "stage %s has no start or end", i->name);
            return;
        }
        /* The boot thread may end a stage on another CPU than it began it
         * on (boot_stage.c, log_ended): a very short stage can seem to end
         * before it began. */
        uint64_t ticks = r.end_tsc > r.start_tsc ? r.end_tsc - r.start_tsc : 0;
        ksnprintf(label, sizeof label, "stage_%s", i->option);
        kbench_value(kb, label, "us", ticks_to_us(ticks, hz));
    }
    kbench_value(kb, "kernel_total", "ms", boot_stage_total_ms());
}

/* -------------------------------------------------------------- hash -- */

struct hash_job {
    const uint8_t *data;
    size_t size;
    uint8_t out[BLAKE2B_SIZE];
};

static void hash_buffer(void *arg, uint64_t n)
{
    struct hash_job *job = arg;
    for (uint64_t i = 0; i < n; i++)
        blake2b(job->data, job->size, job->out);
}

KBENCH(boot_hash)
{
    const size_t size = 1024 * 1024;
    uint8_t *buffer = kmalloc(size);
    if (buffer == NULL) {
        kbench_fail(kb, "no memory for a 1 MiB buffer");
        return;
    }
    /* Not zeros: the hash's cost doesn't depend on the bytes, but a
     * pattern keeps the pages really touched. */
    for (size_t i = 0; i < size; i++)
        buffer[i] = (uint8_t)(i * 131u + (i >> 9));
    struct hash_job job = { .data = buffer, .size = size };
    kbench_time(kb, "blake2b_1MiB", hash_buffer, &job);
    job.size = 4096;
    kbench_time(kb, "blake2b_4KiB", hash_buffer, &job);
    kfree(buffer);
}

/* ------------------------------------------------------------ verify -- */

/* The boot's list of hashes, as the bootloader loaded it; NULL if none. */
static const char *loaded_list(size_t *size)
{
    const struct boot_info *boot = boot_info();
    for (size_t i = 0; i < boot->module_count; i++) {
        const struct boot_module *m = &boot->modules[i];
        if (strcmp(m->folder, VERIFIED_BOOT_LIST_FOLDER) == 0 &&
            strcmp(m->name, VERIFIED_BOOT_LIST_NAME) == 0) {
            *size = m->size;
            return phys_to_virt(m->physical);
        }
    }
    return NULL;
}

#define LIST_TABLE 1024         /* as verified_boot.c's LIST_CAPACITY */

struct list_job {
    const char *text;
    size_t size;
    struct boot_list_entry *table;
    struct boot_list list;
};

static void parse_list(void *arg, uint64_t n)
{
    struct list_job *job = arg;
    for (uint64_t i = 0; i < n; i++) {
        boot_list_read(&job->list, job->text, job->size, job->table, LIST_TABLE);
        boot_list_bind(&job->list, boot_policy_built_list());
    }
}

static void look_up(void *arg, uint64_t n)
{
    struct list_job *job = arg;
    static const char path[] = "/boot/bin/initk";
    uint8_t hash[BLAKE2B_SIZE] = { 0 };
    for (uint64_t i = 0; i < n; i++)
        (void)boot_list_check(&job->list, path, sizeof path - 1, hash);
}

KBENCH(boot_verify)
{
    /* The whole check, again: a few runs only (it hashes every file the
     * bootloader loaded, tens of MB on the test ISO). */
    kbench_latency_begin(kb);
    for (int run = 0; run < 5; run++) {
        struct verified_boot_recheck r;
        uint64_t start = kbench_now_ns();
        verified_boot_recheck(&r, NULL, NULL);
        kbench_record(kb, kbench_now_ns() - start);
        if (r.list != BOOT_LIST_VALID || r.changed != 0 || r.checked == 0) {
            kbench_fail(kb, "the recheck did not pass (list %d, %u checked, %u changed)",
                        (int)r.list, r.checked, r.changed);
            return;
        }
    }
    kbench_latency_end(kb, "recheck_all_files");

    struct list_job *job = kzalloc(sizeof *job);
    if (job != NULL)
        job->table = kmalloc(LIST_TABLE * sizeof *job->table);
    if (job == NULL || job->table == NULL) {
        if (job != NULL)
            kfree(job);
        kbench_fail(kb, "no memory for the list's table");
        return;
    }
    job->text = loaded_list(&job->size);
    parse_list(job, 1);
    if (job->list.state != BOOT_LIST_VALID) {
        kbench_fail(kb, "the boot's list of hashes is not valid (state %d)",
                    (int)job->list.state);
    } else {
        kbench_value(kb, "list_entries", "lines", job->list.count);
        kbench_time(kb, "list_read_sort_bind", parse_list, job);
        kbench_time(kb, "list_lookup", look_up, job);
    }
    kfree(job->table);
    kfree(job);
}

/* ----------------------------------------------------------- modules -- */

struct module_job {
    struct boot_module *list;
    const char *path;
    bool failed;
};

static void add_module(void *arg, uint64_t n)
{
    struct module_job *job = arg;
    for (uint64_t i = 0; i < n; i++) {
        size_t count = 0;
        uint64_t dropped = 0;
        if (!boot_module_add(job->list, &count, &dropped, job->path, 0x100000, 4096,
                             NULL))
            job->failed = true;
    }
}

KBENCH(boot_modules)
{
    struct boot_module *list = kmalloc(sizeof *list);
    if (list == NULL) {
        kbench_fail(kb, "no memory for a module entry");
        return;
    }
    static const char *const paths[] = { "/boot/bin/initk", "/boot/res/defaults/desktop.conf" };
    static const char *const labels[] = { "add_bin_path", "add_deep_path" };
    for (int k = 0; k < 2; k++) {
        struct module_job job = { .list = list, .path = paths[k] };
        kbench_time(kb, labels[k], add_module, &job);
        if (job.failed) {
            kbench_fail(kb, "boot_module_add refused %s", paths[k]);
            break;
        }
    }
    kfree(list);
}

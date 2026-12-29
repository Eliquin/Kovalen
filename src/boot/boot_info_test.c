/*
 * boot_info_test.c - tests for reading the kernel command line.
 *
 * Words on the command line switch protections off ("nvme=rw" lets the
 * kernel write to the SSD; "usbdisk=rw" to USB disks), so they must match
 * whole words only, and a line too long for the kernel's copy must never
 * turn into a different word by being cut short.
 */
#include "test/ktest.h"
#include "boot/boot_info.h"
#include "arch/x86_64/cpu_info.h"
#include "boot/boot_policy.h"
#include "lib/string.h"
#include "lib/format.h"
#include "mm/kheap.h"
#include "boot/build_info.h"
#include "boot/boot_screen.h"
#include "boot/boot_timing.h"
#include "drivers/timer.h"
#include "sched/thread.h"

KTEST(cmdline_matches_whole_words_only)
{
    const char *line = "selftest  nvme=rwx usbdisk=rw quiet";
    KCHECK(boot_cmdline_contains(line, "selftest"));
    KCHECK(boot_cmdline_contains(line, "usbdisk=rw"));
    KCHECK(boot_cmdline_contains(line, "quiet"));
    KCHECK(!boot_cmdline_contains(line, "nvme=rw"));       /* nvme=rwx is another word */
    KCHECK(!boot_cmdline_contains(line, "usbdisk"));
    KCHECK(!boot_cmdline_contains(line, ""));
    KCHECK(!boot_cmdline_contains("", "selftest"));
}

KTEST(cmdline_copy_never_cuts_a_word_in_half)
{
    char out[16];
    /* Fits: copied as it is. */
    KCHECK_EQ(boot_cmdline_copy(out, sizeof out, "a nvme=rw"), 9);
    KCHECK(strcmp(out, "a nvme=rw") == 0);

    /* Room for 13 characters: a plain cut would turn "quiet nvme=rwx"
     * into "quiet nvme=rw". The cut word goes completely instead. */
    KCHECK_EQ(boot_cmdline_copy(out, 14, "quiet nvme=rwx"), 6);
    KCHECK(strcmp(out, "quiet ") == 0);
    KCHECK(!boot_cmdline_contains(out, "nvme=rw"));

    /* Cut exactly at a space: every word before it stays. */
    KCHECK_EQ(boot_cmdline_copy(out, 9, "selftest nvme=rw"), 8);
    KCHECK(strcmp(out, "selftest") == 0);

    /* One word longer than the buffer: nothing is left of it. */
    KCHECK_EQ(boot_cmdline_copy(out, sizeof out, "averyveryverylongword"), 0);
    KCHECK(strcmp(out, "") == 0);

    /* A zero-sized buffer is left alone. */
    KCHECK_EQ(boot_cmdline_copy(out, 0, "x"), 0);

    /* The outside audit of src/boot: control characters become spaces,
     * so a tab splits words for the kernel as it does for initk (and the
     * release filter sees the option), and none reaches the console. */
    char line[64];
    boot_cmdline_copy(line, sizeof line, "quiet\tservice.securityk=off\x1b[2J");
    KCHECK(boot_cmdline_contains(line, "service.securityk=off"));
    KCHECK(strchr(line, '\t') == NULL && strchr(line, 0x1b) == NULL);
    char filtered[64];
    boot_policy_options_in_effect(BOOT_POLICY_RELEASE, line, filtered, sizeof filtered);
    KCHECK(!boot_cmdline_contains(filtered, "service.securityk=off"));
    /* A tab just past the cut ends the word before it: kept whole. */
    KCHECK_EQ(boot_cmdline_copy(out, 9, "selftest\tx"), 8);
    KCHECK(strcmp(out, "selftest") == 0);
}

/* The kernel's name (PLAN.md, "Versioning"): an element of the periodic
 * table, capitalized and spelled out, a dash, then the number of commits. */
KTEST(the_kernel_name_is_an_element_and_a_commit_count)
{
    static const char *const elements[] = {
        "Hydrogen", "Helium", "Lithium", "Beryllium", "Boron", "Carbon", "Nitrogen",
        "Oxygen", "Fluorine", "Neon",
    };
    const char *name = kovalen_kernel_name;
    const char *dash = strchr(name, '-');
    KCHECK(dash != NULL);
    bool known = false;
    for (size_t i = 0; i < sizeof elements / sizeof elements[0]; i++)
        if ((size_t)(dash - name) == strlen(elements[i]) &&
            memcmp(name, elements[i], strlen(elements[i])) == 0)
            known = true;
    KCHECK(known);
    KCHECK(dash[1] >= '0' && dash[1] <= '9');
    for (const char *p = dash + 1; *p; p++)
        KCHECK(*p >= '0' && *p <= '9');
}

KTEST(boot_pause_setting_is_read_from_its_section)
{
    static const char good[] = "# boot\n[other]\nwhen = \"never\"\n\n[pause]\n  when  =  \"failures\"  \n";
    KCHECK_EQ(boot_pause_parse(good, sizeof good - 1, BOOT_PAUSE_PROBLEMS), BOOT_PAUSE_FAILURES);
    static const char bare[] = "[pause]\nwhen=always";
    KCHECK_EQ(boot_pause_parse(bare, sizeof bare - 1, BOOT_PAUSE_PROBLEMS), BOOT_PAUSE_ALWAYS);
    static const char crlf[] = "[pause]\r\nwhen = never\r\n";
    KCHECK_EQ(boot_pause_parse(crlf, sizeof crlf - 1, BOOT_PAUSE_PROBLEMS), BOOT_PAUSE_NEVER);
    /* Not ours, wrong words, other keys: the fallback. */
    static const char other[] = "[other]\nwhen = never\n";
    KCHECK_EQ(boot_pause_parse(other, sizeof other - 1, BOOT_PAUSE_PROBLEMS), BOOT_PAUSE_PROBLEMS);
    static const char junk[] = "[pause]\nwhen = sometimes\nwhenever = never\nwhen never\n";
    KCHECK_EQ(boot_pause_parse(junk, sizeof junk - 1, BOOT_PAUSE_ALWAYS), BOOT_PAUSE_ALWAYS);
    KCHECK_EQ(boot_pause_parse("", 0, BOOT_PAUSE_NEVER), BOOT_PAUSE_NEVER);
    /* Cut short: only the given bytes count. */
    KCHECK_EQ(boot_pause_parse(bare, 12, BOOT_PAUSE_PROBLEMS), BOOT_PAUSE_PROBLEMS);
}

KTEST(boot_steps_keep_the_first_time_only)
{
    uint64_t saved[HWINFO_BOOT_STEPS], now[HWINFO_BOOT_STEPS];
    boot_steps_get(saved);
    KCHECK(saved[BOOT_STEP_KERNEL_READY] > 0);      /* the tests run after it */
    uint64_t zero[HWINFO_BOOT_STEPS] = { 0 };
    boot_steps_set(zero);

    uint64_t before = timer_uptime_ms();
    boot_step_reached(BOOT_STEP_LOGIN_SHOWN);
    boot_steps_get(now);
    KCHECK(now[BOOT_STEP_LOGIN_SHOWN] >= before && now[BOOT_STEP_LOGIN_SHOWN] > 0);
    KCHECK_EQ(now[BOOT_STEP_DESKTOP_FRAME], 0u);
    uint64_t first = now[BOOT_STEP_LOGIN_SHOWN];
    thread_sleep_ms(5);
    boot_step_reached(BOOT_STEP_LOGIN_SHOWN);           /* a later frame */
    boot_step_reached((enum boot_step)HWINFO_BOOT_STEPS);   /* out of range */
    boot_steps_get(now);
    KCHECK_EQ(now[BOOT_STEP_LOGIN_SHOWN], first);

    boot_steps_set(saved);
}

/*
 * The boot module limit (BOOT_MAX_MODULES, raised to 256 for the musl
 * programs): the test ISO's own files all arrived, BOOT_MAX_MODULES files
 * fit, and one more is dropped and counted - not written past the list -
 * as is a name too long to keep whole.
 */
KTEST(boot_modules_fit_up_to_the_limit_and_more_are_dropped_and_counted)
{
    KCHECK(BOOT_MAX_MODULES >= 512);
    KCHECK(BOOT_MAX_MEMORY_REGIONS >= 2 * BOOT_MAX_MODULES);
    KCHECK_EQ(boot_info()->modules_dropped, 0);
    KCHECK(boot_info()->module_count > 0 && boot_info()->module_count <= BOOT_MAX_MODULES);

    /* One more entry than the limit, as a guard: it must stay untouched. */
    struct boot_module *list = kzalloc((BOOT_MAX_MODULES + 1) * sizeof *list);
    KCHECK(list != NULL);
    if (list == NULL)
        return;
    memset(&list[BOOT_MAX_MODULES], 0x5a, sizeof list[0]);
    size_t count = 0;
    uint64_t dropped = 0;
    char path[64];
    for (size_t i = 0; i < BOOT_MAX_MODULES; i++) {
        ksnprintf(path, sizeof path, "/boot/bin/p%lu", (uint64_t)i);
        KCHECK(boot_module_add(list, &count, &dropped, path, 0x1000 * i, i + 1, NULL));
    }
    KCHECK_EQ(count, BOOT_MAX_MODULES);
    KCHECK_EQ(dropped, 0);
    KCHECK_STR_EQ(list[BOOT_MAX_MODULES - 1].folder, "bin");
    KCHECK_EQ(list[BOOT_MAX_MODULES - 1].size, BOOT_MAX_MODULES);
    /* Past the limit: refused and counted, twice. */
    KCHECK(!boot_module_add(list, &count, &dropped, "/boot/bin/onemore", 0, 1, NULL));
    KCHECK(!boot_module_add(list, &count, &dropped, "/boot/res/another.bmp", 0, 1, NULL));
    KCHECK_EQ(count, BOOT_MAX_MODULES);
    KCHECK_EQ(dropped, 2);
    const uint8_t *guard = (const uint8_t *)&list[BOOT_MAX_MODULES];
    bool untouched = true;
    for (size_t i = 0; i < sizeof list[0]; i++)
        untouched &= guard[i] == 0x5a;
    KCHECK(untouched);

    /* A name too long is dropped, not cut short; a NULL path too. */
    count = 0;
    dropped = 0;
    char longname[BOOT_MODULE_NAME_MAX + 16];
    memset(longname, 'a', sizeof longname - 1);
    longname[sizeof longname - 1] = '\0';
    KCHECK(!boot_module_add(list, &count, &dropped, longname, 0, 1, NULL));
    KCHECK(!boot_module_add(list, &count, &dropped, NULL, 0, 1, NULL));
    KCHECK_EQ(count, 0);
    KCHECK_EQ(dropped, 2);
    kfree(list);
}

/* ------------------------------------------ the bootloader's answers -- */

/* boot_module_add keeps only canonical paths: each other form is refused,
 * counted, and said why - never stored under a folder bootfs would show
 * as "..", "." or a nameless directory. */
KTEST(boot_module_paths_must_be_canonical)
{
    static const char *const refused[] = {
        "", "/", "//", "/boot//bin/x", "//boot/bin/x", "/boot/bin//x",
        "/boot/./bin/x", "/boot/bin/.", "/boot/../x", "/boot/bin/..", "../x", "./x",
        "/boot/bin/x/", "/boot/res/defaults/",
        "/boot/bin/a\x01" "b", "/boot/bin/\x1b[2Jx", "/boot/bin/x\n", "/boot/bin/\tx",
        "/boot/bin/a\x7f",
    };
    static const char *const accepted[][3] = {     /* path, folder, name */
        { "/boot/bin/initk", "bin", "initk" },
        { "/boot/res/defaults/desktop.conf", "res/defaults", "desktop.conf" },
        { "/boot/kernel.elf", "", "kernel.elf" },
        { "/boot/bin/.hidden", "bin", ".hidden" },
        { "/boot/bin/a..b", "bin", "a..b" },
        { "/boot/bin/...", "bin", "..." },
        { "/boot/bin/..x", "bin", "..x" },
        { "/other/x", "other", "x" },
        { "bin/relative", "bin", "relative" },
        { "/boot/res/caf\xc3\xa9.png", "res", "caf\xc3\xa9.png" },   /* UTF-8 */
    };
    struct boot_module m[2];
    for (size_t i = 0; i < sizeof refused / sizeof refused[0]; i++) {
        size_t count = 0;
        uint64_t dropped = 0;
        const char *why = NULL;
        KCHECK(boot_module_path_problem(refused[i]) != NULL);
        KCHECK(!boot_module_add(m, &count, &dropped, refused[i], 0x1000, 1, &why));
        KCHECK_EQ(count, 0u);
        KCHECK_EQ(dropped, 1u);
        KCHECK(why != NULL && why[0] != '\0');
    }
    for (size_t i = 0; i < sizeof accepted / sizeof accepted[0]; i++) {
        size_t count = 0;
        uint64_t dropped = 0;
        const char *why = NULL;
        KCHECK(boot_module_path_problem(accepted[i][0]) == NULL);
        KCHECK(boot_module_add(m, &count, &dropped, accepted[i][0], 0x1000, 1, &why));
        KCHECK_EQ(count, 1u);
        KCHECK_EQ(dropped, 0u);
        KCHECK(why == NULL);
        KCHECK_STR_EQ(m[0].folder, accepted[i][1]);
        KCHECK_STR_EQ(m[0].name, accepted[i][2]);
    }
    KCHECK(boot_module_path_problem(NULL) != NULL);
    /* The reasons tell the kinds apart (the boot log shows the first). */
    KCHECK(strstr(boot_module_path_problem("/boot//x"), "empty") != NULL);
    KCHECK(strstr(boot_module_path_problem("/boot/../x"), "..") != NULL);
    KCHECK(strstr(boot_module_path_problem("/boot/x/"), "folder") != NULL);
    KCHECK(strstr(boot_module_path_problem("/boot/\x01"), "control") != NULL);
}

/* The longest folder and name boot_info keeps make a path that fits
 * verified_boot.c's BOOT_PATH_MAX buffers whole (also a _Static_assert). */
KTEST(the_longest_module_path_fits_the_hash_check)
{
    char path[6 + BOOT_MODULE_FOLDER_MAX + BOOT_MODULE_NAME_MAX + 1];
    char folder[BOOT_MODULE_FOLDER_MAX], name[BOOT_MODULE_NAME_MAX];
    memset(folder, 'f', sizeof folder - 1);
    folder[sizeof folder - 1] = '\0';
    memset(name, 'n', sizeof name - 1);
    name[sizeof name - 1] = '\0';
    ksnprintf(path, sizeof path, "/boot/%s/%s", folder, name);
    struct boot_module m;
    size_t count = 0;
    uint64_t dropped = 0;
    KCHECK(boot_module_add(&m, &count, &dropped, path, 0, 1, NULL));
    KCHECK(strlen(path) <= BOOT_PATH_MAX);
    /* One character more in either: refused, never cut. */
    char longer[sizeof path + 1];
    ksnprintf(longer, sizeof longer, "/boot/%sx/%s", folder, name);
    KCHECK(!boot_module_add(&m, &count, &dropped, longer, 0, 1, NULL));
    ksnprintf(longer, sizeof longer, "/boot/%s/%sx", folder, name);
    KCHECK(!boot_module_add(&m, &count, &dropped, longer, 0, 1, NULL));
    KCHECK_EQ(count, 1u);
    KCHECK_EQ(dropped, 2u);
}

/* Where a loaded file is: below the direct map, or reaching past the
 * physical address space (by size or by wrapping), it is refused. */
KTEST(boot_module_addresses_are_checked)
{
    const uint64_t hhdm = 0xffff800000000000ull;
    uint64_t physical = 1;
    KCHECK(boot_module_location(hhdm + 0x100000, 4096, hhdm, 0, &physical) == NULL);
    KCHECK_EQ(physical, 0x100000u);
    KCHECK(boot_module_location(hhdm, 0, hhdm, 0, &physical) == NULL);   /* empty file at 0 */
    KCHECK_EQ(physical, 0u);
    /* Below the direct map: the old subtraction wrapped. */
    KCHECK(boot_module_location(0x100000, 4096, hhdm, 0, &physical) != NULL);
    KCHECK_EQ(physical, 0u);
    /* Past 2^52, by start or by size; sizes that would wrap. (A direct
     * map at 0 here: with the real offset the high addresses would wrap
     * first, and be refused for that instead.) */
    KCHECK(boot_module_location(BOOT_PHYSICAL_LIMIT, 1, 0, 0, &physical) != NULL);
    KCHECK(boot_module_location(BOOT_PHYSICAL_LIMIT - 4096, 4097, 0, 0, &physical) != NULL);
    KCHECK(boot_module_location(hhdm + 0x1000, UINT64_MAX, hhdm, 0, &physical) != NULL);
    KCHECK(boot_module_location(UINT64_MAX, 2, 0, 0, &physical) != NULL);
    /* Up to the limit exactly: fine. */
    KCHECK(boot_module_location(BOOT_PHYSICAL_LIMIT - 4096, 4096, 0, 0, &physical) == NULL);
    KCHECK_EQ(physical, BOOT_PHYSICAL_LIMIT - 4096);
    /* This boot's files all passed, against this processor's limit. */
    const uint64_t limit = boot_info()->physical_limit;
    for (size_t i = 0; i < boot_info()->module_count; i++) {
        const struct boot_module *mod = &boot_info()->modules[i];
        KCHECK(mod->physical < limit && mod->size <= limit - mod->physical);
    }
}

/* Memory map entries: kept, cut to end at the physical limit, or dropped -
 * so every kept base + length is a real address. */
KTEST(boot_memory_map_entries_never_overflow)
{
    uint64_t length = 0x1000;
    KCHECK_EQ(boot_memory_region_fix(0x100000, &length, 0), BOOT_REGION_KEPT);
    KCHECK_EQ(length, 0x1000u);
    length = 0;
    KCHECK_EQ(boot_memory_region_fix(0x100000, &length, 0), BOOT_REGION_DROPPED);
    length = 0x1000;
    KCHECK_EQ(boot_memory_region_fix(BOOT_PHYSICAL_LIMIT, &length, 0), BOOT_REGION_DROPPED);
    length = 0x1000;
    KCHECK_EQ(boot_memory_region_fix(UINT64_MAX - 0xfff, &length, 0), BOOT_REGION_DROPPED);
    /* Wraps past 2^64: cut at the limit. */
    length = UINT64_MAX;
    KCHECK_EQ(boot_memory_region_fix(0x100000, &length, 0), BOOT_REGION_CLAMPED);
    KCHECK_EQ(0x100000 + length, BOOT_PHYSICAL_LIMIT);
    /* Runs past the limit: cut; ends at it exactly: kept. */
    length = 0x3000;
    KCHECK_EQ(boot_memory_region_fix(BOOT_PHYSICAL_LIMIT - 0x1000, &length, 0),
              BOOT_REGION_CLAMPED);
    KCHECK_EQ(length, 0x1000u);
    length = 0x1000;
    KCHECK_EQ(boot_memory_region_fix(BOOT_PHYSICAL_LIMIT - 0x1000, &length, 0), BOOT_REGION_KEPT);
    /* This boot's map: every entry kept ends inside this processor's
     * limit (K467). */
    const struct boot_info *b = boot_info();
    for (size_t i = 0; i < b->memory_count; i++)
        KCHECK(b->memory[i].length > 0 && b->memory[i].base < b->physical_limit &&
               b->memory[i].length <= b->physical_limit - b->memory[i].base);
    KCHECK_EQ(b->memory_invalid, 0u);
}

/*
 * K467: one limit, the processor's own, for every check. The widths: 0
 * (no CPUID leaf) and the impossible ones give the architecture's 52 bits;
 * the Legion's Comet Lake H reports 39 bits (512 GiB), QEMU 40 or more.
 */
KTEST(boot_physical_limit_is_the_processors_own)
{
    KCHECK_EQ(boot_physical_limit_of(39), 1ull << 39);
    KCHECK_EQ(boot_physical_limit_of(46), 1ull << 46);
    KCHECK_EQ(boot_physical_limit_of(32), 1ull << 32);
    KCHECK_EQ(boot_physical_limit_of(52), BOOT_PHYSICAL_LIMIT);
    KCHECK_EQ(boot_physical_limit_of(0), BOOT_PHYSICAL_LIMIT);
    KCHECK_EQ(boot_physical_limit_of(31), BOOT_PHYSICAL_LIMIT);
    KCHECK_EQ(boot_physical_limit_of(53), BOOT_PHYSICAL_LIMIT);
    KCHECK_EQ(boot_physical_limit_of(255), BOOT_PHYSICAL_LIMIT);
    /* This boot worked it out from this processor (QEMU reports the leaf),
     * before the memory map was copied. */
    KCHECK(cpu_info()->physical_address_bits >= 32);
    KCHECK_EQ(boot_info()->physical_limit,
              boot_physical_limit_of(cpu_info()->physical_address_bits));
}

/* For a 39-bit and a 46-bit processor: an entry, a module and a runtime
 * region past it are cut or refused; up to it exactly, they are kept. */
KTEST(boot_inputs_are_checked_against_a_39_and_a_46_bit_limit)
{
    const uint32_t widths[] = { 39, 46 };
    for (size_t w = 0; w < sizeof widths / sizeof widths[0]; w++) {
        const uint64_t limit = boot_physical_limit_of(widths[w]);
        uint64_t length, physical;
        /* Memory map entries. */
        length = 0x2000;
        KCHECK_EQ(boot_memory_region_fix(limit - 0x2000, &length, limit), BOOT_REGION_KEPT);
        length = 0x3000;
        KCHECK_EQ(boot_memory_region_fix(limit - 0x1000, &length, limit), BOOT_REGION_CLAMPED);
        KCHECK_EQ(length, 0x1000u);
        length = 0x1000;
        KCHECK_EQ(boot_memory_region_fix(limit, &length, limit), BOOT_REGION_DROPPED);
        length = 0x1000;
        KCHECK_EQ(boot_memory_region_fix(limit + 0x100000, &length, limit),
                  BOOT_REGION_DROPPED);
        length = UINT64_MAX;                        /* wraps: cut at the limit */
        KCHECK_EQ(boot_memory_region_fix(0x100000, &length, limit), BOOT_REGION_CLAMPED);
        KCHECK_EQ(0x100000 + length, limit);
        /* Below 52 bits but past this processor: what was kept before. */
        length = 0x1000;
        KCHECK_EQ(boot_memory_region_fix(limit, &length, 0), BOOT_REGION_KEPT);
        /* Modules (a direct map at 0, as above). */
        KCHECK(boot_module_location(limit - 4096, 4096, 0, limit, &physical) == NULL);
        KCHECK_EQ(physical, limit - 4096);
        KCHECK(boot_module_location(limit - 4096, 4097, 0, limit, &physical) != NULL);
        KCHECK_EQ(physical, 0u);
        KCHECK(boot_module_location(limit, 1, 0, limit, &physical) != NULL);
        KCHECK(boot_module_location(limit, 1, 0, 0, &physical) == NULL);
        /* Runtime regions. */
        KCHECK(boot_efi_region_problem(limit - 0x1000, 1, limit) == NULL);
        KCHECK(boot_efi_region_problem(limit - 0x1000, 2, limit) != NULL);
        KCHECK(boot_efi_region_problem(limit, 1, limit) != NULL);
        KCHECK(boot_efi_region_problem(0, limit / 4096, limit) == NULL);
        KCHECK(boot_efi_region_problem(0, limit / 4096 + 1, limit) != NULL);
        KCHECK(boot_efi_region_problem(limit, 1, 0) == NULL);
    }
    /* A limit above 52 bits never widens a check past the architecture. */
    uint64_t length = 0x1000;
    KCHECK_EQ(boot_memory_region_fix(BOOT_PHYSICAL_LIMIT, &length, UINT64_MAX),
              BOOT_REGION_DROPPED);
}

/* --- made-up UEFI memory maps (boot_efi_map_read) --- */

#define DESC 48                         /* OVMF's and most firmware's size */

static void put_desc(uint8_t *map, size_t index, uint32_t type, uint64_t physical,
                     uint64_t pages, uint64_t attribute)
{
    uint8_t *d = map + index * DESC;
    memset(d, 0, DESC);
    memcpy(d, &type, 4);
    memcpy(d + 8, &physical, 8);
    memcpy(d + 16, &physical, 8);       /* VirtualStart: not read */
    memcpy(d + 24, &pages, 8);
    memcpy(d + 32, &attribute, 8);
}

KTEST(efi_map_descriptors_are_checked_when_read)
{
    const uint64_t rt = 1ull << 63;
    uint8_t *map = kzalloc(80 * DESC);
    struct boot_info *b = kzalloc(sizeof *b);
    KCHECK(map != NULL && b != NULL);
    if (map == NULL || b == NULL) {
        kfree(map);
        kfree(b);
        return;
    }
    put_desc(map, 0, 5, 0x80000000, 16, rt);                 /* code: kept */
    put_desc(map, 1, 7, 0x100000, 1ull << 62, 0);           /* not runtime: ignored */
    put_desc(map, 2, 6, 0x80010000, 0, rt);                  /* zero pages */
    put_desc(map, 3, 6, 0x80020800, 4, rt);                  /* not page aligned */
    put_desc(map, 4, 6, 0x80030000, 1ull << 52, rt);         /* pages * 4096 overflows */
    put_desc(map, 5, 11, UINT64_MAX & ~0xfffull, 1, rt);     /* physical + length wraps */
    put_desc(map, 6, 11, BOOT_PHYSICAL_LIMIT - 0x1000, 2, rt);   /* past 52 bits */
    put_desc(map, 7, 6, 0x80040000, 8, rt);                  /* data: kept */
    KCHECK(boot_efi_map_read(b, map, 8 * DESC, DESC));     /* physical_limit 0: 52 bits */
    KCHECK_EQ(b->efi_runtime_count, 2u);
    KCHECK_EQ(b->efi_runtime_invalid, 5u);
    KCHECK_EQ(b->efi_runtime_dropped, 0u);
    KCHECK_EQ(b->efi_runtime[0].physical, 0x80000000u);
    KCHECK_EQ(b->efi_runtime[1].type, 6u);
    KCHECK(strstr(b->efi_runtime_invalid_first, "no pages") != NULL);
    for (size_t i = 0; i < b->efi_runtime_count; i++)
        KCHECK(boot_efi_region_problem(b->efi_runtime[i].physical, b->efi_runtime[i].pages, 0)
               == NULL);

    /* On a 39-bit processor (K467): a region past 2^39 is refused, one
     * ending at it kept. */
    b->physical_limit = 1ull << 39;
    put_desc(map, 0, 5, (1ull << 39) - 0x2000, 2, rt);       /* ends at it: kept */
    put_desc(map, 1, 6, (1ull << 39) - 0x1000, 2, rt);       /* across it */
    put_desc(map, 2, 11, 1ull << 40, 1, rt);                 /* past it */
    KCHECK(boot_efi_map_read(b, map, 3 * DESC, DESC));
    KCHECK_EQ(b->efi_runtime_count, 1u);
    KCHECK_EQ(b->efi_runtime_invalid, 2u);
    KCHECK(strstr(b->efi_runtime_invalid_first, "beyond") != NULL);
    b->physical_limit = 0;

    /* Too many: the first BOOT_MAX_EFI_RUNTIME kept, the rest counted. */
    for (size_t i = 0; i < 80; i++)
        put_desc(map, i, 6, 0x90000000ull + i * 0x10000, 1, rt);
    KCHECK(boot_efi_map_read(b, map, 80 * DESC, DESC));
    KCHECK_EQ(b->efi_runtime_count, (size_t)BOOT_MAX_EFI_RUNTIME);
    KCHECK_EQ(b->efi_runtime_dropped, 80u - BOOT_MAX_EFI_RUNTIME);
    KCHECK_EQ(b->efi_runtime_invalid, 0u);

    /* A partial last descriptor is not read; a descriptor size too small
     * for the fields is refused, and nothing is kept from before. */
    KCHECK(boot_efi_map_read(b, map, 2 * DESC + DESC / 2, DESC));
    KCHECK_EQ(b->efi_runtime_count, 2u);
    KCHECK_EQ(b->efi_map_leftover, (uint64_t)DESC / 2);     /* counted (G3c) */
    KCHECK(boot_efi_map_read(b, map, 2 * DESC, DESC));
    KCHECK_EQ(b->efi_map_leftover, 0u);
    KCHECK(!boot_efi_map_read(b, map, 80 * DESC, 32));
    KCHECK_EQ(b->efi_runtime_count, 0u);
    /* An empty map; one a single descriptor long. */
    KCHECK(boot_efi_map_read(b, map, 0, DESC));
    KCHECK_EQ(b->efi_runtime_count, 0u);
    KCHECK(boot_efi_map_read(b, map, DESC, DESC));
    KCHECK_EQ(b->efi_runtime_count, 1u);
    /* A map that can't be read (an address nothing maps): false, nothing
     * kept, no crash. */
    KCHECK(!boot_efi_map_read(b, (const uint8_t *)0x10, 4 * DESC, DESC));
    KCHECK_EQ(b->efi_runtime_count, 0u);
    kfree(map);
    kfree(b);
}

/*
 * G3c: where the map itself lies is checked before the direct map is read
 * there or a mapping is made: wholly below the processor's physical
 * address limit, its end found by subtraction so nothing wraps.
 */
KTEST(efi_map_address_and_length_are_checked_against_the_physical_limit)
{
    const uint64_t limit = 1ull << 39;          /* the Legion's Comet Lake H: 39 bits */
    KCHECK(boot_efi_map_problem(0x7f000000, 0x3000, limit) == NULL);
    KCHECK(boot_efi_map_problem(limit - 0x1000, 0x1000, limit) == NULL);  /* ends at it */
    KCHECK(boot_efi_map_problem(0x1000, 0, limit) != NULL);                /* empty */
    /* Above the limit, at it, and across it. */
    KCHECK(boot_efi_map_problem(limit, 0x1000, limit) != NULL);
    KCHECK(boot_efi_map_problem(limit + 0x1000, 0x1000, limit) != NULL);
    KCHECK(boot_efi_map_problem(limit - 0x1000, 0x1001, limit) != NULL);
    KCHECK(boot_efi_map_problem(limit - 1, 2, limit) != NULL);
    /* Near UINT64_MAX: an address, a length, both - nothing wraps round to
     * look small. */
    KCHECK(boot_efi_map_problem(UINT64_MAX, 1, limit) != NULL);
    KCHECK(boot_efi_map_problem(UINT64_MAX - 0xfff, 0x1000, limit) != NULL);
    KCHECK(boot_efi_map_problem(0x1000, UINT64_MAX, limit) != NULL);
    KCHECK(boot_efi_map_problem(0x1000, UINT64_MAX - 0xfff, limit) != NULL);
    KCHECK(boot_efi_map_problem(UINT64_MAX, UINT64_MAX, limit) != NULL);
    /* No limit given, or one past 52 bits: 52 bits. */
    KCHECK(boot_efi_map_problem(limit, 0x1000, 0) == NULL);
    KCHECK(boot_efi_map_problem(BOOT_PHYSICAL_LIMIT - 0x1000, 0x1000, UINT64_MAX) == NULL);
    KCHECK(boot_efi_map_problem(BOOT_PHYSICAL_LIMIT, 0x1000, UINT64_MAX) != NULL);
    /* This boot's map (UEFI in QEMU) passed it: no problem recorded. */
    KCHECK(boot_info()->efi_map_problem[0] == '\0');
}

/* The descriptor check itself, at its edges. */
KTEST(efi_runtime_region_checks_at_the_edges)
{
    KCHECK(boot_efi_region_problem(0x1000, 1, 0) == NULL);
    KCHECK(boot_efi_region_problem(0, 1, 0) == NULL);
    KCHECK(boot_efi_region_problem(0x1000, 0, 0) != NULL);
    KCHECK(boot_efi_region_problem(0x1001, 1, 0) != NULL);
    KCHECK(boot_efi_region_problem(BOOT_PHYSICAL_LIMIT - 0x1000, 1, 0) == NULL);
    KCHECK(boot_efi_region_problem(BOOT_PHYSICAL_LIMIT - 0x1000, 2, 0) != NULL);
    KCHECK(boot_efi_region_problem(BOOT_PHYSICAL_LIMIT, 1, 0) != NULL);
    KCHECK(boot_efi_region_problem(0, BOOT_PHYSICAL_LIMIT / 4096, 0) == NULL);
    KCHECK(boot_efi_region_problem(0, BOOT_PHYSICAL_LIMIT / 4096 + 1, 0) != NULL);
    KCHECK(boot_efi_region_problem(0, UINT64_MAX, 0) != NULL);
    KCHECK(boot_efi_region_problem(UINT64_MAX & ~0xfffull, 1, 0) != NULL);
    /* This boot's regions (UEFI in QEMU): none was refused. */
    KCHECK_EQ(boot_info()->efi_runtime_invalid, 0u);
}

/* The outside audit of src/boot: one rule for a graphics mode, used by
 * the boot's screen and by the early-fault report (which once drew to a
 * mode the boot had refused, through the direct map over RAM). */
KTEST(a_graphics_mode_is_checked_without_overflow_by_one_rule)
{
    const uint64_t hhdm = 0xffff800000000000ull, limit = 1ull << 39;
    const uint64_t fb = hhdm + 0x80000000ull;
    /* A real mode: 1920x1080, 7680 bytes per row. */
    KCHECK(boot_framebuffer_problem(fb, 1920, 1080, 7680, hhdm, limit) == NULL);
    /* No size; a row shorter than its pixels; width*4 overflowing. */
    KCHECK(boot_framebuffer_problem(fb, 0, 1080, 7680, hhdm, limit) != NULL);
    KCHECK(boot_framebuffer_problem(fb, 1920, 0, 7680, hhdm, limit) != NULL);
    KCHECK(boot_framebuffer_problem(fb, 1920, 1080, 7676, hhdm, limit) != NULL);
    KCHECK(boot_framebuffer_problem(fb, 1ull << 62, 1, UINT64_MAX, hhdm, limit) != NULL);
    /* The review's case: a garbage height, pitch * height past memory
     * (and past 2^64). */
    KCHECK(boot_framebuffer_problem(fb, 1024, 1ull << 40, 4096, hhdm, limit) != NULL);
    KCHECK(boot_framebuffer_problem(fb, 1024, 1ull << 61, 4096, hhdm, limit) != NULL);
    /* Below the direct map; reaching past the limit by one row. */
    KCHECK(boot_framebuffer_problem(0x80000000ull, 1920, 1080, 7680, hhdm, limit) != NULL);
    KCHECK(boot_framebuffer_problem(hhdm + limit - 7680ull * 1080, 1920, 1080, 7680, hhdm,
                                    limit) == NULL);
    KCHECK(boot_framebuffer_problem(hhdm + limit - 7680ull * 1079, 1920, 1080, 7680, hhdm,
                                    limit) != NULL);
    KCHECK(boot_framebuffer_problem(hhdm + limit, 1, 1, 4, hhdm, limit) != NULL);
}

/* K882: the screen's memory, the loaded files and the firmware tables'
 * addresses are checked against the memory map's types and the address
 * limit: never in free RAM (the page allocator would hand it out) or bad
 * RAM; fine in the types meant for them and where no entry says. */
KTEST(boot_addresses_are_checked_against_the_memory_maps_types)
{
    const uint64_t limit = 1ull << 39;
    static const struct boot_memory_region map[] = {
        { 0x0,         0x9f000,     BOOT_MEMORY_USABLE },
        { 0x9f000,     0x61000,     BOOT_MEMORY_RESERVED },          /* EBDA, BIOS */
        { 0x100000,    0x7ef00000,  BOOT_MEMORY_USABLE },
        { 0x7f000000,  0x800000,    BOOT_MEMORY_KERNEL },            /* kernel, files */
        { 0x7f800000,  0x400000,    BOOT_MEMORY_BOOTLOADER_RECLAIMABLE },
        { 0x7fc00000,  0x100000,    BOOT_MEMORY_ACPI_RECLAIMABLE },
        { 0x7fd00000,  0x100000,    BOOT_MEMORY_BAD },
        { 0xfd000000,  0x800000,    BOOT_MEMORY_FRAMEBUFFER },
    };
    const size_t n = sizeof map / sizeof map[0];
    /* Where each belongs: fine. */
    KCHECK(boot_range_map_problem(map, n, 0xfd000000, 1920 * 4 * 1080, limit) == NULL);
    KCHECK(boot_range_map_problem(map, n, 0x7f010000, 0x20000, limit) == NULL);
    KCHECK(boot_range_map_problem(map, n, 0x7f900000, 0x1000, limit) == NULL);
    KCHECK(boot_range_map_problem(map, n, 0x7fc00040, 36, limit) == NULL);
    KCHECK(boot_range_map_problem(map, n, 0xf5a20, 36, limit) == NULL);       /* BIOS RSDP */
    KCHECK(boot_range_map_problem(map, n, 0xfee00000, 0x1000, limit) == NULL); /* no entry */
    /* In free RAM, wholly or by one byte at either end: refused. */
    KCHECK(boot_range_map_problem(map, n, 0x200000, 36, limit) != NULL);
    KCHECK(boot_range_map_problem(map, n, 0x9f000 - 1, 36, limit) != NULL);
    KCHECK(boot_range_map_problem(map, n, 0x7f000000 - 1, 2, limit) != NULL);
    KCHECK(boot_range_map_problem(map, n, 0x7f000000, 0, limit) == NULL);     /* one byte */
    KCHECK(boot_range_map_problem(map, n, 0x7effffff, 0, limit) != NULL);
    /* Bad RAM; spanning from a good type into bad. */
    KCHECK(boot_range_map_problem(map, n, 0x7fd00000, 16, limit) != NULL);
    KCHECK(boot_range_map_problem(map, n, 0x7fcfff00, 0x200, limit) != NULL);
    /* Past the processor's limit, or wrapping past 2^64. */
    KCHECK(boot_range_map_problem(map, n, limit, 1, limit) != NULL);
    KCHECK(boot_range_map_problem(map, n, limit - 16, 36, limit) != NULL);
    KCHECK(boot_range_map_problem(map, n, UINT64_MAX - 8, 36, limit) != NULL);
    KCHECK(boot_range_map_problem(map, n, 0xfd000000, UINT64_MAX, limit) != NULL);
    /* An empty map refuses only by the limit. */
    KCHECK(boot_range_map_problem(map, 0, 0x200000, 36, limit) == NULL);
}

/* K882: overlapping memory map entries of different types are cut back,
 * the stricter type winning; nothing is ever free twice. */
KTEST(overlapping_memory_map_entries_are_trimmed_stricter_type_wins)
{
    struct boot_memory_region map[8] = {
        { 0x100000, 0x400000, BOOT_MEMORY_USABLE },                  /* 1-5 MiB */
        { 0x200000, 0x100000, BOOT_MEMORY_RESERVED },                /* inside it */
        { 0x480000, 0x100000, BOOT_MEMORY_BOOTLOADER_RECLAIMABLE },  /* its end */
        { 0x800000, 0x100000, BOOT_MEMORY_BOOTLOADER_RECLAIMABLE },
        { 0x7f0000, 0x20000,  BOOT_MEMORY_ACPI_NVS },                /* its start */
        { 0xa00000, 0x1000,   BOOT_MEMORY_USABLE },
        { 0x9ff000, 0x3000,   BOOT_MEMORY_KERNEL },                  /* covers it */
    };
    size_t count = 7;
    uint64_t lost = 1;
    size_t cut = boot_memory_map_trim(map, &count, 8, &lost);
    KCHECK_EQ(cut, 4);
    KCHECK_EQ(lost, 0);
    /* Sorted; no free or bootloader byte under a stricter entry. */
    for (size_t i = 1; i < count; i++)
        KCHECK(map[i - 1].base <= map[i].base);
    for (size_t i = 0; i < count; i++)
        for (size_t j = 0; j < count; j++) {
            if (i == j)
                continue;
            bool weaker = map[i].type == BOOT_MEMORY_USABLE ||
                          (map[i].type == BOOT_MEMORY_BOOTLOADER_RECLAIMABLE &&
                           map[j].type != BOOT_MEMORY_USABLE);
            bool overlap = map[i].base < map[j].base + map[j].length &&
                           map[j].base < map[i].base + map[i].length;
            KCHECK(!(weaker && overlap && map[i].type != map[j].type));
        }
    /* The free 1-5 MiB became 1-2 and 3-4.5 MiB; the small free page is
     * gone; the reclaimable one at 8 MiB starts after the NVS. */
    KCHECK_EQ(count, 7);
    KCHECK_EQ(map[0].base, 0x100000);
    KCHECK_EQ(map[0].length, 0x100000);
    KCHECK_EQ(map[0].type, BOOT_MEMORY_USABLE);
    KCHECK_EQ(map[2].base, 0x300000);
    KCHECK_EQ(map[2].length, 0x180000);
    KCHECK_EQ(map[2].type, BOOT_MEMORY_USABLE);
    KCHECK_EQ(map[5].base, 0x810000);
    KCHECK_EQ(map[5].length, 0xf0000);
    /* No room for the second piece: lost, never kept as free. */
    struct boot_memory_region full[2] = {
        { 0x100000, 0x300000, BOOT_MEMORY_USABLE },
        { 0x200000, 0x1000,   BOOT_MEMORY_FRAMEBUFFER },
    };
    count = 2;
    KCHECK_EQ(boot_memory_map_trim(full, &count, 2, &lost), 1);
    KCHECK_EQ(count, 2);
    KCHECK_EQ(full[0].length, 0x100000);
    KCHECK_EQ(lost, 0x1ff000);
    /* A clean map is left alone. */
    struct boot_memory_region clean[2] = {
        { 0x0, 0x9f000, BOOT_MEMORY_USABLE }, { 0x9f000, 0x1000, BOOT_MEMORY_RESERVED },
    };
    count = 2;
    KCHECK_EQ(boot_memory_map_trim(clean, &count, 2, &lost), 0);
    KCHECK_EQ(count, 2);
    KCHECK_EQ(clean[0].length, 0x9f000);
}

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
    KCHECK(boot_module_location(hhdm + 0x100000, 4096, hhdm, &physical) == NULL);
    KCHECK_EQ(physical, 0x100000u);
    KCHECK(boot_module_location(hhdm, 0, hhdm, &physical) == NULL);   /* empty file at 0 */
    KCHECK_EQ(physical, 0u);
    /* Below the direct map: the old subtraction wrapped. */
    KCHECK(boot_module_location(0x100000, 4096, hhdm, &physical) != NULL);
    KCHECK_EQ(physical, 0u);
    /* Past 2^52, by start or by size; sizes that would wrap. (A direct
     * map at 0 here: with the real offset the high addresses would wrap
     * first, and be refused for that instead.) */
    KCHECK(boot_module_location(BOOT_PHYSICAL_LIMIT, 1, 0, &physical) != NULL);
    KCHECK(boot_module_location(BOOT_PHYSICAL_LIMIT - 4096, 4097, 0, &physical) != NULL);
    KCHECK(boot_module_location(hhdm + 0x1000, UINT64_MAX, hhdm, &physical) != NULL);
    KCHECK(boot_module_location(UINT64_MAX, 2, 0, &physical) != NULL);
    /* Up to the limit exactly: fine. */
    KCHECK(boot_module_location(BOOT_PHYSICAL_LIMIT - 4096, 4096, 0, &physical) == NULL);
    KCHECK_EQ(physical, BOOT_PHYSICAL_LIMIT - 4096);
    /* This boot's files all passed. */
    for (size_t i = 0; i < boot_info()->module_count; i++) {
        const struct boot_module *mod = &boot_info()->modules[i];
        KCHECK(mod->physical < BOOT_PHYSICAL_LIMIT &&
               mod->size <= BOOT_PHYSICAL_LIMIT - mod->physical);
    }
}

/* Memory map entries: kept, cut to end at the physical limit, or dropped -
 * so every kept base + length is a real address. */
KTEST(boot_memory_map_entries_never_overflow)
{
    uint64_t length = 0x1000;
    KCHECK_EQ(boot_memory_region_fix(0x100000, &length), BOOT_REGION_KEPT);
    KCHECK_EQ(length, 0x1000u);
    length = 0;
    KCHECK_EQ(boot_memory_region_fix(0x100000, &length), BOOT_REGION_DROPPED);
    length = 0x1000;
    KCHECK_EQ(boot_memory_region_fix(BOOT_PHYSICAL_LIMIT, &length), BOOT_REGION_DROPPED);
    length = 0x1000;
    KCHECK_EQ(boot_memory_region_fix(UINT64_MAX - 0xfff, &length), BOOT_REGION_DROPPED);
    /* Wraps past 2^64: cut at the limit. */
    length = UINT64_MAX;
    KCHECK_EQ(boot_memory_region_fix(0x100000, &length), BOOT_REGION_CLAMPED);
    KCHECK_EQ(0x100000 + length, BOOT_PHYSICAL_LIMIT);
    /* Runs past the limit: cut; ends at it exactly: kept. */
    length = 0x3000;
    KCHECK_EQ(boot_memory_region_fix(BOOT_PHYSICAL_LIMIT - 0x1000, &length),
              BOOT_REGION_CLAMPED);
    KCHECK_EQ(length, 0x1000u);
    length = 0x1000;
    KCHECK_EQ(boot_memory_region_fix(BOOT_PHYSICAL_LIMIT - 0x1000, &length), BOOT_REGION_KEPT);
    /* This boot's map: every entry kept ends inside the limit. */
    const struct boot_info *b = boot_info();
    for (size_t i = 0; i < b->memory_count; i++)
        KCHECK(b->memory[i].length > 0 && b->memory[i].base < BOOT_PHYSICAL_LIMIT &&
               b->memory[i].length <= BOOT_PHYSICAL_LIMIT - b->memory[i].base);
    KCHECK_EQ(b->memory_invalid, 0u);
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
    KCHECK(boot_efi_map_read(b, map, 8 * DESC, DESC));
    KCHECK_EQ(b->efi_runtime_count, 2u);
    KCHECK_EQ(b->efi_runtime_invalid, 5u);
    KCHECK_EQ(b->efi_runtime_dropped, 0u);
    KCHECK_EQ(b->efi_runtime[0].physical, 0x80000000u);
    KCHECK_EQ(b->efi_runtime[1].type, 6u);
    KCHECK(strstr(b->efi_runtime_invalid_first, "no pages") != NULL);
    for (size_t i = 0; i < b->efi_runtime_count; i++)
        KCHECK(boot_efi_region_problem(b->efi_runtime[i].physical, b->efi_runtime[i].pages)
               == NULL);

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
    const uint64_t limit = 1ull << 39;          /* the Legion's i7-10750H: 39 bits */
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
    KCHECK(boot_efi_region_problem(0x1000, 1) == NULL);
    KCHECK(boot_efi_region_problem(0, 1) == NULL);
    KCHECK(boot_efi_region_problem(0x1000, 0) != NULL);
    KCHECK(boot_efi_region_problem(0x1001, 1) != NULL);
    KCHECK(boot_efi_region_problem(BOOT_PHYSICAL_LIMIT - 0x1000, 1) == NULL);
    KCHECK(boot_efi_region_problem(BOOT_PHYSICAL_LIMIT - 0x1000, 2) != NULL);
    KCHECK(boot_efi_region_problem(BOOT_PHYSICAL_LIMIT, 1) != NULL);
    KCHECK(boot_efi_region_problem(0, BOOT_PHYSICAL_LIMIT / 4096) == NULL);
    KCHECK(boot_efi_region_problem(0, BOOT_PHYSICAL_LIMIT / 4096 + 1) != NULL);
    KCHECK(boot_efi_region_problem(0, UINT64_MAX) != NULL);
    KCHECK(boot_efi_region_problem(UINT64_MAX & ~0xfffull, 1) != NULL);
    /* This boot's regions (UEFI in QEMU): none was refused. */
    KCHECK_EQ(boot_info()->efi_runtime_invalid, 0u);
}

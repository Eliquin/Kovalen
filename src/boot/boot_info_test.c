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
    KCHECK(BOOT_MAX_MODULES >= 256);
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
        KCHECK(boot_module_add(list, &count, &dropped, path, 0x1000 * i, i + 1));
    }
    KCHECK_EQ(count, BOOT_MAX_MODULES);
    KCHECK_EQ(dropped, 0);
    KCHECK_STR_EQ(list[BOOT_MAX_MODULES - 1].folder, "bin");
    KCHECK_EQ(list[BOOT_MAX_MODULES - 1].size, BOOT_MAX_MODULES);
    /* Past the limit: refused and counted, twice. */
    KCHECK(!boot_module_add(list, &count, &dropped, "/boot/bin/onemore", 0, 1));
    KCHECK(!boot_module_add(list, &count, &dropped, "/boot/res/another.bmp", 0, 1));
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
    KCHECK(!boot_module_add(list, &count, &dropped, longname, 0, 1));
    KCHECK(!boot_module_add(list, &count, &dropped, NULL, 0, 1));
    KCHECK_EQ(count, 0);
    KCHECK_EQ(dropped, 2);
    kfree(list);
}

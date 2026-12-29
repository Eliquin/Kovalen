/*
 * boot_policy_test.c - the boot policy (boot/boot_policy.h), every case
 * PLAN.md's Boot hardening item 3 names: no list, an empty list, a damaged
 * list, a critical file changed, an optional file changed, a critical
 * file missing, Secure Boot unknown, a firmware read that faults - each
 * judged under both policies. The judging is pure, so each case is a
 * made-up stick: a few files and the list a build would have written for
 * them, then one thing changed.
 */
#include <stdint.h>
#include "boot/boot_policy.h"
#include "boot/verified_boot.h"
#include "boot/boot_info.h"
#include "boot/efi_vars.h"
#include "mm/kheap.h"
#include "lib/blake2b.h"
#include "lib/string.h"
#include "lib/kprintf.h"
#include "test/ktest.h"

/* ------------------------------------------------- a made-up stick -- */

struct fake_file {
    const char *path;
    const char *content;
};

/* What a build puts on a stick: the required files, a service file and
 * two optional ones. */
static const struct fake_file stick[] = {
    { "/boot/kernel.elf",                    "the kernel" },
    { "/boot/bin/initk",                     "initk" },
    { "/boot/bin/securityk",                 "securityk" },
    { "/boot/bin/accountk",                  "accountk" },
    { "/boot/bin/sessionk",                  "sessionk" },
    { "/boot/bin/login",                     "login" },
    { "/boot/bin/desktop",                   "desktop" },
    { "/boot/res/services/sessionk.conf",    "[service]\nprogram = \"sessionk\"\n" },
    { "/boot/res/services/accountk.conf",    "[service]\nprogram = \"accountk\"\n" },
    { "/boot/res/services/securityk.conf",   "[service]\nprogram = \"securityk\"\n" },
    { "/boot/bin/hello",                     "hello" },
    { "/boot/res/wallpaper.png",             "a picture" },
};
#define STICK_FILES (sizeof stick / sizeof stick[0])

#define LIST_BYTES 16384
#define TABLE      64

static char *list_text;                 /* the list a build would write */
static size_t list_size;
static struct boot_list_entry *table;

static bool setup(void)
{
    if (list_text == NULL)
        list_text = kmalloc(LIST_BYTES);
    if (table == NULL)
        table = kmalloc(sizeof *table * TABLE);
    return list_text != NULL && table != NULL;
}

static void hex_of(const char *content, char hex[2 * BLAKE2B_SIZE + 1])
{
    uint8_t hash[BLAKE2B_SIZE];
    blake2b(content, strlen(content), hash);
    for (int i = 0; i < BLAKE2B_SIZE; i++)
        ksnprintf(hex + 2 * i, 3, "%02x", hash[i]);
}

/* The list for the stick, leaving out the line for `skip` (NULL: none),
 * with `extra` lines appended (NULL: none). */
static void write_list(const char *skip, const char *extra)
{
    size_t n = 0;
    char hex[2 * BLAKE2B_SIZE + 1];
    for (size_t i = 0; i < STICK_FILES; i++) {
        if (skip != NULL && strcmp(stick[i].path, skip) == 0)
            continue;
        hex_of(stick[i].content, hex);
        n += (size_t)ksnprintf(list_text + n, LIST_BYTES - n, "%s  %s\n", hex, stick[i].path);
    }
    if (extra != NULL)
        n += (size_t)ksnprintf(list_text + n, LIST_BYTES - n, "%s", extra);
    list_size = n;
}

/* The files the boot loader gave: the stick, with `changed` holding other
 * content, `absent` not loaded, and `added` (an optional file) loaded
 * too. The kernel's data is NULL when `kernel_absent`. */
struct boot_scene {
    struct boot_file files[STICK_FILES + 1];
    size_t count;
};

static void load(struct boot_scene *sc, const char *changed, const char *absent,
                 const char *added, bool kernel_absent)
{
    sc->count = 0;
    for (size_t i = 0; i < STICK_FILES; i++) {
        if (absent != NULL && strcmp(stick[i].path, absent) == 0)
            continue;
        const char *content = stick[i].content;
        if (changed != NULL && strcmp(stick[i].path, changed) == 0)
            content = "changed on the stick";
        bool no_data = kernel_absent && strcmp(stick[i].path, "/boot/kernel.elf") == 0;
        sc->files[sc->count++] = (struct boot_file){
            .path = stick[i].path, .data = no_data ? NULL : content,
            .size = no_data ? 0 : strlen(content),
        };
    }
    if (added != NULL)
        sc->files[sc->count++] = (struct boot_file){ .path = added, .data = "new", .size = 3 };
}

/* Judge the scene against list_text (or no list) under `policy`. */
static void judge(enum boot_policy policy, bool have_list, struct boot_scene *sc,
                  struct boot_policy_result *out)
{
    struct boot_list list;
    boot_list_read(&list, have_list ? list_text : NULL, have_list ? list_size : 0, table, TABLE);
    boot_policy_judge(policy, &list, sc->files, sc->count, out);
}

static enum boot_file_outcome outcome_of(const struct boot_scene *sc, const char *path)
{
    for (size_t i = 0; i < sc->count; i++)
        if (strcmp(sc->files[i].path, path) == 0)
            return sc->files[i].outcome;
    return (enum boot_file_outcome)-1;
}

/* ----------------------------------------------------- the policy -- */

KTEST(boot_policy_is_chosen_at_build_and_only_tightened_at_boot)
{
    bool ignored;
    KCHECK_EQ(boot_policy_choose(BOOT_POLICY_DEVELOPMENT, "", &ignored), BOOT_POLICY_DEVELOPMENT);
    KCHECK(!ignored);
    KCHECK_EQ(boot_policy_choose(BOOT_POLICY_DEVELOPMENT, "quiet bootpolicy=release", &ignored),
              BOOT_POLICY_RELEASE);
    KCHECK_EQ(boot_policy_choose(BOOT_POLICY_DEVELOPMENT, "bootpolicy=releases", &ignored),
              BOOT_POLICY_DEVELOPMENT);         /* a whole word only */
    KCHECK_EQ(boot_policy_choose(BOOT_POLICY_RELEASE, "bootpolicy=development", &ignored),
              BOOT_POLICY_RELEASE);
    KCHECK(ignored);                            /* said, never done */
    KCHECK_EQ(boot_policy_choose(BOOT_POLICY_RELEASE, NULL, &ignored), BOOT_POLICY_RELEASE);
    KCHECK(!ignored);
    /* G3c: a built policy that is neither fails CLOSED - release, with
     * bootpolicy=development ignored, as for a release build. */
    KCHECK_EQ(boot_policy_choose((enum boot_policy)0, NULL, &ignored), BOOT_POLICY_RELEASE);
    KCHECK(!ignored);
    KCHECK_EQ(boot_policy_choose((enum boot_policy)7, "bootpolicy=development", &ignored),
              BOOT_POLICY_RELEASE);
    KCHECK(ignored);
    KCHECK(strcmp(boot_policy_name((enum boot_policy)7), "release") == 0);
    /* This kernel - the test ISO's - is a development build. */
    KCHECK_EQ(boot_policy_built(), BOOT_POLICY_DEVELOPMENT);
    KCHECK(strcmp(boot_policy_name(BOOT_POLICY_RELEASE), "release") == 0);
}

/* PLAN.md K155: a release build ignores the boot options that weaken a
 * protection; a development build takes them; the gates nvme=rw and
 * usbdisk=rw are taken by both. */
KTEST(boot_policy_release_ignores_the_options_that_weaken)
{
    static const char *const weakening[] = {
        "iommu=off", "iommu=lax", "intremap=off", "securityk=off", "securityd=off",
        "service.securityk=off", "execpolicy=off", "reset-root-password",
        "test-keep-default-password",
    };
    char line[96];
    bool ignored;
    for (size_t i = 0; i < sizeof weakening / sizeof weakening[0]; i++) {
        const char *w = weakening[i];
        bool listed = false;
        for (size_t j = 0; boot_policy_weakening[j] != NULL; j++)
            listed |= strcmp(boot_policy_weakening[j], w) == 0;
        KCHECK(listed);
        ksnprintf(line, sizeof line, "quiet %s nvme=rw", w);
        KCHECK(!boot_policy_takes_weakening(BOOT_POLICY_RELEASE, line, w, &ignored));
        KCHECK(ignored);                        /* said, never done */
        KCHECK(boot_policy_takes_weakening(BOOT_POLICY_DEVELOPMENT, line, w, &ignored));
        KCHECK(!ignored);
        /* Not given: not taken, nothing to say. */
        KCHECK(!boot_policy_takes_weakening(BOOT_POLICY_RELEASE, "quiet", w, &ignored));
        KCHECK(!ignored);
        KCHECK(!boot_policy_takes_weakening(BOOT_POLICY_DEVELOPMENT, NULL, w, &ignored));
        KCHECK(!ignored);
    }
    /* G3c: a built policy that is neither takes none of them either (it
     * counts as release), and shows none as in effect. */
    KCHECK(!boot_policy_takes_weakening((enum boot_policy)0, "iommu=off", "iommu=off", &ignored));
    KCHECK(ignored);
    KCHECK(!boot_policy_takes_weakening((enum boot_policy)3, "iommu=off", "iommu=off", &ignored));
    KCHECK(ignored);
    /* The gates are never in the list: they work on both builds. */
    for (size_t j = 0; boot_policy_weakening[j] != NULL; j++) {
        KCHECK(strcmp(boot_policy_weakening[j], "nvme=rw") != 0);
        KCHECK(strcmp(boot_policy_weakening[j], "usbdisk=rw") != 0);
    }

    /* What user space is shown: a release build leaves the ignored ones
     * out, keeps the gates and everything else; development shows all. */
    const char *given = "quiet  iommu=off nvme=rw intremap=off msi=off usbdisk=rw "
                        "securityk=off securityd=off service.securityk=off iommu=lax";
    char out[160];
    size_t n = boot_policy_options_in_effect(BOOT_POLICY_RELEASE, given, out, sizeof out);
    KCHECK_STR_EQ(out, "quiet nvme=rw msi=off usbdisk=rw");
    KCHECK_EQ(n, strlen(out));
    KCHECK(boot_cmdline_contains(out, "nvme=rw") && boot_cmdline_contains(out, "usbdisk=rw"));
    boot_policy_options_in_effect(BOOT_POLICY_DEVELOPMENT, given, out, sizeof out);
    KCHECK_STR_EQ(out, "quiet iommu=off nvme=rw intremap=off msi=off usbdisk=rw "
                       "securityk=off securityd=off service.securityk=off iommu=lax");
    /* The outside audit of src/boot: every service turned off by initk's
     * option, not only securityk, is left out of a release build's
     * options; a development build keeps it (the boot policy test turns
     * sessionk off on purpose). Look-alikes stay. */
    const char *services = "service.accountk=off service.sessionk=off service.diskk=off "
                           "service.netk=off service.=off service.netk=on xservice.netk=off";
    boot_policy_options_in_effect(BOOT_POLICY_RELEASE, services, out, sizeof out);
    KCHECK_STR_EQ(out, "service.=off service.netk=on xservice.netk=off");
    boot_policy_options_in_effect(BOOT_POLICY_DEVELOPMENT, services, out, sizeof out);
    KCHECK_STR_EQ(out, services);

    /* A whole word only: "iommu=offx" is not iommu=off (and not dropped). */
    boot_policy_options_in_effect(BOOT_POLICY_RELEASE, "iommu=offx", out, sizeof out);
    KCHECK_STR_EQ(out, "iommu=offx");
    /* Too small: words that don't fit are left out whole, never cut. */
    KCHECK_EQ(boot_policy_options_in_effect(BOOT_POLICY_RELEASE, "nvme=rw usbdisk=rw", out, 12),
              7u);
    KCHECK_STR_EQ(out, "nvme=rw");
    boot_policy_options_in_effect((enum boot_policy)0, "quiet iommu=off nvme=rw", out, sizeof out);
    KCHECK_STR_EQ(out, "quiet nvme=rw");                    /* unknown: as release */
    KCHECK_EQ(boot_policy_options_in_effect(BOOT_POLICY_RELEASE, NULL, out, sizeof out), 0u);
    KCHECK(out[0] == '\0');

    /* This kernel - the test ISO's - is a development build: the real
     * helper takes what the command line has. */
    KCHECK_EQ(boot_policy_built(), BOOT_POLICY_DEVELOPMENT);
    KCHECK_EQ(boot_weakening_option("iommu=off"), boot_cmdline_has("iommu=off"));
}

KTEST(boot_policy_knows_the_critical_files)
{
    for (size_t i = 0; boot_policy_required[i] != NULL; i++)
        KCHECK_EQ(boot_policy_class(boot_policy_required[i]), BOOT_FILE_CRITICAL);
    KCHECK_EQ(boot_policy_class("/boot/res/services/securityk.conf"), BOOT_FILE_CRITICAL);
    KCHECK_EQ(boot_policy_class("/boot/res/services/anything"), BOOT_FILE_CRITICAL);
    KCHECK_EQ(boot_policy_class("/boot/res/services/"), BOOT_FILE_OPTIONAL);
    KCHECK_EQ(boot_policy_class("/boot/bin/initk2"), BOOT_FILE_OPTIONAL);
    KCHECK_EQ(boot_policy_class("/boot/bin/hello"), BOOT_FILE_OPTIONAL);
    KCHECK_EQ(boot_policy_class("/boot/res/wallpaper.png"), BOOT_FILE_OPTIONAL);
    /* The font file is listed and checked, but optional: left out, every
     * program draws with its built-in fonts (user/gfx/fonts.c), the login
     * and secure screens included. */
    KCHECK_EQ(boot_policy_class("/boot/res/fonts/fonts.kfp"), BOOT_FILE_OPTIONAL);
    KCHECK_EQ(boot_policy_class("/boot/firmware/iwlwifi.ucode"), BOOT_FILE_OPTIONAL);
    /* Where the kernel finds a program too (src/proc/programs.c). */
    KCHECK_EQ(boot_policy_class("/boot/desktop"), BOOT_FILE_CRITICAL);
    KCHECK_EQ(boot_policy_class("/boot/boot/initk"), BOOT_FILE_CRITICAL);
    KCHECK_EQ(boot_policy_class("/boot/hello"), BOOT_FILE_OPTIONAL);
    KCHECK_EQ(boot_policy_class("/boot/res/desktop"), BOOT_FILE_OPTIONAL);
    KCHECK_EQ(boot_policy_class("/boot/boot/x/desktop"), BOOT_FILE_OPTIONAL);
}

/* ------------------------------------------------------- the list -- */

/* A list of one line for /boot/bin/x, then `line` as its second line. */
static enum boot_list_state read_with(const char *line, uint32_t *bad_line)
{
    char hex[2 * BLAKE2B_SIZE + 1];
    hex_of("x", hex);
    list_size = (size_t)ksnprintf(list_text, LIST_BYTES, "%s  /boot/bin/x\n%s", hex, line);
    struct boot_list list;
    boot_list_read(&list, list_text, list_size, table, TABLE);
    *bad_line = list.bad_line;
    return list.state;
}

KTEST(boot_list_is_read_strictly)
{
    KCHECK(setup());
    if (!setup())
        return;
    char hex[2 * BLAKE2B_SIZE + 1], line[300];
    hex_of("y", hex);
    uint32_t bad = 0;

    ksnprintf(line, sizeof line, "%s  /boot/res/y.png\n", hex);
    KCHECK_EQ(read_with(line, &bad), BOOT_LIST_VALID);
    ksnprintf(line, sizeof line, "%s */boot/res/y.png\n", hex);      /* b2sum's binary mark */
    KCHECK_EQ(read_with(line, &bad), BOOT_LIST_VALID);

    /* Each of these makes the whole list damaged, with the line named. */
    static const char *const damage[] = {
        "%s  /boot/res/y.png",              /* no newline after the last line */
        "%s  /boot/res/y.png\r\n",          /* a carriage return in the path */
        "%s /boot/res/y.png\n",             /* one space */
        "%s  boot/res/y.png\n",             /* not absolute */
        "%s  /etc/y.png\n",                 /* not under /boot */
        "%s  /boot/res/../bin/y\n",         /* ".." */
        "%s  /boot/./res/y\n",              /* "." */
        "%s  /boot//res/y\n",               /* an empty part */
        "%s  /boot/res/\n",                 /* a folder */
        "%s  /boot/res/my file\n",          /* a space */
        "%s  /boot/res/y\\n.png\n",         /* b2sum's escape */
        "%s  /boot/bin/x\n",                /* listed twice */
        "\n",                               /* an empty line */
    };
    for (size_t i = 0; i < sizeof damage / sizeof damage[0]; i++) {
        ksnprintf(line, sizeof line, damage[i], hex);
        enum boot_list_state st = read_with(line, &bad);
        KCHECK_EQ(st, BOOT_LIST_DAMAGED);
        if (st == BOOT_LIST_DAMAGED && i != 0)
            KCHECK_EQ(bad, 2u);
    }
    /* The hash: 128 LOWERCASE hex digits, no more, no fewer. */
    char upper[2 * BLAKE2B_SIZE + 1];
    strlcpy(upper, hex, sizeof upper);
    upper[5] = 'A';
    ksnprintf(line, sizeof line, "%s  /boot/res/y.png\n", upper);
    KCHECK_EQ(read_with(line, &bad), BOOT_LIST_DAMAGED);
    ksnprintf(line, sizeof line, "%.126s  /boot/res/y.png\n", hex);
    KCHECK_EQ(read_with(line, &bad), BOOT_LIST_DAMAGED);
    ksnprintf(line, sizeof line, "%s0  /boot/res/y.png\n", hex);
    KCHECK_EQ(read_with(line, &bad), BOOT_LIST_DAMAGED);
    /* A path longer than any boot file's. */
    char longer[BOOT_PATH_MAX + 8];
    memset(longer, 'a', sizeof longer - 1);
    longer[sizeof longer - 1] = '\0';
    ksnprintf(line, sizeof line, "%s  /boot/%s\n", hex, longer);
    KCHECK_EQ(read_with(line, &bad), BOOT_LIST_DAMAGED);

    /* No list, an empty one, and more lines than the table holds. */
    struct boot_list list;
    boot_list_read(&list, NULL, 0, table, TABLE);
    KCHECK_EQ(list.state, BOOT_LIST_ABSENT);
    boot_list_read(&list, list_text, 0, table, TABLE);
    KCHECK_EQ(list.state, BOOT_LIST_EMPTY);
    write_list(NULL, NULL);
    boot_list_read(&list, list_text, list_size, table, 3);
    KCHECK_EQ(list.state, BOOT_LIST_DAMAGED);
    KCHECK_EQ(list.bad_line, 4u);
    /* A damaged list lists nothing. */
    uint8_t hash[BLAKE2B_SIZE];
    blake2b("x", 1, hash);
    KCHECK_EQ(boot_list_check(&list, "/boot/bin/x", 11, hash), BOOT_LIST_UNLISTED);
}

KTEST(boot_list_finds_every_file_whatever_the_order)
{
    KCHECK(setup());
    if (!setup())
        return;
    /* 60 lines, written in reverse path order: sorted, then found. */
    char hex[2 * BLAKE2B_SIZE + 1];
    size_t n = 0;
    for (int i = 59; i >= 0; i--) {
        char content[16];
        ksnprintf(content, sizeof content, "file %d", i);
        hex_of(content, hex);
        n += (size_t)ksnprintf(list_text + n, LIST_BYTES - n, "%s  /boot/res/f%02d\n", hex, i);
    }
    struct boot_list list;
    boot_list_read(&list, list_text, n, table, TABLE);
    KCHECK_EQ(list.state, BOOT_LIST_VALID);
    KCHECK_EQ(list.count, 60u);
    bool all = true;
    for (int i = 0; i < 60; i++) {
        char content[16], path[24];
        ksnprintf(content, sizeof content, "file %d", i);
        ksnprintf(path, sizeof path, "/boot/res/f%02d", i);
        uint8_t hash[BLAKE2B_SIZE];
        blake2b(content, strlen(content), hash);
        all = all && boot_list_check(&list, path, strlen(path), hash) == BOOT_LIST_MATCH;
        hash[63] ^= 1;
        all = all && boot_list_check(&list, path, strlen(path), hash) == BOOT_LIST_MISMATCH;
    }
    KCHECK(all);
    for (size_t k = 0; k < list.count; k++)
        KCHECK(list.entries[k].seen);
    /* A path that starts another's, or is longer, is another file. */
    uint8_t hash[BLAKE2B_SIZE] = { 0 };
    KCHECK_EQ(boot_list_check(&list, "/boot/res/f0", 12, hash), BOOT_LIST_UNLISTED);
    KCHECK_EQ(boot_list_check(&list, "/boot/res/f000", 14, hash), BOOT_LIST_UNLISTED);
}

/* ---------------------------------------------------- the verdicts -- */

KTEST(boot_policy_a_clean_stick_meets_both_policies)
{
    KCHECK(setup());
    if (!setup())
        return;
    struct boot_scene sc;
    struct boot_policy_result r;
    for (int p = BOOT_POLICY_DEVELOPMENT; p <= BOOT_POLICY_RELEASE; p++) {
        write_list(NULL, NULL);
        load(&sc, NULL, NULL, NULL, false);
        judge((enum boot_policy)p, true, &sc, &r);
        KCHECK_EQ(r.verdict, BOOT_VERDICT_MET);
        KCHECK(!r.fails_closed);
        KCHECK_EQ(r.checked, (uint32_t)STICK_FILES);
        KCHECK_EQ(r.left_out, 0u);
        KCHECK(r.kernel_checked);
        KCHECK_EQ(outcome_of(&sc, "/boot/bin/desktop"), BOOT_FILE_MATCHED);
    }
    /* An optional file the list names but this stick doesn't carry (the
     * test-only programs): nothing wrong. */
    write_list(NULL, NULL);
    load(&sc, NULL, "/boot/bin/hello", NULL, false);
    judge(BOOT_POLICY_RELEASE, true, &sc, &r);
    KCHECK_EQ(r.verdict, BOOT_VERDICT_MET);
}

KTEST(boot_policy_no_empty_or_damaged_list_stops_a_release_boot)
{
    KCHECK(setup());
    if (!setup())
        return;
    struct boot_scene sc;
    struct boot_policy_result r;
    load(&sc, NULL, NULL, NULL, false);

    /* No list. */
    judge(BOOT_POLICY_RELEASE, false, &sc, &r);
    KCHECK_EQ(r.verdict, BOOT_VERDICT_RESCUE);
    KCHECK(strstr(r.reason, "no list of hashes") != NULL);
    KCHECK_EQ(r.left_out, (uint32_t)(STICK_FILES - 1));    /* all but the kernel */
    judge(BOOT_POLICY_DEVELOPMENT, false, &sc, &r);
    KCHECK_EQ(r.verdict, BOOT_VERDICT_UNCHECKED);
    KCHECK_EQ(r.left_out, 0u);              /* development: all used, as before */
    KCHECK(r.fails_closed);                 /* "a release build would have stopped" */
    KCHECK_EQ(outcome_of(&sc, "/boot/bin/desktop"), BOOT_FILE_UNCHECKED);

    /* An empty list. */
    list_size = 0;
    judge(BOOT_POLICY_RELEASE, true, &sc, &r);
    KCHECK_EQ(r.verdict, BOOT_VERDICT_RESCUE);
    KCHECK(strstr(r.reason, "empty") != NULL);

    /* A damaged list: one bad line, every other line fine. */
    write_list(NULL, "0123  /boot/bin/x\n");
    judge(BOOT_POLICY_RELEASE, true, &sc, &r);
    KCHECK_EQ(r.verdict, BOOT_VERDICT_RESCUE);
    char bad_line[32];                      /* the line after every stick file's */
    ksnprintf(bad_line, sizeof bad_line, "damaged (line %lu:", (uint64_t)STICK_FILES + 1);
    KCHECK(strstr(r.reason, bad_line) != NULL);
    KCHECK_EQ(r.checked, 0u);               /* not trusted for any file */
    judge(BOOT_POLICY_DEVELOPMENT, true, &sc, &r);
    KCHECK_EQ(r.verdict, BOOT_VERDICT_UNCHECKED);
}

/* The fingerprint a release build compiles in: the list without its
 * kernel line. */
static void fingerprint_without_kernel(char hex[2 * BLAKE2B_SIZE + 1])
{
    write_list("/boot/kernel.elf", NULL);
    uint8_t hash[BLAKE2B_SIZE];
    blake2b(list_text, list_size, hash);
    for (int i = 0; i < BLAKE2B_SIZE; i++)
        ksnprintf(hex + 2 * i, 3, "%02x", hash[i]);
}

static enum boot_list_state bound(const char *expected, struct boot_list *list)
{
    boot_list_read(list, list_text, list_size, table, TABLE);
    boot_list_bind(list, expected);
    return list->state;
}

KTEST(boot_list_must_be_the_one_a_release_kernel_was_built_with)
{
    KCHECK(setup());
    if (!setup())
        return;
    char expected[2 * BLAKE2B_SIZE + 1], kernel_line[2 * BLAKE2B_SIZE + 32];
    fingerprint_without_kernel(expected);
    hex_of("the kernel", kernel_line);
    strlcpy(kernel_line + 2 * BLAKE2B_SIZE, "  /boot/kernel.elf\n",
            sizeof kernel_line - 2 * BLAKE2B_SIZE);
    struct boot_list list;

    /* As built: the kernel's line first, then the rest. */
    write_list(NULL, NULL);
    KCHECK_EQ(bound(expected, &list), BOOT_LIST_VALID);
    KCHECK_EQ(list.count, STICK_FILES);
    /* The kernel's line anywhere: still the same list. */
    write_list("/boot/kernel.elf", kernel_line);
    KCHECK_EQ(bound(expected, &list), BOOT_LIST_VALID);
    /* A development kernel has nothing to compare with. */
    KCHECK_EQ(bound(NULL, &list), BOOT_LIST_VALID);

    /* A line rewritten to match a changed file: well formed, not its own. */
    write_list(NULL, NULL);
    char *desktop = strstr(list_text, "  /boot/bin/desktop\n");
    KCHECK(desktop != NULL);
    if (desktop == NULL)
        return;
    char *digit = desktop - 2 * BLAKE2B_SIZE;
    *digit = *digit == '0' ? '1' : '0';
    KCHECK_EQ(bound(expected, &list), BOOT_LIST_FOREIGN);
    KCHECK_EQ(list.count, 0u);                          /* it lists nothing */
    struct boot_scene sc;
    struct boot_policy_result r;
    load(&sc, NULL, NULL, NULL, false);
    boot_policy_judge(BOOT_POLICY_RELEASE, &list, sc.files, sc.count, &r);
    KCHECK_EQ(r.verdict, BOOT_VERDICT_RESCUE);
    KCHECK(strstr(r.reason, "not the one this kernel was built with") != NULL);
    KCHECK_EQ(r.left_out, (uint32_t)(STICK_FILES - 1));
    KCHECK_EQ(r.checked, 0u);

    /* A line added, or one taken out, changes it too. */
    write_list(NULL, "0000000000000000000000000000000000000000000000000000000000000000"
                     "0000000000000000000000000000000000000000000000000000000000000000"
                     "  /boot/bin/extra\n");
    KCHECK_EQ(bound(expected, &list), BOOT_LIST_FOREIGN);
    write_list("/boot/bin/hello", NULL);
    KCHECK_EQ(bound(expected, &list), BOOT_LIST_FOREIGN);

    /* Without the kernel's line it binds, and the kernel is then unlisted:
     * still the rescue console. */
    write_list("/boot/kernel.elf", NULL);
    KCHECK_EQ(bound(expected, &list), BOOT_LIST_VALID);
    boot_policy_judge(BOOT_POLICY_RELEASE, &list, sc.files, sc.count, &r);
    KCHECK_EQ(r.verdict, BOOT_VERDICT_RESCUE);
    KCHECK(strstr(r.reason, "/boot/kernel.elf") != NULL);

    /* A fingerprint that isn't lowercase hex never matches. */
    write_list(NULL, NULL);
    char upper[2 * BLAKE2B_SIZE + 1];
    strlcpy(upper, expected, sizeof upper);
    for (size_t i = 0; upper[i] != '\0'; i++)
        if (upper[i] >= 'a' && upper[i] <= 'f')
            upper[i] = (char)(upper[i] - 'a' + 'A');
    KCHECK_EQ(bound(upper, &list), strcmp(upper, expected) == 0 ? BOOT_LIST_VALID
                                                                : BOOT_LIST_FOREIGN);
}

KTEST(boot_policy_a_changed_critical_file_fails_closed)
{
    KCHECK(setup());
    if (!setup())
        return;
    struct boot_scene sc;
    struct boot_policy_result r;
    static const char *const critical[] = {
        "/boot/kernel.elf", "/boot/bin/initk", "/boot/bin/securityk", "/boot/bin/accountk",
        "/boot/bin/sessionk", "/boot/bin/login", "/boot/bin/desktop", "/boot/res/services/sessionk.conf",
        "/boot/res/services/accountk.conf", "/boot/res/services/securityk.conf",
    };
    for (size_t i = 0; i < sizeof critical / sizeof critical[0]; i++) {
        write_list(NULL, NULL);
        load(&sc, critical[i], NULL, NULL, false);
        judge(BOOT_POLICY_RELEASE, true, &sc, &r);
        KCHECK_EQ(r.verdict, BOOT_VERDICT_RESCUE);
        KCHECK(strstr(r.reason, critical[i]) != NULL);
        KCHECK(strstr(r.reason, "does not match") != NULL);
        KCHECK_EQ(r.critical_problems, 1u);
        KCHECK_EQ(outcome_of(&sc, critical[i]), BOOT_FILE_CHANGED);
        KCHECK_EQ(outcome_of(&sc, "/boot/bin/hello"), BOOT_FILE_MATCHED);  /* others used */

        /* Development: left out, the boot goes on, and the log will say a
         * release build would have stopped. */
        load(&sc, critical[i], NULL, NULL, false);
        judge(BOOT_POLICY_DEVELOPMENT, true, &sc, &r);
        KCHECK_EQ(r.verdict, BOOT_VERDICT_DEGRADED);
        KCHECK(r.fails_closed);
        KCHECK_EQ(outcome_of(&sc, critical[i]), BOOT_FILE_CHANGED);
        /* G3c: a policy that is neither judges as release: closed. */
        load(&sc, critical[i], NULL, NULL, false);
        judge((enum boot_policy)0, true, &sc, &r);
        KCHECK_EQ(r.verdict, BOOT_VERDICT_RESCUE);
        KCHECK_EQ(r.policy, BOOT_POLICY_RELEASE);
    }
    /* The kernel: the reason says it is the kernel. */
    load(&sc, "/boot/kernel.elf", NULL, NULL, false);
    judge(BOOT_POLICY_RELEASE, true, &sc, &r);
    KCHECK(strstr(r.reason, "the kernel") != NULL);
}

KTEST(boot_policy_a_changed_optional_file_is_left_out)
{
    KCHECK(setup());
    if (!setup())
        return;
    struct boot_scene sc;
    struct boot_policy_result r;
    for (int p = BOOT_POLICY_DEVELOPMENT; p <= BOOT_POLICY_RELEASE; p++) {
        write_list(NULL, NULL);
        load(&sc, "/boot/bin/hello", NULL, NULL, false);
        judge((enum boot_policy)p, true, &sc, &r);
        KCHECK_EQ(r.verdict, BOOT_VERDICT_DEGRADED);
        KCHECK(!r.fails_closed);
        KCHECK_EQ(r.critical_problems, 0u);
        KCHECK_EQ(r.left_out, 1u);
        KCHECK_EQ(r.changed, 1u);
        KCHECK(strcmp(r.first_problem, "/boot/bin/hello") == 0);
        KCHECK_EQ(outcome_of(&sc, "/boot/bin/hello"), BOOT_FILE_CHANGED);
        /* An optional file the list doesn't name: left out too. */
        load(&sc, NULL, NULL, "/boot/bin/extra", false);
        judge((enum boot_policy)p, true, &sc, &r);
        KCHECK_EQ(r.verdict, BOOT_VERDICT_DEGRADED);
        KCHECK_EQ(r.unlisted, 1u);
        KCHECK_EQ(outcome_of(&sc, "/boot/bin/extra"), BOOT_FILE_UNLISTED);
    }
}

KTEST(boot_policy_a_missing_or_unlisted_critical_file_fails_closed)
{
    KCHECK(setup());
    if (!setup())
        return;
    struct boot_scene sc;
    struct boot_policy_result r;

    /* Listed, not loaded (its line taken out of limine.conf). */
    write_list(NULL, NULL);
    load(&sc, NULL, "/boot/bin/desktop", NULL, false);
    judge(BOOT_POLICY_RELEASE, true, &sc, &r);
    KCHECK_EQ(r.verdict, BOOT_VERDICT_RESCUE);
    KCHECK_EQ(r.missing, 1u);
    KCHECK(strstr(r.reason, "/boot/bin/desktop is missing") != NULL);
    load(&sc, NULL, "/boot/res/services/sessionk.conf", NULL, false);
    judge(BOOT_POLICY_RELEASE, true, &sc, &r);
    KCHECK_EQ(r.verdict, BOOT_VERDICT_RESCUE);

    /* Loaded, but the list doesn't name it. Counted once. */
    write_list("/boot/bin/initk", NULL);
    load(&sc, NULL, NULL, NULL, false);
    judge(BOOT_POLICY_RELEASE, true, &sc, &r);
    KCHECK_EQ(r.verdict, BOOT_VERDICT_RESCUE);
    KCHECK(strstr(r.reason, "/boot/bin/initk is not in the list") != NULL);
    KCHECK_EQ(r.critical_problems, 1u);
    KCHECK_EQ(outcome_of(&sc, "/boot/bin/initk"), BOOT_FILE_UNLISTED);

    /* Neither listed nor loaded: a list for another system. */
    write_list("/boot/bin/securityk", NULL);
    load(&sc, NULL, "/boot/bin/securityk", NULL, false);
    judge(BOOT_POLICY_RELEASE, true, &sc, &r);
    KCHECK_EQ(r.verdict, BOOT_VERDICT_RESCUE);
    KCHECK(strstr(r.reason, "/boot/bin/securityk") != NULL);

    /* The boot loader didn't say where the kernel's own file is. */
    write_list(NULL, NULL);
    load(&sc, NULL, NULL, NULL, true);
    judge(BOOT_POLICY_RELEASE, true, &sc, &r);
    KCHECK_EQ(r.verdict, BOOT_VERDICT_RESCUE);
    KCHECK(!r.kernel_checked);
    KCHECK(strstr(r.reason, "kernel's own file") != NULL);
    judge(BOOT_POLICY_DEVELOPMENT, true, &sc, &r);
    KCHECK_EQ(r.verdict, BOOT_VERDICT_DEGRADED);
}

/*
 * Secure Boot is reported, never part of the verdict: unknown, or a
 * firmware read that faulted, never counts as a checked chain, and a
 * clean stick still meets the policy (the owner's laptop runs with
 * Secure Boot off).
 */
KTEST(boot_policy_secure_boot_unknown_or_faulted_is_never_checked)
{
    KCHECK(setup());
    if (!setup())
        return;
    struct efi_secure_boot unknown = { .state = SECURE_BOOT_UNKNOWN, .shim_validation = -1 };
    struct efi_secure_boot faulted = { .state = SECURE_BOOT_UNKNOWN, .shim_validation = -1,
                                       .firmware_faulted = true };
    struct efi_secure_boot on_shim_unknown = { .state = SECURE_BOOT_ON, .shim_validation = -1 };
    struct efi_secure_boot on_shim_off = { .state = SECURE_BOOT_ON, .shim_validation = 0 };
    struct efi_secure_boot on = { .state = SECURE_BOOT_ON, .shim_validation = 1 };
    KCHECK(!verified_boot_signed_chain(&unknown));
    KCHECK(!verified_boot_signed_chain(&faulted));
    KCHECK(!verified_boot_signed_chain(&on_shim_unknown));
    KCHECK(!verified_boot_signed_chain(&on_shim_off));
    KCHECK(verified_boot_signed_chain(&on));

    struct boot_scene sc;
    struct boot_policy_result r;
    write_list(NULL, NULL);
    load(&sc, NULL, NULL, NULL, false);
    judge(BOOT_POLICY_RELEASE, true, &sc, &r);
    KCHECK_EQ(r.verdict, BOOT_VERDICT_MET);
}

/* This boot (the test ISO: a development kernel, a correct list). */
KTEST(boot_policy_this_boot)
{
    const struct verified_boot_status *s = verified_boot_status();
    KCHECK_EQ(s->policy.policy, BOOT_POLICY_DEVELOPMENT);
    KCHECK_EQ(s->policy.list, BOOT_LIST_VALID);
    KCHECK_EQ(s->policy.verdict, BOOT_VERDICT_MET);
    KCHECK(!s->policy.fails_closed);
    KCHECK(!s->loosening_ignored);
    KCHECK(verified_boot_rescue_reason() == NULL);
}

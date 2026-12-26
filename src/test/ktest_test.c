/*
 * ktest_test.c - the test runner's choice of tests (src/test/ktest.c).
 *
 * The C# test programs (10.7 MB) are on an image of their own
 * (build/kovalen-csharp.iso, `make test-csharp`; owner's decision K652):
 * boot files stay in RAM, and on the 256 MiB test machine they left
 * Notepad's 50 MB self-test short of memory. The usual test images leave
 * the C# tests out with "ktest.not=csharp". These tests hold that word to
 * the tests it must pick: every test of src/proc/csharp_test.c, and no
 * other (the memory_reserved and memory_on_touch tests that C# needed
 * stay in the plain run). And whichever image this is, the C# tests run
 * exactly where their programs are. Their names say "c_sharp", not
 * "csharp", so that word never leaves them out; `make test-csharp` names
 * them too (ktest=csharp,c_sharp).
 */
#include "test/ktest.h"
#include "proc/programs.h"
#include "boot/boot_info.h"
#include "lib/string.h"

extern const struct ktest *const __kernel_tests_start[];
extern const struct ktest *const __kernel_tests_end[];

#define CSHARP_FILE "src/proc/csharp_test.c"

KTEST(ktest_not_leaves_out_exactly_the_c_sharp_tests)
{
    size_t all = (size_t)((uintptr_t)__kernel_tests_end - (uintptr_t)__kernel_tests_start) /
                 sizeof(__kernel_tests_start[0]);
    size_t csharp = 0;
    for (size_t i = 0; i < all; i++) {
        const struct ktest *t = __kernel_tests_start[i];
        bool in_file = strcmp(t->file, CSHARP_FILE) == 0;
        bool picked = ktest_name_matches(t->name, "csharp");
        if (in_file != picked)
            ktest_fail(ktest_ctx, __FILE__, __LINE__, "%s (%s): %s by ktest.not=csharp",
                       t->name, t->file, picked ? "wrongly left out" : "not left out");
        csharp += in_file;
    }
    KCHECK(csharp >= 16);
    /* A comma-separated list picks the tests of each of its words. */
    KCHECK(ktest_name_matches("a_csharp_program_runs_on_kovalens_musl", "csharp"));
    KCHECK(ktest_name_matches("memory_reserved_x", "nothing,reserved"));
    KCHECK(!ktest_name_matches("memory_reserved_none_promises_only_what_is_made_usable",
                               "csharp"));
}

KTEST(ktest_c_sharp_tests_run_where_their_programs_are)
{
    const void *image;
    size_t size;
    bool here = program_find("cstests", &image, &size);
    char left_out[64] = "";
    bool has_not = ktest_option_value(boot_info()->cmdline, "ktest.not", left_out,
                                      sizeof left_out);
    bool csharp_left_out = has_not && ktest_name_matches("csharp", left_out);
    /* Programs here: the C# tests must run. Not here: they must be left
     * out by name, never run to fail or skipped in silence. */
    KCHECK_EQ(csharp_left_out, !here);
}

/* K400/K740: an option is found, absent, empty or too long - and the
 * runner stops on the last two instead of running every test. */
KTEST(ktest_options_too_long_or_empty_are_told_apart)
{
    char out[8];
    KCHECK_EQ(ktest_option("a ktest=abc b", "ktest", out, sizeof out), KTEST_OPTION_FOUND);
    KCHECK(strcmp(out, "abc") == 0);
    KCHECK_EQ(ktest_option("ktest.not=x", "ktest", out, sizeof out), KTEST_OPTION_ABSENT);
    KCHECK_EQ(ktest_option("ktest= y", "ktest", out, sizeof out), KTEST_OPTION_EMPTY);
    KCHECK_EQ(ktest_option("ktest=1234567", "ktest", out, sizeof out), KTEST_OPTION_FOUND);
    KCHECK_EQ(ktest_option("ktest=12345678", "ktest", out, sizeof out), KTEST_OPTION_TOO_LONG);
    KCHECK(out[0] == '\0');
    KCHECK(!ktest_option_value("ktest=12345678", "ktest", out, sizeof out));
    KCHECK(ktest_option_value("x ktest.not=csharp", "ktest.not", out, sizeof out) &&
           strcmp(out, "csharp") == 0);
}

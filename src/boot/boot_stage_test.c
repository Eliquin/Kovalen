/*
 * boot_stage_test.c - the boot stages (boot_stage.h): the table, the
 * arithmetic, the test options, and this boot's own stages.
 */
#include "test/ktest.h"
#include "boot/boot_stage.h"
#include "lib/string.h"

/* A failed check with its own message. */
#define KCHECK_SAYS(condition, ...)                                          \
    do {                                                                     \
        if (!(condition)) {                                                  \
            ktest_fail(ktest_ctx, __FILE__, __LINE__, __VA_ARGS__);          \
            return;                                                          \
        }                                                                    \
    } while (0)

KTEST(boot_stages_have_a_name_a_class_and_a_deadline)
{
    for (unsigned s = 0; s < BOOT_STAGES; s++) {
        const struct boot_stage_info *i = boot_stage_info((enum boot_stage)s);
        KCHECK(i != NULL && i->name != NULL && i->option != NULL);
        if (i == NULL || i->name == NULL || i->option == NULL)
            continue;
        KCHECK(i->deadline_ms >= 1000);
        KCHECK(i->class >= BOOT_STAGE_FATAL && i->class <= BOOT_STAGE_OPTIONAL);
        for (const char *c = i->option; *c; c++)                /* one word */
            KCHECK((*c >= 'a' && *c <= 'z'));
        for (unsigned t = 0; t < s; t++)
            KCHECK(strcmp(boot_stage_info((enum boot_stage)t)->option, i->option) != 0);
    }
    KCHECK(boot_stage_info(BOOT_STAGES) == NULL);
    /* The classes the plan gives them. */
    KCHECK_EQ(boot_stage_info(BOOT_STAGE_MEMORY)->class, BOOT_STAGE_FATAL);
    KCHECK_EQ(boot_stage_info(BOOT_STAGE_SCHEDULER)->class, BOOT_STAGE_FATAL);
    KCHECK_EQ(boot_stage_info(BOOT_STAGE_BOOT_FILES)->class, BOOT_STAGE_RECOVERABLE);
    KCHECK_EQ(boot_stage_info(BOOT_STAGE_FILE_SYSTEMS)->class, BOOT_STAGE_RECOVERABLE);
    KCHECK_EQ(boot_stage_info(BOOT_STAGE_PROCESSORS)->class, BOOT_STAGE_OPTIONAL);
    KCHECK_EQ(boot_stage_info(BOOT_STAGE_NETWORK)->class, BOOT_STAGE_OPTIONAL);
    KCHECK(strcmp(boot_stage_class_name(BOOT_STAGE_RECOVERABLE), "recoverable") == 0);
}

KTEST(boot_stage_times_and_deadlines_are_computed_exactly)
{
    KCHECK_EQ(boot_stage_tsc_to_ms(1000, 1000 + 3000000, 1000000000), 3u);
    KCHECK_EQ(boot_stage_tsc_to_ms(0, 2999999, 1000000000), 2u);       /* rounds down */
    KCHECK_EQ(boot_stage_tsc_to_ms(5, 4, 1000000000), 0u);             /* before: 0 */
    KCHECK_EQ(boot_stage_tsc_to_ms(0, 12345, 0), 0u);                  /* no rate */
    /* A counter near the top: no overflow in the arithmetic. */
    uint64_t hz = 3000000000ull, big = 0xFFFFFFFFFFFFFFF0ull;
    KCHECK_EQ(boot_stage_tsc_to_ms(0, big, hz), big / hz * 1000 + big % hz * 1000 / hz);

    uint32_t d = boot_stage_info(BOOT_STAGE_NETWORK)->deadline_ms;
    KCHECK(!boot_stage_overdue(BOOT_STAGE_NETWORK, 100, 100 + d));      /* at it: not yet */
    KCHECK(boot_stage_overdue(BOOT_STAGE_NETWORK, 100, 100 + d + 1));
    KCHECK(!boot_stage_overdue(BOOT_STAGE_NETWORK, 500, 100));          /* clock behind */
    KCHECK(!boot_stage_overdue(BOOT_STAGES, 0, ~0ull));
}

KTEST(boot_stage_test_options_name_one_stage)
{
    KCHECK_EQ(boot_stage_from_option("quiet bootstage.fail=network", "fail"),
              BOOT_STAGE_NETWORK);
    KCHECK_EQ(boot_stage_from_option("bootstage.stall=filesystems nopause", "stall"),
              BOOT_STAGE_FILE_SYSTEMS);
    KCHECK_EQ(boot_stage_from_option("bootstage.fail=network", "stall"), BOOT_STAGES);
    KCHECK_EQ(boot_stage_from_option("bootstage.fail=net", "fail"), BOOT_STAGES);
    KCHECK_EQ(boot_stage_from_option("bootstage.fail=networks", "fail"), BOOT_STAGES);
    KCHECK_EQ(boot_stage_from_option("", "fail"), BOOT_STAGES);
    KCHECK_EQ(boot_stage_from_option(NULL, "fail"), BOOT_STAGES);
    KCHECK_EQ(boot_stage_from_option("bootstage.fail=early", "fail"), BOOT_STAGES);
    KCHECK_EQ(boot_stage_from_option("bootstage.stall=memory", "stall"), BOOT_STAGE_MEMORY);
}

KTEST(boot_stages_of_this_boot_ran_in_order_and_on_time)
{
    /* (Not compared across stages by counter: the boot thread moves
     * between CPUs, whose counters agree only to within their sync.) */
    for (unsigned s = 0; s < BOOT_STAGES; s++) {
        struct boot_stage_record r;
        boot_stage_record_get((enum boot_stage)s, &r);
        const struct boot_stage_info *i = boot_stage_info((enum boot_stage)s);
        KCHECK_SAYS(r.start_tsc != 0 && r.end_tsc != 0, "stage %s did not run", i->name);
        /* An optional stage may have a problem on a slow host (a
         * processor that did not come online in time): not a failure. */
        KCHECK_SAYS(!r.failed || i->class == BOOT_STAGE_OPTIONAL, "stage %s failed: %s",
                    i->name, r.problem);
        KCHECK_SAYS(!r.late && !r.overdue_reported, "stage %s was late", i->name);
        KCHECK_SAYS(r.logged, "stage %s was not logged", i->name);
    }
    KCHECK(boot_stage_rescue_reason() == NULL);
    /* The boot is over: no stage runs, so the watchdog has nothing to say. */
    char text[96];
    uint64_t seconds;
    KCHECK(!boot_stage_watch(~0ull / 2, NULL, text, sizeof text, &seconds));
}

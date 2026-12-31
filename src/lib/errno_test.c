/*
 * errno_test.c - every error code has a name and a plain explanation
 * (lib/errno.h, G8c; docs/AI.md 3.1): what an agent passes on to its
 * person instead of a number. The host check (tests/host/lib_test.c)
 * reads the codes out of abi/errno.h itself; this one checks every
 * number up to 200 in the kernel's own build: a number with a name has
 * an explanation, and the other way round.
 */
#include "test/ktest.h"
#include "lib/errno.h"
#include "lib/string.h"

KTEST(errno_every_code_is_named_and_explained)
{
    const char *unknown_name = error_name(100000), *unknown_why = error_explain(100000);
    unsigned named = 0, mismatched = 0;
    for (int code = 1; code <= 200; code++) {
        bool has_name = strcmp(error_name(-code), unknown_name) != 0;
        bool has_why = strcmp(error_explain(-code), unknown_why) != 0;
        if (has_name != has_why)
            mismatched++;
        if (has_name) {
            named++;
            const char *why = error_explain(code);
            KCHECK(strcmp(why, error_explain(-code)) == 0);   /* either sign */
            KCHECK(strlen(why) > 10 && why[strlen(why) - 1] == '.');
        }
    }
    KCHECK_EQ(mismatched, 0);
    KCHECK(named >= 60);
    KCHECK_STR_EQ(error_explain(0), "It worked.");
    KCHECK(strstr(error_explain(-EACCES), "grants") != NULL);   /* agents are told */
    KCHECK(strstr(error_explain(EUNTRUSTED), "security allow") != NULL);
    KCHECK(strstr(error_explain(ENOTREADY), "random generator") != NULL);   /* K470 */
    KCHECK(strstr(error_explain(ESHUTTINGDOWN), "shutting down") != NULL);  /* K1106 */
    KCHECK_STR_EQ(error_name(-ESHUTTINGDOWN), "the computer is shutting down");
}

/*
 * version_text_test.c - the three lines of the login screen's corner
 * (lib/version_text.c), exactly as they are drawn; and the kernel's own
 * stamp, which fills them, present.
 */
#include "lib/version_text.h"
#include "lib/string.h"
#include "boot/build_info.h"
#include "test/ktest.h"

#define DOT "\xC2\xB7"

KTEST(version_text_lines_as_the_login_screen_shows_them)
{
    char lines[VERSION_TEXT_LINES][VERSION_TEXT_MAX];
    struct version_facts f = { "Helium-608", "15b621f", "2026-12-10 14:18 UTC", 2 };
    version_text(&f, DOT, lines);
    KCHECK_EQ(strcmp(lines[0], "Kovalen  " DOT "  Release"), 0);
    KCHECK_EQ(strcmp(lines[1], "Kernel Helium-608"), 0);
    KCHECK_EQ(strcmp(lines[2], "Build 15b621f  " DOT "  10 Dec 2026, 14:18 UTC"), 0);

    /* A development build of uncommitted work, with the plain dash. */
    f = (struct version_facts){ "Helium-609", "15b621f+", "2026-01-05 09:07 UTC", 1 };
    version_text(&f, "-", lines);
    KCHECK_EQ(strcmp(lines[0], "Kovalen  -  Development"), 0);
    KCHECK_EQ(strcmp(lines[2], "Build 15b621f+  -  5 Jan 2026, 09:07 UTC"), 0);

    /* An older kernel that reports no commit and no policy. */
    f = (struct version_facts){ "Helium-500", "", "2026-11-01 10:00 UTC", 0 };
    version_text(&f, DOT, lines);
    KCHECK_EQ(strcmp(lines[0], "Kovalen"), 0);
    KCHECK_EQ(strcmp(lines[2], "Build 1 Nov 2026, 10:00 UTC"), 0);

    /* Nothing known: never blank, never "(null)". */
    f = (struct version_facts){ NULL, NULL, NULL, 0 };
    version_text(&f, DOT, lines);
    KCHECK_EQ(strcmp(lines[1], "Kernel"), 0);
    KCHECK_EQ(strcmp(lines[2], "Build unknown"), 0);

    /* A date in another shape is kept as it is. */
    char date[40];
    version_text_date("unknown", date, sizeof date);
    KCHECK_EQ(strcmp(date, "unknown"), 0);
    version_text_date("2026-13-01 10:00 UTC", date, sizeof date);
    KCHECK_EQ(strcmp(date, "2026-13-01 10:00 UTC"), 0);

    /* The kernel built by the makefile carries its stamp. */
    KCHECK(strncmp(kovalen_kernel_name, "Helium-", 7) == 0);
    KCHECK(strcmp(kovalen_build_date, "unknown") != 0);
    KCHECK(strlen(kovalen_build_commit) >= 7);
}

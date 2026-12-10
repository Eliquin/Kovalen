/*
 * version_text.h - which Kovalen this is, in three short lines, the way
 * the login and lock screens show it in their bottom right corner (and
 * Settings > About):
 *
 *     Kovalen · Release
 *     Kernel Helium-608
 *     Build 15b621f · 10 Dec 2026, 14:18 UTC
 *
 * Shared by the kernel (its test) and the user library (the programs
 * that draw it), so the text is checked where it is made.
 */
#ifndef LIB_VERSION_TEXT_H
#define LIB_VERSION_TEXT_H

#define VERSION_TEXT_LINES 3
#define VERSION_TEXT_MAX   64

/* What the kernel says about its build (struct hwinfo_system). */
struct version_facts {
    const char *kernel_name;    /* "Helium-608"                             */
    const char *commit;         /* "15b621f", "15b621f+" (uncommitted), ""  */
    const char *build_date;     /* "2026-12-10 14:18 UTC"                   */
    unsigned    policy_built;   /* HWINFO_BOOT_POLICY_*: 2 release,
                                 * 1 development, 0 not reported           */
};

/* The three lines into lines[]. `dot` separates the parts: the middle
 * dot ("\xC2\xB7") where the font has it, else "-". A missing fact
 * (an older kernel) leaves its part out, never a blank or "(null)". */
void version_text(const struct version_facts *facts, const char *dot,
                  char lines[VERSION_TEXT_LINES][VERSION_TEXT_MAX]);

/* "2026-12-10 14:18 UTC" -> "10 Dec 2026, 14:18 UTC"; anything else is
 * copied as it is. */
void version_text_date(const char *build_date, char *out, unsigned long size);

#endif

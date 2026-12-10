/*
 * version_text.c - see version_text.h.
 */
#include "lib/version_text.h"
#include <stdbool.h>
#include "lib/format.h"
#include "lib/string.h"

static bool digits(const char *s, int n)
{
    for (int i = 0; i < n; i++)
        if (s[i] < '0' || s[i] > '9')
            return false;
    return true;
}

void version_text_date(const char *date, char *out, unsigned long size)
{
    static const char *const months[12] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                            "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
    if (date == NULL)
        date = "";
    /* "YYYY-MM-DD HH:MM" and whatever follows (" UTC"). */
    if (strlen(date) >= 16 && digits(date, 4) && date[4] == '-' && digits(date + 5, 2) &&
        date[7] == '-' && digits(date + 8, 2) && date[10] == ' ' && digits(date + 11, 2) &&
        date[13] == ':' && digits(date + 14, 2)) {
        int month = (date[5] - '0') * 10 + (date[6] - '0');
        int day = (date[8] - '0') * 10 + (date[9] - '0');
        if (month >= 1 && month <= 12 && day >= 1 && day <= 31) {
            ksnprintf(out, size, "%d %s %.4s, %.5s%s", day, months[month - 1], date,
                      date + 11, date + 16);
            return;
        }
    }
    strlcpy(out, date, size);
}

void version_text(const struct version_facts *f, const char *dot,
                  char lines[VERSION_TEXT_LINES][VERSION_TEXT_MAX])
{
    const char *kind = f->policy_built == 2 ? "Release"
                     : f->policy_built == 1 ? "Development" : NULL;
    if (kind != NULL)
        ksnprintf(lines[0], VERSION_TEXT_MAX, "Kovalen  %s  %s", dot, kind);
    else
        strlcpy(lines[0], "Kovalen", VERSION_TEXT_MAX);

    const char *name = f->kernel_name != NULL ? f->kernel_name : "";
    if (name[0] != '\0')
        ksnprintf(lines[1], VERSION_TEXT_MAX, "Kernel %s", name);
    else
        strlcpy(lines[1], "Kernel", VERSION_TEXT_MAX);

    char date[40];
    version_text_date(f->build_date, date, sizeof date);
    const char *commit = f->commit != NULL ? f->commit : "";
    if (commit[0] != '\0' && date[0] != '\0')
        ksnprintf(lines[2], VERSION_TEXT_MAX, "Build %s  %s  %s", commit, dot, date);
    else if (commit[0] != '\0' || date[0] != '\0')
        ksnprintf(lines[2], VERSION_TEXT_MAX, "Build %s", commit[0] ? commit : date);
    else
        strlcpy(lines[2], "Build unknown", VERSION_TEXT_MAX);
}

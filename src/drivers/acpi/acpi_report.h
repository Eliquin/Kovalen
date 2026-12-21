/*
 * drivers/acpi/acpi_report.h - what the firmware's AML interpreter (ACPICA,
 * aml.h) knows, as text for a person: root's `acpi` (the kernel shell's,
 * and the program's through SYS_STATS STATS_ACPI_REPORT, G8d stage 4).
 * Everything here only reads: eval runs one method of a fixed read-only
 * list (aml.h, acpi_aml_eval_safe), backlight reads registers through an
 * uncached read-only mapping.
 *
 *   ACPI_REPORT_SUMMARY    the interpreter: running or why not, the counts,
 *                          the EC, the SCI
 *   ACPI_REPORT_TREE       the namespace below `path` ("" all of it)
 *   ACPI_REPORT_DEVICES    battery, charger, lid, buttons, EC, fans,
 *                          thermal zones and backlight, with their paths
 *   ACPI_REPORT_EVAL       one read-only method at `path`
 *   ACPI_REPORT_EVENTS     the firmware's recent notifications
 *   ACPI_REPORT_BACKLIGHT  how the screen's brightness could be set (K198)
 */
#ifndef DRIVERS_ACPI_ACPI_REPORT_H
#define DRIVERS_ACPI_ACPI_REPORT_H

#include <stddef.h>
#include "abi/stats.h"

enum acpi_report_part {
    ACPI_REPORT_SUMMARY   = STATS_ACPI_SUMMARY,
    ACPI_REPORT_TREE      = STATS_ACPI_TREE,
    ACPI_REPORT_DEVICES   = STATS_ACPI_DEVICES,
    ACPI_REPORT_EVAL      = STATS_ACPI_EVAL,
    ACPI_REPORT_EVENTS    = STATS_ACPI_EVENTS,
    ACPI_REPORT_BACKLIGHT = STATS_ACPI_BACKLIGHT,
};

#define ACPI_REPORT_MAX STATS_ACPI_REPORT_MAX     /* bytes: far above any real tree */

/* The part's text in *text (kmalloc'ed, '\0'-ended; the caller kfrees it)
 * and its length. `path`: TREE and EVAL need one (TREE "" for all), the
 * others take NULL or "". 0; -EINVAL a bad part or path; -ENOMEM (the text
 * would be longer than ACPI_REPORT_MAX, or no memory). Sleeps. */
int acpi_report(enum acpi_report_part part, const char *path, char **text, size_t *length);

#endif

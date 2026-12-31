/*
 * recover_cmds.h - `recover [--partial] SOURCE DEST` (root: copy a file or
 * a folder tree onto another disk, checked and resumable) and `du [FOLDER]`.
 */
#ifndef SHELL_RECOVER_CMDS_H
#define SHELL_RECOVER_CMDS_H

#include <stdbool.h>
#include <stddef.h>

void cmd_recover(const char *args);
void cmd_du(const char *args);

/* Tests only: failures on purpose, for what a test can't make happen at
 * the right moment otherwise. NULL: none (the normal state). */
struct recover_faults {
    unsigned fail_allocation;           /* the n-th allocation of a folder walk
                                         * (1 = the first) fails; 0: none   */
    int      replace_error;             /* putting a checked copy in place
                                         * (its name, or over an older copy)
                                         * fails with this                  */
    int      report_error;              /* saving the report fails with this */
    int      relink_error;              /* making a link again (one in DEST
                                         * pointed elsewhere) fails with this */
    void   (*before_file)(const char *from);   /* before each file is looked
                                                 * at (and copied)          */
};
void recover_test_faults(const struct recover_faults *faults);
/* Off again, for the test runner (src/test/ktest_knobs.c); true if it was on. */
bool recover_test_faults_disarm(void);
/* Tests only: the most bytes a report held since recover_test_faults()
 * (never more than its buffer). */
size_t recover_test_report_used(void);

#endif

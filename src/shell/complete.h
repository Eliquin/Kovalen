/*
 * complete.h - Tab completion for the shell's command line.
 *
 * The line editor (lib/line_edit.c) finds the word before the cursor and
 * asks this what could go there; this knows what the SHELL means by each
 * word:
 *
 *     ec<Tab>             a command name                  -> echo
 *     sudo for<Tab>       the command after sudo          -> format
 *     run gre<Tab>        a program (programs.h)          -> greet
 *     cat do<Tab>         a file or folder in the
 *                         working directory               -> docs/
 *     cat /disk/do<Tab>   ... or in any folder            -> /disk/docs/
 *     cd d<Tab>           folders only (cd, rmdir)
 *
 * Folders are read as the shell's account, like `ls` would: a folder it
 * may not read offers nothing.
 */
#ifndef SHELL_COMPLETE_H
#define SHELL_COMPLETE_H

#include <stddef.h>
#include <stdbool.h>
#include "lib/line_edit.h"

/* The line_edit_io.complete callback (context unused). */
void shell_complete(struct line_completion *c, const char *line, size_t word_start,
                    void *context);

/* The command table, for completion (shell.c). */
size_t      shell_command_count(void);
const char *shell_command_name(size_t index);
/* Is it shown to this account? Root-only commands are hidden from others
 * (in `help` and Tab); the kernel refuses them to others regardless. In
 * the rescue console, commands that need the services are hidden too. */
bool        shell_command_shown(size_t index, bool root);
/* Tests only: as if the rescue console were open (1) or not (0); -1: as
 * it is (session_rescue_active). */
void        shell_test_rescue(int rescue);
/* Off again, for the test runner (src/test/ktest_knobs.c); true if it was on. */
bool        shell_test_rescue_disarm(void);

/* The `help` text for `topic` ("" or NULL: everything by category; a
 * category key; a command name) as root or not, into `text`. 0, or
 * -ENOENT: no such category or command (or not shown to this account). */
int         shell_help_text(char *text, size_t size, bool root, const char *topic);

#endif

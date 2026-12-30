/*
 * split.h - the rescue console's line splitter: one typed line into its
 * words (split.c). Pure code - no kernel call, no allocation - so the
 * host fuzzer (tools/fuzz/kosh/fuzz_shell_split.c, K71) runs exactly
 * what the console runs.
 */
#ifndef SHELL_SPLIT_H
#define SHELL_SPLIT_H

#include <stdbool.h>

/* Split `line` in place into words separated by spaces or tabs; 'single'
 * and "double quotes" and \ keep spaces inside one word (the rules are
 * in split.c, kosh's without variables). Returns the number of words,
 * or -1 if there are more than `max` or a quote isn't closed.
 * The one difference from kosh: a lone \ at the very end of the line
 * is kept as a \ (K655's choice, jobs_test.c), where kosh refuses the
 * line; the fuzzer checks every other line against kosh. */
int  shell_split(char *line, const char **words, int max);
/* The same, and *last_plain (if not NULL) says whether the last word had
 * no quote and no \ in it (false when there are no words or on -1); a
 * lone \ ending the line stands for itself and leaves it plain. */
int  shell_split_plain(char *line, const char **words, int max, bool *last_plain);

#endif

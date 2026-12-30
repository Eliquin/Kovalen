/*
 * split.c - the rescue console's line splitter (split.h). It was in
 * common.c; it lives on its own so the host fuzzer builds exactly this
 * file (tools/fuzz/kosh/fuzz_shell_split.c, K71), and it calls nothing
 * of the kernel's.
 */
#include <stddef.h>
#include "shell/split.h"

/*
 * The words are written back over the line (a word is never longer than
 * what was typed for it), so `words` point into `line`. The rules are
 * kosh's (user/programs/kosh/parse.h) without its variables and
 * operators, so a line means the same in both shells (but for a lone \
 * at the very end, kept here, refused by kosh: split.h):
 *   'text'   exactly as written
 *   "text"   \" and \\ stand for " and \, everything else as written
 *   \c       outside quotes: the character c itself (a space, a quote)
 * and quoted and plain parts next to each other are one word:
 * --out="/disk/My files/a.txt" is the one word --out=/disk/My files/a.txt.
 * (Before K655 only a whole word in "double quotes" was kept together:
 * 'single quotes', a quote inside a word and \ were taken as typed.)
 */
int shell_split(char *line, const char **words, int max)
{
    return shell_split_plain(line, words, max, NULL);
}

/*
 * shell_split, and also says whether the last word was typed plainly (no
 * quote and no \ in it): `run` takes a last word "&" as the background
 * only then, so "&", '&', \& and a\ & (the one word "a &") stay arguments.
 */
int shell_split_plain(char *line, const char **words, int max, bool *last_plain)
{
    int count = 0;
    char *r = line, *w = line;
    bool plain = true;
    if (last_plain != NULL)
        *last_plain = false;
    for (;;) {
        while (*r == ' ' || *r == '\t')
            r++;
        if (*r == '\0') {
            if (last_plain != NULL)
                *last_plain = count > 0 && plain;
            return count;
        }
        if (count == max)
            return -1;
        words[count++] = w;
        plain = true;
        while (*r != '\0' && *r != ' ' && *r != '\t') {
            if (*r == '\'' || *r == '"' || (*r == '\\' && r[1] != '\0'))
                plain = false;
            if (*r == '\'') {
                r++;
                while (*r != '\0' && *r != '\'')
                    *w++ = *r++;
                if (*r != '\'')
                    return -1;          /* the quote ' is not closed */
                r++;
            } else if (*r == '"') {
                r++;
                while (*r != '\0' && *r != '"') {
                    if (*r == '\\' && (r[1] == '"' || r[1] == '\\'))
                        r++;
                    *w++ = *r++;
                }
                if (*r != '"')
                    return -1;          /* the quote " is not closed */
                r++;
            } else if (*r == '\\' && r[1] != '\0') {
                r++;
                *w++ = *r++;
            } else {
                *w++ = *r++;
            }
        }
        /* End the word: `w` is at most `r` (nothing written is longer
         * than what was read), so the '\0' lands on a byte already read -
         * the separator, or the line's own '\0'. */
        bool last = *r == '\0';
        *w++ = '\0';
        if (last) {
            if (last_plain != NULL)
                *last_plain = plain;
            return count;
        }
        r++;
    }
}

/*
 * safe_name.h - a name from a disk or a program made safe to print on a
 * terminal (audit 13).
 *
 * A file name on ext4 may hold any byte but '/' and NUL: ESC, BEL, form
 * feed, the C1 controls. Printed raw, such a name is a terminal command -
 * it can clear the console and draw a fake password prompt, or set the
 * Terminal's title and working folder (OSC 0, OSC 7). safe_name copies
 * `in` to `out` with every such byte written as text instead:
 *
 *   control bytes 0x00-0x1F and 0x7F    \xHH
 *   the C1 controls U+0080-U+009F       \u0080 .. \u009F (UTF-8 C2 80..C2 9F)
 *   a byte that is not valid UTF-8      \xHH (an 8-bit terminal reads
 *                                       0x80-0x9F as C1 controls)
 *   a backslash                         \\  (so the escapes can't be faked)
 *
 * Valid UTF-8 (other than C1) is kept as it is, so names in other
 * languages read normally. Used by the console's `ls` (shell/files.c) and
 * /bin/ls (user/commands/ls.c); host-tested (tests/host/lib_test.c).
 */
#ifndef LIB_SAFE_NAME_H
#define LIB_SAFE_NAME_H

#include <stddef.h>
#include <stdbool.h>
#include <stdarg.h>
#include "lib/format.h"

/* The most `out` needs for an input of `length` bytes, the '\0' included
 * (every byte may become a 4-byte \xHH; a C1 pair becomes 6 bytes). */
#define SAFE_NAME_SIZE(length) ((length) * 4 + 1)

/*
 * Write `in` made safe into `out` (`size` bytes, at least 1). Always
 * '\0'-terminated. An escape is never cut in half: when `out` is too
 * small, it ends before the escape that doesn't fit. Returns the length
 * written (without the '\0').
 */
size_t safe_name(const char *in, char *out, size_t size);

/*
 * The same rule in place, for text that must not grow (a security log
 * event's fixed fields; review r3, finding 11): every control byte, every
 * C1 control written in UTF-8 (both of its bytes) and every byte that is
 * not valid UTF-8 (an 8-bit terminal reads 0x80-0x9F as C1) becomes '?'.
 * Valid UTF-8 other than C1 is kept; the length never changes.
 */
void safe_text_in_place(char *text);

/*
 * A MESSAGE made safe for the terminal (audit 16, L3; K1445): the same
 * escapes as safe_name, except that line breaks, carriage returns and
 * tabs stay (a message's own layout) and a backslash is kept single (a
 * message is read, not typed back). The commands' output and error lines
 * (user/lib/command.c) and kosh's messages go through it, so a hostile
 * name inside any of them reaches the terminal as text.
 */
size_t safe_text(const char *in, char *out, size_t size);

/*
 * A message FORMATTED and made safe in one step (review of K1430, L1):
 * the format's own text as safe_text (its line breaks, carriage returns
 * and tabs stay - the command's layout), but every %s and %c argument -
 * a name from a disk, a label, a job's text - with EVERY control byte
 * escaped, \r, \n and \t too, so a name can't return to the start of
 * the line and overwrite it, or forge extra lines. Backslashes stay
 * single, as in safe_text. Cut at `size` (never half an escape, nothing
 * after a cut); returns the length written, '\0'-terminated.
 */
size_t safe_vformat(char *out, size_t size, const char *format, va_list args);
size_t safe_format(char *out, size_t size, const char *format, ...) KPRINTF_FORMAT(3, 4);

/* Would safe_name leave `in` as it is (no control byte, no C1 control,
 * valid UTF-8)? Backslashes count as plain. */
bool safe_name_is_plain(const char *in);

#endif

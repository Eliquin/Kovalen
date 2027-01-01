/*
 * keys.c - what one key press types into a field of the login, lock and
 * secure screens (main.c's name and password fields, secure.c's sign-in
 * field and root's password prompt).
 *
 * WHY ONE PLACE: these three fields take passwords, and a password must
 * type the same characters here as in Settings, where it was set. Settings
 * and every other window type through kui, which counts only the LEFT Alt
 * as Alt (kui/run/kovalen.c kui_modifiers, desktop/dialogs.c: "right Alt
 * stays AltGr", TK3c). The screens used to drop any key with MOD_ALT, which
 * includes the right Alt key - so on a German, French or Spanish layout
 * '@', '{', '[', '\\', '|', '~' and '€' (AltGr characters) reached a
 * password field as nothing, and a password set in Settings with one of
 * them could never unlock the screen (audit 16, R2-1). Having all three
 * screens call this one function keeps them from drifting apart again.
 *
 * THE RULES are kui's, so a field here and a kui field agree key for key:
 *   - Ctrl or LEFT Alt held: a shortcut, nothing is typed. The kernel's
 *     keymap (src/input/keymap.c) gives such keys their plain character,
 *     never an AltGr one.
 *   - Right Alt is not a shortcut here. On a layout with AltGr the kernel
 *     already gave the AltGr character; on one without (us, uk) it gave
 *     the plain one, and kui types that too.
 *   - A dead accent that didn't combine (German ^ then x) comes in the
 *     event's `accent`, to be typed BEFORE the character, as kui does and
 *     as Windows does: "^x".
 *   - Control characters (below 0x20, and DEL) are never typed.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "abi/input.h"   /* pure: the same file builds in the host test */
#include "login.h"

/* Typed at all? (not a control character, not a surrogate or beyond
 * Unicode: the field stores UTF-8 and a bad code point has none). */
static bool typable(uint32_t c)
{
    return c >= 0x20 && c != 0x7F && !(c >= 0x80 && c < 0xA0) &&
           !(c >= 0xD800 && c <= 0xDFFF) && c <= 0x10FFFF;
}

size_t login_key_text(const struct input_event *e, uint32_t out[LOGIN_KEY_TEXT_MAX])
{
    if (e == NULL || e->action == KEY_ACTION_RELEASE)
        return 0;
    if (e->modifiers & (MOD_CTRL | MOD_LEFT_ALT))
        return 0;                       /* a shortcut: kui types nothing either */
    size_t n = 0;
    if (typable(e->accent))
        out[n++] = e->accent;
    if (typable(e->codepoint))
        out[n++] = e->codepoint;
    return n;
}

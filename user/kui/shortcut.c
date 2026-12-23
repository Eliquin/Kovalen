/*
 * shortcut.c - Kovalen UI's window shortcuts and the menus' access keys
 * (kui.h "TK3c").
 *
 * A shortcut is KUI_SHORTCUT(modifiers, key): Ctrl+L, F5, Delete. Its
 * name is the one people read in a menu ("Ctrl+Shift+S") and the one a
 * layout file writes (shortcut="Ctrl+L"); kui_shortcut_parse reads the
 * same words back, in any case.
 *
 * An access key is the letter of a menu title or item that a key picks:
 * Alt+F opens "&File", S in an open menu picks "&Save". The owner chose
 * Windows' way (TK3c): the program marks the letter with '&' ("&&" is a
 * plain '&'); a label without a mark takes its first letter or digit.
 * The mark is taken out of the label that is shown and read, and the
 * letter is underlined only while Alt is held or the menus are used from
 * the keyboard (core.c, paint.c).
 */
#include "kui/internal.h"

static const char *const key_names[] = {
    [KUI_KEY_TAB] = "Tab", [KUI_KEY_ENTER] = "Enter", [KUI_KEY_SPACE] = "Space",
    [KUI_KEY_ESCAPE] = "Esc", [KUI_KEY_UP] = "Up", [KUI_KEY_DOWN] = "Down",
    [KUI_KEY_PAGE_UP] = "PageUp", [KUI_KEY_PAGE_DOWN] = "PageDown", [KUI_KEY_HOME] = "Home",
    [KUI_KEY_END] = "End", [KUI_KEY_LEFT] = "Left", [KUI_KEY_RIGHT] = "Right",
    [KUI_KEY_BACKSPACE] = "Backspace", [KUI_KEY_DELETE] = "Delete",
    [KUI_KEY_F1] = "F1", [KUI_KEY_F2] = "F2", [KUI_KEY_F3] = "F3", [KUI_KEY_F4] = "F4",
    [KUI_KEY_F5] = "F5", [KUI_KEY_F6] = "F6", [KUI_KEY_F7] = "F7", [KUI_KEY_F8] = "F8",
    [KUI_KEY_F9] = "F9", [KUI_KEY_F10] = "F10", [KUI_KEY_F11] = "F11", [KUI_KEY_F12] = "F12",
    [KUI_KEY_INSERT] = "Insert",                     /* 1.1 */
};
#define NAMED (sizeof key_names / sizeof key_names[0])
#define MODS  (KUI_MOD_SHIFT | KUI_MOD_CTRL | KUI_MOD_ALT)

bool kui__shortcut_valid(uint32_t shortcut)
{
    uint32_t mods = shortcut >> 16, key = shortcut & 0xFFFF;
    if ((mods & ~MODS) != 0)
        return false;
    if (key >= 'a' && key <= 'z')       /* a letter needs Ctrl or Alt: alone,
                                           it is typing */
        return (mods & (KUI_MOD_CTRL | KUI_MOD_ALT)) != 0;
    if (key == KUI_KEY_TAB || key == KUI_KEY_ESCAPE)
        return false;                   /* the toolkit's own: focus, closing */
    return key > 0 && key < NAMED && key_names[key] != NULL;
}

size_t kui_shortcut_name(uint32_t shortcut, char *out, size_t size)
{
    if (out == NULL || size < 32)
        return 0;
    out[0] = '\0';
    if (!kui__shortcut_valid(shortcut))
        return 0;
    uint32_t mods = shortcut >> 16, key = shortcut & 0xFFFF;
    char letter[2] = { (char)(key - 'a' + 'A'), '\0' };
    int n = snprintf(out, size, "%s%s%s%s", (mods & KUI_MOD_CTRL) ? "Ctrl+" : "",
                     (mods & KUI_MOD_ALT) ? "Alt+" : "", (mods & KUI_MOD_SHIFT) ? "Shift+" : "",
                     key >= 'a' && key <= 'z' ? letter : key_names[key]);
    return n > 0 && (size_t)n < size ? (size_t)n : 0;
}

static bool same_word(const char *a, size_t n, const char *word)
{
    size_t i = 0;
    for (; i < n && word[i] != '\0'; i++) {
        char c = a[i];
        if (c >= 'A' && c <= 'Z')
            c = (char)(c - 'A' + 'a');
        char w = word[i];
        if (w >= 'A' && w <= 'Z')
            w = (char)(w - 'A' + 'a');
        if (c != w)
            return false;
    }
    return i == n && word[i] == '\0';
}

bool kui_shortcut_parse(const char *text, size_t length, uint32_t *out)
{
    if (text == NULL || out == NULL || length == 0 || length > 40)
        return false;
    uint32_t mods = 0;
    size_t at = 0;
    for (;;) {
        size_t end = at;
        while (end < length && text[end] != '+')
            end++;
        if (end == at)
            return false;
        if (end == length) {            /* the key */
            uint32_t key = 0;
            if (end - at == 1 && ((text[at] >= 'a' && text[at] <= 'z') ||
                                  (text[at] >= 'A' && text[at] <= 'Z')))
                key = (uint32_t)(text[at] | 0x20);
            for (uint32_t k = 1; k < NAMED && key == 0; k++)
                if (key_names[k] != NULL && same_word(text + at, end - at, key_names[k]))
                    key = k;
            uint32_t s = KUI_SHORTCUT(mods, key);
            if (key == 0 || !kui__shortcut_valid(s))
                return false;
            *out = s;
            return true;
        }
        uint32_t m = same_word(text + at, end - at, "ctrl") ? KUI_MOD_CTRL
                   : same_word(text + at, end - at, "alt") ? KUI_MOD_ALT
                   : same_word(text + at, end - at, "shift") ? KUI_MOD_SHIFT : 0;
        if (m == 0 || (mods & m))
            return false;
        mods |= m;
        at = end + 1;
    }
}

static uint8_t key_of(char c)
{
    if (c >= 'A' && c <= 'Z')
        return (uint8_t)(c - 'A' + 'a');
    if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'))
        return (uint8_t)c;
    return 0;
}

uint32_t kui__access(char *text, uint32_t length, uint8_t *key, uint32_t *at)
{
    *key = 0;
    *at = 0;
    uint32_t out = 0;
    for (uint32_t i = 0; i < length; i++) {
        if (text[i] == '&' && i + 1 < length) {
            i++;                        /* "&&": a plain '&'; "&x": x marked */
            if (text[i] != '&' && *key == 0 && key_of(text[i]) != 0) {
                *key = key_of(text[i]);
                *at = out;
            }
        } else if (text[i] == '&') {
            continue;                   /* a mark with nothing after it */
        }
        text[out++] = text[i];
    }
    if (*key == 0)                      /* no mark: the first letter or digit */
        for (uint32_t i = 0; i < out; i++)
            if (key_of(text[i]) != 0) {
                *key = key_of(text[i]);
                *at = i;
                break;
            }
    return out;
}

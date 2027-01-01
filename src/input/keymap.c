/*
 * keymap.c - keyboard layouts.
 *
 * A key code names a physical key (abi/input.h). WHICH character it types
 * depends on the country the keyboard was made for: the key right of Tab
 * types q in the US, a in France. A layout is a table with, for each key,
 * up to four characters:
 *
 *   level 0   the key alone                    (q)
 *   level 1   with Shift                       (Q)
 *   level 2   with AltGr (the right Alt key)   (@ on a German keyboard)
 *   level 3   with Shift + AltGr
 *
 * Characters are Unicode "code points" (numbers): 'a' = 0x61, 'é' = 0xE9,
 * '€' = 0x20AC. The console turns them into UTF-8 bytes.
 *
 * DEAD KEYS
 * European layouts have accent keys that type nothing on their own: on a
 * French keyboard, ^ then e types ê. In the table such an entry is
 * DEAD(accent); compose() below knows which accented letters exist. If an
 * accent and a letter don't combine (^ then x), both are typed, like
 * Windows does. Accent then Space types the accent by itself.
 *
 * CAPS LOCK works like Shift, but only for keys whose Shift character is
 * the capital of the plain one (letters, including é/É style keys where
 * that is true). On a French keyboard é stays é with Caps Lock, because
 * its Shift character is 2, not É - again, as on Windows.
 *
 * The tables follow the Windows layouts of the same names, as VMware's
 * users will expect what their host does.
 *
 * POLISH AND ROMANIAN (K1449) are the "Programmers" layouts, the ones most
 * people there use: the US keyboard, with the national letters on AltGr
 * (Polish: AltGr+a ą, c ć, e ę, l ł, n ń, o ó, s ś, x ź, z ż, u €;
 * Romanian: AltGr+a ă, q â, i î, s ș, t ț - the comma-below letters, not
 * the cedilla ones), Shift+AltGr for the capitals. Caps Lock works on
 * those AltGr letters too, as on Windows. Windows' Polish (Programmers)
 * also makes ~ a dead key for the same letters; here ~ types ~ (AltGr is
 * the way in).
 */
#include "input/keymap.h"
#include "abi/input.h"
#include "lib/string.h"

#define DEAD_FLAG 0x40000000u
#define DEAD(c)   (DEAD_FLAG | (uint32_t)(c))
#define IS_DEAD(c) (((c) & DEAD_FLAG) != 0)

/* Accents (as their "spacing" characters, which is what a dead key types
 * when it is followed by Space). */
#define ACCENT_GRAVE       0x60    /* `  */
#define ACCENT_ACUTE       0xB4    /* ´  */
#define ACCENT_CIRCUMFLEX  0x5E    /* ^  */
#define ACCENT_TILDE       0x7E    /* ~  */
#define ACCENT_DIAERESIS   0xA8    /* ¨  */

#define EURO 0x20AC

struct keymap_entry {
    uint32_t level[4];
};

struct keymap {
    const char *name;
    const char *description;
    bool        altgr;              /* right Alt = AltGr                    */
    bool        caps_altgr;         /* Caps Lock shifts AltGr letters too   */
    uint32_t    keypad_decimal;     /* what keypad "." types with Num Lock  */
    struct keymap_entry keys[KEY_COUNT];   /* the media keys type nothing (K541) */
};

/* K(key, plain, shift, altgr, shift+altgr) */
#define K(k, a, b, c, d) [k] = { { (a), (b), (c), (d) } }
/* A letter: lower case, upper case. */
#define L(k, ch) [k] = { { (ch), (ch) - 'a' + 'A', 0, 0 } }

/* The 26 letters in their US positions; layouts that move letters
 * override the moved keys after this (a later initializer wins). */
#define US_LETTERS                                                        \
    L(KEY_A, 'a'), L(KEY_B, 'b'), L(KEY_C, 'c'), L(KEY_D, 'd'),           \
    L(KEY_E, 'e'), L(KEY_F, 'f'), L(KEY_G, 'g'), L(KEY_H, 'h'),           \
    L(KEY_I, 'i'), L(KEY_J, 'j'), L(KEY_K, 'k'), L(KEY_L, 'l'),           \
    L(KEY_M, 'm'), L(KEY_N, 'n'), L(KEY_O, 'o'), L(KEY_P, 'p'),           \
    L(KEY_Q, 'q'), L(KEY_R, 'r'), L(KEY_S, 's'), L(KEY_T, 't'),           \
    L(KEY_U, 'u'), L(KEY_V, 'v'), L(KEY_W, 'w'), L(KEY_X, 'x'),           \
    L(KEY_Y, 'y'), L(KEY_Z, 'z'),                                         \
    K(KEY_SPACE, ' ', ' ', ' ', ' ')

/* GCC warns when a later designated initializer replaces an earlier one;
 * here that is exactly the point (start from US, change some keys). */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Woverride-init"

static const struct keymap layouts[] = {
    /* ---------------------------------------------------------- US -- */
    {
        .name = "us", .description = "English (United States)",
        .altgr = false, .keypad_decimal = '.',
        .keys = {
            US_LETTERS,
            K(KEY_1, '1', '!', 0, 0), K(KEY_2, '2', '@', 0, 0),
            K(KEY_3, '3', '#', 0, 0), K(KEY_4, '4', '$', 0, 0),
            K(KEY_5, '5', '%', 0, 0), K(KEY_6, '6', '^', 0, 0),
            K(KEY_7, '7', '&', 0, 0), K(KEY_8, '8', '*', 0, 0),
            K(KEY_9, '9', '(', 0, 0), K(KEY_0, '0', ')', 0, 0),
            K(KEY_MINUS, '-', '_', 0, 0), K(KEY_EQUAL, '=', '+', 0, 0),
            K(KEY_LEFT_BRACKET, '[', '{', 0, 0),
            K(KEY_RIGHT_BRACKET, ']', '}', 0, 0),
            K(KEY_BACKSLASH, '\\', '|', 0, 0),
            K(KEY_SEMICOLON, ';', ':', 0, 0),
            K(KEY_APOSTROPHE, '\'', '"', 0, 0),
            K(KEY_GRAVE, '`', '~', 0, 0),
            K(KEY_COMMA, ',', '<', 0, 0), K(KEY_PERIOD, '.', '>', 0, 0),
            K(KEY_SLASH, '/', '?', 0, 0),
            K(KEY_102ND, '\\', '|', 0, 0),
        },
    },
    /* ---------------------------------------------------------- UK -- */
    {
        .name = "uk", .description = "English (United Kingdom)",
        .altgr = true, .keypad_decimal = '.',
        .keys = {
            US_LETTERS,
            K(KEY_A, 'a', 'A', 0xE1, 0xC1), K(KEY_E, 'e', 'E', 0xE9, 0xC9),
            K(KEY_I, 'i', 'I', 0xED, 0xCD), K(KEY_O, 'o', 'O', 0xF3, 0xD3),
            K(KEY_U, 'u', 'U', 0xFA, 0xDA),
            K(KEY_1, '1', '!', 0, 0), K(KEY_2, '2', '"', 0, 0),
            K(KEY_3, '3', 0xA3, 0, 0), K(KEY_4, '4', '$', EURO, 0),
            K(KEY_5, '5', '%', 0, 0), K(KEY_6, '6', '^', 0, 0),
            K(KEY_7, '7', '&', 0, 0), K(KEY_8, '8', '*', 0, 0),
            K(KEY_9, '9', '(', 0, 0), K(KEY_0, '0', ')', 0, 0),
            K(KEY_MINUS, '-', '_', 0, 0), K(KEY_EQUAL, '=', '+', 0, 0),
            K(KEY_LEFT_BRACKET, '[', '{', 0, 0),
            K(KEY_RIGHT_BRACKET, ']', '}', 0, 0),
            K(KEY_BACKSLASH, '#', '~', 0, 0),
            K(KEY_SEMICOLON, ';', ':', 0, 0),
            K(KEY_APOSTROPHE, '\'', '@', 0, 0),
            K(KEY_GRAVE, '`', 0xAC, 0xA6, 0),
            K(KEY_COMMA, ',', '<', 0, 0), K(KEY_PERIOD, '.', '>', 0, 0),
            K(KEY_SLASH, '/', '?', 0, 0),
            K(KEY_102ND, '\\', '|', 0, 0),
        },
    },
    /* ------------------------------------------------------ German -- */
    {
        .name = "de", .description = "German (QWERTZ)",
        .altgr = true, .keypad_decimal = ',',
        .keys = {
            US_LETTERS,
            L(KEY_Y, 'z'), L(KEY_Z, 'y'),
            K(KEY_Q, 'q', 'Q', '@', 0), K(KEY_E, 'e', 'E', EURO, 0),
            K(KEY_M, 'm', 'M', 0xB5, 0),
            K(KEY_GRAVE, DEAD(ACCENT_CIRCUMFLEX), 0xB0, 0, 0),
            K(KEY_1, '1', '!', 0, 0), K(KEY_2, '2', '"', 0xB2, 0),
            K(KEY_3, '3', 0xA7, 0xB3, 0), K(KEY_4, '4', '$', 0, 0),
            K(KEY_5, '5', '%', 0, 0), K(KEY_6, '6', '&', 0, 0),
            K(KEY_7, '7', '/', '{', 0), K(KEY_8, '8', '(', '[', 0),
            K(KEY_9, '9', ')', ']', 0), K(KEY_0, '0', '=', '}', 0),
            K(KEY_MINUS, 0xDF, '?', '\\', 0),
            K(KEY_EQUAL, DEAD(ACCENT_ACUTE), DEAD(ACCENT_GRAVE), 0, 0),
            K(KEY_LEFT_BRACKET, 0xFC, 0xDC, 0, 0),
            K(KEY_RIGHT_BRACKET, '+', '*', '~', 0),
            K(KEY_SEMICOLON, 0xF6, 0xD6, 0, 0),
            K(KEY_APOSTROPHE, 0xE4, 0xC4, 0, 0),
            K(KEY_BACKSLASH, '#', '\'', 0, 0),
            K(KEY_102ND, '<', '>', '|', 0),
            K(KEY_COMMA, ',', ';', 0, 0), K(KEY_PERIOD, '.', ':', 0, 0),
            K(KEY_SLASH, '-', '_', 0, 0),
        },
    },
    /* ------------------------------------------------------ French -- */
    {
        .name = "fr", .description = "French (AZERTY)",
        .altgr = true, .keypad_decimal = '.',
        .keys = {
            US_LETTERS,
            L(KEY_Q, 'a'), L(KEY_W, 'z'), L(KEY_A, 'q'), L(KEY_Z, 'w'),
            K(KEY_E, 'e', 'E', EURO, 0),
            L(KEY_SEMICOLON, 'm'),
            K(KEY_GRAVE, 0xB2, 0, 0, 0),
            K(KEY_1, '&', '1', 0, 0),
            K(KEY_2, 0xE9, '2', DEAD(ACCENT_TILDE), 0),
            K(KEY_3, '"', '3', '#', 0), K(KEY_4, '\'', '4', '{', 0),
            K(KEY_5, '(', '5', '[', 0), K(KEY_6, '-', '6', '|', 0),
            K(KEY_7, 0xE8, '7', DEAD(ACCENT_GRAVE), 0),
            K(KEY_8, '_', '8', '\\', 0), K(KEY_9, 0xE7, '9', '^', 0),
            K(KEY_0, 0xE0, '0', '@', 0),
            K(KEY_MINUS, ')', 0xB0, ']', 0), K(KEY_EQUAL, '=', '+', '}', 0),
            K(KEY_LEFT_BRACKET, DEAD(ACCENT_CIRCUMFLEX), DEAD(ACCENT_DIAERESIS), 0, 0),
            K(KEY_RIGHT_BRACKET, '$', 0xA3, 0xA4, 0),
            K(KEY_APOSTROPHE, 0xF9, '%', 0, 0),
            K(KEY_BACKSLASH, '*', 0xB5, 0, 0),
            K(KEY_102ND, '<', '>', 0, 0),
            K(KEY_M, ',', '?', 0, 0), K(KEY_COMMA, ';', '.', 0, 0),
            K(KEY_PERIOD, ':', '/', 0, 0), K(KEY_SLASH, '!', 0xA7, 0, 0),
        },
    },
    /* ----------------------------------------------------- Spanish -- */
    {
        .name = "es", .description = "Spanish (Spain)",
        .altgr = true, .keypad_decimal = '.',
        .keys = {
            US_LETTERS,
            K(KEY_E, 'e', 'E', EURO, 0),
            K(KEY_GRAVE, 0xBA, 0xAA, '\\', 0),
            K(KEY_1, '1', '!', '|', 0), K(KEY_2, '2', '"', '@', 0),
            K(KEY_3, '3', 0xB7, '#', 0), K(KEY_4, '4', '$', '~', 0),
            K(KEY_5, '5', '%', 0, 0), K(KEY_6, '6', '&', 0xAC, 0),
            K(KEY_7, '7', '/', 0, 0), K(KEY_8, '8', '(', 0, 0),
            K(KEY_9, '9', ')', 0, 0), K(KEY_0, '0', '=', 0, 0),
            K(KEY_MINUS, '\'', '?', 0, 0), K(KEY_EQUAL, 0xA1, 0xBF, 0, 0),
            K(KEY_LEFT_BRACKET, DEAD(ACCENT_GRAVE), DEAD(ACCENT_CIRCUMFLEX), '[', 0),
            K(KEY_RIGHT_BRACKET, '+', '*', ']', 0),
            K(KEY_SEMICOLON, 0xF1, 0xD1, 0, 0),
            K(KEY_APOSTROPHE, DEAD(ACCENT_ACUTE), DEAD(ACCENT_DIAERESIS), '{', 0),
            K(KEY_BACKSLASH, 0xE7, 0xC7, '}', 0),
            K(KEY_102ND, '<', '>', 0, 0),
            K(KEY_COMMA, ',', ';', 0, 0), K(KEY_PERIOD, '.', ':', 0, 0),
            K(KEY_SLASH, '-', '_', 0, 0),
        },
    },
    /* ---------------------------------------- Polish (Programmers) -- */
    {
        .name = "pl", .description = "Polish (Programmers)",
        .altgr = true, .caps_altgr = true, .keypad_decimal = ',',
        .keys = {
            US_LETTERS,
            K(KEY_A, 'a', 'A', 0x105, 0x104), K(KEY_C, 'c', 'C', 0x107, 0x106),
            K(KEY_E, 'e', 'E', 0x119, 0x118), K(KEY_L, 'l', 'L', 0x142, 0x141),
            K(KEY_N, 'n', 'N', 0x144, 0x143), K(KEY_O, 'o', 'O', 0xF3, 0xD3),
            K(KEY_S, 's', 'S', 0x15B, 0x15A), K(KEY_X, 'x', 'X', 0x17A, 0x179),
            K(KEY_Z, 'z', 'Z', 0x17C, 0x17B), K(KEY_U, 'u', 'U', EURO, 0),
            K(KEY_1, '1', '!', 0, 0), K(KEY_2, '2', '@', 0, 0),
            K(KEY_3, '3', '#', 0, 0), K(KEY_4, '4', '$', 0, 0),
            K(KEY_5, '5', '%', 0, 0), K(KEY_6, '6', '^', 0, 0),
            K(KEY_7, '7', '&', 0, 0), K(KEY_8, '8', '*', 0, 0),
            K(KEY_9, '9', '(', 0, 0), K(KEY_0, '0', ')', 0, 0),
            K(KEY_MINUS, '-', '_', 0, 0), K(KEY_EQUAL, '=', '+', 0, 0),
            K(KEY_LEFT_BRACKET, '[', '{', 0, 0),
            K(KEY_RIGHT_BRACKET, ']', '}', 0, 0),
            K(KEY_BACKSLASH, '\\', '|', 0, 0),
            K(KEY_SEMICOLON, ';', ':', 0, 0),
            K(KEY_APOSTROPHE, '\'', '"', 0, 0),
            K(KEY_GRAVE, '`', '~', 0, 0),
            K(KEY_COMMA, ',', '<', 0, 0), K(KEY_PERIOD, '.', '>', 0, 0),
            K(KEY_SLASH, '/', '?', 0, 0),
            K(KEY_102ND, '\\', '|', 0, 0),
        },
    },
    /* -------------------------------------- Romanian (Programmers) -- */
    {
        .name = "ro", .description = "Romanian (Programmers)",
        .altgr = true, .caps_altgr = true, .keypad_decimal = ',',
        .keys = {
            US_LETTERS,
            K(KEY_A, 'a', 'A', 0x103, 0x102), K(KEY_Q, 'q', 'Q', 0xE2, 0xC2),
            K(KEY_I, 'i', 'I', 0xEE, 0xCE), K(KEY_S, 's', 'S', 0x219, 0x218),
            K(KEY_T, 't', 'T', 0x21B, 0x21A),
            K(KEY_1, '1', '!', 0, 0), K(KEY_2, '2', '@', 0, 0),
            K(KEY_3, '3', '#', 0, 0), K(KEY_4, '4', '$', 0, 0),
            K(KEY_5, '5', '%', 0, 0), K(KEY_6, '6', '^', 0, 0),
            K(KEY_7, '7', '&', 0, 0), K(KEY_8, '8', '*', 0, 0),
            K(KEY_9, '9', '(', 0, 0), K(KEY_0, '0', ')', 0, 0),
            K(KEY_MINUS, '-', '_', 0, 0), K(KEY_EQUAL, '=', '+', 0, 0),
            K(KEY_LEFT_BRACKET, '[', '{', 0, 0),
            K(KEY_RIGHT_BRACKET, ']', '}', 0, 0),
            K(KEY_BACKSLASH, '\\', '|', 0, 0),
            K(KEY_SEMICOLON, ';', ':', 0, 0),
            K(KEY_APOSTROPHE, '\'', '"', 0, 0),
            K(KEY_GRAVE, '`', '~', 0, 0),
            K(KEY_COMMA, ',', '<', 0, 0), K(KEY_PERIOD, '.', '>', 0, 0),
            K(KEY_SLASH, '/', '?', 0, 0),
            K(KEY_102ND, '\\', '|', 0, 0),
        },
    },
};

#pragma GCC diagnostic pop

#define LAYOUT_COUNT (sizeof layouts / sizeof layouts[0])

size_t keymap_count(void)                       { return LAYOUT_COUNT; }
const struct keymap *keymap_at(size_t index)    { return index < LAYOUT_COUNT ? &layouts[index] : NULL; }
const struct keymap *keymap_default(void)       { return &layouts[0]; }
const char *keymap_name(const struct keymap *m) { return m->name; }
const char *keymap_description(const struct keymap *m) { return m->description; }
bool keymap_has_altgr(const struct keymap *m)   { return m->altgr; }
uint32_t keymap_keypad_decimal(const struct keymap *m) { return m->keypad_decimal; }

uint32_t keymap_level(const struct keymap *m, uint16_t key, unsigned level, bool *dead)
{
    if (dead != NULL)
        *dead = false;
    if (m == NULL || key >= KEY_COUNT || level > 3)
        return 0;
    uint32_t c = m->keys[key].level[level];
    if (IS_DEAD(c)) {
        if (dead != NULL)
            *dead = true;
        c &= ~DEAD_FLAG;
    }
    return c;
}

const struct keymap *keymap_find(const char *name)
{
    for (size_t i = 0; i < LAYOUT_COUNT; i++)
        if (strcmp(layouts[i].name, name) == 0)
            return &layouts[i];
    return NULL;
}

uint32_t keymap_upper(uint32_t c)
{
    if (c >= 'a' && c <= 'z')
        return c - 'a' + 'A';
    /* Latin-1: à..þ are À..Þ shifted by 0x20, except ÷ (0xF7). ß and ÿ
     * have no single-character capital in Latin-1. */
    if (c >= 0xE0 && c <= 0xFE && c != 0xF7)
        return c - 0x20;
    /* Latin Extended-A (K1449): pairs, the capital first - at even code
     * points in U+0100..0137 and U+014A..0177, at odd ones in
     * U+0139..0148 and U+0179..017E. (ı U+0131, ĸ U+0138, ŉ U+0149 and
     * ſ U+017F have no capital of their own here.) Romanian's ș ț:
     * U+0218..021B, the capital first. */
    if (((c >= 0x100 && c <= 0x137) || (c >= 0x14A && c <= 0x177) ||
         (c >= 0x218 && c <= 0x21B)) && (c & 1) && c != 0x131)
        return c - 1;
    if (((c >= 0x139 && c <= 0x148) || (c >= 0x179 && c <= 0x17E)) && !(c & 1))
        return c - 1;
    return c;
}

/* ------------------------------------------------------ dead keys -- */

struct accent_table {
    uint32_t    accent;
    const char *bases;              /* letters it combines with ...      */
    uint16_t    results[12];        /* ... and what each becomes         */
};

static const struct accent_table accents[] = {
    { ACCENT_GRAVE,      "aeiouAEIOU",
      { 0xE0, 0xE8, 0xEC, 0xF2, 0xF9, 0xC0, 0xC8, 0xCC, 0xD2, 0xD9 } },
    { ACCENT_ACUTE,      "aeiouyAEIOUY",
      { 0xE1, 0xE9, 0xED, 0xF3, 0xFA, 0xFD, 0xC1, 0xC9, 0xCD, 0xD3, 0xDA, 0xDD } },
    { ACCENT_CIRCUMFLEX, "aeiouAEIOU",
      { 0xE2, 0xEA, 0xEE, 0xF4, 0xFB, 0xC2, 0xCA, 0xCE, 0xD4, 0xDB } },
    { ACCENT_TILDE,      "anoANO",
      { 0xE3, 0xF1, 0xF5, 0xC3, 0xD1, 0xD5 } },
    { ACCENT_DIAERESIS,  "aeiouyAEIOUY",
      { 0xE4, 0xEB, 0xEF, 0xF6, 0xFC, 0xFF, 0xC4, 0xCB, 0xCF, 0xD6, 0xDC, 0x178 } },
};

/* The accented letter, or 0 if there is none. */
static uint32_t compose(uint32_t accent, uint32_t base)
{
    if (base >= 0x80)
        return 0;
    for (size_t i = 0; i < sizeof accents / sizeof accents[0]; i++) {
        if (accents[i].accent != accent)
            continue;
        for (size_t j = 0; accents[i].bases[j] != '\0'; j++)
            if ((uint32_t)(unsigned char)accents[i].bases[j] == base)
                return accents[i].results[j];
        return 0;
    }
    return 0;
}

/* ------------------------------------------------------ translation -- */

/* Keypad keys with Num Lock on: their character. */
static uint32_t keypad_character(const struct keymap *map, uint16_t key)
{
    switch (key) {
    case KEY_KP_0: return '0';
    case KEY_KP_1: return '1';
    case KEY_KP_2: return '2';
    case KEY_KP_3: return '3';
    case KEY_KP_4: return '4';
    case KEY_KP_5: return '5';
    case KEY_KP_6: return '6';
    case KEY_KP_7: return '7';
    case KEY_KP_8: return '8';
    case KEY_KP_9: return '9';
    case KEY_KP_PERIOD: return map->keypad_decimal;
    default: return 0;
    }
}

void keymap_translate(const struct keymap *map, struct keymap_state *state,
                      uint16_t key, uint32_t modifiers,
                      uint32_t *codepoint, uint32_t *accent)
{
    *codepoint = 0;
    *accent = 0;
    if (key >= KEY_COUNT)
        return;

    bool shift = (modifiers & MOD_SHIFT) != 0;

    /* The keypad. Its operators always type; its digits only with Num
     * Lock (and Shift temporarily reverses Num Lock, as on Windows).
     * Without, they are arrow keys etc. and type nothing. A pending dead
     * accent composes with none of them: typed before the character, or
     * forgotten by a key that types nothing (G8b L1, as below). */
    uint32_t kp = 0;
    switch (key) {
    case KEY_KP_SLASH: kp = '/'; break;
    case KEY_KP_STAR:  kp = '*'; break;
    case KEY_KP_MINUS: kp = '-'; break;
    case KEY_KP_PLUS:  kp = '+'; break;
    default:
        kp = keypad_character(map, key);
        if (kp != 0 && ((modifiers & MOD_NUM_LOCK) == 0 || shift)) {
            state->dead = 0;            /* a navigation key: types nothing */
            return;
        }
        break;
    }
    if (kp != 0) {
        *accent = state->dead;
        state->dead = 0;
        *codepoint = kp;
        return;
    }

    bool altgr = map->altgr && (modifiers & MOD_RIGHT_ALT) != 0;
    const uint32_t *levels = map->keys[key].level;
    uint32_t c;
    if (altgr) {
        /* Caps Lock acts as Shift on an AltGr letter whose Shift+AltGr
         * character is its capital, in the layouts that say so (Polish
         * and Romanian, K1449; the others as before: Windows differs by
         * layout). */
        bool caps = map->caps_altgr && (modifiers & MOD_CAPS_LOCK) != 0 && levels[2] != 0 &&
                    !IS_DEAD(levels[2]) && levels[3] == keymap_upper(levels[2]) &&
                    levels[3] != levels[2];
        c = levels[(shift != caps) ? 3 : 2];
    } else {
        /* Caps Lock acts as Shift for keys whose Shift character is the
         * capital of their plain one. */
        bool caps = (modifiers & MOD_CAPS_LOCK) != 0 && levels[0] != 0 &&
                    !IS_DEAD(levels[0]) && levels[1] == keymap_upper(levels[0]) &&
                    levels[1] != levels[0];
        c = levels[(shift != caps) ? 1 : 0];
    }
    if (c == 0) {
        /* A key that types nothing (an arrow, F1, Enter, Backspace, Esc)
         * ends a composition: the accent is forgotten, not kept for the
         * next letter typed somewhere else after it (G8b L1). Modifiers
         * and lock keys never get here (the hub doesn't translate them),
         * so Shift for a capital after ^ still works. */
        state->dead = 0;
        return;
    }

    /* Shortcuts: Ctrl or Alt (not AltGr) held. Dead keys give their plain
     * accent, and nothing composes. */
    bool shortcut = (modifiers & MOD_CTRL) != 0 || (modifiers & MOD_LEFT_ALT) != 0 ||
                    (!map->altgr && (modifiers & MOD_RIGHT_ALT) != 0);
    if (shortcut) {
        *codepoint = c & ~DEAD_FLAG;
        return;
    }

    if (IS_DEAD(c)) {
        uint32_t this_accent = c & ~DEAD_FLAG;
        if (state->dead == 0) {
            state->dead = this_accent;          /* wait for the next key */
        } else {
            /* Two accents in a row: the same one twice types it once
             * (like Windows); two different ones type both. */
            if (state->dead != this_accent)
                *accent = state->dead;
            *codepoint = this_accent;
            state->dead = 0;
        }
        return;
    }

    if (state->dead != 0) {
        uint32_t pending = state->dead;
        state->dead = 0;
        if (c == ' ') {
            *codepoint = pending;
            return;
        }
        uint32_t combined = compose(pending, c);
        if (combined != 0) {
            *codepoint = combined;
        } else {
            *accent = pending;
            *codepoint = c;
        }
        return;
    }
    *codepoint = c;
}

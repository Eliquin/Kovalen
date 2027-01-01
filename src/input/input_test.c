/*
 * input_test.c - tests for the input stack: the scancode decoder, the
 * keyboard layouts, the console's byte translation, the input hub, the
 * PS/2 mouse packet parser, and (on QEMU) that the devices were found.
 */
#include "test/ktest.h"
#include "input/input.h"
#include "input/keymap.h"
#include "input/scancode.h"
#include "input/tty.h"
#include "drivers/keyboard.h"
#include "drivers/mouse.h"
#include "drivers/timer.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "proc/syscall_input.h"
#include "session/session.h"
/* The user-space copy of the layout list (no system call lists them). */
#include "../../user/include/keyboard_layouts.h"

/* -------------------------------------------------------- scancodes -- */

/* Feed bytes; collect the key changes. Returns how many. */
static int decode(const uint8_t *bytes, int count, struct key_change *out, int max)
{
    struct scancode_decoder decoder;
    scancode_decoder_reset(&decoder);
    int total = 0;
    for (int i = 0; i < count; i++) {
        struct key_change changes[2];
        int n = scancode_decode(&decoder, bytes[i], changes);
        for (int j = 0; j < n && total < max; j++)
            out[total++] = changes[j];
    }
    return total;
}

KTEST(scancode_decoder_handles_prefixes_and_oddities)
{
    struct key_change c[8];

    static const uint8_t press_release[] = { 0x1E, 0x9E };
    KCHECK_EQ(decode(press_release, 2, c, 8), 2);
    KCHECK(c[0].key == KEY_A && c[0].pressed);
    KCHECK(c[1].key == KEY_A && !c[1].pressed);

    static const uint8_t arrow[] = { 0xE0, 0x48, 0xE0, 0xC8 };
    KCHECK_EQ(decode(arrow, 4, c, 8), 2);
    KCHECK(c[0].key == KEY_UP && c[0].pressed);
    KCHECK(c[1].key == KEY_UP && !c[1].pressed);

    /* The media keys (K541): a laptop's Fn keys and a keyboard's media
     * row, E0-prefixed. Without the prefix they are letters. */
    static const uint8_t media[] = { 0xE0, 0x22, 0xE0, 0xA2, 0xE0, 0x30, 0xE0, 0x2E,
                                     0xE0, 0x20, 0xE0, 0x19, 0xE0, 0x10, 0xE0, 0x24 };
    KCHECK_EQ(decode(media, sizeof media, c, 8), 8);
    KCHECK(c[0].key == KEY_MEDIA_PLAY_PAUSE && c[0].pressed);
    KCHECK(c[1].key == KEY_MEDIA_PLAY_PAUSE && !c[1].pressed);
    KCHECK_EQ(c[2].key, KEY_VOLUME_UP);
    KCHECK_EQ(c[3].key, KEY_VOLUME_DOWN);
    KCHECK_EQ(c[4].key, KEY_VOLUME_MUTE);
    KCHECK_EQ(c[5].key, KEY_MEDIA_NEXT);
    KCHECK_EQ(c[6].key, KEY_MEDIA_PREVIOUS);
    KCHECK_EQ(c[7].key, KEY_MEDIA_STOP);
    static const uint8_t plain[] = { 0x22, 0x30 };
    KCHECK_EQ(decode(plain, 2, c, 8), 2);
    KCHECK(c[0].key == KEY_G && c[1].key == KEY_B);

    /* Without the prefix the same code is the keypad's 8. */
    static const uint8_t keypad[] = { 0x48 };
    KCHECK_EQ(decode(keypad, 1, c, 8), 1);
    KCHECK_EQ(c[0].key, KEY_KP_8);

    /* Print Screen with its "fake shift" around it: one key only. */
    static const uint8_t print_screen[] = { 0xE0, 0x2A, 0xE0, 0x37, 0xE0, 0xB7, 0xE0, 0xAA };
    KCHECK_EQ(decode(print_screen, 8, c, 8), 2);
    KCHECK(c[0].key == KEY_PRINT_SCREEN && c[0].pressed);
    KCHECK(c[1].key == KEY_PRINT_SCREEN && !c[1].pressed);

    /* Pause: six bytes, press and release reported together. */
    static const uint8_t pause[] = { 0xE1, 0x1D, 0x45, 0xE1, 0x9D, 0xC5 };
    KCHECK_EQ(decode(pause, 6, c, 8), 2);
    KCHECK(c[0].key == KEY_PAUSE && c[0].pressed);
    KCHECK(c[1].key == KEY_PAUSE && !c[1].pressed);

    /* Left and right Ctrl are different keys. */
    static const uint8_t ctrls[] = { 0x1D, 0xE0, 0x1D };
    KCHECK_EQ(decode(ctrls, 3, c, 8), 2);
    KCHECK_EQ(c[0].key, KEY_LEFT_CTRL);
    KCHECK_EQ(c[1].key, KEY_RIGHT_CTRL);

    /* G8b: only E1 1D 45 is Pause. The "release" half, E1 9D C5, says
     * nothing; anything else after E1 is no Pause, and the byte is read
     * afresh (no phantom key, no key lost). */
    static const uint8_t pause_release_half[] = { 0xE1, 0x9D, 0xC5 };
    KCHECK_EQ(decode(pause_release_half, 3, c, 8), 0);
    static const uint8_t e1_letters[] = { 0xE1, 0x1E, 0x9E };     /* E1, then A down/up */
    KCHECK_EQ(decode(e1_letters, 3, c, 8), 2);
    KCHECK(c[0].key == KEY_A && c[0].pressed);
    KCHECK(c[1].key == KEY_A && !c[1].pressed);
    static const uint8_t e1_half_then_b[] = { 0xE1, 0x1D, 0x30 };  /* E1 1D, then B */
    KCHECK_EQ(decode(e1_half_then_b, 3, c, 8), 1);
    KCHECK(c[0].key == KEY_B && c[0].pressed);
    static const uint8_t e1_wrong_pair[] = { 0xE1, 0x9D, 0x45 };   /* mixed halves */
    KCHECK_EQ(decode(e1_wrong_pair, 3, c, 8), 1);
    KCHECK(c[0].key == KEY_NUM_LOCK && c[0].pressed);
    static const uint8_t e1_e0[] = { 0xE1, 0xE0, 0x48 };          /* E1, then Up */
    KCHECK_EQ(decode(e1_e0, 3, c, 8), 1);
    KCHECK_EQ(c[0].key, KEY_UP);

    /* An error byte cancels a half-received prefix. */
    static const uint8_t broken[] = { 0xE0, 0xFF, 0x48 };
    KCHECK_EQ(decode(broken, 3, c, 8), 1);
    KCHECK_EQ(c[0].key, KEY_KP_8);

    /* Codes we don't know produce nothing. */
    static const uint8_t unknown[] = { 0x59, 0xE0, 0x11 };     /* (E0 10: Previous, K541) */
    KCHECK_EQ(decode(unknown, 3, c, 8), 0);
}

/* ---------------------------------------------------------- layouts -- */

/* What `key` types in `layout` with `mods`, continuing dead-key state. */
static uint32_t type_key(const struct keymap *map, struct keymap_state *state,
                         uint16_t key, uint32_t mods, uint32_t *accent)
{
    uint32_t codepoint, accent_out;
    keymap_translate(map, state, key, mods, &codepoint, &accent_out);
    if (accent != NULL)
        *accent = accent_out;
    return codepoint;
}

KTEST(keymap_us_uk_and_locks)
{
    struct keymap_state st = { 0 };
    const struct keymap *us = keymap_find("us");
    const struct keymap *uk = keymap_find("uk");
    KCHECK(us != NULL && uk != NULL);
    KCHECK(keymap_find("xx") == NULL);
    KCHECK(keymap_default() == us);

    KCHECK_EQ(type_key(us, &st, KEY_A, 0, NULL), 'a');
    KCHECK_EQ(type_key(us, &st, KEY_A, MOD_LEFT_SHIFT, NULL), 'A');
    KCHECK_EQ(type_key(us, &st, KEY_A, MOD_CAPS_LOCK, NULL), 'A');
    KCHECK_EQ(type_key(us, &st, KEY_A, MOD_CAPS_LOCK | MOD_RIGHT_SHIFT, NULL), 'a');
    KCHECK_EQ(type_key(us, &st, KEY_1, MOD_CAPS_LOCK, NULL), '1');     /* caps: letters only */
    KCHECK_EQ(type_key(us, &st, KEY_2, MOD_LEFT_SHIFT, NULL), '@');
    KCHECK_EQ(type_key(us, &st, KEY_SPACE, 0, NULL), ' ');
    KCHECK_EQ(type_key(us, &st, KEY_F1, 0, NULL), 0);
    KCHECK_EQ(type_key(us, &st, KEY_ENTER, 0, NULL), 0);
    /* The keypad: digits only with Num Lock; Shift reverses it. */
    KCHECK_EQ(type_key(us, &st, KEY_KP_5, MOD_NUM_LOCK, NULL), '5');
    KCHECK_EQ(type_key(us, &st, KEY_KP_5, 0, NULL), 0);
    KCHECK_EQ(type_key(us, &st, KEY_KP_5, MOD_NUM_LOCK | MOD_LEFT_SHIFT, NULL), 0);
    KCHECK_EQ(type_key(us, &st, KEY_KP_PERIOD, MOD_NUM_LOCK, NULL), '.');
    KCHECK_EQ(type_key(us, &st, KEY_KP_PLUS, 0, NULL), '+');
    /* No AltGr on US: right Alt is a plain Alt, the key types its letter. */
    KCHECK_EQ(type_key(us, &st, KEY_Q, MOD_RIGHT_ALT, NULL), 'q');

    KCHECK_EQ(type_key(uk, &st, KEY_3, MOD_LEFT_SHIFT, NULL), 0xA3);   /* £ */
    KCHECK_EQ(type_key(uk, &st, KEY_4, MOD_RIGHT_ALT, NULL), 0x20AC);  /* € */
    KCHECK_EQ(type_key(uk, &st, KEY_BACKSLASH, 0, NULL), '#');
    KCHECK_EQ(type_key(uk, &st, KEY_APOSTROPHE, MOD_LEFT_SHIFT, NULL), '@');
    KCHECK_EQ(type_key(uk, &st, KEY_E, MOD_RIGHT_ALT | MOD_LEFT_SHIFT, NULL), 0xC9);
    KCHECK_EQ(keymap_upper(0xE9), 0xC9);
    KCHECK_EQ(keymap_upper(0xF7), 0xF7);
}

KTEST(keymap_german_with_dead_keys)
{
    struct keymap_state st = { 0 };
    const struct keymap *de = keymap_find("de");
    KCHECK(de != NULL && keymap_has_altgr(de));
    uint32_t accent;

    KCHECK_EQ(type_key(de, &st, KEY_Y, 0, NULL), 'z');
    KCHECK_EQ(type_key(de, &st, KEY_Z, MOD_LEFT_SHIFT, NULL), 'Y');
    KCHECK_EQ(type_key(de, &st, KEY_Q, MOD_RIGHT_ALT, NULL), '@');
    KCHECK_EQ(type_key(de, &st, KEY_MINUS, 0, NULL), 0xDF);           /* ß */
    KCHECK_EQ(type_key(de, &st, KEY_MINUS, MOD_CAPS_LOCK, NULL), 0xDF);
    KCHECK_EQ(type_key(de, &st, KEY_SEMICOLON, MOD_CAPS_LOCK, NULL), 0xD6); /* Ö */
    KCHECK_EQ(type_key(de, &st, KEY_KP_PERIOD, MOD_NUM_LOCK, NULL), ',');

    /* ^ then e = ê. The ^ alone types nothing. */
    KCHECK_EQ(type_key(de, &st, KEY_GRAVE, 0, &accent), 0);
    KCHECK_EQ(type_key(de, &st, KEY_E, 0, &accent), 0xEA);
    KCHECK_EQ(accent, 0);
    /* ^ then Space = ^. */
    type_key(de, &st, KEY_GRAVE, 0, NULL);
    KCHECK_EQ(type_key(de, &st, KEY_SPACE, 0, &accent), '^');
    /* ^ then x: no such letter, both are typed. */
    type_key(de, &st, KEY_GRAVE, 0, NULL);
    KCHECK_EQ(type_key(de, &st, KEY_X, 0, &accent), 'x');
    KCHECK_EQ(accent, '^');
    /* ´ twice: one ´. ^ then ´: both. */
    type_key(de, &st, KEY_EQUAL, 0, NULL);
    KCHECK_EQ(type_key(de, &st, KEY_EQUAL, 0, &accent), 0xB4);
    KCHECK_EQ(accent, 0);
    type_key(de, &st, KEY_GRAVE, 0, NULL);
    KCHECK_EQ(type_key(de, &st, KEY_EQUAL, 0, &accent), 0xB4);
    KCHECK_EQ(accent, '^');
    /* Shift+´ is the grave accent: ` then A = À. */
    type_key(de, &st, KEY_EQUAL, MOD_LEFT_SHIFT, NULL);
    KCHECK_EQ(type_key(de, &st, KEY_A, MOD_LEFT_SHIFT, NULL), 0xC0);
    /* With Ctrl held, a dead key is a plain key and keeps nothing pending. */
    KCHECK_EQ(type_key(de, &st, KEY_GRAVE, MOD_LEFT_CTRL, NULL), '^');
    KCHECK_EQ(st.dead, 0);
    KCHECK_EQ(type_key(de, &st, KEY_E, 0, NULL), 'e');
    /* G8b L1: a key that types nothing ends the composition - an arrow,
     * F1, Enter, the keypad without Num Lock - ... */
    static const uint16_t silent[] = { KEY_LEFT, KEY_F1, KEY_ENTER, KEY_ESCAPE, KEY_KP_8 };
    for (size_t i = 0; i < sizeof silent / sizeof silent[0]; i++) {
        type_key(de, &st, KEY_GRAVE, 0, NULL);
        KCHECK(st.dead != 0);
        KCHECK_EQ(type_key(de, &st, silent[i], 0, NULL), 0);
        KCHECK_EQ(st.dead, 0);
        KCHECK_EQ(type_key(de, &st, KEY_E, 0, &accent), 'e');
        KCHECK_EQ(accent, 0);
    }
    /* ... a keypad character types the accent first, then itself ... */
    type_key(de, &st, KEY_GRAVE, 0, NULL);
    KCHECK_EQ(type_key(de, &st, KEY_KP_5, MOD_NUM_LOCK, &accent), '5');
    KCHECK_EQ(accent, '^');
    KCHECK_EQ(st.dead, 0);
    type_key(de, &st, KEY_GRAVE, 0, NULL);
    KCHECK_EQ(type_key(de, &st, KEY_KP_PLUS, 0, &accent), '+');
    KCHECK_EQ(accent, '^');
    /* ... and Shift (never translated: a modifier) keeps it for Ê. */
    type_key(de, &st, KEY_GRAVE, 0, NULL);
    KCHECK_EQ(type_key(de, &st, KEY_E, MOD_LEFT_SHIFT, NULL), 0xCA);
}

KTEST(keymap_french_and_spanish)
{
    struct keymap_state st = { 0 };
    const struct keymap *fr = keymap_find("fr");
    const struct keymap *es = keymap_find("es");
    KCHECK(fr != NULL && es != NULL);

    KCHECK_EQ(type_key(fr, &st, KEY_Q, 0, NULL), 'a');
    KCHECK_EQ(type_key(fr, &st, KEY_A, 0, NULL), 'q');
    KCHECK_EQ(type_key(fr, &st, KEY_SEMICOLON, MOD_LEFT_SHIFT, NULL), 'M');
    KCHECK_EQ(type_key(fr, &st, KEY_2, 0, NULL), 0xE9);               /* é */
    KCHECK_EQ(type_key(fr, &st, KEY_2, MOD_LEFT_SHIFT, NULL), '2');
    KCHECK_EQ(type_key(fr, &st, KEY_2, MOD_CAPS_LOCK, NULL), 0xE9);   /* stays é */
    KCHECK_EQ(type_key(fr, &st, KEY_0, MOD_RIGHT_ALT, NULL), '@');
    KCHECK_EQ(type_key(fr, &st, KEY_M, 0, NULL), ',');
    /* ^ (dead) then e, Shift+^ = ¨ (dead) then i. */
    type_key(fr, &st, KEY_LEFT_BRACKET, 0, NULL);
    KCHECK_EQ(type_key(fr, &st, KEY_E, 0, NULL), 0xEA);
    type_key(fr, &st, KEY_LEFT_BRACKET, MOD_LEFT_SHIFT, NULL);
    KCHECK_EQ(type_key(fr, &st, KEY_I, 0, NULL), 0xEF);
    /* AltGr+2 = dead ~, then n. */
    type_key(fr, &st, KEY_2, MOD_RIGHT_ALT, NULL);
    KCHECK_EQ(type_key(fr, &st, KEY_N, 0, NULL), 0xF1);

    KCHECK_EQ(type_key(es, &st, KEY_SEMICOLON, 0, NULL), 0xF1);       /* ñ */
    KCHECK_EQ(type_key(es, &st, KEY_SEMICOLON, MOD_CAPS_LOCK, NULL), 0xD1);
    type_key(es, &st, KEY_APOSTROPHE, 0, NULL);                       /* dead ´ */
    KCHECK_EQ(type_key(es, &st, KEY_O, 0, NULL), 0xF3);
    KCHECK_EQ(type_key(es, &st, KEY_EQUAL, MOD_LEFT_SHIFT, NULL), 0xBF); /* ¿ */
}

/* K1449: Polish and Romanian (Programmers): the US keys, the national
 * letters on AltGr, their capitals with Shift+AltGr or Caps Lock, and
 * every other key as on the US layout. */
KTEST(keymap_polish_and_romanian_put_their_letters_on_altgr)
{
    struct keymap_state st = { 0 };
    const struct keymap *pl = keymap_find("pl"), *ro = keymap_find("ro");
    const struct keymap *us = keymap_find("us");
    KCHECK(pl != NULL && ro != NULL && us != NULL);
    KCHECK(keymap_has_altgr(pl) && keymap_has_altgr(ro));
    static const struct { uint16_t key; uint32_t lower, upper; } pl_letters[] = {
        { KEY_A, 0x105, 0x104 }, { KEY_C, 0x107, 0x106 }, { KEY_E, 0x119, 0x118 },
        { KEY_L, 0x142, 0x141 }, { KEY_N, 0x144, 0x143 }, { KEY_O, 0xF3, 0xD3 },
        { KEY_S, 0x15B, 0x15A }, { KEY_X, 0x17A, 0x179 }, { KEY_Z, 0x17C, 0x17B },
    }, ro_letters[] = {
        { KEY_A, 0x103, 0x102 }, { KEY_Q, 0xE2, 0xC2 }, { KEY_I, 0xEE, 0xCE },
        { KEY_S, 0x219, 0x218 }, { KEY_T, 0x21B, 0x21A },           /* comma below */
    };
    for (int layout = 0; layout < 2; layout++) {
        const struct keymap *m = layout == 0 ? pl : ro;
        size_t n = layout == 0 ? sizeof pl_letters / sizeof pl_letters[0]
                               : sizeof ro_letters / sizeof ro_letters[0];
        for (size_t i = 0; i < n; i++) {
            uint16_t key = layout == 0 ? pl_letters[i].key : ro_letters[i].key;
            uint32_t lower = layout == 0 ? pl_letters[i].lower : ro_letters[i].lower;
            uint32_t upper = layout == 0 ? pl_letters[i].upper : ro_letters[i].upper;
            KCHECK_EQ(type_key(m, &st, key, MOD_RIGHT_ALT, NULL), lower);
            KCHECK_EQ(type_key(m, &st, key, MOD_RIGHT_ALT | MOD_LEFT_SHIFT, NULL), upper);
            KCHECK_EQ(type_key(m, &st, key, MOD_RIGHT_ALT | MOD_CAPS_LOCK, NULL), upper);
            KCHECK_EQ(type_key(m, &st, key, MOD_RIGHT_ALT | MOD_CAPS_LOCK | MOD_LEFT_SHIFT,
                               NULL), lower);
            KCHECK_EQ(keymap_upper(lower), upper);
            /* The key alone, and as a shortcut (Ctrl, left Alt): the letter. */
            KCHECK_EQ(type_key(m, &st, key, 0, NULL), type_key(us, &st, key, 0, NULL));
            KCHECK_EQ(type_key(m, &st, key, MOD_LEFT_ALT, NULL), type_key(us, &st, key, 0, NULL));
            KCHECK_EQ(type_key(m, &st, key, MOD_CTRL, NULL), type_key(us, &st, key, 0, NULL));
        }
        /* Every key's plain and Shift characters are the US ones. */
        for (uint16_t key = 0; key < KEY_COUNT; key++) {
            for (unsigned level = 0; level < 2; level++)
                KCHECK_EQ(keymap_level(m, key, level, NULL), keymap_level(us, key, level, NULL));
        }
        KCHECK_EQ(st.dead, 0);                  /* no dead keys */
    }
    KCHECK_EQ(type_key(pl, &st, KEY_U, MOD_RIGHT_ALT, NULL), 0x20AC);     /* € */
    KCHECK_EQ(type_key(pl, &st, KEY_U, MOD_RIGHT_ALT | MOD_CAPS_LOCK, NULL), 0x20AC);
    KCHECK_EQ(type_key(pl, &st, KEY_B, MOD_RIGHT_ALT, NULL), 0);          /* nothing there */
    KCHECK_EQ(type_key(pl, &st, KEY_GRAVE, MOD_LEFT_SHIFT, NULL), '~');   /* not dead here */
    KCHECK_EQ(type_key(pl, &st, KEY_KP_PERIOD, MOD_NUM_LOCK, NULL), ',');
    /* Caps Lock on AltGr only where the layout says so: uk as before. */
    const struct keymap *uk = keymap_find("uk");
    KCHECK(uk != NULL);
    KCHECK_EQ(type_key(uk, &st, KEY_A, MOD_RIGHT_ALT | MOD_CAPS_LOCK, NULL), 0xE1);
    /* keymap_upper over Latin Extended-A: each pair, and the letters
     * without a capital of their own. */
    KCHECK_EQ(keymap_upper(0x101), 0x100);
    KCHECK_EQ(keymap_upper(0x100), 0x100);
    KCHECK_EQ(keymap_upper(0x131), 0x131);                      /* ı */
    KCHECK_EQ(keymap_upper(0x138), 0x138);                      /* ĸ */
    KCHECK_EQ(keymap_upper(0x13A), 0x139);                      /* ĺ */
    KCHECK_EQ(keymap_upper(0x149), 0x149);                      /* ŉ */
    KCHECK_EQ(keymap_upper(0x14B), 0x14A);                      /* ŋ */
    KCHECK_EQ(keymap_upper(0x17F), 0x17F);                      /* ſ */
    KCHECK_EQ(keymap_upper(0x17E), 0x17D);                      /* ž */
    KCHECK_EQ(keymap_upper(0x178), 0x178);                      /* Ÿ */
}

/* ----------------------------------------------------- tty bytes -- */

static size_t translate(uint16_t key, uint32_t codepoint, uint32_t mods,
                        char *out, bool *interrupt)
{
    struct input_event e = {
        .type = INPUT_EVENT_KEY, .key = key, .action = KEY_ACTION_PRESS,
        .codepoint = codepoint, .modifiers = (uint16_t)mods,
    };
    size_t n = tty_translate(&e, out, interrupt);
    out[n] = '\0';
    return n;
}

KTEST(tty_turns_keys_into_terminal_bytes)
{
    char out[TTY_SEQUENCE_MAX + 1];
    bool interrupt;

    KCHECK_EQ(translate(KEY_A, 'a', 0, out, &interrupt), 1);
    KCHECK_STR_EQ(out, "a");
    KCHECK_EQ(translate(KEY_2, 0xE9, 0, out, &interrupt), 2);          /* é */
    KCHECK_STR_EQ(out, "\xC3\xA9");
    KCHECK_EQ(translate(KEY_E, 0x20AC, MOD_RIGHT_ALT, out, &interrupt), 3);   /* € */
    KCHECK_STR_EQ(out, "\xE2\x82\xAC");
    translate(KEY_UP, 0, 0, out, &interrupt);
    KCHECK_STR_EQ(out, "\x1b[A");
    translate(KEY_DELETE, 0, 0, out, &interrupt);
    KCHECK_STR_EQ(out, "\x1b[3~");
    translate(KEY_F5, 0, 0, out, &interrupt);
    KCHECK_STR_EQ(out, "\x1b[15~");
    translate(KEY_KP_8, 0, 0, out, &interrupt);                        /* Num Lock off */
    KCHECK_STR_EQ(out, "\x1b[A");
    translate(KEY_ENTER, 0, 0, out, &interrupt);
    KCHECK_STR_EQ(out, "\n");
    translate(KEY_BACKSPACE, 0, 0, out, &interrupt);
    KCHECK_STR_EQ(out, "\b");

    KCHECK_EQ(translate(KEY_C, 'c', MOD_LEFT_CTRL, out, &interrupt), 0);
    KCHECK(interrupt);
    KCHECK_EQ(translate(KEY_D, 'd', MOD_RIGHT_CTRL, out, &interrupt), 1);
    KCHECK(!interrupt);
    KCHECK_EQ(out[0], 4);
    translate(KEY_X, 'x', MOD_LEFT_ALT, out, &interrupt);
    KCHECK_STR_EQ(out, "\x1bx");
    KCHECK_EQ(translate(KEY_F1, 0, MOD_LEFT_CTRL, out, &interrupt), 3);
    KCHECK_EQ(translate(KEY_LEFT_SHIFT, 0, 0, out, &interrupt), 0);

    /* A dead accent that didn't combine comes first. */
    struct input_event e = {
        .type = INPUT_EVENT_KEY, .key = KEY_X, .action = KEY_ACTION_PRESS,
        .codepoint = 'x', .accent = '^',
    };
    size_t n = tty_translate(&e, out, &interrupt);
    out[n] = '\0';
    KCHECK_STR_EQ(out, "^x");
    /* Releases and mouse events: nothing. */
    e.action = KEY_ACTION_RELEASE;
    KCHECK_EQ(tty_translate(&e, out, &interrupt), 0);
    struct input_event pointer = { .type = INPUT_EVENT_POINTER, .dx = 5 };
    KCHECK_EQ(tty_translate(&pointer, out, &interrupt), 0);
}

/* ---------------------------------------------------------- the hub -- */

static long take_all(struct input_client *c, struct input_event *out, size_t max)
{
    return input_read(c, out, max, 0, false);
}

/* The hub test proper; the caller grabs and always cleans up. */
static void hub_body(struct ktest_context *ktest_ctx, struct input_client *client,
                     struct input_event *ev)
{
    /* Shift + A. */
    input_report_key(KEY_LEFT_SHIFT, true);
    input_report_key(KEY_A, true);
    input_report_key(KEY_A, false);
    input_report_key(KEY_LEFT_SHIFT, false);
    KCHECK_EQ(take_all(client, ev, 16), 4);
    KCHECK(ev[0].key == KEY_LEFT_SHIFT && ev[0].action == KEY_ACTION_PRESS);
    KCHECK(ev[0].modifiers & MOD_LEFT_SHIFT);
    KCHECK_EQ(ev[0].codepoint, 0);
    KCHECK(ev[1].key == KEY_A && ev[1].codepoint == 'A');
    KCHECK(ev[2].action == KEY_ACTION_RELEASE && ev[2].codepoint == 0);
    KCHECK_EQ(ev[3].modifiers & MOD_SHIFT, 0);

    /* Held down: the second press is a repeat; releasing an unpressed
     * key is ignored; holding Shift doesn't repeat at all. */
    input_report_key(KEY_B, true);
    input_report_key(KEY_B, true);
    input_report_key(KEY_B, false);
    input_report_key(KEY_C, false);
    input_report_key(KEY_LEFT_SHIFT, true);
    input_report_key(KEY_LEFT_SHIFT, true);
    input_report_key(KEY_LEFT_SHIFT, false);
    KCHECK_EQ(take_all(client, ev, 16), 5);
    KCHECK_EQ(ev[1].action, KEY_ACTION_REPEAT);
    KCHECK_EQ(ev[1].codepoint, 'b');

    /* Caps Lock toggles on press, not on release or repeat. */
    input_report_key(KEY_CAPS_LOCK, true);
    input_report_key(KEY_CAPS_LOCK, true);
    input_report_key(KEY_CAPS_LOCK, false);
    input_report_key(KEY_D, true);
    input_report_key(KEY_D, false);
    KCHECK_EQ(take_all(client, ev, 16), 4);
    KCHECK(ev[2].modifiers & MOD_CAPS_LOCK);
    KCHECK_EQ(ev[2].codepoint, 'D');
    input_report_key(KEY_CAPS_LOCK, true);
    input_report_key(KEY_CAPS_LOCK, false);
    take_all(client, ev, 16);
    struct input_state state;
    input_get_state(&state);
    KCHECK_EQ(state.modifiers & MOD_CAPS_LOCK, 0);
    KCHECK_EQ(state.keys_down[0] | state.keys_down[1], 0);

    /* A program sees what is typed only if the input is its own (audit 2:
     * any program could poll the held keys, passwords included). */
    client->owner_pid = 4242;
    input_report_key(KEY_A, true);
    input_get_state_for(&state, 4242, false);
    KCHECK(state.keys_down[KEY_A / 64] & (1ull << (KEY_A % 64)));
    KCHECK(state.key_events > 0);
    input_get_state_for(&state, 4343, false);
    KCHECK_EQ(state.keys_down[0] | state.keys_down[1], 0);
    KCHECK_EQ(state.key_events, 0);
    KCHECK_EQ(state.x, 0);
    KCHECK(state.layout[0] != '\0');               /* that much is for all */
    input_get_state_for(&state, 4343, true);        /* root, no secure screen */
    KCHECK(state.keys_down[KEY_A / 64] & (1ull << (KEY_A % 64)));
    input_report_key(KEY_A, false);
    take_all(client, ev, 16);
    client->owner_pid = 0;

    /* The layout applies at once, dead keys included. */
    KCHECK_EQ(input_set_layout("de"), 0);
    KCHECK_EQ(input_set_layout("klingon"), -ENOENT);
    input_report_key(KEY_Y, true);
    input_report_key(KEY_Y, false);
    input_report_key(KEY_GRAVE, true);
    input_report_key(KEY_GRAVE, false);
    input_report_key(KEY_O, true);
    input_report_key(KEY_O, false);
    KCHECK_EQ(take_all(client, ev, 16), 6);
    KCHECK_EQ(ev[0].codepoint, 'z');
    KCHECK_EQ(ev[2].codepoint, 0);
    KCHECK_EQ(ev[4].codepoint, 0xF4);                   /* ô */
    input_set_layout("us");

    /* The pointer: absolute to the corners, then relative, clamped. */
    input_get_state(&state);
    int32_t w = (int32_t)state.screen_width, h = (int32_t)state.screen_height;
    input_report_position(0, 0, 0xFFFF, 0, 0);
    input_report_position(0xFFFF, 0xFFFF, 0xFFFF, 0, 0);
    input_report_position(0x8000, 0x8000, 0xFFFF, 0, 0);
    long n = take_all(client, ev, 16);
    /* (The first may merge into nothing if we were at 0,0 already, and
     * plain moves merge while queued: look at the last.) */
    KCHECK(n >= 1);
    KCHECK_EQ(ev[n - 1].type, INPUT_EVENT_POINTER);
    KCHECK_EQ(ev[n - 1].x, (int32_t)(((uint64_t)0x8000 * (uint32_t)(w - 1) + 0x7FFF) / 0xFFFF));
    KCHECK_EQ(ev[n - 1].y, (int32_t)(((uint64_t)0x8000 * (uint32_t)(h - 1) + 0x7FFF) / 0xFFFF));
    int32_t x0 = ev[n - 1].x, y0 = ev[n - 1].y;

    /* Three small moves while nobody reads: merged into one. */
    input_report_motion(3, 1, 0, 0, 0);
    input_report_motion(4, 2, 0, 0, 0);
    input_report_motion(-2, 3, 1, 0, 0);
    KCHECK_EQ(take_all(client, ev, 16), 1);
    KCHECK_EQ(ev[0].dx, 5);
    KCHECK_EQ(ev[0].dy, 6);
    KCHECK_EQ(ev[0].wheel, 1);
    KCHECK_EQ(ev[0].x, x0 + 5);
    KCHECK_EQ(ev[0].y, y0 + 6);

    /* Wheel values from a device can be anything: merged while nobody
     * reads, they stop at the int32 limits instead of overflowing. */
    input_report_motion(0, 0, INT32_MAX, INT32_MIN, 0);
    input_report_motion(0, 0, INT32_MAX, INT32_MIN, 0);
    KCHECK_EQ(take_all(client, ev, 16), 1);
    KCHECK_EQ(ev[0].wheel, INT32_MAX);
    KCHECK_EQ(ev[0].hwheel, INT32_MIN);

    /* A button change is never merged away. */
    input_report_motion(0, 0, 0, 0, BUTTON_LEFT);
    input_report_motion(0, 0, 0, 0, 0);
    KCHECK_EQ(take_all(client, ev, 16), 2);
    KCHECK(ev[0].buttons == BUTTON_LEFT && ev[0].changed == BUTTON_LEFT);
    KCHECK(ev[1].buttons == 0 && ev[1].changed == BUTTON_LEFT);

    /* Far off the screen: stopped at the edge. */
    input_report_motion(100000, -100000, 0, 0, 0);
    KCHECK_EQ(take_all(client, ev, 16), 1);
    KCHECK_EQ(ev[0].x, w - 1);
    KCHECK_EQ(ev[0].y, 0);
    KCHECK_EQ(ev[0].dx, 100000);            /* the mouse's whole movement (K1072) */
    KCHECK_EQ(ev[0].dy, -100000);
    /* Pushed further against the edge: the position stays, but the
     * movement still reaches a program that reads dx/dy (a game turning
     * its view, K1072) - before, the clamp ate it and no event came. */
    input_report_motion(10, -10, 0, 0, 0);
    KCHECK_EQ(take_all(client, ev, 16), 1);
    KCHECK_EQ(ev[0].x, w - 1);
    KCHECK_EQ(ev[0].y, 0);
    KCHECK_EQ(ev[0].dx, 10);
    KCHECK_EQ(ev[0].dy, -10);
    /* Several such steps merge into one, their movement added up. */
    input_report_motion(7, 0, 0, 0, 0);
    input_report_motion(8, -1, 0, 0, 0);
    KCHECK_EQ(take_all(client, ev, 16), 1);
    KCHECK_EQ(ev[0].dx, 15);
    KCHECK_EQ(ev[0].dy, -1);
    KCHECK_EQ(ev[0].x, w - 1);
    /* Away from the edge again: every pixel of it moves the pointer. */
    input_report_motion(-3, 2, 0, 0, 0);
    KCHECK_EQ(take_all(client, ev, 16), 1);
    KCHECK_EQ(ev[0].x, w - 4);
    KCHECK_EQ(ev[0].y, 2);
    KCHECK_EQ(ev[0].dx, -3);
    /* The absolute pointer's dx/dy stay the change of its position:
     * the same place again is no event. */
    input_report_position(100, 0, 100, 0, 0);
    take_all(client, ev, 16);
    input_report_position(100, 0, 100, 0, 0);
    KCHECK_EQ(take_all(client, ev, 16), 0);

    /* A reader that doesn't keep up: the queue fills, new events are
     * dropped, and after the backlog one OVERFLOW marks the gap. */
    for (int i = 0; i < INPUT_QUEUE_SIZE / 2 + 10; i++) {
        input_report_key(KEY_E, true);
        input_report_key(KEY_E, false);
    }
    long total = 0;
    bool saw_overflow = false;
    for (;;) {
        n = take_all(client, ev, 16);
        if (n <= 0)
            break;
        for (long i = 0; i < n; i++) {
            if (ev[i].type == INPUT_EVENT_OVERFLOW) {
                KCHECK(!saw_overflow);
                KCHECK_EQ(total, INPUT_QUEUE_SIZE);
                saw_overflow = true;
            }
            total++;
        }
    }
    KCHECK(saw_overflow);
    KCHECK_EQ(total, INPUT_QUEUE_SIZE + 1);
    /* ... and it works normally again. */
    input_report_key(KEY_E, true);
    input_report_key(KEY_E, false);
    KCHECK_EQ(take_all(client, ev, 16), 2);

    /* Waiting with a deadline and nothing happening: 0 after the wait. */
    uint64_t start = timer_uptime_ms();
    KCHECK_EQ(input_read(client, ev, 16, timer_deadline_ms(30), false), 0);
    KCHECK(timer_uptime_ms() - start >= 20);
}

KTEST(input_hub_delivers_merges_and_limits)
{
    struct input_client *client = kzalloc(sizeof *client);
    struct input_client *other = kzalloc(sizeof *other);
    struct input_event *ev = kmalloc(16 * sizeof *ev);
    KCHECK(client != NULL && other != NULL && ev != NULL);
    if (client == NULL || other == NULL || ev == NULL)
        goto out;
    input_reset_state();
    input_client_init(client, "ktest");
    input_client_init(other, "ktest-other");
    KCHECK_EQ(input_grab(client), 0);
    KCHECK_EQ(input_grab(other), -EBUSY);       /* one at a time */

    hub_body(ktest_ctx, client, ev);

    /* The media keys (K541), past v1's KEY_COUNT, never reach a reader
     * that didn't ask (a v1 program may size a table by KEY_COUNT) ... */
    input_report_key(KEY_VOLUME_UP, true);
    input_report_key(KEY_VOLUME_UP, true);
    input_report_key(KEY_VOLUME_UP, false);
    KCHECK_EQ(take_all(client, ev, 16), 0);
    /* ... and reach one that opened with INPUT_OPEN_MEDIA_KEYS (the
     * desktop) as keys that type nothing; a held one repeats like any
     * key, and an unknown code past them is dropped. */
    client->media_keys = true;
    input_report_key(KEY_VOLUME_UP, true);
    input_report_key(KEY_VOLUME_UP, true);
    input_report_key(KEY_VOLUME_UP, false);
    input_report_key(KEY_CODE_END, true);
    KCHECK_EQ(take_all(client, ev, 16), 3);
    KCHECK(ev[0].type == INPUT_EVENT_KEY && ev[0].key == KEY_VOLUME_UP &&
           ev[0].action == KEY_ACTION_PRESS && ev[0].codepoint == 0);
    KCHECK(ev[1].key == KEY_VOLUME_UP && ev[1].action == KEY_ACTION_REPEAT);
    KCHECK(ev[2].key == KEY_VOLUME_UP && ev[2].action == KEY_ACTION_RELEASE);

    input_release(client);
    KCHECK_EQ(input_read(client, ev, 16, 0, false), -EPIPE);
    KCHECK_EQ(input_grab(other), 0);            /* free again */
    input_release(other);
out:
    input_set_layout("us");
    input_reset_state();
    kfree(client);
    kfree(other);
    kfree(ev);
}

KTEST(input_ctrl_alt_backspace_takes_the_input_back)
{
    struct input_client *client = kzalloc(sizeof *client);
    struct input_event *ev = kmalloc(16 * sizeof *ev);
    KCHECK(client != NULL && ev != NULL);
    if (client == NULL || ev == NULL)
        goto out;
    input_reset_state();
    input_client_init(client, "stuck program");
    KCHECK_EQ(input_grab(client), 0);

    input_report_key(KEY_LEFT_CTRL, true);
    input_report_key(KEY_LEFT_ALT, true);
    input_report_key(KEY_BACKSPACE, true);       /* the emergency exit */
    /* What came before is still delivered; then the reader is told. */
    KCHECK_EQ(input_read(client, ev, 16, 0, false), 2);
    KCHECK_EQ(input_read(client, ev, 16, WAIT_FOREVER, false), -EPIPE);
    struct input_state state;
    input_get_state(&state);
    KCHECK_EQ(state.grabbed, 0);
    KCHECK(!input_revoke_grab());               /* nothing left to take */

    input_report_key(KEY_BACKSPACE, false);     /* to the console now */
    input_report_key(KEY_LEFT_ALT, false);
    input_report_key(KEY_LEFT_CTRL, false);
    input_release(client);
out:
    input_reset_state();
    kfree(client);
    kfree(ev);
}

/* ------------------------------------------- pointer configuration -- */

/* Everything back as it was at boot: speed 100 %, no flags, the
 * default key repeat. */
static void config_reset(void)
{
    struct input_config c = { .pointer_speed = INPUT_SPEED_DEFAULT,
                              .repeat_delay_ms = INPUT_REPEAT_DELAY_DEFAULT,
                              .repeat_rate = INPUT_REPEAT_RATE_DEFAULT };
    input_set_config(&c);
}

/* The configuration body; the caller grabs and cleans up. */
static void config_body(struct ktest_context *ktest_ctx, struct input_client *client,
                        struct input_event *ev)
{
    /* The pointer in the middle of the screen, away from the edges
     * (which would stop the movements below). */
    input_report_position(50, 50, 100, 0, 0);
    take_all(client, ev, 16);

    /* Bad configurations are refused and change nothing. */
    struct input_config bad = { .pointer_speed = INPUT_SPEED_MIN - 1 };
    KCHECK_EQ(input_set_config(&bad), -EINVAL);
    bad.pointer_speed = INPUT_SPEED_MAX + 1;
    KCHECK_EQ(input_set_config(&bad), -EINVAL);
    bad = (struct input_config){ .pointer_speed = 100, .flags = 1u << 7 };
    KCHECK_EQ(input_set_config(&bad), -EINVAL);
    bad = (struct input_config){ .pointer_speed = 100, .reserved = 1 };
    KCHECK_EQ(input_set_config(&bad), -EINVAL);
    bad = (struct input_config){ .pointer_speed = 100, .repeat_delay_ms = 500 };
    KCHECK_EQ(input_set_config(&bad), -EINVAL);     /* one of the two: no */
    bad = (struct input_config){ .pointer_speed = 100, .repeat_delay_ms = 200,
                                 .repeat_rate = 20 };
    KCHECK_EQ(input_set_config(&bad), -EINVAL);
    bad = (struct input_config){ .pointer_speed = 100, .repeat_delay_ms = 500,
                                 .repeat_rate = 31 };
    KCHECK_EQ(input_set_config(&bad), -EINVAL);
    struct input_config now;
    input_get_config(&now);
    KCHECK_EQ(now.pointer_speed, INPUT_SPEED_DEFAULT);
    KCHECK_EQ(now.flags, 0);

    /* Double speed: 3 pixels become 6. */
    struct input_config c = { .pointer_speed = 200 };
    KCHECK_EQ(input_set_config(&c), 0);
    input_report_motion(3, -2, 0, 0, 0);
    KCHECK_EQ(take_all(client, ev, 16), 1);
    KCHECK_EQ(ev[0].dx, 6);
    KCHECK_EQ(ev[0].dy, -4);

    /* Half speed: single-pixel steps are not lost - two make one. */
    c.pointer_speed = 50;
    KCHECK_EQ(input_set_config(&c), 0);
    input_report_motion(1, 0, 0, 0, 0);
    KCHECK_EQ(take_all(client, ev, 16), 0);         /* half a pixel: nothing yet */
    input_report_motion(1, 0, 0, 0, 0);
    KCHECK_EQ(take_all(client, ev, 16), 1);
    KCHECK_EQ(ev[0].dx, 1);
    /* Turning back starts afresh: no drift from the half pixel left. */
    input_report_motion(1, 0, 0, 0, 0);             /* +0.5 kept */
    input_report_motion(-1, 0, 0, 0, 0);            /* -0.5: forgets the +0.5 */
    KCHECK_EQ(take_all(client, ev, 16), 0);
    input_report_motion(-1, 0, 0, 0, 0);
    KCHECK_EQ(take_all(client, ev, 16), 1);
    KCHECK_EQ(ev[0].dx, -1);

    /* Left-handed: the left button reports as the right one, and back. */
    c = (struct input_config){ .pointer_speed = 100, .flags = INPUT_CONFIG_LEFT_HANDED };
    KCHECK_EQ(input_set_config(&c), 0);
    input_report_motion(0, 0, 0, 0, BUTTON_LEFT);
    input_report_motion(0, 0, 0, 0, 0);
    input_report_motion(0, 0, 0, 0, BUTTON_RIGHT | BUTTON_MIDDLE);
    input_report_motion(0, 0, 0, 0, BUTTON_LEFT | BUTTON_RIGHT);
    input_report_motion(0, 0, 0, 0, 0);
    KCHECK_EQ(take_all(client, ev, 16), 5);
    KCHECK_EQ(ev[0].buttons, BUTTON_RIGHT);
    KCHECK_EQ(ev[0].changed, BUTTON_RIGHT);
    KCHECK_EQ(ev[1].buttons, 0);
    KCHECK_EQ(ev[2].buttons, BUTTON_LEFT | BUTTON_MIDDLE);
    KCHECK_EQ(ev[3].buttons, BUTTON_LEFT | BUTTON_RIGHT);   /* both: the same */
    KCHECK_EQ(ev[4].buttons, 0);

    /* Natural scrolling: the wheel turns the other way, both axes. */
    c = (struct input_config){ .pointer_speed = 100, .flags = INPUT_CONFIG_NATURAL_SCROLL };
    KCHECK_EQ(input_set_config(&c), 0);
    input_report_motion(0, 0, 2, -1, 0);
    KCHECK_EQ(take_all(client, ev, 16), 1);
    KCHECK_EQ(ev[0].wheel, -2);
    KCHECK_EQ(ev[0].hwheel, 1);
    /* The most negative value has no positive twin: the largest instead. */
    input_report_motion(0, 0, INT32_MIN, 0, 0);
    KCHECK_EQ(take_all(client, ev, 16), 1);
    KCHECK_EQ(ev[0].wheel, INT32_MAX);
    /* The absolute pointer: its buttons and wheel obey, its position is
     * not scaled (it is where the host's pointer is). */
    input_report_position(0, 0, 100, 1, 0);
    KCHECK_EQ(take_all(client, ev, 16), 1);
    KCHECK_EQ(ev[0].wheel, -1);
    KCHECK_EQ(ev[0].x, 0);
}

KTEST(input_pointer_configuration_speed_buttons_and_wheel)
{
    struct input_client *client = kzalloc(sizeof *client);
    struct input_event *ev = kmalloc(16 * sizeof *ev);
    KCHECK(client != NULL && ev != NULL);
    if (client == NULL || ev == NULL)
        goto out;
    input_reset_state();
    config_reset();
    input_client_init(client, "ktest-config");
    KCHECK_EQ(input_grab(client), 0);
    config_body(ktest_ctx, client, ev);
    input_release(client);
out:
    config_reset();
    input_reset_state();
    kfree(client);
    kfree(ev);
}

KTEST(input_key_repeat_and_layout_are_configurable)
{
    input_reset_state();                /* a full budget of repeat changes */
    config_reset();
    struct input_config c, now;
    input_get_config(&now);
    KCHECK_EQ(now.repeat_delay_ms, INPUT_REPEAT_DELAY_DEFAULT);
    KCHECK_EQ(now.repeat_rate, INPUT_REPEAT_RATE_DEFAULT);
    uint32_t delay, interval;
    input_repeat_timing(&delay, &interval);
    KCHECK_EQ(delay, 500);
    KCHECK_EQ(interval, 50);

    /* Set: what USB keyboards use at once. */
    c = (struct input_config){ .pointer_speed = 100, .repeat_delay_ms = 250,
                               .repeat_rate = 30 };
    KCHECK_EQ(input_set_config(&c), 0);
    input_repeat_timing(&delay, &interval);
    KCHECK_EQ(delay, 250);
    KCHECK_EQ(interval, 33);
    /* A program that only changes the pointer (both 0) leaves it. */
    c = (struct input_config){ .pointer_speed = 150 };
    KCHECK_EQ(input_set_config(&c), 0);
    input_get_config(&now);
    KCHECK_EQ(now.pointer_speed, 150);
    KCHECK_EQ(now.repeat_delay_ms, 250);
    KCHECK_EQ(now.repeat_rate, 30);
    config_reset();

    /* The PS/2 byte: delay in bits 5-6, the closest rate in 0-4. */
    KCHECK_EQ(keyboard_typematic_byte(500, 20), 0x24);  /* what it starts with */
    KCHECK_EQ(keyboard_typematic_byte(250, 30), 0x00);
    KCHECK_EQ(keyboard_typematic_byte(1000, 2), 0x7F);
    KCHECK_EQ(keyboard_typematic_byte(750, 10) >> 5, 2);
    KCHECK_EQ(keyboard_typematic_byte(750, 10) & 31, 0x0C);     /* 10.0 per second */

    /* The layout, by name, as `keymap` does. */
    char before[INPUT_LAYOUT_NAME_MAX];
    strlcpy(before, keymap_name(input_layout()), sizeof before);
    KCHECK_EQ(input_set_layout("de"), 0);
    KCHECK_STR_EQ(keymap_name(input_layout()), "de");
    KCHECK_EQ(input_set_layout("no-such-layout"), -ENOENT);
    KCHECK_STR_EQ(keymap_name(input_layout()), "de");
    KCHECK_EQ(input_set_layout(before), 0);
}

KTEST(input_configuration_belongs_to_the_person_logged_in)
{
    struct cred root = CRED_ROOT, user = CRED_USER;
    uint32_t why;
    KCHECK_EQ(input_may_configure(&root, false, &why), 0);
    if (session_user(NULL, 0, NULL)) {
        /* Skipped: someone is logged in. */
        return;
    }
    /* G8b: with nobody logged in, root only - and it says so. */
    KCHECK_EQ(input_may_configure(&user, true, &why), -EPERM);
    KCHECK_EQ(why, INPUT_REASON_NOBODY_LOGGED_IN);
    KCHECK(strstr(input_reason_text(why), "root") != NULL);
    /* Nobody while the secure screen or a lock has the keyboard. */
    input_secure_hold(true);
    KCHECK_EQ(input_may_configure(&root, true, &why), -EBUSY);
    KCHECK_EQ(why, INPUT_REASON_SECURE_OR_LOCKED);
    KCHECK(strstr(input_reason_text(why), "secure screen") != NULL);
    input_secure_hold(false);
    KCHECK_EQ(input_may_configure(&root, true, &why), 0);
}

/* -------------------------------------------------- mouse packets -- */

static int feed(struct mouse_parser *p, const uint8_t *bytes, int count,
                uint64_t now, struct mouse_packet *out)
{
    int packets = 0;
    for (int i = 0; i < count; i++)
        if (mouse_parser_feed(p, bytes[i], now, out))
            packets++;
    return packets;
}

KTEST(mouse_parser_decodes_and_resynchronises)
{
    struct mouse_parser p;
    struct mouse_packet m;
    mouse_parser_init(&p, MOUSE_ID_STANDARD);

    static const uint8_t simple[] = { 0x08, 5, 3 };
    KCHECK_EQ(feed(&p, simple, 3, 1000, &m), 1);
    KCHECK(m.dx == 5 && m.dy == 3 && m.buttons == 0 && m.wheel == 0);

    /* X negative (9-bit), left button. */
    static const uint8_t left[] = { 0x08 | 0x10 | 0x01, 0xFB, 0x00 };
    KCHECK_EQ(feed(&p, left, 3, 1000, &m), 1);
    KCHECK(m.dx == -5 && m.dy == 0 && m.buttons == BUTTON_LEFT);

    /* Overflow: dropped, but the next packet is fine. */
    static const uint8_t overflow[] = { 0x48, 1, 1, 0x0A, 1, 2 };
    KCHECK_EQ(feed(&p, overflow, 6, 1000, &m), 1);
    KCHECK(m.dx == 1 && m.dy == 2 && m.buttons == BUTTON_RIGHT);

    /* A lost byte: 0x02 can't start a packet (bit 3 clear) and is skipped. */
    uint64_t before = p.resyncs;
    static const uint8_t shifted[] = { 0x02, 0x08, 7, 7 };
    KCHECK_EQ(feed(&p, shifted, 4, 1000, &m), 1);
    KCHECK(m.dx == 7 && p.resyncs == before + 1);

    /* Half a packet, then silence: the half is forgotten. */
    static const uint8_t half[] = { 0x08, 9 };
    static const uint8_t later[] = { 0x08, 2, 2 };
    KCHECK_EQ(feed(&p, half, 2, 2000, &m), 0);
    KCHECK_EQ(feed(&p, later, 3, 2100, &m), 1);
    KCHECK(m.dx == 2 && m.dy == 2);

    /* Wheel mouse: 4th byte, + = down in PS/2, reported as - (up = +). */
    mouse_parser_init(&p, MOUSE_ID_WHEEL);
    static const uint8_t wheel[] = { 0x08, 0, 0, 0xFF };
    KCHECK_EQ(feed(&p, wheel, 4, 3000, &m), 1);
    KCHECK_EQ(m.wheel, 1);

    /* 5-button mouse: 4-bit wheel and the side buttons. */
    mouse_parser_init(&p, MOUSE_ID_5BUTTONS);
    static const uint8_t five[] = { 0x08 | 0x04, 0, 0, 0x20 | 0x01 };
    KCHECK_EQ(feed(&p, five, 4, 4000, &m), 1);
    KCHECK_EQ(m.wheel, -1);
    KCHECK_EQ(m.buttons, BUTTON_MIDDLE | BUTTON_FORWARD);
}

/* ------------------------------------------------- the real devices -- */

/* The test machine (QEMU, tests/run-tests.sh) has a PS/2 keyboard, a
 * wheel mouse, and VMware's absolute pointer ("vmport"). */
KTEST(input_devices_found_on_the_test_machine)
{
    struct input_state state;
    input_get_state(&state);
    KCHECK(state.devices & INPUT_DEVICE_KEYBOARD);
    KCHECK(state.devices & INPUT_DEVICE_MOUSE);
    KCHECK(state.devices & INPUT_DEVICE_WHEEL);
    KCHECK(state.devices & INPUT_DEVICE_ABSOLUTE);
    KCHECK(mouse_device_id() >= MOUSE_ID_WHEEL);
    KCHECK_STR_EQ(state.layout, "us");
}

/* A program started with Enter must not begin with "Enter released"; and
 * after the grab ends, the console doesn't get releases of keys it never
 * saw pressed either. */
KTEST(input_grab_hides_releases_of_earlier_presses)
{
    struct input_client *client = kzalloc(sizeof *client);
    struct input_event *ev = kmalloc(16 * sizeof *ev);
    KCHECK(client != NULL && ev != NULL);
    if (client == NULL || ev == NULL)
        goto out;
    input_reset_state();
    input_report_key(KEY_ENTER, true);          /* goes to the console */
    tty_discard_input();
    input_client_init(client, "ktest");
    KCHECK_EQ(input_grab(client), 0);

    input_report_key(KEY_ENTER, false);         /* hidden */
    input_report_key(KEY_ENTER, true);
    input_report_key(KEY_ENTER, false);
    KCHECK_EQ(input_read(client, ev, 16, 0, false), 2);
    KCHECK(ev[0].key == KEY_ENTER && ev[0].action == KEY_ACTION_PRESS);

    /* Shift held down across the grab's end: its release changes the
     * modifier state even though nobody is told. */
    input_report_key(KEY_LEFT_SHIFT, true);
    KCHECK_EQ(input_read(client, ev, 16, 0, false), 1);
    input_release(client);
    input_report_key(KEY_LEFT_SHIFT, false);
    struct input_state state;
    input_get_state(&state);
    KCHECK_EQ(state.modifiers & MOD_SHIFT, 0);
out:
    input_reset_state();
    tty_discard_input();
    kfree(client);
    kfree(ev);
}

/* Settings > Keyboard and the `keymap` program list the layouts from
 * user/include/keyboard_layouts.h: the same names and descriptions as
 * the kernel's table, in the same order, and none missing. */
KTEST(every_keyboard_layout_name_is_one_the_kernel_knows)
{
    KCHECK_EQ((size_t)KEYBOARD_LAYOUT_COUNT, keymap_count());
    for (int i = 0; i < KEYBOARD_LAYOUT_COUNT && (size_t)i < keymap_count(); i++) {
        const struct keymap *map = keymap_at((size_t)i);
        KCHECK(map != NULL && keymap_find(keyboard_layouts[i].name) == map);
        KCHECK(strcmp(keymap_description(map), keyboard_layouts[i].description) == 0);
    }
}

/* The on-screen keyboard's labels (keymap_level, December 2026): what is
 * printed on a key at each level, dead accents marked, bad keys and
 * levels answered with 0 - the user library compiles this same file, so
 * the Virtual Keyboard shows exactly what the hardware keyboard types. */
KTEST(keymap_levels_give_each_keys_printed_characters)
{
    const struct keymap *us = keymap_find("us"), *de = keymap_find("de");
    KCHECK(us != NULL && de != NULL);
    bool dead = true;
    KCHECK_EQ(keymap_level(us, KEY_A, 0, &dead), 'a');
    KCHECK(!dead);
    KCHECK_EQ(keymap_level(us, KEY_A, 1, NULL), 'A');
    KCHECK_EQ(keymap_level(us, KEY_2, 1, NULL), '@');
    KCHECK_EQ(keymap_level(us, KEY_2, 2, NULL), 0);             /* no AltGr level */
    KCHECK_EQ(keymap_level(de, KEY_Y, 0, NULL), 'z');
    KCHECK_EQ(keymap_level(de, KEY_Q, 2, NULL), '@');
    KCHECK_EQ(keymap_level(de, KEY_GRAVE, 0, &dead), '^');      /* a dead accent */
    KCHECK(dead);
    KCHECK_EQ(keymap_level(de, KEY_F1, 0, &dead), 0);
    KCHECK(!dead);
    KCHECK_EQ(keymap_level(us, KEY_COUNT, 0, &dead), 0);        /* out of range */
    KCHECK_EQ(keymap_level(us, KEY_A, 4, &dead), 0);
    KCHECK_EQ(keymap_level(NULL, KEY_A, 0, &dead), 0);
    KCHECK_EQ(keymap_keypad_decimal(us), '.');
    KCHECK_EQ(keymap_keypad_decimal(de), ',');
}

/*
 * password_rule.h - the rule every NEW password must meet (K1435, the
 * owner's decision through the coordinator, 31 December 2026; K997 (1)).
 *
 * WHAT. A new password - chosen at a change, given to a new account, set
 * by root or the account itself, or root's at a recovery - needs at least
 * PASSWORD_MIN_CHARACTERS (8) characters, counted as characters (UTF-8
 * code points, not bytes: "żółwiak" is 7), and may not be one of the most
 * common passwords below, compared ignoring the case of a-z ("Password"
 * is "password"). Control bytes and the length limit are the callers'
 * own checks (password_valid); root's built-in "toor" is refused as a
 * new password by the callers too, and set back to it (tests, a person)
 * it keeps its forced change at the next login.
 *
 * WHY HERE. The kernel (src/proc/accounts.c) and accountk
 * (user/programs/accountk/accounts.c) both apply it, and must agree to
 * the byte: one header, static inline, no allocation and no library
 * call, so it builds freestanding in the kernel and in user space alike.
 * Passwords that exist stay valid until their next change: only a NEW
 * password is judged, never one at login.
 *
 * WHY A SHORT LIST. A long list belongs in a real strength estimator
 * (zxcvbn-like, later); these are the handful that every guessing list
 * tries first and that meet the length, so the length alone lets them
 * through. Shorter common ones ("123456", "qwerty") already fail the
 * length.
 */
#ifndef LIB_PASSWORD_RULE_H
#define LIB_PASSWORD_RULE_H

#include <stdbool.h>
#include <stddef.h>

/* The least number of characters of a new password. (The app interface's
 * LOGIN_NEW_PASSWORD_MIN, src/abi/syscall.h, is frozen at the old 4 by
 * v1.lock - a locked value may never change - so the rule has its own
 * number here; programs judge a new password with password_rule_met.) */
#define PASSWORD_MIN_CHARACTERS 8

/* The rule in words, for every refusal that names it. */
#define PASSWORD_RULE_TEXT \
    "the password rule: at least 8 characters, and not one of the most common passwords"

/* How many characters (UTF-8 code points: every byte that doesn't
 * continue one, 10xxxxxx) the NUL-ended `password` holds. A broken
 * sequence counts its stray bytes as characters, never fewer. */
static inline size_t password_characters(const char *password)
{
    size_t n = 0;
    for (const unsigned char *c = (const unsigned char *)password; *c != '\0'; c++)
        n += (*c & 0xC0) != 0x80;
    return n;
}

/* Is `password` one of the most common ones (a-z case ignored)? */
static inline bool password_is_common(const char *password)
{
    static const char *const common[] = {
        "password", "password1", "password12", "password123", "passw0rd",
        "12345678", "123456789", "1234567890", "87654321", "11111111",
        "00000000", "12341234", "11223344", "qwertyuiop", "qwerty123",
        "qwertyui", "asdfghjk", "1q2w3e4r", "abcd1234", "abcdefgh",
        "iloveyou", "sunshine", "princess", "football", "baseball",
        "welcome1", "letmein1", "trustno1", "kovalen1", "kovalen123",
        "toortoor",
    };
    for (size_t i = 0; i < sizeof common / sizeof common[0]; i++) {
        const char *a = password, *b = common[i];
        while (*a != '\0' && *b != '\0') {
            char x = *a >= 'A' && *a <= 'Z' ? (char)(*a + 32) : *a;
            if (x != *b)
                break;
            a++;
            b++;
        }
        if (*a == '\0' && *b == '\0')
            return true;
    }
    return false;
}

/* Does `password` meet the rule (length in characters, not common)? */
static inline bool password_rule_met(const char *password)
{
    return password_characters(password) >= PASSWORD_MIN_CHARACTERS &&
           !password_is_common(password);
}

#endif

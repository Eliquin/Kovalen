/*
 * fuzz_appconf.c - app.conf, the file at the top of every app package
 * and installed app (tools/fuzz/net).
 *
 * It comes from whoever made the package: `install` (user/programs/
 * kondensar/install.c) reads it from the .kapp before anything is
 * unpacked, and the desktop's app list reads it from /InstalledApps. Both
 * use user/lib/appconf.c, built here unchanged.
 *
 * Input: the text of an app.conf. Checked:
 *   - appconf_parse never writes past its fields: each is NUL-terminated
 *     within its size; `why` is NUL-terminated, even one byte long;
 *   - what it accepts obeys the rules: a good name (no '/', no leading
 *     '.'), a program path inside the folder (no "..", not absolute), an
 *     icon that is such a path too, no control characters in any field;
 *   - a title or description it accepts is well-formed UTF-8 (checked
 *     here by a decoder of its own) with no character that draws as
 *     nothing or as a space other than U+0020 (the list below, written
 *     out again on purpose: K670 review), so no title can hide a
 *     character that makes it look like another app's;
 *   - the same text parses the same way again (no hidden state);
 *   - the kernel's own reader of the `network` line (src/security/
 *     apps_list.c, apps_conf_network: it decides whether the app gets
 *     sockets) never fails on, and agrees with, every file this parser
 *     accepts - a file the installer let in can't mean one thing to the
 *     installer and another to the kernel; on any other input it answers
 *     a known value or -EINVAL, and never reads out of bounds.
 */
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include "fuzz_net.h"
#include "appconf.h"
#include "security/apps.h"
#include "abi/errno.h"

const char *fuzz_target_name = "appconf";

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "appconf: broken promise: %s\n", #c); abort(); } } while (0)

static bool terminated(const char *field, size_t size)
{
    return memchr(field, '\0', size) != NULL;
}

static bool printable(const char *s)
{
    for (; *s; s++)
        if ((unsigned char)*s < 0x20 || *s == 0x7f)
            return false;
    return true;
}

/* The UTF-8 rules, again: shortest form, no surrogates, at most
 * U+10FFFF, nothing cut off; and none of the invisible characters. */
static bool hidden(uint32_t c)
{
    return c < 0x20 || (c >= 0x7F && c <= 0xA0) || c == 0xAD || c == 0x34F || c == 0x61C ||
           c == 0x115F || c == 0x1160 || c == 0x17B4 || c == 0x17B5 || c == 0x180E ||
           (c >= 0x2000 && c <= 0x200F) || (c >= 0x2028 && c <= 0x202F) ||
           (c >= 0x205F && c <= 0x206F) || c == 0x3000 || c == 0x3164 ||
           (c >= 0xFE00 && c <= 0xFE0F) || c == 0xFEFF || c == 0xFFA0 ||
           (c >= 0xFFF0 && c <= 0xFFFB) || (c >= 0x1BCA0 && c <= 0x1BCA3) ||
           (c >= 0xE0000 && c <= 0xE0FFF);
}

static bool shown_safely(const char *text)
{
    const unsigned char *s = (const unsigned char *)text;
    while (*s) {
        uint32_t c;
        int n;
        if (s[0] < 0x80) { c = s[0]; n = 1; }
        else if ((s[0] & 0xE0) == 0xC0) { c = s[0] & 0x1F; n = 2; }
        else if ((s[0] & 0xF0) == 0xE0) { c = s[0] & 0x0F; n = 3; }
        else if ((s[0] & 0xF8) == 0xF0) { c = s[0] & 0x07; n = 4; }
        else return false;
        for (int i = 1; i < n; i++) {
            if ((s[i] & 0xC0) != 0x80)
                return false;           /* also stops at the NUL */
            c = c << 6 | (s[i] & 0x3F);
        }
        static const uint32_t least[5] = { 0, 0, 0x80, 0x800, 0x10000 };
        if (c < least[n] || (c >= 0xD800 && c <= 0xDFFF) || c > 0x10FFFF || hidden(c))
            return false;
        s += n;
    }
    return true;
}

static bool path_inside(const char *p)
{
    return p[0] != '/' && p[0] != '.' && strstr(p, "/.") == NULL && strstr(p, "//") == NULL;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    char *text = malloc(size ? size : 1);
    if (text == NULL)
        abort();
    memcpy(text, data, size);

    static struct appconf conf, again;
    memset(&conf, 0x55, sizeof conf);
    char why[96];
    memset(why, 0x55, sizeof why);
    int r = appconf_parse(text, size, &conf, why, sizeof why);
    CHECK(r == 0 || r == -1);
    if (r < 0) {
        CHECK(terminated(why, sizeof why) && why[0] != '\0');
    } else {
        CHECK(size <= APPCONF_MAX);
        CHECK(terminated(conf.name, sizeof conf.name));
        CHECK(terminated(conf.version, sizeof conf.version));
        CHECK(terminated(conf.program, sizeof conf.program));
        CHECK(terminated(conf.title, sizeof conf.title));
        CHECK(terminated(conf.icon, sizeof conf.icon));
        CHECK(terminated(conf.description, sizeof conf.description));
        CHECK(appconf_name_ok(conf.name) && strchr(conf.name, '/') == NULL);
        CHECK(appconf_path_ok(conf.program) && path_inside(conf.program));
        CHECK(conf.icon[0] == '\0' || (appconf_path_ok(conf.icon) && path_inside(conf.icon)));
        CHECK(conf.version[0] != '\0' && conf.title[0] != '\0');
        CHECK(printable(conf.version) && printable(conf.title) && printable(conf.description));
        CHECK(shown_safely(conf.title) && shown_safely(conf.description));
    }
    /* Again, with a one-byte `why`, and with none. */
    char tiny[1] = { 'x' };
    CHECK(appconf_parse(text, size, &again, tiny, sizeof tiny) == r);
    CHECK(r == 0 || tiny[0] == '\0');
    CHECK(appconf_parse(text, size, &again, NULL, 0) == r);
    if (r == 0)
        CHECK(strcmp(conf.name, again.name) == 0 && strcmp(conf.program, again.program) == 0 &&
              strcmp(conf.title, again.title) == 0 && strcmp(conf.icon, again.icon) == 0 &&
              strcmp(conf.version, again.version) == 0 &&
              strcmp(conf.description, again.description) == 0);
    int network = apps_conf_network(text, size);
    CHECK(network == -EINVAL || network == APPS_NETWORK_UNDECLARED ||
          network == APPS_NETWORK_YES || network == APPS_NETWORK_NO);
    if (r == 0) {
        CHECK(conf.network <= APPCONF_NETWORK_NO);
        CHECK(conf.category < APPCONF_CATEGORY_COUNT &&
              appconf_category_word(conf.category) != NULL);
        CHECK(network == (int)conf.network);
    }
    free(text);
    return 0;
}

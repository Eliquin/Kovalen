/*
 * app_names.c - the headline name of a kernel subject (app_catalog.h,
 * NAMING A SUBJECT; K670, the owner's option B).
 *
 * An installed app is named by its app.conf title only when that title
 * can't pass for anything else the person might see named the same way.
 * The question window has a verified line under its headline; the
 * indicator pill has room for the name alone, so the name itself must be
 * safe to show. Titles are compared by what they LOOK like (a visible
 * skeleton), not by their bytes: "Camera" with a hidden character after
 * it, or with a no-break space, is still "Camera" to a person (K670
 * review), and so is "Саmera" with Cyrillic letters that look Latin
 * (K730). appconf_parse already refuses invisible characters in a title;
 * this is the second line, for anything that gets past it.
 */
#include "app_catalog.h"
#include "kovalen.h"
#include "gfx/font.h"

/* The longest skeleton kept: a title is at most APPCONF_TITLE_MAX bytes,
 * and folding never makes a character longer. */
#define SKELETON_MAX (APPCONF_TITLE_MAX + 1)

/* Words that name the system itself, or that this file prints for a
 * subject of its own: an app may not be titled any of them. Compared as
 * skeletons. */
static const char *const reserved[] = {
    "kernel", "a program", "kovalen", "kovalen security", "kovalen system", "system",
    "security", "root", "administrator", "admin", "the system",
};

/* Characters that show as a plain space: a run of them is one space. */
static bool is_space(uint32_t c)
{
    return c == ' ' || c == '\t' || c == 0xA0 || c == 0x1680 || (c >= 0x2000 && c <= 0x200A) ||
           c == 0x202F || c == 0x205F || c == 0x3000;
}

/* Upper to lower case for the scripts the fonts carry: ASCII, Latin-1,
 * Greek and Cyrillic capitals. Others are compared as they are. */
static uint32_t fold(uint32_t c)
{
    if (c >= 'A' && c <= 'Z')
        return c + 32;
    if (c >= 0xC0 && c <= 0xDE && c != 0xD7)
        return c + 32;
    if (c >= 0x391 && c <= 0x3A9 && c != 0x3A2)
        return c + 32;
    if (c >= 0x410 && c <= 0x42F)
        return c + 32;
    if (c >= 0x400 && c <= 0x40F)
        return c + 80;
    return c;
}

/* K730: letters of another script that look like Latin ones, mapped to
 * the Latin letter before folding - so "Саmera" (Cyrillic С and а) has
 * the skeleton of "Camera". A subset of Unicode TR39's confusables for
 * the Greek and Cyrillic letters the fonts carry, capitals and small
 * letters each mapped to what they look like (Greek Ν is N, its small ν
 * is v). Letters that look like nothing Latin are left as they are. */
static uint32_t confusable(uint32_t c)
{
    static const struct { uint16_t from; char to; } map[] = {
        /* Greek capitals and small letters */
        { 0x391, 'A' }, { 0x392, 'B' }, { 0x395, 'E' }, { 0x396, 'Z' }, { 0x397, 'H' },
        { 0x399, 'I' }, { 0x39A, 'K' }, { 0x39C, 'M' }, { 0x39D, 'N' }, { 0x39F, 'O' },
        { 0x3A1, 'P' }, { 0x3A4, 'T' }, { 0x3A5, 'Y' }, { 0x3A7, 'X' },
        { 0x3B1, 'a' }, { 0x3B3, 'y' }, { 0x3B9, 'i' }, { 0x3BA, 'k' }, { 0x3BD, 'v' },
        { 0x3BF, 'o' }, { 0x3C1, 'p' }, { 0x3C4, 't' }, { 0x3C5, 'u' }, { 0x3C7, 'x' },
        /* Cyrillic */
        { 0x405, 'S' }, { 0x406, 'I' }, { 0x408, 'J' }, { 0x410, 'A' }, { 0x412, 'B' },
        { 0x415, 'E' }, { 0x41A, 'K' }, { 0x41C, 'M' }, { 0x41D, 'H' }, { 0x41E, 'O' },
        { 0x420, 'P' }, { 0x421, 'C' }, { 0x422, 'T' }, { 0x423, 'Y' }, { 0x425, 'X' },
        { 0x430, 'a' }, { 0x435, 'e' }, { 0x43A, 'k' }, { 0x43E, 'o' }, { 0x440, 'p' },
        { 0x441, 'c' }, { 0x443, 'y' }, { 0x445, 'x' }, { 0x455, 's' }, { 0x456, 'i' },
        { 0x458, 'j' }, { 0x4BB, 'h' }, { 0x4CF, 'l' }, { 0x501, 'd' },
        /* Latin look-alikes of Latin */
        { 0x131, 'i' },                 /* dotless i */
    };
    for (size_t k = 0; k < sizeof map / sizeof map[0]; k++)
        if (map[k].from == c)
            return (uint32_t)(unsigned char)map[k].to;
    return c;
}

/* Does the desktop draw character c as something you can see, in each
 * font a name is shown in (the pill and the flyout: Sans 11 and 13; the
 * question window's headline: Sans Bold 13 and Sans 20)? A character a
 * font has no glyph for, or whose glyph doesn't move the pen, counts as
 * not seen: dropping it can only make two titles MORE alike, and a title
 * like another one falls back to the installed name. */
static bool drawn_visibly(uint32_t c)
{
    static const struct { enum gfx_font_style style; int32_t size; } shown_in[] = {
        { GFX_FONT_SANS, 11 }, { GFX_FONT_SANS, 13 }, { GFX_FONT_SANS_BOLD, 13 },
        { GFX_FONT_SANS, 20 },
    };
    if (appconf_invisible(c))
        return false;
    for (size_t i = 0; i < sizeof shown_in / sizeof shown_in[0]; i++) {
        const struct gfx_font *font = gfx_font_get(shown_in[i].style, shown_in[i].size);
        if (!gfx_font_has(font, c) || gfx_font_glyph(font, c)->advance <= 0)
            return false;
    }
    return true;
}

/*
 * What `text` looks like, into out[SKELETON_MAX] as UTF-8: characters
 * drawn as nothing dropped, every run of spaces one space, none at the
 * ends, letters in lower case. Malformed UTF-8 reads as U+FFFD, as the
 * fonts draw it.
 */
static void skeleton(const char *text, char *out)
{
    const char *p = text, *end = text + strlen(text);
    size_t n = 0;
    bool space = false;
    while (p < end) {
        uint32_t c = gfx_utf8_next(&p, end);
        if (is_space(c)) {
            space = n > 0;
            continue;
        }
        c = confusable(c);          /* before the font's say: it may lack the script */
        if (!drawn_visibly(c))
            continue;
        char bytes[4];
        size_t length = gfx_utf8_encode(fold(c), bytes);
        if (n + (space ? 1 : 0) + length >= SKELETON_MAX)
            break;                  /* can't happen for a title: still bounded */
        if (space)
            out[n++] = ' ';
        space = false;
        memcpy(out + n, bytes, length);
        n += length;
    }
    out[n] = '\0';
}

static bool same_look(const char *skel, const char *other)
{
    char b[SKELETON_MAX];
    skeleton(other, b);
    return strcmp(skel, b) == 0;
}

/* Is there a program /bin/SKEL? Its subject "bin:SKEL" is shown as SKEL
 * (portalk, desktop, sessionk: the system's own programs that are not in
 * the Applications list). Only a plain program name is looked up. */
static bool a_system_program(const char *skel)
{
    size_t n = strlen(skel);
    if (n == 0 || n > 40 || skel[0] == '.')
        return false;
    for (size_t i = 0; i < n; i++) {
        char ch = skel[i];
        if (!((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '-' || ch == '_' ||
              ch == '.'))
            return false;
    }
    char path[64];
    snprintf(path, sizeof path, "/bin/%s", skel);
    struct file_info info;
    return file_stat(path, &info) == 0;
}

/*
 * May installed app `a` be named by its title? Not when the title looks
 * empty, or looks like any other name the person may see for a program:
 * a built-in app's title or program, another installed app's title or
 * installed name (an app whose app.conf failed is named by that), a
 * program of the system's own in /bin, or a word for the system itself
 * (`reserved`). Then the installed name is shown (option B).
 */
static bool title_is_its_own(const struct app_catalog *c, const struct app_catalog_app *a)
{
    char skel[SKELETON_MAX];
    skeleton(a->title, skel);
    if (skel[0] == '\0')
        return false;
    const struct app_catalog_builtin *builtins;
    size_t count = app_catalog_builtins(&builtins);
    for (size_t i = 0; i < count; i++)
        if (same_look(skel, builtins[i].title) ||
            (builtins[i].program != NULL && same_look(skel, builtins[i].program)))
            return false;
    for (size_t i = 0; i < sizeof reserved / sizeof reserved[0]; i++)
        if (strcmp(skel, reserved[i]) == 0)
            return false;
    for (int i = 0; i < c->count; i++)
        if (&c->apps[i] != a &&
            (same_look(skel, c->apps[i].title) || same_look(skel, c->apps[i].name)))
            return false;
    for (int i = 0; i < c->seen_count && i < APP_CATALOG_INSTALLED_MAX; i++)
        if (strcmp(c->seen_name[i], a->name) != 0 && same_look(skel, c->seen_name[i]))
            return false;
    return !a_system_program(skel);
}

const char *app_catalog_titled(const struct app_catalog *c, const char *name)
{
    const struct app_catalog_app *a = app_catalog_find(c, name);
    return a != NULL && title_is_its_own(c, a) ? a->title : NULL;
}

void app_catalog_subject_name(const struct app_catalog *c, const char *subject, char *out,
                              size_t size)
{
    if (size == 0)
        return;
    const char *name = subject;
    if (strncmp(subject, "bin:", 4) == 0) {
        name = subject + 4;
        const struct app_catalog_builtin *builtins;
        size_t count = app_catalog_builtins(&builtins);
        for (size_t i = 0; i < count; i++)
            if (builtins[i].program != NULL && strcmp(builtins[i].program, name) == 0) {
                name = builtins[i].title;
                break;
            }
    } else if (strncmp(subject, "app:", 4) == 0) {
        name = subject + 4;
        const char *title = app_catalog_titled(c, name);
        if (title != NULL) {
            /* Shown without the spaces around it (its look, not its bytes:
             * appconf allows plain spaces only). */
            while (*title == ' ')
                title++;
            size_t n = strlen(title);
            while (n > 0 && title[n - 1] == ' ')
                n--;
            snprintf(out, size, "%.*s", (int)n, title);
            return;
        }
    } else if (strncmp(subject, "path:", 5) == 0) {
        const char *slash = strrchr(subject + 5, '/');
        name = slash != NULL && slash[1] != '\0' ? slash + 1 : subject + 5;
    }
    snprintf(out, size, "%s", name[0] != '\0' ? name : "A program");
}

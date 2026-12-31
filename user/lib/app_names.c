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
 *
 * Latin look-alikes of Latin count too (audit 14): in the Sans the pill
 * and the question window use, a capital I, a small l and a 1 are each a
 * plain stroke, and "rn" reads as "m" - so "TerminaI", "Carnera", "Fi1es"
 * and "Adrnin" are Terminal, Camera, Files and Admin to a person. The
 * skeleton follows Unicode TR39's idea (one letter for each class of
 * look-alikes, and look-alike letter PAIRS as the one letter they pass
 * for). Mapping more than needed only ever makes two titles more alike -
 * the safe direction: such a title falls back to the installed name.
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
        /* Latin look-alikes of Latin (audit 14): the strokes I l 1 | and
         * their kin are one letter, l; 0 is o. Applied before folding, so
         * the capitals map too (fold would make I an i). */
        { 0x131, 'l' },                 /* dotless i                       */
        { 'I', 'l' }, { 'i', 'l' }, { '1', 'l' }, { '|', 'l' }, { '!', 'l' },
        { 0x1C0, 'l' },                 /* Latin letter dental click ǀ     */
        { 0xA6, 'l' },                  /* broken bar ¦                    */
        { 0xCC, 'l' }, { 0xCD, 'l' }, { 0xCE, 'l' }, { 0xCF, 'l' },   /* Ì Í Î Ï */
        { 0xEC, 'l' }, { 0xED, 'l' }, { 0xEE, 'l' }, { 0xEF, 'l' },   /* ì í î ï */
        { '0', 'o' },
    };
    for (size_t k = 0; k < sizeof map / sizeof map[0]; k++)
        if (map[k].from == c) {
            c = (uint32_t)(unsigned char)map[k].to;
            /* Greek and Cyrillic I and i (and the Latin ones) join l. */
            return c == 'I' || c == 'i' ? 'l' : c;
        }
    return c;
}

/* Letter pairs that read as one letter (TR39's "rn" -> "m"), on a skeleton
 * already folded and mapped: rn is m, vv is w, cl (and so cI, c1) is d.
 * In place, left to right; the result is never longer. */
static void join_pairs(char *s)
{
    static const struct { char a, b, to; } pairs[] = {
        { 'r', 'n', 'm' }, { 'v', 'v', 'w' }, { 'c', 'l', 'd' },
    };
    size_t r = 0, w = 0;
    while (s[r] != '\0') {
        bool joined = false;
        for (size_t k = 0; k < sizeof pairs / sizeof pairs[0]; k++)
            if (s[r] == pairs[k].a && s[r + 1] == pairs[k].b) {
                s[w++] = pairs[k].to;
                r += 2;
                joined = true;
                break;
            }
        if (!joined)
            s[w++] = s[r++];
    }
    s[w] = '\0';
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
 * fonts draw it. With `alike`, look-alikes are one letter too (confusable,
 * join_pairs) - what two titles are compared by; without, only spaces,
 * invisible characters and case - a real program name to look up.
 */
static void skeleton_of(const char *text, char *out, bool alike)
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
        if (alike)
            c = confusable(c);      /* before the font's say: it may lack the script */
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
    if (alike)
        join_pairs(out);
}

static void skeleton(const char *text, char *out)
{
    skeleton_of(text, out, true);
}

static bool same_look(const char *skel, const char *other)
{
    char b[SKELETON_MAX];
    skeleton(other, b);
    return strcmp(skel, b) == 0;
}

/* The look (skeleton) of every program in /bin, read once: the system's
 * programs come with the system image and don't change while a program
 * runs. NULL until read, or if it couldn't be (then only the plain name
 * is looked up, as before). */
static char (*bin_looks)[SKELETON_MAX];
static int bin_look_count;
static bool bin_looks_tried;

static void read_bin_looks(void)
{
    bin_looks_tried = true;
    int h = file_open("/bin", FILE_READ | FILE_DIRECTORY);
    if (h < 0)
        return;
    int capacity = 0, count = 0;
    char (*looks)[SKELETON_MAX] = NULL;
    struct file_entry entry;
    int r;
    while ((r = dir_read(h, &entry)) == 1) {
        if (entry.name[0] == '.' || entry.type == FILE_TYPE_DIR)
            continue;
        if (count == capacity) {
            int grown_to = capacity == 0 ? 128 : capacity * 2;
            if (grown_to > 4096)
                break;                  /* a sane /bin is far smaller      */
            char (*grown)[SKELETON_MAX] = realloc(looks, (size_t)grown_to * sizeof *grown);
            if (grown == NULL) {
                r = -ENOMEM;
                break;
            }
            looks = grown;
            capacity = grown_to;
        }
        skeleton(entry.name, looks[count]);
        if (looks[count][0] != '\0')
            count++;
    }
    handle_close(h);
    if (r < 0) {
        free(looks);                    /* half a list would hide a name   */
        return;
    }
    bin_looks = looks;
    bin_look_count = count;
}

/* Is there a program /bin/NAME (its plain skeleton), or one that looks
 * like `skel`? Its subject "bin:NAME" is shown as NAME (portalk, desktop,
 * sessionk: the system's own programs that are not in the Applications
 * list). */
static bool a_system_program(const char *plain, const char *skel)
{
    if (!bin_looks_tried)
        read_bin_looks();
    for (int i = 0; i < bin_look_count; i++)
        if (strcmp(bin_looks[i], skel) == 0)
            return true;
    const char *name = plain;
    size_t n = strlen(name);
    if (n == 0 || n > 40 || name[0] == '.')
        return false;
    for (size_t i = 0; i < n; i++) {
        char ch = name[i];
        if (!((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '-' || ch == '_' ||
              ch == '.'))
            return false;
    }
    char path[64];
    snprintf(path, sizeof path, "/bin/%s", name);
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
        if (same_look(skel, reserved[i]))
            return false;
    for (int i = 0; i < c->count; i++)
        if (&c->apps[i] != a &&
            (same_look(skel, c->apps[i].title) || same_look(skel, c->apps[i].name)))
            return false;
    for (int i = 0; i < c->seen_count && i < APP_CATALOG_INSTALLED_MAX; i++)
        if (strcmp(c->seen_name[i], a->name) != 0 && same_look(skel, c->seen_name[i]))
            return false;
    char plain[SKELETON_MAX];
    skeleton_of(a->title, plain, false);
    return !a_system_program(plain, skel);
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

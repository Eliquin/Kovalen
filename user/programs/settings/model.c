/*
 * model.c - the Settings app's pure computation.
 *
 * Nothing here draws or makes a system call: these functions only turn
 * numbers and text into other numbers and text. That keeps them easy to
 * check - `settings --selftest` (selftest.c) feeds them known cases - and
 * keeps the pages short.
 *
 * READING A SHELL
 * The Users and Keyboard pages get some things done by a shell (shell.c),
 * the way a person would type them in the Terminal. A program reading a
 * shell has to recognise its questions from the text alone, as the Unix
 * tool `expect` does: the shell prints "New password: " and then waits.
 * So the questions are recognised by how the output ENDS, after the
 * colour codes are taken out - never by where in the output they are,
 * which depends on how the text happened to arrive in pieces.
 */
#include "settingsapp.h"

/* ------------------------------------------------------------- search -- */

static char lower(char c)
{
    return c >= 'A' && c <= 'Z' ? (char)(c - 'A' + 'a') : c;
}

bool text_contains(const char *text, const char *query)
{
    size_t n = strlen(query);
    if (n == 0)
        return true;
    for (const char *p = text; *p != '\0'; p++) {
        size_t i = 0;
        while (i < n && p[i] != '\0' && lower(p[i]) == lower(query[i]))
            i++;
        if (i == n)
            return true;
    }
    return false;
}

bool page_matches(const char *name, const char *keywords, const char *query, char *hint,
                  size_t hint_size)
{
    if (hint_size > 0)
        hint[0] = '\0';
    if (text_contains(name, query))
        return true;
    /* Each keyword in turn: copy it out of the '|' list and look in it. */
    const char *p = keywords;
    while (p != NULL && *p != '\0') {
        const char *end = p;
        while (*end != '\0' && *end != '|')
            end++;
        char word[64];
        size_t length = (size_t)(end - p) < sizeof word - 1 ? (size_t)(end - p) : sizeof word - 1;
        memcpy(word, p, length);
        word[length] = '\0';
        if (length > 0 && text_contains(word, query)) {
            if (hint_size > 0)
                strlcpy(hint, word, hint_size);
            return true;
        }
        p = *end == '|' ? end + 1 : end;
    }
    return false;
}

/* ----------------------------------------------------------- calendar -- */

int calendar_first_weekday(int32_t year, int month)
{
    struct date_time dt = { year, (uint8_t)month, 1, 0, 0, 0, 0 };
    struct date_time back;
    time_from_unix(time_to_unix(&dt), &back);   /* fills in the weekday */
    return back.weekday == 0 ? 7 : back.weekday;  /* Sunday is the 7th day */
}

int calendar_rows(int32_t year, int month)
{
    int cells = calendar_first_weekday(year, month) - 1 + time_days_in_month(year, (uint8_t)month);
    return (cells + 6) / 7;
}

void month_step(int32_t *year, int *month, int delta)
{
    int m = *month - 1 + delta;
    int32_t y = *year;
    while (m < 0) {
        m += 12;
        y--;
    }
    while (m >= 12) {
        m -= 12;
        y++;
    }
    *year = y;
    *month = m + 1;
}

/* -------------------------------------------------------------- sizes -- */

void format_size(uint64_t bytes, char *out, size_t size)
{
    static const char *const units[] = { "bytes", "KB", "MB", "GB", "TB" };
    int unit = 0;
    uint64_t div = 1;
    while (unit < 4 && bytes / div >= 1024) {
        div *= 1024;
        unit++;
    }
    if (unit == 0) {
        snprintf(out, size, "%u bytes", (unsigned)bytes);
        return;
    }
    /* Tenths of the unit, rounded - in integers, so the answer is exact
     * and can't overflow (the remainder is below div <= 2^40). */
    uint64_t tenths = bytes / div * 10 + (bytes % div * 10 + div / 2) / div;
    if ((tenths + 5) / 10 >= 1024 && unit < 4) {
        /* 1023.99 KB rounds to 1024 KB: say 1 MB instead. */
        unit++;
        tenths = 10;
    }
    if (tenths >= 100 || tenths % 10 == 0)
        snprintf(out, size, "%u %s", (unsigned)((tenths + 5) / 10), units[unit]);
    else
        snprintf(out, size, "%u.%u %s", (unsigned)(tenths / 10), (unsigned)(tenths % 10),
                 units[unit]);
}

static size_t add_part(char *out, size_t size, size_t used, uint64_t n, const char *unit)
{
    if (used >= size)
        return used;
    return used + snprintf(out + used, size - used, "%s%u %s%s", used > 0 ? ", " : "",
                           (unsigned)n, unit, n == 1 ? "" : "s");
}

void format_duration(uint64_t ms, char *out, size_t size)
{
    uint64_t s = ms / 1000;
    uint64_t days = s / 86400, hours = s / 3600 % 24, minutes = s / 60 % 60, seconds = s % 60;
    size_t used = 0;
    if (size > 0)
        out[0] = '\0';
    /* The two biggest units that are there, as people say it. */
    if (days > 0) {
        used = add_part(out, size, used, days, "day");
        if (hours > 0)
            add_part(out, size, used, hours, "hour");
    } else if (hours > 0) {
        used = add_part(out, size, used, hours, "hour");
        if (minutes > 0)
            add_part(out, size, used, minutes, "minute");
    } else if (minutes > 0) {
        used = add_part(out, size, used, minutes, "minute");
        if (seconds > 0)
            add_part(out, size, used, seconds, "second");
    } else {
        add_part(out, size, used, seconds, "second");
    }
}

uint32_t usage_permille(uint64_t total, uint64_t free)
{
    if (total == 0)
        return 0;
    if (free > total)
        free = total;
    uint64_t used = total - free;
    /* used * 1000 could overflow for huge disks: divide first then. */
    if (used > UINT64_MAX / 1000)
        return (uint32_t)(used / (total / 1000));
    return (uint32_t)(used * 1000 / total);
}

/* ----------------------------------------------------------- accounts -- */

bool account_name_ok(const char *name)
{
    static const char *const reserved[] = {
        "root", "nobody", "login", "admin", "administrator", "system", "home", "user",
        "users", "guest", "settings",
    };
    size_t n = strlen(name);
    if (n == 0 || n >= ACCOUNT_NAME_MAX)
        return false;
    if (!((name[0] >= 'a' && name[0] <= 'z') || name[0] == '_'))
        return false;
    for (size_t i = 1; i < n; i++) {
        char c = name[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-'))
            return false;
    }
    for (size_t i = 0; i < sizeof reserved / sizeof reserved[0]; i++)
        if (strcmp(name, reserved[i]) == 0)
            return false;
    return true;
}

/* ---------------------------------------------------------- wallpaper -- */

void wallpaper_geometry(int32_t image_w, int32_t image_h, int32_t screen_w, int32_t screen_h,
                        const char *fit, struct gfx_rect *src, struct gfx_rect *dst)
{
    *src = gfx_rect_make(0, 0, image_w, image_h);
    *dst = gfx_rect_make(0, 0, screen_w, screen_h);
    if (image_w <= 0 || image_h <= 0 || screen_w <= 0 || screen_h <= 0)
        return;
    /* Compare the shapes without dividing: image_w / image_h against
     * screen_w / screen_h, cross-multiplied. */
    int64_t lhs = (int64_t)image_w * screen_h;
    int64_t rhs = (int64_t)image_h * screen_w;
    if (strcmp(fit, "stretch") == 0)
        return;
    if (strcmp(fit, "fit") == 0) {
        if (lhs > rhs) {                /* wider: bands above and below */
            int32_t h = (int32_t)(rhs / image_w);
            *dst = gfx_rect_make(0, (screen_h - h) / 2, screen_w, h);
        } else if (lhs < rhs) {         /* taller: bands left and right */
            int32_t w = (int32_t)(lhs / image_h);
            *dst = gfx_rect_make((screen_w - w) / 2, 0, w, screen_h);
        }
        return;
    }
    /* fill: cut the image to the screen's shape, from its middle. */
    if (lhs > rhs) {
        int32_t w = (int32_t)(rhs / screen_h);
        *src = gfx_rect_make((image_w - w) / 2, 0, w, image_h);
    } else if (lhs < rhs) {
        int32_t h = (int32_t)(lhs / screen_w);
        *src = gfx_rect_make(0, (image_h - h) / 2, image_w, h);
    }
}

/* -------------------------------------------------------------- shell -- */

size_t transcript_clean(char *text, size_t length, size_t *pending)
{
    size_t out = 0, i = 0;
    *pending = 0;
    while (i < length) {
        unsigned char c = (unsigned char)text[i];
        if (c == 0x1B) {
            /* ESC [ parameters... final byte (0x40-0x7E): a "CSI"
             * sequence (colours, cursor moves). ESC + one other byte:
             * a short one. */
            size_t j = i + 1;
            if (j < length && text[j] == '[') {
                j++;
                while (j < length && !((unsigned char)text[j] >= 0x40 &&
                                       (unsigned char)text[j] <= 0x7E))
                    j++;
                if (j >= length) {          /* cut off: finish it next time */
                    memmove(text + out, text + i, length - i);
                    *pending = length - i;
                    return out + *pending;
                }
                i = j + 1;
            } else if (j < length) {
                i = j + 1;
            } else {
                memmove(text + out, text + i, 1);
                *pending = 1;
                return out + 1;
            }
            continue;
        }
        if (c == '\r') {
            i++;
            continue;
        }
        if (c == '\b') {                /* the line editor stepping back */
            if (out > 0 && text[out - 1] != '\n')
                out--;
            i++;
            continue;
        }
        text[out++] = (char)c;
        i++;
    }
    return out;
}

static bool ends_with(const char *text, size_t length, const char *suffix)
{
    size_t n = strlen(suffix);
    return length >= n && memcmp(text + length - n, suffix, n) == 0;
}

enum prompt prompt_at_end(const char *text, size_t length)
{
    if (ends_with(text, length, "Current password: "))
        return PROMPT_CURRENT;
    if (ends_with(text, length, "root's password: "))
        return PROMPT_ADMIN;
    if (ends_with(text, length, "New password: "))
        return PROMPT_NEW;
    if (ends_with(text, length, "The same again: "))
        return PROMPT_AGAIN;
    if (ends_with(text, length, "password: "))
        return PROMPT_OTHER;
    /* The command prompt: "alice@learnos> " or, for root, "root@learnos# "
     * - on a line of its own. */
    if (ends_with(text, length, "@learnos> ") || ends_with(text, length, "@learnos# ")) {
        size_t start = length;
        while (start > 0 && text[start - 1] != '\n')
            start--;
        const char *line = text + start;
        size_t n = length - start;
        /* A name is a-z 0-9 _ - only: anything else means this was not
         * a prompt but a line that happens to end the same way. */
        for (size_t i = 0; i + 10 < n; i++) {
            char c = line[i];
            if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-'))
                return PROMPT_NONE;
        }
        return n > 10 ? PROMPT_SHELL : PROMPT_NONE;
    }
    return PROMPT_NONE;
}

/* "alice@learnos> passwd": a prompt with the command typed after it. */
static bool is_command_line(const char *line, size_t n)
{
    for (size_t i = 0; i + 10 <= n; i++)
        if (memcmp(line + i, "@learnos> ", 10) == 0 || memcmp(line + i, "@learnos# ", 10) == 0)
            return true;
    return false;
}

void transcript_answer(const char *text, size_t length, char *out, size_t size)
{
    if (size > 0)
        out[0] = '\0';
    /* Walk the lines backwards, skipping the final prompt and empty
     * lines; the first other line is the answer. Prompt lines with an
     * answer typed after them ("New password: ") are skipped too. */
    size_t end = length;
    while (end > 0) {
        size_t start = end;
        while (start > 0 && text[start - 1] != '\n')
            start--;
        size_t n = end - start;
        const char *line = text + start;
        bool skip = n == 0 || prompt_at_end(line, n) != PROMPT_NONE ||
                    is_command_line(line, n);
        if (!skip) {
            /* A line of spaces only says nothing either. */
            skip = true;
            for (size_t i = 0; i < n; i++)
                if (line[i] != ' ')
                    skip = false;
        }
        if (!skip) {
            size_t copy = n < size - 1 ? n : size - 1;
            memcpy(out, line, copy);
            out[copy] = '\0';
            return;
        }
        if (start == 0)
            break;
        end = start - 1;
    }
}

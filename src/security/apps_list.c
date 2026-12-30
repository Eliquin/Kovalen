/*
 * apps_list.c - the list of installed apps, as text (apps.h has the
 * format), and the rules for names. Nothing here touches the kernel: the
 * host fuzzer (tools/fuzz/net/fuzz_applist.c) builds this file as it is.
 *
 * STRICT ON PURPOSE
 * The list decides what may run. A file that is not exactly what
 * apps_list_format writes - a '\r', a space for a TAB, an upper-case hex
 * digit, a duplicate name, a missing last newline - is refused as a whole:
 * then no installed app runs (the system's own programs in /bin are not
 * affected), and installing an app again writes a good list.
 */
#include "security/apps.h"
#include "abi/errno.h"
#include "abi/security.h"           /* SECURITY_REQUEST_DATA_MAX */
#include "lib/string.h"

static bool lower_hex(char c)
{
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
}

static int hex_value(char c)
{
    return c <= '9' ? c - '0' : c - 'a' + 10;
}

bool apps_name_ok(const char *name)
{
    size_t n = 0;
    for (; name[n] != '\0'; n++) {
        char c = name[n];
        bool alnum = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
        if (!alnum && !(n > 0 && (c == '-' || c == '_')))
            return false;
        if (n == APPS_NAME_MAX)
            return false;
    }
    return n > 0;
}

bool apps_gen_ok(const char *gen)
{
    size_t n = 0;
    for (; gen[n] != '\0'; n++)
        if (n == APPS_GEN_DIGITS || !lower_hex(gen[n]))
            return false;
    return n == APPS_GEN_DIGITS;
}

bool apps_program_ok(const char *program)
{
    size_t n = 0, parts = 1, part = 0;
    for (; program[n] != '\0'; n++) {
        char c = program[n];
        if (n == APPS_PROGRAM_MAX)
            return false;
        if (c == '/') {
            if (part == 0 || ++parts > 4)
                return false;
            part = 0;
            continue;
        }
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                  c == '.' || c == '_' || c == '-';
        if (!ok || (part == 0 && c == '.'))
            return false;
        part++;
    }
    return n > 0 && part > 0;
}

bool apps_part_ok(const char *part, size_t length)
{
    if (length == 0 || length > 255)
        return false;
    if ((length == 1 && part[0] == '.') || (length == 2 && part[0] == '.' && part[1] == '.'))
        return false;
    for (size_t i = 0; i < length; i++) {
        unsigned char c = (unsigned char)part[i];
        if (c < 0x20 || c == 0x7f || c == '/')
            return false;
    }
    return true;
}

/* Copy field [start, end) of `line` into out (capacity size): false if it
 * doesn't fit. */
static bool take(const char *start, const char *end, char *out, size_t size)
{
    size_t n = (size_t)(end - start);
    if (n >= size)
        return false;
    memcpy(out, start, n);
    out[n] = '\0';
    return true;
}

static int parse_app(const char *line, size_t length, struct app_entry *e)
{
    const char *field[5], *field_end[5];
    const char *p = line, *end = line + length;
    for (int f = 0; f < 5; f++) {
        field[f] = p;
        while (p < end && *p != '\t')
            p++;
        field_end[f] = p;
        if (f < 4) {
            if (p == end)
                return -EINVAL;
            p++;
        }
    }
    if (p != end)
        return -EINVAL;                     /* (a sixth field)             */
    if ((size_t)(field_end[0] - field[0]) != 3 || memcmp(field[0], "app", 3) != 0)
        return -EINVAL;
    memset(e, 0, sizeof *e);
    if (!take(field[1], field_end[1], e->name, sizeof e->name) || !apps_name_ok(e->name))
        return -EINVAL;
    if (!take(field[2], field_end[2], e->gen, sizeof e->gen) || !apps_gen_ok(e->gen))
        return -EINVAL;
    if (!take(field[3], field_end[3], e->program, sizeof e->program) ||
        !apps_program_ok(e->program))
        return -EINVAL;
    if (field_end[4] - field[4] != APPS_HASH_HEX)
        return -EINVAL;
    for (int i = 0; i < 64; i++) {
        char hi = field[4][2 * i], lo = field[4][2 * i + 1];
        if (!lower_hex(hi) || !lower_hex(lo))
            return -EINVAL;
        e->hash[i] = (uint8_t)(hex_value(hi) << 4 | hex_value(lo));
    }
    return 0;
}

int apps_list_parse(const char *text, size_t size, struct app_entry *out, size_t *count_out)
{
    size_t count = 0, i = 0;
    bool header = false;
    if (size > 0 && text[size - 1] != '\n')
        return -EINVAL;
    while (i < size) {
        size_t end = i;
        while (end < size && text[end] != '\n')
            end++;
        const char *line = text + i;
        size_t length = end - i;
        i = end + 1;
        for (size_t k = 0; k < length; k++)
            if (line[k] == '\0' || line[k] == '\r')
                return -EINVAL;
        if (length > 0 && line[0] == '#')
            continue;
        if (length == 0)
            return -EINVAL;
        if (!header) {
            if (length != sizeof APPS_LIST_HEADER - 1 ||
                memcmp(line, APPS_LIST_HEADER, length) != 0)
                return -EINVAL;
            header = true;
            continue;
        }
        if (count == APPS_MAX)
            return -EINVAL;
        struct app_entry *e = &out[count];
        if (parse_app(line, length, e) < 0)
            return -EINVAL;
        for (size_t k = 0; k < count; k++)
            if (strcmp(out[k].name, e->name) == 0)
                return -EINVAL;
        count++;
    }
    if (!header)
        return -EINVAL;
    *count_out = count;
    return 0;
}

static const char list_comment[] =
    "# Kovalen: the installed apps (/InstalledApps). Written by the kernel through\n"
    "# the security service when root installs or uninstalls an app; see\n"
    "# src/security/apps.h. A changed line stops every installed app.\n";

/* The longest list there can be: the comment, the header line, APPS_MAX
 * lines at their longest, the '\0'. It is written whole in ONE store
 * write (security_store_replace: at most SECURITY_REQUEST_DATA_MAX bytes)
 * - so the limit APPS_MAX promises must fit, or the 26th app's install
 * would fail at the save (G8: with 8192 bytes only 25 longest lines fit,
 * and APPS_MAX said 32; the request then held 16384, and from K224 65536
 * for 128 apps). */
#define APPS_LIST_WORST (sizeof list_comment - 1 + sizeof APPS_LIST_HEADER + \
                         (size_t)APPS_MAX * APPS_LIST_LINE_MAX + sizeof APPS_LIST_END)
_Static_assert(APPS_LIST_WORST <= SECURITY_REQUEST_DATA_MAX,
               "the longest list of APPS_MAX apps must fit one store write");

size_t apps_list_size(size_t count)
{
    return sizeof list_comment - 1 + sizeof APPS_LIST_HEADER + count * APPS_LIST_LINE_MAX +
           sizeof APPS_LIST_END;           /* (its '\0' is the one byte to spare) */
}

bool apps_list_complete(const char *text, size_t size)
{
    size_t n = sizeof APPS_LIST_END - 1;
    return size >= n && memcmp(text + size - n, APPS_LIST_END, n) == 0 &&
           (size == n || text[size - n - 1] == '\n');
}

static size_t put(char *out, size_t size, size_t at, const char *text)
{
    size_t n = strlen(text);
    if (at + n >= size)
        return size;                        /* (marks "doesn't fit")       */
    memcpy(out + at, text, n);
    out[at + n] = '\0';
    return at + n;
}

size_t apps_list_format(char *out, size_t size, const struct app_entry *entries, size_t count)
{
    static const char digits[] = "0123456789abcdef";
    if (size == 0)
        return 0;
    size_t at = put(out, size, 0, list_comment);
    at = put(out, size, at, APPS_LIST_HEADER "\n");
    for (size_t i = 0; i < count && at < size; i++) {
        char hex[APPS_HASH_HEX + 1];
        for (int k = 0; k < 64; k++) {
            hex[2 * k] = digits[entries[i].hash[k] >> 4];
            hex[2 * k + 1] = digits[entries[i].hash[k] & 15];
        }
        hex[APPS_HASH_HEX] = '\0';
        at = put(out, size, at, "app\t");
        at = put(out, size, at, entries[i].name);
        at = put(out, size, at, "\t");
        at = put(out, size, at, entries[i].gen);
        at = put(out, size, at, "\t");
        at = put(out, size, at, entries[i].program);
        at = put(out, size, at, "\t");
        at = put(out, size, at, hex);
        at = put(out, size, at, "\n");
    }
    at = put(out, size, at, APPS_LIST_END);    /* last: a cut save never has it */
    return at >= size ? 0 : at;
}

/* ------------------------------------------------- the network line -- */

/* As appconf.c's take_value: the value of `key = value` in [p, end),
 * unquoted (trimmed) or in double quotes with \" and \\. False if it is
 * not well formed or longer than `size` - 1. */
static bool conf_value(const char *p, const char *end, char *out, size_t size)
{
    while (p < end && (*p == ' ' || *p == '\t'))
        p++;
    while (end > p && (end[-1] == ' ' || end[-1] == '\t'))
        end--;
    size_t n = 0;
    if (p < end && *p == '"') {
        p++;
        bool closed = false;
        while (p < end) {
            char c = *p++;
            if (c == '"') {
                closed = true;
                break;
            }
            if (c == '\\') {
                if (p == end || (*p != '"' && *p != '\\'))
                    return false;
                c = *p++;
            }
            if (n + 1 >= size)
                return false;
            out[n++] = c;
        }
        if (!closed || p != end)
            return false;
    } else {
        for (; p < end; p++) {
            if (*p == '"' || n + 1 >= size)
                return false;
            out[n++] = *p;
        }
    }
    out[n] = '\0';
    return true;
}

int apps_conf_network(const char *text, size_t size)
{
    if (size > APPS_CONF_MAX)
        return -EINVAL;
    int answer = APPS_NETWORK_UNDECLARED;
    bool seen = false;
    size_t i = 0;
    while (i < size) {
        size_t end = i;
        while (end < size && text[end] != '\n')
            end++;
        const char *line = text + i, *line_end = text + end;
        i = end + 1;
        for (const char *c = line; c < line_end; c++) {
            unsigned char b = (unsigned char)*c;
            if ((b < 0x20 && b != '\t') || b == 0x7f)
                return -EINVAL;
        }
        const char *p = line;
        while (p < line_end && (*p == ' ' || *p == '\t'))
            p++;
        if (p == line_end || *p == '#')
            continue;
        const char *key = p;
        while (p < line_end && ((*p >= 'a' && *p <= 'z') || *p == '_'))
            p++;
        size_t key_length = (size_t)(p - key);
        while (p < line_end && (*p == ' ' || *p == '\t'))
            p++;
        if (key_length == 0 || p == line_end || *p != '=')
            return -EINVAL;
        p++;
        /* Only this line is the kernel's business; the installer checked
         * the others (and the hash rule that they are as installed). */
        if (key_length != 7 || memcmp(key, "network", 7) != 0)
            continue;
        if (seen)
            return -EINVAL;
        seen = true;
        char value[8];
        if (!conf_value(p, line_end, value, sizeof value))
            return -EINVAL;
        if (strcmp(value, "yes") == 0)
            answer = APPS_NETWORK_YES;
        else if (strcmp(value, "no") == 0)
            answer = APPS_NETWORK_NO;
        else
            return -EINVAL;
    }
    return answer;
}

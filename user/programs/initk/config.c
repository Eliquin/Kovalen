/*
 * config.c - reading and checking service files (docs/SERVICES.md
 * section 4; initk.h says how the parts fit together).
 *
 * A service file is a settings file (user/include/settings.h) with one
 * section, [service]. The text is parsed with the settings library's own
 * parser (settings_format.c, through settings_internal.h), on a buffer,
 * so the self-test can feed it files written in memory and the rules
 * here are the only thing to get right.
 *
 * STRICT, ON PURPOSE
 * A program's settings file is forgiving: a line it can't understand is
 * skipped and the defaults fill in. A service file is not. A skipped
 * line could be the one that said `critical = true` or `needs =
 * ["net"]`, and starting the service without it would be acting on a
 * guess. So every problem refuses the file: a line the parser could not
 * read, a setting this file format doesn't have (a typo like `restrat`
 * would otherwise be ignored silently), a value of the wrong type or out
 * of range, a setting given twice. Every problem of a file is reported,
 * not only the first, so one `initk --check` shows all there is to fix.
 * A refused file never stops the others: it only adds problems and a
 * service marked INITK_REFUSED.
 *
 * DEFAULTS (SERVICES.md lists the fields, not which may be left out)
 * Only `program` is required. The others default to the safe and
 * unsurprising choice: no arguments, user root (every service today runs
 * as root, and SERVICES.md's example does), no needs or after, not
 * critical, restart on-failure (a service that ends with exit code 0
 * finished its work; one that fails is tried again), restart_limit 3
 * within 60 s, ready started, start_timeout 10 s, stop_timeout 5 s, not
 * protected, no role, no watchdog, no limits.
 *
 * THE NAME
 * A service's name is its file's name without ".conf". A `name` setting
 * is allowed but not needed; when it is there it must be the same (so a
 * file copied to a new name and not edited is caught).
 */
#include "abi/accountservice.h"
#include "initk.h"
#include "lib/settings_internal.h"

/* ------------------------------------------------------------ helpers -- */

static bool is_name_char(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
           c == '-' || c == '_';
}

bool initk_name_valid(const char *name)
{
    size_t n = 0;
    for (; name[n] != '\0'; n++)
        if (n >= INITK_NAME_MAX || !is_name_char(name[n]))
            return false;
    return n > 0;
}

/* A program in /bin: a plain file name, no folders. Letters, digits,
 * '-', '_' and '.', not starting with '.' (so never "." or ".."). */
static bool program_name_valid(const char *name)
{
    size_t n = 0;
    for (; name[n] != '\0'; n++)
        if (n >= INITK_PROGRAM_SIZE - 1 || !(is_name_char(name[n]) || name[n] == '.'))
            return false;
    return n > 0 && name[0] != '.';
}

/* An account name as the kernel allows them (src/proc/accounts.c):
 * a lower-case letter or '_' first, then lower-case letters, digits,
 * '_' and '-'. Whether it exists is the checks' business. */
static bool user_name_valid(const char *name)
{
    size_t n = strlen(name);
    if (n == 0 || n >= INITK_USER_SIZE)
        return false;
    if (!((name[0] >= 'a' && name[0] <= 'z') || name[0] == '_'))
        return false;
    for (size_t i = 1; i < n; i++) {
        char c = name[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-'))
            return false;
    }
    return true;
}

/* Control characters in a value would let a file put a new line (or a
 * terminal escape) into the log and `initk --check`'s output, so no
 * string here may have one. */
static bool has_control(const char *text)
{
    for (const unsigned char *p = (const unsigned char *)text; *p; p++)
        if (*p < 0x20 || *p == 0x7f)
            return true;
    return false;
}

static bool ends_with(const char *text, const char *suffix)
{
    size_t n = strlen(text), m = strlen(suffix);
    return n >= m && strcmp(text + n - m, suffix) == 0;
}

/* The last part of a path. */
static const char *base_name(const char *path)
{
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

/* Copy a file name for a problem; a long one is cut with "..." so it is
 * never mistaken for a whole one. */
static void copy_file_name(char *out, const char *name)
{
    size_t n = strlen(name);
    if (n < INITK_FILE_SIZE) {
        memcpy(out, name, n + 1);
        return;
    }
    memcpy(out, name, INITK_FILE_SIZE - 4);
    memcpy(out + INITK_FILE_SIZE - 4, "...", 4);
}

const char *initk_restart_name(enum initk_restart restart)
{
    switch (restart) {
    case INITK_RESTART_ALWAYS:     return "always";
    case INITK_RESTART_ON_FAILURE: return "on-failure";
    case INITK_RESTART_NEVER:      return "never";
    }
    return "?";
}

const char *initk_ready_name(enum initk_ready ready)
{
    return ready == INITK_READY_NOTIFY ? "notify" : "started";
}

const char *initk_role_name(enum initk_role role)
{
    return role == INITK_ROLE_SESSION    ? "session"
         : role == INITK_ROLE_NET        ? "net"
         : role == INITK_ROLE_ACCOUNTS   ? "accounts"
         : role == INITK_ROLE_DISKS      ? "disks"
                                         : "";
}

/* ----------------------------------------------------------- problems -- */

static void add_problem(struct initk_registry *r, enum initk_severity severity,
                        const char *file, unsigned line, const char *format, va_list args)
{
    if (r->problem_count == INITK_PROBLEMS_MAX) {
        r->problems_dropped++;
        return;
    }
    struct initk_problem *p = &r->problems[r->problem_count++];
    p->severity = severity;
    copy_file_name(p->file, file != NULL ? file : "");
    p->line = line;
    vsnprintf(p->message, sizeof p->message, format, args);
}

void initk_problem(struct initk_registry *r, enum initk_severity severity, const char *file,
                   unsigned line, const char *format, ...)
{
    va_list args;
    va_start(args, format);
    add_problem(r, severity, file, line, format, args);
    va_end(args);
}

void initk_refuse(struct initk_registry *r, size_t i, unsigned line, const char *format, ...)
{
    struct initk_service *s = &r->services[i];
    va_list args;
    va_start(args, format);
    add_problem(r, INITK_ERROR, s->file, line, format, args);
    va_end(args);
    if (s->exclusion != INITK_REFUSED) {
        s->exclusion = INITK_REFUSED;
        snprintf(s->excluded_why, sizeof s->excluded_why,
                 "its file %s has problems: not started", s->file);
    }
}

size_t initk_error_count(const struct initk_registry *r)
{
    size_t n = r->problems_dropped;     /* unknown, so counted as errors */
    for (size_t i = 0; i < r->problem_count; i++)
        if (r->problems[i].severity == INITK_ERROR)
            n++;
    return n;
}

/* ----------------------------------------------------------- registry -- */

void initk_registry_init(struct initk_registry *r, const struct initk_checks *checks)
{
    memset(r, 0, sizeof *r);
    r->checks = checks;
}

int initk_find(const struct initk_registry *r, const char *name)
{
    for (size_t i = 0; i < r->count; i++)
        if (strcmp(r->services[i].name, name) == 0)
            return (int)i;
    return -1;
}

size_t initk_argv(const struct initk_service *s, const char **argv, size_t max)
{
    size_t argc = 0;
    if (argc < max)
        argv[argc++] = s->program;
    for (uint32_t a = 0; a < s->argument_count && argc < max; a++)
        argv[argc++] = s->argument_text + s->argument_offset[a];
    return argc;
}

/*
 * A new entry for file `file_name`, with every default. Returns its
 * index, or (with a problem) -EINVAL if the file name can't be a
 * service's or the name is taken, -ENOSPC if the registry is full.
 */
static int new_entry(struct initk_registry *r, const char *file_name)
{
    const char *base = base_name(file_name);
    size_t n = strlen(base), suffix = strlen(INITK_FILE_SUFFIX);
    char name[INITK_NAME_SIZE];
    bool ok = ends_with(base, INITK_FILE_SUFFIX) && n - suffix <= INITK_NAME_MAX;
    if (ok) {
        memcpy(name, base, n - suffix);
        name[n - suffix] = '\0';
        ok = initk_name_valid(name);
    }
    if (!ok) {
        initk_problem(r, INITK_ERROR, base, 0,
                      "not a service file name: it must be <name>.conf, the name made of "
                      "letters, digits, '-' and '_', at most %d characters", INITK_NAME_MAX);
        return -EINVAL;
    }
    if (initk_find(r, name) >= 0) {
        initk_problem(r, INITK_ERROR, base, 0, "there is already a service named '%s'", name);
        return -EINVAL;
    }
    if (r->count == INITK_SERVICES_MAX) {
        initk_problem(r, INITK_ERROR, base, 0,
                      "more than %d services: this one is not read", INITK_SERVICES_MAX);
        return -ENOSPC;
    }
    size_t i = r->count++;
    struct initk_service *s = &r->services[i];
    memset(s, 0, sizeof *s);
    strlcpy(s->name, name, sizeof s->name);
    copy_file_name(s->file, base);
    strlcpy(s->user, "root", sizeof s->user);
    s->critical_known = true;
    s->restart = INITK_RESTART_ON_FAILURE;
    s->restart_limit = 3;
    s->restart_window_s = 60;
    s->ready = INITK_READY_STARTED;
    s->start_timeout_s = 10;
    s->stop_timeout_s = 5;
    s->exclusion = INITK_INCLUDED;
    s->run.state = INITK_STOPPED;
    return (int)i;
}

/* ------------------------------------------------------------ parsing -- */

enum field {
    FIELD_NAME, FIELD_DESCRIPTION, FIELD_PROGRAM, FIELD_ARGUMENTS, FIELD_USER, FIELD_NEEDS,
    FIELD_AFTER, FIELD_CRITICAL, FIELD_RESTART, FIELD_RESTART_LIMIT, FIELD_RESTART_WINDOW, FIELD_READY,
    FIELD_START_TIMEOUT, FIELD_STOP_TIMEOUT, FIELD_PROTECTED, FIELD_ROLE, FIELD_WATCHDOG,
    FIELD_MEMORY_MAX, FIELD_PROCESSES_MAX, FIELD_FILES_MAX, FIELD_CPU_MAX,
    FIELD_COUNT,
};

static const char *const field_names[FIELD_COUNT] = {
    "name", "description", "program", "arguments", "user", "needs", "after",
    "critical", "restart", "restart_limit", "restart_window", "ready",
    "start_timeout", "stop_timeout", "protected", "role", "watchdog",
    "memory_max_mib", "processes_max", "files_max", "cpu_max_permille",
};

/* The state of reading one file. */
struct reader {
    struct initk_registry *r;
    size_t   index;
    unsigned seen[FIELD_COUNT];           /* the line each key was set on */
};

static struct initk_service *service_of(struct reader *rd)
{
    return &rd->r->services[rd->index];
}

/* The settings parser's own problems: a line it could not read. */
static void parser_problem(void *context, unsigned line, const char *message)
{
    struct reader *rd = context;
    initk_refuse(rd->r, rd->index, line, "%s", message);
}

/* A string value into out[size]; false (and a problem) otherwise. */
static bool get_text(struct reader *rd, const struct line *l, char *out, size_t size,
                     bool empty_ok)
{
    const struct value *v = &l->value;
    if (v->type != SETTINGS_STRING) {
        initk_refuse(rd->r, rd->index, l->number, "%s must be text, in double quotes", l->key);
        return false;
    }
    size_t n = strlen(v->text);
    if (n == 0 && !empty_ok) {
        initk_refuse(rd->r, rd->index, l->number, "%s must not be empty", l->key);
        return false;
    }
    if (n >= size) {
        initk_refuse(rd->r, rd->index, l->number, "%s is longer than %zu characters", l->key,
                     size - 1);
        return false;
    }
    if (has_control(v->text)) {
        initk_refuse(rd->r, rd->index, l->number,
                     "%s has a control character (a tab, a new line...): not allowed", l->key);
        return false;
    }
    memcpy(out, v->text, n + 1);
    return true;
}

static bool get_number(struct reader *rd, const struct line *l, int64_t min, int64_t max,
                       uint32_t *out)
{
    const struct value *v = &l->value;
    if (v->type != SETTINGS_INT) {
        initk_refuse(rd->r, rd->index, l->number, "%s must be a whole number, like %ld",
                     l->key, (long)min);
        return false;
    }
    if (v->number < min || v->number > max) {
        initk_refuse(rd->r, rd->index, l->number, "%s must be from %ld to %ld (it is %ld)",
                     l->key, (long)min, (long)max, (long)v->number);
        return false;
    }
    *out = (uint32_t)v->number;
    return true;
}

static bool get_bool(struct reader *rd, const struct line *l, bool *out)
{
    const struct value *v = &l->value;
    if (v->type != SETTINGS_BOOL) {
        initk_refuse(rd->r, rd->index, l->number, "%s must be true or false", l->key);
        return false;
    }
    *out = v->number != 0;
    return true;
}

/* One of a few words; *out is its position in `words`. */
static bool get_choice(struct reader *rd, const struct line *l, const char *const *words,
                       size_t count, const char *spelled, unsigned *out)
{
    const struct value *v = &l->value;
    if (v->type == SETTINGS_STRING) {
        for (size_t w = 0; w < count; w++) {
            if (strcmp(v->text, words[w]) == 0) {
                *out = (unsigned)w;
                return true;
            }
        }
    }
    initk_refuse(rd->r, rd->index, l->number, "%s must be %s", l->key, spelled);
    return false;
}

/* A list of service names (needs, after). */
static bool get_names(struct reader *rd, const struct line *l, char (*names)[INITK_NAME_SIZE],
                      uint32_t max, uint32_t *count)
{
    const struct value *v = &l->value;
    if (v->type != SETTINGS_LIST) {
        initk_refuse(rd->r, rd->index, l->number,
                     "%s must be a list of service names, like [\"name\"] (or [])", l->key);
        return false;
    }
    if (v->count > max) {
        initk_refuse(rd->r, rd->index, l->number, "%s names %zu services; at most %u may be",
                     l->key, v->count, max);
        return false;
    }
    bool ok = true;
    uint32_t n = 0;
    for (size_t k = 0; k < v->count; k++) {
        const struct value *item = &v->items[k];
        if (item->type != SETTINGS_STRING || !initk_name_valid(item->text)) {
            initk_refuse(rd->r, rd->index, l->number,
                         "%s: item %zu is not a service name (letters, digits, '-', '_'; at "
                         "most %d characters)", l->key, k + 1, INITK_NAME_MAX);
            ok = false;
            continue;
        }
        bool twice = false;
        for (uint32_t j = 0; j < n; j++)
            twice = twice || strcmp(names[j], item->text) == 0;
        if (twice) {
            initk_refuse(rd->r, rd->index, l->number, "%s names '%s' twice", l->key,
                         item->text);
            ok = false;
            continue;
        }
        strlcpy(names[n++], item->text, INITK_NAME_SIZE);
    }
    *count = ok ? n : 0;
    return ok;
}

/* The arguments: a list of strings, kept one after the other. Their
 * total size is checked again with the program's name at the end. */
static bool get_arguments(struct reader *rd, const struct line *l)
{
    struct initk_service *s = service_of(rd);
    const struct value *v = &l->value;
    if (v->type != SETTINGS_LIST) {
        initk_refuse(rd->r, rd->index, l->number,
                     "arguments must be a list of text, like [\"--quiet\"] (or [])");
        return false;
    }
    if (v->count > INITK_ARGUMENTS_MAX) {
        initk_refuse(rd->r, rd->index, l->number, "arguments has %zu items; at most %d may be",
                     v->count, INITK_ARGUMENTS_MAX);
        return false;
    }
    size_t used = 0;
    for (size_t k = 0; k < v->count; k++) {
        const struct value *item = &v->items[k];
        if (item->type != SETTINGS_STRING) {
            initk_refuse(rd->r, rd->index, l->number,
                         "arguments: item %zu is not text (write it in double quotes)", k + 1);
            s->argument_count = 0;
            return false;
        }
        if (has_control(item->text)) {
            initk_refuse(rd->r, rd->index, l->number,
                         "arguments: item %zu has a control character: not allowed", k + 1);
            s->argument_count = 0;
            return false;
        }
        size_t n = strlen(item->text) + 1;
        if (used + n > sizeof s->argument_text) {
            initk_refuse(rd->r, rd->index, l->number,
                         "the arguments are longer than %d bytes together", SPAWN_MAX_ARG_BYTES);
            s->argument_count = 0;
            return false;
        }
        memcpy(s->argument_text + used, item->text, n);
        s->argument_offset[k] = (uint16_t)used;
        used += n;
    }
    s->argument_count = (uint32_t)v->count;
    return true;
}

static void read_entry(struct reader *rd, const struct line *l)
{
    struct initk_service *s = service_of(rd);
    int key = -1;
    for (int k = 0; k < FIELD_COUNT && key < 0; k++)
        if (strcmp(l->key, field_names[k]) == 0)
            key = k;
    if (key < 0) {
        initk_refuse(rd->r, rd->index, l->number, "'%s' is not a setting of a service file",
                     l->key);
        return;
    }
    if (rd->seen[key] != 0) {
        /* The settings library would take the last one; here a second
         * value is a mistake to fix, not something to guess about. */
        initk_refuse(rd->r, rd->index, l->number, "%s is set twice (first on line %u)",
                     l->key, rd->seen[key]);
        return;
    }
    rd->seen[key] = l->number;

    switch ((enum field)key) {
    case FIELD_NAME: {
        char name[INITK_NAME_SIZE];
        if (get_text(rd, l, name, sizeof name, false) && strcmp(name, s->name) != 0)
            initk_refuse(rd->r, rd->index, l->number,
                         "name is '%s' but the file is %s: they must be the same", name,
                         s->file);
        break;
    }
    case FIELD_DESCRIPTION:
        get_text(rd, l, s->description, sizeof s->description, true);
        break;
    case FIELD_PROGRAM:
        if (get_text(rd, l, s->program, sizeof s->program, false) &&
            !program_name_valid(s->program)) {
            initk_refuse(rd->r, rd->index, l->number,
                         "program '%s' is not a program name (a file in /bin: letters, "
                         "digits, '-', '_', '.'; no folders)", s->program);
            s->program[0] = '\0';
        }
        break;
    case FIELD_ARGUMENTS:
        get_arguments(rd, l);
        break;
    case FIELD_USER: {
        char user[INITK_USER_SIZE];
        if (!get_text(rd, l, user, sizeof user, false))
            break;
        if (!user_name_valid(user)) {
            initk_refuse(rd->r, rd->index, l->number, "user '%s' is not an account name",
                         user);
            break;
        }
        memcpy(s->user, user, sizeof user);
        break;
    }
    case FIELD_NEEDS:
        if (get_names(rd, l, s->needs, INITK_NEEDS_MAX, &s->need_count))
            s->needs_line = l->number;
        break;
    case FIELD_AFTER:
        if (get_names(rd, l, s->after, INITK_AFTER_MAX, &s->after_count))
            s->after_line = l->number;
        break;
    case FIELD_CRITICAL:
        s->critical_known = get_bool(rd, l, &s->critical);
        break;
    case FIELD_RESTART: {
        static const char *const words[] = { "always", "on-failure", "never" };
        unsigned w;
        if (get_choice(rd, l, words, 3, "\"always\", \"on-failure\" or \"never\"", &w))
            s->restart = (enum initk_restart)w;
        break;
    }
    case FIELD_RESTART_LIMIT:
        get_number(rd, l, 0, INITK_RESTART_LIMIT_MAX, &s->restart_limit);
        break;
    case FIELD_RESTART_WINDOW:
        get_number(rd, l, INITK_WINDOW_MIN_S, INITK_WINDOW_MAX_S, &s->restart_window_s);
        break;
    case FIELD_READY: {
        static const char *const words[] = { "started", "notify" };
        unsigned w;
        if (get_choice(rd, l, words, 2, "\"started\" or \"notify\"", &w))
            s->ready = (enum initk_ready)w;
        break;
    }
    case FIELD_START_TIMEOUT:
        get_number(rd, l, INITK_TIMEOUT_MIN_S, INITK_TIMEOUT_MAX_S, &s->start_timeout_s);
        break;
    case FIELD_STOP_TIMEOUT:
        get_number(rd, l, INITK_TIMEOUT_MIN_S, INITK_TIMEOUT_MAX_S, &s->stop_timeout_s);
        break;
    case FIELD_WATCHDOG:
        get_number(rd, l, 0, INITK_TIMEOUT_MAX_S, &s->watchdog_s);
        break;
    /* The service's limits (K1430): 0 or left out is none. */
    case FIELD_MEMORY_MAX:
        get_number(rd, l, 0, INITK_MEMORY_MAX_MIB, &s->memory_max_mib);
        break;
    case FIELD_PROCESSES_MAX:
        get_number(rd, l, 0, INITK_PROCESSES_MAX, &s->processes_max);
        break;
    case FIELD_FILES_MAX:
        if (get_number(rd, l, 0, INITK_FILES_MAX, &s->files_max) && s->files_max != 0 &&
            s->files_max < INITK_FILES_MIN) {
            initk_refuse(rd->r, rd->index, l->number, "files_max must be 0 (none) or from %d "
                         "to %d (it is %u): a program needs its standard handles",
                         INITK_FILES_MIN, INITK_FILES_MAX, s->files_max);
            s->files_max = 0;
        }
        break;
    case FIELD_CPU_MAX:
        get_number(rd, l, 0, INITK_CPU_MAX_PERMILLE, &s->cpu_max_permille);
        break;
    case FIELD_PROTECTED:
        get_bool(rd, l, &s->protect_requested);
        break;
    case FIELD_ROLE: {
        static const char *const words[] = { "", "session", "net", "accounts", "disks" };
        unsigned w;
        if (get_choice(rd, l, words, 5,
                       "\"\", \"session\", \"net\", \"accounts\" or \"disks\"", &w))
            s->role = (enum initk_role)w;
        break;
    }
    case FIELD_COUNT:
        break;
    }
}

/* Does a line the parser could not read look like it set `key`? Then
 * what the file meant for that key is unknown (used for `critical`). */
static bool raw_sets(const char *raw, const char *key)
{
    if (raw == NULL)
        return false;
    while (*raw == ' ' || *raw == '\t')
        raw++;
    size_t n = strlen(key);
    if (strncmp(raw, key, n) != 0)
        return false;
    raw += n;
    while (*raw == ' ' || *raw == '\t')
        raw++;
    return *raw == '=';
}

/* The checks that need the whole file, or the running system. */
static void check_whole(struct reader *rd)
{
    struct initk_registry *r = rd->r;
    struct initk_service *s = service_of(rd);

    if (rd->seen[FIELD_PROGRAM] == 0) {
        initk_refuse(r, rd->index, 0, "program is missing: a service must name the program "
                     "it runs (a file in /bin)");
    } else if (s->program[0] != '\0') {
        if (r->checks == NULL || r->checks->program_exists == NULL ||
            !r->checks->program_exists(r->checks->context, s->program))
            initk_refuse(r, rd->index, rd->seen[FIELD_PROGRAM], "program '%s' is not in /bin",
                         s->program);
        /* What the kernel copies at spawn: argv[0] and every argument,
         * each with its '\0'. */
        size_t bytes = strlen(s->program) + 1;
        for (uint32_t a = 0; a < s->argument_count; a++)
            bytes += strlen(s->argument_text + s->argument_offset[a]) + 1;
        if (bytes > SPAWN_MAX_ARG_BYTES)
            initk_refuse(r, rd->index, rd->seen[FIELD_ARGUMENTS],
                         "the program name and the arguments are %zu bytes together; the "
                         "kernel takes at most %d", bytes, SPAWN_MAX_ARG_BYTES);
    }

    /* An account not in the list yet may be a service account, which the
     * account service publishes once it runs (SERVICES.md section 13): it
     * is checked again when the service starts, and initk_prepare() warns
     * only when no account service is there to make it. "nobody" is never
     * one a service can run as. */
    if (strcmp(s->user, "nobody") == 0 || r->checks == NULL || r->checks->user_exists == NULL)
        initk_refuse(r, rd->index, rd->seen[FIELD_USER], "there is no account '%s'", s->user);
    else if (!r->checks->user_exists(r->checks->context, s->user))
        s->user_unknown_line = rd->seen[FIELD_USER] != 0 ? rd->seen[FIELD_USER] : 1;

    /* SERVICES.md: `protected` is only honoured for securityk and
     * accountk (and the kernel only protects /bin/securityk and
     * /bin/accountk). Asking for it elsewhere is not a reason to refuse
     * the service - it just runs unprotected - but it is said, because
     * whoever wrote it expected protection. */
    if (s->protect_requested) {
        if ((strcmp(s->name, "securityk") == 0 && strcmp(s->program, "securityk") == 0) ||
            (strcmp(s->name, "accountk") == 0 && strcmp(s->program, "accountk") == 0 &&
             s->role == INITK_ROLE_ACCOUNTS))
            s->protect = true;
        else
            initk_problem(r, INITK_WARNING, s->file, rd->seen[FIELD_PROTECTED],
                          "protected = true is only honoured for the services securityk "
                          "and accountk, running their own programs: '%s' runs unprotected",
                          s->name);
    }
}

/* A refused entry for a file that could not even be parsed (too big,
 * unreadable, binary): listed, so `needs` on it says why. */
static int refuse_whole_file(struct initk_registry *r, const char *file_name,
                             const char *format, const char *detail)
{
    int i = new_entry(r, file_name);
    if (i < 0)
        return i;
    r->services[i].critical_known = false;
    initk_refuse(r, (size_t)i, 0, format, detail);
    return 0;
}

int initk_add_service_text(struct initk_registry *r, const char *file_name, const char *text,
                           size_t size)
{
    if (size > SETTINGS_FILE_MAX) {
        int err = refuse_whole_file(r, file_name, "the file is bigger than %s: not read",
                                    "64 KiB");
        return err == -ENOSPC ? err : -EINVAL;
    }
    int index = new_entry(r, file_name);
    if (index < 0)
        return index;

    struct reader rd = { .r = r, .index = (size_t)index };
    struct initk_service *s = service_of(&rd);
    struct doc d;
    int err = settings_doc_parse(&d, text, size, parser_problem, &rd);
    if (err < 0) {
        s->critical_known = false;
        initk_refuse(r, rd.index, 0, "%s", err == -ENOMEM ? "out of memory while reading it"
                                                          : "not a text file (it has a 0 byte)");
        return -EINVAL;
    }

    bool section_seen = false;
    for (size_t k = 0; k < d.count; k++) {
        const struct line *l = &d.lines[k];
        if (l->kind == LINE_SECTION) {
            if (strcmp(l->section, "service") == 0)
                section_seen = true;
            else
                initk_refuse(r, rd.index, l->number,
                             "[%s] is not a section of a service file (only [service] is)",
                             l->section);
        } else if (l->kind == LINE_ENTRY) {
            if (l->section[0] == '\0')
                initk_refuse(r, rd.index, l->number,
                             "%s is above [service]: settings go below that line", l->key);
            else if (strcmp(l->section, "service") == 0)
                read_entry(&rd, l);
            /* Lines of another section: its header was reported. */
        } else if (raw_sets(l->raw, "critical")) {
            s->critical_known = false;          /* a broken `critical` line */
        }
    }
    settings_doc_free(&d);

    if (!section_seen)
        initk_refuse(r, rd.index, 0, "there is no [service] section");
    check_whole(&rd);
    return s->exclusion == INITK_REFUSED ? -EINVAL : 0;
}

/* ------------------------------------------------------------ folders -- */

#define LOAD_FILES_MAX (2 * INITK_SERVICES_MAX)

/* Big enough for every name the folder may have, and one file at a time:
 * kept out of the stack, which is small. */
static char load_names[LOAD_FILES_MAX][FILE_NAME_MAX];
static char load_buffer[SETTINGS_FILE_MAX + 1];

/* Read a whole file into load_buffer: its size, or an error (-EFBIG if
 * it is bigger than a service file may be). */
static long read_file(const char *path)
{
    int h = file_open(path, FILE_READ);
    if (h < 0)
        return h;
    size_t used = 0;
    long result = 0;
    for (;;) {
        long n = file_read(h, load_buffer + used, sizeof load_buffer - used);
        if (n < 0) {
            result = n;
            break;
        }
        if (n == 0)
            break;
        used += (size_t)n;
        if (used == sizeof load_buffer) {
            result = -EFBIG;
            break;
        }
    }
    handle_close(h);
    return result < 0 ? result : (long)used;
}

int initk_load_dir(struct initk_registry *r, const char *dir)
{
    int h = file_open(dir, FILE_READ | FILE_DIRECTORY);
    if (h < 0) {
        initk_problem(r, INITK_ERROR, dir, 0, "can't open the folder: %s", error_name(h));
        return h;
    }
    size_t count = 0, extra = 0;
    struct file_entry entry;
    int n;
    while ((n = dir_read(h, &entry)) > 0) {
        if (entry.type != FILE_TYPE_FILE || !ends_with(entry.name, INITK_FILE_SUFFIX))
            continue;
        if (count == LOAD_FILES_MAX) {
            extra++;
            continue;
        }
        strlcpy(load_names[count++], entry.name, FILE_NAME_MAX);
    }
    handle_close(h);
    if (n < 0)
        initk_problem(r, INITK_ERROR, dir, 0,
                      "reading the folder failed (%s): some files may be missing",
                      error_name(n));
    if (extra > 0)
        initk_problem(r, INITK_ERROR, dir, 0, "%zu more .conf files than the %d read",
                      extra, LOAD_FILES_MAX);
    if (count == 0 && n >= 0)
        initk_problem(r, INITK_ERROR, dir, 0, "there are no service files (*.conf) here");

    /* Name order: insertion sort, a few dozen names. */
    static char swap[FILE_NAME_MAX];
    for (size_t i = 1; i < count; i++) {
        size_t j = i;
        while (j > 0 && strcmp(load_names[j - 1], load_names[j]) > 0) {
            memcpy(swap, load_names[j], FILE_NAME_MAX);
            memcpy(load_names[j], load_names[j - 1], FILE_NAME_MAX);
            memcpy(load_names[j - 1], swap, FILE_NAME_MAX);
            j--;
        }
    }

    int accepted = 0;
    for (size_t i = 0; i < count; i++) {
        char path[FILE_PATH_MAX];
        size_t length = (size_t)snprintf(path, sizeof path, "%s/%s", dir, load_names[i]);
        if (length >= sizeof path) {
            initk_problem(r, INITK_ERROR, load_names[i], 0, "its path is too long to open");
            continue;
        }
        long size = read_file(path);
        if (size == -EFBIG) {
            refuse_whole_file(r, load_names[i], "the file is bigger than %s: not read",
                              "64 KiB");
            continue;
        }
        if (size < 0) {
            refuse_whole_file(r, load_names[i], "can't read the file: %s",
                              error_name((int)size));
            continue;
        }
        if (initk_add_service_text(r, load_names[i], load_buffer, (size_t)size) == 0)
            accepted++;
    }
    return accepted;
}

/* ---------------------------------------- root's list of boot choices -- */

void initk_set_overrides(struct initk_registry *r, const char *file, const char *text,
                         size_t size)
{
    r->overrides = text;
    r->overrides_size = text != NULL ? size : 0;
    copy_file_name(r->overrides_file, file != NULL ? file : "");
}

/* Its own buffer: the service files' one is reused for each of them. */
static char overrides_buffer[SETTINGS_FILE_MAX + 1];

long initk_load_overrides(struct initk_registry *r, const char *path)
{
    initk_set_overrides(r, path, NULL, 0);
    int h = file_open(path, FILE_READ);
    if (h == -ENOENT)
        return h;                       /* none: every service starts */
    long result = h;
    size_t used = 0;
    if (h >= 0) {
        result = 0;
        for (;;) {
            long n = file_read(h, overrides_buffer + used, sizeof overrides_buffer - used);
            if (n <= 0) {
                result = n;
                break;
            }
            used += (size_t)n;
            if (used == sizeof overrides_buffer) {
                result = -EFBIG;
                break;
            }
        }
        handle_close(h);
    }
    if (result == -EFBIG) {
        initk_problem(r, INITK_WARNING, path, 0, "the file is bigger than 64 KiB: ignored, "
                      "every service starts");
        return result;
    }
    if (result < 0) {
        initk_problem(r, INITK_WARNING, path, 0, "can't read the file (%s): ignored, every "
                      "service starts", error_name((int)result));
        return result;
    }
    initk_set_overrides(r, path, overrides_buffer, used);
    return (long)used;
}

/* ------------------------------------------------------- real checks -- */

static bool system_program_exists(void *context, const char *program)
{
    (void)context;
    char path[FILE_PATH_MAX];
    if ((size_t)snprintf(path, sizeof path, "/bin/%s", program) >= sizeof path)
        return false;
    struct file_info info;
    return file_stat(path, &info) == 0 && info.type == FILE_TYPE_FILE;
}

static bool system_user_exists(void *context, const char *user)
{
    (void)context;
    /* People and the service accounts (netk ...): the whole directory. */
    static struct account_entry accounts[ACCOUNT_SVC_DIRECTORY_MAX];
    long n = account_list(accounts, ACCOUNT_SVC_DIRECTORY_MAX);
    for (long i = 0; i < n; i++)
        if (strncmp(accounts[i].name, user, sizeof accounts[i].name) == 0)
            return true;
    return false;
}

const struct initk_checks initk_system_checks = {
    .program_exists = system_program_exists,
    .user_exists = system_user_exists,
    .context = NULL,
};

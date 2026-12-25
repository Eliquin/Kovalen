/*
 * startup.c - the person's startup apps: the list in their settings, and
 * starting it after login. See startup.h for the format and the rules.
 */
#include "startup.h"
#include "security.h"
#include "app_catalog.h"

/* The session's and the services' own programs: never "an app to start
 * at login" (one would fight the real one for the screen or a port). */
static const char *const reserved[] = {
    "desktop", "login", "initk", "sessionk", "securityk", "accountk", "netk", "diskk",
};

static const char *const known_programs[] = {
    "files", "notepad", "paint", "music", "calc", "terminal", "calendar", "taskmgr",
    "sysmon", "imgview", "search", "settings",
};
#define KNOWN_COUNT (sizeof known_programs / sizeof known_programs[0])

/* Their names: the Applications list's (app_catalog.h), never a copy.
 * Filled on first use, from the built-in table alone (a NULL catalog):
 * every program here is in it, so no name is NULL. Two threads may fill
 * it at once: each element is stored atomically (both store the same
 * pointer), and [0] last with release ordering, so whoever sees [0] set
 * (acquire) sees the rest (K670 review). */
static const char *known_names[KNOWN_COUNT];

static void fill_known_names(void)
{
    if (__atomic_load_n(&known_names[0], __ATOMIC_ACQUIRE) != NULL)
        return;
    const char *icon;
    for (size_t i = KNOWN_COUNT; i-- > 1;)
        __atomic_store_n(&known_names[i], app_catalog_program_name(NULL, known_programs[i], &icon),
                         __ATOMIC_RELAXED);
    __atomic_store_n(&known_names[0], app_catalog_program_name(NULL, known_programs[0], &icon),
                     __ATOMIC_RELEASE);
}

size_t startup_known_apps(const char *const **programs, const char *const **names)
{
    fill_known_names();
    if (programs != NULL)
        *programs = known_programs;
    if (names != NULL)
        *names = known_names;
    return KNOWN_COUNT;
}

/* ------------------------------------------------------------- reading -- */

struct ids {
    char   id[STARTUP_MAX][STARTUP_ID_MAX];
    size_t count;
};

static bool id_char(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_';
}

static bool id_valid(const char *id)
{
    size_t n = 0;
    for (; id[n] != '\0'; n++)
        if (!id_char(id[n]) || n + 1 >= STARTUP_ID_MAX)
            return false;
    return n > 0;
}

static void collect_id(void *context, const char *section, const char *key, const char *text,
                       enum settings_type type, enum settings_source source)
{
    (void)key; (void)text; (void)type; (void)source;
    struct ids *ids = context;
    size_t prefix = strlen(STARTUP_SECTION);
    if (section == NULL || strncmp(section, STARTUP_SECTION, prefix) != 0)
        return;
    const char *id = section + prefix;
    if (!id_valid(id) || ids->count >= STARTUP_MAX)
        return;
    for (size_t i = 0; i < ids->count; i++)
        if (strcmp(ids->id[i], id) == 0)
            return;
    strlcpy(ids->id[ids->count++], id, STARTUP_ID_MAX);
}

static void section_of(const char *id, char *out, size_t size)
{
    snprintf(out, size, "%s%s", STARTUP_SECTION, id);
}

size_t startup_load(struct settings *s, struct startup_entry *out, size_t max)
{
    if (s == NULL || out == NULL)
        return 0;
    static struct ids ids;
    ids.count = 0;
    settings_each(s, collect_id, &ids);
    size_t n = 0;
    for (size_t i = 0; i < ids.count && n < max; i++) {
        char section[SETTINGS_NAME_MAX];
        section_of(ids.id[i], section, sizeof section);
        if (settings_type_of(s, section, "program", NULL) != SETTINGS_STRING)
            continue;
        struct startup_entry *e = &out[n];
        memset(e, 0, sizeof *e);
        strlcpy(e->id, ids.id[i], sizeof e->id);
        strlcpy(e->program, settings_get_string(s, section, "program", ""), sizeof e->program);
        if (e->program[0] == '\0')
            continue;
        const char *name = settings_get_string(s, section, "name", "");
        if (name[0] != '\0')
            strlcpy(e->name, name, sizeof e->name);
        else
            startup_default_name(e->program, e->name, sizeof e->name);
        const char *args[STARTUP_ARGS_MAX + 1];
        size_t count = settings_get_list(s, section, "arguments", args, STARTUP_ARGS_MAX + 1);
        /* More than fit: kept as one too many, so startup_check refuses
         * the entry rather than running it without some of them. */
        e->argument_count = (uint32_t)count;
        for (size_t a = 0; a < count && a < STARTUP_ARGS_MAX; a++)
            strlcpy(e->arguments[a], args[a], STARTUP_ARG_MAX);
        e->enabled = settings_get_bool(s, section, "enabled", true);
        e->last_start = settings_get_int(s, section, "last_start", 0);
        strlcpy(e->last_result, settings_get_string(s, section, "last_result", ""),
                sizeof e->last_result);
        e->last_ok = settings_get_bool(s, section, "last_ok", false);
        e->last_pid = settings_get_int(s, section, "last_pid", 0);
        if (settings_type_of(s, section, "impact_cpu_ms", NULL) == SETTINGS_INT) {
            int64_t cpu = settings_get_int(s, section, "impact_cpu_ms", 0);
            int64_t read = settings_get_int(s, section, "impact_read_bytes", 0);
            e->impact_cpu_ms = cpu > 0 ? (uint64_t)cpu : 0;
            e->impact_read_bytes = read > 0 ? (uint64_t)read : 0;
            e->impact = startup_impact_rate(e->impact_cpu_ms, e->impact_read_bytes);
        }
        n++;
    }
    return n;
}

/* ------------------------------------------------------------ checking -- */

static bool name_char(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
           c == '-' || c == '_' || c == '.';
}

/* The last part of a path ("notepad" for "/bin/notepad"). */
static const char *base_name(const char *program)
{
    const char *slash = strrchr(program, '/');
    return slash != NULL ? slash + 1 : program;
}

int startup_check(const struct startup_entry *e, char *why, size_t size)
{
#define REFUSE(...) do { if (why != NULL && size > 0) snprintf(why, size, __VA_ARGS__); \
                         return -EINVAL; } while (0)
    const char *p = e->program;
    size_t length = strnlen(p, STARTUP_PROGRAM_MAX);
    if (length == 0)
        REFUSE("no program");
    if (length >= STARTUP_PROGRAM_MAX)
        REFUSE("the program's name is too long");
    if (strchr(p, '/') != NULL) {
        /* A full, plain path: no "..", ".", "//" or a trailing '/'. The
         * kernel normalises anyway; refusing them keeps what the list
         * says and what runs the same. */
        if (p[0] != '/')
            REFUSE("'%s' is neither a program name nor a full path", p);
        const char *part = p + 1;
        for (;;) {
            const char *end = strchr(part, '/');
            size_t n = end != NULL ? (size_t)(end - part) : strlen(part);
            if (n == 0 || (n == 1 && part[0] == '.') ||
                (n == 2 && part[0] == '.' && part[1] == '.'))
                REFUSE("'%s' is not a plain full path", p);
            for (size_t i = 0; i < n; i++)
                if ((unsigned char)part[i] < 0x20)
                    REFUSE("'%s' has a control character", p);
            if (end == NULL)
                break;
            part = end + 1;
        }
    } else {
        for (size_t i = 0; i < length; i++)
            if (!name_char(p[i]))
                REFUSE("'%s' is not a program name", p);
        if (p[0] == '.')
            REFUSE("'%s' is not a program name", p);
    }
    /* The session's and the services' programs, wherever they are. */
    const char *base = base_name(p);
    for (size_t i = 0; i < sizeof reserved / sizeof reserved[0]; i++)
        if (strcmp(base, reserved[i]) == 0)
            REFUSE("%s is part of the system: the system starts it", base);
    if (e->argument_count > STARTUP_ARGS_MAX)
        REFUSE("more than %d arguments", STARTUP_ARGS_MAX);
    for (uint32_t a = 0; a < e->argument_count; a++)
        if (strnlen(e->arguments[a], STARTUP_ARG_MAX) >= STARTUP_ARG_MAX - 1)
            REFUSE("an argument is too long");
    return 0;
#undef REFUSE
}

void startup_program_path(const char *program, char *out, size_t size)
{
    if (strchr(program, '/') != NULL)
        strlcpy(out, program, size);
    else
        snprintf(out, size, "/bin/%s", program);
}

/* ------------------------------------------------------- command lines -- */

int startup_parse_command(const char *text, struct startup_entry *e, char *why, size_t size)
{
    char words[STARTUP_ARGS_MAX + 1][STARTUP_PROGRAM_MAX];
    size_t count = 0;
    const char *p = text;
    for (;;) {
        while (*p == ' ' || *p == '\t')
            p++;
        if (*p == '\0')
            break;
        if (count == STARTUP_ARGS_MAX + 1) {
            snprintf(why, size, "at most %d arguments", STARTUP_ARGS_MAX);
            return -EINVAL;
        }
        size_t n = 0;
        bool quoted = false;
        while (*p != '\0' && (quoted || (*p != ' ' && *p != '\t'))) {
            if (*p == '"') {
                quoted = !quoted;
                p++;
                continue;
            }
            if (n + 1 >= STARTUP_ARG_MAX) {
                snprintf(why, size, "a word is too long");
                return -EINVAL;
            }
            words[count][n++] = *p++;
        }
        if (quoted) {
            snprintf(why, size, "a quote is not closed");
            return -EINVAL;
        }
        words[count][n] = '\0';
        count++;
    }
    if (count == 0) {
        snprintf(why, size, "type a program's name");
        return -EINVAL;
    }
    strlcpy(e->program, words[0], sizeof e->program);
    e->argument_count = (uint32_t)(count - 1);
    for (size_t a = 1; a < count; a++)
        strlcpy(e->arguments[a - 1], words[a], STARTUP_ARG_MAX);
    return startup_check(e, why, size);
}

void startup_command_text(const struct startup_entry *e, char *out, size_t size)
{
    if (size == 0)
        return;
    size_t used = (size_t)snprintf(out, size, "%s", e->program);
    for (uint32_t a = 0; a < e->argument_count && a < STARTUP_ARGS_MAX && used < size; a++) {
        bool space = strchr(e->arguments[a], ' ') != NULL || e->arguments[a][0] == '\0';
        used += (size_t)snprintf(out + used, size - used, space ? " \"%s\"" : " %s",
                                 e->arguments[a]);
    }
}

void startup_default_name(const char *program, char *out, size_t size)
{
    const char *base = base_name(program);
    size_t count = KNOWN_COUNT;
    fill_known_names();
    for (size_t i = 0; i < count; i++)
        if (strcmp(base, known_programs[i]) == 0 && strchr(program, '/') == NULL) {
            strlcpy(out, known_names[i], size);
            return;
        }
    strlcpy(out, base[0] != '\0' ? base : program, size);
}

void startup_new_id(const struct startup_entry *entries, size_t count, const char *program,
                    char *out, size_t size)
{
    char base[STARTUP_ID_MAX - 4];
    size_t n = 0;
    for (const char *p = base_name(program); *p != '\0' && n + 1 < sizeof base; p++) {
        char c = *p >= 'A' && *p <= 'Z' ? (char)(*p - 'A' + 'a') : *p;
        base[n++] = id_char(c) ? c : '-';
    }
    base[n] = '\0';
    if (n == 0)
        strlcpy(base, "app", sizeof base);
    for (unsigned k = 1; k < 1000; k++) {
        if (k == 1)
            strlcpy(out, base, size);
        else
            snprintf(out, size, "%s-%u", base, k);
        bool taken = false;
        for (size_t i = 0; i < count; i++)
            if (strcmp(entries[i].id, out) == 0)
                taken = true;
        if (!taken)
            return;
    }
}

/* ------------------------------------------------------------- writing -- */

int startup_store(struct settings *s, const struct startup_entry *e)
{
    if (s == NULL || !id_valid(e->id))
        return -EINVAL;
    char section[SETTINGS_NAME_MAX];
    section_of(e->id, section, sizeof section);
    const char *args[STARTUP_ARGS_MAX];
    size_t count = e->argument_count < STARTUP_ARGS_MAX ? e->argument_count : STARTUP_ARGS_MAX;
    for (size_t a = 0; a < count; a++)
        args[a] = e->arguments[a];
    int err = settings_set_string(s, section, "name", e->name);
    if (err == 0)
        err = settings_set_string(s, section, "program", e->program);
    if (err == 0)
        err = settings_set_list(s, section, "arguments", args, count);
    if (err == 0)
        err = settings_set_bool(s, section, "enabled", e->enabled);
    return err;
}

int startup_store_result(struct settings *s, const struct startup_entry *e)
{
    if (s == NULL || !id_valid(e->id))
        return -EINVAL;
    char section[SETTINGS_NAME_MAX];
    section_of(e->id, section, sizeof section);
    int err = settings_set_int(s, section, "last_start", e->last_start);
    if (err == 0)
        err = settings_set_string(s, section, "last_result", e->last_result);
    if (err == 0)
        err = settings_set_bool(s, section, "last_ok", e->last_ok);
    if (err == 0)
        err = settings_set_int(s, section, "last_pid", e->last_pid);
    return err;
}

int startup_remove(struct settings *s, const char *id)
{
    if (s == NULL || id == NULL || !id_valid(id))
        return -EINVAL;
    char section[SETTINGS_NAME_MAX];
    section_of(id, section, sizeof section);
    if (settings_type_of(s, section, "program", NULL) == SETTINGS_NONE)
        return -ENOENT;
    static const char *const keys[] = {
        "name", "program", "arguments", "enabled", "last_start", "last_result", "last_ok",
        "last_pid", "impact_cpu_ms", "impact_read_bytes", "impact",
    };
    for (size_t i = 0; i < sizeof keys / sizeof keys[0]; i++)
        settings_remove(s, section, keys[i]);
    return 0;
}

/* ------------------------------------------------------------- running -- */

static void say(const struct startup_runner *r, const char *format, ...) PRINTF_FORMAT(2, 3);
static void say(const struct startup_runner *r, const char *format, ...)
{
    if (r == NULL || r->log == NULL)
        return;
    char line[STARTUP_RESULT_MAX + STARTUP_PROGRAM_MAX + 64];
    va_list args;
    va_start(args, format);
    vsnprintf(line, sizeof line, format, args);
    va_end(args);
    r->log(r->context, line);
}

int startup_run(struct settings *s, const struct startup_runner *runner)
{
    struct account_entry me;
    if (identity(&me) < 0 || me.uid == 0) {
        say(runner, "not for root: startup apps only start in a person's own account");
        return 0;
    }
    static struct startup_entry entries[STARTUP_MAX];
    size_t count = startup_load(s, entries, STARTUP_MAX);
    int started = 0;
    bool changed = false;
    for (size_t i = 0; i < count; i++) {
        struct startup_entry *e = &entries[i];
        if (!e->enabled)
            continue;
        char why[STARTUP_RESULT_MAX];
        char path[STARTUP_PROGRAM_MAX + 8];
        int64_t pid = 0;
        e->last_ok = false;
        e->last_pid = 0;
        if (startup_check(e, why, sizeof why) < 0) {
            snprintf(e->last_result, sizeof e->last_result, "not started: %s", why);
        } else {
            startup_program_path(e->program, path, sizeof path);
            int err = security_check_exec(path);
            if (err == -EUNTRUSTED) {
                snprintf(e->last_result, sizeof e->last_result,
                         "not started: %s is not in a trusted place", path);
            } else if (err == -ENOENT) {
                snprintf(e->last_result, sizeof e->last_result, "not started: there is no %s",
                         path);
            } else if (err < 0) {
                snprintf(e->last_result, sizeof e->last_result, "not started: %s: %s", path,
                         error_name(err));
            } else {
                const char *argv[1 + STARTUP_ARGS_MAX];
                argv[0] = e->program;
                for (uint32_t a = 0; a < e->argument_count; a++)
                    argv[1 + a] = e->arguments[a];
                size_t argc = 1 + e->argument_count;
                pid = runner != NULL && runner->start != NULL
                    ? runner->start(runner->context, e->program, argv, argc, e->name)
                    : spawn(e->program, argv, argc);
                if (pid < 0) {
                    snprintf(e->last_result, sizeof e->last_result,
                             "could not be started: %s", error_name((int)pid));
                } else {
                    snprintf(e->last_result, sizeof e->last_result, "started (process %ld)",
                             (long)pid);
                    e->last_ok = true;
                    e->last_pid = pid;
                    started++;
                }
            }
        }
        say(runner, "%s (%s): %s", e->id, e->program, e->last_result);
        int64_t now = 0;
        unix_time(&now);
        e->last_start = now;
        if (startup_store_result(s, e) == 0)
            changed = true;
    }
    if (changed) {
        int err = settings_save(s);
        if (err < 0)
            say(runner, "the results could not be saved in %s: %s", settings_path(s),
                error_name(err));
    }
    return started;
}

/* -------------------------------------------------------------- impact -- */

enum startup_impact startup_impact_rate(uint64_t cpu_ms, uint64_t read_bytes)
{
    if (cpu_ms > STARTUP_IMPACT_HIGH_CPU_MS || read_bytes > STARTUP_IMPACT_HIGH_READ)
        return STARTUP_IMPACT_HIGH;
    if (cpu_ms >= STARTUP_IMPACT_MEDIUM_CPU_MS || read_bytes >= STARTUP_IMPACT_MEDIUM_READ)
        return STARTUP_IMPACT_MEDIUM;
    return STARTUP_IMPACT_LOW;
}

const char *startup_impact_text(enum startup_impact impact)
{
    switch (impact) {
    case STARTUP_IMPACT_LOW:    return "Low";
    case STARTUP_IMPACT_MEDIUM: return "Medium";
    case STARTUP_IMPACT_HIGH:   return "High";
    default:                    return "Not measured";
    }
}

/* One app being measured: its latest reading inside its window. */
struct reading {
    size_t   entry;
    int64_t  pid;
    uint64_t start_ms;                       /* when it started (uptime)      */
    uint64_t cpu_ms, read_bytes;
    bool     seen, done;
};

static struct process_entry measure_list[PROCESS_LIST_MAX];

/* A reading of every app still inside its window; true while one is. */
static bool take_readings(struct reading *r, size_t count, uint64_t window_ms)
{
    long n = process_list(measure_list, PROCESS_LIST_MAX);
    uint64_t now = uptime_ms();
    bool more = false;
    for (size_t i = 0; i < count; i++) {
        if (r[i].done)
            continue;
        const struct process_entry *p = NULL;
        for (long k = 0; k < n; k++)
            if (measure_list[k].pid == r[i].pid)
                p = &measure_list[k];
        /* Gone (collected): what we have counts. */
        if (p == NULL || (r[i].seen && p->start_ms != r[i].start_ms)) {
            r[i].done = true;
            continue;
        }
        if (now - p->start_ms > window_ms) {
            r[i].done = true;
            if (r[i].seen)
                continue;               /* the last reading was inside it */
        }
        r[i].seen = true;
        r[i].start_ms = p->start_ms;
        r[i].cpu_ms = p->cpu_time_ms;
        struct process_details d;
        if (process_details(r[i].pid, &d) == 0 && !(d.flags & PROCESS_DETAIL_IO_HIDDEN))
            r[i].read_bytes = d.file_read_bytes;
        if (p->state != PROCESS_ENTRY_RUNNING)
            r[i].done = true;           /* ended: it uses no more */
        more |= !r[i].done;
    }
    return more;
}

int startup_measure(uint64_t window_ms, uint64_t step_ms, const struct startup_runner *runner)
{
    struct settings *s = settings_open(STARTUP_DOMAIN);
    if (s == NULL)
        return 0;
    static struct startup_entry entries[STARTUP_MAX];
    static struct reading readings[STARTUP_MAX];
    size_t count = startup_load(s, entries, STARTUP_MAX), tracked = 0;
    for (size_t i = 0; i < count; i++)
        if (entries[i].enabled && entries[i].last_ok && entries[i].last_pid > 0)
            readings[tracked++] = (struct reading){ .entry = i, .pid = entries[i].last_pid };
    if (step_ms == 0)
        step_ms = 250;
    while (take_readings(readings, tracked, window_ms))
        sleep_ms(step_ms);

    static const char *const words[] = { "", "low", "medium", "high" };
    bool changed = false;
    int measured = 0;
    for (size_t i = 0; i < count; i++) {
        const struct startup_entry *e = &entries[i];
        if (!e->enabled)
            continue;                   /* not started: its reading stays */
        char section[SETTINGS_NAME_MAX];
        section_of(e->id, section, sizeof section);
        const struct reading *r = NULL;
        for (size_t k = 0; k < tracked; k++)
            if (readings[k].entry == i && readings[k].seen)
                r = &readings[k];
        if (r == NULL) {
            if (e->impact != STARTUP_IMPACT_NONE) {
                settings_remove(s, section, "impact_cpu_ms");
                settings_remove(s, section, "impact_read_bytes");
                settings_remove(s, section, "impact");
                changed = true;
            }
            continue;
        }
        enum startup_impact impact = startup_impact_rate(r->cpu_ms, r->read_bytes);
        if (settings_set_int(s, section, "impact_cpu_ms", (int64_t)r->cpu_ms) == 0 &&
            settings_set_int(s, section, "impact_read_bytes", (int64_t)r->read_bytes) == 0 &&
            settings_set_string(s, section, "impact", words[impact]) == 0)
            changed = true;
        measured++;
        say(runner, "%s (%s): %s impact: %lu ms of CPU, %lu KB read in its first %lu s", e->id,
            e->program, words[impact], (unsigned long)r->cpu_ms,
            (unsigned long)(r->read_bytes / 1024), (unsigned long)(window_ms / 1000));
    }
    if (changed) {
        int err = settings_save(s);
        if (err < 0)
            say(runner, "the impact could not be saved in %s: %s", settings_path(s),
                error_name(err));
    }
    settings_close(s);
    return measured;
}

/*
 * vars.c - kosh's variables (kosh.h).
 *
 * One list of "NAME=value" strings: what kosh found on its start stack
 * (its environment, proc/environment.h: PATH, HOME, USER, ...) and what
 * was set since with NAME=value. Every one of them is passed to each
 * program kosh starts, so `LANG=x` then `prog` works as people expect,
 * without sh's separate `export`.
 *
 * The limits are the kernel's (SPAWN_MAX_ENV strings, SPAWN_MAX_ENV_BYTES
 * bytes in all): a set that would pass them is refused here, with a
 * message, instead of every later program failing to start with -E2BIG.
 */
#include "kosh.h"

static char  *vars[KOSH_VARS_MAX];
static size_t var_count;
static size_t var_bytes;                /* all strings with their '\0's */

/* The entry for `name` (length bytes), or -1. */
static int find(const char *name, size_t length)
{
    for (size_t i = 0; i < var_count; i++)
        if (strncmp(vars[i], name, length) == 0 && vars[i][length] == '=')
            return (int)i;
    return -1;
}

void vars_init(char **envp)
{
    var_count = 0;
    var_bytes = 0;
    for (size_t i = 0; envp != NULL && envp[i] != NULL; i++) {
        size_t name_length;
        if (!kosh_is_assignment(envp[i], &name_length))
            continue;                   /* not NAME=value: not ours to keep */
        vars_set(envp[i], name_length, envp[i] + name_length + 1);
    }
}

const char *vars_get(const char *name, size_t length)
{
    int i = find(name, length);
    return i < 0 ? NULL : vars[i] + length + 1;
}

int vars_set(const char *name, size_t name_length, const char *value)
{
    if (!kosh_valid_name(name, name_length))
        return -EINVAL;
    size_t value_length = strlen(value);
    size_t size = name_length + 1 + value_length + 1;
    int old = find(name, name_length);
    size_t freed = old >= 0 ? strlen(vars[old]) + 1 : 0;
    if (var_bytes - freed + size > KOSH_VARS_BYTES)
        return -E2BIG;
    if (old < 0 && var_count == KOSH_VARS_MAX)
        return -E2BIG;
    char *entry = malloc(size);
    if (entry == NULL)
        return -ENOMEM;
    memcpy(entry, name, name_length);
    entry[name_length] = '=';
    memcpy(entry + name_length + 1, value, value_length + 1);
    if (old >= 0) {
        free(vars[old]);
        vars[old] = entry;
    } else {
        vars[var_count++] = entry;
    }
    var_bytes = var_bytes - freed + size;
    return 0;
}

int vars_unset(const char *name)
{
    size_t length = strlen(name);
    if (!kosh_valid_name(name, length))
        return -EINVAL;
    int i = find(name, length);
    if (i < 0)
        return -ENOENT;
    var_bytes -= strlen(vars[i]) + 1;
    free(vars[i]);
    vars[i] = vars[--var_count];
    return 0;
}

const char *const *vars_environment(size_t *count)
{
    *count = var_count;
    return (const char *const *)vars;
}

const char *vars_lookup(const char *name, size_t length, void *context)
{
    (void)context;
    if (length == 1 && name[0] == '?') {
        snprintf(kosh.last_code_text, sizeof kosh.last_code_text, "%d", kosh.last_code);
        return kosh.last_code_text;
    }
    return vars_get(name, length);
}

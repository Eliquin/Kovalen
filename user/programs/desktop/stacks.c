/*
 * stacks.c - which apps are pinned, and the launcher's stacks (folders of
 * apps), saved per user in desktop.conf:
 *
 *   [apps]
 *   pinned = files,music,terminal
 *   [stacks]
 *   count = 1
 *   name0 = System Tools
 *   apps0 = taskmgr,sysmon,disks
 *
 * Apps are named by their program (the catalog's name for the desktop's
 * own ones), so a list survives apps being added to the catalog. Without
 * a saved list, the catalog's own `pinned` marks and one "System Tools"
 * stack are used. An app is in at most one stack; a stack with fewer
 * than one app is removed.
 */
#include "desktop.h"

#define LIST_MAX 512

struct stack app_stacks[STACK_MAX];
int app_stack_count;

static bool pinned[APPS_CATALOG_MAX];   /* every app of the catalog (audit 15) */
static bool loaded;

static const char *app_key(int a)
{
    return apps[a].program != NULL ? apps[a].program : apps[a].name;
}

static int app_by_key(const char *key, size_t length)
{
    for (int a = 0; a < app_count; a++) {
        const char *k = app_key(a);
        if (strlen(k) == length && strncmp(k, key, length) == 0)
            return a;
    }
    return -1;
}

/* "a,b,c" -> app indexes; unknown names are skipped. */
static int parse_list(const char *text, int *out, int max)
{
    int n = 0;
    while (*text != '\0' && n < max) {
        while (*text == ' ' || *text == ',')
            text++;
        const char *start = text;
        while (*text != '\0' && *text != ',')
            text++;
        size_t length = (size_t)(text - start);
        while (length > 0 && start[length - 1] == ' ')
            length--;
        int a = length > 0 ? app_by_key(start, length) : -1;
        if (a >= 0)
            out[n++] = a;
    }
    return n;
}

static void write_list(char *out, size_t size, const int *list, int n)
{
    size_t used = 0;
    out[0] = '\0';
    for (int i = 0; i < n; i++) {
        int w = snprintf(out + used, size - used, "%s%s", i > 0 ? "," : "", app_key(list[i]));
        if (w < 0 || (size_t)w >= size - used)
            break;                      /* doesn't fit: the rest is left out */
        used += (size_t)w;
    }
    out[used] = '\0';
}

static void load(void)
{
    if (loaded)
        return;
    loaded = true;
    struct settings *s = desktop.settings;
    const char *list = s != NULL ? settings_get_string(s, "apps", "pinned", NULL) : NULL;
    for (int a = 0; a < app_count && a < APPS_CATALOG_MAX; a++)
        pinned[a] = list == NULL && apps[a].pinned;
    if (list != NULL) {
        int found[APPS_CATALOG_MAX];
        int n = parse_list(list, found, APPS_CATALOG_MAX);
        for (int i = 0; i < n; i++)
            pinned[found[i]] = true;
    }

    app_stack_count = 0;
    int64_t count = s != NULL ? settings_get_int(s, "stacks", "count", -1) : -1;
    if (count < 0) {
        static const char *const tools[] = { "taskmgr", "sysmon", "disks" };
        struct stack *k = &app_stacks[app_stack_count++];
        strlcpy(k->name, "System Tools", sizeof k->name);
        k->count = 0;
        for (size_t i = 0; i < sizeof tools / sizeof tools[0]; i++) {
            int a = app_by_key(tools[i], strlen(tools[i]));
            if (a >= 0)
                k->apps[k->count++] = a;
        }
        if (k->count == 0)
            app_stack_count = 0;
        return;
    }
    for (int i = 0; i < count && app_stack_count < STACK_MAX; i++) {
        char key[16];
        snprintf(key, sizeof key, "name%d", i);
        const char *name = settings_get_string(s, "stacks", key, "Stack");
        snprintf(key, sizeof key, "apps%d", i);
        const char *members = settings_get_string(s, "stacks", key, "");
        struct stack *k = &app_stacks[app_stack_count];
        strlcpy(k->name, name, sizeof k->name);
        k->count = 0;
        int found[STACK_APPS_MAX];
        int n = parse_list(members, found, STACK_APPS_MAX);
        for (int j = 0; j < n; j++)
            if (stack_of(found[j]) < 0)             /* in one stack only */
                k->apps[k->count++] = found[j];
        if (k->count > 0)
            app_stack_count++;
    }
}

static void save(void)
{
    struct settings *s = desktop.settings;
    if (s == NULL)
        return;
    char text[LIST_MAX];
    int list[APPS_CATALOG_MAX], n = 0;
    for (int a = 0; a < app_count && a < APPS_CATALOG_MAX; a++)
        if (pinned[a])
            list[n++] = a;
    write_list(text, sizeof text, list, n);
    settings_set_string(s, "apps", "pinned", text);
    /* Old entries past the new count would only be ignored; drop them. */
    for (int i = app_stack_count; i < STACK_MAX; i++) {
        char key[16];
        snprintf(key, sizeof key, "name%d", i);
        settings_remove(s, "stacks", key);
        snprintf(key, sizeof key, "apps%d", i);
        settings_remove(s, "stacks", key);
    }
    settings_set_int(s, "stacks", "count", app_stack_count);
    for (int i = 0; i < app_stack_count; i++) {
        char key[16];
        snprintf(key, sizeof key, "name%d", i);
        settings_set_string(s, "stacks", key, app_stacks[i].name);
        write_list(text, sizeof text, app_stacks[i].apps, app_stacks[i].count);
        snprintf(key, sizeof key, "apps%d", i);
        settings_set_string(s, "stacks", key, text);
    }
    settings_save(s);
}

void stacks_load(void)
{
    load();
}

/* The catalog changed (an app installed or removed moves the installed
 * apps' indexes) or the settings file did: read the lists again when
 * next asked (K1037). Lazy, so it is safe before the settings are open. */
void stacks_forget(void)
{
    loaded = false;
}

bool app_pinned(int a)
{
    load();
    return a >= 0 && a < app_count && a < APPS_CATALOG_MAX && pinned[a];
}

bool app_pinnable(int a)
{
    return a >= 0 && a < app_count && a < APPS_CATALOG_MAX && apps[a].internal == NULL;
}

void app_set_pinned(int a, bool on)
{
    load();
    if (!app_pinnable(a) || pinned[a] == on)
        return;
    pinned[a] = on;
    save();
    damage(bar_rect());
}

int stack_of(int a)
{
    for (int i = 0; i < app_stack_count; i++)
        for (int j = 0; j < app_stacks[i].count; j++)
            if (app_stacks[i].apps[j] == a)
                return i;
    return -1;
}

/* Take app a out of its stack; returns the index of a stack that became
 * empty and was removed, or -1. */
static int take_out(int a)
{
    int i = stack_of(a);
    if (i < 0)
        return -1;
    struct stack *k = &app_stacks[i];
    for (int j = 0; j < k->count; j++)
        if (k->apps[j] == a) {
            memmove(&k->apps[j], &k->apps[j + 1], (size_t)(k->count - j - 1) * sizeof k->apps[0]);
            k->count--;
            break;
        }
    if (k->count == 0) {
        memmove(&app_stacks[i], &app_stacks[i + 1], (size_t)(app_stack_count - i - 1) * sizeof app_stacks[0]);
        app_stack_count--;
        return i;
    }
    return -1;
}

int stack_create(int a, int b)
{
    load();
    if (app_stack_count == STACK_MAX || a < 0 || a == b)
        return -1;
    take_out(a);
    if (b >= 0)
        take_out(b);
    struct stack *k = &app_stacks[app_stack_count];
    strlcpy(k->name, "New stack", sizeof k->name);
    k->count = 0;
    k->apps[k->count++] = a;
    if (b >= 0)
        k->apps[k->count++] = b;
    app_stack_count++;
    save();
    return app_stack_count - 1;
}

bool stack_add(int stack, int a)
{
    load();
    if (stack < 0 || stack >= app_stack_count || stack_of(a) == stack)
        return false;
    if (app_stacks[stack].count == STACK_APPS_MAX)
        return false;
    /* Taking it out of another stack may remove that one and move ours. */
    int gone = take_out(a);
    if (gone >= 0 && gone < stack)
        stack--;
    app_stacks[stack].apps[app_stacks[stack].count++] = a;
    save();
    return true;
}

void stack_remove_app(int a)
{
    load();
    take_out(a);
    save();
}

void stack_delete(int stack)
{
    load();
    if (stack < 0 || stack >= app_stack_count)
        return;
    memmove(&app_stacks[stack], &app_stacks[stack + 1],
            (size_t)(app_stack_count - stack - 1) * sizeof app_stacks[0]);
    app_stack_count--;
    save();
}

void stack_rename(int stack, const char *name)
{
    load();
    if (stack < 0 || stack >= app_stack_count || name[0] == '\0')
        return;
    strlcpy(app_stacks[stack].name, name, sizeof app_stacks[stack].name);
    save();
}

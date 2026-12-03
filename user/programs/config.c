/*
 * config - look at and change settings from the command line: the LearnOS
 * counterpart of macOS's `defaults` (and of editing files in ~/.config on
 * Linux, which works here too: they are plain text, see settings.h).
 *
 *   config where                          where settings are kept
 *   config list                           every domain (program) with settings
 *   config show <domain>                  all its settings, yours marked
 *   config get <domain> <section.key>     one value
 *   config set [-s|-i|-b|-l] <domain> <section.key> <value...>
 *   config reset <domain> [section.key]   back to the default(s)
 *   config check [domain]                 lines in the files that can't be used
 *
 * A KEY is written section.key ("wallpaper.file"), split at the last dot;
 * a key before the first section is just "key". When a name itself has a
 * dot, write section/key ("fonts.v2/size").
 *
 * VALUES and their type. The shell has already taken the words apart, so
 * `set` joins the words of the value with spaces again, and then reads
 * them with the type the setting already has - from your file or from the
 * defaults - so `config set notepad view.font Mono Bold` is the string
 * "Mono Bold" and `config set notepad view.font_size 14` the number 14.
 * A value of the wrong type is refused: the program would ignore it. A new
 * setting (no type yet) is read like the file: 14, true, [a, b], or text.
 * -s, -i, -b, -l force string, integer, boolean, list.
 *
 * Changes take effect at once in programs that watch their settings (the
 * desktop), and the next time the program starts in the others.
 *
 * Exit code: 0 done, 1 failed (or `get`: not set; `check`: problems
 * found), 2 wrong use.
 */
#include "learnos.h"
#include "settings.h"

#define DOMAINS_MAX  128
#define VALUE_MAX    (SETTINGS_LINE_MAX + 1)

static void usage(void)
{
    printf("Settings of the programs, kept in " SETTINGS_FOLDER " (yours) over "
           SETTINGS_DEFAULTS " (LearnOS's).\n"
           "  config where                         where they are kept\n"
           "  config list                          the domains (programs) with settings\n"
           "  config show <domain>                 all its settings ('*': changed by you)\n"
           "  config get <domain> <section.key>    one value\n"
           "  config set <domain> <section.key> <value>\n"
           "                                       change one (-s -i -b -l: as a string,\n"
           "                                       integer, boolean, list)\n"
           "  config reset <domain> [section.key]  back to the default (all, or one)\n"
           "  config check [domain]                find lines that can't be used\n"
           "Example: config set desktop wallpaper.file /res/wallpaper.bmp\n");
}

/* ---------------------------------------------------------------- keys -- */

struct key {
    char section[SETTINGS_NAME_MAX];
    char key[SETTINGS_NAME_MAX];
};

/* "section.key", "section/key" or "key" into k; false (said why) if bad. */
static bool parse_key(const char *text, struct key *k)
{
    const char *split = strchr(text, '/');
    if (split == NULL)
        split = strrchr(text, '.');
    size_t section_length = split ? (size_t)(split - text) : 0;
    const char *key = split ? split + 1 : text;
    if (section_length >= sizeof k->section || strlen(key) >= sizeof k->key) {
        printf("config: '%s': the name is too long\n", text);
        return false;
    }
    memcpy(k->section, text, section_length);
    k->section[section_length] = '\0';
    memcpy(k->key, key, strlen(key) + 1);
    if (k->key[0] == '\0') {
        printf("config: '%s': which key? (write section.key)\n", text);
        return false;
    }
    for (const char *c = text; *c; c++) {
        bool ok = (*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') ||
                  (*c >= '0' && *c <= '9') || *c == '_' || *c == '-' || *c == '.' ||
                  (*c == '/' && c == split);
        if (!ok) {
            printf("config: '%s': names have letters, digits, '_', '-' and '.' only\n",
                   text);
            return false;
        }
    }
    return true;
}

/* "section.key" for messages. */
static const char *key_text(const struct key *k, char *out, size_t size)
{
    if (k->section[0] == '\0')
        snprintf(out, size, "%s", k->key);
    else
        snprintf(out, size, "%s.%s", k->section, k->key);
    return out;
}

static const char *type_name(enum settings_type type)
{
    switch (type) {
    case SETTINGS_STRING: return "a string";
    case SETTINGS_INT:    return "an integer";
    case SETTINGS_BOOL:   return "a boolean (true/false)";
    case SETTINGS_LIST:   return "a list";
    default:              return "not set";
    }
}

static struct settings *open_domain(const char *domain)
{
    if (!settings_domain_valid(domain)) {
        printf("config: '%s' is not a domain name (lower-case letters, digits, '-', '_')\n",
               domain);
        return NULL;
    }
    struct settings *s = settings_open(domain);
    if (s == NULL)
        printf("config: can't open the settings of %s: out of memory\n", domain);
    return s;
}

static void print_problems(const struct settings *s)
{
    for (size_t i = 0; i < settings_problem_count(s); i++)
        printf("  ! %s\n", settings_problem(s, i));
}

/* -------------------------------------------------------------- domains -- */

struct domain_list {
    char   names[DOMAINS_MAX][SETTINGS_DOMAIN_MAX + 1];
    bool   changed[DOMAINS_MAX];        /* has a file in /config            */
    size_t count;
};

static void add_domains(struct domain_list *list, const char *folder, bool user)
{
    int dir = file_open(folder, FILE_READ | FILE_DIRECTORY);
    if (dir < 0)
        return;
    struct file_entry entry;
    while (dir_read(dir, &entry) == 1) {
        size_t n = strlen(entry.name);
        if (entry.type != FILE_TYPE_FILE || n <= 5 || strcmp(entry.name + n - 5, ".conf") != 0)
            continue;
        char name[SETTINGS_DOMAIN_MAX + 2];
        if (n - 5 > SETTINGS_DOMAIN_MAX)
            continue;
        memcpy(name, entry.name, n - 5);
        name[n - 5] = '\0';
        /* FAT shows names in upper case if they were made elsewhere. */
        for (char *c = name; *c; c++)
            if (*c >= 'A' && *c <= 'Z')
                *c = (char)(*c - 'A' + 'a');
        if (!settings_domain_valid(name))
            continue;
        size_t i = 0;
        while (i < list->count && strcmp(list->names[i], name) != 0)
            i++;
        if (i == list->count) {
            if (list->count == DOMAINS_MAX)
                continue;
            memcpy(list->names[i], name, strlen(name) + 1);
            list->changed[i] = false;
            list->count++;
        }
        if (user)
            list->changed[i] = true;
    }
    handle_close(dir);
    /* Sorted by name (insertion sort: a few dozen at most). */
    for (size_t i = 1; i < list->count; i++) {
        for (size_t j = i; j > 0 && strcmp(list->names[j - 1], list->names[j]) > 0; j--) {
            char t[SETTINGS_DOMAIN_MAX + 1];
            memcpy(t, list->names[j], sizeof t);
            memcpy(list->names[j], list->names[j - 1], sizeof t);
            memcpy(list->names[j - 1], t, sizeof t);
            bool c = list->changed[j];
            list->changed[j] = list->changed[j - 1];
            list->changed[j - 1] = c;
        }
    }
}

static struct domain_list domains;      /* static: 4 KiB is a lot of stack */

static void find_domains(void)
{
    domains.count = 0;
    add_domains(&domains, SETTINGS_DEFAULTS, false);
    add_domains(&domains, SETTINGS_FOLDER, true);
}

/* ------------------------------------------------------------- commands -- */

static int cmd_where(void)
{
    struct fs_info info;
    bool kept = settings_persistent();
    printf("Your settings:  " SETTINGS_FOLDER "/<domain>.conf\n");
    if (fs_info(SETTINGS_FOLDER, &info) < 0) {
        printf("                (missing: settings can't be saved)\n");
    } else if (kept) {
        printf("                on the %s disk%s%s, in the folder LearnOS/Config:\n"
               "                kept when the computer restarts\n",
               info.type, info.label[0] ? " " : "", info.label);
    } else {
        printf("                in memory: lost at shutdown. To keep them, give the\n"
               "                computer a FAT32 disk ('disks', 'format', 'mount').\n");
    }
    printf("The defaults:   " SETTINGS_DEFAULTS "/<domain>.conf (part of LearnOS, read-only)\n");
    printf("A setting is looked up in yours, then in the defaults.\n");
    return 0;
}

static int cmd_list(void)
{
    find_domains();
    if (domains.count == 0) {
        printf("No settings anywhere yet.\n");
        return 0;
    }
    printf("%-20s %s\n", "DOMAIN", "CHANGED BY YOU");
    for (size_t i = 0; i < domains.count; i++)
        printf("%-20s %s\n", domains.names[i], domains.changed[i] ? "yes" : "-");
    return 0;
}

struct show_state {
    char        section[SETTINGS_NAME_MAX];
    size_t      count;
};

static void show_one(void *context, const char *section, const char *key, const char *text,
                     enum settings_type type, enum settings_source source)
{
    (void)type;
    struct show_state *st = context;
    if ((st->count == 0 && section[0] != '\0') ||
        (st->count > 0 && strcmp(st->section, section) != 0)) {
        printf("%s[%s]\n", st->count ? "\n" : "", section);
        strlcpy(st->section, section, sizeof st->section);
    }
    printf("%c %s = %s\n", source == SETTINGS_FROM_USER ? '*' : ' ', key, text);
    st->count++;
}

static int cmd_show(const char *domain)
{
    struct settings *s = open_domain(domain);
    if (s == NULL)
        return 1;
    printf("# %s   ('*' = yours, in %s)\n", domain, settings_path(s));
    struct show_state st = { 0 };
    settings_each(s, show_one, &st);
    if (st.count == 0)
        printf("(no settings: the program uses its own defaults)\n");
    if (settings_problem_count(s) > 0) {
        printf("\nProblems:\n");
        print_problems(s);
    }
    settings_close(s);
    return 0;
}

/* Find the file-syntax text of one setting (for lists). */
struct find_state {
    const struct key *k;
    char             *out;
    size_t            size;
    bool              found;
};

static void find_one(void *context, const char *section, const char *key, const char *text,
                     enum settings_type type, enum settings_source source)
{
    (void)type;
    (void)source;
    struct find_state *f = context;
    if (strcmp(section, f->k->section) == 0 && strcmp(key, f->k->key) == 0) {
        strlcpy(f->out, text, f->size);
        f->found = true;
    }
}

static int cmd_get(const char *domain, const char *key_arg)
{
    struct key k;
    if (!parse_key(key_arg, &k))
        return 2;
    struct settings *s = open_domain(domain);
    if (s == NULL)
        return 1;
    int code = 0;
    char name[2 * SETTINGS_NAME_MAX];
    enum settings_type type = settings_type_of(s, k.section, k.key, NULL);
    switch (type) {
    case SETTINGS_STRING:
        printf("%s\n", settings_get_string(s, k.section, k.key, ""));
        break;
    case SETTINGS_INT:
        printf("%ld\n", (long)settings_get_int(s, k.section, k.key, 0));
        break;
    case SETTINGS_BOOL:
        printf("%s\n", settings_get_bool(s, k.section, k.key, false) ? "true" : "false");
        break;
    case SETTINGS_LIST: {
        static char text[VALUE_MAX];
        struct find_state f = { &k, text, sizeof text, false };
        settings_each(s, find_one, &f);
        printf("%s\n", f.found ? text : "[]");
        break;
    }
    default:
        printf("config: %s has no setting %s\n", domain, key_text(&k, name, sizeof name));
        code = 1;
    }
    settings_close(s);
    return code;
}

/* Is text a bare list ("a, b") or one in brackets ("[a, b]")? Give the
 * bracketed form. */
static void as_list(const char *text, char *out, size_t size)
{
    while (*text == ' ')
        text++;
    if (text[0] == '[')
        strlcpy(out, text, size);
    else
        snprintf(out, size, "[%s]", text);
}

static int cmd_set(int argc, char **argv)
{
    /* config set [-s|-i|-b|-l] <domain> <key> <value...> */
    enum settings_type forced = SETTINGS_NONE;
    int at = 2;
    if (at < argc && argv[at][0] == '-' && argv[at][1] != '\0' && argv[at][2] == '\0') {
        switch (argv[at][1]) {
        case 's': forced = SETTINGS_STRING; break;
        case 'i': forced = SETTINGS_INT; break;
        case 'b': forced = SETTINGS_BOOL; break;
        case 'l': forced = SETTINGS_LIST; break;
        default:
            printf("config: unknown option '%s' (-s, -i, -b or -l)\n", argv[at]);
            return 2;
        }
        at++;
    }
    if (argc - at < 3) {
        printf("Usage: config set [-s|-i|-b|-l] <domain> <section.key> <value>\n");
        return 2;
    }
    const char *domain = argv[at];
    struct key k;
    if (!parse_key(argv[at + 1], &k))
        return 2;
    static char value[VALUE_MAX];
    value[0] = '\0';
    for (int i = at + 2; i < argc; i++) {
        if (i > at + 2)
            strlcpy(value + strlen(value), " ", sizeof value - strlen(value));
        size_t used = strlen(value);
        if (strlcpy(value + used, argv[i], sizeof value - used) >= sizeof value - used) {
            printf("config: the value is too long\n");
            return 2;
        }
    }

    struct settings *s = open_domain(domain);
    if (s == NULL)
        return 1;
    char name[2 * SETTINGS_NAME_MAX];
    key_text(&k, name, sizeof name);
    enum settings_source source;
    enum settings_type known = settings_type_of(s, k.section, k.key, &source);
    enum settings_type want = forced != SETTINGS_NONE ? forced : known;
    if (forced != SETTINGS_NONE && known != SETTINGS_NONE && forced != known) {
        printf("config: %s is %s; a value of another type would be ignored by %s.\n"
               "        ('config reset %s %s' first, to change its type)\n",
               name, type_name(known), domain, domain, name);
        settings_close(s);
        return 1;
    }

    char error[160] = "";
    int err;
    if (want == SETTINGS_STRING) {
        err = settings_set_string(s, k.section, k.key, value);
        if (err == -E2BIG)
            snprintf(error, sizeof error, "the value is too long (one line: 1024 characters)");
    } else {
        static char text[VALUE_MAX + 2];
        if (want == SETTINGS_LIST)
            as_list(value, text, sizeof text);
        else
            strlcpy(text, value, sizeof text);
        err = settings_set_text(s, k.section, k.key, text, error, sizeof error);
        if (err == -EINVAL && want == SETTINGS_NONE) {
            /* New, and not in the file's syntax (e.g. "two words"): text. */
            err = settings_set_string(s, k.section, k.key, value);
        } else if (err == 0 && want != SETTINGS_NONE &&
                   settings_type_of(s, k.section, k.key, NULL) != want) {
            snprintf(error, sizeof error, "%s is %s; '%s' isn't one", name, type_name(want),
                     value);
            err = -EINVAL;
        }
    }
    if (err == 0)
        err = settings_save(s);
    if (err < 0) {
        if (error[0] != '\0')
            printf("config: %s\n", error);
        else
            printf("config: can't save %s: %s\n", settings_path(s), error_name(err));
        settings_close(s);
        return 1;
    }
    if (!settings_persistent())
        printf("(saved in memory only: no FAT32 disk - see 'config where')\n");
    settings_close(s);
    return 0;
}

static int cmd_reset(const char *domain, const char *key_arg)
{
    struct key k;
    if (key_arg != NULL && !parse_key(key_arg, &k))
        return 2;
    struct settings *s = open_domain(domain);
    if (s == NULL)
        return 1;
    int err = key_arg ? settings_remove(s, k.section, k.key) : settings_remove_all(s);
    if (err == 0)
        err = settings_save(s);
    if (err < 0)
        printf("config: can't reset %s: %s\n", settings_path(s), error_name(err));
    else if (key_arg == NULL)
        printf("%s: back to the defaults\n", domain);
    settings_close(s);
    return err < 0 ? 1 : 0;
}

static int check_domain(const char *domain, bool quiet_if_fine)
{
    struct settings *s = open_domain(domain);
    if (s == NULL)
        return 1;
    size_t problems = settings_problem_count(s);
    if (problems > 0) {
        printf("%s: %lu problem(s)\n", domain, (unsigned long)problems);
        print_problems(s);
    } else if (!quiet_if_fine) {
        printf("%s: fine\n", domain);
    }
    settings_close(s);
    return problems > 0 ? 1 : 0;
}

static int cmd_check(const char *domain)
{
    if (domain != NULL)
        return check_domain(domain, false);
    find_domains();
    int bad = 0;
    for (size_t i = 0; i < domains.count; i++)
        bad += check_domain(domains.names[i], true);
    printf("%lu domain(s) checked: %s\n", (unsigned long)domains.count,
           bad ? "see the problems above" : "all fine");
    return bad ? 1 : 0;
}

int main(int argc, char **argv)
{
    if (argc < 2 || strcmp(argv[1], "help") == 0 || strcmp(argv[1], "-h") == 0 ||
        strcmp(argv[1], "--help") == 0) {
        usage();
        return argc < 2 ? 2 : 0;
    }
    const char *command = argv[1];
    if (strcmp(command, "where") == 0 && argc == 2)
        return cmd_where();
    if (strcmp(command, "list") == 0 && argc == 2)
        return cmd_list();
    if (strcmp(command, "show") == 0 && argc == 3)
        return cmd_show(argv[2]);
    if (strcmp(command, "get") == 0 && argc == 4)
        return cmd_get(argv[2], argv[3]);
    if (strcmp(command, "set") == 0)
        return cmd_set(argc, argv);
    if (strcmp(command, "reset") == 0 && (argc == 3 || argc == 4))
        return cmd_reset(argv[2], argc == 4 ? argv[3] : NULL);
    if (strcmp(command, "check") == 0 && argc <= 3)
        return cmd_check(argc == 3 ? argv[2] : NULL);
    printf("config: '%s' with %d argument(s)? See:\n", command, argc - 2);
    usage();
    return 2;
}

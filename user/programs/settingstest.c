/*
 * settingstest - checks the settings library (settings.h) for real: in
 * /config, with files, crashes simulated by leaving files behind, and
 * several programs saving the same domain at once.
 *
 *     run settingstest              all the tests (exit code = failures)
 *     run settingstest hammer N     (used by the tests) save key wN of the
 *                                   domain settingstest 20 times
 *     run settingstest save FOLDER N
 *                                   (the kernel's power-cut test) save
 *                                   values made from N in FOLDER/safe.conf
 *
 * It works in the domain "settingstest" (and "settingstest-b") and
 * removes their files again. The defaults layer is checked with the real
 * /res/defaults/desktop.conf, which it only reads.
 */
#include "kovalen.h"
#include "settings.h"

#define DOMAIN        "settingstest"
#define FILE_PATH     SETTINGS_FOLDER "/" DOMAIN ".conf"
#define HAMMERS       4
#define HAMMER_ROUNDS 20

static int failures;

#define EXPECT(call, expected)                                                 \
    do {                                                                       \
        int64_t got_ = (int64_t)(call);                                        \
        if (got_ != (int64_t)(expected)) {                                     \
            printf("settingstest: FAILED line %d: %s = %ld, expected %ld\n",   \
                   __LINE__, #call, (long)got_, (long)(expected));             \
            failures++;                                                        \
        }                                                                      \
    } while (0)

#define EXPECT_TEXT(call, expected)                                            \
    do {                                                                       \
        const char *got_ = (call);                                             \
        if (got_ == NULL || strcmp(got_, (expected)) != 0) {                   \
            printf("settingstest: FAILED line %d: %s = \"%s\", expected "      \
                   "\"%s\"\n", __LINE__, #call, got_ ? got_ : "(null)",        \
                   (expected));                                                \
            failures++;                                                        \
        }                                                                      \
    } while (0)

/* ------------------------------------------------------------- helpers -- */

static void remove_files(const char *domain)
{
    static const char *const suffixes[] = { "", ".new", ".old", ".lock" };
    for (size_t i = 0; i < sizeof suffixes / sizeof suffixes[0]; i++) {
        char path[96];
        snprintf(path, sizeof path, SETTINGS_FOLDER "/%s.conf%s", domain, suffixes[i]);
        file_delete(path);
    }
}

static int write_text(const char *path, const char *text, size_t size)
{
    int h = file_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
    if (h < 0)
        return h;
    long n = file_write(h, text, size);
    handle_close(h);
    return n == (long)size ? 0 : -EIO;
}

/* The file's text into buffer ('\0'-terminated); its length or an error. */
static long read_text(const char *path, char *buffer, size_t capacity)
{
    int h = file_open(path, FILE_READ);
    if (h < 0)
        return h;
    long n = file_read(h, buffer, capacity - 1);
    handle_close(h);
    if (n >= 0)
        buffer[n] = '\0';
    return n;
}

static bool file_there(const char *path)
{
    struct file_info info;
    return file_stat(path, &info) == 0;
}

static bool contains(const char *text, const char *part)
{
    return text != NULL && strstr(text, part) != NULL;   /* (no such problem: NULL) */
}

/* -------------------------------------------------------------- tests -- */

static void test_names_and_null(void)
{
    EXPECT(settings_domain_valid("notepad"), 1);
    EXPECT(settings_domain_valid("task-manager_2"), 1);
    EXPECT(settings_domain_valid(""), 0);
    EXPECT(settings_domain_valid("Notepad"), 0);           /* lower case only */
    EXPECT(settings_domain_valid("../etc"), 0);
    EXPECT(settings_domain_valid("-x"), 0);
    EXPECT(settings_domain_valid("a234567890123456789012345678901234"), 0);
    EXPECT(settings_open("bad/name") == NULL, 1);

    /* NULL works everywhere. */
    EXPECT_TEXT(settings_get_string(NULL, "a", "b", "fb"), "fb");
    EXPECT(settings_get_int(NULL, "a", "b", 7), 7);
    EXPECT(settings_get_bool(NULL, "a", "b", true), 1);
    EXPECT(settings_set_int(NULL, "a", "b", 1), -EINVAL);
    EXPECT(settings_save(NULL), -EINVAL);
    EXPECT(settings_refresh(NULL), 0);
    EXPECT(settings_problem_count(NULL), 0);
    settings_close(NULL);
}

static void test_values(void)
{
    remove_files(DOMAIN);
    struct settings *s = settings_open(DOMAIN);
    EXPECT(s != NULL, 1);
    if (s == NULL)
        return;
    EXPECT_TEXT(settings_path(s), FILE_PATH);
    EXPECT(settings_dirty(s), 0);
    EXPECT(settings_get_int(s, "view", "size", 14), 14);           /* fallback */
    EXPECT(settings_type_of(s, "view", "size", NULL), SETTINGS_NONE);

    EXPECT(settings_set_int(s, "view", "size", -42), 0);
    EXPECT(settings_set_bool(s, "view", "wrap", true), 0);
    EXPECT(settings_set_string(s, "view", "font", "Mono \"bold\"\n\\"), 0);
    static const char *const files[] = { "/tmp/a.txt", "b, c", "" };
    EXPECT(settings_set_list(s, "recent", "files", files, 3), 0);
    EXPECT(settings_set_int(s, NULL, "top", 1), 0);                /* section "" */
    EXPECT(settings_dirty(s), 1);

    EXPECT(settings_get_int(s, "view", "size", 0), -42);
    EXPECT(settings_get_int_in(s, "view", "size", 9, 0, 100), 9);  /* out of range */
    EXPECT(settings_get_bool(s, "view", "wrap", false), 1);
    EXPECT_TEXT(settings_get_string(s, "view", "font", ""), "Mono \"bold\"\n\\");
    EXPECT(settings_get_int(s, "view", "font", 5), 5);             /* wrong type */
    EXPECT(settings_get_int(s, "", "top", 0), 1);
    const char *items[8];
    EXPECT(settings_get_list(s, "recent", "files", items, 8), 3);
    EXPECT_TEXT(items[1], "b, c");
    EXPECT_TEXT(items[2], "");
    EXPECT(settings_get_list(s, "recent", "files", items, 2), 2);
    enum settings_source source = SETTINGS_FROM_DEFAULTS;
    EXPECT(settings_type_of(s, "view", "wrap", &source), SETTINGS_BOOL);
    EXPECT(source, SETTINGS_FROM_USER);

    /* Text in the file's syntax. */
    char error[128];
    EXPECT(settings_set_text(s, "n", "hex", "0x1F", error, sizeof error), 0);
    EXPECT(settings_get_int(s, "n", "hex", 0), 31);
    EXPECT(settings_set_text(s, "n", "word", "plain-word", error, sizeof error), 0);
    EXPECT_TEXT(settings_get_string(s, "n", "word", ""), "plain-word");
    EXPECT(settings_set_text(s, "n", "list", "[1, true, \"x\"]", error, sizeof error), 0);
    EXPECT(settings_get_list(s, "n", "list", items, 8), 3);
    EXPECT_TEXT(items[0], "1");
    EXPECT_TEXT(items[1], "true");
    EXPECT(settings_set_text(s, "n", "bad", "\"open", error, sizeof error), -EINVAL);
    EXPECT(error[0] != '\0', 1);
    EXPECT(settings_set_text(s, "n", "big", "99999999999999999999", error, sizeof error),
           -EINVAL);
    EXPECT(settings_set_text(s, "bad section", "k", "1", error, sizeof error), -EINVAL);

    /* Names and limits. */
    EXPECT(settings_set_int(s, "a b", "k", 1), -EINVAL);
    EXPECT(settings_set_int(s, "a", "", 1), -EINVAL);
    EXPECT(settings_set_int(s, "a", "k=1", 1), -EINVAL);
    EXPECT(settings_set_string(s, "a", "k", NULL), -EINVAL);
    static char long_text[SETTINGS_LINE_MAX + 1];
    memset(long_text, 'x', SETTINGS_LINE_MAX);
    EXPECT(settings_set_string(s, "a", "k", long_text), -E2BIG);
    const char *many[SETTINGS_LIST_MAX + 1];
    for (size_t i = 0; i <= SETTINGS_LIST_MAX; i++)
        many[i] = "i";
    EXPECT(settings_set_list(s, "a", "k", many, SETTINGS_LIST_MAX + 1), -E2BIG);
    EXPECT(settings_type_of(s, "a", "k", NULL), SETTINGS_NONE);     /* nothing set */

    /* Saved, and read back by a second object. */
    EXPECT(settings_save(s), 0);
    EXPECT(settings_dirty(s), 0);
    EXPECT(settings_save(s), 0);                                   /* nothing to do */
    struct settings *t = settings_open(DOMAIN);
    EXPECT(settings_get_int(t, "view", "size", 0), -42);
    EXPECT_TEXT(settings_get_string(t, "view", "font", ""), "Mono \"bold\"\n\\");
    EXPECT(settings_get_list(t, "recent", "files", items, 8), 3);
    EXPECT_TEXT(items[1], "b, c");
    EXPECT(settings_problem_count(t), 0);
    settings_close(t);

    /* The file is plain text, keys before the first section first. */
    static char text[4096];
    EXPECT(read_text(FILE_PATH, text, sizeof text) > 0, 1);
    EXPECT(text[0] == 't', 1);                         /* "top = 1" leads   */
    EXPECT(contains(text, "[view]\nsize = -42\n"), 1);
    EXPECT(contains(text, "font = \"Mono \\\"bold\\\"\\n\\\\\"\n"), 1);
    EXPECT(contains(text, "files = [\"/tmp/a.txt\", \"b, c\", \"\"]"), 1);
    settings_close(s);
}

/* Comments, unknown keys and broken lines survive a save. */
static void test_preserving(void)
{
    remove_files(DOMAIN);
    static const char original[] =
        "# My notes about these settings\r\n"
        "[view]\r\n"
        "  size = 12   ; keep it small\r\n"
        "unknown_to_this_program = yes\r\n"
        "this line is nonsense\r\n"
        "size = 13\r\n"
        "[other]\r\n"
        "x = \"unterminated\r\n";
    EXPECT(write_text(FILE_PATH, original, sizeof original - 1), 0);
    struct settings *s = settings_open(DOMAIN);
    EXPECT(settings_get_int(s, "view", "size", 0), 13);           /* the last counts */
    EXPECT(settings_get_bool(s, "view", "unknown_to_this_program", false), 1);
    EXPECT(settings_problem_count(s), 2);
    const char *problem = settings_problem(s, 0);
    EXPECT(problem != NULL && contains(problem, "line 5"), 1);
    EXPECT(settings_problem(s, 5) == NULL, 1);

    EXPECT(settings_set_int(s, "view", "size", 20), 0);
    EXPECT(settings_set_int(s, "view", "added", 1), 0);
    EXPECT(settings_save(s), 0);
    static char text[4096];
    EXPECT(read_text(FILE_PATH, text, sizeof text) > 0, 1);
    EXPECT(contains(text, "# My notes about these settings\r\n"), 1);
    EXPECT(contains(text, "this line is nonsense\r\n"), 1);       /* kept      */
    EXPECT(contains(text, "x = \"unterminated\r\n"), 1);
    EXPECT(contains(text, "unknown_to_this_program = yes\r\n"), 1);
    /* The duplicate went; the last line got the value, its comment kept. */
    EXPECT(contains(text, "size = 12"), 0);
    EXPECT(contains(text, "size = 20\r\n"), 1);
    EXPECT(contains(text, "size = 20\r\nadded = 1\r\n[other]"), 1);
    settings_close(s);
}

/* Two programs change different keys: both changes survive. */
static void test_merging_and_refresh(void)
{
    remove_files(DOMAIN);
    struct settings *a = settings_open(DOMAIN);
    struct settings *b = settings_open(DOMAIN);
    EXPECT(settings_set_int(a, "x", "from_a", 1), 0);
    EXPECT(settings_set_int(b, "x", "from_b", 2), 0);
    EXPECT(settings_set_int(a, "x", "both", 10), 0);
    EXPECT(settings_set_int(b, "x", "both", 20), 0);
    EXPECT(settings_save(a), 0);
    EXPECT(settings_save(b), 0);                       /* merged onto a's   */
    EXPECT(settings_get_int(b, "x", "from_a", 0), 1);  /* b sees a's now    */
    EXPECT(settings_get_int(b, "x", "both", 0), 20);   /* the later save wins */

    /* a learns about b's save by refreshing; its own unsaved change stays. */
    EXPECT(settings_set_int(a, "x", "pending", 5), 0);
    EXPECT(settings_refresh(a), 1);
    EXPECT(settings_get_int(a, "x", "from_b", 0), 2);
    EXPECT(settings_get_int(a, "x", "pending", 0), 5);
    EXPECT(settings_refresh(a), 0);                    /* nothing new       */

    /* A removed setting falls back; remove_all deletes the file. */
    EXPECT(settings_remove(a, "x", "from_a"), 0);
    EXPECT(settings_get_int(a, "x", "from_a", -1), -1);
    EXPECT(settings_save(a), 0);
    struct settings *c = settings_open(DOMAIN);
    EXPECT(settings_get_int(c, "x", "from_a", -1), -1);
    EXPECT(settings_get_int(c, "x", "pending", 0), 5);
    EXPECT(settings_remove_all(c), 0);
    EXPECT(settings_get_int(c, "x", "pending", 0), 0);
    EXPECT(settings_save(c), 0);
    EXPECT(file_there(FILE_PATH), 0);
    EXPECT(settings_refresh(b), 1);                    /* b sees it go      */
    EXPECT(settings_get_int(b, "x", "both", 0), 0);
    settings_close(a);
    settings_close(b);
    settings_close(c);
}

/* What a crash leaves behind is put right. */
static void test_recovery(void)
{
    static const char good[] = "[r]\nvalue = 2\n";
    static const char older[] = "[r]\nvalue = 1\n";

    /* A crash between the two renames: .old and .new, no file. */
    remove_files(DOMAIN);
    EXPECT(write_text(FILE_PATH ".new", good, sizeof good - 1), 0);
    EXPECT(write_text(FILE_PATH ".old", older, sizeof older - 1), 0);
    struct settings *s = settings_open(DOMAIN);
    EXPECT(settings_get_int(s, "r", "value", 0), 2);
    EXPECT(file_there(FILE_PATH), 1);
    EXPECT(file_there(FILE_PATH ".new"), 0);
    EXPECT(file_there(FILE_PATH ".old"), 0);
    settings_close(s);

    /* A first save that crashed before its rename: the half file goes. */
    remove_files(DOMAIN);
    EXPECT(write_text(FILE_PATH ".new", "[r]\nval", 8), 0);
    s = settings_open(DOMAIN);
    EXPECT(settings_get_int(s, "r", "value", 0), 0);
    EXPECT(settings_set_int(s, "r", "value", 3), 0);
    EXPECT(settings_save(s), 0);
    EXPECT(file_there(FILE_PATH ".new"), 0);
    settings_close(s);

    /* The lock of a program that is gone is taken over at once ... */
    EXPECT(write_text(FILE_PATH ".lock", "", 0), 0);
    s = settings_open(DOMAIN);
    EXPECT(settings_set_int(s, "r", "value", 4), 0);
    uint64_t start = uptime_ms();
    EXPECT(settings_save(s), 0);
    EXPECT(uptime_ms() - start < 1000, 1);

    /* ... a lock someone holds is waited for, then -EBUSY. */
    int held = file_open(FILE_PATH ".lock", FILE_WRITE | FILE_CREATE | FILE_EXCLUSIVE);
    EXPECT(held >= 0, 1);
    EXPECT(settings_set_int(s, "r", "value", 5), 0);
    EXPECT(settings_save(s), -EBUSY);
    EXPECT(settings_dirty(s), 1);                      /* kept for later    */
    handle_close(held);
    EXPECT(settings_save(s), 0);
    settings_close(s);
    s = settings_open(DOMAIN);
    EXPECT(settings_get_int(s, "r", "value", 0), 5);
    settings_close(s);
}

/* ------------------------------------------- links, owners, a full file -- */

#define LINKS_DIR   "/tmp/settingstest-links"
#define VICTIM      "/tmp/settingstest-victim"
#define VICTIM2     "/tmp/settingstest-victim2"

static void remove_links_files(void)
{
    static const char *const names[] = { "/l.conf", "/l.conf.new", "/l.conf.old", "/l.conf.lock",
                                         "/n.conf", "/n.conf.lock" };
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
        char path[96];
        snprintf(path, sizeof path, LINKS_DIR "%s", names[i]);
        file_delete(path);
    }
    dir_delete(LINKS_DIR);
    file_delete(LINKS_DIR "-link");
    file_delete(VICTIM);
    file_delete(VICTIM2);
}

/* Audit 14, H1: no file operation follows a link someone planted in the
 * folder (root's `config --user NAME` saves in a folder NAME writes), and
 * a save keeps the file's mode and owner. */
static void test_links_and_owners(void)
{
    static const char victim_text[] = "not a settings file of this folder\n";
    char text[256];
    remove_links_files();
    EXPECT(dir_create(LINKS_DIR), 0);
    EXPECT(write_text(VICTIM, victim_text, sizeof victim_text - 1), 0);
    EXPECT(write_text(VICTIM2, victim_text, sizeof victim_text - 1), 0);

    /* The settings file is a link: not read, not written through. */
    EXPECT(file_symlink(VICTIM, LINKS_DIR "/l.conf"), 0);
    struct settings *s = settings_open_in(LINKS_DIR, "l");
    EXPECT(s != NULL, 1);
    EXPECT(settings_problem_count(s) >= 1, 1);
    EXPECT(contains(settings_problem(s, settings_problem_count(s) - 1), "is a link"), 1);
    EXPECT(settings_set_int(s, "x", "y", 1), 0);
    EXPECT(settings_save(s), -ELOOP);
    EXPECT(settings_dirty(s), 1);
    EXPECT(read_text(VICTIM, text, sizeof text), (long)sizeof victim_text - 1);
    EXPECT_TEXT(text, victim_text);
    struct file_info info;
    EXPECT(file_lstat(LINKS_DIR "/l.conf", &info), 0);
    EXPECT(info.type, FILE_TYPE_LINK);                 /* still the link    */

    /* The fixed temporary name is a link: deleted, never followed. */
    EXPECT(file_delete(LINKS_DIR "/l.conf"), 0);
    EXPECT(file_symlink(VICTIM2, LINKS_DIR "/l.conf.new"), 0);
    EXPECT(settings_save(s), 0);
    EXPECT(read_text(VICTIM2, text, sizeof text), (long)sizeof victim_text - 1);
    EXPECT_TEXT(text, victim_text);
    EXPECT(file_lstat(LINKS_DIR "/l.conf", &info), 0);
    EXPECT(info.type, FILE_TYPE_FILE);
    EXPECT(info.mode & FILE_MODE_BITS, 0644);          /* a first save      */
    EXPECT(file_there(LINKS_DIR "/l.conf.new"), 0);

    /* The lock's name is a link: taken over as a stale lock (the link is
     * deleted), never opened through. */
    EXPECT(file_symlink(VICTIM2, LINKS_DIR "/l.conf.lock"), 0);
    EXPECT(settings_set_int(s, "x", "y", 2), 0);
    EXPECT(settings_save(s), 0);
    EXPECT(read_text(VICTIM2, text, sizeof text), (long)sizeof victim_text - 1);
    EXPECT_TEXT(text, victim_text);
    EXPECT(file_there(LINKS_DIR "/l.conf.lock"), 0);
    settings_close(s);

    /* The folder itself is a link: refused as a whole. */
    EXPECT(file_symlink(LINKS_DIR, LINKS_DIR "-link"), 0);
    s = settings_open_in(LINKS_DIR "-link", "l");
    EXPECT(s != NULL, 1);
    EXPECT(contains(settings_problem(s, settings_problem_count(s) - 1), "is a link"), 1);
    EXPECT(settings_get_int(s, "x", "y", 0), 0);       /* not read through  */
    EXPECT(settings_set_int(s, "x", "y", 3), 0);
    EXPECT(settings_save(s), -ELOOP);
    settings_close(s);
    s = settings_open_in(LINKS_DIR, "l");
    EXPECT(settings_get_int(s, "x", "y", 0), 2);       /* unchanged         */
    settings_close(s);
    EXPECT(file_delete(LINKS_DIR "-link"), 0);

    /* A crash leftover of the old protocol whose .new is a link: the
     * link never becomes the settings file. */
    EXPECT(file_delete(LINKS_DIR "/l.conf"), 0);
    EXPECT(write_text(LINKS_DIR "/l.conf.old", "[x]\ny = 7\n", 10), 0);
    EXPECT(file_symlink(VICTIM2, LINKS_DIR "/l.conf.new"), 0);
    s = settings_open_in(LINKS_DIR, "l");
    EXPECT(settings_get_int(s, "x", "y", 0), 7);       /* .old came back    */
    EXPECT(file_lstat(LINKS_DIR "/l.conf", &info), 0);
    EXPECT(info.type, FILE_TYPE_FILE);
    EXPECT(file_there(LINKS_DIR "/l.conf.new"), 0);
    settings_close(s);

    /* The mode is kept; saved by root, the owner too - and a first save
     * in someone's folder gives the file to the folder's owner. */
    struct account_entry me;
    EXPECT(identity(&me), 0);
    EXPECT(file_chmod(LINKS_DIR "/l.conf", 0600), 0);
    if (me.uid == 0) {
        EXPECT(file_chown(LINKS_DIR "/l.conf", 1000, 1000), 0);
        EXPECT(file_chown(LINKS_DIR, 1000, 1000), 0);
    }
    s = settings_open_in(LINKS_DIR, "l");
    EXPECT(settings_set_int(s, "x", "y", 8), 0);
    EXPECT(settings_save(s), 0);
    settings_close(s);
    EXPECT(file_lstat(LINKS_DIR "/l.conf", &info), 0);
    EXPECT(info.mode & FILE_MODE_BITS, 0600);
    if (me.uid == 0) {
        EXPECT(info.uid, 1000);
        EXPECT(info.gid, 1000);
        s = settings_open_in(LINKS_DIR, "n");
        EXPECT(settings_set_int(s, "x", "y", 1), 0);
        EXPECT(settings_save(s), 0);
        settings_close(s);
        EXPECT(file_lstat(LINKS_DIR "/n.conf", &info), 0);
        EXPECT(info.uid, 1000);
        EXPECT(info.mode & FILE_MODE_BITS, 0644);
    }
    remove_links_files();
}

/* Audit 14, M1: a change that doesn't fit in the file as another program
 * left it (full: SETTINGS_ENTRIES_MAX) fails the save and stays pending -
 * it used to be dropped while the save said 0. */
static void test_full_file_keeps_changes(void)
{
    remove_files(DOMAIN);
    struct settings *s = settings_open(DOMAIN);
    EXPECT(settings_set_int(s, "mine", "fresh", 42), 0);
    /* Meanwhile another program fills the file. */
    size_t capacity = (size_t)SETTINGS_ENTRIES_MAX * 16 + 16, size = 0;
    char *full = malloc(capacity);
    EXPECT(full != NULL, 1);
    if (full == NULL) {
        settings_close(s);
        return;
    }
    size += (size_t)snprintf(full + size, capacity - size, "[full]\n");
    for (int i = 0; i < SETTINGS_ENTRIES_MAX; i++)
        size += (size_t)snprintf(full + size, capacity - size, "k%d = %d\n", i, i);
    EXPECT(write_text(FILE_PATH, full, size), 0);
    free(full);
    EXPECT(settings_save(s), -ENOSPC);
    EXPECT(settings_dirty(s), 1);                      /* still pending     */
    EXPECT(settings_get_int(s, "mine", "fresh", 0), 42);
    /* Room again: the change is saved. */
    EXPECT(write_text(FILE_PATH, "[full]\nk0 = 0\n", 14), 0);
    EXPECT(settings_save(s), 0);
    EXPECT(settings_dirty(s), 0);
    settings_close(s);
    s = settings_open(DOMAIN);
    EXPECT(settings_get_int(s, "mine", "fresh", 0), 42);
    EXPECT(settings_get_int(s, "full", "k0", 1), 0);
    settings_close(s);
    remove_files(DOMAIN);
}

/* audit 17, M1: after a save that failed, settings_discard drops the
 * change: it shows no more and a later save does not write it. */
static void test_discard_after_failed_save(void)
{
    remove_files(DOMAIN);
    EXPECT(write_text(FILE_PATH, "[x]\nkept = 1\n", 13), 0);
    struct settings *s = settings_open(DOMAIN);
    EXPECT(settings_set_int(s, "x", "kept", 7), 0);
    EXPECT(settings_set_int(s, "x", "lost", 9), 0);
    EXPECT(settings_get_int(s, "x", "kept", 0), 7);
    EXPECT(settings_discard(s), 0);
    EXPECT(settings_dirty(s), 0);
    EXPECT(settings_get_int(s, "x", "kept", 0), 1);    /* the file's again  */
    EXPECT(settings_get_int(s, "x", "lost", -1), -1);
    /* another change later saves only itself */
    EXPECT(settings_set_int(s, "x", "other", 3), 0);
    EXPECT(settings_save(s), 0);
    settings_close(s);
    s = settings_open(DOMAIN);
    EXPECT(settings_get_int(s, "x", "kept", 0), 1);
    EXPECT(settings_get_int(s, "x", "lost", -1), -1);
    EXPECT(settings_get_int(s, "x", "other", 0), 3);
    /* with no file: the defaults again */
    settings_close(s);
    remove_files(DOMAIN);
    s = settings_open(DOMAIN);
    EXPECT(settings_set_int(s, "x", "lost", 9), 0);
    EXPECT(settings_discard(s), 0);
    EXPECT(settings_get_int(s, "x", "lost", -1), -1);
    EXPECT(settings_refresh(s), 0);
    settings_close(s);
    EXPECT(settings_discard(NULL), -EINVAL);
    remove_files(DOMAIN);
    /* Audit 17 review L-6 (K1698): a reload that fails (-EAGAIN: another
     * program's save holds the lock, a crash left .old) shows the values
     * last read, not the defaults. */
    EXPECT(write_text(FILE_PATH, "[x]\nkept = 1\n", 13), 0);
    s = settings_open(DOMAIN);
    settings_set_lock_wait(s, 20);
    EXPECT(settings_set_int(s, "x", "kept", 7), 0);
    EXPECT(write_text(FILE_PATH ".old", "[x]\nkept = 1\n", 13), 0);
    EXPECT(file_delete(FILE_PATH), 0);
    int held = file_open(FILE_PATH ".lock", FILE_WRITE | FILE_CREATE | FILE_EXCLUSIVE);
    EXPECT(held >= 0, 1);
    EXPECT(settings_discard(s), -EAGAIN);
    EXPECT(settings_dirty(s), 0);
    EXPECT(settings_get_int(s, "x", "kept", 0), 1);    /* the last read, not 0 */
    if (held >= 0)
        handle_close(held);
    (void)file_delete(FILE_PATH ".lock");
    settings_refresh(s);                                /* .old comes back */
    EXPECT(settings_get_int(s, "x", "kept", 0), 1);
    EXPECT(file_there(FILE_PATH), 1);
    settings_close(s);
    remove_files(DOMAIN);
}

/* Files that aren't settings files are used as "no settings", never
 * changed - except by "back to the defaults". */
static void test_damaged_files(void)
{
    remove_files(DOMAIN);
    static const char binary[] = "[a]\nb = 1\n\0\x01\x02";
    EXPECT(write_text(FILE_PATH, binary, sizeof binary), 0);
    struct settings *s = settings_open(DOMAIN);
    EXPECT(s != NULL, 1);
    EXPECT(settings_get_int(s, "a", "b", 7), 7);
    EXPECT(settings_problem_count(s), 1);
    EXPECT(settings_set_int(s, "a", "b", 2), 0);
    EXPECT(settings_save(s), -EFBIG);
    EXPECT(file_there(FILE_PATH), 1);
    EXPECT(settings_remove_all(s), 0);
    EXPECT(settings_save(s), 0);
    EXPECT(file_there(FILE_PATH), 0);
    settings_close(s);

    /* Too big. */
    size_t size = SETTINGS_FILE_MAX + 100;
    char *big = malloc(size);
    EXPECT(big != NULL, 1);
    if (big != NULL) {
        memset(big, '#', size);
        EXPECT(write_text(FILE_PATH, big, size), 0);
        free(big);
        s = settings_open(DOMAIN);
        EXPECT(settings_problem_count(s), 1);
        EXPECT(settings_problem(s, 0) != NULL && contains(settings_problem(s, 0), "64 KiB"), 1);
        settings_close(s);
    }
    remove_files(DOMAIN);
}

/* The defaults layer, with the real defaults of the desktop. */
static void test_defaults(void)
{
    struct settings *s = settings_open("desktop");
    EXPECT(s != NULL, 1);
    enum settings_source source = SETTINGS_FROM_USER;
    /* (The user may have their own wallpaper: only the type is certain.) */
    EXPECT(settings_type_of(s, "wallpaper", "file", &source), SETTINGS_STRING);
    EXPECT(settings_get_string(s, "wallpaper", "file", NULL) != NULL, 1);
    struct settings *fresh = settings_open("settingstest-b");
    remove_files("settingstest-b");
    EXPECT(settings_get_int(fresh, "any", "thing", 3), 3);
    settings_close(fresh);
    settings_close(s);

    /* persistent() says where /config is. */
    struct fs_info info;
    EXPECT(fs_info(SETTINGS_FOLDER, &info), 0);
    EXPECT(settings_persistent(), strcmp(info.type, "ramfs") != 0);
}

/* settings_each sees every setting once. */
static void count_entry(void *context, const char *section, const char *key, const char *text,
                        enum settings_type type, enum settings_source source)
{
    (void)section;
    (void)source;
    (void)type;
    int *count = context;
    if (strcmp(key, "k") == 0 && strcmp(text, "\"v\"") == 0)
        count[1]++;
    count[0]++;
}

static void test_each(void)
{
    remove_files(DOMAIN);
    struct settings *s = settings_open(DOMAIN);
    EXPECT(settings_set_string(s, "a", "k", "v"), 0);
    EXPECT(settings_set_int(s, "a", "n", 1), 0);
    EXPECT(settings_set_int(s, "a", "n", 2), 0);
    int count[2] = { 0, 0 };
    settings_each(s, count_entry, count);
    EXPECT(count[0], 2);
    EXPECT(count[1], 1);
    settings_close(s);
}

/* Several programs saving one domain at once: no change is lost. */
static int hammer(int number)
{
    char key[16];
    snprintf(key, sizeof key, "w%d", number);
    for (int i = 1; i <= HAMMER_ROUNDS; i++) {
        struct settings *s = settings_open(DOMAIN);
        if (s == NULL || settings_set_int(s, "hammer", key, i) < 0)
            return 1;
        int err = settings_save(s);
        settings_close(s);
        if (err < 0) {
            printf("settingstest: hammer %d: save %d failed: %s\n", number, i,
                   error_name(err));
            return 1;
        }
    }
    return 0;
}

static void test_many_programs(void)
{
    remove_files(DOMAIN);
    int64_t pids[HAMMERS];
    for (int i = 0; i < HAMMERS; i++) {
        char number[8];
        snprintf(number, sizeof number, "%d", i);
        const char *argv[] = { "settingstest", "hammer", number };
        pids[i] = spawn("settingstest", argv, 3);
        EXPECT(pids[i] > 0, 1);
    }
    for (int i = 0; i < HAMMERS; i++) {
        int code = -1;
        if (pids[i] > 0)
            wait_child(pids[i], &code);
        EXPECT(code, 0);
    }
    struct settings *s = settings_open(DOMAIN);
    for (int i = 0; i < HAMMERS; i++) {
        char key[16];
        snprintf(key, sizeof key, "w%d", i);
        EXPECT(settings_get_int(s, "hammer", key, 0), HAMMER_ROUNDS);
    }
    settings_close(s);
    EXPECT(file_there(FILE_PATH ".lock"), 0);
    EXPECT(file_there(FILE_PATH ".new"), 0);
    EXPECT(file_there(FILE_PATH ".old"), 0);
}

/* `settingstest save FOLDER N`: the domain "safe" in FOLDER, its keys set
 * to values made from N (the same N, the same file: every save sets the
 * same keys) and saved with settings_save - the real save, merging with
 * the file as it is, under the lock. src/proc/safe_save_test.c runs it
 * with the disk's writes cut at many places. */
static int save_only(const char *folder, const char *number)
{
    uint32_t n = 0;
    for (const char *c = number; *c >= '0' && *c <= '9'; c++)
        n = n * 10 + (uint32_t)(*c - '0');
    struct settings *s = settings_open_in(folder, "safe");
    int err = s == NULL ? -ENOMEM : 0;
    for (uint32_t i = 0; i < 120 && err == 0; i++) {
        char key[32], value[96];
        snprintf(key, sizeof key, "key%u", i);
        snprintf(value, sizeof value, "the value of key %u in save %u, and some more text",
                 i, n);
        err = settings_set_string(s, "safe", key, value);
    }
    if (err == 0)
        err = settings_save(s);
    if (err < 0)
        printf("settingstest: saving in %s: %s\n", folder, error_name(err));
    settings_close(s);
    return err < 0 ? 1 : 0;
}

int main(int argc, char **argv)
{
    if (argc == 3 && strcmp(argv[1], "hammer") == 0)
        return hammer((int)(argv[2][0] - '0'));
    if (argc == 4 && strcmp(argv[1], "save") == 0)
        return save_only(argv[2], argv[3]);

    struct malloc_stats before, after;
    test_names_and_null();
    malloc_get_stats(&before);
    test_values();
    test_preserving();
    test_merging_and_refresh();
    test_recovery();
    test_damaged_files();
    test_defaults();
    test_each();
    test_links_and_owners();
    test_full_file_keeps_changes();
    test_discard_after_failed_save();
    malloc_get_stats(&after);
    /* Every object was closed: nothing may be left allocated. */
    EXPECT(after.blocks_in_use, before.blocks_in_use);
    EXPECT(after.bytes_in_use, before.bytes_in_use);
    malloc_check();
    test_many_programs();
    remove_files(DOMAIN);
    remove_files("settingstest-b");
    printf("settingstest: %s, %d failure(s); /config is %s\n",
           failures ? "FAILED" : "passed", failures,
           settings_persistent() ? "on a disk" : "in memory");
    return failures;
}

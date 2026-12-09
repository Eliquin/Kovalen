/*
 * settings.c - settings files: the two layers, changes, saving, reloading.
 * The public interface and the file format are described in settings.h;
 * the text format itself is in settings_format.c.
 *
 * THE OBJECT
 * A struct settings holds, for one domain:
 *   defaults   /res/defaults/<domain>.conf, parsed (read-only, read once)
 *   user       /config/<domain>.conf, parsed, with this program's changes
 *              already applied (so getters see them at once)
 *   ops        this program's changes since the last save, in order
 *   seen       the user file's text as last read or written - to tell
 *              whether someone else changed it (settings_refresh)
 *
 * SAVING (settings_save)
 * Saving merges instead of overwriting: under the domain's lock the file is
 * read again, the ops are applied to THAT, and the result is written. So a
 * change another program saved meanwhile survives. The steps:
 *
 *   1. lock      create <domain>.conf.lock exclusively and keep it open
 *   2. recover   finish or undo a save that a crash interrupted (below)
 *   3. read      the file as it is now (missing = empty)
 *   4. apply     the ops
 *   5. write     <domain>.conf.new, completely, then flush the disk
 *   6. swap      <domain>.conf -> <domain>.conf.old,
 *                <domain>.conf.new -> <domain>.conf
 *   7. clean     delete <domain>.conf.old, flush, unlock
 *
 * The Kovalen filesystems don't rename over an existing file, so step 6
 * is two renames - with a moment between them when <domain>.conf doesn't
 * exist. That is safe because of the order: .new is complete and on the
 * disk before the first rename, so after a crash at any moment one of these
 * holds, and step 2 (of the next save, or of a reader that finds the file
 * missing) knows what to do:
 *
 *   .conf present                  it's good; any .new/.old is leftover junk
 *   .conf missing, .old and .new   crash inside step 6: .new is the finished
 *                                  new file - it takes its place
 *   .conf missing, .old only       (can't happen; to be safe .old goes back)
 *   .conf missing, .new only       a first save crashed before step 6; it may
 *                                  be incomplete, and there were no settings
 *                                  before: it goes ("the old ones")
 *
 * THE LOCK
 * A file that is open can't be deleted (vfs.h), and when a program ends -
 * however it ends - the kernel closes its files. So a lock file that CAN be
 * deleted belongs to a program that is gone: the next one deletes it and
 * takes the lock. No process ids, no timeouts that could guess wrong. A
 * waiting program gives up after LOCK_WAIT_MS with -EBUSY (the changes
 * stay in memory; it can save later).
 *
 * MEMORY
 * Every allocation is checked. A failure leaves the object as it was
 * (a setter returns -ENOMEM and changes nothing; a reload keeps the old
 * values). Getters never allocate except for the text of list items, and
 * then return "nothing" rather than fail loudly.
 */
#include "settings_internal.h"

#define LOCK_WAIT_MS     3000       /* give up on a held lock after this     */
#define LOCK_STEP_MS     5          /* look again this often                 */
#define RENAME_TRIES     40         /* a reader may have the file open       */
#define PROBLEMS_MAX     16         /* kept; more are only counted           */
#define PROBLEM_TEXT_MAX 256

enum op_kind {
    OP_SET,
    OP_REMOVE,
    OP_REMOVE_ALL,
};

struct op {
    enum op_kind kind;
    char        *section;           /* OP_SET, OP_REMOVE                     */
    char        *key;
    struct value value;             /* OP_SET                                */
};

struct settings {
    char         domain[SETTINGS_DOMAIN_MAX + 1];
    char         path[SETTINGS_PATH_MAX]; /* /config/<domain>.conf           */
    struct doc   defaults;
    struct doc   user;
    bool         user_broken;       /* the file is too big or not text       */
    int          user_error;        /* why (-EFBIG, -EINVAL)                 */
    char        *seen;              /* its text as last read/written (NULL:
                                       there was no file)                    */
    size_t       seen_size;
    struct op   *ops;
    size_t       op_count;
    size_t       op_capacity;
    char        *problems[PROBLEMS_MAX];
    size_t       problem_count;     /* kept (<= PROBLEMS_MAX)                */
    size_t       problems_more;     /* not kept                              */
    size_t       default_problems;  /* the first ones are the defaults'      */
    uint32_t     lock_wait_ms;      /* 0: LOCK_WAIT_MS                       */
};

/* ------------------------------------------------------------- names -- */

bool settings_domain_valid(const char *domain)
{
    if (domain == NULL || domain[0] == '\0' || domain[0] == '-' || domain[0] == '_')
        return false;
    size_t n = 0;
    for (; domain[n] != '\0'; n++) {
        char c = domain[n];
        bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_';
        if (!ok || n >= SETTINGS_DOMAIN_MAX)
            return false;
    }
    return true;
}

/* A section argument: NULL means "" (the keys before the first section). */
static const char *section_or_empty(const char *section)
{
    return section != NULL ? section : "";
}

static bool names_ok(const char *section, const char *key)
{
    return settings_name_valid(section, true) && settings_name_valid(key, false);
}

static char *dup_text(const char *text)
{
    size_t n = strlen(text);
    char *copy = malloc(n + 1);
    if (copy != NULL)
        memcpy(copy, text, n + 1);
    return copy;
}

/* "<path><suffix>" into out (paths here are short: domain <= 32). */
static void path_with(const struct settings *s, const char *suffix, char *out, size_t size)
{
    snprintf(out, size, "%s%s", s->path, suffix);
}

/* ---------------------------------------------------------- problems -- */

struct problem_context {
    struct settings *s;
    const char      *path;
};

static void add_problem(void *context, unsigned line, const char *message)
{
    struct problem_context *pc = context;
    struct settings *s = pc->s;
    if (s->problem_count >= PROBLEMS_MAX) {
        s->problems_more++;
        return;
    }
    char text[PROBLEM_TEXT_MAX];
    if (line > 0)
        snprintf(text, sizeof text, "%s, line %u: %s", pc->path, line, message);
    else
        snprintf(text, sizeof text, "%s: %s", pc->path, message);
    char *copy = dup_text(text);
    if (copy == NULL) {
        s->problems_more++;             /* counted at least                  */
        return;
    }
    s->problems[s->problem_count++] = copy;
}

/* Forget the user file's problems (they are found again on reload). */
static void drop_user_problems(struct settings *s)
{
    while (s->problem_count > s->default_problems)
        free(s->problems[--s->problem_count]);
    /* Overflow counts can't be split between the two files: if the
     * defaults alone overflowed, the count stays; otherwise it restarts. */
    if (s->default_problems < PROBLEMS_MAX)
        s->problems_more = 0;
}

/* --------------------------------------------------------------- files -- */

/*
 * Read a whole settings file. 0 with *text (malloc'd, '\0'-terminated, may
 * contain no '\0' before the end) and *size; or -ENOENT, -EFBIG (over
 * SETTINGS_FILE_MAX), -EINVAL (a '\0' byte: not a text file), -ENOMEM, or
 * another error from the filesystem.
 */
static int read_file(const char *path, char **text_out, size_t *size_out)
{
    *text_out = NULL;
    *size_out = 0;
    int handle = file_open(path, FILE_READ);
    if (handle < 0)
        return handle;
    struct file_info info;
    int err = file_fstat(handle, &info);
    if (err == 0 && info.type != FILE_TYPE_FILE)
        err = -EISDIR;
    if (err == 0 && info.size > SETTINGS_FILE_MAX)
        err = -EFBIG;
    char *text = NULL;
    size_t size = 0;
    if (err == 0) {
        /* One byte more than the limit: a file that grew since fstat is
         * still noticed. */
        text = malloc(SETTINGS_FILE_MAX + 2);
        if (text == NULL)
            err = -ENOMEM;
    }
    while (err == 0 && size <= SETTINGS_FILE_MAX) {
        long n = file_read(handle, text + size, SETTINGS_FILE_MAX + 1 - size);
        if (n < 0)
            err = (int)n;
        else if (n == 0)
            break;
        else
            size += (size_t)n;
    }
    handle_close(handle);
    if (err == 0 && size > SETTINGS_FILE_MAX)
        err = -EFBIG;
    if (err == 0 && memchr(text, '\0', size) != NULL)
        err = -EINVAL;
    if (err < 0) {
        free(text);
        return err;
    }
    text[size] = '\0';
    /* Give back the unused part of the 64 KiB (a file is usually tiny). */
    char *fitted = realloc(text, size + 1);
    *text_out = fitted != NULL ? fitted : text;
    *size_out = size;
    return 0;
}

static bool exists(const char *path)
{
    struct file_info info;
    return file_stat(path, &info) == 0;
}

/* Write data to path completely (created or emptied first). */
static int write_file(const char *path, const char *data, size_t size)
{
    int handle = file_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
    if (handle < 0)
        return handle;
    int err = 0;
    size_t done = 0;
    while (done < size) {
        long n = file_write(handle, data + done, size - done);
        if (n < 0) {
            err = (int)n;
            break;
        }
        if (n == 0) {
            err = -ENOSPC;
            break;
        }
        done += (size_t)n;
    }
    int close_err = handle_close(handle);
    if (err == 0 && close_err < 0)
        err = close_err;
    return err;
}

/* Rename, waiting a little while someone has the file open (a program
 * reading its settings at that very moment: -EBUSY). */
static int rename_patiently(const char *from, const char *to)
{
    int err = -EBUSY;
    for (int i = 0; i < RENAME_TRIES && err == -EBUSY; i++) {
        err = file_rename(from, to);
        if (err == -EBUSY)
            sleep_ms(LOCK_STEP_MS);
    }
    return err;
}

static int delete_patiently(const char *path)
{
    int err = -EBUSY;
    for (int i = 0; i < RENAME_TRIES && err == -EBUSY; i++) {
        err = file_delete(path);
        if (err == -EBUSY)
            sleep_ms(LOCK_STEP_MS);
    }
    return err == -ENOENT ? 0 : err;
}

/* ---------------------------------------------------------------- lock -- */

/* Take the domain's lock: returns the open lock file's handle, or -EBUSY
 * (someone holds it for too long), -EROFS, -ENOENT (no /config), ... */
static int lock_domain(const struct settings *s)
{
    char path[SETTINGS_PATH_MAX + 8];
    path_with(s, ".lock", path, sizeof path);
    uint64_t start = uptime_ms();
    for (;;) {
        int handle = file_open(path, FILE_WRITE | FILE_CREATE | FILE_EXCLUSIVE);
        if (handle >= 0)
            return handle;
        if (handle != -EEXIST)
            return handle;
        /* Deletable means nobody has it open: its owner is gone. */
        int err = file_delete(path);
        if (err == 0 || err == -ENOENT)
            continue;
        if (err != -EBUSY)
            return err;
        if (uptime_ms() - start >= (s->lock_wait_ms != 0 ? s->lock_wait_ms : LOCK_WAIT_MS))
            return -EBUSY;
        sleep_ms(LOCK_STEP_MS);
    }
}

void settings_set_lock_wait(struct settings *s, uint32_t ms)
{
    if (s != NULL)
        s->lock_wait_ms = ms;
}

static void unlock_domain(const struct settings *s, int handle)
{
    char path[SETTINGS_PATH_MAX + 8];
    path_with(s, ".lock", path, sizeof path);
    handle_close(handle);
    file_delete(path);              /* if this fails the next one cleans up */
}

/* Lock held: put the files right after an interrupted save (see the top
 * of this file). */
static void recover_locked(const struct settings *s)
{
    char new_path[SETTINGS_PATH_MAX + 8], old_path[SETTINGS_PATH_MAX + 8];
    path_with(s, ".new", new_path, sizeof new_path);
    path_with(s, ".old", old_path, sizeof old_path);
    if (!exists(s->path) && exists(old_path)) {
        if (exists(new_path))
            rename_patiently(new_path, s->path);
        else
            rename_patiently(old_path, s->path);
    }
    delete_patiently(new_path);
    delete_patiently(old_path);
}

/* ------------------------------------------------------------- loading -- */

/* Parse text into a fresh doc, reporting problems as from `path`. */
static int parse_into(struct settings *s, struct doc *out, const char *path, const char *text,
                      size_t size)
{
    struct problem_context pc = { s, path };
    return settings_doc_parse(out, text, size, add_problem, &pc);
}

static void apply_op(struct doc *d, const struct op *o)
{
    /* Applying to the doc the ops were checked against can't fail except
     * for memory; a failure here means the doc keeps the older value - the
     * op itself stays in the log, so the next save tries again. */
    switch (o->kind) {
    case OP_SET:
        settings_doc_set(d, o->section, o->key, &o->value);
        break;
    case OP_REMOVE:
        settings_doc_remove(d, o->section, o->key);
        break;
    case OP_REMOVE_ALL:
        settings_doc_free(d);
        break;
    }
}

/*
 * Read the user's file into s->user (with the pending ops applied on top),
 * replacing what was there. Returns 0, or an error with s unchanged:
 * -ENOMEM, or -EAGAIN when a save is in progress (try later).
 */
static int load_user(struct settings *s, bool *changed)
{
    *changed = false;
    char *text;
    size_t size;
    int err = read_file(s->path, &text, &size);
    if (err == -ENOENT) {
        /* Missing in the middle of someone's save? Then look later. */
        char old_path[SETTINGS_PATH_MAX + 8];
        path_with(s, ".old", old_path, sizeof old_path);
        if (exists(old_path)) {
            /* A save is in progress - or crashed. If nobody holds the
             * lock, put things right now. */
            int lock = lock_domain(s);
            if (lock < 0)
                return -EAGAIN;
            recover_locked(s);
            unlock_domain(s, lock);
            err = read_file(s->path, &text, &size);
        }
    }
    if (err == -ENOMEM)
        return -ENOMEM;

    bool missing = err < 0 && err != -EFBIG && err != -EINVAL;
    bool broken = err == -EFBIG || err == -EINVAL;
    /* Unchanged since we last looked? */
    if (!broken && s->user_broken == false) {
        if (missing && s->seen == NULL)
            return 0;
        if (!missing && s->seen != NULL && s->seen_size == size &&
            memcmp(s->seen, text, size) == 0) {
            free(text);
            return 0;
        }
    }
    if (broken && s->user_broken && s->user_error == err)
        return 0;                       /* still broken; nothing new        */

    struct doc fresh = { 0 };
    drop_user_problems(s);
    if (!missing && !broken && parse_into(s, &fresh, s->path, text, size) < 0) {
        free(text);
        return -ENOMEM;
    }
    if (missing && err != -ENOENT) {
        struct problem_context pc = { s, s->path };
        char message[96];
        snprintf(message, sizeof message, "can't be read (%s); using the defaults",
                 error_name(err));
        add_problem(&pc, 0, message);
    }
    if (broken) {
        struct problem_context pc = { s, s->path };
        add_problem(&pc, 0, err == -EFBIG
                                ? "is bigger than 64 KiB: ignored (and not changed by saving)"
                                : "is not a text file: ignored (and not changed by saving)");
    }
    for (size_t i = 0; i < s->op_count; i++)
        apply_op(&fresh, &s->ops[i]);

    settings_doc_free(&s->user);
    s->user = fresh;
    free(s->seen);
    s->seen = missing || broken ? NULL : text;
    s->seen_size = missing || broken ? 0 : size;
    if (missing || broken)
        free(text);
    s->user_broken = broken;
    s->user_error = broken ? err : 0;
    *changed = true;
    return 0;
}

struct settings *settings_open(const char *domain)
{
    return settings_open_in(SETTINGS_FOLDER, domain);
}

struct settings *settings_open_in(const char *folder, const char *domain)
{
    if (!settings_domain_valid(domain) || folder == NULL || folder[0] != '/' ||
        strlen(folder) + strlen(domain) + sizeof "/.conf" > SETTINGS_PATH_MAX)
        return NULL;
    struct settings *s = calloc(1, sizeof *s);
    if (s == NULL)
        return NULL;
    memcpy(s->domain, domain, strlen(domain) + 1);
    snprintf(s->path, sizeof s->path, "%s/%s.conf", folder, domain);

    char defaults_path[80];
    snprintf(defaults_path, sizeof defaults_path, SETTINGS_DEFAULTS "/%s.conf", domain);
    char *text;
    size_t size;
    int err = read_file(defaults_path, &text, &size);
    if (err == 0) {
        err = parse_into(s, &s->defaults, defaults_path, text, size);
        free(text);
    } else if (err != -ENOENT && err != -ENOMEM) {
        struct problem_context pc = { s, defaults_path };
        char message[96];
        snprintf(message, sizeof message, "can't be read (%s)", error_name(err));
        add_problem(&pc, 0, message);
        err = 0;
    }
    if (err == -ENOMEM) {
        settings_close(s);
        return NULL;
    }
    s->default_problems = s->problem_count;

    bool changed;
    if (load_user(s, &changed) == -ENOMEM) {
        settings_close(s);
        return NULL;
    }
    /* -EAGAIN (someone is saving right now): start with no user values;
     * settings_refresh() picks them up. */
    return s;
}

static void op_free(struct op *o)
{
    free(o->section);
    free(o->key);
    settings_value_free(&o->value);
}

void settings_close(struct settings *s)
{
    if (s == NULL)
        return;
    settings_doc_free(&s->defaults);
    settings_doc_free(&s->user);
    free(s->seen);
    for (size_t i = 0; i < s->op_count; i++)
        op_free(&s->ops[i]);
    free(s->ops);
    for (size_t i = 0; i < s->problem_count; i++)
        free(s->problems[i]);
    free(s);
}

/* ------------------------------------------------------------- reading -- */

/* The value of section.key: the user's if it has the wanted type (or any,
 * for SETTINGS_NONE), else the default's if that does. */
static struct value *lookup(struct settings *s, const char *section, const char *key,
                            enum settings_type want, enum settings_source *source)
{
    if (s == NULL || !names_ok(section, key))
        return NULL;
    section = section_or_empty(section);
    struct value *v = settings_doc_find(&s->user, section, key);
    if (v != NULL && (want == SETTINGS_NONE || v->type == want)) {
        if (source)
            *source = SETTINGS_FROM_USER;
        return v;
    }
    v = settings_doc_find(&s->defaults, section, key);
    if (v != NULL && (want == SETTINGS_NONE || v->type == want)) {
        if (source)
            *source = SETTINGS_FROM_DEFAULTS;
        return v;
    }
    return NULL;
}

const char *settings_get_string(struct settings *s, const char *section, const char *key,
                                const char *fallback)
{
    struct value *v = lookup(s, section, key, SETTINGS_STRING, NULL);
    return v != NULL && v->text != NULL ? v->text : fallback;
}

int64_t settings_get_int(struct settings *s, const char *section, const char *key,
                         int64_t fallback)
{
    struct value *v = lookup(s, section, key, SETTINGS_INT, NULL);
    return v != NULL ? v->number : fallback;
}

int64_t settings_get_int_in(struct settings *s, const char *section, const char *key,
                            int64_t fallback, int64_t min, int64_t max)
{
    /* The user's value out of range: the default's, if that one fits. */
    if (s == NULL || !names_ok(section, key))
        return fallback;
    const char *sec = section_or_empty(section);
    const struct doc *layers[2] = { &s->user, &s->defaults };
    for (int i = 0; i < 2; i++) {
        struct value *v = settings_doc_find(layers[i], sec, key);
        if (v != NULL && v->type == SETTINGS_INT && v->number >= min && v->number <= max)
            return v->number;
    }
    return fallback;
}

bool settings_get_bool(struct settings *s, const char *section, const char *key, bool fallback)
{
    struct value *v = lookup(s, section, key, SETTINGS_BOOL, NULL);
    return v != NULL ? v->number != 0 : fallback;
}

/* The text of a list item: its string, or (made once) its number. */
static const char *item_text(struct value *item)
{
    if (item->type == SETTINGS_STRING)
        return item->text;
    if (item->display == NULL)
        item->display = settings_value_format(item);
    return item->display;
}

size_t settings_get_list(struct settings *s, const char *section, const char *key,
                         const char **out, size_t max)
{
    struct value *v = lookup(s, section, key, SETTINGS_LIST, NULL);
    if (v == NULL || out == NULL)
        return 0;
    size_t n = 0;
    for (size_t i = 0; i < v->count && n < max; i++) {
        const char *text = item_text(&v->items[i]);
        if (text == NULL)
            break;                      /* out of memory: the items so far */
        out[n++] = text;
    }
    return n;
}

enum settings_type settings_type_of(struct settings *s, const char *section, const char *key,
                                    enum settings_source *source)
{
    struct value *v = lookup(s, section, key, SETTINGS_NONE, source);
    return v != NULL ? v->type : SETTINGS_NONE;
}

/* ------------------------------------------------------------ changing -- */

/* Would "key = value" fit on one line of the file? (A longer line would
 * be refused the next time the file is read.) */
static int check_fits(const char *key, const struct value *v)
{
    char *text = settings_value_format(v);
    if (text == NULL)
        return -ENOMEM;
    size_t length = strlen(key) + 3 + strlen(text);
    free(text);
    return length <= SETTINGS_LINE_MAX ? 0 : -E2BIG;
}

/* Remember an op (the log is kept short: a later op on the same key
 * replaces an earlier one; OP_REMOVE_ALL replaces everything). Takes
 * ownership of o's parts on success. */
static int log_op(struct settings *s, struct op *o)
{
    if (o->kind == OP_REMOVE_ALL) {
        for (size_t i = 0; i < s->op_count; i++)
            op_free(&s->ops[i]);
        s->op_count = 0;
    } else {
        for (size_t i = 0; i < s->op_count; i++) {
            struct op *old = &s->ops[i];
            if (old->kind != OP_REMOVE_ALL && strcmp(old->section, o->section) == 0 &&
                strcmp(old->key, o->key) == 0) {
                op_free(old);
                memmove(old, old + 1, (s->op_count - i - 1) * sizeof *old);
                s->op_count--;
                break;                  /* there is at most one            */
            }
        }
    }
    if (s->op_count == s->op_capacity) {
        size_t capacity = s->op_capacity ? s->op_capacity * 2 : 8;
        struct op *ops = realloc(s->ops, capacity * sizeof *ops);
        if (ops == NULL)
            return -ENOMEM;
        s->ops = ops;
        s->op_capacity = capacity;
    }
    s->ops[s->op_count++] = *o;
    return 0;
}

/* Make an op for section.key (copies of the names, and of v if given). */
static int make_op(struct op *o, enum op_kind kind, const char *section, const char *key,
                   const struct value *v)
{
    memset(o, 0, sizeof *o);
    o->kind = kind;
    if (kind == OP_REMOVE_ALL)
        return 0;
    o->section = dup_text(section);
    o->key = dup_text(key);
    int err = o->section == NULL || o->key == NULL ? -ENOMEM : 0;
    if (err == 0 && v != NULL)
        err = settings_value_copy(&o->value, v);
    if (err < 0)
        op_free(o);
    return err;
}

/* Set section.key to v: in s->user (seen at once) and in the op log (for
 * the save). All or nothing. */
static int set_value(struct settings *s, const char *section, const char *key,
                     const struct value *v)
{
    if (s == NULL || !names_ok(section, key))
        return -EINVAL;
    section = section_or_empty(section);
    if (v->type == SETTINGS_LIST && v->count > SETTINGS_LIST_MAX)
        return -E2BIG;
    int err = check_fits(key, v);
    if (err < 0)
        return err;
    struct op o;
    if ((err = make_op(&o, OP_SET, section, key, v)) < 0)
        return err;
    /* Into the doc first: it is the step that can refuse (-ENOSPC, the
     * 1000 settings limit). Then the log; if THAT fails the doc has the
     * value but no op would save it - so take the doc's value back. */
    struct value *before = settings_doc_find(&s->user, section, key);
    struct value saved = { 0 };
    bool had = before != NULL;
    if (had && settings_value_copy(&saved, before) < 0) {
        op_free(&o);
        return -ENOMEM;
    }
    if ((err = settings_doc_set(&s->user, section, key, v)) < 0) {
        settings_value_free(&saved);
        op_free(&o);
        return err;
    }
    if ((err = log_op(s, &o)) < 0) {
        if (!had || settings_doc_set(&s->user, section, key, &saved) < 0)
            settings_doc_remove(&s->user, section, key);
        settings_value_free(&saved);
        op_free(&o);
        return err;
    }
    settings_value_free(&saved);
    return 0;
}

int settings_set_string(struct settings *s, const char *section, const char *key,
                        const char *value)
{
    if (value == NULL)
        return -EINVAL;
    /* The value is only read: no copy is made here (settings_doc_set copies). */
    struct value v = { .type = SETTINGS_STRING, .text = (char *)value };
    return set_value(s, section, key, &v);
}

int settings_set_int(struct settings *s, const char *section, const char *key, int64_t value)
{
    struct value v = { .type = SETTINGS_INT, .number = value };
    return set_value(s, section, key, &v);
}

int settings_set_bool(struct settings *s, const char *section, const char *key, bool value)
{
    struct value v = { .type = SETTINGS_BOOL, .number = value ? 1 : 0 };
    return set_value(s, section, key, &v);
}

int settings_set_list(struct settings *s, const char *section, const char *key,
                      const char *const *items, size_t count)
{
    if (count > SETTINGS_LIST_MAX)
        return -E2BIG;
    if (count > 0 && items == NULL)
        return -EINVAL;
    struct value item_values[SETTINGS_LIST_MAX];
    for (size_t i = 0; i < count; i++) {
        if (items[i] == NULL)
            return -EINVAL;
        item_values[i] = (struct value){ .type = SETTINGS_STRING, .text = (char *)items[i] };
    }
    struct value v = { .type = SETTINGS_LIST, .items = count ? item_values : NULL,
                       .count = count };
    return set_value(s, section, key, &v);
}

int settings_set_text(struct settings *s, const char *section, const char *key,
                      const char *text, char *error, size_t error_size)
{
    const char *why = NULL;
    int err = 0;
    struct value v;
    if (s == NULL || text == NULL) {
        why = "no settings, or no text";
        err = -EINVAL;
    } else if (!names_ok(section, key)) {
        why = "not a valid section or key name (letters, digits, '_', '-', '.')";
        err = -EINVAL;
    } else if ((err = settings_value_parse(text, strlen(text), &v, &why)) == 0) {
        err = set_value(s, section, key, &v);
        settings_value_free(&v);
        if (err == -E2BIG)
            why = "the value is too long for one line (1024 characters)";
        else if (err == -ENOSPC)
            why = "there are already 1000 settings";
        else if (err == -ENOMEM)
            why = "out of memory";
        else if (err < 0)
            why = "the value can't be set";
    } else if (err == -ENOMEM) {
        why = "out of memory";
    }
    if (error != NULL && error_size > 0)
        snprintf(error, error_size, "%s", err < 0 && why ? why : "");
    return err;
}

int settings_remove(struct settings *s, const char *section, const char *key)
{
    if (s == NULL || !names_ok(section, key))
        return -EINVAL;
    section = section_or_empty(section);
    struct op o;
    int err = make_op(&o, OP_REMOVE, section, key, NULL);
    if (err == 0 && (err = log_op(s, &o)) < 0)
        op_free(&o);
    if (err == 0)
        settings_doc_remove(&s->user, section, key);
    return err;
}

int settings_remove_all(struct settings *s)
{
    if (s == NULL)
        return -EINVAL;
    struct op o;
    make_op(&o, OP_REMOVE_ALL, NULL, NULL, NULL);
    int err = log_op(s, &o);            /* frees the old ops first: there is
                                           room for this one at least      */
    if (err == 0)
        settings_doc_free(&s->user);
    return err;
}

/* -------------------------------------------------------------- saving -- */

bool settings_dirty(const struct settings *s)
{
    return s != NULL && s->op_count > 0;
}

/* Lock held. Write `text` as the domain's file, atomically (see the top
 * of this file); text == NULL deletes the file instead. */
static int replace_locked(const struct settings *s, const char *text, size_t size)
{
    char new_path[SETTINGS_PATH_MAX + 8], old_path[SETTINGS_PATH_MAX + 8];
    path_with(s, ".new", new_path, sizeof new_path);
    path_with(s, ".old", old_path, sizeof old_path);
    if (text == NULL) {
        int err = delete_patiently(s->path);
        fs_sync();
        return err;
    }
    int err = write_file(new_path, text, size);
    if (err == 0)
        err = fs_sync_path(new_path);                /* .new is on the disk before ...  */
    if (err < 0) {
        file_delete(new_path);
        return err;
    }
    bool had_file = exists(s->path);
    if (had_file && (err = rename_patiently(s->path, old_path)) < 0) {
        file_delete(new_path);
        return err;
    }
    if ((err = rename_patiently(new_path, s->path)) < 0) {
        /* Put the old file back; .new goes (it was never in place). */
        if (had_file)
            rename_patiently(old_path, s->path);
        file_delete(new_path);
        return err;
    }
    /* The new name on the disk before the old file's space is given back
     * (FAT frees clusters in a sector written before the directory's). */
    fs_sync();
    if (had_file)
        delete_patiently(old_path);
    return 0;
}

int settings_save(struct settings *s)
{
    if (s == NULL)
        return -EINVAL;
    if (s->op_count == 0)
        return 0;
    int lock = lock_domain(s);
    if (lock < 0)
        return lock;
    recover_locked(s);

    /* The file as it is now (someone may have saved since we read it). */
    char *text = NULL;
    size_t size = 0;
    int err = read_file(s->path, &text, &size);
    bool starts_empty = s->ops[0].kind == OP_REMOVE_ALL;
    struct doc merged = { 0 };
    bool missing = err == -ENOENT;
    if (err == -EFBIG || err == -EINVAL) {
        /* Too big or not text: only "back to the defaults" may touch it. */
        if (!starts_empty) {
            err = -EFBIG;
            goto unlock;
        }
        err = 0;
    } else if (err == 0) {
        drop_user_problems(s);
        err = parse_into(s, &merged, s->path, text, size);
    } else if (missing) {
        err = 0;
    } else {
        goto unlock;
    }
    if (err < 0)
        goto unlock;
    for (size_t i = 0; i < s->op_count; i++)
        apply_op(&merged, &s->ops[i]);

    char *out = NULL;
    size_t out_size = 0;
    if (merged.entries == 0 && starts_empty) {
        /* Back to the defaults: no file at all. */
        err = missing ? 0 : replace_locked(s, NULL, 0);
    } else {
        out = settings_doc_write(&merged, &out_size);
        if (out == NULL)
            err = -ENOMEM;
        else if (out_size > SETTINGS_FILE_MAX)
            err = -EFBIG;               /* couldn't be read back           */
        else
            err = replace_locked(s, out, out_size);
    }
    if (err == 0) {
        /* Saved: what is in the file is what we have. */
        for (size_t i = 0; i < s->op_count; i++)
            op_free(&s->ops[i]);
        s->op_count = 0;
        settings_doc_free(&s->user);
        s->user = merged;
        merged = (struct doc){ 0 };
        free(s->seen);
        s->seen = out;                  /* NULL when the file was deleted  */
        s->seen_size = out ? out_size : 0;
        out = NULL;
        s->user_broken = false;
        s->user_error = 0;
    }
    free(out);

unlock:
    settings_doc_free(&merged);
    free(text);
    unlock_domain(s, lock);
    return err;
}

bool settings_refresh(struct settings *s)
{
    if (s == NULL)
        return false;
    bool changed = false;
    load_user(s, &changed);             /* an error keeps the old values   */
    return changed;
}

bool settings_persistent(void)
{
    struct fs_info info;
    if (fs_info(SETTINGS_FOLDER, &info) < 0)
        return false;
    return !info.read_only && strcmp(info.type, "ramfs") != 0;
}

const char *settings_path(const struct settings *s)
{
    return s != NULL ? s->path : "";
}

size_t settings_problem_count(const struct settings *s)
{
    if (s == NULL)
        return 0;
    return s->problem_count + (s->problems_more > 0 ? 1 : 0);
}

const char *settings_problem(const struct settings *s, size_t index)
{
    if (s == NULL)
        return NULL;
    if (index < s->problem_count)
        return s->problems[index];
    if (index == s->problem_count && s->problems_more > 0)
        return "(more lines that couldn't be understood)";
    return NULL;
}

/* -------------------------------------------------------------- listing -- */

static bool is_last(const struct doc *d, const struct line *l)
{
    return settings_doc_find(d, l->section, l->key) == &l->value;
}

static const char *display_text(struct value *v)
{
    if (v->display == NULL)
        v->display = settings_value_format(v);
    return v->display;
}

void settings_each(struct settings *s, settings_each_fn fn, void *context)
{
    if (s == NULL || fn == NULL)
        return;
    /* The defaults' order first, each with the user's value if it has one;
     * then the user's own additions, in its order. */
    for (size_t i = 0; i < s->defaults.count; i++) {
        struct line *l = &s->defaults.lines[i];
        if (l->kind != LINE_ENTRY || !is_last(&s->defaults, l))
            continue;
        struct value *mine = settings_doc_find(&s->user, l->section, l->key);
        struct value *v = mine != NULL ? mine : &l->value;
        const char *text = display_text(v);
        if (text != NULL)
            fn(context, l->section, l->key, text, v->type,
               mine != NULL ? SETTINGS_FROM_USER : SETTINGS_FROM_DEFAULTS);
    }
    for (size_t i = 0; i < s->user.count; i++) {
        struct line *l = &s->user.lines[i];
        if (l->kind != LINE_ENTRY || !is_last(&s->user, l) ||
            settings_doc_find(&s->defaults, l->section, l->key) != NULL)
            continue;
        const char *text = display_text(&l->value);
        if (text != NULL)
            fn(context, l->section, l->key, text, l->value.type, SETTINGS_FROM_USER);
    }
}

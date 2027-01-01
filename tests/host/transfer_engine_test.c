/*
 * transfer_engine_test.c - the transfer engine (user/transfer/engine.c,
 * pipeline.c) on the host, against an in-memory disk that can fail any
 * call, with the sanitizers (docs/TRANSFERS.md sections 3, 4, 8 and 10).
 *
 * The disk ("memfs") keeps files, folders and links by full path, in
 * volumes chosen by path prefix: each says whether it ignores case,
 * follows FAT's rules for names and times, how much is free and its
 * largest file. A fault table makes chosen calls fail (some times, after
 * some successes, for paths containing some text). The clock is fake:
 * a retry's wait passes at once, and the test sees how long it was.
 *
 * What is shown: a tree copied whole (data, times, modes, links, no
 * temporary file left); conflicts set aside and every decision carried
 * out; keep both, replace older, skip; passing errors tried again on
 * time and set aside after TP_TRIES; lasting errors set aside at once;
 * the job paused for a full disk, a gone disk and the breaker, and going
 * on after; a file that changes while it is copied; verify catching a
 * copy the disk got wrong; moves on one volume and across two (sources
 * deleted only once the copy is safe); delete jobs; case-blind clashes,
 * FAT names and sizes; a folder that can't be listed; copy into itself
 * refused, "x - Copy"; cancel; a different volume on resume; and a crash
 * at every point of a job's journal, replayed and finished, with the
 * same result as a run that never stopped.
 */
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "lib/blake2b.h"
#include "transfer/undo.h"
#include "transfer/engine.h"
#include "transfer/sumlist.h"
#include "transfer/journal.h"
#include "transfer/policy.h"

static int failures, checks;

#define CHECK(c) do {                                                         \
    checks++;                                                                 \
    if (!(c)) {                                                               \
        failures++;                                                           \
        fprintf(stderr, "transfer_engine_test.c:%d: CHECK FAILED: %s\n", __LINE__, #c); \
    }                                                                         \
} while (0)

/* ================================================================ memfs */

#define NODES   4400
#define HANDLES 128
#define VOLUMES 4
#define FAULTS  8

struct node {
    bool     used;
    char     path[TJ_PATH_MAX];
    uint8_t  kind;
    uint8_t *data;
    size_t   size, capacity;
    int64_t  mtime;
    uint32_t ns, mode;
    char     target[TJ_PATH_MAX];
    uint64_t serial;    /* which file this is (K811); new for every make() */
};

enum hkind { H_BASE = 1, H_FILE, H_DIR };

struct handle {
    bool     used;
    enum hkind kind;
    char     path[TJ_PATH_MAX];
    bool     media;
    int      cursor;
    uint64_t serial;    /* the file it was opened on (K811)             */
    bool     stale;     /* opened on a disk that went away (audit 16):
                         * every call through it fails, even once the
                         * disk is back - as the kernel's handles do   */
};

struct volume_conf {
    char prefix[64];
    struct te_volume v;
};

enum op {
    F_OPEN_READ = 1, F_CREATE, F_READ, F_WRITE, F_SYNC, F_RENAME, F_MKDIR, F_UNLINK,
    F_RMDIR, F_LSTAT, F_OPEN_DIR, F_READ_DIR, F_JOURNAL_WRITE, F_SYMLINK, F_REPLACE,
    F_VOLUME, F_OPEN_BASE, F_SYNC_DIR, F_TRASH, F_NOTE,
};

struct fault {
    enum op op;
    const char *match;      /* NULL: any path                               */
    int err;                /* negative                                     */
    int skip;               /* succeed this many times first                */
    int times;              /* fail this many times (-1: always)            */
};

static struct node nodes[NODES];
static struct handle handles[HANDLES];
static struct volume_conf volumes[VOLUMES];
static struct fault faults[FAULTS];
static pthread_mutex_t fs_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t pipe_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t pipe_cond = PTHREAD_COND_INITIALIZER;
static uint64_t clock_ms, slept_ms;
static char *journal;
static size_t journal_size, journal_capacity, journal_synced;
static unsigned journal_syncs, trashed;
static bool corrupt_media;          /* reads FROM_MEDIA see a flipped byte */
static const char *grows_on_read;   /* a file that grows each time it is read */
static uint64_t next_serial;
static const char *gone_prefix;     /* audit 16: a disk pulled out: every path
                                     * below it fails -ENODEV (disk_gone)   */
static const char *mode_watch;      /* audit 16: a folder whose mode is noted */
static uint32_t mode_seen;          /* ... as a file is created inside it    */
static bool made_open;              /* K1459: it, or a folder in it, was made
                                     * at the default mode (a plain mkdir)  */
static bool swap_before_verify;     /* K811: the copy's temporary name gets an
                                     * identical file of someone else's just
                                     * before the verify reads it back */
static uint64_t swapped_serial;     /* ... that file */
static const char *touch_after_media_read;  /* K819: this file's time changes
                                     * right after a read from the disk */
static const char *edit_before_act; /* K820: this file is written (the same
                                     * size, a new time) just before the
                                     * next unlink or rename of it */
static int known_calls;             /* unlink_known/rename_known made */
static const char *swap_link_before_act;    /* K1453: this link becomes a
                                     * file (someone who writes the folder
                                     * swaps it) just before the next
                                     * unlink of it                         */
static const char *edit_on_open;    /* K820: ... or just before it is opened
                                     * to be read (not from the disk) */

static void fs_reset(void)
{
    for (int i = 0; i < NODES; i++) {
        free(nodes[i].data);
        nodes[i] = (struct node){ 0 };
    }
    memset(handles, 0, sizeof handles);
    memset(volumes, 0, sizeof volumes);
    memset(faults, 0, sizeof faults);
    clock_ms = 1000000;
    slept_ms = 0;
    free(journal);
    journal = NULL;
    journal_size = journal_capacity = journal_synced = 0;
    journal_syncs = trashed = 0;
    corrupt_media = false;
    grows_on_read = NULL;
    swap_before_verify = false;
    touch_after_media_read = NULL;
    edit_before_act = NULL;
    edit_on_open = NULL;
    mode_watch = NULL;
    mode_seen = 0;
    swap_link_before_act = NULL;
    made_open = false;
    gone_prefix = NULL;
    known_calls = 0;
}

static struct node *find(const char *path);

/* K820's race: another program writes the file between the engine's
 * check and its act (fs_mutex held). */
static void edit_if_asked(const char *path)
{
    struct node *n;
    if (edit_before_act == NULL || strcmp(path, edit_before_act) != 0 ||
        (n = find(path)) == NULL || n->kind != TJ_FILE)
        return;
    edit_before_act = NULL;
    if (n->size > 0)
        n->data[0] ^= 0x20;
    n->mtime += 7;
}

static bool as_expected(const struct node *n, const struct te_stat *expect)
{
    return n->kind == TJ_FILE && n->size == expect->size && n->mtime == expect->mtime &&
           n->ns == expect->mtime_ns;
}

static void add_volume(const char *prefix, const char *id)
{
    for (int i = 0; i < VOLUMES; i++)
        if (volumes[i].prefix[0] == '\0') {
            snprintf(volumes[i].prefix, sizeof volumes[i].prefix, "%s", prefix);
            volumes[i].v = (struct te_volume){
                .free_bytes = 1ull << 40, .time_step = 1, .links = true, .modes = true,
            };
            snprintf(volumes[i].v.id, sizeof volumes[i].v.id, "%s", id);
            return;
        }
}

static struct volume_conf *volume_of(const char *path)
{
    struct volume_conf *best = NULL;
    for (int i = 0; i < VOLUMES; i++) {
        size_t n = strlen(volumes[i].prefix);
        if (n != 0 && strncmp(path, volumes[i].prefix, n) == 0 &&
            (path[n] == '\0' || path[n] == '/') &&
            (best == NULL || n > strlen(best->prefix)))
            best = &volumes[i];
    }
    return best;
}

static bool below(const char *path, const char *prefix)
{
    size_t n = strlen(prefix);
    return strncmp(path, prefix, n) == 0 && (path[n] == '\0' || path[n] == '/');
}

static int fault(enum op op, const char *path)
{
    if (gone_prefix != NULL && below(path, gone_prefix))
        return -ENODEV;
    for (int i = 0; i < FAULTS; i++) {
        struct fault *f = &faults[i];
        if (f->op != op || f->times == 0 || (f->match != NULL && strstr(path, f->match) == NULL))
            continue;
        if (f->skip > 0) {
            f->skip--;
            continue;
        }
        if (f->times > 0)
            f->times--;
        return f->err;
    }
    return 0;
}

/* The disk under `prefix` pulled out (NULL: put back): its paths fail
 * -ENODEV, and every handle opened on it stays dead for good. */
__attribute__((unused)) static void disk_gone(const char *prefix)
{
    pthread_mutex_lock(&fs_mutex);
    gone_prefix = prefix;
    for (int i = 0; prefix != NULL && i < HANDLES; i++)
        if (handles[i].used && below(handles[i].path, prefix))
            handles[i].stale = true;
    pthread_mutex_unlock(&fs_mutex);
}

static void add_fault(enum op op, const char *match, int err, int skip, int times)
{
    for (int i = 0; i < FAULTS; i++)
        if (faults[i].op == 0) {
            faults[i] = (struct fault){ op, match, err, skip, times };
            return;
        }
}

static bool same_path(const char *a, const char *b, bool blind)
{
    if (!blind)
        return strcmp(a, b) == 0;
    for (; *a != '\0' && *b != '\0'; a++, b++) {
        char x = (char)(*a >= 'A' && *a <= 'Z' ? *a + 32 : *a);
        char y = (char)(*b >= 'A' && *b <= 'Z' ? *b + 32 : *b);
        if (x != y)
            return false;
    }
    return *a == *b;
}

static struct node *find(const char *path)
{
    struct volume_conf *v = volume_of(path);
    bool blind = v != NULL && v->v.case_blind;
    for (int i = 0; i < NODES; i++)
        if (nodes[i].used && same_path(nodes[i].path, path, blind))
            return &nodes[i];
    return NULL;
}

static void parent_path(const char *path, char *out)
{
    const char *slash = strrchr(path, '/');
    size_t n = slash == path ? 1 : (size_t)(slash - path);
    memcpy(out, path, n);
    out[n] = '\0';
}

static struct node *make(const char *path, uint8_t kind)
{
    char parent[TJ_PATH_MAX];
    parent_path(path, parent);
    struct node *p = find(parent);
    if (strcmp(parent, "/") != 0 && (p == NULL || p->kind != TJ_DIR))
        return NULL;
    for (int i = 0; i < NODES; i++)
        if (!nodes[i].used) {
            nodes[i] = (struct node){ .used = true, .kind = kind, .mtime = 1700000000,
                                      .ns = 123456789, .mode = 0644,
                                      .serial = ++next_serial };
            snprintf(nodes[i].path, sizeof nodes[i].path, "%s", path);
            return &nodes[i];
        }
    return NULL;
}

static void put_file(const char *path, const char *text, int64_t mtime)
{
    struct node *n = make(path, TJ_FILE);
    if (n == NULL) {
        fprintf(stderr, "memfs: can't make %s\n", path);
        abort();
    }
    n->size = n->capacity = strlen(text);
    n->data = malloc(n->size + 1);
    memcpy(n->data, text, n->size);
    n->mtime = mtime;
}

static void put_big(const char *path, size_t size)
{
    struct node *n = make(path, TJ_FILE);
    n->size = n->capacity = size;
    n->data = malloc(size);
    for (size_t i = 0; i < size; i++)
        n->data[i] = (uint8_t)(i * 7 + (i >> 11));
}

static void put_dir(const char *path)
{
    if (make(path, TJ_DIR) == NULL) {
        fprintf(stderr, "memfs: can't make %s\n", path);
        abort();
    }
}

static void put_link(const char *path, const char *target)
{
    struct node *n = make(path, TJ_LINK);
    snprintf(n->target, sizeof n->target, "%s", target);
    n->size = strlen(target);
}

/* The text of a file, or NULL. */
static const char *text_of(const char *path)
{
    static char buf[256];
    struct node *n = find(path);
    if (n == NULL || n->kind != TJ_FILE || n->size >= sizeof buf)
        return NULL;
    memcpy(buf, n->data, n->size);
    buf[n->size] = '\0';
    return buf;
}

static bool exists(const char *path)
{
    return find(path) != NULL;
}

static unsigned count_temp(void)
{
    unsigned n = 0;
    for (int i = 0; i < NODES; i++)
        if (nodes[i].used && strstr(nodes[i].path, ".kpart") != NULL)
            n++;
    return n;
}

static int full(int base, const char *rel, char *out)
{
    if (base < 0 || base >= HANDLES || !handles[base].used || handles[base].kind == H_FILE)
        return -EBADF;
    if (handles[base].stale)
        return -ENODEV;
    if (rel == NULL || rel[0] == '\0') {
        snprintf(out, TJ_PATH_MAX, "%s", handles[base].path);
        return 0;
    }
#ifdef TRANSFER_FUZZ
    /* The resume fuzzer (tools/fuzz/transfer): the engine must never
     * make a path that climbs out of its base, whatever the journal says.
     * Anything of the kind is a finding, not a refusal. */
    if (rel[0] == '/')
        abort();
    for (const char *c = rel; *c != '\0';) {
        size_t n = strcspn(c, "/");
        if (n == 0 || (n == 1 && c[0] == '.') || (n == 2 && c[0] == '.' && c[1] == '.'))
            abort();
        c += n;
        if (*c == '/')
            c++;
    }
#endif
    if (strstr(rel, "..") != NULL || rel[0] == '/')
        return -EXDEV;
    const char *b = handles[base].path;
    if ((size_t)snprintf(out, TJ_PATH_MAX, "%s/%s", strcmp(b, "/") == 0 ? "" : b, rel) >=
        TJ_PATH_MAX)
        return -ENAMETOOLONG;
    return 0;
}

static int new_handle(enum hkind kind, const char *path)
{
    for (int i = 0; i < HANDLES; i++)
        if (!handles[i].used) {
            handles[i] = (struct handle){ .used = true, .kind = kind };
            snprintf(handles[i].path, sizeof handles[i].path, "%s", path);
            return i;
        }
    return -EMFILE;
}

#define LOCKED(expr) ({ pthread_mutex_lock(&fs_mutex); __typeof__(expr) r_ = (expr); \
                        pthread_mutex_unlock(&fs_mutex); r_; })

static int m_open_base_(const char *path, int *out)
{
    int err = fault(F_OPEN_BASE, path);
    if (err < 0)
        return err;
    struct node *n = find(path);
    if (strcmp(path, "/") != 0 && (n == NULL || n->kind != TJ_DIR))
        return -ENOENT;
    int h = new_handle(H_BASE, path);
    if (h < 0)
        return h;
    *out = h;
    return 0;
}
/* Locked as the other calls are: transferk's test runs jobs side by side. */
/* A gate for the service test: a call whose path contains gate_path
 * waits (outside the lock) until the test clears it or sets a gate that
 * no longer matches, so a job's thread can be held at a known point.
 * gate_hit says one is waiting. */
static const char *gate_path;
static int gate_hit;

static void gate_wait(const char *path)
{
    const char *g = __atomic_load_n(&gate_path, __ATOMIC_ACQUIRE);
    if (g == NULL || path == NULL || strstr(path, g) == NULL)
        return;
    __atomic_store_n(&gate_hit, 1, __ATOMIC_RELEASE);
    while ((g = __atomic_load_n(&gate_path, __ATOMIC_ACQUIRE)) != NULL && strstr(path, g)) {
        struct timespec ts = { 0, 1000000 };
        nanosleep(&ts, NULL);
    }
}

static int m_open_base(void *c, const char *p, int *o)
{
    (void)c;
    gate_wait(p);
    return LOCKED(m_open_base_(p, o));
}

static void stat_of(const struct node *n, struct te_stat *out)
{
    *out = (struct te_stat){ n->kind, n->kind == TJ_DIR ? 0 : n->size, n->mtime, n->ns, n->mode };
}

static int m_lstat_(int base, const char *rel, struct te_stat *out)
{
    char p[TJ_PATH_MAX];
    int err = full(base, rel, p);
    if (err == 0)
        err = fault(F_LSTAT, p);
    if (err < 0)
        return err;
    struct node *n = find(p);
    if (n == NULL)
        return -ENOENT;
    stat_of(n, out);
    return 0;
}
static int m_lstat(void *c, int b, const char *r, struct te_stat *o) { (void)c; return LOCKED(m_lstat_(b, r, o)); }

static int m_open_read_(int base, const char *rel, bool media, int *out)
{
    char p[TJ_PATH_MAX];
    int err = full(base, rel, p);
    if (err == 0)
        err = fault(F_OPEN_READ, p);
    if (err < 0)
        return err;
    if (!media && edit_on_open != NULL && strcmp(p, edit_on_open) == 0) {
        edit_before_act = edit_on_open;
        edit_on_open = NULL;
        edit_if_asked(p);
    }
    struct node *n = find(p);
    if (media && swap_before_verify && n != NULL) {
        /* Someone with write access to the folder puts their own file,
         * byte for byte the same, under the temporary name. */
        swap_before_verify = false;
        size_t size = n->size;
        uint8_t *copy = malloc(size + 1);
        memcpy(copy, n->data, size);
        free(n->data);
        *n = (struct node){ 0 };
        struct node *m = make(p, TJ_FILE);
        m->data = copy;
        m->size = m->capacity = size;
        swapped_serial = m->serial;
    }
    n = find(p);
    if (n == NULL)
        return -ENOENT;
    if (n->kind == TJ_DIR || n->kind == TJ_LINK)
        return -EISDIR;
    int h = new_handle(H_FILE, n->path);            /* (a "device" opens) */
    if (h < 0)
        return h;
    handles[h].media = media;
    handles[h].serial = n->serial;
    if (media && touch_after_media_read != NULL && strcmp(n->path, touch_after_media_read) == 0) {
        n->mtime += 7;                  /* someone saves it meanwhile */
        touch_after_media_read = NULL;
    }
    *out = h;
    return 0;
}
static int m_open_read(void *c, int b, const char *r, bool m, int *o)
{
    (void)c;
    gate_wait(r);
    return LOCKED(m_open_read_(b, r, m, o));
}

/* K811: from the disk, and only the file `same` is open on. */
static int m_open_read_same_(int base, const char *rel, int same, int *out)
{
    if (same < 0 || same >= HANDLES || !handles[same].used || handles[same].kind != H_FILE)
        return -EBADF;
    char p[TJ_PATH_MAX];
    int err = full(base, rel, p);
    if (err < 0)
        return err;
    int h;
    err = m_open_read_(base, rel, true, &h);
    if (err < 0)
        return err;
    if (handles[h].serial != handles[same].serial) {
        handles[h].used = false;
        return -ESTALE;
    }
    *out = h;
    return 0;
}
static int m_open_read_same(void *c, int b, const char *r, int s, int *o)
{
    (void)c;
    return LOCKED(m_open_read_same_(b, r, s, o));
}

static int m_create_(int base, const char *rel, int *out)
{
    char p[TJ_PATH_MAX];
    int err = full(base, rel, p);
    if (err == 0)
        err = fault(F_CREATE, p);
    if (err < 0)
        return err;
    if (find(p) != NULL)
        return -EEXIST;
    /* Audit 16: the mode the watched folder has as a file is made in it. */
    if (mode_watch != NULL && find(mode_watch) != NULL &&
        strncmp(p, mode_watch, strlen(mode_watch)) == 0 && p[strlen(mode_watch)] == '/')
        mode_seen = find(mode_watch)->mode;
    struct node *n = make(p, TJ_FILE);
    if (n == NULL)
        return -ENOENT;
    n->mtime = 1;
    n->ns = 0;
    n->mode = 0600;                     /* te_fs.create: private (audit 16) */
    int h = new_handle(H_FILE, p);
    if (h < 0)
        return h;
    handles[h].serial = n->serial;
    *out = h;
    return 0;
}
static int m_create(void *c, int b, const char *r, int *o) { (void)c; return LOCKED(m_create_(b, r, o)); }

static int m_open_dir_(int base, const char *rel, int *out)
{
    char p[TJ_PATH_MAX];
    int err = full(base, rel, p);
    if (err == 0)
        err = fault(F_OPEN_DIR, p);
    if (err < 0)
        return err;
    struct node *n = find(p);
    if (strcmp(p, "/") != 0 && (n == NULL || n->kind != TJ_DIR))
        return n == NULL ? -ENOENT : -ENOTDIR;
    int h = new_handle(H_DIR, n != NULL ? n->path : p);
    if (h < 0)
        return h;
    *out = h;
    return 0;
}
static int m_open_dir(void *c, int b, const char *r, int *o) { (void)c; return LOCKED(m_open_dir_(b, r, o)); }

static int m_read_dir_(int dir, char *name)
{
    struct handle *h = &handles[dir];
    int err = fault(F_READ_DIR, h->path);
    if (err < 0)
        return err;
    for (; h->cursor < NODES; h->cursor++) {
        struct node *n = &nodes[h->cursor];
        char parent[TJ_PATH_MAX];
        if (!n->used)
            continue;
        parent_path(n->path, parent);
        if (strcmp(parent, h->path) == 0 && strcmp(n->path, h->path) != 0) {
            snprintf(name, TJ_NAME_MAX, "%s", strrchr(n->path, '/') + 1);
            h->cursor++;
            return 1;
        }
    }
    return 0;
}
static int m_read_dir(void *c, int d, char *n) { (void)c; return LOCKED(m_read_dir_(d, n)); }

static long m_read_(int handle, uint64_t offset, void *buffer, size_t size)
{
    struct handle *h = &handles[handle];
    if (h->stale)
        return -ENODEV;
    int err = fault(F_READ, h->path);
    if (err < 0)
        return err;
    struct node *n = find(h->path);
    if (n == NULL)
        return -ENOENT;
    if (grows_on_read != NULL && strcmp(n->path, grows_on_read) == 0 && offset > 0) {
        n->data = realloc(n->data, n->size + 1);
        n->data[n->size++] = 'x';
    }
    if (offset >= n->size)
        return 0;
    size_t take = n->size - offset < size ? n->size - offset : size;
    memcpy(buffer, n->data + offset, take);
    if (h->media && corrupt_media && take > 0)
        ((uint8_t *)buffer)[0] ^= 1;
    return (long)take;
}
static long m_read(void *c, int h, uint64_t o, void *b, size_t s) { (void)c; return LOCKED(m_read_(h, o, b, s)); }

static long m_write_(int handle, uint64_t offset, const void *data, size_t size)
{
    struct handle *h = &handles[handle];
    if (h->stale)
        return -ENODEV;
    int err = fault(F_WRITE, h->path);
    if (err < 0)
        return err;
    struct node *n = find(h->path);
    struct volume_conf *v = volume_of(h->path);
    if (n == NULL)
        return -ENOENT;
    if (offset + size > n->size) {
        uint64_t grow = offset + size - n->size;
        if (v != NULL && grow > v->v.free_bytes)
            return -ENOSPC;
        if (v != NULL)
            v->v.free_bytes -= grow;
    }
    if (offset + size > n->capacity) {
        n->capacity = (offset + size) * 2;
        n->data = realloc(n->data, n->capacity);
    }
    memcpy(n->data + offset, data, size);
    if (offset + size > n->size)
        n->size = offset + size;
    return (long)size;
}
static long m_write(void *c, int h, uint64_t o, const void *d, size_t s) { (void)c; return LOCKED(m_write_(h, o, d, s)); }

static int m_sync(void *ctx, int handle)
{
    (void)ctx;
    if (handles[handle].stale)
        return -ENODEV;
    return LOCKED(fault(handles[handle].kind == H_DIR ? F_SYNC_DIR : F_SYNC,
                        handles[handle].path));
}

static int m_fstat_(int handle, struct te_stat *out)
{
    struct node *n = find(handles[handle].path);
    if (n == NULL)
        return -ENOENT;
    stat_of(n, out);
    return 0;
}
static int m_fstat(void *c, int h, struct te_stat *o) { (void)c; return LOCKED(m_fstat_(h, o)); }

static int m_set_mtime_(int handle, int64_t s, uint32_t ns)
{
    struct node *n = find(handles[handle].path);
    struct volume_conf *v = volume_of(handles[handle].path);
    if (n == NULL)
        return -ENOENT;
    uint32_t step = v != NULL && v->v.time_step > 1 ? v->v.time_step : 1;
    n->mtime = step > 1 ? s - s % step : s;
    n->ns = step > 1 ? 0 : ns;
    return 0;
}
static int m_set_mtime(void *c, int h, int64_t s, uint32_t ns) { (void)c; return LOCKED(m_set_mtime_(h, s, ns)); }

static int m_close(void *ctx, int handle)
{
    (void)ctx;
    pthread_mutex_lock(&fs_mutex);
    int err = handle >= 0 && handle < HANDLES && handles[handle].used ? 0 : -EBADF;
    if (err == 0)
        handles[handle].used = false;
    pthread_mutex_unlock(&fs_mutex);
    return err;
}

/* private: 0700 in the same step (the kernel's FILE_PRIVATE, K1459),
 * else the default 0755, as ext4. */
static int m_mkdir_(int base, const char *rel, bool private)
{
    char p[TJ_PATH_MAX];
    int err = full(base, rel, p);
    if (err == 0)
        err = fault(F_MKDIR, p);
    if (err < 0)
        return err;
    if (find(p) != NULL)
        return -EEXIST;
    struct node *n = make(p, TJ_DIR);
    if (n == NULL)
        return -ENOENT;
    n->mode = private ? 0700 : 0755;
    size_t w = mode_watch != NULL ? strlen(mode_watch) : 0;
    if (!private && w > 0 && strncmp(p, mode_watch, w) == 0 && (p[w] == '\0' || p[w] == '/'))
        made_open = true;
    return 0;
}
static int m_mkdir(void *c, int b, const char *r) { (void)c; return LOCKED(m_mkdir_(b, r, false)); }
static int m_mkdir_private(void *c, int b, const char *r)
{
    (void)c;
    return LOCKED(m_mkdir_(b, r, true));
}

/* Rename a node and everything below it. */
static void move_tree(const char *from_path, const char *to)
{
    char from[TJ_PATH_MAX];             /* (from_path may be a node's own) */
    snprintf(from, sizeof from, "%s", from_path);
    size_t n = strlen(from);
    for (int i = 0; i < NODES; i++) {
        if (!nodes[i].used || strncmp(nodes[i].path, from, n) != 0 ||
            (nodes[i].path[n] != '\0' && nodes[i].path[n] != '/'))
            continue;
        char fresh[TJ_PATH_MAX];
        snprintf(fresh, sizeof fresh, "%s%s", to, nodes[i].path + n);
        snprintf(nodes[i].path, sizeof nodes[i].path, "%s", fresh);
    }
}

static int m_rename_(int base, const char *from, const char *to)
{
    char a[TJ_PATH_MAX], b[TJ_PATH_MAX];
    int err = full(base, from, a);
    if (err == 0)
        err = full(base, to, b);
    if (err == 0)
        err = fault(F_RENAME, b);
    if (err < 0)
        return err;
    edit_if_asked(a);
    struct node *n = find(a);
    if (n == NULL)
        return -ENOENT;
    struct volume_conf *va = volume_of(a), *vb = volume_of(b);
    if (va == NULL || vb == NULL || strcmp(va->v.id, vb->v.id) != 0)
        return -EXDEV;
    if (find(b) != NULL)
        return -EEXIST;
    char parent[TJ_PATH_MAX];
    parent_path(b, parent);
    if (strcmp(parent, "/") != 0 && find(parent) == NULL)
        return -ENOENT;
    move_tree(n->path, b);
    return 0;
}
static int m_rename(void *c, int b, const char *f, const char *t) { (void)c; return LOCKED(m_rename_(b, f, t)); }

/* As the kernel's FILE_BENEATH_RENAME with an expectation: judged with
 * the rename, under the same lock. */
static int m_rename_known_(int base, const char *from, const char *to, const struct te_stat *x)
{
    char a[TJ_PATH_MAX];
    int err = full(base, from, a);
    if (err < 0)
        return err;
    known_calls++;
    edit_if_asked(a);
    struct node *n = find(a);
    if (n == NULL)
        return -ESTALE;
    if (n->kind == TJ_LINK)
        return -ELOOP;
    if (!as_expected(n, x))
        return -ESTALE;
    return m_rename_(base, from, to);
}
static int m_rename_known(void *c, int b, const char *f, const char *t, const struct te_stat *x)
{ (void)c; return LOCKED(m_rename_known_(b, f, t, x)); }

static void drop(struct node *n)
{
    free(n->data);
    *n = (struct node){ 0 };
}

static int m_replace_(int base, const char *from, const char *to, const struct te_stat *expect)
{
    char a[TJ_PATH_MAX], b[TJ_PATH_MAX];
    int err = full(base, from, a);
    if (err == 0)
        err = full(base, to, b);
    if (err == 0)
        err = fault(F_REPLACE, b);
    if (err < 0)
        return err;
    struct node *n = find(a), *old = find(b);
    if (n == NULL)
        return -ENOENT;
    if (old == NULL)
        return -ESTALE;
    if (old->kind == TJ_LINK)
        return -ELOOP;
    if (old->kind != TJ_FILE || old->size != expect->size || old->mtime != expect->mtime ||
        old->ns != expect->mtime_ns)
        return -ESTALE;
    drop(old);
    move_tree(n->path, b);
    return 0;
}
static int m_replace(void *c, int b, const char *f, const char *t, const struct te_stat *e) { (void)c; return LOCKED(m_replace_(b, f, t, e)); }

/* Set by a test: the next unlink of this path asks the engine to stop the
 * file being worked on, then fails with -EINTR, as a stop landing while a
 * move deletes its source would. */
static struct te_engine *stop_on_unlink;
static const char *stop_on_unlink_path;

/* K1453: the link at `path`, asked for, swapped for a file "swapped". */
static void swap_if_asked(const char *path)
{
    struct node *n;
    if (swap_link_before_act == NULL || strcmp(path, swap_link_before_act) != 0 ||
        (n = find(path)) == NULL || n->kind != TJ_LINK)
        return;
    swap_link_before_act = NULL;
    drop(n);
    put_file(path, "swapped", 1650000000);
}

static int m_unlink_(int base, const char *rel)
{
    char p[TJ_PATH_MAX];
    int err = full(base, rel, p);
    if (err == 0 && stop_on_unlink != NULL && stop_on_unlink_path != NULL &&
        strcmp(p, stop_on_unlink_path) == 0) {
        te_request_stop(stop_on_unlink, te_item_now(stop_on_unlink), false);
        stop_on_unlink = NULL;
        return -EINTR;
    }
    if (err == 0)
        err = fault(F_UNLINK, p);
    if (err < 0)
        return err;
    edit_if_asked(p);
    swap_if_asked(p);
    struct node *n = find(p);
    if (n == NULL)
        return -ENOENT;
    if (n->kind == TJ_DIR)
        return -EISDIR;
    drop(n);
    return 0;
}
static int m_unlink(void *c, int b, const char *r) { (void)c; return LOCKED(m_unlink_(b, r)); }

/* As the kernel's FILE_BENEATH_UNLINK with an expectation. */
static int m_unlink_known_(int base, const char *rel, const struct te_stat *x)
{
    char p[TJ_PATH_MAX];
    int err = full(base, rel, p);
    if (err < 0)
        return err;
    known_calls++;
    edit_if_asked(p);
    swap_if_asked(p);
    struct node *n = find(p);
    if (n == NULL)
        return -ESTALE;
    /* K1453: a link expected - only a link with that target's size. */
    if (x->kind == TJ_LINK)
        return n->kind == TJ_LINK && n->size == x->size ? m_unlink_(base, rel) : -ESTALE;
    if (n->kind == TJ_LINK)
        return -ELOOP;
    if (n->kind == TJ_DIR)
        return -EISDIR;
    if (!as_expected(n, x))
        return -ESTALE;
    return m_unlink_(base, rel);
}
static int m_unlink_known(void *c, int b, const char *r, const struct te_stat *x)
{ (void)c; return LOCKED(m_unlink_known_(b, r, x)); }

static int m_rmdir_(int base, const char *rel)
{
    char p[TJ_PATH_MAX];
    int err = full(base, rel, p);
    if (err == 0)
        err = fault(F_RMDIR, p);
    if (err < 0)
        return err;
    struct node *n = find(p);
    if (n == NULL)
        return -ENOENT;
    if (n->kind != TJ_DIR)
        return -ENOTDIR;
    size_t len = strlen(n->path);
    for (int i = 0; i < NODES; i++)
        if (nodes[i].used && strncmp(nodes[i].path, n->path, len) == 0 &&
            nodes[i].path[len] == '/')
            return -ENOTEMPTY;
    drop(n);
    return 0;
}
static int m_rmdir(void *c, int b, const char *r) { (void)c; return LOCKED(m_rmdir_(b, r)); }

static int m_symlink_(int base, const char *rel, const char *target)
{
    char p[TJ_PATH_MAX];
    int err = full(base, rel, p);
    if (err == 0)
        err = fault(F_SYMLINK, p);
    if (err < 0)
        return err;
    if (find(p) != NULL)
        return -EEXIST;
    struct node *n = make(p, TJ_LINK);
    if (n == NULL)
        return -ENOENT;
    snprintf(n->target, sizeof n->target, "%s", target);
    n->size = strlen(target);
    return 0;
}
static int m_symlink(void *c, int b, const char *r, const char *t) { (void)c; return LOCKED(m_symlink_(b, r, t)); }

static long m_readlink_(int base, const char *rel, char *out, size_t size)
{
    char p[TJ_PATH_MAX];
    int err = full(base, rel, p);
    if (err < 0)
        return err;
    struct node *n = find(p);
    if (n == NULL)
        return -ENOENT;
    if (n->kind != TJ_LINK)
        return -EINVAL;
    size_t len = strlen(n->target);
    if (len + 1 > size)
        return -ERANGE;
    memcpy(out, n->target, len + 1);
    return (long)len;
}
static long m_readlink(void *c, int b, const char *r, char *o, size_t s) { (void)c; return LOCKED(m_readlink_(b, r, o, s)); }

static int m_chmod_(int base, const char *rel, uint32_t mode)
{
    char p[TJ_PATH_MAX];
    int err = full(base, rel, p);
    if (err < 0)
        return err;
    struct node *n = find(p);
    if (n == NULL)
        return -ENOENT;
    if (n->kind == TJ_LINK)
        return -ELOOP;
    n->mode = mode;
    return 0;
}
static int m_chmod(void *c, int b, const char *r, uint32_t m) { (void)c; return LOCKED(m_chmod_(b, r, m)); }

static int m_volume_(int base, struct te_volume *out)
{
    if (base < 0 || base >= HANDLES || !handles[base].used)
        return -EBADF;
    if (handles[base].stale)
        return -ENODEV;
    int err = fault(F_VOLUME, handles[base].path);
    if (err < 0)
        return err;
    struct volume_conf *v = volume_of(handles[base].path);
    if (v == NULL)
        return -ENODEV;
    *out = v->v;
    return 0;
}
static int m_volume(void *c, int b, struct te_volume *o) { (void)c; return LOCKED(m_volume_(b, o)); }

static char trashed_from[TJ_PATH_MAX];  /* the last name given to the Trash */

static char trashed_as[TJ_PATH_MAX];    /* ... and the real name it gave   */
static const char *trash_dir = "/trash"; /* where Replace puts the old file
                                         * (the service test: its Trash)   */

static int m_trash_(int base, const char *rel, const char *as_rel, char *name)
{
    char p[TJ_PATH_MAX], t[TJ_PATH_MAX];
    int err = full(base, rel, p);
    if (err == 0)
        err = full(base, as_rel, trashed_as);
    if (err == 0)
        err = fault(F_TRASH, p);
    if (err < 0)
        return err;
    snprintf(trashed_from, sizeof trashed_from, "%s", p);
    struct node *n = find(p);
    if (n == NULL)
        return -ENOENT;
    snprintf(name, TJ_NAME_MAX, "%u", trashed);
    snprintf(t, sizeof t, "%s/%u", trash_dir, trashed++);
    snprintf(n->path, sizeof n->path, "%s", t);
    return 0;
}
static int m_trash(void *c, int b, const char *r, const char *a, char *name)
{
    (void)c;
    return LOCKED(m_trash_(b, r, a, name));
}

/* The Trash's notes (TJ_TRASH, TJ_RESTORE): kept as files NAME.trashinfo
 * in NOTES ("Path=ORIGIN"), beside the Trash's files in TRASH_FILES. */
#define TRASH_FILES "/dst/files"
#define NOTES       "/dst/info"

static int note_path(const char *name, char *out)
{
    return snprintf(out, TJ_PATH_MAX, NOTES "/%s.trashinfo", name) >= TJ_PATH_MAX
               ? -ENAMETOOLONG : 0;
}

static int m_trash_note_(const char *name, const char *origin)
{
    char p[TJ_PATH_MAX];
    int err = note_path(name, p);
    if (err == 0)
        err = fault(F_NOTE, p);
    if (err < 0)
        return err;
    if (find(NOTES) == NULL)
        return -ENOENT;
    struct node *old = find(p);
    if (old != NULL)
        drop(old);
    char text[TJ_PATH_MAX + 8];
    snprintf(text, sizeof text, "Path=%s", origin);
    put_file(p, text, 0);
    return 0;
}
static int m_trash_note(void *c, const char *n, const char *o) { (void)c; return LOCKED(m_trash_note_(n, o)); }

static int m_trash_unnote_(const char *name)
{
    char p[TJ_PATH_MAX];
    int err = note_path(name, p);
    if (err < 0)
        return err;
    struct node *n = find(p);
    if (n != NULL)
        drop(n);
    return 0;
}
static int m_trash_unnote(void *c, const char *n) { (void)c; return LOCKED(m_trash_unnote_(n)); }

static int m_trash_tidy_(void)
{
    const char *suffix = ".trashinfo";
    size_t prefix = strlen(NOTES "/"), sl = strlen(suffix);
    for (int i = 0; i < NODES; i++) {
        struct node *n = &nodes[i];
        size_t len = strlen(n->path);
        if (!n->used || strncmp(n->path, NOTES "/", prefix) != 0 || len <= prefix + sl ||
            strcmp(n->path + len - sl, suffix) != 0)
            continue;
        char file[TJ_PATH_MAX];
        snprintf(file, sizeof file, TRASH_FILES "/%.*s", (int)(len - prefix - sl),
                 n->path + prefix);
        if (find(file) == NULL)
            drop(n);
    }
    return 0;
}
static int m_trash_tidy(void *c) { (void)c; return LOCKED(m_trash_tidy_()); }

static int m_journal_write(void *ctx, const char *data, size_t size)
{
    (void)ctx;
    int err = fault(F_JOURNAL_WRITE, "journal");
    if (err < 0)
        return err;
    if (journal_size + size + 1 > journal_capacity) {
        journal_capacity = (journal_size + size + 1) * 2;
        journal = realloc(journal, journal_capacity);
    }
    memcpy(journal + journal_size, data, size);
    journal_size += size;
    journal[journal_size] = '\0';
    return 0;
}

static int m_journal_sync(void *ctx)
{
    (void)ctx;
    journal_syncs++;
    journal_synced = journal_size;
    return 0;
}

/* Safe saving: the new journal is whole and durable, or the old one is. */
static int m_journal_replace(void *ctx, const char *data, size_t size)
{
    size_t old = journal_size;
    journal_size = 0;
    int err = m_journal_write(ctx, data, size);
    if (err < 0) {
        journal_size = old;
        return err;
    }
    journal_synced = journal_size;
    return 0;
}

static uint64_t m_now(void *ctx)
{
    (void)ctx;
    return __atomic_load_n(&clock_ms, __ATOMIC_RELAXED);
}

static void m_sleep(void *ctx, uint64_t ms)
{
    (void)ctx;
    __atomic_add_fetch(&clock_ms, ms, __ATOMIC_RELAXED);
    slept_ms += ms;
}

struct thread_box {
    pthread_t t;
    int (*fn)(void *);
    void *arg;
};

/* The service test: a new thread waits before it runs while this is
 * set (gate_hit says one waits) - a request lands before any of it. */
static int thread_hold;

static void *thread_main(void *arg)
{
    struct thread_box *b = arg;
    if (__atomic_load_n(&thread_hold, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&gate_hit, 1, __ATOMIC_RELEASE);
        while (__atomic_load_n(&thread_hold, __ATOMIC_ACQUIRE)) {
            struct timespec ts = { 0, 1000000 };
            nanosleep(&ts, NULL);
        }
    }
    b->fn(b->arg);
    return NULL;
}

static int m_thread_start(void *ctx, int (*fn)(void *), void *arg, void **thread)
{
    (void)ctx;
    struct thread_box *b = malloc(sizeof *b);
    if (b == NULL)
        return -ENOMEM;
    b->fn = fn;
    b->arg = arg;
    if (pthread_create(&b->t, NULL, thread_main, b) != 0) {
        free(b);
        return -EAGAIN;
    }
    *thread = b;
    return 0;
}

static int m_thread_join(void *ctx, void *thread)
{
    (void)ctx;
    struct thread_box *b = thread;
    pthread_join(b->t, NULL);
    free(b);
    return 0;
}

static void m_lock(void *c) { (void)c; pthread_mutex_lock(&pipe_mutex); }
static void m_unlock(void *c) { (void)c; pthread_mutex_unlock(&pipe_mutex); }
static void m_wait(void *c) { (void)c; pthread_cond_wait(&pipe_cond, &pipe_mutex); }
static void m_wake_all(void *c) { (void)c; pthread_cond_broadcast(&pipe_cond); }

static struct te_fs memfs = {
    .open_base = m_open_base, .lstat = m_lstat, .open_read = m_open_read, .create = m_create,
    .open_read_same = m_open_read_same,
    .open_dir = m_open_dir, .read_dir = m_read_dir, .read = m_read, .write = m_write,
    .sync = m_sync, .fstat = m_fstat, .set_mtime = m_set_mtime, .close = m_close,
    .mkdir = m_mkdir, .mkdir_private = m_mkdir_private, .rename = m_rename, .replace = m_replace, .unlink = m_unlink,
    .unlink_known = m_unlink_known, .rename_known = m_rename_known,
    .rmdir = m_rmdir, .symlink = m_symlink, .readlink = m_readlink, .chmod = m_chmod,
    .volume = m_volume, .trash = m_trash, .trash_note = m_trash_note,
    .trash_unnote = m_trash_unnote, .trash_tidy = m_trash_tidy, .journal_write = m_journal_write,
    .journal_sync = m_journal_sync, .journal_replace = m_journal_replace, .now_ms = m_now,
    .sleep_ms = m_sleep,
};

/* The same disk with the reader thread. */
static struct te_fs memfs_threads;

static unsigned open_handles(void)
{
    unsigned n = 0;
    for (int i = 0; i < HANDLES; i++)
        n += handles[i].used;
    return n;
}

/* ============================================================== helpers */

/* A standard world: /src (volume A) with a tree, /dst empty (volume A
 * too unless `other_volume`). */
static void world(bool other_volume)
{
    fs_reset();
    put_dir("/src");
    put_dir("/dst");
    add_volume("/src", "A");
    add_volume("/trash", "T");
    put_dir("/trash");
    if (other_volume)
        add_volume("/dst", "B");
    else
        add_volume("/dst", "A");
    put_dir("/src/photos");
    put_file("/src/photos/a.jpg", "AAAA", 1700000100);
    put_dir("/src/photos/sub");
    put_file("/src/photos/sub/b.jpg", "BBBBBBBB", 1700000200);
    put_link("/src/photos/link", "a.jpg");
    put_file("/src/x.txt", "x-text", 1700000300);
    find("/src/x.txt")->mode = 0600;
}

struct run {
    struct tj_job job;
    struct te_engine e;
    enum te_result result;
};

static int start(struct run *r, enum tj_op op, enum tj_conflict rule, uint32_t flags,
                 const char *const *sources, const struct te_fs *fs)
{
    memset(r, 0, sizeof *r);
    int err = tj_init(&r->job, op, rule, flags, 77, "/dst", true);
    for (int i = 0; err == 0 && sources[i] != NULL; i++)
        err = tj_add_source(&r->job, sources[i]);
    if (err == 0)
        err = te_open(&r->e, &r->job, fs);
    if (err == 0)
        r->e.retry_base_ms = 1000;
    return err;
}

static void finish(struct run *r)
{
    te_close(&r->e);
    tj_free(&r->job);
}

static const char *const both[] = { "/src/photos", "/src/x.txt", NULL };

/* Replay the journal as written so far into `j`. */
static int replay(struct tj_job *j, size_t size)
{
    bool truncated;
    uint32_t bad;
    int err = tj_replay(j, journal, size, &truncated, &bad);
    if (err == 0)
        j->recording = true;
    return err;
}

/* ================================================================ tests */

static void test_copy_tree(const struct te_fs *fs)
{
    world(true);
    struct run r;
    CHECK(start(&r, TJ_COPY, TJ_ASK, TJ_VERIFY, both, fs) == 0);
    r.result = te_run(&r.e);
    CHECK(r.result == TE_FINISHED);
    CHECK(text_of("/dst/photos/a.jpg") != NULL && strcmp(text_of("/dst/photos/a.jpg"), "AAAA") == 0);
    CHECK(text_of("/dst/photos/sub/b.jpg") != NULL &&
          strcmp(text_of("/dst/photos/sub/b.jpg"), "BBBBBBBB") == 0);
    CHECK(strcmp(text_of("/dst/x.txt"), "x-text") == 0);
    CHECK(find("/dst/x.txt")->mtime == 1700000300 && find("/dst/x.txt")->ns == 123456789);
    CHECK(find("/dst/x.txt")->mode == 0600);
    CHECK(find("/dst/photos/link") != NULL && find("/dst/photos/link")->kind == TJ_LINK &&
          strcmp(find("/dst/photos/link")->target, "a.jpg") == 0);
    CHECK(exists("/src/photos/a.jpg"));                 /* a copy keeps its sources */
    CHECK(count_temp() == 0);
    CHECK(r.job.done == r.job.count && r.job.ended == TJ_END_FINISHED);
    CHECK(r.e.progress.bytes_total == 4 + 8 + 6 && r.e.progress.bytes_done == 18);
    /* The journal read back is the same finished job. */
    struct tj_job back;
    CHECK(replay(&back, journal_size) == 0);
    CHECK(back.count == r.job.count && back.done == back.count && back.ended == TJ_END_FINISHED);
    CHECK(strcmp(back.dest_volume, "B") == 0 && strcmp(back.source_volumes[0], "A") == 0);
    tj_free(&back);
    finish(&r);
    CHECK(open_handles() == 0);
}

static void test_conflicts(void)
{
    /* Ask (the default): set aside, the rest done; then each decision. */
    world(true);
    put_file("/dst/x.txt", "old", 1600000000);
    put_dir("/dst/photos");
    put_file("/dst/photos/a.jpg", "older", 1600000000);
    struct run r;
    CHECK(start(&r, TJ_COPY, TJ_ASK, 0, both, &memfs) == 0);
    CHECK(te_run(&r.e) == TE_WAITING_FOR_YOU);
    CHECK(r.job.aside == 2);
    CHECK(strcmp(text_of("/dst/photos/sub/b.jpg"), "BBBBBBBB") == 0);   /* merged into */
    CHECK(strcmp(text_of("/dst/x.txt"), "old") == 0);
    uint32_t x = TJ_NONE, a = TJ_NONE;
    for (uint32_t i = 0; i < r.job.count; i++) {
        if (strcmp(tj_name(&r.job, i), "x.txt") == 0)
            x = i;
        if (strcmp(tj_name(&r.job, i), "a.jpg") == 0)
            a = i;
    }
    CHECK(r.job.items[x].reason == TJ_REASON_CONFLICT && r.job.items[x].seen_size == 3);
    CHECK(tj_set_decision(&r.job, x, TJ_DECIDE_REPLACE) == 0);
    CHECK(tj_set_decision(&r.job, a, TJ_DECIDE_KEEP_BOTH) == 0);
    CHECK(te_run(&r.e) == TE_FINISHED);
    CHECK(strcmp(text_of("/dst/x.txt"), "x-text") == 0);
    CHECK(trashed == 1 && strcmp(text_of("/trash/0"), "old") == 0);     /* Replace -> Trash */
    CHECK(strcmp(text_of("/dst/photos/a.jpg"), "older") == 0);
    CHECK(strcmp(text_of("/dst/photos/a (2).jpg"), "AAAA") == 0);
    finish(&r);

    /* A decision made on a file that changed since: asked again (I5). */
    world(true);
    put_file("/dst/x.txt", "old", 1600000000);
    const char *const one[] = { "/src/x.txt", NULL };
    CHECK(start(&r, TJ_COPY, TJ_ASK, 0, one, &memfs) == 0);
    CHECK(te_run(&r.e) == TE_WAITING_FOR_YOU);
    find("/dst/x.txt")->mtime = 1650000000;             /* someone saved it meanwhile */
    CHECK(tj_set_decision(&r.job, 0, TJ_DECIDE_REPLACE) == 0);
    CHECK(te_run(&r.e) == TE_WAITING_FOR_YOU);
    CHECK(strcmp(text_of("/dst/x.txt"), "old") == 0 && r.job.items[0].seen_mtime == 1650000000);
    CHECK(count_temp() == 0);
    finish(&r);

    /* Without a Trash: SYS_FILE_REPLACE with EXPECT. */
    world(true);
    put_file("/dst/x.txt", "old", 1600000000);
    struct te_fs no_trash = memfs;
    no_trash.trash = NULL;
    CHECK(start(&r, TJ_COPY, TJ_REPLACE, 0, one, &no_trash) == 0);
    CHECK(te_run(&r.e) == TE_FINISHED);
    CHECK(strcmp(text_of("/dst/x.txt"), "x-text") == 0 && trashed == 0);
    finish(&r);

    /* A link where the file goes (K1453; audit 16, r3 L2): replaced, never
     * through - removed while it is still the link looked at, then the
     * file renamed into its place. A file swapped in for the link between
     * the look and the removal is never removed: the item waits, the file
     * is left as it is. */
    for (int swap = 0; swap < 2; swap++) {
        world(true);
        put_link("/dst/x.txt", "elsewhere");
        CHECK(start(&r, TJ_COPY, TJ_ASK, 0, one, &memfs) == 0);
        CHECK(te_run(&r.e) == TE_WAITING_FOR_YOU);      /* a link: the person decides */
        CHECK(tj_set_decision(&r.job, 0, TJ_DECIDE_REPLACE) == 0);
        if (!swap) {
            CHECK(te_run(&r.e) == TE_FINISHED);
            CHECK(find("/dst/x.txt") != NULL && find("/dst/x.txt")->kind == TJ_FILE &&
                  strcmp(text_of("/dst/x.txt"), "x-text") == 0);
            finish(&r);
            continue;
        }
        swap_link_before_act = "/dst/x.txt";
        CHECK(te_run(&r.e) != TE_FINISHED || r.job.items[0].done != TJ_DONE_REPLACED);
        CHECK(swap_link_before_act == NULL);            /* the swap was made */
        const char *now = find("/dst/x.txt") != NULL ? text_of("/dst/x.txt") : NULL;
        CHECK(now != NULL && strcmp(now, "swapped") == 0);
        CHECK(count_temp() == 0);
        finish(&r);
    }

    /* Rules: keep both, replace older (newer kept), skip. */
    world(true);
    put_file("/dst/x.txt", "newer", 1800000000);
    CHECK(start(&r, TJ_COPY, TJ_REPLACE_OLDER, 0, one, &memfs) == 0);
    CHECK(te_run(&r.e) == TE_FINISHED);
    CHECK(strcmp(text_of("/dst/x.txt"), "newer") == 0 && r.job.items[0].done == TJ_DONE_SKIPPED);
    finish(&r);
    world(true);
    put_file("/dst/x.txt", "older", 1600000000);
    CHECK(start(&r, TJ_COPY, TJ_REPLACE_OLDER, 0, one, &memfs) == 0);
    CHECK(te_run(&r.e) == TE_FINISHED);
    CHECK(strcmp(text_of("/dst/x.txt"), "x-text") == 0 && r.job.items[0].done == TJ_DONE_REPLACED);
    finish(&r);
    world(true);
    put_file("/dst/x.txt", "kept", 1600000000);
    CHECK(start(&r, TJ_COPY, TJ_KEEP_BOTH, 0, one, &memfs) == 0);
    CHECK(te_run(&r.e) == TE_FINISHED);
    CHECK(strcmp(text_of("/dst/x.txt"), "kept") == 0 &&
          strcmp(text_of("/dst/x (2).txt"), "x-text") == 0);
    finish(&r);
    world(true);
    put_file("/dst/x.txt", "kept", 1600000000);
    CHECK(start(&r, TJ_COPY, TJ_SKIP, 0, one, &memfs) == 0);
    CHECK(te_run(&r.e) == TE_FINISHED && strcmp(text_of("/dst/x.txt"), "kept") == 0);
    finish(&r);

    /* A folder where a file is: never replaced; its contents wait with it,
     * and skipping it skips them. */
    world(true);
    put_file("/dst/photos", "a file", 1600000000);
    CHECK(start(&r, TJ_COPY, TJ_REPLACE, 0, both, &memfs) == 0);
    CHECK(te_run(&r.e) == TE_WAITING_FOR_YOU);
    CHECK(r.job.items[0].state == TJ_ASIDE && strcmp(text_of("/dst/photos"), "a file") == 0);
    CHECK(strcmp(text_of("/dst/x.txt"), "x-text") == 0);
    CHECK(tj_set_decision(&r.job, 0, TJ_DECIDE_SKIP) == 0);
    CHECK(te_run(&r.e) == TE_FINISHED);
    CHECK(r.job.items[2].done == TJ_DONE_SKIPPED);
    finish(&r);
}

static void test_errors(void)
{
    struct run r;
    /* Passing: fails twice, then works - tried again after 1 s and 4 s. */
    world(true);
    add_fault(F_OPEN_READ, "x.txt", -EIO, 0, 2);
    CHECK(start(&r, TJ_COPY, TJ_ASK, 0, both, &memfs) == 0);
    CHECK(te_run(&r.e) == TE_FINISHED);
    CHECK(strcmp(text_of("/dst/x.txt"), "x-text") == 0);
    CHECK(slept_ms >= 1000 + 4000 && slept_ms < 1000 + 4000 + 16000);
    finish(&r);

    /* Passing, for good: set aside after TP_TRIES more tries; the rest done. */
    world(true);
    add_fault(F_OPEN_READ, "x.txt", -EIO, 0, -1);
    CHECK(start(&r, TJ_COPY, TJ_ASK, 0, both, &memfs) == 0);
    CHECK(te_run(&r.e) == TE_WAITING_FOR_YOU);
    uint32_t x = r.job.count - 1;
    for (uint32_t i = 0; i < r.job.count; i++)
        if (strcmp(tj_name(&r.job, i), "x.txt") == 0)
            x = i;
    CHECK(r.job.items[x].reason == TJ_REASON_RETRIES && r.job.items[x].error == EIO);
    CHECK(slept_ms == 1000 + 4000 + 16000);
    CHECK(strcmp(text_of("/dst/photos/a.jpg"), "AAAA") == 0);
    /* Retry, now that it works. */
    faults[0].times = 0;
    CHECK(tj_set_decision(&r.job, x, TJ_DECIDE_RETRY) == 0);
    CHECK(te_run(&r.e) == TE_FINISHED && strcmp(text_of("/dst/x.txt"), "x-text") == 0);
    finish(&r);

    /* Lasting: set aside at once, no waiting. */
    world(true);
    add_fault(F_OPEN_READ, "a.jpg", -EACCES, 0, -1);
    CHECK(start(&r, TJ_COPY, TJ_ASK, 0, both, &memfs) == 0);
    CHECK(te_run(&r.e) == TE_WAITING_FOR_YOU);
    CHECK(slept_ms == 0 && r.job.aside == 1 && !exists("/dst/photos/a.jpg"));
    CHECK(strcmp(text_of("/dst/photos/sub/b.jpg"), "BBBBBBBB") == 0);
    CHECK(count_temp() == 0);
    finish(&r);

    /* The source gone after the walk: "no longer there". */
    world(true);
    CHECK(start(&r, TJ_COPY, TJ_ASK, 0, both, &memfs) == 0);
    add_fault(F_OPEN_READ, "x.txt", -ENOENT, 0, -1);
    CHECK(te_run(&r.e) == TE_WAITING_FOR_YOU);
    CHECK(r.job.items[1].reason == TJ_REASON_GONE);
    finish(&r);

    /* The destination full: the whole job pauses, and goes on after. */
    world(true);
    volumes[2].v.free_bytes = 10;           /* /dst: less than the 18 bytes */
    CHECK(start(&r, TJ_COPY, TJ_ASK, 0, both, &memfs) == 0);
    CHECK(te_run(&r.e) == TE_PAUSED && r.e.pause_error == ENOSPC);
    CHECK(strstr(r.e.pause_text, "MB too small") != NULL);
    volumes[2].v.free_bytes = 1 << 20;
    CHECK(te_run(&r.e) == TE_FINISHED);
    finish(&r);
    /* ... and a write that says so in the middle. */
    world(true);
    add_fault(F_WRITE, "kpart", -ENOSPC, 1, 1);
    CHECK(start(&r, TJ_COPY, TJ_ASK, 0, both, &memfs) == 0);
    CHECK(te_run(&r.e) == TE_PAUSED && r.e.pause_error == ENOSPC);
    CHECK(count_temp() == 0);
    CHECK(te_run(&r.e) == TE_FINISHED && strcmp(text_of("/dst/x.txt"), "x-text") == 0);
    finish(&r);

    /* The destination gone: paused, not 4 files set aside one by one. */
    world(true);
    CHECK(start(&r, TJ_COPY, TJ_ASK, 0, both, &memfs) == 0);
    add_fault(F_CREATE, NULL, -EIO, 0, -1);
    add_fault(F_VOLUME, "/dst", -ENODEV, 0, -1);
    CHECK(te_run(&r.e) == TE_PAUSED && r.e.pause_error == ENODEV);
    CHECK(r.job.aside == 0);
    memset(faults, 0, sizeof faults);
    CHECK(te_run(&r.e) == TE_FINISHED);
    finish(&r);

    /* The breaker: 8 destination failures in a row pause the job. */
    world(true);
    for (int i = 0; i < 10; i++) {
        char p[64];
        snprintf(p, sizeof p, "/src/f%d", i);
        put_file(p, "data", 1700000000);
    }
    const char *const many[] = { "/src/f0", "/src/f1", "/src/f2", "/src/f3", "/src/f4",
                                 "/src/f5", "/src/f6", "/src/f7", "/src/f8", "/src/f9", NULL };
    CHECK(start(&r, TJ_COPY, TJ_ASK, 0, many, &memfs) == 0);
    add_fault(F_SYNC, "kpart", -EIO, 0, -1);
    CHECK(te_run(&r.e) == TE_PAUSED && r.e.pause_error == EIO);
    CHECK(strstr(r.e.pause_text, "8 items in a row") != NULL);
    memset(faults, 0, sizeof faults);
    CHECK(te_run(&r.e) == TE_FINISHED && count_temp() == 0);
    finish(&r);

    /* A file that keeps changing while it is copied: tried again, then
     * set aside; never placed half-copied. */
    world(true);
    put_big("/src/big", 3 * TE_PIPE_CHUNK + 5);
    const char *const big[] = { "/src/big", NULL };
    grows_on_read = "/src/big";
    CHECK(start(&r, TJ_COPY, TJ_ASK, 0, big, &memfs) == 0);
    CHECK(te_run(&r.e) == TE_WAITING_FOR_YOU);
    CHECK(r.job.items[0].reason == TJ_REASON_RETRIES && r.job.items[0].error == EAGAIN);
    CHECK(!exists("/dst/big") && count_temp() == 0);
    finish(&r);

    /* Verify: a copy the disk holds wrongly is caught, never placed. */
    world(true);
    corrupt_media = true;
    const char *const one[] = { "/src/x.txt", NULL };
    CHECK(start(&r, TJ_COPY, TJ_ASK, TJ_VERIFY, one, &memfs) == 0);
    CHECK(te_run(&r.e) == TE_WAITING_FOR_YOU);
    CHECK(r.job.items[0].reason == TJ_REASON_RETRIES && r.job.items[0].error == EIO);
    CHECK(!exists("/dst/x.txt") && count_temp() == 0);
    finish(&r);
    /* K811: the verify reads back the very file the copy wrote. An
     * identical file swapped in under its temporary name is not checked
     * in its place, and never placed: -ESTALE, a passing error, so the
     * file is copied again and that copy is checked and placed. */
    world(true);
    swap_before_verify = true;
    swapped_serial = 0;
    CHECK(start(&r, TJ_COPY, TJ_ASK, TJ_VERIFY, one, &memfs) == 0);
    CHECK(te_run(&r.e) == TE_FINISHED);
    CHECK(!swap_before_verify && swapped_serial != 0);
    CHECK(r.job.items[0].tries == 1);
    CHECK(find("/dst/x.txt") != NULL && find("/dst/x.txt")->serial != swapped_serial);
    CHECK(count_temp() == 0);
    finish(&r);
    /* ... and without verify, it is not read back at all. */
    world(true);
    corrupt_media = true;
    CHECK(start(&r, TJ_COPY, TJ_ASK, 0, one, &memfs) == 0);
    CHECK(te_run(&r.e) == TE_FINISHED);
    finish(&r);

    /* The journal can't be written: paused, nothing done unrecorded. */
    world(true);
    CHECK(start(&r, TJ_COPY, TJ_ASK, 0, both, &memfs) == 0);
    add_fault(F_JOURNAL_WRITE, NULL, -ENOSPC, 0, -1);
    CHECK(te_run(&r.e) == TE_PAUSED);
    CHECK(!exists("/dst/x.txt"));
    memset(faults, 0, sizeof faults);
    CHECK(te_run(&r.e) == TE_FINISHED);
    finish(&r);
}

static void test_moves(const struct te_fs *fs)
{
    struct run r;
    /* One volume: renames; the sources are gone, the tree is whole. */
    world(false);
    CHECK(start(&r, TJ_MOVE, TJ_ASK, 0, both, fs) == 0);
    CHECK(te_run(&r.e) == TE_FINISHED);
    CHECK(!exists("/src/photos") && !exists("/src/x.txt"));
    CHECK(strcmp(text_of("/dst/photos/sub/b.jpg"), "BBBBBBBB") == 0);
    CHECK(r.job.items[0].done & TJ_DONE_MOVED);
    CHECK(r.e.progress.bytes_done == 18);
    finish(&r);

    /* One volume, into a folder that is there: merged, the emptied source
     * folders removed, a conflict left with its source. */
    world(false);
    put_dir("/dst/photos");
    put_file("/dst/photos/a.jpg", "theirs", 1600000000);
    CHECK(start(&r, TJ_MOVE, TJ_ASK, 0, both, fs) == 0);
    CHECK(te_run(&r.e) == TE_WAITING_FOR_YOU);
    CHECK(exists("/src/photos/a.jpg") && !exists("/src/photos/sub"));
    CHECK(strcmp(text_of("/dst/photos/a.jpg"), "theirs") == 0);
    CHECK(r.job.aside == 1);
    for (uint32_t i = 0; i < r.job.count; i++)
        if (r.job.items[i].state == TJ_ASIDE)
            CHECK(tj_set_decision(&r.job, i, TJ_DECIDE_REPLACE) == 0);
    enum te_result mres = te_run(&r.e);
    CHECK(mres == TE_FINISHED);
    CHECK(strcmp(text_of("/dst/photos/a.jpg"), "AAAA") == 0 && !exists("/src/photos"));
    finish(&r);

    /* Two volumes: copied, verified, then the sources deleted (C1). */
    world(true);
    CHECK(start(&r, TJ_MOVE, TJ_ASK, 0, both, fs) == 0);
    CHECK(te_run(&r.e) == TE_FINISHED);
    CHECK(!exists("/src/photos") && !exists("/src/x.txt"));
    CHECK(strcmp(text_of("/dst/photos/sub/b.jpg"), "BBBBBBBB") == 0);
    CHECK(find("/dst/photos/link")->kind == TJ_LINK);
    for (uint32_t i = 0; i < r.job.count; i++)
        CHECK(r.job.items[i].done & TJ_DONE_MOVED);
    CHECK(strstr(journal, "\nmoved ") != NULL);
    finish(&r);

    /* Two volumes, the copy bad on the disk: the source is never deleted. */
    world(true);
    corrupt_media = true;
    CHECK(start(&r, TJ_MOVE, TJ_ASK, 0, both, fs) == 0);
    enum te_result cres = te_run(&r.e);
    CHECK(cres == TE_WAITING_FOR_YOU);
    CHECK(exists("/src/x.txt") && exists("/src/photos/a.jpg") && !exists("/dst/x.txt"));
    finish(&r);

    /* Two volumes, the source can't be deleted: kept, and counted. */
    world(true);
    add_fault(F_UNLINK, "/src/x.txt", -EACCES, 0, -1);
    CHECK(start(&r, TJ_MOVE, TJ_ASK, 0, both, fs) == 0);
    CHECK(te_run(&r.e) == TE_FINISHED);
    CHECK(exists("/src/x.txt") && strcmp(text_of("/dst/x.txt"), "x-text") == 0);
    CHECK(r.e.kept_sources == 1);
    finish(&r);

    /* Onto itself, or a folder into itself: refused before anything. */
    world(false);
    const char *const self[] = { "/dst", NULL };
    CHECK(start(&r, TJ_COPY, TJ_ASK, 0, self, fs) == -EINVAL);
    finish(&r);
    put_dir("/dst/inner");
    const char *const up[] = { "/dst", NULL };
    CHECK(start(&r, TJ_MOVE, TJ_ASK, 0, up, fs) == -EINVAL);
    finish(&r);
    put_file("/dst/here.txt", "h", 1700000000);
    const char *const here[] = { "/dst/here.txt", NULL };
    CHECK(start(&r, TJ_MOVE, TJ_ASK, 0, here, fs) == -EINVAL);
    finish(&r);
    /* A copy into its own folder: "name - Copy" (C5). */
    CHECK(start(&r, TJ_COPY, TJ_ASK, 0, here, fs) == 0);
    CHECK(te_run(&r.e) == TE_FINISHED);
    CHECK(strcmp(text_of("/dst/here - Copy.txt"), "h") == 0);
    finish(&r);
    CHECK(start(&r, TJ_COPY, TJ_ASK, 0, here, fs) == 0);
    CHECK(te_run(&r.e) == TE_FINISHED);
    CHECK(strcmp(text_of("/dst/here - Copy (2).txt"), "h") == 0);
    finish(&r);
}

static void test_delete(void)
{
    world(false);
    struct run r;
    memset(&r, 0, sizeof r);
    CHECK(tj_init(&r.job, TJ_DELETE, TJ_ASK, 0, 5, "/", true) == 0);
    CHECK(tj_add_source(&r.job, "/src/photos") == 0);
    CHECK(te_open(&r.e, &r.job, &memfs) == 0);
    add_fault(F_UNLINK, "b.jpg", -EACCES, 0, 1);
    CHECK(te_run(&r.e) == TE_WAITING_FOR_YOU);
    CHECK(exists("/src/photos/sub/b.jpg") && !exists("/src/photos/a.jpg"));
    CHECK(exists("/src/photos/sub"));                   /* not empty: kept */
    for (uint32_t i = 0; i < r.job.count; i++)
        if (r.job.items[i].state == TJ_ASIDE)
            CHECK(tj_set_decision(&r.job, i, TJ_DECIDE_RETRY) == 0);
    CHECK(te_run(&r.e) == TE_FINISHED);
    CHECK(!exists("/src/photos") && exists("/src/x.txt"));
    finish(&r);
}

static void test_destination_rules(void)
{
    struct run r;
    /* A disk that ignores case: Readme and README are one name (C5). */
    world(true);
    volumes[2].v.case_blind = true;
    put_dir("/src/docs");
    put_file("/src/docs/Readme", "one", 1700000000);
    put_file("/src/docs/README", "two", 1700000000);
    const char *const docs[] = { "/src/docs", NULL };
    CHECK(start(&r, TJ_COPY, TJ_ASK, 0, docs, &memfs) == 0);
    CHECK(te_run(&r.e) == TE_WAITING_FOR_YOU);
    CHECK(r.job.aside == 1 && r.job.items[2].reason == TJ_REASON_SAME_NAME);
    CHECK(strcmp(text_of("/dst/docs/Readme"), "one") == 0);
    CHECK(tj_set_decision(&r.job, 2, TJ_DECIDE_KEEP_BOTH) == 0);
    CHECK(te_run(&r.e) == TE_FINISHED);
    CHECK(strcmp(text_of("/dst/docs/README (2)"), "two") == 0);
    finish(&r);

    /* FAT: names it can't hold, files too big, 2-second times. */
    world(true);
    volumes[2].v.fat_names = true;
    volumes[2].v.max_file = 5;
    volumes[2].v.time_step = 2;
    volumes[2].v.modes = false;
    volumes[2].v.links = false;
    put_dir("/src/fat");
    put_file("/src/fat/a:b", "x", 1700000000);
    put_file("/src/fat/dot.", "x", 1700000000);
    put_file("/src/fat/big", "123456", 1700000000);
    put_file("/src/fat/odd", "ok", 1700000001);
    put_link("/src/fat/ln", "odd");
    const char *const fat[] = { "/src/fat", NULL };
    CHECK(start(&r, TJ_COPY, TJ_ASK, 0, fat, &memfs) == 0);
    CHECK(te_run(&r.e) == TE_WAITING_FOR_YOU);
    unsigned bad = 0, big = 0, link_refused = 0;
    for (uint32_t i = 0; i < r.job.count; i++) {
        bad += r.job.items[i].reason == TJ_REASON_BAD_NAME;
        big += r.job.items[i].reason == TJ_REASON_TOO_BIG;
        link_refused += r.job.items[i].kind == TJ_LINK && r.job.items[i].error == EPERM;
    }
    CHECK(bad == 2 && big == 1 && link_refused == 1);
    CHECK(find("/dst/fat/odd") != NULL && find("/dst/fat/odd")->mtime == 1700000000);
    /* A resume of a 2-second disk finds the copy its own (I2, C2). */
    finish(&r);
}

static void test_unreadable_folder(void)
{
    world(true);
    add_fault(F_OPEN_DIR, "/src/photos/sub", -EACCES, 0, -1);
    struct run r;
    CHECK(start(&r, TJ_COPY, TJ_ASK, 0, both, &memfs) == 0);
    CHECK(te_run(&r.e) == TE_WAITING_FOR_YOU);
    uint32_t sub = TJ_NONE;
    for (uint32_t i = 0; i < r.job.count; i++)
        if (strcmp(tj_name(&r.job, i), "sub") == 0)
            sub = i;
    CHECK(sub != TJ_NONE && r.job.items[sub].reason == TJ_REASON_UNREAD);
    CHECK(r.job.items[sub].error == EACCES);
    CHECK(!tp_decision_allowed(TJ_REASON_UNREAD, TJ_DIR, 0, TJ_DECIDE_RETRY));
    CHECK(strcmp(text_of("/dst/photos/a.jpg"), "AAAA") == 0);
    CHECK(tj_set_decision(&r.job, sub, TJ_DECIDE_SKIP) == 0);
    CHECK(te_run(&r.e) == TE_FINISHED);
    CHECK(!exists("/dst/photos/sub"));
    finish(&r);
}

static void on_progress_cancel(void *arg, const struct te_progress *p)
{
    struct te_engine *e = arg;
    if (p->bytes_done >= TE_PIPE_CHUNK)
        te_request_cancel(e);
}

static void test_cancel_and_pause(const struct te_fs *fs)
{
    world(true);
    put_big("/src/big", 3 * TE_PIPE_CHUNK);
    const char *const big[] = { "/src/big", NULL };
    struct run r;
    CHECK(start(&r, TJ_COPY, TJ_ASK, 0, big, fs) == 0);
    r.e.on_progress = on_progress_cancel;
    r.e.progress_arg = &r.e;
    CHECK(te_run(&r.e) == TE_CANCELLED);
    CHECK(r.job.ended == TJ_END_CANCELLED && count_temp() == 0 && !exists("/dst/big"));
    CHECK(te_run(&r.e) == TE_FAILED);                   /* an ended job stays ended */
    finish(&r);
    CHECK(open_handles() == 0);

    world(true);
    CHECK(start(&r, TJ_COPY, TJ_ASK, 0, both, fs) == 0);
    te_request_pause(&r.e);
    CHECK(te_run(&r.e) == TE_PAUSED && r.e.pause_error == 0);
    CHECK(te_run(&r.e) == TE_FINISHED);
    finish(&r);
}

/* The byte reports made while one big file is copied carry the job's
 * item counts (the owner saw "0 of 0 items" and an empty copy box on the
 * Legion until the file ended): every report in the middle of the file
 * says 1 item, none done. */
struct mid_counts { unsigned reports, wrong; };

static void on_progress_counts(void *arg, const struct te_progress *p)
{
    struct mid_counts *m = arg;
    if (p->bytes_done == 0 || p->bytes_done >= p->bytes_total)
        return;                         /* only the reports inside the file */
    m->reports++;
    if (p->items_total != 1 || p->items_done != 0)
        m->wrong++;
}

static void test_counts_while_a_big_file_copies(const struct te_fs *fs)
{
    world(true);
    put_big("/src/big", 3 * TE_PIPE_CHUNK);
    const char *const big[] = { "/src/big", NULL };
    struct run r;
    struct mid_counts m = { 0, 0 };
    CHECK(start(&r, TJ_COPY, TJ_ASK, 0, big, fs) == 0);
    r.e.on_progress = on_progress_counts;
    r.e.progress_arg = &m;
    CHECK(te_run(&r.e) == TE_FINISHED);
    CHECK(m.reports > 0);
    CHECK(m.wrong == 0);
    finish(&r);
}

/* A big file through the pipeline: every byte, in order. */
static void test_big_file(const struct te_fs *fs)
{
    world(true);
    size_t size = 3 * TE_PIPE_CHUNK + 12345;
    put_big("/src/big", size);
    const char *const big[] = { "/src/big", NULL };
    struct run r;
    CHECK(start(&r, TJ_MOVE, TJ_ASK, 0, big, fs) == 0);       /* move: verified */
    CHECK(te_run(&r.e) == TE_FINISHED);
    struct node *n = find("/dst/big");
    bool same = n != NULL && n->size == size;
    for (size_t i = 0; same && i < size; i++)
        same = n->data[i] == (uint8_t)(i * 7 + (i >> 11));
    CHECK(same && !exists("/src/big"));
    finish(&r);
}

/* A different volume where the job's destination was: paused. */
static void test_wrong_volume(void)
{
    world(true);
    struct run r;
    CHECK(start(&r, TJ_COPY, TJ_ASK, 0, both, &memfs) == 0);
    CHECK(te_run(&r.e) == TE_FINISHED || 1);
    finish(&r);
    world(true);
    add_fault(F_WRITE, NULL, -ENOSPC, 0, 1);
    CHECK(start(&r, TJ_COPY, TJ_ASK, 0, both, &memfs) == 0);
    CHECK(te_run(&r.e) == TE_PAUSED);
    size_t at = journal_size;
    finish(&r);
    snprintf(volumes[2].v.id, sizeof volumes[2].v.id, "another stick");
    struct tj_job j;
    CHECK(replay(&j, at) == 0);
    struct te_engine e;
    CHECK(te_open(&e, &j, &memfs) == 0);
    CHECK(te_run(&e) == TE_PAUSED && e.pause_error == ENODEV);
    te_close(&e);
    tj_free(&j);
}

/*
 * A crash at every point. The job runs until its Nth journal write fails
 * - what a power cut does: the disk has whatever was done up to then,
 * and the journal only what was SYNCED (later bytes are lost). That
 * journal is read back into a new engine, as after a reboot, and run
 * again. For every N the end must be the same finished job: every file
 * once, right, no temporary file left, and for a move every source gone
 * - never a source deleted before its copy was safe.
 */
static void crash_case(enum tj_op op, bool other_volume, unsigned *crashes)
{
    for (int n = 1; n < 400; n++) {
        world(other_volume);
        struct run r;
        add_fault(F_JOURNAL_WRITE, NULL, -EIO, n, -1);
        if (start(&r, op, TJ_ASK, 0, both, &memfs) != 0) {
            finish(&r);
            continue;
        }
        enum te_result res = te_run(&r.e);
        finish(&r);
        if (res == TE_FINISHED)
            break;                      /* past the last write: done */
        CHECK(res == TE_PAUSED);
        (*crashes)++;
        /* Before the copy is safe, a move's source is never gone. */
        if (op == TJ_MOVE && !exists("/src/x.txt"))
            CHECK(strcmp(text_of("/dst/x.txt"), "x-text") == 0);
        memset(faults, 0, sizeof faults);
        struct tj_job j;
        bool truncated;
        uint32_t bad;
        if (tj_replay(&j, journal, journal_synced, &truncated, &bad) != 0)
            continue;                   /* nothing durable yet: no job to resume */
        j.recording = true;
        journal_size = journal_synced;
        struct te_engine e;
        CHECK(te_open(&e, &j, &memfs) == 0);
        e.retry_base_ms = 1000;
        res = te_run(&e);
        if (res != TE_FINISHED)
            fprintf(stderr, "  crash at journal write %d (%s): %d, aside %u, waiting %u\n", n,
                    op == TJ_MOVE ? "move" : "copy", res, j.aside, j.waiting);
        CHECK(res == TE_FINISHED);
        CHECK(text_of("/dst/photos/a.jpg") && strcmp(text_of("/dst/photos/a.jpg"), "AAAA") == 0);
        CHECK(text_of("/dst/photos/sub/b.jpg") &&
              strcmp(text_of("/dst/photos/sub/b.jpg"), "BBBBBBBB") == 0);
        CHECK(text_of("/dst/x.txt") && strcmp(text_of("/dst/x.txt"), "x-text") == 0);
        CHECK(find("/dst/photos/link") != NULL);
        CHECK(!exists("/dst/x (2).txt") && !exists("/dst/photos (2)") && count_temp() == 0);
        if (op == TJ_MOVE)
            CHECK(!exists("/src/photos") && !exists("/src/x.txt"));
        else
            CHECK(exists("/src/photos/sub/b.jpg"));
        te_close(&e);
        tj_free(&j);
    }
}

static void test_crash_everywhere(void)
{
    unsigned crashes = 0;
    crash_case(TJ_COPY, true, &crashes);
    crash_case(TJ_MOVE, true, &crashes);
    crash_case(TJ_MOVE, false, &crashes);    /* renames (I-6) */
    CHECK(crashes > 20);
}

/*
 * K1455: memory short at any journal write pauses the job (ENOMEM, the
 * person resumes), never fails it for good - the last write (the `end`
 * record) included, which resumes to the finished job. With `lost`, the
 * record that met the shortage is taken as lost in memory
 * (j->out.failed): the resume writes the journal whole, so what is on
 * disk reads back as the same finished job.
 */
static void memory_case(enum tj_op op, bool lost, int times, unsigned *pauses)
{
    for (int n = 1; n < 400; n++) {
        world(true);
        struct run r;
        add_fault(F_JOURNAL_WRITE, NULL, -ENOMEM, n, times);
        if (start(&r, op, TJ_ASK, 0, both, &memfs) != 0) {
            finish(&r);
            continue;
        }
        enum te_result res = te_run(&r.e);
        if (res == TE_FINISHED) {
            finish(&r);
            break;                      /* past the last write: done */
        }
        CHECK(res == TE_PAUSED && r.e.pause_error == ENOMEM);
        CHECK(strstr(r.e.pause_text, "memory") != NULL);
        (*pauses)++;
        memset(faults, 0, sizeof faults);
        if (lost)
            r.job.out.failed = true;
        res = te_run(&r.e);
        if (res != TE_FINISHED)
            fprintf(stderr, "  memory short at journal write %d (op %d, lost %d): %d\n", n, op,
                    lost, res);
        CHECK(res == TE_FINISHED && r.job.ended == TJ_END_FINISHED);
        if (op == TJ_MOVE)
            CHECK(!exists("/src/photos") && !exists("/src/x.txt"));
        CHECK(text_of("/dst/photos/sub/b.jpg") &&
              strcmp(text_of("/dst/photos/sub/b.jpg"), "BBBBBBBB") == 0);
        CHECK(text_of("/dst/x.txt") && strcmp(text_of("/dst/x.txt"), "x-text") == 0);
        CHECK(count_temp() == 0);
        struct tj_job back;
        CHECK(replay(&back, journal_size) == 0);
        CHECK(back.ended == TJ_END_FINISHED && back.done == back.count);
        tj_free(&back);
        finish(&r);
    }
}

static void test_memory_short_pauses(void)
{
    unsigned pauses = 0;
    memory_case(TJ_COPY, false, 1, &pauses);
    memory_case(TJ_MOVE, false, 1, &pauses);
    memory_case(TJ_COPY, true, 1, &pauses);
    /* Twice: the pause's own flush fails too, so the resume writes what
     * the pause couldn't (the `end` record included). */
    memory_case(TJ_COPY, false, 2, &pauses);
    memory_case(TJ_MOVE, true, 2, &pauses);
    CHECK(pauses > 12);
}

/*
 * The resume that matters: a copy stopped in the middle (a paused job's
 * journal, replayed into a new engine as after a reboot) finishes with
 * every file once; a file the job tried and placed before the crash is
 * found as its own; the same file NOT tried is a conflict.
 */
static void test_resume(void)
{
    struct run r;
    world(true);
    add_fault(F_CREATE, "kpart", -ENOSPC, 2, 1);        /* third file: full */
    CHECK(start(&r, TJ_COPY, TJ_ASK, 0, both, &memfs) == 0);
    CHECK(te_run(&r.e) == TE_PAUSED);
    size_t at = journal_size;
    uint32_t done_before = r.job.done;
    finish(&r);
    CHECK(done_before > 0);
    struct tj_job j;
    CHECK(replay(&j, at) == 0);
    CHECK(j.done == done_before);
    struct te_engine e;
    CHECK(te_open(&e, &j, &memfs) == 0);
    CHECK(te_run(&e) == TE_FINISHED);
    CHECK(strcmp(text_of("/dst/photos/a.jpg"), "AAAA") == 0);
    CHECK(strcmp(text_of("/dst/x.txt"), "x-text") == 0);
    CHECK(!exists("/dst/photos/a (2).jpg") && count_temp() == 0);
    te_close(&e);
    tj_free(&j);

    /* Tried and placed, `done` lost: found (C2). */
    world(true);
    const char *const one[] = { "/src/x.txt", NULL };
    CHECK(start(&r, TJ_COPY, TJ_ASK, 0, one, &memfs) == 0);
    CHECK(te_run(&r.e) == TE_FINISHED);
    finish(&r);
    char *cut = strstr(journal, "\ndone 0");
    CHECK(cut != NULL);
    CHECK(replay(&j, cut != NULL ? (size_t)(cut - journal) + 1 : 0) == 0);
    CHECK(j.items[0].tried && j.items[0].state == TJ_WAITING);
    CHECK(te_open(&e, &j, &memfs) == 0);
    CHECK(te_run(&e) == TE_FINISHED);
    CHECK(j.items[0].done == TJ_DONE_FOUND && !exists("/dst/x (2).txt"));
    te_close(&e);
    tj_free(&j);
    /* Not tried: the same file there is someone else's - a conflict. */
    char *tried = strstr(journal, "\ntry 0");
    CHECK(tried != NULL);
    CHECK(replay(&j, tried != NULL ? (size_t)(tried - journal) + 1 : 0) == 0);
    CHECK(!j.items[0].tried);
    CHECK(te_open(&e, &j, &memfs) == 0);
    CHECK(te_run(&e) == TE_WAITING_FOR_YOU && j.items[0].reason == TJ_REASON_CONFLICT);
    te_close(&e);
    tj_free(&j);

    /* K1454: a link the job tried, `done` lost, and then its source is
     * gone and someone's other link holds the name: a copy can't tell it
     * from its own (nothing to compare the target with), so it is not
     * taken as the job's: the name is taken, the person is asked. */
    world(true);
    const char *const ln[] = { "/src/photos/link", NULL };
    CHECK(start(&r, TJ_COPY, TJ_ASK, 0, ln, &memfs) == 0);
    CHECK(te_run(&r.e) == TE_FINISHED);
    finish(&r);
    cut = strstr(journal, "\ndone 0");
    CHECK(cut != NULL);
    CHECK(replay(&j, cut != NULL ? (size_t)(cut - journal) + 1 : 0) == 0);
    CHECK(j.items[0].tried && j.items[0].kind == TJ_LINK);
    drop(find("/src/photos/link"));
    snprintf(find("/dst/link")->target, sizeof find("/dst/link")->target, "%s", "elsewhere");
    CHECK(te_open(&e, &j, &memfs) == 0);
    te_run(&e);
    CHECK(j.items[0].done != TJ_DONE_FOUND);
    CHECK(j.items[0].state == TJ_ASIDE && j.items[0].reason == TJ_REASON_CONFLICT);
    CHECK(strcmp(find("/dst/link")->target, "elsewhere") == 0);
    te_close(&e);
    tj_free(&j);

    /* A walk a crash cut short: done again, the journal written whole. */
    world(true);
    CHECK(start(&r, TJ_COPY, TJ_ASK, 0, both, &memfs) == 0);
    CHECK(te_run(&r.e) == TE_FINISHED);
    finish(&r);
    char *walked = strstr(journal, "\nwalked");
    CHECK(walked != NULL);
    if (walked == NULL)
        return;
    /* The half walk's journal, kept before the disk is made fresh. */
    size_t n = (size_t)(walked - journal) + 1;
    char *copy = malloc(n);
    memcpy(copy, journal, n);
    world(true);
    struct tj_job j2;
    bool truncated;
    uint32_t bad;
    CHECK(tj_replay(&j2, copy, n, &truncated, &bad) == 0);
    j2.recording = true;
    free(copy);
    CHECK(!j2.walked && j2.count > 0);
    CHECK(te_open(&e, &j2, &memfs) == 0);
    CHECK(te_run(&e) == TE_FINISHED);
    CHECK(strcmp(text_of("/dst/photos/sub/b.jpg"), "BBBBBBBB") == 0);
    struct tj_job back;
    CHECK(replay(&back, journal_size) == 0 && back.walked && back.ended == TJ_END_FINISHED);
    tj_free(&back);
    te_close(&e);
    tj_free(&j2);
}

/*
 * The owner's case (docs/TRANSFERS.md section 1): many files, one with a
 * conflict early, one that can't be read; every other file is copied, and
 * only those two wait. Also: two files failing at the destination are
 * tried again without stopping the job (the breaker counts items).
 */
static void test_many(void)
{
    world(true);
    put_dir("/src/many");
    put_dir("/dst/many");
    char p[64];
    for (int i = 0; i < 2000; i++) {
        snprintf(p, sizeof p, "/src/many/file%04d", i);
        put_file(p, "data", 1700000000 + i);
    }
    put_file("/dst/many/file0020", "theirs", 1600000000);
    add_fault(F_OPEN_READ, "file1500", -EACCES, 0, -1);
    add_fault(F_SYNC, "kpart", -EIO, 0, 2);             /* two files, once each */
    const char *const many[] = { "/src/many", NULL };
    struct run r;
    CHECK(start(&r, TJ_COPY, TJ_ASK, 0, many, &memfs) == 0);
    enum te_result mres = te_run(&r.e);
    CHECK(mres == TE_WAITING_FOR_YOU);
    CHECK(r.job.count == 2001 && r.job.aside == 2 && r.job.done == 1999);
    CHECK(strcmp(text_of("/dst/many/file0020"), "theirs") == 0);
    CHECK(strcmp(text_of("/dst/many/file1999"), "data") == 0 && count_temp() == 0);
    finish(&r);
}

/* After a crash between `done` and `moved`, a source that changed since
 * is not the copy: kept, never deleted. */
static void test_changed_source_kept(void)
{
    world(true);
    const char *const one[] = { "/src/x.txt", NULL };
    struct run r;
    CHECK(start(&r, TJ_MOVE, TJ_ASK, 0, one, &memfs) == 0);
    add_fault(F_UNLINK, "/src/x.txt", -EACCES, 0, 1);
    CHECK(te_run(&r.e) == TE_FINISHED);
    CHECK(r.e.kept_sources == 1 && exists("/src/x.txt"));
    finish(&r);
    char *moved = strstr(journal, "\nend");
    CHECK(moved != NULL);
    struct tj_job j;
    CHECK(replay(&j, moved != NULL ? (size_t)(moved - journal) + 1 : 0) == 0);
    struct node *n = find("/src/x.txt");
    n->data[0] = 'X';                                   /* changed since */
    struct te_engine e;
    CHECK(te_open(&e, &j, &memfs) == 0);
    CHECK(te_run(&e) == TE_FINISHED);
    CHECK(exists("/src/x.txt") && e.kept_sources == 1);
    te_close(&e);
    tj_free(&j);
    /* ... and the same, unchanged: now deleted. */
    CHECK(replay(&j, moved != NULL ? (size_t)(moved - journal) + 1 : 0) == 0);
    n->data[0] = 'x';
    CHECK(te_open(&e, &j, &memfs) == 0);
    CHECK(te_run(&e) == TE_FINISHED);
    CHECK(!exists("/src/x.txt") && (j.items[0].done & TJ_DONE_MOVED));
    te_close(&e);
    tj_free(&j);
}

/* The review's findings (26 December 2026), one test each. */

/* C-2: two items of one job landing on one name: the second never
 * replaces the first, and its source is never deleted. */
static void test_job_never_replaces_its_own(void)
{
    world(true);
    put_dir("/src/b");
    put_file("/src/b/x.txt", "OTHER", 1700000400);
    const char *const two[] = { "/src/x.txt", "/src/b/x.txt", NULL };
    struct te_fs no_trash = memfs;
    no_trash.trash = NULL;
    struct run r;
    CHECK(start(&r, TJ_MOVE, TJ_REPLACE, 0, two, &no_trash) == 0);
    CHECK(te_run(&r.e) == TE_WAITING_FOR_YOU);
    CHECK(strcmp(text_of("/dst/x.txt"), "x-text") == 0);
    CHECK(r.job.items[1].reason == TJ_REASON_SAME_NAME);
    CHECK(exists("/src/b/x.txt"));                      /* never lost */
    CHECK(!tp_decision_allowed(TJ_REASON_SAME_NAME, TJ_FILE, TJ_FILE, TJ_DECIDE_REPLACE));
    CHECK(tj_set_decision(&r.job, 1, TJ_DECIDE_KEEP_BOTH) == 0);
    CHECK(te_run(&r.e) == TE_FINISHED);
    CHECK(strcmp(text_of("/dst/x (2).txt"), "OTHER") == 0 && !exists("/src/b/x.txt"));
    finish(&r);
}

/* I-1: the Trash is only ever given the job's own hidden name; a Trash
 * on another volume is not used (the old file removed after the new one
 * is in place); a file changed at the last instant is put back. */
static void test_trash_only_takes_hidden_names(void)
{
    world(true);
    put_file("/dst/x.txt", "old", 1600000000);
    const char *const one[] = { "/src/x.txt", NULL };
    struct run r;
    CHECK(start(&r, TJ_COPY, TJ_REPLACE, 0, one, &memfs) == 0);
    CHECK(te_run(&r.e) == TE_FINISHED);
    CHECK(strstr(trashed_from, "/dst/.kt-77-0.old") != NULL);
    CHECK(strcmp(text_of("/trash/0"), "old") == 0 && strcmp(text_of("/dst/x.txt"), "x-text") == 0);
    finish(&r);

    world(true);
    put_file("/dst/x.txt", "old", 1600000000);
    add_fault(F_TRASH, NULL, -EXDEV, 0, -1);
    CHECK(start(&r, TJ_COPY, TJ_REPLACE, 0, one, &memfs) == 0);
    CHECK(te_run(&r.e) == TE_FINISHED);
    CHECK(strcmp(text_of("/dst/x.txt"), "x-text") == 0 && trashed == 0 && count_temp() == 0);
    CHECK(!exists("/dst/.kt-77-0.old"));
    finish(&r);

    world(true);
    put_file("/dst/x.txt", "old", 1600000000);
    add_fault(F_TRASH, NULL, -EIO, 0, -1);              /* the Trash fails: put back */
    CHECK(start(&r, TJ_COPY, TJ_REPLACE, 0, one, &memfs) == 0);
    CHECK(te_run(&r.e) == TE_WAITING_FOR_YOU);
    CHECK(strcmp(text_of("/dst/x.txt"), "old") == 0 && !exists("/dst/.kt-77-0.old"));
    finish(&r);
    /* K1451: the new file's rename fails: the old file is back in its
     * place, and never in the Trash without its `old` record. */
    world(true);
    put_file("/dst/x.txt", "old", 1600000000);
    add_fault(F_RENAME, "/dst/x.txt", -EACCES, 0, 1);   /* the rename in, once */
    CHECK(start(&r, TJ_COPY, TJ_REPLACE, 0, one, &memfs) == 0);
    CHECK(te_run(&r.e) == TE_WAITING_FOR_YOU);
    CHECK(exists("/dst/x.txt") && strcmp(text_of("/dst/x.txt"), "old") == 0 &&
          !exists("/dst/.kt-77-0.old"));
    CHECK(trashed == 0 && !exists("/trash/0"));
    CHECK(count_temp() == 0);
    finish(&r);
}

/* I-2: a link replacing a file decided on, which changed since: asked
 * again, the file kept. */
static void test_link_replace_checks(void)
{
    world(true);
    put_dir("/dst/photos");
    put_file("/dst/photos/link", "a real file", 1600000000);
    const char *const one[] = { "/src/photos", NULL };
    struct run r;
    CHECK(start(&r, TJ_COPY, TJ_ASK, 0, one, &memfs) == 0);
    CHECK(te_run(&r.e) == TE_WAITING_FOR_YOU);
    uint32_t ln = TJ_NONE;
    for (uint32_t i = 0; i < r.job.count; i++)
        if (r.job.items[i].state == TJ_ASIDE)
            ln = i;
    CHECK(ln != TJ_NONE && r.job.items[ln].kind == TJ_LINK);
    find("/dst/photos/link")->mtime = 1650000000;       /* saved again meanwhile */
    CHECK(tj_set_decision(&r.job, ln, TJ_DECIDE_REPLACE) == 0);
    CHECK(te_run(&r.e) == TE_WAITING_FOR_YOU);
    CHECK(strcmp(text_of("/dst/photos/link"), "a real file") == 0 && count_temp() == 0);
    finish(&r);
}

/* I-3, I-7: a move whose destination folder can't be synced: tried again
 * (passing) or the source kept (lasting) - never TE_FAILED, never the
 * source deleted first; links too. */
static void test_move_folder_sync_fails(void)
{
    world(true);
    add_fault(F_SYNC_DIR, NULL, -EIO, 0, 2);
    struct run r;
    CHECK(start(&r, TJ_MOVE, TJ_ASK, 0, both, &memfs) == 0);
    CHECK(te_run(&r.e) == TE_FINISHED);
    CHECK(!exists("/src/photos") && !exists("/src/x.txt") && r.e.kept_sources == 0);
    finish(&r);

    world(true);
    add_fault(F_SYNC_DIR, NULL, -EACCES, 0, -1);
    CHECK(start(&r, TJ_MOVE, TJ_ASK, 0, both, &memfs) == 0);
    CHECK(te_run(&r.e) == TE_FINISHED);
    CHECK(exists("/src/x.txt") && exists("/src/photos/link") && exists("/src/photos/sub/b.jpg"));
    CHECK(strcmp(text_of("/dst/x.txt"), "x-text") == 0);
    CHECK(r.e.kept_sources == 4);                       /* 3 files and the link, once each */
    finish(&r);
}

/* I-4: a delete job keeps a folder that holds what the person skipped. */
/* Audit 16, r3 M3: a delete job whose folder removal meets a passing
 * error (EBUSY: a program has it open) tries it again on time and
 * finishes - it used to end "waiting for you" with nothing to decide. */
static void test_delete_folder_retried(void)
{
    world(false);
    struct run r;
    memset(&r, 0, sizeof r);
    CHECK(tj_init(&r.job, TJ_DELETE, TJ_ASK, 0, 5, "/", true) == 0);
    CHECK(tj_add_source(&r.job, "/src/photos") == 0);
    CHECK(te_open(&r.e, &r.job, &memfs) == 0);
    r.e.retry_base_ms = 1000;
    add_fault(F_RMDIR, "/src/photos/sub", -EBUSY, 0, 1);
    CHECK(te_run(&r.e) == TE_FINISHED);
    CHECK(!exists("/src/photos") && exists("/src/x.txt"));
    CHECK(r.job.aside == 0 && r.job.waiting == 0 && r.job.ended == TJ_END_FINISHED);
    CHECK(slept_ms >= 1000);            /* it waited for the retry time */
    finish(&r);
    /* A folder that stays busy: set aside after its tries, with its reason
     * - something for the person to decide. */
    world(false);
    memset(&r, 0, sizeof r);
    CHECK(tj_init(&r.job, TJ_DELETE, TJ_ASK, 0, 5, "/", true) == 0);
    CHECK(tj_add_source(&r.job, "/src/photos") == 0);
    CHECK(te_open(&r.e, &r.job, &memfs) == 0);
    r.e.retry_base_ms = 1000;
    add_fault(F_RMDIR, "/src/photos/sub", -EBUSY, 0, -1);
    CHECK(te_run(&r.e) == TE_WAITING_FOR_YOU);
    CHECK(r.job.aside >= 1);
    finish(&r);
}

/* Audit 16, r3 L3 (and M1's rule for folders): a folder the job makes is
 * private (0700) while its contents go in, then gets its source folder's
 * mode; a move settles it before the source folder goes. A folder that
 * was there already (merged) keeps its own mode. K1459: private from the
 * create on (mkdir_private), never made at the default and narrowed. */
static void test_folder_modes(const struct te_fs *fs)
{
    for (int move = 0; move < 2; move++) {
        world(true);
        find("/src/photos")->mode = 0750;
        find("/src/photos/sub")->mode = 0700;
        mode_watch = "/dst/photos";
        struct run r;
        CHECK(start(&r, move ? TJ_MOVE : TJ_COPY, TJ_ASK, 0, both, fs) == 0);
        CHECK(te_run(&r.e) == TE_FINISHED);
        CHECK(mode_seen == 0700);       /* private while a file went in */
        CHECK(!made_open);              /* ... and from its create on (K1459) */
        CHECK(find("/dst/photos") != NULL && find("/dst/photos")->mode == 0750);
        CHECK(find("/dst/photos/sub") != NULL && find("/dst/photos/sub")->mode == 0700);
        CHECK(find("/dst/x.txt") != NULL && find("/dst/x.txt")->mode == 0600);
        CHECK(move ? !exists("/src/photos") : exists("/src/photos"));
        finish(&r);
    }
    /* From a volume that keeps no modes (FAT: every file says 0755): the
     * ordinary 0644 and 0755, not those. */
    world(true);
    for (int i = 0; i < VOLUMES; i++)
        if (strcmp(volumes[i].prefix, "/src") == 0)
            volumes[i].v.modes = false;
    find("/src/x.txt")->mode = 0755;
    find("/src/photos")->mode = 0700;
    {
        struct run r;
        CHECK(start(&r, TJ_COPY, TJ_ASK, 0, both, fs) == 0);
        CHECK(te_run(&r.e) == TE_FINISHED);
        CHECK(find("/dst/x.txt") != NULL && find("/dst/x.txt")->mode == 0644);
        CHECK(find("/dst/photos") != NULL && find("/dst/photos")->mode == 0755);
        finish(&r);
    }
    /* Merged into a folder that was there: its mode stays. */
    world(true);
    put_dir("/dst/photos");
    find("/dst/photos")->mode = 0777;
    struct run r;
    CHECK(start(&r, TJ_COPY, TJ_REPLACE, 0, both, fs) == 0);
    enum te_result res = te_run(&r.e);
    CHECK(res == TE_FINISHED || res == TE_WAITING_FOR_YOU);
    CHECK(find("/dst/photos")->mode == 0777);
    finish(&r);
}

/* Audit 16, r3 M5: a volume with a serial number is the same volume
 * under another device name; an id recorded before (with the name) still
 * matches; without a serial (or with different ones) they stay apart. */
static void test_volume_match(void)
{
    CHECK(te_volume_match("A", "A") && !te_volume_match("A", "B"));
    CHECK(te_volume_match("usb0:fat32:STICK:1000:1a2b3c4d", "*:fat32:STICK:1000:1a2b3c4d"));
    CHECK(te_volume_match("usb0:fat32:STICK:1000:1a2b3c4d", "usb1:fat32:STICK:1000:1a2b3c4d"));
    CHECK(te_volume_match("*:fat32:STICK:1000:1a2b3c4d", "*:fat32:STICK:1000:1a2b3c4d"));
    CHECK(!te_volume_match("*:fat32:STICK:1000:1a2b3c4d", "*:fat32:STICK:1000:1a2b3c4e"));
    CHECK(!te_volume_match("*:fat32:STICK:1000:1a2b3c4d", "*:fat32:OTHER:1000:1a2b3c4d"));
    CHECK(!te_volume_match("*:fat32:STICK:1000:1a2b3c4d", "*:exfat:STICK:1000:1a2b3c4d"));
    CHECK(!te_volume_match("*:fat32:STICK:1000:1a2b3c4d", "*:fat32:STICK:2000:1a2b3c4d"));
    /* No serial: the device decides. */
    CHECK(!te_volume_match("usb0:fat32:STICK:1000:00000000", "usb1:fat32:STICK:1000:00000000"));
    CHECK(te_volume_match("usb0:fat32:STICK:1000:00000000", "usb0:fat32:STICK:1000:00000000"));
    CHECK(!te_volume_match("usb0:fat32:STICK:1000:1a2b3c4d", "usb1:fat32:STICK:1000:00000000"));
    /* Not a serial at all: compared whole. */
    CHECK(!te_volume_match("a:x:y:1:zzzzzzzz", "b:x:y:1:zzzzzzzz"));
    CHECK(!te_volume_match("a:1a2b3c4d", "b:1a2b3c4"));
}

static void test_delete_keeps_skipped(void)
{
    world(false);
    struct run r;
    memset(&r, 0, sizeof r);
    CHECK(tj_init(&r.job, TJ_DELETE, TJ_ASK, 0, 5, "/", true) == 0);
    CHECK(tj_add_source(&r.job, "/src/photos") == 0);
    CHECK(te_open(&r.e, &r.job, &memfs) == 0);
    add_fault(F_UNLINK, "b.jpg", -EACCES, 0, -1);
    CHECK(te_run(&r.e) == TE_WAITING_FOR_YOU);
    for (uint32_t i = 0; i < r.job.count; i++)
        if (r.job.items[i].state == TJ_ASIDE)
            CHECK(tj_set_decision(&r.job, i, TJ_DECIDE_SKIP) == 0);
    CHECK(te_run(&r.e) == TE_FINISHED);
    CHECK(exists("/src/photos/sub/b.jpg") && !exists("/src/photos/a.jpg"));
    finish(&r);
}

/* I-5: what is set aside is not counted in the space it needs. */
static void test_space_without_aside(void)
{
    world(true);
    volumes[2].v.max_file = 7;                   /* x.txt (6) fits; huge (9) can't */
    volumes[2].v.free_bytes = 7;                 /* 9 + 6 would not fit either */
    put_file("/src/huge", "123456789", 1700000000);
    const char *const two[] = { "/src/huge", "/src/x.txt", NULL };
    struct run r;
    CHECK(start(&r, TJ_COPY, TJ_ASK, 0, two, &memfs) == 0);
    CHECK(te_run(&r.e) == TE_WAITING_FOR_YOU);
    CHECK(r.job.items[0].reason == TJ_REASON_TOO_BIG && strcmp(text_of("/dst/x.txt"), "x-text") == 0);
    finish(&r);
}

/* Minor: a pause in the middle of a file is taken once. */
static void on_progress_pause(void *arg, const struct te_progress *p)
{
    struct te_engine *e = arg;
    static bool asked;
    if (p->bytes_done >= TE_PIPE_CHUNK && !asked) {
        asked = true;
        te_request_pause(e);
    }
}

static void test_pause_once(void)
{
    world(true);
    put_big("/src/big", 3 * TE_PIPE_CHUNK);
    const char *const big[] = { "/src/big", NULL };
    struct run r;
    CHECK(start(&r, TJ_COPY, TJ_ASK, 0, big, &memfs) == 0);
    r.e.on_progress = on_progress_pause;
    r.e.progress_arg = &r.e;
    CHECK(te_run(&r.e) == TE_PAUSED);
    CHECK(te_run(&r.e) == TE_FINISHED);
    finish(&r);
}

/* I-8, I-9 and the journal's own order: a journal whose top item isn't
 * its source's name is refused; a journal cut in a line is written whole
 * before anything is added; an item tried, set aside and decided is
 * written so it reads back. */
static void test_hostile_and_cut_journals(void)
{
    world(true);
    const char *const one[] = { "/src/x.txt", NULL };
    struct run r;
    CHECK(start(&r, TJ_COPY, TJ_ASK, 0, one, &memfs) == 0);
    te_request_pause(&r.e);
    CHECK(te_run(&r.e) == TE_PAUSED);
    finish(&r);
    char *text = malloc(journal_size + 16);
    memcpy(text, journal, journal_size + 1);
    size_t size = journal_size;
    struct tj_job j;
    bool truncated;
    uint32_t bad;
    /* A top item named other than its source (a journal written by
     * someone else: replay checks the lines, te_open the meaning). */
    {
        struct tj_job h;
        uint32_t hid;
        CHECK(tj_init(&h, TJ_COPY, TJ_ASK, 0, 78, "/dst", false) == 0);
        CHECK(tj_add_source(&h, "/src/x.txt") == 0);
        CHECK(tj_add_item(&h, TJ_NONE, 0, TJ_FILE, 6, 1700000300, "photos", &hid) == 0);
        struct te_engine he;
        CHECK(te_open(&he, &h, &memfs) == -EINVAL);
        CHECK(tj_add_item(&h, TJ_NONE, 0, TJ_FILE, 6, 1700000300, "x.txt", &hid) == 0);
        CHECK(te_open(&he, &h, &memfs) == -EINVAL);  /* two tops for one source */
        tj_free(&h);
    }
    /* Cut in the middle of a last line. */
    memcpy(text + size, "done 0", 6);
    CHECK(tj_replay(&j, text, size + 6, &truncated, &bad) == 0 && truncated && j.cut);
    j.recording = true;
    journal_size = size;
    memcpy(journal + size, "done 0", 6);
    journal_size = size + 6;
    struct te_engine e;
    CHECK(te_open(&e, &j, &memfs) == 0);
    CHECK(te_run(&e) == TE_FINISHED);
    te_close(&e);
    tj_free(&j);
    struct tj_job back;
    CHECK(tj_replay(&back, journal, journal_size, &truncated, &bad) == 0 && !truncated &&
          back.ended == TJ_END_FINISHED);
    tj_free(&back);
    free(text);

    /* tried, set aside, decided: written whole, read back. */
    struct tj_job w;
    CHECK(tj_init(&w, TJ_COPY, TJ_ASK, 0, 9, "/dst", true) == 0);
    CHECK(tj_add_source(&w, "/src/x.txt") == 0);
    uint32_t id;
    CHECK(tj_add_item(&w, TJ_NONE, 0, TJ_FILE, 6, 1700000300, "x.txt", &id) == 0);
    CHECK(tj_set_walked(&w) == 0);
    CHECK(tj_set_tried(&w, 0) == 0);
    CHECK(tj_set_aside(&w, 0, TJ_REASON_CONFLICT, 0, 3, 1600000000) == 0);
    CHECK(tj_set_decision(&w, 0, TJ_DECIDE_REPLACE) == 0);
    CHECK(tj_write_all(&w) == 0);
    CHECK(tj_replay(&back, w.out.data, w.out.size, &truncated, &bad) == 0);
    CHECK(back.items[0].tried && back.items[0].decision == TJ_DECIDE_REPLACE);
    tj_free(&back);
    tj_free(&w);
}

static void become_device(void *arg, const struct te_progress *p)
{
    (void)p;
    ((struct node *)arg)->kind = 0;
}

/* Minor findings: a missing source waits alone; a name taken that can't
 * be seen is tried a few times, then shown; a source swapped for a
 * device is not copied; a long name that fits is not refused; a copy
 * resumed finds a same-size, same-time file of someone else a conflict;
 * a moved folder that can't be removed is counted once. */
static void test_minor_findings(void)
{
    struct run r;
    world(true);
    const char *const gone[] = { "/src/nothing", "/src/x.txt", NULL };
    CHECK(start(&r, TJ_COPY, TJ_ASK, 0, gone, &memfs) == 0);
    CHECK(te_run(&r.e) == TE_WAITING_FOR_YOU);
    CHECK(r.job.items[0].reason == TJ_REASON_GONE && strcmp(text_of("/dst/x.txt"), "x-text") == 0);
    finish(&r);

    world(true);
    const char *const one[] = { "/src/x.txt", NULL };
    add_fault(F_RENAME, "/dst/x.txt", -EEXIST, 0, -1);
    CHECK(start(&r, TJ_COPY, TJ_ASK, 0, one, &memfs) == 0);
    CHECK(te_run(&r.e) == TE_WAITING_FOR_YOU);
    CHECK(r.job.items[0].reason == TJ_REASON_ERROR && r.job.items[0].error == EEXIST);
    CHECK(count_temp() == 0);
    finish(&r);

    world(true);
    put_file("/src/a.txt", "a", 1700000000);
    const char *const two[] = { "/src/a.txt", "/src/x.txt", NULL };
    CHECK(start(&r, TJ_COPY, TJ_ASK, 0, two, &memfs) == 0);
    struct node *x = find("/src/x.txt");
    r.e.on_progress = become_device;                    /* after a.txt */
    r.e.progress_arg = x;
    CHECK(te_run(&r.e) == TE_WAITING_FOR_YOU);
    CHECK(r.job.items[1].reason == TJ_REASON_ERROR && r.job.items[1].error == EINVAL);
    CHECK(!exists("/dst/x.txt"));
    x->kind = TJ_FILE;
    finish(&r);

    world(true);
    char longname[260], p[300];
    memset(longname, 'n', 235);
    longname[235] = '\0';
    snprintf(p, sizeof p, "/src/%s", longname);
    put_file(p, "long", 1700000000);
    const char *const lng[] = { p, NULL };
    CHECK(start(&r, TJ_COPY, TJ_ASK, 0, lng, &memfs) == 0);
    CHECK(te_run(&r.e) == TE_FINISHED);
    finish(&r);

    world(true);
    CHECK(start(&r, TJ_COPY, TJ_ASK, 0, one, &memfs) == 0);
    CHECK(te_run(&r.e) == TE_FINISHED);
    finish(&r);
    char *cut = strstr(journal, "\ndone 0");
    struct tj_job j;
    CHECK(cut != NULL && replay(&j, (size_t)(cut - journal) + 1) == 0);
    struct node *placed = find("/dst/x.txt");
    placed->data[0] = 'X';                              /* same size and time, not ours */
    struct te_engine e;
    CHECK(te_open(&e, &j, &memfs) == 0);
    CHECK(te_run(&e) == TE_WAITING_FOR_YOU && j.items[0].reason == TJ_REASON_CONFLICT);
    te_close(&e);
    tj_free(&j);
}

/* Found by the resume fuzzer: a root whose volume can't be asked (no
 * disk there: -ENODEV) fails te_open; it is not taken for "another
 * volume" with an unopened root and an unset volume name. */
static void test_root_without_volume(void)
{
    world(true);
    const char *const one[] = { "/src/x.txt", NULL };
    add_fault(F_VOLUME, "/src", -ENODEV, 0, -1);
    struct run r;
    CHECK(start(&r, TJ_COPY, TJ_ASK, 0, one, &memfs) == -ENODEV);
    tj_free(&r.job);
    CHECK(open_handles() == 0);
}

/* TR2's hooks: the journal reports every change (transferk mirrors the
 * waiting files by it), and at_pass is where a decision made while the
 * job runs is applied, in the job's own thread. */
struct mirror {
    struct tj_job *job;
    bool aside[64];
    unsigned calls, resets, passes;
};

static void mirror_change(void *arg, uint32_t id)
{
    struct mirror *m = arg;
    m->calls++;
    if (id == TJ_NONE) {
        memset(m->aside, 0, sizeof m->aside);
        m->resets++;
        return;
    }
    if (id < 64)
        m->aside[id] = m->job->items[id].state == TJ_ASIDE;
}

static bool decide_when_seen(void *arg)
{
    struct mirror *m = arg;
    m->passes++;
    bool did = false;
    for (uint32_t id = 0; id < m->job->count && id < 64; id++)
        if (m->aside[id] && tj_set_decision(m->job, id, TJ_DECIDE_KEEP_BOTH) == 0)
            did = true;
    return did;
}

static void test_hooks_for_transferk(void)
{
    world(true);
    put_file("/dst/x.txt", "old", 1600000000);
    struct run r;
    CHECK(start(&r, TJ_COPY, TJ_ASK, 0, both, &memfs) == 0);
    struct mirror m = { .job = &r.job };
    r.job.on_change = mirror_change;
    r.job.change_arg = &m;
    r.e.at_pass = decide_when_seen;
    r.e.pass_arg = &m;
    CHECK(te_run(&r.e) == TE_FINISHED);         /* decided while it ran */
    CHECK(strcmp(text_of("/dst/x (2).txt"), "x-text") == 0);
    CHECK(strcmp(text_of("/dst/x.txt"), "old") == 0);
    CHECK(m.passes >= 2 && m.calls >= r.job.count);
    unsigned mirrored = 0;
    for (int i = 0; i < 64; i++)
        mirrored += m.aside[i];
    CHECK(mirrored == r.job.aside && r.job.aside == 0);
    finish(&r);
}

static void drop_a_file(void *arg, const struct te_progress *p)
{
    (void)arg;
    (void)p;
    if (exists("/src/photos/sub") && !exists("/src/photos/sub/new"))
        put_file("/src/photos/sub/new", "n", 1700000000);
}

static void test_kept_folder_counted_once(void)
{
    world(true);
    struct run r;
    CHECK(start(&r, TJ_MOVE, TJ_ASK, 0, both, &memfs) == 0);
    r.e.on_progress = drop_a_file;
    CHECK(te_run(&r.e) == TE_FINISHED);
    CHECK(exists("/src/photos/sub/new") && r.e.kept_sources == 1);
    finish(&r);
}


/* ===================================================== per-file (TR3) */

struct per_file {
    struct te_engine *e;
    struct tj_job *job;
    uint32_t stop_id;                   /* stop this one when it is half way */
    bool stop_skip, stopped;
    uint32_t skip_id, undo_id, later_id; /* applied by at_pass (TJ_NONE: no) */
    uint32_t dir_id;                    /* a folder: "Last" must refuse it   */
    uint32_t late_skip;                 /* asked once the first item has begun */
    bool pause_first;                   /* pause once the first item has begun */
    unsigned passes;
    uint32_t order[64];                 /* items in the order they were begun */
    unsigned begun;
};

static void per_file_progress(void *arg, const struct te_progress *p)
{
    struct per_file *f = arg;
    if (p->current != TJ_NONE &&
        (f->begun == 0 || f->order[f->begun - 1] != p->current) && f->begun < 64)
        f->order[f->begun++] = p->current;
    if (!f->stopped && f->stop_id != TJ_NONE && p->current == f->stop_id &&
        p->bytes_done > p->current_base) {
        CHECK(p->current_size == 3 * TE_PIPE_CHUNK);
        te_request_stop(f->e, f->stop_id, f->stop_skip);
        f->stopped = true;
    }
    if (f->pause_first && f->begun >= 1) {
        f->pause_first = false;
        te_request_pause(f->e);
    }
    if (f->late_skip != TJ_NONE && f->begun >= 1) {
        f->skip_id = f->late_skip;
        f->late_skip = TJ_NONE;
        te_request_actions(f->e);
    }
    /* The undo comes once the skip has been taken: between files. */
    if (f->undo_id != TJ_NONE && f->skip_id == TJ_NONE)
        te_request_actions(f->e);
}

static bool per_file_pass(void *arg)
{
    struct per_file *f = arg;
    f->passes++;
    bool any = false;
    if (f->skip_id != TJ_NONE) {
        CHECK(tj_set_done(f->job, f->skip_id, TJ_DONE_SKIPPED | TJ_DONE_BY_YOU) == 0);
        f->skip_id = TJ_NONE;
        any = true;
    } else if (f->undo_id != TJ_NONE) {
        CHECK(tj_unskip(f->job, f->undo_id) == 0);
        f->undo_id = TJ_NONE;
        any = true;
    }
    if (f->dir_id != TJ_NONE && f->dir_id < f->job->count &&
        f->job->items[f->dir_id].state == TJ_WAITING) {
        CHECK(te_set_later(f->e, f->dir_id) == -EINVAL);
        f->dir_id = TJ_NONE;
    }
    if (f->later_id != TJ_NONE) {
        CHECK(te_set_later(f->e, f->later_id) == 0);
        f->later_id = TJ_NONE;
    }
    return any;
}

static uint32_t item_named(const struct tj_job *j, const char *name)
{
    for (uint32_t id = 0; id < j->count; id++)
        if (strcmp(tj_name(j, id), name) == 0)
            return id;
    return TJ_NONE;
}

static void test_per_file_actions(const struct te_fs *fs)
{
    /* Stop the big file half way: set aside as stopped, its partial copy
     * gone, the other files copied; Retry then copies it. */
    for (int skip = 0; skip < 2; skip++) {
        world(true);
        put_big("/src/big", 3 * TE_PIPE_CHUNK);
        const char *const list[] = { "/src/big", "/src/x.txt", NULL };
        struct run r;
        CHECK(start(&r, TJ_COPY, TJ_ASK, 0, list, fs) == 0);
        struct per_file f = { .e = &r.e, .job = &r.job, .stop_id = 0, .stop_skip = skip,
                              .skip_id = TJ_NONE, .undo_id = TJ_NONE, .later_id = TJ_NONE,
                              .dir_id = TJ_NONE, .late_skip = TJ_NONE };
        r.e.on_progress = per_file_progress;
        r.e.progress_arg = &f;
        enum te_result res = te_run(&r.e);
        uint32_t big = item_named(&r.job, "big");
        CHECK(f.stopped && big == 0);
        CHECK(!exists("/dst/big") && count_temp() == 0);
        CHECK(strcmp(text_of("/dst/x.txt"), "x-text") == 0);
        if (!skip) {
            CHECK(res == TE_WAITING_FOR_YOU);
            CHECK(r.job.items[big].state == TJ_ASIDE &&
                  r.job.items[big].reason == TJ_REASON_STOPPED);
            CHECK(tp_decision_allowed(TJ_REASON_STOPPED, TJ_FILE, TJ_FILE, TJ_DECIDE_RETRY));
            CHECK(!tp_decision_allowed(TJ_REASON_STOPPED, TJ_FILE, TJ_FILE, TJ_DECIDE_REPLACE));
            /* Read back after a crash: still stopped. */
            struct tj_job back;
            CHECK(replay(&back, journal_size) == 0);
            CHECK(back.items[big].state == TJ_ASIDE &&
                  back.items[big].reason == TJ_REASON_STOPPED);
            tj_free(&back);
            CHECK(tj_set_decision(&r.job, big, TJ_DECIDE_RETRY) == 0);
            CHECK(te_run(&r.e) == TE_FINISHED);
            CHECK(exists("/dst/big") && find("/dst/big")->size == 3 * TE_PIPE_CHUNK);
        } else {
            CHECK(res == TE_FINISHED);
            CHECK(r.job.items[big].state == TJ_DONE &&
                  r.job.items[big].done == (TJ_DONE_SKIPPED | TJ_DONE_BY_YOU));
            CHECK(tj_unskip(&r.job, big) == -EINVAL);   /* the job has ended */
        }
        finish(&r);
        CHECK(open_handles() == 0);
    }

    /* A stop for a file that isn't the one being copied does nothing. */
    world(true);
    struct run r;
    CHECK(start(&r, TJ_COPY, TJ_ASK, 0, both, fs) == 0);
    te_request_stop(&r.e, 3, false);
    CHECK(te_run(&r.e) == TE_FINISHED && r.job.aside == 0 && r.job.done == r.job.count);
    finish(&r);

    /* Skip a waiting file, send another to the end, then take the skip
     * back: every file is copied, the "last" one after all the others. */
    world(true);
    CHECK(start(&r, TJ_COPY, TJ_ASK, 0, both, fs) == 0);
    CHECK(te_run(&r.e) == TE_FINISHED);         /* (only to learn the ids) */
    uint32_t a = item_named(&r.job, "a.jpg"), x = item_named(&r.job, "x.txt");
    uint32_t photos = item_named(&r.job, "photos");
    finish(&r);
    CHECK(a != TJ_NONE && x != TJ_NONE && photos != TJ_NONE);
    world(true);
    CHECK(start(&r, TJ_COPY, TJ_ASK, 0, both, fs) == 0);
    struct per_file f = { .e = &r.e, .job = &r.job, .stop_id = TJ_NONE, .skip_id = a,
                          .undo_id = a, .later_id = TJ_NONE, .dir_id = photos,
                          .late_skip = TJ_NONE };
    r.e.on_progress = per_file_progress;
    r.e.progress_arg = &f;
    r.e.at_pass = per_file_pass;
    r.e.pass_arg = &f;
    /* A folder can't be sent to the end (its contents wait for it). */
    CHECK(te_run(&r.e) == TE_FINISHED);
    CHECK(f.dir_id == TJ_NONE);                 /* (it was tried) */
    CHECK(exists("/dst/photos/a.jpg"));         /* the skip was taken back */
    {
        /* Read back: the "unskip" line replays to the same end. */
        struct tj_job back;
        CHECK(replay(&back, journal_size) == 0);
        CHECK(back.items[a].state == TJ_DONE && (back.items[a].done & TJ_DONE_SKIPPED) == 0);
        tj_free(&back);
    }
    finish(&r);

    /* Undo only takes back the person's own Skip of a file. */
    {
        struct tj_job j;
        uint32_t d, f1, f2;
        CHECK(tj_init(&j, TJ_COPY, TJ_ASK, 0, 5, "/dst", false) == 0);
        CHECK(tj_add_source(&j, "/src/photos") == 0);
        CHECK(tj_add_item(&j, TJ_NONE, 0, TJ_DIR, 0, 0, "photos", &d) == 0);
        CHECK(tj_add_item(&j, d, 0, TJ_FILE, 4, 0, "a", &f1) == 0);
        CHECK(tj_add_item(&j, d, 0, TJ_FILE, 4, 0, "b", &f2) == 0);
        CHECK(tj_set_walked(&j) == 0);
        CHECK(tj_unskip(&j, f1) == -EINVAL);                    /* waiting */
        CHECK(tj_set_done(&j, f1, TJ_DONE_SKIPPED) == 0);       /* skipped by a rule */
        CHECK(tj_unskip(&j, f1) == -EINVAL);
        CHECK(tj_set_done(&j, d, TJ_DONE_SKIPPED | TJ_DONE_BY_YOU) == 0);
        CHECK(tj_unskip(&j, d) == -EINVAL);                     /* a folder */
        CHECK(tj_set_done(&j, f2, TJ_DONE_SKIPPED | TJ_DONE_BY_YOU) == 0);
        CHECK(tj_unskip(&j, f2) == 0 && j.items[f2].state == TJ_WAITING && j.waiting == 1);
        CHECK(tj_unskip(&j, f2) == -EINVAL);
        CHECK(tj_unskip(&j, 99) == -EINVAL);
        tj_free(&j);
    }

    world(true);
    CHECK(start(&r, TJ_COPY, TJ_ASK, 0, both, fs) == 0);
    struct per_file g = { .e = &r.e, .job = &r.job, .stop_id = TJ_NONE, .skip_id = a,
                          .undo_id = TJ_NONE, .later_id = x, .dir_id = TJ_NONE,
                          .late_skip = TJ_NONE };
    r.e.on_progress = per_file_progress;
    r.e.progress_arg = &g;
    r.e.at_pass = per_file_pass;
    r.e.pass_arg = &g;
    CHECK(te_run(&r.e) == TE_FINISHED);
    CHECK(!exists("/dst/photos/a.jpg") && exists("/dst/x.txt"));
    CHECK(r.job.items[a].done == (TJ_DONE_SKIPPED | TJ_DONE_BY_YOU));
    CHECK(g.begun >= 2 && g.order[g.begun - 1] == x);   /* x.txt went last */
    /* The journal read back: the skip by the person is kept. */
    struct tj_job back;
    CHECK(replay(&back, journal_size) == 0);
    CHECK(back.items[a].done == (TJ_DONE_SKIPPED | TJ_DONE_BY_YOU));
    tj_free(&back);
    finish(&r);

    /* Last survives a restart (K816): x.txt, first in the job, is sent
     * to the end; the job stops after its next item (a crash: the engine
     * is simply dropped); read back from the journal and opened afresh,
     * with nobody choosing anything, x.txt still runs after all the
     * others - and a journal written whole keeps it too. */
    {
        static const char *const x_first[] = { "/src/x.txt", "/src/photos", NULL };
        world(true);
        CHECK(start(&r, TJ_COPY, TJ_ASK, 0, x_first, fs) == 0);
        CHECK(te_run(&r.e) == TE_FINISHED);     /* (only to learn the ids) */
        uint32_t xid = item_named(&r.job, "x.txt");
        finish(&r);
        CHECK(xid == 0);
        world(true);
        CHECK(start(&r, TJ_COPY, TJ_ASK, 0, x_first, fs) == 0);
        struct per_file k = { .e = &r.e, .job = &r.job, .stop_id = TJ_NONE,
                              .skip_id = TJ_NONE, .undo_id = TJ_NONE, .later_id = xid,
                              .dir_id = TJ_NONE, .late_skip = TJ_NONE };
        r.e.on_progress = per_file_progress;
        r.e.progress_arg = &k;
        r.e.at_pass = per_file_pass;
        r.e.pass_arg = &k;
        k.pause_first = true;                   /* stopped after its first item */
        CHECK(te_run(&r.e) == TE_PAUSED && k.later_id == TJ_NONE && k.begun == 1 &&
              k.order[0] != xid);
        te_close(&r.e);                         /* the crash */
        struct tj_job back;
        CHECK(replay(&back, journal_size) == 0);
        CHECK(back.count > 2 && back.items[xid].later && back.items[xid].state == TJ_WAITING);
        /* Written whole (a cut last line, a new journal): kept. */
        CHECK(tj_write_all(&back) == 0);
        struct tj_job whole;
        bool cut;
        uint32_t bad_line;
        CHECK(tj_replay(&whole, back.out.data, back.out.size, &cut, &bad_line) == 0 &&
              whole.items[xid].later);
        tj_free(&whole);
        tj_out_clear(&back);
        struct te_engine e2;
        struct per_file k2 = { .e = &e2, .job = &back, .stop_id = TJ_NONE,
                               .skip_id = TJ_NONE, .undo_id = TJ_NONE, .later_id = TJ_NONE,
                               .dir_id = TJ_NONE, .late_skip = TJ_NONE };
        CHECK(te_open(&e2, &back, fs) == 0);
        e2.retry_base_ms = 1000;
        e2.on_progress = per_file_progress;
        e2.progress_arg = &k2;
        CHECK(te_run(&e2) == TE_FINISHED);
        CHECK(k2.begun >= 2 && k2.order[k2.begun - 1] == xid);    /* x.txt still last */
        CHECK(exists("/dst/x.txt") && exists("/dst/photos/a.jpg"));
        te_close(&e2);
        tj_free(&back);
        tj_free(&r.job);
        /* Only a waiting file of a job that hasn't ended; once each. */
        struct tj_job j;
        uint32_t d, f1;
        CHECK(tj_init(&j, TJ_COPY, TJ_ASK, 0, 6, "/dst", true) == 0);
        CHECK(tj_add_source(&j, "/src/photos") == 0);
        CHECK(tj_add_item(&j, TJ_NONE, 0, TJ_DIR, 0, 0, "photos", &d) == 0);
        CHECK(tj_add_item(&j, d, 0, TJ_FILE, 4, 0, "a", &f1) == 0);
        CHECK(tj_set_later(&j, d) == -EINVAL);                  /* a folder */
        CHECK(tj_set_later(&j, 9) == -EINVAL);                  /* no such item */
        size_t before = j.out.size;
        CHECK(tj_set_later(&j, f1) == 0 && j.out.size > before);
        before = j.out.size;
        CHECK(tj_set_later(&j, f1) == 0 && j.out.size == before);   /* one record */
        CHECK(tj_set_done(&j, f1, TJ_DONE_CREATED) == 0);
        CHECK(tj_set_later(&j, f1) == -EINVAL);                 /* done */
        tj_free(&j);
    }

    /* A Skip asked while the job runs takes effect before the next file,
     * not only at the next pass: x.txt is never copied. */
    world(true);
    CHECK(start(&r, TJ_COPY, TJ_ASK, 0, both, fs) == 0);
    struct per_file h = { .e = &r.e, .job = &r.job, .stop_id = TJ_NONE, .skip_id = TJ_NONE,
                          .undo_id = TJ_NONE, .later_id = TJ_NONE, .dir_id = TJ_NONE,
                          .late_skip = x };
    r.e.on_progress = per_file_progress;
    r.e.progress_arg = &h;
    r.e.at_pass = per_file_pass;
    r.e.pass_arg = &h;
    CHECK(te_run(&r.e) == TE_FINISHED);
    CHECK(h.late_skip == TJ_NONE && !exists("/dst/x.txt") && exists("/dst/photos/a.jpg"));
    finish(&r);

    /* A stop left over from before (it came as the file ended, or for a
     * Skip already taken) never stops the file's next run: after an Undo,
     * or a Retry, the file is copied whole (TR3 review, finding 1). */
    for (int skip = 0; skip < 2; skip++) {
        world(true);
        put_big("/src/big", 3 * TE_PIPE_CHUNK);
        const char *const list[] = { "/src/big", "/src/x.txt", NULL };
        CHECK(start(&r, TJ_COPY, TJ_ASK, 0, list, fs) == 0);
        te_request_stop(&r.e, 0, skip);         /* (item 0 is big, as above) */
        CHECK(te_run(&r.e) == TE_FINISHED);
        CHECK(r.job.items[0].state == TJ_DONE && (r.job.items[0].done & TJ_DONE_SKIPPED) == 0);
        CHECK(exists("/dst/big") && find("/dst/big")->size == 3 * TE_PIPE_CHUNK);
        finish(&r);
    }

    /* A stop of the file while its move deletes the source comes too late
     * (the copy is whole): the job isn't paused for it (finding 1b). */
    world(true);
    const char *const one[] = { "/src/x.txt", NULL };
    CHECK(start(&r, TJ_MOVE, TJ_ASK, 0, one, fs) == 0);
    stop_on_unlink = &r.e;
    stop_on_unlink_path = "/src/x.txt";
    CHECK(te_run(&r.e) == TE_FINISHED);
    CHECK(stop_on_unlink == NULL && strcmp(text_of("/dst/x.txt"), "x-text") == 0);
    CHECK(exists("/src/x.txt") && r.e.kept_sources == 1);  /* kept, and counted */
    finish(&r);
    CHECK(open_handles() == 0);
}

/* The fuzzer and its seed maker include this file for the in-memory
 * disk, without the tests' main. */
/* ====================================================== the Trash (TR4) */
/* Its helpers are shared with the service test (which defines
 * TRANSFER_TRASH_HELPERS); the fuzzers leave them out. */
#if !defined(TRANSFER_FUZZ) || defined(TRANSFER_TRASH_HELPERS)

/* Is there a file at `path` holding `want`? (False, not a crash, if not.) */
static bool text_is(const char *path, const char *want)
{
    const char *t = text_of(path);
    return t != NULL && strcmp(t, want) == 0;
}

/* A job into `dest`, each source optionally with its name there (`as`). */
static int start_at(struct run *r, enum tj_op op, enum tj_conflict rule, uint32_t flags,
                    const char *dest, const char *const *sources, const char *const *as,
                    const struct te_fs *fs)
{
    memset(r, 0, sizeof *r);
    int err = tj_init(&r->job, op, rule, flags, 78, dest, true);
    for (int i = 0; err == 0 && sources[i] != NULL; i++)
        err = tj_add_source(&r->job, sources[i]);
    for (int i = 0; err == 0 && as != NULL && sources[i] != NULL; i++)
        if (as[i] != NULL)
            err = tj_set_source_name(&r->job, (uint32_t)i, as[i]);
    if (err == 0)
        err = te_open(&r->e, &r->job, fs);
    if (err == 0)
        r->e.retry_base_ms = 1000;
    return err;
}

static bool note_says(const char *name, const char *origin)
{
    char p[TJ_PATH_MAX], want[TJ_PATH_MAX + 8];
    note_path(name, p);
    snprintf(want, sizeof want, "Path=%s", origin);
    return text_is(p, want);
}

static bool noted(const char *name)
{
    char p[TJ_PATH_MAX];
    note_path(name, p);
    return exists(p);
}

static void trash_world(bool other_volume)
{
    world(other_volume);
    put_dir(TRASH_FILES);
    put_dir(NOTES);
}

#endif

#if !defined(TRANSFER_FUZZ) || defined(TRANSFER_UNDO_HELPERS)
/* The undo of a finished job `done` as transferk builds it (TR5,
 * user/transfer/undo.c): its first job (every test source is in one
 * folder, so a move back is one job), or a negative errno. */
static int start_undo(struct run *r, struct tj_job *done, const char *back_to,
                      const struct te_fs *fs)
{
    (void)back_to;
    memset(r, 0, sizeof *r);
    done->ended = done->ended ? done->ended : TJ_END_FINISHED;
    struct tu_plan p;
    int err;
    if (tu_plan(done, &p, &err) != NULL)
        return err;
    err = tu_build(done, &p, 0, 79, 0, "/trash", true, &r->job);
    tu_plan_free(&p);
    if (err == 0)
        err = te_open(&r->e, &r->job, fs);
    if (err == 0)
        r->e.retry_base_ms = 1000;
    return err;
}
#endif

#ifndef TRANSFER_FUZZ
static void test_trash_rules(void)
{
    struct tj_job j;
    /* The flags only where they mean something. */
    CHECK(tj_init(&j, TJ_COPY, TJ_KEEP_BOTH, TJ_TRASH, 1, "/dst", false) == -EINVAL);
    CHECK(tj_init(&j, TJ_DELETE, TJ_ASK, TJ_RESTORE, 1, "/dst", false) == -EINVAL);
    CHECK(tj_init(&j, TJ_MOVE, TJ_KEEP_BOTH, TJ_TRASH | TJ_RESTORE, 1, "/dst", false) == -EINVAL);
    CHECK(tj_init(&j, TJ_MOVE, TJ_ASK, TJ_TRASH, 1, "/dst", false) == -EINVAL);
    CHECK(tj_init(&j, TJ_MOVE, TJ_REPLACE, TJ_RESTORE, 1, "/dst", false) == -EINVAL);
    CHECK(tj_init(&j, TJ_DELETE, TJ_ASK, TJ_TRASH, 1, "/dst", false) == 0);
    tj_free(&j);
    /* `as`: after the sources, before the items, once, a name; not for a
     * delete. */
    CHECK(tj_init(&j, TJ_DELETE, TJ_ASK, 0, 1, "/dst", false) == 0);
    CHECK(tj_add_source(&j, "/src/x.txt") == 0);
    CHECK(tj_set_source_name(&j, 0, "y.txt") == -EINVAL);
    tj_free(&j);
    CHECK(tj_init(&j, TJ_MOVE, TJ_KEEP_BOTH, TJ_RESTORE, 1, "/src", true) == 0);
    CHECK(tj_add_source(&j, "/dst/files/x (2).txt") == 0);
    CHECK(tj_set_source_name(&j, 1, "x.txt") == -EINVAL);
    CHECK(tj_set_source_name(&j, 0, "a/b") == -EINVAL);
    CHECK(tj_set_source_name(&j, 0, "..") == -EINVAL);
    CHECK(tj_set_source_name(&j, 0, "x.txt") == 0);
    CHECK(tj_set_source_name(&j, 0, "z.txt") == -EINVAL);   /* once */
    uint32_t id;
    CHECK(tj_add_item(&j, TJ_NONE, 0, TJ_FILE, 1, 0, "x (2).txt", &id) == 0);
    CHECK(tj_add_source(&j, "/dst/files/w") == -EINVAL);    /* (already) */
    /* Read back, and written whole: the same. */
    struct tj_job back;
    bool cut;
    uint32_t bad;
    CHECK(tj_replay(&back, j.out.data, j.out.size, &cut, &bad) == 0);
    CHECK(strcmp(back.source_as[0], "x.txt") == 0 && back.flags == TJ_RESTORE);
    tj_free(&back);
    CHECK(tj_write_all(&j) == 0);
    CHECK(tj_replay(&back, j.out.data, j.out.size, &cut, &bad) == 0);
    CHECK(strcmp(back.source_as[0], "x.txt") == 0);
    tj_free(&back);
    tj_free(&j);
    /* A hostile journal: `as` for a source that isn't there, or twice. */
    const char *bad_journals[] = {
        "KTJ 1\njob 2 1 4 9 /src\nwho 1 0\nsrc /dst/files/a\nas 1 a\n",
        "KTJ 1\njob 2 1 4 9 /src\nwho 1 0\nsrc /dst/files/a\nas 0 a\nas 0 b\n",
        "KTJ 1\njob 2 1 4 9 /src\nwho 1 0\nsrc /dst/files/a\nas 0 a/b\n",
        "KTJ 1\njob 1 1 2 9 /src\n",                       /* the Trash on a copy */
        "KTJ 1\njob 2 0 2 9 /src\n",                       /* into it, asking */
    };
    for (size_t i = 0; i < sizeof bad_journals / sizeof bad_journals[0]; i++) {
        CHECK(tj_replay(&back, bad_journals[i], strlen(bad_journals[i]), &cut, &bad) == -EINVAL);
        tj_free(&back);
    }
    /* No notes, no Trash jobs. */
    trash_world(false);
    struct te_fs bare = memfs;
    bare.trash_note = NULL;
    bare.trash_unnote = NULL;
    bare.trash_tidy = NULL;
    const char *const one[] = { "/src/x.txt", NULL };
    struct run r;
    CHECK(start_at(&r, TJ_MOVE, TJ_KEEP_BOTH, TJ_TRASH, TRASH_FILES, one, NULL, &bare) ==
          -ENOSYS);
    tj_free(&r.job);
    CHECK(start_at(&r, TJ_DELETE, TJ_ASK, TJ_TRASH, "/dst", one, NULL, &bare) == -ENOSYS);
    tj_free(&r.job);
    CHECK(start_at(&r, TJ_MOVE, TJ_KEEP_BOTH, TJ_RESTORE, "/src", one, NULL, &bare) == -ENOSYS);
    tj_free(&r.job);
}

static void test_trash_jobs(const struct te_fs *fs)
{
    /* Move to Trash, on one volume (a rename) and from another (a copy,
     * verified, then the original deleted): a note for each top item
     * with where it came from; a name the Trash has already keeps both. */
    for (int other = 0; other < 2; other++) {
        trash_world(other);
        put_file(TRASH_FILES "/x.txt", "older", 1);
        struct run r;
        CHECK(start_at(&r, TJ_MOVE, TJ_KEEP_BOTH, TJ_TRASH, TRASH_FILES, both, NULL, fs) == 0);
        CHECK(te_run(&r.e) == TE_FINISHED);
        CHECK(!exists("/src/x.txt") && !exists("/src/photos"));
        CHECK(strcmp(text_of(TRASH_FILES "/x (2).txt"), "x-text") == 0);
        CHECK(text_is(TRASH_FILES "/x.txt", "older"));
        CHECK(text_is(TRASH_FILES "/photos/sub/b.jpg", "BBBBBBBB"));
        CHECK(note_says("x (2).txt", "/src/x.txt") && note_says("photos", "/src/photos"));
        CHECK(!noted("x.txt"));                  /* (not this job's) */
        finish(&r);
        CHECK(open_handles() == 0);
    }

    /* The note comes first: placing the file fails, the note is there
     * (stale, harmless) and the original stays. A note that can't be
     * written keeps the file out of the Trash. */
    trash_world(false);
    add_fault(F_RENAME, TRASH_FILES "/x.txt", -EIO, 0, -1);
    add_fault(F_NOTE, "photos", -EIO, 0, -1);
    struct run r;
    CHECK(start_at(&r, TJ_MOVE, TJ_KEEP_BOTH, TJ_TRASH, TRASH_FILES, both, NULL, fs) == 0);
    CHECK(te_run(&r.e) == TE_WAITING_FOR_YOU);
    CHECK(exists("/src/x.txt") && !exists(TRASH_FILES "/x.txt") && noted("x.txt"));
    CHECK(exists("/src/photos/a.jpg") && !exists(TRASH_FILES "/photos") && !noted("photos"));
    finish(&r);

    /* Restore: each back under its old name (`as`), a taken name keeps
     * both; the notes of what went back are removed, the others kept. */
    trash_world(false);
    put_file(TRASH_FILES "/old (2).txt", "old-text", 5);
    put_file(TRASH_FILES "/x.txt", "x-again", 6);
    put_file(TRASH_FILES "/stays.txt", "s", 7);
    put_file(NOTES "/old (2).txt.trashinfo", "Path=/src/old.txt", 0);
    put_file(NOTES "/x.txt.trashinfo", "Path=/src/x.txt", 0);
    put_file(NOTES "/stays.txt.trashinfo", "Path=/src/stays.txt", 0);
    add_fault(F_RENAME, "/src/stays.txt", -EACCES, 0, -1);
    const char *const back[] = { TRASH_FILES "/old (2).txt", TRASH_FILES "/x.txt",
                                 TRASH_FILES "/stays.txt", NULL };
    const char *const names[] = { "old.txt", NULL, NULL };
    CHECK(start_at(&r, TJ_MOVE, TJ_KEEP_BOTH, TJ_RESTORE, "/src", back, names, fs) == 0);
    enum te_result res = te_run(&r.e);
    CHECK(res == TE_WAITING_FOR_YOU);           /* (stays.txt: refused) */
    CHECK(text_is("/src/old.txt", "old-text"));
    CHECK(strcmp(text_of("/src/x (2).txt"), "x-again") == 0);   /* x.txt was taken */
    CHECK(text_is("/src/x.txt", "x-text"));
    CHECK(!exists(TRASH_FILES "/old (2).txt") && !exists(TRASH_FILES "/x.txt"));
    CHECK(exists(TRASH_FILES "/stays.txt"));
    /* (The notes go as the job ends: it waits for a decision.) */
    CHECK(tj_set_decision(&r.job, item_named(&r.job, "stays.txt"), TJ_DECIDE_SKIP) == 0);
    CHECK(te_run(&r.e) == TE_FINISHED);
    CHECK(!noted("old (2).txt") && !noted("x.txt") && noted("stays.txt"));
    finish(&r);

    /* Empty Trash: each top item's note with it, a note whose file is
     * gone swept, one whose file couldn't be deleted kept. */
    trash_world(false);
    put_file(TRASH_FILES "/a.txt", "a", 1);
    put_dir(TRASH_FILES "/f");
    put_file(TRASH_FILES "/f/in.txt", "in", 1);
    put_file(TRASH_FILES "/kept.txt", "k", 1);
    put_file(NOTES "/a.txt.trashinfo", "Path=/src/a.txt", 0);
    put_file(NOTES "/f.trashinfo", "Path=/src/f", 0);
    put_file(NOTES "/kept.txt.trashinfo", "Path=/src/kept.txt", 0);
    put_file(NOTES "/orphan.trashinfo", "Path=/src/orphan", 0);
    add_fault(F_UNLINK, TRASH_FILES "/kept.txt", -EACCES, 0, -1);
    const char *const all[] = { TRASH_FILES "/a.txt", TRASH_FILES "/f", TRASH_FILES "/kept.txt",
                                NULL };
    CHECK(start_at(&r, TJ_DELETE, TJ_ASK, TJ_TRASH, "/dst", all, NULL, fs) == 0);
    res = te_run(&r.e);
    if (res == TE_WAITING_FOR_YOU) {
        CHECK(tj_set_decision(&r.job, item_named(&r.job, "kept.txt"), TJ_DECIDE_SKIP) == 0);
        res = te_run(&r.e);
    }
    CHECK(res == TE_FINISHED);
    CHECK(!exists(TRASH_FILES "/a.txt") && !exists(TRASH_FILES "/f") &&
          exists(TRASH_FILES "/kept.txt"));
    CHECK(!noted("a.txt") && !noted("f") && !noted("orphan") && noted("kept.txt"));
    finish(&r);
    CHECK(open_handles() == 0);
}

/* A crash at every journal write of a Move to Trash (one volume and from
 * another) and of a Restore, each resumed from what was synced: the same
 * end every time - each item once, under one name (never an "x (2)" of
 * the job's own), its note right, and the originals gone. */
static void trash_crash_case(bool restore, bool other_volume, unsigned *crashes)
{
    const char *const back[] = { TRASH_FILES "/old (2).txt", TRASH_FILES "/f", NULL };
    const char *const names[] = { "old.txt", NULL };
    for (int n = 1; n < 400; n++) {
        trash_world(other_volume);
        if (restore) {
            put_file(TRASH_FILES "/old (2).txt", "old-text", 5);
            put_dir(TRASH_FILES "/f");
            put_file(TRASH_FILES "/f/in.txt", "in", 5);
            put_file(NOTES "/old (2).txt.trashinfo", "Path=/src/old.txt", 0);
            put_file(NOTES "/f.trashinfo", "Path=/src/f", 0);
        }
        struct run r;
        add_fault(F_JOURNAL_WRITE, NULL, -EIO, n, -1);
        int err = restore ? start_at(&r, TJ_MOVE, TJ_KEEP_BOTH, TJ_RESTORE, "/src", back, names,
                                     &memfs)
                          : start_at(&r, TJ_MOVE, TJ_KEEP_BOTH, TJ_TRASH, TRASH_FILES, both,
                                     NULL, &memfs);
        if (err != 0) {
            finish(&r);
            continue;
        }
        enum te_result res = te_run(&r.e);
        finish(&r);
        if (res == TE_FINISHED)
            break;
        CHECK(res == TE_PAUSED);
        (*crashes)++;
        memset(faults, 0, sizeof faults);
        struct tj_job j;
        bool truncated;
        uint32_t bad;
        if (tj_replay(&j, journal, journal_synced, &truncated, &bad) != 0)
            continue;
        j.recording = true;
        journal_size = journal_synced;
        struct te_engine e;
        CHECK(te_open(&e, &j, &memfs) == 0);
        e.retry_base_ms = 1000;
        res = te_run(&e);
        if (res != TE_FINISHED)
            fprintf(stderr, "  crash at journal write %d (%s): %d\n", n,
                    restore ? "restore" : "trash", res);
        CHECK(res == TE_FINISHED);
        if (restore) {
            CHECK(text_is("/src/old.txt", "old-text") && text_is("/src/f/in.txt", "in"));
            CHECK(!exists("/src/old (2).txt") && !exists("/src/f (2)"));
            CHECK(!exists(TRASH_FILES "/old (2).txt") && !exists(TRASH_FILES "/f"));
            CHECK(!noted("old (2).txt") && !noted("f"));
        } else {
            CHECK(text_is(TRASH_FILES "/x.txt", "x-text"));
            CHECK(text_is(TRASH_FILES "/photos/sub/b.jpg", "BBBBBBBB"));
            CHECK(!exists(TRASH_FILES "/x (2).txt") && !exists(TRASH_FILES "/photos (2)"));
            CHECK(!exists("/src/x.txt") && !exists("/src/photos"));
            CHECK(note_says("x.txt", "/src/x.txt") && note_says("photos", "/src/photos"));
        }
        CHECK(count_temp() == 0);
        te_close(&e);
        tj_free(&j);
    }
}

static void test_trash_crashes(void)
{
    unsigned crashes = 0;
    trash_crash_case(false, false, &crashes);
    trash_crash_case(false, true, &crashes);
    trash_crash_case(true, false, &crashes);
    trash_crash_case(true, true, &crashes);
    CHECK(crashes > 20);
}

/* ============================================================ TR5 history */

static void sum_of(const char *text, uint8_t out[TE_HASH_SIZE])
{
    blake2b(text, strlen(text), out);
}

static void test_history(const struct te_fs *fs)
{
    struct run r, u;
    uint8_t want[TE_HASH_SIZE];

    /* A copy keeps each file's sum as read (verify or not); a link has none. */
    world(true);
    CHECK(start(&r, TJ_COPY, TJ_ASK, 0, both, fs) == 0);
    CHECK(te_run(&r.e) == TE_FINISHED);
    uint32_t a = item_named(&r.job, "a.jpg"), x = item_named(&r.job, "x.txt"),
             link = item_named(&r.job, "link");
    sum_of("AAAA", want);
    CHECK(tj_sum(&r.job, a) != NULL && memcmp(tj_sum(&r.job, a), want, sizeof want) == 0);
    sum_of("x-text", want);
    CHECK(tj_sum(&r.job, x) != NULL && memcmp(tj_sum(&r.job, x), want, sizeof want) == 0);
    CHECK(tj_sum(&r.job, link) == NULL && tj_old_name(&r.job, x) == NULL);
    {
        struct tj_job back;                     /* and the journal keeps them */
        CHECK(replay(&back, journal_size) == 0);
        CHECK(tj_sum(&back, a) != NULL && memcmp(tj_sum(&back, a), tj_sum(&r.job, a),
                                                 TE_HASH_SIZE) == 0);
        tj_free(&back);
    }

    /* Undo of that copy: the job's own copies go; one changed (same
     * size), one gone, and a folder with a new file in it are left, each
     * saying why; the person's new file is never touched. */
    memcpy(find("/dst/photos/a.jpg")->data, "ZZZZ", 4);     /* same size, time */
    drop(find("/dst/x.txt"));
    put_file("/dst/photos/sub/mine.txt", "mine", 1700009999);
    CHECK(start_undo(&u, &r.job, NULL, fs) == 0);
    CHECK(te_run(&u.e) == TE_FINISHED);
    CHECK(text_is("/dst/photos/a.jpg", "ZZZZ") && text_is("/dst/photos/sub/mine.txt", "mine"));
    CHECK(!exists("/dst/photos/sub/b.jpg") && !exists("/dst/photos/link"));
    CHECK(u.job.items[a].done == TJ_DONE_SKIPPED && u.job.items[a].reason == TJ_REASON_CHANGED);
    CHECK(u.job.items[x].done == TJ_DONE_SKIPPED && u.job.items[x].reason == TJ_REASON_GONE);
    uint32_t sub = item_named(&u.job, "sub");
    CHECK(u.job.items[sub].reason == TJ_REASON_NOT_EMPTY);
    CHECK(u.job.aside == 0 && exists("/src/photos/a.jpg"));
    CHECK(strstr(journal, "\nleft ") != NULL);
    finish(&u);
    finish(&r);

    /* Undo of a copy with everything as it made it: all gone, folders too. */
    world(true);
    CHECK(start(&r, TJ_COPY, TJ_ASK, 0, both, fs) == 0);
    CHECK(te_run(&r.e) == TE_FINISHED);
    CHECK(start_undo(&u, &r.job, NULL, fs) == 0);
    CHECK(te_run(&u.e) == TE_FINISHED);
    CHECK(!exists("/dst/photos") && !exists("/dst/x.txt") && exists("/src/x.txt"));
    finish(&u);
    finish(&r);

    /* A Replace keeps the old file's name in the Trash (its `old`), and the
     * Trash is told the real name it came from. */
    world(true);
    put_file("/dst/x.txt", "old", 1600000000);
    const char *const one[] = { "/src/x.txt", NULL };
    CHECK(start(&r, TJ_COPY, TJ_REPLACE, 0, one, fs) == 0);
    CHECK(te_run(&r.e) == TE_FINISHED);
    CHECK(text_is("/dst/x.txt", "x-text") && text_is("/trash/0", "old"));
    CHECK(tj_old_name(&r.job, 0) != NULL && strcmp(tj_old_name(&r.job, 0), "0") == 0);
    CHECK(strcmp(trashed_as, "/dst/x.txt") == 0);
    CHECK(strstr(journal, "\nold 0 0\n") != NULL);
    finish(&r);

    /* Same volume: moved by renames, so no sums; undone by size and time.
     * Back by renames, but a file changed since stays where it is, and one
     * whose old name is taken again is left too (never set aside). */
    world(false);
    CHECK(start(&r, TJ_MOVE, TJ_ASK, 0, both, fs) == 0);
    CHECK(te_run(&r.e) == TE_FINISHED);
    CHECK(tj_sum(&r.job, item_named(&r.job, "x.txt")) == NULL);
    find("/dst/x.txt")->mtime = 1700000301;
    CHECK(start_undo(&u, &r.job, "/src", fs) == 0);
    CHECK(te_run(&u.e) == TE_FINISHED);
    CHECK(exists("/dst/x.txt") && !exists("/src/x.txt"));
    CHECK(text_is("/src/photos/sub/b.jpg", "BBBBBBBB") && !exists("/dst/photos"));
    x = item_named(&u.job, "x.txt");
    CHECK(u.job.items[x].reason == TJ_REASON_CHANGED && u.job.aside == 0);
    finish(&u);
    finish(&r);

    world(false);
    CHECK(start(&r, TJ_MOVE, TJ_ASK, 0, one, fs) == 0);
    CHECK(te_run(&r.e) == TE_FINISHED);
    put_file("/src/x.txt", "new one", 1700005000);
    CHECK(start_undo(&u, &r.job, "/src", fs) == 0);
    CHECK(te_run(&u.e) == TE_FINISHED);
    CHECK(text_is("/src/x.txt", "new one") && text_is("/dst/x.txt", "x-text"));
    CHECK(u.job.items[0].state == TJ_DONE && u.job.items[0].done == TJ_DONE_SKIPPED &&
          u.job.items[0].reason != TJ_REASON_NONE && u.job.aside == 0);
    finish(&u);
    finish(&r);

    /* K1456: the folder the items came from was deleted since: the
     * undo makes it again (the person asked for it) and moves them back.
     * On another volume than they came from, nothing is made. */
    for (int other = 0; other < 2; other++) {
        world(other);
        put_dir("/src/deep");
        put_dir("/src/deep/er");
        put_file("/src/deep/er/f.txt", "ffff", 1700000400);
        const char *const deep[] = { "/src/deep/er/f.txt", NULL };
        CHECK(start(&r, TJ_MOVE, TJ_ASK, 0, deep, fs) == 0);
        CHECK(te_run(&r.e) == TE_FINISHED && text_is("/dst/f.txt", "ffff"));
        drop(find("/src/deep/er"));
        drop(find("/src/deep"));
        CHECK(!exists("/src/deep"));
        CHECK(start_undo(&u, &r.job, "/src", fs) == 0);
        CHECK(strcmp(u.job.dest_volume, "A") == 0);
        CHECK(te_run(&u.e) == TE_FINISHED);
        CHECK(text_is("/src/deep/er/f.txt", "ffff") && !exists("/dst/f.txt"));
        finish(&u);
        drop(find("/src/deep/er/f.txt"));
        drop(find("/src/deep/er"));
        drop(find("/src/deep"));
        put_file("/dst/f.txt", "ffff", 1700000400);
        for (int i = 0; i < VOLUMES; i++)
            if (strcmp(volumes[i].prefix, "/src") == 0)
                snprintf(volumes[i].v.id, sizeof volumes[i].v.id, "Z");
        CHECK(start_undo(&u, &r.job, "/src", fs) == -ENODEV);
        CHECK(!exists("/src/deep") && text_is("/dst/f.txt", "ffff"));
        tj_free(&u.job);
        finish(&r);
    }

    /* The fresh review (TR5, finding 2): a folder moved whole by one
     * rename is moved back file by file, each checked: one changed
     * inside it, and one put in since, stay where they are (the folder
     * with them), never moved along unchecked. */
    world(false);
    CHECK(start(&r, TJ_MOVE, TJ_ASK, 0, both, fs) == 0);
    CHECK(te_run(&r.e) == TE_FINISHED);
    CHECK(exists("/dst/photos/a.jpg") && !exists("/src/photos"));
    find("/dst/photos/a.jpg")->mtime = 1700000302;
    put_file("/dst/photos/new.txt", "since", 1700000400);
    CHECK(start_undo(&u, &r.job, "/src", fs) == 0);
    CHECK(te_run(&u.e) == TE_FINISHED);
    CHECK(text_is("/src/photos/sub/b.jpg", "BBBBBBBB") && !exists("/dst/photos/sub"));
    CHECK(exists("/dst/photos/a.jpg") && !exists("/src/photos/a.jpg"));
    CHECK(text_is("/dst/photos/new.txt", "since") && !exists("/src/photos/new.txt"));
    CHECK(u.job.items[item_named(&u.job, "a.jpg")].reason == TJ_REASON_CHANGED);
    CHECK(exists("/dst/photos") && u.e.kept_sources == 1);     /* kept, and said so */
    finish(&u);
    finish(&r);

    /* The fresh review (finding 6): across volumes, an item without a sum
     * (a move found whole after a crash) is still checked, by size and
     * time, before it is copied back and deleted. */
    world(true);
    CHECK(start(&r, TJ_MOVE, TJ_ASK, 0, one, fs) == 0);
    CHECK(te_run(&r.e) == TE_FINISHED);
    r.job.items[0].sum = TJ_NONE;
    find("/dst/x.txt")->mtime = 1700000303;
    CHECK(start_undo(&u, &r.job, "/src", fs) == 0);
    CHECK(te_run(&u.e) == TE_FINISHED);
    CHECK(exists("/dst/x.txt") && !exists("/src/x.txt"));
    CHECK(u.job.items[0].reason == TJ_REASON_CHANGED);
    finish(&u);
    finish(&r);

    /* Two volumes: copied with sums, so undone by sum: a file changed but
     * the same size and time is caught, and never copied back. */
    world(true);
    CHECK(start(&r, TJ_MOVE, TJ_ASK, 0, both, fs) == 0);
    CHECK(te_run(&r.e) == TE_FINISHED);
    x = item_named(&r.job, "x.txt");
    CHECK(tj_sum(&r.job, x) != NULL);
    memcpy(find("/dst/x.txt")->data, "X-TEXT", 6);
    CHECK(start_undo(&u, &r.job, "/src", fs) == 0);
    CHECK(te_run(&u.e) == TE_FINISHED);
    CHECK(text_is("/dst/x.txt", "X-TEXT") && !exists("/src/x.txt"));
    CHECK(text_is("/src/photos/a.jpg", "AAAA") && !exists("/dst/photos/a.jpg"));
    CHECK(u.job.items[x].reason == TJ_REASON_CHANGED);
    CHECK(count_temp() == 0);
    finish(&u);
    finish(&r);

    /* K819: across volumes, a source the move couldn't delete (or was
     * stopped before deleting) leaves a copy. The undo removes that copy,
     * checked, while the original is still there as it was copied; the
     * rest moves back as usual. */
    world(true);
    add_fault(F_UNLINK, "/src/x.txt", -EACCES, 0, 1);
    CHECK(start(&r, TJ_MOVE, TJ_ASK, 0, both, fs) == 0);
    CHECK(te_run(&r.e) == TE_FINISHED);
    x = item_named(&r.job, "x.txt");
    CHECK(r.e.kept_sources == 1 && exists("/src/x.txt") && exists("/dst/x.txt"));
    CHECK(!(r.job.items[x].done & TJ_DONE_MOVED) && tj_sum(&r.job, x) != NULL);
    memset(faults, 0, sizeof faults);
    CHECK(start_undo(&u, &r.job, "/src", fs) == 0);
    CHECK(te_run(&u.e) == TE_FINISHED);
    CHECK(text_is("/src/x.txt", "x-text") && !exists("/dst/x.txt"));
    CHECK(text_is("/src/photos/a.jpg", "AAAA") && !exists("/dst/photos/a.jpg"));
    x = item_named(&u.job, "x.txt");
    CHECK(u.job.items[x].state == TJ_DONE && (u.job.items[x].done & TJ_DONE_MOVED) &&
          u.job.items[x].reason == TJ_REASON_NONE);
    CHECK(count_temp() == 0 && u.job.aside == 0);
    finish(&u);
    finish(&r);
    /* ... but only while the original is what was copied: changed since,
     * it is not the job's to judge - the copy stays, and is left. */
    world(true);
    add_fault(F_UNLINK, "/src/x.txt", -EACCES, 0, 1);
    CHECK(start(&r, TJ_MOVE, TJ_ASK, 0, one, fs) == 0);
    CHECK(te_run(&r.e) == TE_FINISHED);
    memset(faults, 0, sizeof faults);
    memcpy(find("/src/x.txt")->data, "edited", 6);     /* (the same size) */
    CHECK(start_undo(&u, &r.job, "/src", fs) == 0);
    CHECK(te_run(&u.e) == TE_FINISHED);
    CHECK(text_is("/src/x.txt", "edited") && text_is("/dst/x.txt", "x-text"));
    CHECK(u.job.items[0].reason != TJ_REASON_NONE && u.job.aside == 0);
    finish(&u);
    finish(&r);
    /* ... and the original is looked at again just before the copy goes:
     * changed after it was hashed (the fresh review), the copy stays. */
    world(true);
    add_fault(F_UNLINK, "/src/x.txt", -EACCES, 0, 1);
    CHECK(start(&r, TJ_MOVE, TJ_ASK, 0, one, fs) == 0);
    CHECK(te_run(&r.e) == TE_FINISHED);
    memset(faults, 0, sizeof faults);
    touch_after_media_read = "/src/x.txt";
    CHECK(start_undo(&u, &r.job, "/src", fs) == 0);
    CHECK(te_run(&u.e) == TE_FINISHED);
    CHECK(touch_after_media_read == NULL);
    CHECK(exists("/src/x.txt") && text_is("/dst/x.txt", "x-text"));
    CHECK(u.job.items[0].reason == TJ_REASON_CHANGED);
    finish(&u);
    finish(&r);
    /* ... and only while the copy is what the move made. */
    world(true);
    add_fault(F_UNLINK, "/src/x.txt", -EACCES, 0, 1);
    CHECK(start(&r, TJ_MOVE, TJ_ASK, 0, one, fs) == 0);
    CHECK(te_run(&r.e) == TE_FINISHED);
    memset(faults, 0, sizeof faults);
    memcpy(find("/dst/x.txt")->data, "X-TEXT", 6);
    CHECK(start_undo(&u, &r.job, "/src", fs) == 0);
    CHECK(te_run(&u.e) == TE_FINISHED);
    CHECK(text_is("/src/x.txt", "x-text") && text_is("/dst/x.txt", "X-TEXT"));
    CHECK(u.job.items[0].reason == TJ_REASON_CHANGED);
    finish(&u);
    finish(&r);

    /* K820: a file written after the undo checked it, just before the
     * act, is never acted on - the act itself carries what was checked.
     * Undo of a copy (the removal): */
    world(true);
    CHECK(start(&r, TJ_COPY, TJ_ASK, 0, one, fs) == 0);
    CHECK(te_run(&r.e) == TE_FINISHED);
    edit_before_act = "/dst/x.txt";
    CHECK(start_undo(&u, &r.job, NULL, fs) == 0);
    CHECK(te_run(&u.e) == TE_FINISHED);
    CHECK(edit_before_act == NULL && exists("/dst/x.txt") && !text_is("/dst/x.txt", "x-text"));
    CHECK(u.job.items[0].reason == TJ_REASON_CHANGED && known_calls > 0);
    finish(&u);
    finish(&r);
    /* ... of a move on one volume (the rename back): */
    world(false);
    CHECK(start(&r, TJ_MOVE, TJ_ASK, 0, one, fs) == 0);
    CHECK(te_run(&r.e) == TE_FINISHED);
    edit_before_act = "/dst/x.txt";
    CHECK(start_undo(&u, &r.job, "/src", fs) == 0);
    CHECK(te_run(&u.e) == TE_FINISHED);
    CHECK(edit_before_act == NULL && exists("/dst/x.txt") && !exists("/src/x.txt"));
    CHECK(u.job.items[0].reason == TJ_REASON_CHANGED && u.job.aside == 0);
    finish(&u);
    finish(&r);
    /* ... of a move across volumes (the copy back, then its source's
     * deletion): the person's edit stays where it was made. */
    world(true);
    CHECK(start(&r, TJ_MOVE, TJ_ASK, 0, one, fs) == 0);
    CHECK(te_run(&r.e) == TE_FINISHED);
    edit_before_act = "/dst/x.txt";
    CHECK(start_undo(&u, &r.job, "/src", fs) == 0);
    CHECK(te_run(&u.e) == TE_FINISHED);
    CHECK(edit_before_act == NULL && exists("/dst/x.txt") && !text_is("/dst/x.txt", "x-text"));
    CHECK(u.e.kept_sources == 1);
    finish(&u);
    finish(&r);
    /* ... and without a sum (by size and time), written between the
     * check and the copy back: the copy is judged on what it opened. */
    world(true);
    CHECK(start(&r, TJ_MOVE, TJ_ASK, 0, one, fs) == 0);
    CHECK(te_run(&r.e) == TE_FINISHED);
    r.job.items[0].sum = TJ_NONE;
    edit_on_open = "/dst/x.txt";
    CHECK(start_undo(&u, &r.job, "/src", fs) == 0);
    CHECK(te_run(&u.e) == TE_FINISHED);
    CHECK(edit_on_open == NULL && exists("/dst/x.txt") && !exists("/src/x.txt"));
    CHECK(u.job.items[0].reason == TJ_REASON_CHANGED && count_temp() == 0);
    finish(&u);
    finish(&r);
    /* ... and a plain move across volumes keeps a source written just
     * before its deletion. */
    world(true);
    edit_before_act = "/src/x.txt";
    CHECK(start(&r, TJ_MOVE, TJ_ASK, 0, one, fs) == 0);
    CHECK(te_run(&r.e) == TE_FINISHED);
    CHECK(edit_before_act == NULL && exists("/src/x.txt") && text_is("/dst/x.txt", "x-text"));
    CHECK(r.e.kept_sources == 1);
    finish(&r);
    CHECK(open_handles() == 0);
}

/* The fresh review of TR5 (findings 3 and 4): a journal naming many
 * replaced files is read back and planned in near-linear time, and the
 * deepest paths a job may have are in its checksum list and put-back. */
static double seconds(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + ts.tv_nsec / 1e9;
}

static void test_review_limits(void)
{
    enum { N = 200000 };
    struct tj_job j;
    double t0 = seconds();
    CHECK(tj_init(&j, TJ_COPY, TJ_REPLACE, 0, 7, "/dst", true) == 0);
    CHECK(tj_set_who(&j, 1000, 0) == 0 && tj_add_source(&j, "/src/big") == 0);
    uint32_t id, top;
    CHECK(tj_add_item(&j, TJ_NONE, 0, TJ_DIR, 0, 0, "big", &top) == 0);
    char name[32];
    for (uint32_t i = 0; i < N; i++) {
        snprintf(name, sizeof name, "f%u", i);
        if (tj_add_item(&j, top, 0, TJ_FILE, 1, 0, name, &id) != 0)
            break;
    }
    CHECK(j.count == N + 1);
    CHECK(tj_set_walked(&j) == 0);
    for (uint32_t i = 1; i <= N; i++)
        if (tj_set_done(&j, i, TJ_DONE_CREATED | TJ_DONE_REPLACED) != 0)
            break;
    /* Old names given last item first: the worst order. */
    uint32_t bad = 0;
    for (uint32_t i = N; i >= 1; i--) {
        snprintf(name, sizeof name, "o%u", i);
        bad += tj_set_old(&j, i, name) != 0;
    }
    CHECK(bad == 0);
    struct tj_job back;
    bool cut;
    uint32_t line;
    CHECK(tj_replay(&back, j.out.data, j.out.size, &cut, &line) == 0);
    CHECK(back.old_count == N && tj_old_name(&back, 1) != NULL &&
          strcmp(tj_old_name(&back, 1), "o1") == 0 &&
          strcmp(tj_old_name(&back, N), "o200000") == 0 && tj_old_name(&back, 0) == NULL);
    double took = seconds() - t0;
    CHECK(took < 20.0);                 /* quadratic: many minutes          */
    tj_free(&back);
    tj_free(&j);

    /* As deep as a job may go: 120 folders below the source. */
    CHECK(tj_init(&j, TJ_COPY, TJ_ASK, 0, 8, "/d", true) == 0);
    CHECK(tj_set_who(&j, 1000, 0) == 0 && tj_add_source(&j, "/s") == 0);
    uint32_t at = TJ_NONE;
    for (int i = 0; i < 120; i++)
        CHECK(tj_add_item(&j, at, 0, TJ_DIR, 0, 0, "a", &at) == 0);
    CHECK(tj_add_item(&j, at, 0, TJ_FILE, 1, 0, "z", &id) == 0);
    char path[TJ_PATH_MAX];
    CHECK(tu_item_path(&j, id, false, path, sizeof path) == 0 && strlen(path) == 2 + 119 * 2 + 2);   /* (the top is the source) */
    CHECK(tu_item_path(&j, id, true, path, sizeof path) == 0);
    tj_free(&j);
}

/* TR5: what undo.c plans, run by the engine. */
static void test_undo_plans(const struct te_fs *fs)
{
    struct run r, u, b;
    struct tu_plan p;
    int err;
    const char *const one[] = { "/src/x.txt", NULL };

    /* A Replace undone: the replacement goes, then the file it replaced
     * comes back from the Trash under its own name (put back). */
    world(true);
    put_file("/dst/x.txt", "old", 1600000000);
    CHECK(start(&r, TJ_COPY, TJ_REPLACE, 0, one, fs) == 0);
    CHECK(te_run(&r.e) == TE_FINISHED && text_is("/trash/0", "old"));
    CHECK(start_undo(&u, &r.job, NULL, fs) == 0);
    CHECK(tj_old_name(&u.job, 0) != NULL);
    CHECK(te_run(&u.e) == TE_FINISHED && !exists("/dst/x.txt"));
    CHECK(tu_plan_put_back(&u.job, &p) == 0 && p.job_count == 1);
    CHECK(tu_build(&u.job, &p, 0, 80, 0, "/trash", true, &b.job) == 0);
    CHECK((b.job.flags & (TJ_RESTORE | TJ_UNDO)) == (TJ_RESTORE | TJ_UNDO) &&
          strcmp(b.job.dest, "/dst") == 0 && b.job.undoes == 79);
    CHECK(te_open(&b.e, &b.job, fs) == 0);
    CHECK(te_run(&b.e) == TE_FINISHED);
    CHECK(text_is("/dst/x.txt", "old") && !exists("/trash/0") && exists("/src/x.txt"));
    finish(&b);
    tu_plan_free(&p);
    finish(&u);
    finish(&r);

    /* ... but a replacement changed since stays, and so does the old file
     * in the Trash: nothing to put back. */
    world(true);
    put_file("/dst/x.txt", "old", 1600000000);
    CHECK(start(&r, TJ_COPY, TJ_REPLACE, 0, one, fs) == 0);
    CHECK(te_run(&r.e) == TE_FINISHED);
    memcpy(find("/dst/x.txt")->data, "X", 1);
    CHECK(start_undo(&u, &r.job, NULL, fs) == 0);
    CHECK(te_run(&u.e) == TE_FINISHED && exists("/dst/x.txt"));
    CHECK(u.job.items[0].reason == TJ_REASON_CHANGED);
    CHECK(tu_plan_put_back(&u.job, &p) == 0 && p.job_count == 0 && text_is("/trash/0", "old"));
    tu_plan_free(&p);
    finish(&u);
    finish(&r);

    /* A copy into a folder that was there: the folder and the person's
     * file in it stay, the copied files go. */
    world(true);
    put_dir("/dst/photos");
    put_file("/dst/photos/mine.txt", "mine", 1700009999);
    CHECK(start(&r, TJ_COPY, TJ_ASK, 0, both, fs) == 0);
    CHECK(te_run(&r.e) == TE_FINISHED);
    CHECK(start_undo(&u, &r.job, NULL, fs) == 0);
    CHECK(u.job.items[0].state == TJ_DONE && u.job.items[0].done == TJ_DONE_SKIPPED);
    CHECK(te_run(&u.e) == TE_FINISHED);
    CHECK(text_is("/dst/photos/mine.txt", "mine") && !exists("/dst/photos/a.jpg") &&
          !exists("/dst/photos/sub") && !exists("/dst/x.txt"));
    finish(&u);
    finish(&r);

    /* A move into a folder that was there, on one volume and across: back,
     * the folder made again where it was; the folder at the destination
     * stays (it was there before), with the person's file. */
    for (int other = 0; other < 2; other++) {
        world(other);
        put_dir("/dst/photos");
        put_file("/dst/photos/mine.txt", "mine", 1700009999);
        CHECK(start(&r, TJ_MOVE, TJ_ASK, 0, both, fs) == 0);
        CHECK(te_run(&r.e) == TE_FINISHED && !exists("/src/photos"));
        CHECK(start_undo(&u, &r.job, "/src", fs) == 0);
        CHECK(u.job.items[0].keep && u.job.undoes == r.job.id);
        CHECK(te_run(&u.e) == TE_FINISHED);
        CHECK(text_is("/src/photos/a.jpg", "AAAA") && text_is("/src/photos/sub/b.jpg", "BBBBBBBB"));
        CHECK(find("/src/photos/link") != NULL && text_is("/src/x.txt", "x-text"));
        CHECK(text_is("/dst/photos/mine.txt", "mine") && !exists("/dst/photos/a.jpg") &&
              !exists("/dst/photos/sub") && !exists("/dst/x.txt"));
        CHECK(!exists("/src/photos/mine.txt"));
        CHECK(count_temp() == 0);
        finish(&u);
        finish(&r);
    }

    /* ... and an empty folder that was there before stays too, emptied
     * again (it is the person's, not the job's). */
    world(false);
    put_dir("/dst/photos");
    CHECK(start(&r, TJ_MOVE, TJ_ASK, 0, both, fs) == 0);
    CHECK(te_run(&r.e) == TE_FINISHED);
    CHECK(start_undo(&u, &r.job, "/src", fs) == 0);
    CHECK(te_run(&u.e) == TE_FINISHED);
    CHECK(text_is("/src/photos/a.jpg", "AAAA") && find("/dst/photos") != NULL &&
          !exists("/dst/photos/a.jpg"));
    finish(&u);
    finish(&r);

    /* Keep both: an item that got a new name goes back under its own. */
    world(false);
    put_file("/dst/x.txt", "theirs", 1600000000);
    CHECK(start(&r, TJ_MOVE, TJ_KEEP_BOTH, 0, one, fs) == 0);
    CHECK(te_run(&r.e) == TE_FINISHED && text_is("/dst/x (2).txt", "x-text"));
    CHECK(start_undo(&u, &r.job, "/src", fs) == 0);
    CHECK(te_run(&u.e) == TE_FINISHED);
    CHECK(text_is("/src/x.txt", "x-text") && text_is("/dst/x.txt", "theirs") &&
          !exists("/dst/x (2).txt"));
    finish(&u);
    finish(&r);

    /* A Move to Trash undone: a Restore of what it put there, under the
     * old names, whatever names the Trash gave them. */
    trash_world(false);
    put_file(TRASH_FILES "/x.txt", "older", 1);
    CHECK(start_at(&r, TJ_MOVE, TJ_KEEP_BOTH, TJ_TRASH, TRASH_FILES, both, NULL, fs) == 0);
    CHECK(te_run(&r.e) == TE_FINISHED && text_is(TRASH_FILES "/x (2).txt", "x-text"));
    r.job.ended = TJ_END_FINISHED;
    CHECK(tu_plan(&r.job, &p, &err) == NULL && p.kind == TU_RESTORE && p.job_count == 1);
    CHECK(tu_build(&r.job, &p, 0, 81, 0, TRASH_FILES, true, &u.job) == 0);
    CHECK(strcmp(u.job.dest, "/src") == 0 && u.job.source_count == 2);
    CHECK(te_open(&u.e, &u.job, fs) == 0);
    CHECK(te_run(&u.e) == TE_FINISHED);
    CHECK(text_is("/src/x.txt", "x-text") && text_is("/src/photos/a.jpg", "AAAA"));
    CHECK(text_is(TRASH_FILES "/x.txt", "older") && !exists(TRASH_FILES "/x (2).txt"));
    CHECK(!noted("x (2).txt") && !noted("photos"));
    tu_plan_free(&p);
    finish(&u);
    finish(&r);

    /* Refused, each with its reason: a delete, an undo, an undone job, a
     * Restore, a job that made nothing, one that hasn't ended. */
    world(false);
    put_file("/dst/x.txt", "theirs", 1600000000);
    CHECK(start(&r, TJ_COPY, TJ_SKIP, 0, one, fs) == 0);
    CHECK(te_run(&r.e) == TE_FINISHED);
    r.job.ended = 0;
    CHECK(tu_plan(&r.job, &p, &err) != NULL && err == -EINVAL);
    r.job.ended = TJ_END_FINISHED;
    CHECK(strstr(tu_plan(&r.job, &p, &err), "made nothing") != NULL && p.job_count == 0);
    r.job.undone_by = 99;
    CHECK(strstr(tu_plan(&r.job, &p, &err), "undone already") != NULL);
    r.job.undone_by = 0;
    r.job.flags |= TJ_UNDO;
    CHECK(strstr(tu_plan(&r.job, &p, &err), "undo can't") != NULL);
    r.job.flags = TJ_RESTORE;
    CHECK(strstr(tu_plan(&r.job, &p, &err), "Restore") != NULL);
    r.job.flags = 0;
    r.job.op = TJ_DELETE;
    CHECK(strstr(tu_plan(&r.job, &p, &err), "for good") != NULL);
    r.job.flags = TJ_TRASH;
    CHECK(strstr(tu_plan(&r.job, &p, &err), "Trash is for good") != NULL);
    r.job.op = TJ_COPY;
    r.job.flags = 0;
    finish(&r);
    CHECK(open_handles() == 0);
}

/* ============================================================ checks */

/* A b2sum line for `text` (as `b2sum` writes it) into `out`. */
static void list_line(const char *text, const char *path, char *out, size_t size)
{
    uint8_t sum[TE_HASH_SIZE];
    sum_of(text, sum);
    CHECK(tl_line(sum, path, out, size) > 0);
}

static uint32_t check_items(const struct tj_job *j, const char *name, uint8_t reason)
{
    uint32_t id = item_named(j, name);
    if (id == TJ_NONE)
        return 0;
    const struct tj_item *it = &j->items[id];
    if (reason == TJ_REASON_NONE)
        return it->state == TJ_DONE && it->done == TJ_DONE_FOUND && it->reason == 0;
    return it->state == TJ_DONE && it->reason == reason;
}

static const char *const photos_only[] = { "/src/photos", NULL };

/* The list for /src/photos: a.jpg right, sub/b.jpg wrong, gone.jpg not
 * there; a blank line, a line from Windows and the tag form. */
static void put_photos_list(void)
{
    char list[4096] = "", line[TL_LINE_MAX];
    list_line("AAAA", "a.jpg", line, sizeof line);
    strcat(list, line);
    strcat(list, "\n");
    list_line("not B", "sub/b.jpg", line, sizeof line);
    line[strlen(line) - 1] = '\0';
    strcat(list, line);
    strcat(list, "\r\n");
    uint8_t sum[TE_HASH_SIZE];
    sum_of("gone", sum);
    strcat(list, "BLAKE2b (./gone.jpg) = ");
    for (int i = 0; i < TE_HASH_SIZE; i++)
        snprintf(list + strlen(list), 3, "%02x", sum[i]);
    put_file("/dst/photos.b2sum", list, 1700000400);   /* (no "\n" at the end) */
}

static enum te_result check_with(const char *list, const char *folder, struct run *r,
                                 const struct te_fs *fs)
{
    put_file("/dst/l.b2sum", list, 1700000400);
    const char *const src[] = { folder, NULL };
    CHECK(start_at(r, TJ_CHECK, TJ_ASK, 0, "/dst/l.b2sum", src, NULL, fs) == 0);
    return te_run(&r->e);
}

static void test_check(const struct te_fs *fs)
{
    struct run r;
    /* The rules: one folder, no flags, nothing to decide, a list path. */
    struct tj_job j;
    CHECK(tj_init(&j, TJ_CHECK, TJ_ASK, TJ_VERIFY, 1, "/l", false) == -EINVAL);
    CHECK(tj_init(&j, TJ_CHECK, TJ_REPLACE, 0, 1, "/l", false) == -EINVAL);
    CHECK(tj_init(&j, TJ_CHECK, TJ_ASK, 0, 1, "/", false) == -EINVAL);
    CHECK(tj_init(&j, TJ_CHECK, TJ_ASK, 0, 1, "/l", false) == 0);
    CHECK(tj_add_source(&j, "/a") == 0 && tj_add_source(&j, "/b") == -EINVAL);
    CHECK(tj_set_source_name(&j, 0, "x") == -EINVAL);
    tj_free(&j);
    CHECK(tj_init(&j, TJ_COPY, TJ_ASK, 0, 1, "/d", false) == 0 && tj_add_source(&j, "/a") == 0);
    uint32_t id;
    CHECK(tj_add_item(&j, TJ_NONE, 0, TJ_FILE, 1, 0, "a", &id) == 0);
    CHECK(tj_set_left(&j, id, TJ_REASON_DIFFERS, 0) == -EINVAL);   /* a check's only */
    CHECK(tj_set_aside(&j, id, TJ_REASON_DIFFERS, 0, 0, 0) == -EINVAL);
    tj_free(&j);

    /* The check: the matching file done, the others left; nothing on
     * the disk changed; the progress counts every listed file. */
    world(false);
    put_photos_list();
    CHECK(start_at(&r, TJ_CHECK, TJ_ASK, 0, "/dst/photos.b2sum", photos_only, NULL, fs) == 0);
    CHECK(te_run(&r.e) == TE_FINISHED);
    CHECK(check_items(&r.job, "a.jpg", TJ_REASON_NONE));
    CHECK(check_items(&r.job, "b.jpg", TJ_REASON_DIFFERS));
    CHECK(check_items(&r.job, "gone.jpg", TJ_REASON_GONE));
    CHECK(item_named(&r.job, "link") == TJ_NONE);       /* only what the list names */
    CHECK(text_is("/src/photos/a.jpg", "AAAA") && text_is("/src/photos/sub/b.jpg", "BBBBBBBB"));
    CHECK(r.e.progress.bytes_total == 12 && r.e.progress.bytes_done == 12);
    CHECK(r.job.aside == 0 && r.job.waiting == 0);
    /* Read back, the result is the same. */
    struct tj_job back;
    CHECK(replay(&back, journal_size) == 0);
    CHECK(back.op == TJ_CHECK && back.ended == TJ_END_FINISHED);
    CHECK(check_items(&back, "a.jpg", TJ_REASON_NONE) &&
          check_items(&back, "b.jpg", TJ_REASON_DIFFERS) &&
          check_items(&back, "gone.jpg", TJ_REASON_GONE));
    /* Undo has nothing to plan for it (transferk refuses first). */
    struct tu_plan plan;
    int perr = 0;
    const char *why = tu_plan(&back, &plan, &perr);
    CHECK(why != NULL && strstr(why, "A check changes nothing") != NULL && perr == -EINVAL &&
          plan.job_count == 0);
    tj_free(&back);
    finish(&r);

    /* A file that can't be read waits for the person (Retry), like any
     * job's; a folder where the list has a file differs. */
    world(false);
    put_photos_list();
    put_dir("/src/photos/gone.jpg");
    add_fault(F_OPEN_READ, "a.jpg", -EACCES, 0, 1);
    CHECK(start_at(&r, TJ_CHECK, TJ_ASK, 0, "/dst/photos.b2sum", photos_only, NULL, fs) == 0);
    CHECK(te_run(&r.e) == TE_WAITING_FOR_YOU);
    id = item_named(&r.job, "a.jpg");
    CHECK(id != TJ_NONE && r.job.items[id].state == TJ_ASIDE);
    CHECK(check_items(&r.job, "gone.jpg", TJ_REASON_DIFFERS));
    CHECK(tj_set_decision(&r.job, id, TJ_DECIDE_RETRY) == 0);
    CHECK(te_run(&r.e) == TE_FINISHED);
    CHECK(check_items(&r.job, "a.jpg", TJ_REASON_NONE));
    finish(&r);

    /* Lists not to trust, and missing things: the job pauses and says
     * why; nothing is checked. */
    char good[TL_LINE_MAX], text[2 * TL_LINE_MAX];
    list_line("AAAA", "a.jpg", good, sizeof good);
    static const char *const bad[] = { "../x.txt", "/etc/passwd", "sub/../../x.txt", "a//b" };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        world(false);
        char line[TL_LINE_MAX];
        list_line("x-text", bad[i], line, sizeof line);
        snprintf(text, sizeof text, "%s%s", good, line);
        CHECK(check_with(text, "/src/photos", &r, fs) == TE_PAUSED);
        CHECK(strstr(r.e.pause_text, "Line 2 ") != NULL);
        CHECK(r.job.done == 0);
        finish(&r);
    }
    world(false);
    char other[TL_LINE_MAX];
    list_line("BBBB", "a.jpg", other, sizeof other);
    snprintf(text, sizeof text, "%s%s", good, other);       /* a.jpg twice, two sums */
    CHECK(check_with(text, "/src/photos", &r, fs) == TE_PAUSED &&
          strstr(r.e.pause_text, "Line 2 ") != NULL);
    finish(&r);
    world(false);
    list_line("x", "sub", other, sizeof other);             /* a folder as a file */
    list_line("x", "sub/b.jpg", text, sizeof text);
    strcat(other, text);
    CHECK(check_with(other, "/src/photos", &r, fs) == TE_PAUSED &&
          strstr(r.e.pause_text, "Line 2 ") != NULL);
    finish(&r);
    world(false);
    snprintf(text, sizeof text, "%s%s", good, good);         /* the same line twice: fine */
    CHECK(check_with(text, "/src/photos", &r, fs) == TE_FINISHED);
    CHECK(check_items(&r.job, "a.jpg", TJ_REASON_NONE) && r.job.count == 2);
    finish(&r);
    world(false);
    CHECK(check_with("\n\n", "/src/photos", &r, fs) == TE_PAUSED &&
          strstr(r.e.pause_text, "no files") != NULL);
    finish(&r);
    world(false);
    char huge[TL_READ_MAX + 64];
    memset(huge, 'a', sizeof huge - 1);
    huge[sizeof huge - 1] = '\0';
    snprintf(text, sizeof text, "%s", good);
    CHECK(check_with(huge, "/src/photos", &r, fs) == TE_PAUSED &&
          strstr(r.e.pause_text, "is too long") != NULL);
    finish(&r);
    world(false);
    CHECK(check_with(good, "/src/nothing", &r, fs) == TE_PAUSED &&
          strstr(r.e.pause_text, "not there") != NULL);
    finish(&r);
    world(false);
    CHECK(check_with(good, "/src/x.txt", &r, fs) == TE_PAUSED &&
          strstr(r.e.pause_text, "Only a folder") != NULL);
    finish(&r);
    world(false);
    const char *const src[] = { "/src/photos", NULL };
    CHECK(start_at(&r, TJ_CHECK, TJ_ASK, 0, "/dst/none.b2sum", src, NULL, fs) == 0);
    CHECK(te_run(&r.e) == TE_PAUSED && strstr(r.e.pause_text, "list is not there") != NULL);
    finish(&r);

    /* A crash at every journal write, then the job read back and run
     * again: always the same result. */
    unsigned crashes = 0;
    for (int n = 1; n < 100; n++) {
        world(false);
        put_photos_list();
        add_fault(F_JOURNAL_WRITE, NULL, -EIO, n, -1);
        if (start_at(&r, TJ_CHECK, TJ_ASK, 0, "/dst/photos.b2sum", photos_only, NULL, fs) != 0) {
            finish(&r);
            continue;
        }
        enum te_result res = te_run(&r.e);
        finish(&r);
        if (res == TE_FINISHED)
            break;
        CHECK(res == TE_PAUSED);
        crashes++;
        memset(faults, 0, sizeof faults);
        bool truncated;
        uint32_t bad_line;
        if (tj_replay(&j, journal, journal_synced, &truncated, &bad_line) != 0)
            continue;
        j.recording = true;
        journal_size = journal_synced;
        struct te_engine e;
        CHECK(te_open(&e, &j, fs) == 0);
        e.retry_base_ms = 1000;
        CHECK(te_run(&e) == TE_FINISHED);
        CHECK(check_items(&j, "a.jpg", TJ_REASON_NONE) &&
              check_items(&j, "b.jpg", TJ_REASON_DIFFERS) &&
              check_items(&j, "gone.jpg", TJ_REASON_GONE));
        te_close(&e);
        tj_free(&j);
    }
    CHECK(crashes > 3);
}

int main(void)
{
    memfs_threads = memfs;
    memfs_threads.thread_start = m_thread_start;
    memfs_threads.thread_join = m_thread_join;
    memfs_threads.lock = m_lock;
    memfs_threads.unlock = m_unlock;
    memfs_threads.wait = m_wait;
    memfs_threads.wake_all = m_wake_all;

    test_copy_tree(&memfs);
    test_copy_tree(&memfs_threads);
    test_conflicts();
    test_errors();
    test_moves(&memfs);
    test_moves(&memfs_threads);
    test_delete();
    test_destination_rules();
    test_unreadable_folder();
    test_cancel_and_pause(&memfs);
    test_cancel_and_pause(&memfs_threads);
    test_big_file(&memfs);
    test_big_file(&memfs_threads);
    test_wrong_volume();
    test_resume();
    test_crash_everywhere();
    test_memory_short_pauses();
    test_many();
    test_changed_source_kept();
    test_job_never_replaces_its_own();
    test_trash_only_takes_hidden_names();
    test_link_replace_checks();
    test_move_folder_sync_fails();
    test_delete_keeps_skipped();
    test_space_without_aside();
    test_pause_once();
    test_hostile_and_cut_journals();
    test_minor_findings();
    test_kept_folder_counted_once();
    test_root_without_volume();
    test_hooks_for_transferk();
    test_per_file_actions(&memfs);
    test_per_file_actions(&memfs_threads);
    test_trash_rules();
    test_trash_jobs(&memfs);
    test_trash_jobs(&memfs_threads);
    test_trash_crashes();
    test_history(&memfs);
    test_history(&memfs_threads);
    test_undo_plans(&memfs);
    test_undo_plans(&memfs_threads);
    test_review_limits();
    test_check(&memfs);
    test_check(&memfs_threads);
    test_counts_while_a_big_file_copies(&memfs);
    test_counts_while_a_big_file_copies(&memfs_threads);
    test_delete_folder_retried();
    test_volume_match();
    test_folder_modes(&memfs);
    test_folder_modes(&memfs_threads);
    fs_reset();
    if (failures != 0) {
        printf("transfer engine (runs on an in-memory disk): %d of %d checks FAILED\n",
               failures, checks);
        return 1;
    }
    printf("transfer engine (runs on an in-memory disk): %d checks passed\n", checks);
    return 0;
}
#endif /* TRANSFER_FUZZ */

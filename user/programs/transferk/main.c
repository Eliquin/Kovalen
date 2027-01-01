/*
 * transferk - the person's transfer service (TR2; docs/TRANSFERS.md
 * sections 5 and 11; user/transfer/protocol.h is what programs send).
 *
 * Copies, moves and deletes for every program of the session, queued per
 * disk, each kept in a journal so it survives a crash or a power cut and
 * resumes. The queue and the rules are user/transfer/service.c; this file
 * is the Kovalen side of it (struct ts_os: ports, shared memory, the
 * journal folder, disks, threads) and the message loop.
 *
 * HOW PROGRAMS FIND IT. The desktop starts transferk as its child; we send
 * the desktop our port (WM_TRANSFER_PORT) and it hands the port, SEND
 * only, to programs that ask (WM_TRANSFER_CONNECT). No name is published:
 * a name is first come, first served. Every message is then checked here
 * by who the KERNEL says sent it (SYS_PORT_RECEIVE_WHO): the person's own
 * account only. An agent of the person may look at its own jobs and at
 * those wholly inside its folder grants (K1452), ask for a job inside
 * its folder grants (it waits for the person's yes in the Transfers
 * window), and pause or cancel its own (TR6; docs/TRANSFERS.md 16).
 *
 * WHERE THINGS ARE. Journals: /config/transfers/N.ktj (the person's own
 * configuration folder), N.paused beside a job the person paused (kept
 * across restarts). Replaced files go to the person's Trash.
 *
 * THE TRASH'S AUTO-DELETE (docs/TRANSFERS.md section 17). Every few
 * minutes, when the person chose an age in Settings > Storage > Trash
 * ([files] trash_auto_delete), the notes in the Trash are read and what
 * has been there longer becomes one Empty-Trash job (ts_trash_expire):
 * journaled before it starts, so a power cut midway resumes it, shown in
 * Transfers like any job.
 *
 * Usage:
 *   transferk                       as the desktop starts it
 *   transferk --test-port NAME [--config DIR] [--trash DIR]
 *                                   for tests: publish NAME (instead of
 *                                   telling the desktop), journals in DIR,
 *                                   the Trash at DIR (Files' self-test)
 *   transferk --selftest            a copy through the whole service
 */
#include "kovalen.h"
#include "fileops/fileops.h"
#include "transfer/engine_kovalen.h"
#include "transfer/service.h"
#include "wm/protocol.h"
#include "security.h"
#include "settings.h"
#include "system_prefs.h"
#include "lib/time.h"

#define AGENTS_LISTED       32          /* = the kernel's AGENTS_MAX       */

#define TICK_MS             (1000u / TX_PROGRESS_HZ)
#define CONFIG_DEFAULT      "/config/transfers"
#define SWEEP_FIRST_MS      (30u * 1000)        /* after start: let the session settle */
#define SWEEP_EVERY_MS      (5u * 60 * 1000)    /* then every 5 minutes; 1 h is the
                                                 * shortest age, so at most 5 min late */
#define SWEEP_ITEMS_MAX     256u                /* per job; the rest the next sweep */
#define SWEEP_AGAIN_MS      (30u * 1000)        /* after a limit's job: look again soon */

struct os_state {
    char    dir[FILE_PATH_MAX];         /* the journals                     */
    char    trash[FILE_PATH_MAX];       /* "" without one                   */
    mutex_t lock;
    int     instance;                   /* test mode: the folder's .lock, held for life; else -1 */
    /* K814: our program key (PROCESS_PROGRAM_KEY): every journal is sealed
     * with it, and only a journal that opens with it is ours. Under
     * key_lock: the jobs' threads refresh it (fresh_key). */
    uint8_t key[TS_SEAL_KEY_SIZE];
    /* ... for this folder: "real:" or "test:" and st.dir (transfer/seal.h,
     * review of K814: a test's journal doesn't open in the real folder). */
    char    scope[TS_SCOPE_MAX];
};

static struct os_state st;
static mutex_t key_lock;                /* (all zero: unlocked) */

/* Where the key comes from: the kernel; the selftest puts in its own to
 * see a key change handled. */
static te_key_source key_source = program_key;

/* The key now (te_kovalen asks it again while a job writes): kept as
 * ours too, so jobs made later and journals read later use it. */
static int fresh_key(uint8_t out[TS_SEAL_KEY_SIZE])
{
    int err = key_source(out);
    if (err == 0) {
        mutex_lock(&key_lock);
        memcpy(st.key, out, TS_SEAL_KEY_SIZE);
        mutex_unlock(&key_lock);
    }
    return err;
}

static void key_copy(uint8_t out[TS_SEAL_KEY_SIZE])
{
    mutex_lock(&key_lock);
    memcpy(out, st.key, TS_SEAL_KEY_SIZE);
    mutex_unlock(&key_lock);
}

/* Each job's journal as the last read or write left it (the review of
 * K814; engine_kovalen.h te_seal_mark). The slots are taken and given
 * back by the main thread only; a running job's thread writes only its
 * own slot's line. */
static int journal_path(uint64_t id, const char *ext, char *out);
#define MARKS_MAX (2 * TX_JOBS_MAX)
static struct {
    bool     used;
    uint64_t id;
    struct te_seal_mark mark;
} marks[MARKS_MAX];

static struct te_seal_mark *mark_of(uint64_t id, bool make)
{
    int free_slot = -1;
    for (int i = 0; i < MARKS_MAX; i++) {
        if (marks[i].used && marks[i].id == id)
            return &marks[i].mark;
        if (!marks[i].used && free_slot < 0)
            free_slot = i;
    }
    if (make && free_slot < 0) {
        /* All taken (a job dropped by a way that kept no journal): the
         * slots whose journal is gone are no one's now. */
        for (int i = 0; i < MARKS_MAX && free_slot < 0; i++) {
            char path[FILE_PATH_MAX];
            struct file_info info;
            if (journal_path(marks[i].id, "ktj", path) == 0 && file_stat(path, &info) == -ENOENT) {
                marks[i] = (typeof(marks[i])){ 0 };
                free_slot = i;
            }
        }
    }
    if (!make || free_slot < 0)
        return NULL;
    marks[free_slot].used = true;
    marks[free_slot].id = id;
    marks[free_slot].mark = (struct te_seal_mark){ 0 };
    return &marks[free_slot].mark;
}

static void mark_drop(uint64_t id)
{
    for (int i = 0; i < MARKS_MAX; i++)
        if (marks[i].used && marks[i].id == id)
            marks[i] = (typeof(marks[i])){ 0 };
}

/* ------------------------------------------------------------- paths -- */

static int journal_path(uint64_t id, const char *ext, char *out)
{
    int n = snprintf(out, FILE_PATH_MAX, "%s/%llu.%s", st.dir, (unsigned long long)id, ext);
    return n < 0 || n >= FILE_PATH_MAX ? -ENAMETOOLONG : 0;
}

/* "123.ktj" -> 123; 0 for anything else (job numbers start at 1). */
static uint64_t id_of(const char *name, const char *ext)
{
    uint64_t id = 0;
    const char *p = name;
    if (*p < '1' || *p > '9')
        return 0;
    for (; *p >= '0' && *p <= '9'; p++) {
        if (id > (UINT64_MAX - 9) / 10)
            return 0;
        id = id * 10 + (uint64_t)(*p - '0');
    }
    return *p == '.' && strcmp(p + 1, ext) == 0 ? id : 0;
}

/* ---------------------------------------------------------- the os -- */

static int os_send(void *ctx, int port, const void *msg, size_t size, int attach)
{
    (void)ctx;
    int err = port_send(port, msg, size, attach >= 0 ? attach : NO_HANDLE,
                        attach >= 0 ? RIGHT_READ : 0);
    return err == -EPIPE || err == -EBADF ? -EPIPE : err;
}

static void os_close(void *ctx, int handle)
{
    (void)ctx;
    if (handle >= 0)
        handle_close(handle);
}

static int os_share(void *ctx, const void *data, size_t size, int *handle)
{
    (void)ctx;
    int shm = shm_create(size);
    if (shm < 0)
        return shm;
    int err;
    void *map = shm_map(shm, MAP_READ | MAP_WRITE, &err);
    if (map == NULL) {
        handle_close(shm);
        return err;
    }
    memcpy(map, data, size);
    memory_unmap(map);
    *handle = shm;
    return 0;
}

static long os_read_shared(void *ctx, int handle, size_t max, char **out)
{
    (void)ctx;
    *out = NULL;
    long size = shm_size(handle);
    if (size < 0)
        return size;                    /* not shared memory */
    size_t want = (size_t)size < max ? (size_t)size : max;
    char *copy = malloc(want > 0 ? want : 1);
    if (copy == NULL)
        return -ENOMEM;
    int err = 0;
    void *map = want > 0 ? shm_map(handle, MAP_READ, &err) : NULL;
    if (want > 0 && map == NULL) {
        free(copy);
        return err;
    }
    if (want > 0) {
        memcpy(copy, map, want);
        memory_unmap(map);
    }
    *out = copy;
    return (long)want;
}

static int os_journals(void *ctx, uint64_t *ids, bool *paused, size_t max, size_t *count,
                       uint64_t *highest)
{
    (void)ctx;
    *count = 0;
    *highest = 0;
    int dir = file_open(st.dir, FILE_READ | FILE_DIRECTORY | FILE_NOFOLLOW);
    if (dir < 0)
        return dir == -ENOENT ? 0 : dir;
    struct file_entry e;
    int r;
    while ((r = dir_read(dir, &e)) == 1) {
        if (e.type != FILE_TYPE_FILE)
            continue;
        uint64_t id = id_of(e.name, "ktj");
        if (id == 0)
            continue;
        if (id > *highest)
            *highest = id;
        if (*count == max)
            continue;                   /* counted for `highest` only */
        char mark[FILE_PATH_MAX];
        struct file_info info;
        ids[*count] = id;
        paused[*count] = journal_path(id, "paused", mark) == 0 && file_stat(mark, &info) == 0;
        (*count)++;
    }
    handle_close(dir);
    return r < 0 ? r : 0;
}

/* A journal is ours only if it opens with our seal (K814; transfer/seal.h):
 * one planted, changed or from before the seal is refused (-EPROTO), and
 * the service leaves it alone and counts it. */
static int os_journal_read(void *ctx, uint64_t id, char **data, size_t *size)
{
    (void)ctx;
    *data = NULL;
    *size = 0;
    char path[FILE_PATH_MAX];
    int err = journal_path(id, "ktj", path);
    if (err < 0)
        return err;
    uint8_t key[TS_SEAL_KEY_SIZE];
    key_copy(key);
    struct te_seal_mark mark;
    err = te_kovalen_read_sealed(path, key, st.scope, id, data, size, &mark);
    secure_zero(key, sizeof key);
    if (err == 0) {
        struct te_seal_mark *m = mark_of(id, true);
        if (m == NULL) {
            free(*data);
            *data = NULL;
            *size = 0;
            return -ENOSPC;             /* (more journals than jobs: never) */
        }
        *m = mark;
    }
    if (err == -EPROTO)
        program_log(LOG_WARNING, "transferk: journal %llu is not sealed by this service "
                    "(planted, changed, or from before K814): left alone",
                    (unsigned long long)id);
    return err;
}

static int os_journal_remove(void *ctx, uint64_t id)
{
    (void)ctx;
    char path[FILE_PATH_MAX];
    if (journal_path(id, "paused", path) == 0)
        (void)file_delete(path);
    int err = journal_path(id, "ktj", path);
    if (err == 0)
        err = file_delete(path);
    if (err == 0 || err == -ENOENT)
        mark_drop(id);
    return err == -ENOENT ? 0 : err;
}

static int os_mark_paused(void *ctx, uint64_t id, bool paused)
{
    (void)ctx;
    char path[FILE_PATH_MAX];
    int err = journal_path(id, "paused", path);
    if (err < 0)
        return err;
    if (!paused) {
        err = file_delete(path);
        return err == -ENOENT ? 0 : err;
    }
    int h = file_open(path, FILE_WRITE | FILE_CREATE | FILE_NOFOLLOW);
    if (h < 0)
        return h;
    handle_close(h);
    return 0;
}

static int os_job_fs(void *ctx, uint64_t id, const struct te_fs **fs, void **owner)
{
    (void)ctx;
    char path[FILE_PATH_MAX];
    int err = journal_path(id, "ktj", path);
    if (err < 0)
        return err;
    struct te_kovalen *k = malloc(sizeof *k);
    if (k == NULL)
        return -ENOMEM;
    err = te_kovalen_init(k, path, st.trash[0] ? st.trash : NULL);
    /* Its mark: the journal as it was read or last written; none yet for
     * a new job (then no file may be there). */
    struct te_seal_mark *mark = err == 0 ? mark_of(id, true) : NULL;
    if (err == 0 && mark == NULL)
        err = -ENOSPC;
    if (err == 0) {
        uint8_t key[TS_SEAL_KEY_SIZE];
        key_copy(key);
        err = te_kovalen_seal(k, key, st.scope, id, mark, fresh_key);
        secure_zero(key, sizeof key);
    }
    if (err < 0) {
        free(k);
        return err;
    }
    *fs = &k->fs;
    *owner = k;
    return 0;
}

static void os_job_fs_free(void *ctx, void *owner)
{
    (void)ctx;
    te_kovalen_free(owner);
    free(owner);
}

/* The disk a path is on: its nearest existing folder's device, without a
 * partition number ("sata0p2" -> "sata0": partitions of one disk share
 * its heads). "" for a volume in memory. */
static int os_device_of(void *ctx, const char *path, char *out, size_t size)
{
    (void)ctx;
    char p[FILE_PATH_MAX];
    snprintf(p, sizeof p, "%s", path);
    struct fs_info info;
    for (;;) {
        if (fs_info(p, &info) == 0)
            break;
        char *slash = strrchr(p, '/');
        if (slash == NULL)
            return -ENOENT;
        if (slash == p) {
            if (p[1] == '\0')
                return -ENOENT;
            p[1] = '\0';
        } else
            *slash = '\0';
    }
    char device[sizeof info.device + 1];
    snprintf(device, sizeof device, "%.*s", (int)sizeof info.device, info.device);
    size_t n = strlen(device);
    size_t i = n;
    while (i > 0 && device[i - 1] >= '0' && device[i - 1] <= '9')
        i--;
    if (i > 1 && i < n && device[i - 1] == 'p' && device[i - 2] >= '0' && device[i - 2] <= '9')
        device[i - 1] = '\0';
    snprintf(out, size, "%s", device);
    return 0;
}

static int os_thread_start(void *ctx, int (*fn)(void *), void *arg, void **thread)
{
    (void)ctx;
    thread_t t;
    int err = thread_create(&t, fn, arg);
    if (err < 0)
        return err;
    *thread = (void *)(intptr_t)t;
    return 0;
}

static int os_thread_join(void *ctx, void *thread)
{
    (void)ctx;
    int code = 0;
    return thread_join((thread_t)(intptr_t)thread, &code);
}

static void os_lock(void *ctx) { (void)ctx; mutex_lock(&st.lock); }
static void os_unlock(void *ctx) { (void)ctx; mutex_unlock(&st.lock); }
static uint64_t os_now(void *ctx) { (void)ctx; return uptime_ms(); }

/* --------------------------------------------------- agents (TR6) -- */

/* An agent's folder grants, if it is one of the person's and running
 * (an agent paused or stopped asks for nothing, and its jobs are held). */
static int os_agent_folders(void *ctx, uint32_t agent, struct ts_grant *out, size_t max,
                            size_t *count)
{
    (void)ctx;
    static struct agent_info agents[AGENTS_LISTED];
    long n = agent_list(agents, AGENTS_LISTED);
    if (n < 0)
        return (int)n;
    bool active = false;
    for (long i = 0; i < n && i < AGENTS_LISTED; i++)
        if (agents[i].id == agent &&   /* (AGENT_LIST: only the person's own) */
            agents[i].state == AGENT_STATE_ACTIVE)
            active = true;
    if (!active)
        return -ESRCH;
    static struct agent_grant grants[AGENT_GRANTS_MAX];
    long g = agent_grants(agent, grants, AGENT_GRANTS_MAX);
    if (g < 0)
        return (int)g;
    size_t k = 0;
    for (long i = 0; i < g && i < AGENT_GRANTS_MAX && k < max; i++) {
        if (grants[i].kind != AGENT_GRANT_FOLDER || !(grants[i].rights & AGENT_RIGHT_READ))
            continue;
        /* A timed grant that has ended still shows until the kernel's next
         * round removes it; the kernel's own checks compare the time, so
         * do we (fresh review of TR6). */
        if (grants[i].expires_ms != 0 && grants[i].expires_ms <= uptime_ms())
            continue;
        grants[i].path[FILE_PATH_MAX - 1] = '\0';      /* (the kernel's; still) */
        if (strlcpy(out[k].path, grants[i].path, sizeof out[k].path) >= sizeof out[k].path)
            continue;
        out[k].write = (grants[i].rights & AGENT_RIGHT_WRITE) != 0;
        k++;
    }
    *count = k;
    return 0;
}

/* Is `path` reached from the folder `grant` as the kernel judges a
 * grant? The grant is opened without following a link and with
 * FILE_NO_LINKS, and `path` looked up beneath it: the kernel's BENEATH
 * lookup refuses a link (-ELOOP) and a mount point (-EXDEV) on the way,
 * as the engine's own lookups do. */
static int os_beneath(void *ctx, const char *grant, const char *path)
{
    (void)ctx;
    size_t n = strlen(grant);
    const char *rel = strcmp(grant, "/") == 0 ? path + 1 : path + n;
    while (*rel == '/')
        rel++;
    if (*rel == '\0')
        rel = ".";
    int h = file_open(grant, FILE_READ | FILE_DIRECTORY | FILE_NOFOLLOW | FILE_NO_LINKS);
    if (h < 0)
        return h;
    struct file_details d;
    int err = file_details_beneath(h, rel, false, &d);
    handle_close(h);
    return err;
}

/* The person's [agents] requests setting, read each time (it may change). */
static bool os_agents_may_ask(void *ctx)
{
    (void)ctx;
    struct system_prefs p;
    struct settings *s = settings_open(SYSTEM_PREFS_DOMAIN);
    system_prefs_read(s, &p);           /* NULL reads as the defaults */
    settings_close(s);
    return p.agent_requests != SYSTEM_AGENTS_NEVER;
}

/* K1433: an agent rule refused an agent's request: into its action record
 * (the kernel checks it was this agent's message, one record each). */
static void os_agent_refused(void *ctx, uint32_t agent, int64_t pid, int status,
                             const char *what, const char *rule)
{
    (void)ctx;
    agent_service_refused(agent, pid, status, what, rule);
}

static const struct ts_os the_os = {
    .send = os_send, .close = os_close, .share = os_share, .read_shared = os_read_shared,
    .journals = os_journals, .journal_read = os_journal_read,
    .journal_remove = os_journal_remove, .mark_paused = os_mark_paused,
    .job_fs = os_job_fs, .job_fs_free = os_job_fs_free, .device_of = os_device_of,
    .thread_start = os_thread_start, .thread_join = os_thread_join,
    .lock = os_lock, .unlock = os_unlock, .now_ms = os_now,
    .agent_folders = os_agent_folders, .beneath = os_beneath,
    .agents_may_ask = os_agents_may_ask, .agent_refused = os_agent_refused,
};

/* -------------------------------------------------------------- set up -- */

/* Is another transferk of this account already serving (normal mode)?
 * The one with the lowest process id serves; any later one stops (3).
 * Only running programs from the boot image (/bin/transferk) count: an
 * installed program that calls itself transferk can't block the real one.
 * Why not a lock file held open for life, as in test mode: an open file
 * under /config pins it, and Keep files could then not move /home and
 * /config onto the encrypted volume (the full test, 27 December 2026:
 * "busy now", and the accounts of that session were lost; K822). */
static bool another_transferk(uint32_t uid)
{
    static struct process_entry list[PROCESS_LIST_MAX];
    long n = process_list(list, PROCESS_LIST_MAX);
    if (n < 0)
        return false;                   /* can't tell: serve (the desktop starts one) */
    int64_t me = getpid();
    for (long i = 0; i < n && i < PROCESS_LIST_MAX; i++) {
        const struct process_entry *e = &list[i];
        if (e->pid != me && e->pid < me && e->uid == uid &&
            e->state == PROCESS_ENTRY_RUNNING && (e->flags & PROCESS_ENTRY_SYSTEM) != 0 &&
            strncmp(e->name, "transferk", sizeof e->name) == 0)
            return true;
    }
    return false;
}

/* `file_lock`: the folder's .lock held for life (test mode and the
 * selftest, each on a folder of its own); else the process rule above. */
/* Our program key (K814): asked again while the kernel says "not yet"
 * (the random generator before its first key; the store busy), up to
 * KEY_WAIT_MS. Without it nothing can be sealed or opened: no service. */
#define KEY_WAIT_MS   30000u
#define KEY_PAUSE_MS  250u

static int get_key(void)
{
    uint64_t until = uptime_ms() + KEY_WAIT_MS;
    for (;;) {
        int err = key_source(st.key);
        if (err != -EAGAIN || uptime_ms() >= until)
            return err;
        sleep_ms(KEY_PAUSE_MS);
    }
}

/* An absolute path in its one spelling: no "//", "." or ".." part, no
 * '/' at the end - so the scope names one folder one way. */
static bool clean_path(const char *p)
{
    if (p[0] != '/' || p[1] == '\0')
        return false;
    for (const char *part = p + 1;;) {
        const char *end = strchr(part, '/');
        size_t n = end != NULL ? (size_t)(end - part) : strlen(part);
        if (n == 0 || (n == 1 && part[0] == '.') || (n == 2 && part[0] == '.' && part[1] == '.'))
            return false;
        if (end == NULL)
            return true;
        part = end + 1;
    }
}

static int set_up(const char *dir, const char *trash, bool file_lock)
{
    memset(&st, 0, sizeof st);         /* an all-zero mutex is unlocked */
    memset(marks, 0, sizeof marks);
    st.instance = -1;
    int key_err = get_key();
    if (key_err < 0) {
        program_log(LOG_PROBLEM, "transferk: no program key to seal its journals with: %s",
                    error_name(key_err));
        return key_err;
    }
    if (strlen(dir) >= sizeof st.dir || !clean_path(dir))
        return -EINVAL;
    snprintf(st.dir, sizeof st.dir, "%s", dir);
    snprintf(st.scope, sizeof st.scope, "%s:%s", file_lock ? "test" : "real", dir);
    int err = dir_create(st.dir);
    if (err < 0 && err != -EEXIST)
        return err;
    /* One transferk per journal folder: two would resume the same jobs.
     * The lock goes with the program (its handle closes at the end), so a
     * crashed one never blocks the next. In normal mode the process rule
     * does this (another_transferk), and nothing is held open. */
    if (file_lock) {
        char lock_path[FILE_PATH_MAX];
        if (snprintf(lock_path, sizeof lock_path, "%s/.lock", st.dir) >= (int)sizeof lock_path)
            return -ENAMETOOLONG;
        st.instance = file_open(lock_path, FILE_WRITE | FILE_CREATE | FILE_NOFOLLOW);
        if (st.instance < 0)
            return st.instance;
        err = file_lock_try(st.instance, FILE_LOCK_EXCLUSIVE, 0, 0);
        if (err < 0) {
            handle_close(st.instance);
            st.instance = -1;
            return err == -EAGAIN ? -EBUSY : err;
        }
    }
    /* The Trash for replaced files (owner's choice); without one (no
     * home: a test account) a replace replaces in one step. */
    if (trash != NULL && (strlen(trash) >= sizeof st.trash || trash[0] != '/'))
        return -EINVAL;
    if (trash != NULL)
        snprintf(st.trash, sizeof st.trash, "%s", trash);
    if ((trash == NULL && trash_folder(st.trash) < 0) || trash_prepare(st.trash) < 0) {
        program_log(LOG_INFO, "transferk: no Trash; replaced files are not kept");
        st.trash[0] = '\0';
    }
    return 0;
}

/* One message waiting on `port` (up to `ms`): to the service. */
static int serve_one(struct ts_service *s, int port, uint64_t ms)
{
    uint8_t buf[PORT_MESSAGE_MAX];
    struct port_message_who info;
    long n = port_receive_who(port, buf, sizeof buf, &info, ms);
    if (n == -ETIMEDOUT)
        return 0;
    if (n < 0)
        return (int)n;
    struct ts_who who = { .pid = info.sender_pid, .uid = info.sender_uid,
                          .agent = info.sender_agent };
    ts_message(s, buf, (size_t)n, &who, info.handle);
    return 1;
}

/* ----------------------------------------------- the Trash's auto-delete -- */

struct sweep_list {
    char (*names)[FILE_NAME_MAX];
    uint32_t count;
};

static bool sweep_found(void *arg, const char *name)
{
    struct sweep_list *l = arg;
    if (l->count >= SWEEP_ITEMS_MAX)
        return false;
    snprintf(l->names[l->count++], FILE_NAME_MAX, "%s", name);
    return l->count < SWEEP_ITEMS_MAX;
}

/* Where the next sweep reads the Trash's notes from (trash_expired):
 * kept only when a sweep's job was made, or nothing was found - a sweep
 * refused (-EBUSY) reads the same notes again next time. */
static uint32_t sweep_from;
static uint32_t sweep_notes_max = TRASH_SWEEP_NOTES_MAX;    /* (the self-test lowers it) */

/* One sweep with age `age` seconds at `now`: the job's number in *job
 * (0 if nothing was old enough). 0, or why not (-EBUSY: another Trash
 * job waits; the next sweep tries again). */
static int sweep_trash(struct ts_service *s, uint32_t age, int64_t now, uint64_t *job)
{
    *job = 0;
    if (st.trash[0] == '\0' || s->trash_files[0] == '\0' || age == 0)
        return 0;
    static char names[SWEEP_ITEMS_MAX][FILE_NAME_MAX];     /* (main thread only) */
    struct sweep_list l = { .names = names, .count = 0 };
    uint32_t from = sweep_from;
    int found = trash_expired(st.trash, now, age, &from, sweep_notes_max, sweep_found, &l);
    if (found < 0)
        return found == -ENOENT ? 0 : found;
    if (l.count == 0) {
        sweep_from = from;
        return 0;
    }
    const char *list[SWEEP_ITEMS_MAX];
    for (uint32_t i = 0; i < l.count; i++)
        list[i] = names[i];
    int err = ts_trash_expire(s, list, l.count, job);
    if (err == 0)
        sweep_from = from;
    if (err == 0)
        program_log(LOG_INFO, "transferk: auto-delete: %u item%s older than the Trash's "
                    "limit (job %llu)", l.count, l.count == 1 ? "" : "s",
                    (unsigned long long)*job);
    return err;
}

/*
 * THE TRASH'S LIMITS (K895; docs/TRANSFERS.md 17): "when the disk is low"
 * (as Windows' Storage Sense) and a size limit (as the Recycle Bin's).
 * Both off unless the person chose them in Settings > Storage > Trash
 * (person-only). When the Trash's volume has less free space than the
 * chosen share, or the Trash holds more than the chosen size, the items
 * with the oldest notes go first, one job of at most SWEEP_ITEMS_MAX
 * items, until what they hold covers the shortfall. Only items whose
 * date in the Trash is known are ever chosen (trash_oldest), so nothing
 * the age rule keeps for ever goes here either. Every item is logged
 * with its date and size before its job is made; the Transfers window
 * shows the job like the age rule's.
 */
#define LIMIT_NOTES_MAX     16384u      /* notes read per look (oldest of these)  */
#define LIMIT_WALK_ENTRIES  1000000u    /* entries counted for the Trash's size   */
#define LIMIT_ITEM_ENTRIES  100000u     /* ... and for one item, per look         */

struct trash_limits {
    uint32_t low_percent;               /* 0: never                               */
    uint64_t max_bytes;                 /* 0: no limit                            */
    uint64_t volume_total, volume_free; /* the Trash's volume (fs_info)           */
};

static uint32_t limit_notes_max = LIMIT_NOTES_MAX;     /* (the self-test lowers it) */

/* How many bytes the limits want freed now (0: none), and why, in words
 * for the log. A Trash whose size couldn't all be counted is judged by
 * what was counted: it is at least that big, so nothing is deleted on a
 * guess. */
static uint64_t limits_shortfall(const struct trash_limits *l, const char *files,
                                 char *why, size_t why_size)
{
    uint64_t need = 0;
    why[0] = '\0';
    if (l->low_percent != 0 && l->volume_total != 0) {
        uint64_t want = l->volume_total / 100 * l->low_percent;
        if (l->volume_free < want) {
            need = want - l->volume_free;
            snprintf(why, why_size, "free space under %u%%", l->low_percent);
        }
    }
    if (l->max_bytes != 0) {
        uint64_t size = 0;
        uint32_t budget = LIMIT_WALK_ENTRIES;
        bool partial = false;
        if (trash_tree_bytes(files, &budget, &size, &partial) == 0 && size > l->max_bytes &&
            size - l->max_bytes > need) {
            need = size - l->max_bytes;
            snprintf(why, why_size, "the Trash over its limit of %llu MB",
                     (unsigned long long)(l->max_bytes >> 20));
        }
    }
    return need;
}

/* One look with limits `l` at `now`: the job's number in *job (0 if
 * nothing had to go). 0, or why not (-EBUSY: another Trash job waits; the
 * next look tries again). */
static int limit_sweep(struct ts_service *s, const struct trash_limits *l, int64_t now,
                       uint64_t *job)
{
    *job = 0;
    if (st.trash[0] == '\0' || s->trash_files[0] == '\0' ||
        (l->low_percent == 0 && l->max_bytes == 0) || now <= 0)
        return 0;
    char why[64];
    uint64_t need = limits_shortfall(l, s->trash_files, why, sizeof why);
    if (need == 0)
        return 0;
    static struct trash_aged aged[SWEEP_ITEMS_MAX];             /* (main thread only) */
    bool partial = false;
    int found = trash_oldest(st.trash, now, aged, SWEEP_ITEMS_MAX, limit_notes_max, &partial);
    if (found < 0)
        return found == -ENOENT ? 0 : found;
    /* Oldest first until what they hold covers the shortfall. An item
     * whose size could not all be counted holds at least what was: it is
     * taken, and the look stops there (the next one measures again). */
    const char *list[SWEEP_ITEMS_MAX];
    uint64_t sizes[SWEEP_ITEMS_MAX];
    uint32_t count = 0;
    uint64_t freed = 0;
    for (int i = 0; i < found && freed < need; i++) {
        char item[FILE_PATH_MAX];
        if (path_join(s->trash_files, aged[i].name, item) < 0)
            continue;
        uint64_t bytes = 0;
        uint32_t budget = LIMIT_ITEM_ENTRIES;
        bool cut = false;
        if (trash_tree_bytes(item, &budget, &bytes, &cut) < 0)
            continue;                   /* gone meanwhile */
        list[count] = aged[i].name;
        sizes[count++] = bytes;
        freed += bytes;
        if (cut)
            break;
    }
    if (count == 0)
        return 0;                       /* nothing with a known date to take */
    int err = ts_trash_expire(s, list, count, job);
    if (err < 0)
        return err;
    program_log(LOG_INFO, "transferk: auto-delete (%s): %u item%s, %llu bytes, oldest first "
                "(job %llu)%s", why, count, count == 1 ? "" : "s", (unsigned long long)freed,
                (unsigned long long)*job, partial ? "; more notes than one look reads" : "");
    for (uint32_t i = 0; i < count; i++) {
        struct date_time dt;
        time_from_unix(aged[i].when, &dt);
        program_log(LOG_INFO, "transferk: auto-delete: %s (in the Trash since "
                    "%04d-%02u-%02u %02u:%02u UTC, %llu bytes)", list[i], (int)dt.year,
                    dt.month, dt.day, dt.hour, dt.minute, (unsigned long long)sizes[i]);
    }
    return 0;
}

/* The sweep as the loop runs it: the person's settings, read now. True
 * when a limit's job was made (the loop looks again sooner: the job may
 * not have freed enough). */
static bool sweep_now(struct ts_service *s)
{
    uint32_t age = system_trash_age_load();
    struct trash_limits l = { 0 };
    system_trash_limits_load(&l.low_percent, &l.max_bytes);
    int64_t now = 0;
    if ((age == 0 && l.low_percent == 0 && l.max_bytes == 0) || unix_time(&now) < 0 || now <= 0)
        return false;                   /* never, or the clock is unknown */
    uint64_t job;
    int err = age != 0 ? sweep_trash(s, age, now, &job) : 0;
    if (err < 0 && err != -EBUSY)
        program_log(LOG_PROBLEM, "transferk: auto-delete: %s", error_name(err));
    if (l.low_percent == 0 && l.max_bytes == 0)
        return false;
    if (l.low_percent != 0) {
        struct fs_info fi;
        if (fs_info(st.trash, &fi) < 0)
            l.low_percent = 0;          /* free space unknown: that rule waits */
        else
            l.volume_total = fi.total_bytes, l.volume_free = fi.free_bytes;
    }
    err = limit_sweep(s, &l, now, &job);
    if (err < 0 && err != -EBUSY)
        program_log(LOG_PROBLEM, "transferk: auto-delete (limits): %s", error_name(err));
    return err == 0 && job != 0;
}

/* The message loop, until the desktop that started us is gone (`desktop`
 * its port, or -1 in test mode): then the session is over, and the jobs
 * wait in their journals for the next one. The desktop's port is watched
 * in the same wait as ours: the kernel reports HANDLE_HUNG_UP on a send
 * handle as soon as its receiver is gone (abi/syscall.h), so a desktop
 * that crashed or was stopped takes transferk with it at once - not up
 * to a ping later, which left a stray transferk (its memory, a process)
 * behind it for 2 s. */
static int serve(struct ts_service *s, int port, int desktop)
{
    uint64_t next_tick = uptime_ms() + TICK_MS;
    uint64_t next_sweep = uptime_ms() + SWEEP_FIRST_MS;
    for (;;) {
        uint64_t now = uptime_ms();
        struct handle_wait w[2] = {
            { .handle = port, .wanted = HANDLE_READABLE },
            { .handle = desktop, .wanted = 0 },     /* hang-ups only */
        };
        long n = handle_wait(w, desktop >= 0 ? 2 : 1, next_tick > now ? next_tick - now : 0);
        if (n < 0) {
            program_log(LOG_PROBLEM, "transferk: can't wait: %s", error_name((int)n));
            return (int)n;
        }
        if (desktop >= 0 && (w[1].ready & (HANDLE_HUNG_UP | HANDLE_INVALID)) != 0) {
            program_log(LOG_INFO, "transferk: the desktop has ended; stopping");
            return 0;
        }
        if ((w[0].ready & (HANDLE_HUNG_UP | HANDLE_INVALID)) != 0) {
            program_log(LOG_PROBLEM, "transferk: its own port is gone");
            return -EPIPE;
        }
        if ((w[0].ready & HANDLE_READABLE) != 0) {
            int r = serve_one(s, port, 0);
            if (r < 0) {
                program_log(LOG_PROBLEM, "transferk: can't receive: %s", error_name(r));
                return r;
            }
        }
        if (uptime_ms() >= next_tick) {
            ts_tick(s);
            next_tick = uptime_ms() + TICK_MS;
        }
        if (uptime_ms() >= next_sweep) {
            bool more = sweep_now(s);
            next_sweep = uptime_ms() + (more ? SWEEP_AGAIN_MS : SWEEP_EVERY_MS);
        }
    }
}

/* Our port to the desktop; *desktop keeps the desktop's port, watched
 * for its hang-up (serve). */
static int tell_desktop(int port, int *desktop)
{
    *desktop = port_lookup("desktop");
    if (*desktop < 0)
        return *desktop;
    struct wm_transfer_port m = { .header = { .type = WM_TRANSFER_PORT }, .version = TX_VERSION };
    return port_send(*desktop, &m, sizeof m, port, RIGHT_SEND | RIGHT_TRANSFER);
}

/* ------------------------------------------------------------ selftest -- */

/* The whole service in one process: our own port plays transferk's, a
 * second one the program's. A small tree is copied with Ask, one file
 * meets a conflict, KEEP_BOTH is decided, and the result is checked
 * byte for byte. */
static int write_file(const char *path, const char *text)
{
    return file_save_atomic(path, text, strlen(text));
}

static bool same_text(const char *path, const char *text)
{
    char buf[64];
    int h = file_open(path, FILE_READ);
    if (h < 0)
        return false;
    long n = file_read(h, buf, sizeof buf);
    handle_close(h);
    return n == (long)strlen(text) && memcmp(buf, text, (size_t)n) == 0;
}

static struct tx_reply last_reply;
static struct tx_progress last_progress;
static bool have_progress;
static bool pump_keep_attach;           /* keep a reply's memory: pump_attach */
static int pump_attach = -1;

/* Receive what the service sent the "program", serving the service
 * meanwhile, until a reply to `request` (or progress, request 0). */
static bool pump(struct ts_service *s, int svc, int me, uint32_t request, uint64_t ms)
{
    uint64_t until = uptime_ms() + ms;
    while (uptime_ms() < until) {
        (void)serve_one(s, svc, 0);
        ts_tick(s);
        uint8_t buf[PORT_MESSAGE_MAX];
        struct port_message_info info;
        long n = port_receive(me, buf, sizeof buf, &info, 20);
        if (n < (long)sizeof(struct tx_header))
            continue;
        struct tx_header h;
        memcpy(&h, buf, sizeof h);
        bool keep = pump_keep_attach && h.type == TX_EV_REPLY && h.request == request &&
                    n == sizeof last_reply;
        if (info.handle >= 0 && !keep)
            handle_close(info.handle);
        if (h.type == TX_EV_REPLY && n == sizeof last_reply) {
            memcpy(&last_reply, buf, sizeof last_reply);
            if (keep)
                pump_attach = info.handle;
            if (h.request == request)
                return true;
        } else if (h.type == TX_EV_PROGRESS && n == sizeof last_progress) {
            memcpy(&last_progress, buf, sizeof last_progress);
            have_progress = true;
            if (request == 0)
                return true;
        }
    }
    return false;
}

/* The self-test's raw job: `count` sources and, for a Restore, their
 * names, laid out as tc_job_new_named does. The reply's status. */
static int selftest_job(struct ts_service *s, int svc, int mine, uint32_t request, uint8_t op,
                        uint8_t conflict, uint32_t flags, const char *dest,
                        const char *const *sources, const char *const *names, uint32_t count,
                        uint64_t *job)
{
    static char text[4096];
    struct tx_paths head = { .count = count };
    size_t used = sizeof head;
    used += (size_t)snprintf(text + used, sizeof text - used, "%s", dest) + 1;
    for (uint32_t i = 0; i < count && used < sizeof text; i++)
        used += (size_t)snprintf(text + used, sizeof text - used, "%s", sources[i]) + 1;
    for (uint32_t i = 0; names != NULL && i < count && used < sizeof text; i++)
        used += (size_t)snprintf(text + used, sizeof text - used, "%s", names[i]) + 1;
    if (used >= sizeof text)
        return -E2BIG;
    head.bytes = (uint32_t)(used - sizeof head);
    memcpy(text, &head, sizeof head);
    int shm = -1;
    if (os_share(NULL, text, used, &shm) < 0)
        return -ENOMEM;
    struct tx_job_new jn = { .header = { .type = TX_JOB_NEW, .version = TX_VERSION,
                                         .request = request },
                             .op = op, .conflict = conflict, .named = names != NULL,
                             .flags = flags };
    int err = port_send(svc, &jn, sizeof jn, shm, RIGHT_READ);
    handle_close(shm);
    if (err < 0 || !pump(s, svc, mine, request, 2000))
        return err < 0 ? err : -ETIMEDOUT;
    if (last_reply.status != 0)
        printf("transferk selftest: job refused: %d, rule %u, \"%s\"\n", last_reply.status,
               last_reply.rule, last_reply.text);
    *job = last_reply.job;
    return last_reply.status;
}

/* Wait (pumping) until progress says `job` reached `state`. */
static bool selftest_reaches(struct ts_service *s, int svc, int mine, uint64_t job, uint8_t state)
{
    for (int i = 0; i < 200; i++)
        if (pump(s, svc, mine, 0, 50) && last_progress.job == job && last_progress.state == state)
            return true;
    return false;
}

/* TX_FILTER_TOPS of `job`: "top:name|..." into `out` ("" if refused). */
static void selftest_tops(struct ts_service *s, int svc, int mine, uint32_t request,
                          uint64_t job, char *out, size_t size)
{
    out[0] = '\0';
    struct tx_files m = { .header = { .type = TX_FILES, .version = TX_VERSION,
                                      .request = request },
                          .job = job, .filter = TX_FILTER_TOPS };
    if (port_send(svc, &m, sizeof m, NO_HANDLE, 0) < 0)
        return;
    pump_keep_attach = true;
    bool answered = pump(s, svc, mine, request, 2000);
    pump_keep_attach = false;
    int h = pump_attach;
    pump_attach = -1;
    if (!answered || last_reply.status != 0 || h < 0) {
        if (h >= 0)
            handle_close(h);
        return;
    }
    int err;
    const uint8_t *map = shm_map(h, MAP_READ, &err);
    if (map != NULL) {
        struct tx_files_head head;
        memcpy(&head, map, sizeof head);
        for (uint32_t i = 0; i < head.count && i < 16; i++) {
            struct tx_file_record r;
            memcpy(&r, map + sizeof head + i * sizeof r, sizeof r);
            r.name[sizeof r.name - 1] = '\0';
            size_t used = strlen(out);
            snprintf(out + used, size - used, "%s%u:%s", i ? "|" : "", r.top, r.name);
        }
        memory_unmap((void *)map);
    }
    handle_close(h);
}

/* The selftest's key source: what test_key_now holds. */
static uint8_t test_key_now[TS_SEAL_KEY_SIZE];

static int test_key(uint8_t out[TS_SEAL_KEY_SIZE])
{
    memcpy(out, test_key_now, TS_SEAL_KEY_SIZE);
    return 0;
}

/* A file's bytes (at most `max`): its size, or a negative errno. */
static long slurp(const char *path, char *out, size_t max)
{
    int h = file_open(path, FILE_READ | FILE_NOFOLLOW);
    if (h < 0)
        return h;
    long got = 0;
    for (;;) {
        long n = file_read(h, out + got, max - (size_t)got);
        if (n <= 0) {
            if (n < 0)
                got = n;
            break;
        }
        got += n;
        if ((size_t)got == max)
            break;
    }
    handle_close(h);
    return got;
}

/* One append through a fresh te_kovalen for job `id` at `path` (as the
 * service makes one per run of a job): its answer. */
static int append_as_job(const char *path, uint64_t id, struct te_seal_mark *mark,
                         const char *text, bool key_changes_after_first)
{
    struct te_kovalen *k = malloc(sizeof *k);
    if (k == NULL)
        return -ENOMEM;
    int err = te_kovalen_init(k, path, NULL);
    uint8_t key[TS_SEAL_KEY_SIZE];
    key_copy(key);
    if (err == 0)
        err = te_kovalen_seal(k, key, st.scope, id, mark, fresh_key);
    if (err == 0)
        err = k->fs.journal_write(k->fs.ctx, text, strlen(text));
    if (err == 0 && key_changes_after_first) {
        test_key_now[0] ^= 0x5a;            /* the store's master changed */
        k->key_checked_ms = 0;              /* (asked again now, not in a second) */
        err = k->fs.journal_write(k->fs.ctx, "after\n", 6);
    }
    te_kovalen_free(k);
    free(k);
    return err;
}

/* The review of K814: a journal put back to an older sealed copy, or a
 * file at a new job's number, isn't appended to; a key that changes while
 * a job writes seals the journal afresh with the new one. */
static int seal_checks(const char *cfg)
{
    int failures = 0;
#define CHECK(c, what) do { if (!(c)) { printf("FAIL: %s\n", what); failures++; } } while (0)
    te_key_source saved_source = key_source;
    uint8_t saved_key[TS_SEAL_KEY_SIZE];
    key_copy(saved_key);
    memcpy(test_key_now, saved_key, sizeof test_key_now);
    key_source = test_key;
    char path[FILE_PATH_MAX];
    snprintf(path, sizeof path, "%s/900.ktj", cfg);
    static char v1[4096], now[4096];
    char *records = NULL;
    size_t size = 0;
    struct te_seal_mark mark = { 0 };
    CHECK(append_as_job(path, 900, &mark, "one\n", false) == 0 && mark.known, "written, marked");
    long v1_size = slurp(path, v1, sizeof v1);
    CHECK(v1_size > 0 && append_as_job(path, 900, &mark, "two\n", false) == 0,
          "appended by the next run");
    /* Put back to the copy after "one": the next append is refused, the
     * file stays as it was put. */
    CHECK(v1_size > 0 && file_save_atomic(path, v1, (size_t)v1_size) == 0, "rolled back");
    CHECK(append_as_job(path, 900, &mark, "three\n", false) == -EPROTO, "a roll back refused");
    CHECK(slurp(path, now, sizeof now) == v1_size && memcmp(now, v1, (size_t)v1_size) == 0,
          "... and left alone");
    /* A file at a new job's number. */
    struct te_seal_mark none = { 0 };
    CHECK(append_as_job(path, 900, &none, "x\n", false) == -EEXIST, "a file at a new number");
    /* K1457: a write that reported an error but reached the disk whole
     * (the mark still the one before it, its seal pending): appended to,
     * not refused for good. One that didn't land: the file's own seal
     * still counts. A roll back stays refused, pending or not. */
    mark = (struct te_seal_mark){ 0 };
    CHECK(file_delete(path) == 0, "a fresh journal (K1457)");
    CHECK(append_as_job(path, 900, &mark, "one\n", false) == 0, "one");
    long one_size = slurp(path, v1, sizeof v1);
    struct te_seal_mark before = mark;
    CHECK(append_as_job(path, 900, &mark, "two\n", false) == 0, "two");
    struct te_seal_mark landed = before;
    landed.pending = true;
    memcpy(landed.pending_line, mark.line, sizeof landed.pending_line);
    CHECK(append_as_job(path, 900, &landed, "three\n", false) == 0 && !landed.pending,
          "a write that erred but landed: appended to");
    landed.pending = true;
    memset(landed.pending_line, 'x', sizeof landed.pending_line);
    CHECK(append_as_job(path, 900, &landed, "four\n", false) == 0 && !landed.pending,
          "a write that erred and didn't land: the file's seal counts");
    records = NULL;
    size = 0;
    CHECK(te_kovalen_read_sealed(path, saved_key, st.scope, 900, &records, &size, NULL) == 0 &&
          size == 19 && memcmp(records, "one\ntwo\nthree\nfour\n", 19) == 0,
          "every record there once");
    free(records);
    records = NULL;
    CHECK(one_size > 0 && file_save_atomic(path, v1, (size_t)one_size) == 0, "rolled back");
    landed.pending = true;
    memcpy(landed.pending_line, before.line, sizeof landed.pending_line);
    landed.pending_line[0] ^= 1;        /* a pending seal that isn't the file's */
    CHECK(append_as_job(path, 900, &landed, "five\n", false) == -EPROTO,
          "a roll back refused with a pending seal too");
    /* The key changes while the job writes: sealed afresh with the new
     * one, which the next start will have. */
    mark = (struct te_seal_mark){ 0 };
    CHECK(file_delete(path) == 0, "a fresh journal");
    CHECK(append_as_job(path, 900, &mark, "one\n", true) == 0, "written across a key change");
    uint8_t new_key[TS_SEAL_KEY_SIZE];
    memcpy(new_key, test_key_now, sizeof new_key);
    records = NULL;
    size = 0;
    CHECK(te_kovalen_read_sealed(path, new_key, st.scope, 900, &records, &size, NULL) == 0 &&
          size == 10 && memcmp(records, "one\nafter\n", 10) == 0,
          "the whole journal opens with the new key");
    free(records);
    records = NULL;
    CHECK(te_kovalen_read_sealed(path, saved_key, st.scope, 900, &records, &size, NULL) ==
          -EPROTO, "... and not with the old");
    free(records);
    (void)file_delete(path);
    key_source = saved_source;
    mutex_lock(&key_lock);
    memcpy(st.key, saved_key, sizeof saved_key);
    mutex_unlock(&key_lock);
    secure_zero(saved_key, sizeof saved_key);
    secure_zero(new_key, sizeof new_key);
#undef CHECK
    return failures;
}

static int selftest(void)
{
    char root[FILE_PATH_MAX], cfg[FILE_PATH_MAX], src[FILE_PATH_MAX], dst[FILE_PATH_MAX],
        p[FILE_PATH_MAX];
    snprintf(root, sizeof root, "/tmp/transferk-selftest-%lld", (long long)getpid());
    snprintf(cfg, sizeof cfg, "%s/cfg", root);
    snprintf(src, sizeof src, "%s/src", root);
    snprintf(dst, sizeof dst, "%s/dst", root);
    int failures = 0;
#define CHECK(c, what) do { if (!(c)) { printf("FAIL: %s\n", what); failures++; } } while (0)
    CHECK(dir_create(root) == 0 && dir_create(src) == 0 && dir_create(dst) == 0, "make folders");
    snprintf(p, sizeof p, "%s/a.txt", src);
    CHECK(write_file(p, "alpha") == 0, "a.txt");
    snprintf(p, sizeof p, "%s/b.txt", src);
    CHECK(write_file(p, "bravo") == 0, "b.txt");
    snprintf(p, sizeof p, "%s/src", dst);
    CHECK(dir_create(p) == 0, "dst/src");
    snprintf(p, sizeof p, "%s/src/b.txt", dst);
    CHECK(write_file(p, "old") == 0, "the conflict");
    /* A Trash of its own, in the test's folder (as --trash gives): nothing
     * of the person's is touched. */
    char trash[FILE_PATH_MAX], trash_files[FILE_PATH_MAX];
    snprintf(trash, sizeof trash, "%s/Trash", root);
    CHECK(set_up(cfg, trash, true) == 0 && strcmp(st.trash, trash) == 0, "set up");
    CHECK(trash_files_folder(trash, trash_files) == 0, "a Trash");

    struct account_entry me;
    CHECK(identity(&me) == 0, "identity");
    struct ts_service s;
    CHECK(ts_init(&s, &the_os, me.uid, trash_files) == 0, "ts_init");
    int svc = port_create(), mine = port_create();
    CHECK(svc >= 0 && mine >= 0, "ports");

    struct tx_header hello = { .type = TX_HELLO, .version = TX_VERSION, .request = 1 };
    CHECK(port_send(svc, &hello, sizeof hello, mine, RIGHT_SEND) == 0, "send hello");
    CHECK(pump(&s, svc, mine, 1, 2000) && last_reply.status == 0, "hello answered");

    /* The job: copy src into dst, Ask on conflicts. */
    char text[512];
    struct tx_paths head = { .count = 1 };
    size_t used = sizeof head;
    used += (size_t)snprintf(text + used, sizeof text - used, "%s", dst) + 1;
    used += (size_t)snprintf(text + used, sizeof text - used, "%s", src) + 1;
    head.bytes = (uint32_t)(used - sizeof head);
    memcpy(text, &head, sizeof head);
    int shm = -1;
    CHECK(os_share(NULL, text, used, &shm) == 0, "paths shared");
    struct tx_job_new jn = { .header = { .type = TX_JOB_NEW, .version = TX_VERSION, .request = 2 },
                             .op = TJ_COPY, .conflict = TJ_ASK };
    CHECK(port_send(svc, &jn, sizeof jn, shm, RIGHT_READ) == 0, "send job");
    handle_close(shm);
    CHECK(pump(&s, svc, mine, 2, 2000) && last_reply.status == 0, "job made");
    if (last_reply.status != 0)
        printf("transferk selftest: the job was refused: %d, rule %u, \"%s\"\n",
               last_reply.status, last_reply.rule, last_reply.text);
    uint64_t job = last_reply.job;

    struct tx_watch w = { .header = { .type = TX_WATCH, .version = TX_VERSION, .request = 3 },
                          .on = 1 };
    CHECK(port_send(svc, &w, sizeof w, NO_HANDLE, 0) == 0, "send watch");
    CHECK(pump(&s, svc, mine, 3, 2000), "watching");

    /* It waits for us: b.txt is taken. */
    bool waiting = false;
    for (int i = 0; i < 200 && !waiting; i++)
        waiting = pump(&s, svc, mine, 0, 50) && last_progress.job == job &&
                  last_progress.state == TX_WAITING;
    CHECK(waiting, "the job waits for a decision");
    CHECK(last_progress.items_aside == 1, "one file waits");

    struct tx_decide d = { .header = { .type = TX_DECIDE_ALL, .version = TX_VERSION,
                                       .request = 4 },
                           .job = job, .decision = TJ_DECIDE_KEEP_BOTH };
    CHECK(port_send(svc, &d, sizeof d, NO_HANDLE, 0) == 0, "send decide");
    CHECK(pump(&s, svc, mine, 4, 2000) && last_reply.status == 0 && last_reply.count == 1,
          "decided");
    bool finished = false;
    for (int i = 0; i < 200 && !finished; i++)
        finished = pump(&s, svc, mine, 0, 50) && last_progress.job == job &&
                   last_progress.state == TX_FINISHED;
    CHECK(finished, "the job finished");

    snprintf(p, sizeof p, "%s/src/a.txt", dst);
    CHECK(same_text(p, "alpha"), "a.txt copied");
    snprintf(p, sizeof p, "%s/src/b.txt", dst);
    CHECK(same_text(p, "old"), "the old b.txt kept");
    snprintf(p, sizeof p, "%s/src/b (2).txt", dst);
    CHECK(same_text(p, "bravo"), "the new one beside it");

    /* An agent may look but not change (TR6). */
    struct ts_who agent = { .pid = getpid(), .uid = me.uid, .agent = 7 };
    struct tx_job_ref forget = { .header = { .type = TX_FORGET, .version = TX_VERSION,
                                             .request = 5 }, .job = job };
    ts_message(&s, &forget, sizeof forget, &agent, -1);
    CHECK(pump(&s, svc, mine, 5, 2000) && last_reply.status == -EPERM &&
          last_reply.rule == TX_RULE_AGENT, "an agent can't forget a job");
    /* K1452: an agent sees only its own jobs and those inside its folder
     * grants (agent 7 isn't running: none): the person's job is left out
     * of its list, and asked about by number it is refused. */
    struct tx_header alist = { .type = TX_LIST, .version = TX_VERSION, .request = 50 };
    ts_message(&s, &alist, sizeof alist, &agent, -1);
    CHECK(pump(&s, svc, mine, 50, 2000) && last_reply.status == 0 && last_reply.count == 0,
          "an agent's list leaves the person's jobs out");
    struct tx_job_ref apaths = { .header = { .type = TX_PATHS, .version = TX_VERSION,
                                             .request = 51 }, .job = job };
    ts_message(&s, &apaths, sizeof apaths, &agent, -1);
    CHECK(pump(&s, svc, mine, 51, 2000) && last_reply.status == -EPERM &&
          last_reply.rule == TX_RULE_GRANTS, "an agent can't read the person's job's paths");
    /* Another account is refused. */
    struct ts_who other = { .pid = getpid(), .uid = me.uid + 1 };
    forget.header.request = 6;
    ts_message(&s, &forget, sizeof forget, &other, -1);
    CHECK(pump(&s, svc, mine, 6, 2000) && last_reply.status == -EPERM &&
          last_reply.rule == TX_RULE_NOT_YOURS, "another account is refused");
    forget.header.request = 7;
    CHECK(port_send(svc, &forget, sizeof forget, NO_HANDLE, 0) == 0, "send forget");
    CHECK(pump(&s, svc, mine, 7, 2000) && last_reply.status == 0, "forgotten");
    snprintf(p, sizeof p, "%s/%llu.ktj", cfg, (unsigned long long)job);
    struct file_info info;
    CHECK(file_stat(p, &info) == -ENOENT, "its journal is gone");

    /* The Trash (TR4): Move to Trash, its note; the top item's name read
     * back after the end; Restore under another name into a folder that
     * isn't there; Empty Trash; a "restore" from outside it refused. */
    char t[FILE_PATH_MAX], in_trash[FILE_PATH_MAX], origin[FILE_PATH_MAX], tops[256];
    snprintf(t, sizeof t, "%s/t.txt", src);
    CHECK(write_file(t, "tee") == 0, "t.txt");
    const char *one[] = { t };
    uint64_t tj = 0;
    CHECK(selftest_job(&s, svc, mine, 20, TJ_MOVE, TJ_KEEP_BOTH, TJ_TRASH, "", one, NULL, 1,
                       &tj) == 0, "Move to Trash made");
    CHECK(selftest_reaches(&s, svc, mine, tj, TX_FINISHED), "Move to Trash finished");
    snprintf(in_trash, sizeof in_trash, "%s/t.txt", trash_files);
    CHECK(same_text(in_trash, "tee") && file_stat(t, &info) == -ENOENT, "t.txt in the Trash");
    CHECK(trash_origin(trash, "t.txt", origin) == 0 && strcmp(origin, t) == 0, "its note");
    selftest_tops(&s, svc, mine, 21, tj, tops, sizeof tops);
    CHECK(strcmp(tops, "0:t.txt") == 0, "its name read back after the end");

    char again[FILE_PATH_MAX];
    snprintf(again, sizeof again, "%s/gone/again", root);
    const char *back[] = { in_trash };
    const char *as[] = { "t2.txt" };
    CHECK(selftest_job(&s, svc, mine, 22, TJ_MOVE, TJ_KEEP_BOTH, TJ_RESTORE, again, back, as, 1,
                       &tj) == 0, "Restore made");
    CHECK(selftest_reaches(&s, svc, mine, tj, TX_FINISHED), "Restore finished");
    snprintf(p, sizeof p, "%s/t2.txt", again);
    CHECK(same_text(p, "tee") && file_stat(in_trash, &info) == -ENOENT, "restored as t2.txt");
    CHECK(trash_origin(trash, "t.txt", origin) < 0, "its note gone");

    CHECK(selftest_job(&s, svc, mine, 23, TJ_MOVE, TJ_KEEP_BOTH, TJ_TRASH, "", (const char *[]){ p },
                       NULL, 1, &tj) == 0 && selftest_reaches(&s, svc, mine, tj, TX_FINISHED),
          "back to the Trash");
    snprintf(in_trash, sizeof in_trash, "%s/t2.txt", trash_files);
    const char *left[] = { in_trash };
    CHECK(selftest_job(&s, svc, mine, 24, TJ_DELETE, TJ_ASK, TJ_TRASH, "", left, NULL, 1,
                       &tj) == 0 && selftest_reaches(&s, svc, mine, tj, TX_FINISHED),
          "Empty Trash");
    CHECK(trash_count(trash) == 0 && trash_origin(trash, "t2.txt", origin) < 0,
          "the Trash empty, notes and all");
    snprintf(p, sizeof p, "%s/a.txt", src);
    const char *outside[] = { p };
    const char *own[] = { "" };
    CHECK(selftest_job(&s, svc, mine, 25, TJ_MOVE, TJ_KEEP_BOTH, TJ_RESTORE, dst, outside, own,
                       1, &tj) == -EINVAL && last_reply.rule == TX_RULE_TRASH,
          "a restore from outside the Trash refused");

    /* The auto-delete (section 17): two items, one put there "40 days
     * ago", one now; a note with a date before the clock was known and a
     * malformed one are never taken. */
    const char *const notes[][2] = {
        { "old.txt", "[Trash Info]\nPath=/x/old.txt\nDeletionDate=2026-11-01T10:00:00\n" },
        { "new.txt", "[Trash Info]\nPath=/x/new.txt\nDeletionDate=2026-12-11T08:59:59\n" },
        { "unknown.txt", "[Trash Info]\nPath=/x/u.txt\nDeletionDate=1970-01-01T00:00:00\n" },
        { "odd.txt", "[Trash Info]\nPath=/x/o.txt\nDeletionDate=2026-13-01T00:00:00\n" },
    };
    for (int i = 0; i < 4; i++) {
        snprintf(p, sizeof p, "%s/%s", trash_files, notes[i][0]);
        char note[FILE_PATH_MAX];
        snprintf(note, sizeof note, "%s/info/%s.trashinfo", trash, notes[i][0]);
        CHECK(write_file(p, "x") == 0 && write_file(note, notes[i][1]) == 0, "planted");
    }
    int64_t when = 0;
    CHECK(trash_note_date(notes[0][1], strlen(notes[0][1]), &when) && when == 1793527200,
          "a note's date read");
    CHECK(!trash_note_date(notes[2][1], strlen(notes[2][1]), &when) &&
          !trash_note_date(notes[3][1], strlen(notes[3][1]), &when) &&
          !trash_note_date("DeletionDate=2026-12-01T10:00:00Z", 33, &when) &&
          !trash_note_date("DeletionDate=2026-12-01 10:00:00", 32, &when) &&
          !trash_note_date("Path=/a", 7, &when), "odd dates refused");
    /* 2026-12-11T10:00:00 UTC, as if now; 30 days: only old.txt. */
    const int64_t now = 1796983200;
    uint64_t sj = 0;
    CHECK(sweep_trash(&s, 30u * 86400, now, &sj) == 0 && sj != 0, "a sweep job");
    CHECK(selftest_reaches(&s, svc, mine, sj, TX_FINISHED), "the sweep ran");
    snprintf(p, sizeof p, "%s/old.txt", trash_files);
    CHECK(file_stat(p, &info) == -ENOENT && trash_origin(trash, "old.txt", origin) < 0,
          "old.txt deleted, its note too");
    CHECK(trash_count(trash) == 3, "the rest kept");
    /* Nothing more at 30 days; at 1 h new.txt (one hour and a second old). */
    CHECK(sweep_trash(&s, 30u * 86400, now, &sj) == 0 && sj == 0, "nothing more to do");
    CHECK(sweep_trash(&s, 3600, now, &sj) == 0 && sj != 0 &&
          selftest_reaches(&s, svc, mine, sj, TX_FINISHED), "1 h");
    CHECK(trash_count(trash) == 2, "unknown.txt and odd.txt kept for ever");
    CHECK(sweep_trash(&s, 0, now, &sj) == 0 && sj == 0, "never: nothing");
    uint32_t at = 0;
    CHECK(trash_expired(trash, 0, 3600, &at, 8, sweep_found, NULL) == -EINVAL, "no clock: refused");
    CHECK(trash_expired(trash, now, 3600, NULL, 8, sweep_found, NULL) == -EINVAL, "no place");

    /* A few notes at a time, as a big Trash would be read (fresh review:
     * every look started at the top, so notes that never expire, first
     * in the folder, kept the old items after them from being reached).
     * Here: unknown.txt and odd.txt never expire, and three old items
     * come after them; read two notes per look, every old one is reached
     * within a few looks, then the place wraps to the top. */
    for (int i = 0; i < 3; i++) {
        char name[32], note[FILE_PATH_MAX];
        snprintf(name, sizeof name, "late%d.txt", i);
        snprintf(p, sizeof p, "%s/%s", trash_files, name);
        snprintf(note, sizeof note, "%s/info/%s.trashinfo", trash, name);
        CHECK(write_file(p, "x") == 0 &&
                  write_file(note, "[Trash Info]\nPath=/x/l.txt\n"
                                   "DeletionDate=2026-11-01T10:00:00\n") == 0,
              "planted late");
    }
    sweep_notes_max = 2;
    sweep_from = 0;
    int looks = 0;
    for (; looks < 12 && trash_count(trash) > 2; looks++) {
        CHECK(sweep_trash(&s, 30u * 86400, now, &sj) == 0, "a small look");
        if (sj != 0)
            CHECK(selftest_reaches(&s, svc, mine, sj, TX_FINISHED), "a small look's job ran");
    }
    CHECK(trash_count(trash) == 2, "every old item reached in a few looks");
    CHECK(sweep_trash(&s, 30u * 86400, now, &sj) == 0 && sj == 0, "nothing old is left");
    for (int i = 0; i < 4 && sweep_from != 0; i++)
        (void)sweep_trash(&s, 30u * 86400, now, &sj);
    CHECK(sweep_from == 0 && sj == 0, "the place back at the top, nothing more");
    sweep_notes_max = TRASH_SWEEP_NOTES_MAX;

    /* K895: the Trash's limits. Left from above: unknown.txt and odd.txt
     * (1 byte each, no date: never taken). Planted: a1.txt 3000 bytes
     * (1 November), a2.txt 2000 (15 November), the folder a3 with two
     * files of 1000 (1 December), a4.txt 500 (10 December) - 7502 bytes. */
    static char filler[3001];
    memset(filler, 'a', sizeof filler - 1);
    const struct { const char *name, *date; size_t size; } aged[] = {
        { "a1.txt", "2026-11-01T10:00:00", 3000 }, { "a2.txt", "2026-11-15T10:00:00", 2000 },
        { "a3", "2026-12-01T10:00:00", 0 }, { "a4.txt", "2026-12-10T10:00:00", 500 },
    };
    for (int i = 0; i < 4; i++) {
        char note[FILE_PATH_MAX], text[160];
        snprintf(p, sizeof p, "%s/%s", trash_files, aged[i].name);
        if (aged[i].size == 0) {
            char inner[FILE_PATH_MAX];
            bool made = dir_create(p) == 0;
            for (int k = 0; k < 2 && made; k++) {
                snprintf(inner, sizeof inner, "%s/part%d", p, k);
                made = file_save_atomic(inner, filler, 1000) == 0;
            }
            CHECK(made, "planted the folder a3");
        } else {
            CHECK(file_save_atomic(p, filler, aged[i].size) == 0, "planted a dated item");
        }
        snprintf(note, sizeof note, "%s/info/%s.trashinfo", trash, aged[i].name);
        snprintf(text, sizeof text, "[Trash Info]\nPath=/x/%s\nDeletionDate=%s\n",
                 aged[i].name, aged[i].date);
        CHECK(write_file(note, text) == 0, "its note");
    }
    struct trash_aged oldest[3];
    bool cut = true;
    CHECK(trash_oldest(trash, now, oldest, 3, 64, &cut) == 3 && !cut &&
              strcmp(oldest[0].name, "a1.txt") == 0 && strcmp(oldest[1].name, "a2.txt") == 0 &&
              strcmp(oldest[2].name, "a3") == 0,
          "the oldest three, oldest first; no undated one");
    CHECK(trash_oldest(trash, now, oldest, 3, 2, &cut) >= 0 && cut, "more notes than read: said");
    uint64_t tree = 0;
    uint32_t budget = 1000;
    cut = false;                        /* (set by trash_tree_bytes, never cleared) */
    snprintf(p, sizeof p, "%s/a3", trash_files);
    CHECK(trash_tree_bytes(p, &budget, &tree, &cut) == 0 && tree == 2000 && !cut,
          "a folder's bytes, everything in it");
    tree = 0;
    budget = 1;
    cut = false;
    CHECK(trash_tree_bytes(p, &budget, &tree, &cut) == 0 && cut && tree <= 1000,
          "a walk past its budget says so");
    /* Off (the default): nothing, whatever the numbers. */
    struct trash_limits lim = { .volume_total = 100000, .volume_free = 1000 };
    CHECK(limit_sweep(&s, &lim, now, &sj) == 0 && sj == 0 && trash_count(trash) == 6,
          "both limits off: nothing deleted");
    /* The size: at most 4000 of 7502: a1 (3000) and a2 (2000) go. */
    lim.max_bytes = 4000;
    CHECK(limit_sweep(&s, &lim, now, &sj) == 0 && sj != 0 &&
          selftest_reaches(&s, svc, mine, sj, TX_FINISHED), "over the size: a job");
    snprintf(p, sizeof p, "%s/a1.txt", trash_files);
    char p2[FILE_PATH_MAX];
    snprintf(p2, sizeof p2, "%s/a3", trash_files);
    CHECK(file_stat(p, &info) == -ENOENT && trash_origin(trash, "a1.txt", origin) < 0 &&
              trash_origin(trash, "a2.txt", origin) < 0 && file_stat(p2, &info) == 0 &&
              trash_count(trash) == 4,
          "the two oldest deleted, notes too; the rest kept");
    CHECK(limit_sweep(&s, &lim, now, &sj) == 0 && sj == 0, "under the size: nothing more");
    /* Low space: 10 % of 100000 wanted, 9000 free: a3 (2000) covers it. */
    lim.max_bytes = 0;
    lim.low_percent = 10;
    lim.volume_free = 20000;
    CHECK(limit_sweep(&s, &lim, now, &sj) == 0 && sj == 0, "enough free space: nothing");
    lim.volume_free = 9000;
    CHECK(limit_sweep(&s, &lim, now, &sj) == 0 && sj != 0 &&
          selftest_reaches(&s, svc, mine, sj, TX_FINISHED), "low on space: a job");
    CHECK(file_stat(p2, &info) == -ENOENT && trash_count(trash) == 3,
          "the oldest left (the folder a3) deleted, a4.txt kept");
    /* Never an item without a known date, however short the space. */
    lim.volume_free = 0;
    CHECK(limit_sweep(&s, &lim, now, &sj) == 0 && sj != 0 &&
          selftest_reaches(&s, svc, mine, sj, TX_FINISHED), "no space: a job");
    CHECK(trash_count(trash) == 2, "a4.txt went; unknown.txt and odd.txt kept (no date)");
    CHECK(limit_sweep(&s, &lim, now, &sj) == 0 && sj == 0, "nothing dated left: nothing");

    /* K814: only a journal sealed with our key is ours. The last job's
     * journal opens; the same records without the seal (planted, or from
     * before K814) are refused at the next start; sealed again, taken. */
    uint32_t listed = s.job_count;
    ts_stop(&s);
    uint64_t ids[TX_JOBS_MAX], kept = 0;
    bool paused_marks[TX_JOBS_MAX];
    size_t journals = 0;
    CHECK(os_journals(NULL, ids, paused_marks, TX_JOBS_MAX, &journals, &kept) == 0 &&
          journals == listed, "every journal was listed");
    char kp[FILE_PATH_MAX];
    snprintf(kp, sizeof kp, "%s/%llu.ktj", cfg, (unsigned long long)kept);
    char *records = NULL;
    size_t records_size = 0;
    CHECK(kept != 0 && te_kovalen_read_sealed(kp, st.key, st.scope, kept, &records,
                                              &records_size, NULL) == 0 &&
          records_size > 0, "the journal opens with our seal");
    /* ... for this folder as a test's only (review of K814): copied into
     * the real folder it wouldn't open. */
    char *elsewhere = NULL;
    size_t elsewhere_size = 0;
    CHECK(strncmp(st.scope, "test:", 5) == 0 &&
          te_kovalen_read_sealed(kp, st.key, "real:" CONFIG_DEFAULT, kept, &elsewhere, &elsewhere_size,
                                 NULL) == -EPROTO && elsewhere == NULL,
          "a test's journal isn't the real folder's");
    CHECK(records != NULL && file_save_atomic(kp, records, records_size) == 0, "planted plain");
    CHECK(ts_init(&s, &the_os, me.uid, trash_files) == 0 && s.refused == 1 &&
          s.job_count == listed - 1, "a journal without our seal is refused");
    ts_stop(&s);
    if (records != NULL) {
        struct ts_seal seal;
        char line[TS_SEAL_LINE_SIZE];
        ts_seal_init(&seal, st.key, st.scope, kept);
        ts_seal_add(&seal, records, records_size);
        ts_seal_line(&seal, line);
        ts_seal_wipe(&seal);
        int h = file_open(kp, FILE_WRITE | FILE_APPEND | FILE_NOFOLLOW);
        CHECK(h >= 0 && file_write(h, line, sizeof line) == (long)sizeof line, "sealed again");
        if (h >= 0)
            handle_close(h);
    }
    free(records);
    CHECK(ts_init(&s, &the_os, me.uid, trash_files) == 0 && s.refused == 0 &&
          s.job_count == listed, "sealed again, it is taken");
    ts_stop(&s);
    failures += seal_checks(cfg);
    handle_close(svc);
    handle_close(mine);
    if (st.instance >= 0)
        handle_close(st.instance);
    struct op_report report = { 0 };
    (void)delete_tree(root, &report, NULL);
    printf("transferk selftest: %s (%d failures)\n", failures ? "FAILED" : "passed", failures);
#undef CHECK
    return failures ? 1 : 0;
}

/* --------------------------------------------------------------- main -- */

int main(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "--selftest") == 0)
        return selftest();
    const char *test_name = NULL, *config = CONFIG_DEFAULT, *trash = NULL;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--test-port") == 0 && i + 1 < argc)
            test_name = argv[++i];
        else if (strcmp(argv[i], "--config") == 0 && i + 1 < argc)
            config = argv[++i];
        else if (strcmp(argv[i], "--trash") == 0 && i + 1 < argc)
            trash = argv[++i];
        else {
            printf("usage: transferk [--test-port NAME [--config DIR] [--trash DIR]] | "
                   "--selftest\n");
            return 2;
        }
    }
    if ((config != (const char *)CONFIG_DEFAULT || trash != NULL) && test_name == NULL) {
        printf("transferk: --config and --trash are for tests (with --test-port)\n");
        return 2;
    }
    struct account_entry me;
    int err = identity(&me);
    if (err == 0 && test_name == NULL && another_transferk(me.uid))
        err = -EBUSY;
    if (err == 0)
        err = set_up(config, trash, test_name != NULL);
    if (err == -EBUSY) {
        program_log(LOG_INFO, "transferk: another transferk serves %s", config);
        return 3;
    }
    if (err < 0) {
        program_log(LOG_PROBLEM, "transferk: can't start: %s", error_name(err));
        return 1;
    }
    int port = port_create();
    if (port < 0) {
        program_log(LOG_PROBLEM, "transferk: no port: %s", error_name(port));
        return 1;
    }
    static struct ts_service s;
    char trash_files[FILE_PATH_MAX] = "";
    if (st.trash[0] != '\0' && trash_files_folder(st.trash, trash_files) < 0)
        trash_files[0] = '\0';         /* (the Trash jobs are refused)     */
    err = ts_init(&s, &the_os, me.uid, trash_files);
    if (err < 0) {
        program_log(LOG_PROBLEM, "transferk: can't read %s: %s", st.dir, error_name(err));
        return 1;
    }
    int desktop = -1;
    err = test_name != NULL ? port_publish(port, test_name) : tell_desktop(port, &desktop);
    if (err < 0) {
        program_log(LOG_PROBLEM, "transferk: can't be found (%s): %s",
                    test_name != NULL ? "publish" : "desktop", error_name(err));
        ts_stop(&s);
        return 1;
    }
    ts_tick(&s);                        /* resumed jobs start now */
    err = serve(&s, port, desktop);
    ts_stop(&s);
    return err < 0 ? 1 : 0;
}

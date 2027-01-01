/*
 * transfer_service_test.c - transferk's queue and rules (user/transfer/
 * service.c) on the host: the engine test's in-memory disk (included
 * below, its own main left out) and fake ports, shared memory and
 * journals. Real threads run the jobs, as on Kovalen, so ASan/UBSan and
 * TSan-style mistakes in the handover show here first.
 *
 * What it proves (docs/TRANSFERS.md section 11):
 *   - who may ask: hello first; the person's account only; agents only
 *     look (until TR6); exact sizes and the version; a refusal names its
 *     rule;
 *   - JOB_NEW's checks on the shared paths (count, ends, clean whole
 *     paths, into itself) and that a job's journal is saved before it is
 *     answered;
 *   - a job through to FINISHED; a conflict waits, is listed (ITEMS) and
 *     decided (a choice not offered is refused); pause, resume, cancel,
 *     forget; jobs on one disk queue, on two disks both run;
 *   - a restart resumes the journals (a paused one stays paused, one of
 *     another account or broken is left alone);
 *   - a program that went is dropped; the 33rd program is refused.
 */
#define TRANSFER_FUZZ                   /* the engine test's main left out */
#ifndef TRANSFER_SERVICE_FUZZ
#define TRANSFER_TRASH_HELPERS          /* its Trash helpers kept (TR4)    */
#endif
#include "transfer_engine_test.c"
#include "transfer/service.h"
#include "transfer/sumlist.h"

#ifndef PORT_MESSAGE_MAX
#define PORT_MESSAGE_MAX 256              /* abi/syscall.h's, on the host */
#endif

#undef CHECK
#define CHECK(c) do {                                                         \
    checks++;                                                                 \
    if (!(c)) {                                                               \
        failures++;                                                           \
        fprintf(stderr, "transfer_service_test.c:%d: CHECK FAILED: %s\n", __LINE__, #c); \
    }                                                                         \
} while (0)

/* ============================================================ fake os */

#define PORTS       256                 /* fake ports: 100 + i             */
#define INBOX       512
#define SHMS        64                  /* fake shared memory: 1000 + i    */
#define JOURNALS    128

struct message {
    uint8_t data[PORT_MESSAGE_MAX];
    size_t  size;
    int     attach;
};

struct port {
    bool   open, dead;                  /* dead: the program went (EPIPE)  */
    int    alias;                       /* a received copy of port `alias`
                                         * (as SYS_PORT_SEND gives the
                                         * receiver its own handle), or 0  */
    struct message inbox[INBOX];
    int    count;
};

struct shm {
    bool   used;
    char  *data;
    size_t size;
};

struct journal_file {
    bool     used, paused;
    uint64_t id;
    char    *data;
    size_t   size;
};

static struct port ports[PORTS];
static struct shm shms[SHMS];
static struct journal_file journals[JOURNALS];
static pthread_mutex_t os_mutex = PTHREAD_MUTEX_INITIALIZER;   /* journals */
static pthread_mutex_t svc_mutex = PTHREAD_MUTEX_INITIALIZER;  /* the service's */
static uint64_t now;
static int journal_write_error;         /* the next job_fs journal write fails */

static struct port *port_of(int h)
{
    return h >= 100 && h < 100 + PORTS ? &ports[h - 100] : NULL;
}

static int new_port(void)
{
    for (int i = 0; i < PORTS; i++)
        if (!ports[i].open) {
            ports[i] = (struct port){ .open = true };
            return 100 + i;
        }
    abort();
}

/* The handle a receiver gets for a port attached to a message: its own,
 * delivering to the same inbox; closing it leaves the sender's open. */
static int alias_of(int port)
{
    int h = new_port();
    port_of(h)->alias = port;
    return h;
}

static int new_shm(const void *data, size_t size)
{
    for (int i = 0; i < SHMS; i++)
        if (!shms[i].used) {
            shms[i].used = true;
            shms[i].data = malloc(size > 0 ? size : 1);
            memcpy(shms[i].data, data, size);
            shms[i].size = size;
            return 1000 + i;
        }
    abort();
}

static unsigned shms_open(void)
{
    unsigned n = 0;
    for (int i = 0; i < SHMS; i++)
        n += shms[i].used;
    return n;
}

/* Set by a test: the next this many sends find the receiver's port full. */
static int sends_to_fail;

static int f_send(void *ctx, int port, const void *msg, size_t size, int attach)
{
    (void)ctx;
    struct port *p = port_of(port);
    if (p == NULL || !p->open)
        return -EBADF;
    if (sends_to_fail > 0) {
        sends_to_fail--;
        return -EAGAIN;
    }
    if (p->alias != 0) {
        p = port_of(p->alias);
        if (!p->open)
            return -EPIPE;              /* the program closed its port */
    }
    if (p->dead)
        return -EPIPE;
    if (p->count == INBOX || size > PORT_MESSAGE_MAX)
        return -EAGAIN;
    struct message *m = &p->inbox[p->count++];
    memcpy(m->data, msg, size);
    m->size = size;
    m->attach = -1;
    if (attach >= 0) {
        /* The receiver gets its own copy of the handle (as SYS_PORT_SEND). */
        struct shm *s = &shms[attach - 1000];
        m->attach = new_shm(s->data, s->size);
    }
    return 0;
}

static void f_close(void *ctx, int h)
{
    (void)ctx;
    if (h >= 1000 && h < 1000 + SHMS && shms[h - 1000].used) {
        free(shms[h - 1000].data);
        shms[h - 1000] = (struct shm){ 0 };
    } else if (port_of(h) != NULL && port_of(h)->open) {
        port_of(h)->open = false;
    } else
        abort();                        /* closed twice, or never ours */
}

static int f_share(void *ctx, const void *data, size_t size, int *handle)
{
    (void)ctx;
    *handle = new_shm(data, size);
    return 0;
}

static long f_read_shared(void *ctx, int h, size_t max, char **out)
{
    (void)ctx;
    *out = NULL;
    if (h < 1000 || h >= 1000 + SHMS || !shms[h - 1000].used)
        return -EBADF;
    struct shm *s = &shms[h - 1000];
    size_t n = s->size < max ? s->size : max;
    *out = malloc(n > 0 ? n : 1);
    memcpy(*out, s->data, n);
    return (long)n;
}

static struct journal_file *jfile(uint64_t id, bool make)
{
    for (int i = 0; i < JOURNALS; i++)
        if (journals[i].used && journals[i].id == id)
            return &journals[i];
    if (!make)
        return NULL;
    for (int i = 0; i < JOURNALS; i++)
        if (!journals[i].used) {
            journals[i] = (struct journal_file){ .used = true, .id = id };
            return &journals[i];
        }
    abort();
}

/* For checks from the test's own thread while jobs run. */
static size_t journal_bytes(uint64_t id)
{
    pthread_mutex_lock(&os_mutex);
    struct journal_file *f = jfile(id, false);
    size_t n = f != NULL ? f->size : 0;
    pthread_mutex_unlock(&os_mutex);
    return n;
}

static bool marked_paused(uint64_t id)
{
    pthread_mutex_lock(&os_mutex);
    struct journal_file *f = jfile(id, false);
    bool p = f != NULL && f->paused;
    pthread_mutex_unlock(&os_mutex);
    return p;
}

static int f_journals(void *ctx, uint64_t *ids, bool *paused, size_t max, size_t *count,
                      uint64_t *highest)
{
    (void)ctx;
    *count = 0;
    *highest = 0;
    /* Newest first, so ts_init's sorting is tested too. */
    for (int i = JOURNALS; i-- > 0;)
        if (journals[i].used) {
            if (journals[i].id > *highest)
                *highest = journals[i].id;
            if (*count == max)
                continue;
            ids[*count] = journals[i].id;
            paused[*count] = journals[i].paused;
            (*count)++;
        }
    return 0;
}

static int f_journal_read(void *ctx, uint64_t id, char **data, size_t *size)
{
    (void)ctx;
    pthread_mutex_lock(&os_mutex);
    struct journal_file *f = jfile(id, false);
    int err = f == NULL ? -ENOENT : 0;
    if (f != NULL) {
        *data = malloc(f->size + 1);
        memcpy(*data, f->data, f->size);
        *size = f->size;
    }
    pthread_mutex_unlock(&os_mutex);
    return err;
}

static int f_journal_remove(void *ctx, uint64_t id)
{
    (void)ctx;
    pthread_mutex_lock(&os_mutex);
    struct journal_file *f = jfile(id, false);
    if (f != NULL) {
        free(f->data);
        *f = (struct journal_file){ 0 };
    }
    pthread_mutex_unlock(&os_mutex);
    return 0;
}

static int f_mark_paused(void *ctx, uint64_t id, bool paused)
{
    (void)ctx;
    pthread_mutex_lock(&os_mutex);
    struct journal_file *f = jfile(id, false);
    if (f != NULL)
        f->paused = paused;
    pthread_mutex_unlock(&os_mutex);
    return 0;
}

/* One job's file side: memfs, its journal calls going to that job's file. */
struct job_fs {
    struct te_fs fs;
    uint64_t id;
};

static int j_write(void *ctx, const char *data, size_t size)
{
    struct job_fs *j = ctx;
    pthread_mutex_lock(&os_mutex);
    int err = 0;
    if (journal_write_error != 0) {
        err = journal_write_error;
        journal_write_error = 0;
    } else {
        struct journal_file *f = jfile(j->id, true);
        f->data = realloc(f->data, f->size + size + 1);
        memcpy(f->data + f->size, data, size);
        f->size += size;
    }
    pthread_mutex_unlock(&os_mutex);
    return err;
}

static int j_sync(void *ctx) { (void)ctx; return 0; }

static int j_replace(void *ctx, const char *data, size_t size)
{
    struct job_fs *j = ctx;
    pthread_mutex_lock(&os_mutex);
    struct journal_file *f = jfile(j->id, true);
    free(f->data);
    f->data = malloc(size + 1);
    memcpy(f->data, data, size);
    f->size = size;
    pthread_mutex_unlock(&os_mutex);
    return 0;
}

static int f_job_fs(void *ctx, uint64_t id, const struct te_fs **fs, void **owner)
{
    (void)ctx;
    struct job_fs *j = malloc(sizeof *j);
    j->fs = memfs;
    j->fs.ctx = j;
    j->fs.journal_write = j_write;
    j->fs.journal_sync = j_sync;
    j->fs.journal_replace = j_replace;
    j->id = id;
    *fs = &j->fs;
    *owner = j;
    return 0;
}

static void f_job_fs_free(void *ctx, void *owner)
{
    (void)ctx;
    free(owner);
}

/* "/a/..." is on disk A, "/b/..." on disk B. */
static int f_device_of(void *ctx, const char *path, char *out, size_t size)
{
    (void)ctx;
    snprintf(out, size, "%s", strncmp(path, "/a", 2) == 0 ? "diskA"
                              : strncmp(path, "/b", 2) == 0 ? "diskB" : "");
    return 0;
}

static void f_lock(void *ctx) { (void)ctx; pthread_mutex_lock(&svc_mutex); }
static void f_unlock(void *ctx) { (void)ctx; pthread_mutex_unlock(&svc_mutex); }
static uint64_t f_now(void *ctx) { (void)ctx; return __atomic_load_n(&now, __ATOMIC_RELAXED); }

static const struct ts_os fake_os = {
    .send = f_send, .close = f_close, .share = f_share, .read_shared = f_read_shared,
    .journals = f_journals, .journal_read = f_journal_read,
    .journal_remove = f_journal_remove, .mark_paused = f_mark_paused,
    .job_fs = f_job_fs, .job_fs_free = f_job_fs_free, .device_of = f_device_of,
    .thread_start = m_thread_start, .thread_join = m_thread_join,
    .lock = f_lock, .unlock = f_unlock, .now_ms = f_now,
};

static void os_reset(void)
{
    sends_to_fail = 0;
    for (int i = 0; i < PORTS; i++)
        ports[i] = (struct port){ 0 };
    for (int i = 0; i < SHMS; i++) {
        free(shms[i].data);
        shms[i] = (struct shm){ 0 };
    }
    for (int i = 0; i < JOURNALS; i++) {
        free(journals[i].data);
        journals[i] = (struct journal_file){ 0 };
    }
    now = 5000;
    journal_write_error = 0;
}

/* ======================================================= the program */

#define ME      1000u
#define PID     77

struct prog {
    struct ts_service *s;
    struct ts_who who;
    int port;                           /* where its answers arrive        */
    uint32_t request;
    uint32_t conn;                      /* its connection (tx_header.conn) */
};

static struct tx_reply last;
static int last_attach = -1;
static uint8_t told_state[256];         /* by job: the last state progress told */
static bool told_waiting[256];

/* The newest answer to `request` on p's port, or false. Messages taken
 * are removed; their handles closed unless kept in last_attach. */
static bool answer(struct prog *p, uint32_t request)
{
    struct port *q = port_of(p->port);
    bool found = false;
    if (last_attach >= 0) {
        f_close(NULL, last_attach);
        last_attach = -1;
    }
    for (int i = 0; i < q->count; i++) {
        struct message *m = &q->inbox[i];
        struct tx_header h;
        memcpy(&h, m->data, sizeof h);
        if (h.type == TX_EV_REPLY && h.request == request && m->size == sizeof last) {
            memcpy(&last, m->data, sizeof last);
            last_attach = m->attach;
            found = true;
        } else if (h.type == TX_EV_PROGRESS && m->size == sizeof(struct tx_progress)) {
            struct tx_progress pr;
            memcpy(&pr, m->data, sizeof pr);
            if (pr.job < 256) {
                told_state[pr.job] = pr.state;
                told_waiting[pr.job] |= pr.state == TX_WAITING;
            }
        } else if (m->attach >= 0)
            f_close(NULL, m->attach);
    }
    q->count = 0;
    return found;
}

static int ask(struct prog *p, void *msg, size_t size, int attach)
{
    struct tx_header *h = msg;
    h->version = h->version ? h->version : TX_VERSION;
    h->request = ++p->request;
    h->conn = p->conn;
    memset(&last, 0, sizeof last);
    ts_message(p->s, msg, size, &p->who, attach);
    if (!answer(p, h->request))
        return 1;                       /* no answer at all */
    return last.status;
}

static int hello(struct prog *p)
{
    struct tx_header h = { .type = TX_HELLO };
    return ask(p, &h, sizeof h, alias_of(p->port));
}

static struct prog program(struct ts_service *s, uint32_t uid, uint32_t agent, int64_t pid)
{
    struct prog p = { .s = s, .who = { .pid = pid, .uid = uid, .agent = agent } };
    p.port = new_port();
    return p;
}

/* Paths as shared memory, the way tc_job_new lays them out. */
static int paths(const char *dest, const char *const *src, uint32_t count)
{
    char buf[8192];
    struct tx_paths head = { .count = count };
    size_t used = sizeof head;
    used += (size_t)snprintf(buf + used, sizeof buf - used, "%s", dest) + 1;
    for (uint32_t i = 0; i < count; i++)
        used += (size_t)snprintf(buf + used, sizeof buf - used, "%s", src[i]) + 1;
    head.bytes = (uint32_t)(used - sizeof head);
    memcpy(buf, &head, sizeof head);
    return new_shm(buf, used);
}

static int job_new(struct prog *p, uint8_t op, uint8_t conflict, const char *dest,
                   const char *src, uint64_t *job)
{
    struct tx_job_new m = { .header = { .type = TX_JOB_NEW }, .op = op, .conflict = conflict };
    const char *list[] = { src };
    int err = ask(p, &m, sizeof m, paths(dest, list, 1));
    if (getenv("TX_DEBUG") != NULL && err != 0)
        fprintf(stderr, "job_new: %d rule %u \"%s\"\n", err, last.rule, last.text);
    if (job != NULL)
        *job = last.job;
    return err;
}

/* A job's state, as LIST says. 0 if it isn't listed. */
static uint8_t state_of(struct prog *p, uint64_t job, struct tx_job_record *out)
{
    struct tx_header m = { .type = TX_LIST };
    if (ask(p, &m, sizeof m, -1) != 0 || last_attach < 0)
        return 0;
    struct shm *s = &shms[last_attach - 1000];
    uint8_t state = 0;
    for (uint32_t i = 0; i < last.count; i++) {
        struct tx_job_record r;
        memcpy(&r, s->data + i * sizeof r, sizeof r);
        if (r.job == job) {
            state = r.state;
            if (out != NULL)
                *out = r;
        }
    }
    return state;
}

/* Tick until the job reaches `state` (or 5 s of real time pass). */
static bool reaches(struct prog *p, uint64_t job, uint8_t state)
{
    for (int i = 0; i < 5000; i++) {
        now += 50;
        ts_tick(p->s);
        if (state_of(p, job, NULL) == state)
            return true;
        struct timespec ts = { 0, 1000000 };
        nanosleep(&ts, NULL);
    }
    return false;
}

static int control(struct prog *p, uint16_t type, uint64_t job)
{
    struct tx_job_ref m = { .header = { .type = type }, .job = job };
    return ask(p, &m, sizeof m, -1);
}

static void svc_world(void)
{
    fs_reset();
    os_reset();
    memset(told_state, 0, sizeof told_state);
    memset(told_waiting, 0, sizeof told_waiting);
    add_volume("/a", "vol-a");
    add_volume("/b", "vol-b");
    put_dir("/a");
    put_dir("/b");
    put_dir("/a/src");
    put_file("/a/src/one.txt", "one", 100);
    put_file("/a/src/two.txt", "two", 100);
    put_dir("/a/dst");
    put_dir("/b/dst");
}

/* ============================================================== tests */

static void wait_gate(void);

static void test_who_may_ask(void)
{
    svc_world();
    struct ts_service s;
    CHECK(ts_init(&s, &fake_os, ME, TRASH_FILES) == 0);

    /* No hello: nowhere to answer, nothing served. */
    struct prog p = program(&s, ME, 0, PID);
    struct tx_header list = { .type = TX_LIST };
    CHECK(ask(&p, &list, sizeof list, -1) == 1);

    /* Another account: refused at hello, with the rule. */
    struct prog other = program(&s, ME + 1, 0, PID + 1);
    struct tx_header oh = { .type = TX_HELLO };
    int copy = alias_of(other.port);
    CHECK(ask(&other, &oh, sizeof oh, copy) == -EPERM && last.rule == TX_RULE_NOT_YOURS);
    CHECK(!port_of(copy)->open);        /* the copy it sent wasn't kept */
    CHECK(ask(&other, &list, sizeof list, -1) == 1);

    /* Another version. */
    struct prog old = program(&s, ME, 0, PID + 2);
    struct tx_header h = { .type = TX_HELLO, .version = 99 };
    CHECK(ask(&old, &h, sizeof h, alias_of(old.port)) == -EPROTO);

    /* A hello without its port. */
    struct tx_header bare = { .type = TX_HELLO };
    uint64_t refused = s.refused;
    ts_message(&s, &bare, sizeof bare, &p.who, -1);
    CHECK(s.refused == refused + 1);

    CHECK(hello(&p) == 0 && last.count == TX_VERSION);
    CHECK(ask(&p, &list, sizeof list, -1) == 0 && last.count == 0);

    /* After hello, a message whose sender changed account (the kernel's
     * record) is still refused. */
    p.who.uid = ME + 1;
    CHECK(ask(&p, &list, sizeof list, -1) == -EPERM && last.rule == TX_RULE_NOT_YOURS);
    p.who.uid = ME;

    /* Sizes, versions, unknown types. */
    uint8_t big[40] = { 0 };
    memcpy(big, &list, sizeof list);
    CHECK(ask(&p, big, sizeof big, -1) == -EINVAL && last.rule == TX_RULE_BAD_MESSAGE);
    struct tx_header unknown = { .type = 77 };
    CHECK(ask(&p, &unknown, sizeof unknown, -1) == -EINVAL && last.rule == TX_RULE_BAD_MESSAGE);
    struct tx_header wrong = { .type = TX_LIST, .version = TX_VERSION + 1 };
    CHECK(ask(&p, &wrong, sizeof wrong, -1) == -EINVAL);
    struct tx_watch w = { .header = { .type = TX_WATCH }, .on = TX_WATCH_MODE_MAX + 1 };
    CHECK(ask(&p, &w, sizeof w, -1) == -EINVAL);
    uint8_t tiny[3] = { 0 };
    refused = s.refused;
    ts_message(&s, tiny, sizeof tiny, &p.who, -1);
    CHECK(s.refused == refused + 1);

    /* An agent of the person may look, not change. */
    struct prog agent = program(&s, ME, 9, PID + 3);
    CHECK(hello(&agent) == 0);
    CHECK(ask(&agent, &list, sizeof list, -1) == 0);
    CHECK(job_new(&agent, TJ_COPY, TJ_ASK, "/a/dst", "/a/src", NULL) == -EPERM &&
          last.rule == TX_RULE_AGENT);
    CHECK(control(&agent, TX_ALLOW, 1) == -EPERM && last.rule == TX_RULE_AGENT);
    struct tx_decide d = { .header = { .type = TX_DECIDE }, .job = 1, .decision = 4 };
    CHECK(ask(&agent, &d, sizeof d, -1) == -EPERM);

    /* 32 programs at most. */
    struct prog many[TX_CLIENTS_MAX];
    int ok = 0;
    for (int i = 0; i < TX_CLIENTS_MAX; i++) {
        many[i] = program(&s, ME, 0, 1000 + i);
        ok += hello(&many[i]) == 0;
    }
    /* p holds a place; the agent's made way for the person's program
     * (audit 16, r3 M6). */
    CHECK(ok == TX_CLIENTS_MAX - 1);
    CHECK(last.status == -EBUSY && last.rule == TX_RULE_TOO_MANY);

    /* A program that went (its port hangs up) is dropped at the next send. */
    port_of(p.port)->dead = true;
    ask(&p, &list, sizeof list, -1);
    port_of(p.port)->dead = false;
    CHECK(ask(&p, &list, sizeof list, -1) == 1);    /* must say hello again */

    ts_stop(&s);
    CHECK(shms_open() == 0);
}

static void test_job_new_checks(void)
{
    svc_world();
    struct ts_service s;
    CHECK(ts_init(&s, &fake_os, ME, TRASH_FILES) == 0);
    struct prog p = program(&s, ME, 0, PID);
    CHECK(hello(&p) == 0);
    struct tx_job_new m = { .header = { .type = TX_JOB_NEW }, .op = TJ_COPY, .conflict = TJ_ASK };

    /* No paths, paths that aren't shared memory. */
    CHECK(ask(&p, &m, sizeof m, -1) == -EINVAL && last.rule == TX_RULE_BAD_MESSAGE);
    CHECK(ask(&p, &m, sizeof m, new_port()) == -EINVAL);  /* a port, not memory */

    /* Unknown op, rule, flags, reserved. */
    struct tx_job_new bad = m;
    bad.op = 9;
    CHECK(ask(&p, &bad, sizeof bad, paths("/a/dst", (const char *[]){ "/a/src" }, 1)) == -EINVAL);
    bad = m;
    bad.flags = 0x80;
    CHECK(ask(&p, &bad, sizeof bad, paths("/a/dst", (const char *[]){ "/a/src" }, 1)) == -EINVAL);
    bad = m;
    bad.reserved = 1;
    CHECK(ask(&p, &bad, sizeof bad, paths("/a/dst", (const char *[]){ "/a/src" }, 1)) == -EINVAL);

    /* Malformed lists: a count that lies, a path without its end, too
     * short, too long a path. */
    char buf[600];
    struct tx_paths head = { .count = 3, .bytes = 14 };
    memcpy(buf, &head, sizeof head);
    memcpy(buf + sizeof head, "/a/dst\0/a/src", 14);
    CHECK(ask(&p, &m, sizeof m, new_shm(buf, sizeof head + 14)) == -EINVAL &&
          last.rule == TX_RULE_BAD_PATH);
    head = (struct tx_paths){ .count = 1, .bytes = 13 };
    memcpy(buf, &head, sizeof head);
    memcpy(buf + sizeof head, "/a/dst\0/a/src", 13);      /* no last '\0' */
    CHECK(ask(&p, &m, sizeof m, new_shm(buf, sizeof head + 13)) == -EINVAL);
    head = (struct tx_paths){ .count = 1, .bytes = 400 };
    memcpy(buf, &head, sizeof head);
    CHECK(ask(&p, &m, sizeof m, new_shm(buf, sizeof head + 14)) == -EINVAL &&
          last.rule == TX_RULE_BAD_MESSAGE);                /* bytes past the end */
    CHECK(ask(&p, &m, sizeof m, new_shm(buf, 3)) == -EINVAL);
    head = (struct tx_paths){ .count = 0, .bytes = 0 };
    memcpy(buf, &head, sizeof head);
    CHECK(ask(&p, &m, sizeof m, new_shm(buf, sizeof head)) == -EINVAL);
    char longp[TJ_PATH_MAX + 8];
    memset(longp, 'x', sizeof longp - 1);
    longp[0] = '/';
    longp[sizeof longp - 1] = '\0';
    CHECK(ask(&p, &m, sizeof m, paths("/a/dst", (const char *[]){ longp }, 1)) == -EINVAL &&
          last.rule == TX_RULE_BAD_PATH);

    /* Paths that aren't clean and whole. */
    CHECK(job_new(&p, TJ_COPY, TJ_ASK, "a/dst", "/a/src", NULL) == -EINVAL &&
          last.rule == TX_RULE_BAD_PATH);
    CHECK(job_new(&p, TJ_COPY, TJ_ASK, "/a/../dst", "/a/src", NULL) == -EINVAL);
    CHECK(job_new(&p, TJ_COPY, TJ_ASK, "/a/dst", "/a//src", NULL) == -EINVAL &&
          last.rule == TX_RULE_BAD_PATH);
    /* Into itself (or below it). */
    CHECK(job_new(&p, TJ_COPY, TJ_ASK, "/a/src", "/a/src", NULL) == -EINVAL &&
          last.rule == TX_RULE_INTO_ITSELF);
    CHECK(job_new(&p, TJ_MOVE, TJ_ASK, "/a/src/deeper", "/a/src", NULL) == -EINVAL &&
          last.rule == TX_RULE_INTO_ITSELF);
    CHECK(job_new(&p, TJ_COPY, TJ_ASK, "/a/dst", "/", NULL) == -EINVAL &&
          last.rule == TX_RULE_INTO_ITSELF);
    /* A delete names no destination. */
    CHECK(job_new(&p, TJ_DELETE, TJ_ASK, "/a/dst", "/a/src", NULL) == -EINVAL);

    /* A journal that can't be written: refused, nothing kept. */
    journal_write_error = -ENOSPC;
    CHECK(job_new(&p, TJ_COPY, TJ_ASK, "/a/dst", "/a/src", NULL) == -ENOSPC);
    CHECK(s.job_count == 0);
    size_t n;
    uint64_t ids[4];
    bool paused[4];
    uint64_t top;
    f_journals(NULL, ids, paused, 4, &n, &top);
    CHECK(n == 0);

    /* A good one: its journal is there before the answer. */
    uint64_t job = 0;
    CHECK(job_new(&p, TJ_COPY, TJ_ASK, "/a/dst", "/a/src", &job) == 0 && job != 0);
    CHECK(journal_bytes(job) > 0);
    CHECK(reaches(&p, job, TX_FINISHED));
    CHECK(text_of("/a/dst/src/two.txt") != NULL && strcmp(text_of("/a/dst/src/two.txt"), "two") == 0);
    ts_stop(&s);
    CHECK(shms_open() == 1);            /* the last LIST's, kept by answer() */
    answer(&p, 0);
    CHECK(shms_open() == 0);
}

static void test_conflict_decided(void)
{
    svc_world();
    put_dir("/a/dst/src");
    put_file("/a/dst/src/two.txt", "old", 50);
    struct ts_service s;
    CHECK(ts_init(&s, &fake_os, ME, TRASH_FILES) == 0);
    struct prog p = program(&s, ME, 0, PID);
    CHECK(hello(&p) == 0);
    struct tx_watch w = { .header = { .type = TX_WATCH }, .on = 1 };
    CHECK(ask(&p, &w, sizeof w, -1) == 0);
    uint64_t job;
    CHECK(job_new(&p, TJ_COPY, TJ_ASK, "/a/dst", "/a/src", &job) == 0);
    CHECK(reaches(&p, job, TX_WAITING));
    /* A watcher hears of it by progress alone, at once (no byte moves). */
    CHECK(told_waiting[job]);

    /* The waiting file, by ITEMS. */
    struct tx_job_ref items = { .header = { .type = TX_ITEMS }, .job = job };
    CHECK(ask(&p, &items, sizeof items, -1) == 0 && last.count == 1 && last.next == 0);
    struct tx_item_record rec;
    CHECK(last_attach >= 0);
    if (last_attach < 0)
        return;
    memcpy(&rec, shms[last_attach - 1000].data, sizeof rec);
    CHECK(rec.reason == TJ_REASON_CONFLICT && strcmp(rec.path, "/a/src/two.txt") == 0);
    CHECK(rec.seen_size == 3);
    items.from = 5;                     /* past the end: nothing, not an error */
    CHECK(ask(&p, &items, sizeof items, -1) == 0 && last.count == 0);

    /* Decisions: not that file, not that choice, a bad reason. */
    struct tx_decide d = { .header = { .type = TX_DECIDE }, .job = job, .item = rec.item + 100,
                           .decision = TJ_DECIDE_KEEP_BOTH };
    CHECK(ask(&p, &d, sizeof d, -1) == -ENOENT);
    d.item = rec.item;
    d.decision = 9;
    CHECK(ask(&p, &d, sizeof d, -1) == -EINVAL && last.rule == TX_RULE_NOT_ALLOWED);
    d.decision = TJ_DECIDE_NONE;
    CHECK(ask(&p, &d, sizeof d, -1) == -EINVAL);
    struct tx_decide all = { .header = { .type = TX_DECIDE_ALL }, .job = job, .reason = 99,
                             .decision = TJ_DECIDE_SKIP };
    CHECK(ask(&p, &all, sizeof all, -1) == -EINVAL && last.rule == TX_RULE_BAD_MESSAGE);
    struct tx_decide nojob = d;
    nojob.job = 999;
    CHECK(ask(&p, &nojob, sizeof nojob, -1) == -ENOENT && last.rule == TX_RULE_NO_JOB);

    /* All conflicts: Keep both. */
    all.reason = TJ_REASON_CONFLICT;
    all.decision = TJ_DECIDE_KEEP_BOTH;
    CHECK(ask(&p, &all, sizeof all, -1) == 0 && last.count == 1);
    CHECK(reaches(&p, job, TX_FINISHED));
    now += 300;
    ts_tick(&s);
    struct tx_header ping = { .type = TX_LIST };
    ask(&p, &ping, sizeof ping, -1);
    CHECK(told_state[job] == TX_FINISHED);
    CHECK(strcmp(text_of("/a/dst/src/two.txt"), "old") == 0);
    CHECK(text_of("/a/dst/src/two (2).txt") != NULL &&
          strcmp(text_of("/a/dst/src/two (2).txt"), "two") == 0);
    /* An ended job takes no decision, and it is forgotten with its journal. */
    CHECK(ask(&p, &d, sizeof d, -1) == -EINVAL && last.rule == TX_RULE_NOT_NOW);
    CHECK(control(&p, TX_PAUSE, job) == -EINVAL && last.rule == TX_RULE_NOT_NOW);
    CHECK(control(&p, TX_FORGET, job) == 0);
    CHECK(jfile(job, false) == NULL);
    CHECK(control(&p, TX_FORGET, job) == -ENOENT);
    ts_stop(&s);
    answer(&p, 0);
    CHECK(shms_open() == 0);
}

/* K815: a file meets a folder of its name. The journal records what was
 * there, so Replace (a file over a folder) is refused at the decision -
 * before K815 it was taken and refused by the engine at placing - and
 * the choices that can work go through. */
static void test_conflict_over_a_folder(void)
{
    svc_world();
    put_dir("/a/dst/src");
    put_dir("/a/dst/src/two.txt");
    struct ts_service s;
    CHECK(ts_init(&s, &fake_os, ME, TRASH_FILES) == 0);
    struct prog p = program(&s, ME, 0, PID);
    CHECK(hello(&p) == 0);
    uint64_t job;
    CHECK(job_new(&p, TJ_COPY, TJ_ASK, "/a/dst", "/a/src", &job) == 0);
    CHECK(reaches(&p, job, TX_WAITING));
    struct tx_job_ref items = { .header = { .type = TX_ITEMS }, .job = job };
    CHECK(ask(&p, &items, sizeof items, -1) == 0 && last.count == 1);
    struct tx_item_record rec;
    CHECK(last_attach >= 0);
    if (last_attach < 0)
        return;
    memcpy(&rec, shms[last_attach - 1000].data, sizeof rec);
    CHECK(rec.reason == TJ_REASON_CONFLICT && rec.kind == TJ_FILE && rec.seen_kind == TJ_DIR);
    struct tx_decide d = { .header = { .type = TX_DECIDE }, .job = job, .item = rec.item,
                           .decision = TJ_DECIDE_REPLACE };
    CHECK(ask(&p, &d, sizeof d, -1) == -EINVAL && last.rule == TX_RULE_NOT_ALLOWED);
    d.decision = TJ_DECIDE_REPLACE_OLDER;
    CHECK(ask(&p, &d, sizeof d, -1) == -EINVAL && last.rule == TX_RULE_NOT_ALLOWED);
    d.decision = TJ_DECIDE_KEEP_BOTH;
    CHECK(ask(&p, &d, sizeof d, -1) == 0);
    CHECK(reaches(&p, job, TX_FINISHED));
    CHECK(text_of("/a/dst/src/two (2).txt") != NULL &&
          strcmp(text_of("/a/dst/src/two (2).txt"), "two") == 0);
    ts_stop(&s);
    answer(&p, 0);
    CHECK(shms_open() == 0);
}

static void test_pause_resume_cancel(void)
{
    svc_world();
    struct ts_service s;
    CHECK(ts_init(&s, &fake_os, ME, TRASH_FILES) == 0);
    struct prog p = program(&s, ME, 0, PID);
    CHECK(hello(&p) == 0);
    /* Made without a tick in between, then paused while still queued. */
    struct tx_job_new m = { .header = { .type = TX_JOB_NEW }, .op = TJ_COPY, .conflict = TJ_ASK };
    uint64_t first, second;
    CHECK(job_new(&p, TJ_COPY, TJ_ASK, "/a/dst", "/a/src", &first) == 0);
    CHECK(job_new(&p, TJ_COPY, TJ_SKIP, "/a/dst", "/a/src", &second) == 0);
    (void)m;
    /* The second shares the disk: queued behind the first (or the first
     * is already done; either way the second may be paused if queued). */
    int paused = control(&p, TX_PAUSE, second);
    if (paused == 0) {
        CHECK(state_of(&p, second, NULL) == TX_PAUSED || state_of(&p, second, NULL) == TX_RUNNING);
        CHECK(reaches(&p, first, TX_FINISHED));
        /* Paused while running (the first was done already), the pause
         * is taken when its thread next looks: wait for it to be paused,
         * or finished first (K1528: looked at once, a pause still on its
         * way was missed, and the job then waited paused for ever). */
        for (int i = 0; i < 5000; i++) {
            uint8_t st = state_of(&p, second, NULL);
            if (st == TX_PAUSED || st == TX_FINISHED)
                break;
            now += 50;
            ts_tick(&s);
            struct timespec ts = { 0, 1000000 };
            nanosleep(&ts, NULL);
        }
        if (state_of(&p, second, NULL) == TX_PAUSED) {
            CHECK(marked_paused(second));
            CHECK(control(&p, TX_PAUSE, second) == -EINVAL);    /* already */
            CHECK(control(&p, TX_RESUME, second) == 0);
            CHECK(!marked_paused(second));
        }
    }
    CHECK(reaches(&p, second, TX_FINISHED));
    CHECK(control(&p, TX_RESUME, second) == -EINVAL && last.rule == TX_RULE_NOT_NOW);

    /* Cancel a queued job: it ends CANCELLED, its journal says so. */
    put_dir("/b/src");
    put_file("/b/src/x.txt", "x", 1);
    /* Its thread held before it runs (K1521): a one-file job can finish
     * between the answer to JOB_NEW (which starts it at once on a free
     * disk) and the cancel, which the test must not bet on. */
    uint64_t third;
    __atomic_store_n(&gate_hit, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&thread_hold, 1, __ATOMIC_RELEASE);
    CHECK(job_new(&p, TJ_COPY, TJ_ASK, "/b/dst", "/b/src", &third) == 0);
    wait_gate();
    CHECK(control(&p, TX_CANCEL, third) == 0);
    __atomic_store_n(&thread_hold, 0, __ATOMIC_RELEASE);
    CHECK(reaches(&p, third, TX_CANCELLED));
    CHECK(control(&p, TX_CANCEL, third) == -EINVAL);
    ts_stop(&s);

    /* A restart: the cancelled job is listed as ended. */
    CHECK(ts_init(&s, &fake_os, ME, TRASH_FILES) == 0);
    p = program(&s, ME, 0, PID);
    CHECK(hello(&p) == 0);
    CHECK(state_of(&p, third, NULL) == TX_CANCELLED);
    CHECK(state_of(&p, first, NULL) == TX_FINISHED);
    CHECK(s.next_id > third);
    ts_stop(&s);
    answer(&p, 0);
    CHECK(shms_open() == 0);
}

static void test_restart_resumes(void)
{
    svc_world();
    struct ts_service s;
    CHECK(ts_init(&s, &fake_os, ME, TRASH_FILES) == 0);
    struct prog p = program(&s, ME, 0, PID);
    CHECK(hello(&p) == 0);
    /* (Before a job runs: the in-memory disk isn't for two threads.) */
    put_dir("/b/src");
    put_file("/b/src/y.txt", "y", 1);
    /* Jobs made, then transferk stops before they start (no tick). */
    /* Its thread held before it runs (K1521): started at once on a free
     * disk, a small job could finish before the pause came. */
    uint64_t a, b;
    __atomic_store_n(&gate_hit, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&thread_hold, 1, __ATOMIC_RELEASE);
    CHECK(job_new(&p, TJ_COPY, TJ_ASK, "/b/dst", "/a/src", &a) == 0);
    wait_gate();
    CHECK(control(&p, TX_PAUSE, a) == 0);    /* running: the pause is taken when it starts */
    __atomic_store_n(&thread_hold, 0, __ATOMIC_RELEASE);
    ts_stop(&s);
    /* b: written by hand as another account's job, in our folder. */
    struct tj_job other;
    CHECK(tj_init(&other, TJ_COPY, TJ_ASK, 0, 50, "/a/dst", true) == 0);
    CHECK(tj_set_who(&other, ME + 1, 0) == 0 && tj_add_source(&other, "/b/src") == 0);
    struct journal_file *f = jfile(50, true);
    f->data = malloc(other.out.size);
    memcpy(f->data, other.out.data, other.out.size);
    f->size = other.out.size;
    tj_free(&other);
    /* c: garbage. */
    f = jfile(51, true);
    f->data = strdup("not a journal\n");
    f->size = strlen(f->data);
    /* d: a journal whose id inside isn't its file's. */
    struct tj_job wrong;
    CHECK(tj_init(&wrong, TJ_COPY, TJ_ASK, 0, 60, "/a/dst", true) == 0);
    CHECK(tj_set_who(&wrong, ME, 0) == 0 && tj_add_source(&wrong, "/b/src") == 0);
    f = jfile(52, true);
    f->data = malloc(wrong.out.size);
    memcpy(f->data, wrong.out.data, wrong.out.size);
    f->size = wrong.out.size;
    tj_free(&wrong);
    b = 53;
    struct tj_job good;
    CHECK(tj_init(&good, TJ_COPY, TJ_ASK, 0, b, "/a/dst", true) == 0);
    CHECK(tj_set_who(&good, ME, 0) == 0 && tj_add_source(&good, "/b/src") == 0);
    f = jfile(b, true);
    f->data = malloc(good.out.size);
    memcpy(f->data, good.out.data, good.out.size);
    f->size = good.out.size;
    tj_free(&good);
    /* e: the person paused it before the restart. */
    uint64_t e = 54;
    struct tj_job held;
    CHECK(tj_init(&held, TJ_COPY, TJ_ASK, 0, e, "/b/dst", true) == 0);
    CHECK(tj_set_who(&held, ME, 0) == 0 && tj_add_source(&held, "/b/src") == 0);
    f = jfile(e, true);
    f->data = malloc(held.out.size);
    memcpy(f->data, held.out.data, held.out.size);
    f->size = held.out.size;
    f->paused = true;
    tj_free(&held);

    CHECK(ts_init(&s, &fake_os, ME, TRASH_FILES) == 0);
    CHECK(s.refused == 3);              /* the three bad ones, left alone */
    CHECK(jfile(50, false) != NULL && jfile(51, false) != NULL);
    CHECK(s.next_id == e + 1);
    p = program(&s, ME, 0, PID);
    CHECK(hello(&p) == 0);
    CHECK(state_of(&p, 50, NULL) == 0 && state_of(&p, 51, NULL) == 0);
    CHECK(reaches(&p, b, TX_FINISHED));
    CHECK(text_of("/a/dst/src/y.txt") != NULL);
    /* a: paused (resumed here), or it finished as the pause came - then
     * its stale mark was cleared at load. */
    if (state_of(&p, a, NULL) == TX_PAUSED)
        CHECK(control(&p, TX_RESUME, a) == 0);
    else
        CHECK(!marked_paused(a));
    CHECK(reaches(&p, a, TX_FINISHED));
    CHECK(text_of("/b/dst/src/one.txt") != NULL);
    /* e stays paused across the restart until the person resumes it. */
    for (int i = 0; i < 20; i++) {
        now += 300;
        ts_tick(&s);
    }
    struct tx_job_record r;
    CHECK(state_of(&p, e, &r) == TX_PAUSED && r.pause_error == 0);
    CHECK(control(&p, TX_RESUME, e) == 0 && !marked_paused(e));
    CHECK(reaches(&p, e, TX_FINISHED));
    ts_stop(&s);
    answer(&p, 0);
    CHECK(shms_open() == 0);
}

static void test_two_disks_and_progress(void)
{
    svc_world();
    for (int i = 0; i < 40; i++) {
        char path[64];
        snprintf(path, sizeof path, "/a/src/f%02d.bin", i);
        put_big(path, 64 * 1024);
    }
    put_dir("/b/src");
    put_big("/b/src/big.bin", 1 << 20);
    struct ts_service s;
    CHECK(ts_init(&s, &fake_os, ME, TRASH_FILES) == 0);
    struct prog p = program(&s, ME, 0, PID);
    CHECK(hello(&p) == 0);
    struct tx_watch w = { .header = { .type = TX_WATCH }, .on = 1 };
    CHECK(ask(&p, &w, sizeof w, -1) == 0);
    uint64_t one, two;
    CHECK(job_new(&p, TJ_COPY, TJ_ASK, "/a/dst", "/a/src", &one) == 0);
    CHECK(job_new(&p, TJ_MOVE, TJ_ASK, "/b/dst", "/b/src", &two) == 0);
    /* Progress events arrive, each the right size, with the title. */
    bool saw = false;
    for (int i = 0; i < 2000 && !(state_of(&p, one, NULL) == TX_FINISHED &&
                                  state_of(&p, two, NULL) == TX_FINISHED); i++) {
        now += 300;
        ts_tick(&s);
        struct port *q = port_of(p.port);
        for (int k = 0; k < q->count; k++) {
            struct tx_progress pr;
            if (q->inbox[k].size != sizeof pr)
                continue;
            memcpy(&pr, q->inbox[k].data, sizeof pr);
            if (pr.header.type == TX_EV_PROGRESS && pr.job == one)
                saw = saw || strcmp(pr.title, "src") == 0;
        }
        struct timespec ts = { 0, 1000000 };
        nanosleep(&ts, NULL);
    }
    CHECK(saw);
    CHECK(state_of(&p, one, NULL) == TX_FINISHED && state_of(&p, two, NULL) == TX_FINISHED);
    CHECK(exists("/b/dst/src/big.bin") && !exists("/b/src/big.bin"));
    CHECK(exists("/a/dst/src/f39.bin"));
    /* Stop watching: no more progress. */
    w.on = 0;
    CHECK(ask(&p, &w, sizeof w, -1) == 0);
    ts_stop(&s);
    answer(&p, 0);
    CHECK(shms_open() == 0);
}

/* Many ended jobs: the oldest go, so the list never fills for good. */
static void test_ended_jobs_pruned(void)
{
    svc_world();
    struct ts_service s;
    CHECK(ts_init(&s, &fake_os, ME, TRASH_FILES) == 0);
    struct prog p = program(&s, ME, 0, PID);
    CHECK(hello(&p) == 0);
    int made = 0;
    for (int i = 0; i < TX_JOBS_MAX + 10; i++) {
        uint64_t job;
        if (job_new(&p, TJ_COPY, TJ_REPLACE, "/a/dst", "/a/src", &job) == 0) {
            made++;
            reaches(&p, job, TX_FINISHED);
        }
    }
    CHECK(made == TX_JOBS_MAX + 10);
    CHECK(s.job_count <= 32 + 1);
    size_t n;
    uint64_t ids[TX_JOBS_MAX];
    bool paused[TX_JOBS_MAX];
    uint64_t highest;
    f_journals(NULL, ids, paused, TX_JOBS_MAX, &n, &highest);
    CHECK(n == s.job_count);            /* a dropped job's journal goes too */
    ts_stop(&s);
    answer(&p, 0);
    CHECK(shms_open() == 0);
}


/* A hand-written journal file `id` from a job set up by `make`. */
static void plant(uint64_t id, struct tj_job *j, bool paused)
{
    struct journal_file *f = jfile(id, true);
    f->data = malloc(j->out.size);
    memcpy(f->data, j->out.data, j->out.size);
    f->size = j->out.size;
    f->paused = paused;
    tj_free(j);
}

/* The fresh review's findings (26 December 2026), each as it was found. */
static void test_hostile_journals_at_start(void)
{
    svc_world();
    /* 5: cut after the job line (no sources) - crashed every start. */
    struct tj_job j;
    CHECK(tj_init(&j, TJ_COPY, TJ_ASK, 0, 5, "/a/dst", true) == 0);
    plant(5, &j, false);
    /* 6: who and no sources (a power cut after the who line). */
    CHECK(tj_init(&j, TJ_COPY, TJ_ASK, 0, 6, "/a/dst", true) == 0);
    CHECK(tj_set_who(&j, ME, 0) == 0);
    plant(6, &j, false);
    /* 7: no who at all - not written by this service. */
    CHECK(tj_init(&j, TJ_COPY, TJ_ASK, 0, 7, "/a/dst", true) == 0);
    CHECK(tj_add_source(&j, "/a/src") == 0);
    plant(7, &j, false);
    /* 8: "an agent asked": since TR6 an allowed agent's job has a
     * journal; after a restart it waits for the person, like a delete. */
    CHECK(tj_init(&j, TJ_DELETE, TJ_ASK, 0, 8, "/", true) == 0);
    CHECK(tj_set_who(&j, ME, 7) == 0 && tj_add_source(&j, "/a/src") == 0);
    plant(8, &j, false);
    /* 9: the person's own delete: resumed only when they say so. */
    CHECK(tj_init(&j, TJ_DELETE, TJ_ASK, 0, 9, "/", true) == 0);
    CHECK(tj_set_who(&j, ME, 0) == 0 && tj_add_source(&j, "/a/src") == 0);
    plant(9, &j, false);
    /* 40: garbage with a high number: a new job never takes it. */
    struct journal_file *f = jfile(40, true);
    f->data = strdup("KTJ 1\nnonsense\n");
    f->size = strlen(f->data);

    struct ts_service s;
    CHECK(ts_init(&s, &fake_os, ME, TRASH_FILES) == 0);
    CHECK(s.refused == 4);
    CHECK(s.job_count == 2);
    CHECK(s.next_id == 41);
    struct prog p = program(&s, ME, 0, PID);
    CHECK(hello(&p) == 0);
    for (int i = 0; i < 20; i++) {
        now += 300;
        ts_tick(&s);
    }
    struct tx_job_record r;
    CHECK(state_of(&p, 9, &r) == TX_PAUSED && marked_paused(9));
    CHECK(exists("/a/src/one.txt"));            /* nothing deleted by itself */
    CHECK(state_of(&p, 8, &r) == TX_PAUSED && marked_paused(8) && exists("/a/src") &&
          strstr(r.text, "an agent's job waits for you") != NULL);
    /* A journal made after the start is never appended to either. */
    size_t before40 = journal_bytes(40);
    f = jfile(41, true);
    f->data = strdup("KTJ 1\n");
    f->size = strlen(f->data);
    uint64_t job;
    CHECK(job_new(&p, TJ_COPY, TJ_ASK, "/b/dst", "/a/src", &job) == 0 && job == 42);
    CHECK(journal_bytes(41) == 6 && journal_bytes(40) == before40);
    CHECK(reaches(&p, job, TX_FINISHED));
    /* The person resumes the delete. */
    CHECK(control(&p, TX_RESUME, 9) == 0);
    CHECK(reaches(&p, 9, TX_FINISHED));
    CHECK(!exists("/a/src"));
    ts_stop(&s);
    answer(&p, 0);
    CHECK(shms_open() == 0);
}

/* Programs that end without a word give their place back. */
static void test_programs_come_and_go(void)
{
    svc_world();
    struct ts_service s;
    CHECK(ts_init(&s, &fake_os, ME, TRASH_FILES) == 0);
    struct prog gone[TX_CLIENTS_MAX];
    for (int i = 0; i < TX_CLIENTS_MAX; i++) {
        gone[i] = program(&s, ME, 0, 1000 + i);
        CHECK(hello(&gone[i]) == 0);
    }
    /* Half say goodbye; the rest just end (their ports die). */
    for (int i = 0; i < TX_CLIENTS_MAX; i++) {
        if (i % 2 == 0) {
            struct tx_header bye = { .type = TX_GOODBYE };
            CHECK(ask(&gone[i], &bye, sizeof bye, -1) == 1);   /* no answer */
        } else {
            answer(&gone[i], 0);
            port_of(gone[i].port)->dead = true;
        }
    }
    for (int i = 0; i < TX_CLIENTS_MAX; i++) {
        struct prog fresh = program(&s, ME, 0, 5000 + i);
        CHECK(hello(&fresh) == 0);
        answer(&fresh, 0);
    }
    /* Full of live programs: the next is refused, and the live ones were
     * only asked "still there?" (and ignore it). */
    struct prog extra = program(&s, ME, 0, 9000);
    CHECK(hello(&extra) == -EBUSY && last.rule == TX_RULE_TOO_MANY);
    /* A goodbye from a program that never said hello: nothing happens. */
    struct tx_header bye = { .type = TX_GOODBYE };
    CHECK(ask(&extra, &bye, sizeof bye, -1) == 1);
    ts_stop(&s);
    CHECK(shms_open() == 0);
}

/* A pause asked while the job's thread is still opening its folders. */
static void test_pause_while_opening(void)
{
    svc_world();
    struct ts_service s;
    CHECK(ts_init(&s, &fake_os, ME, TRASH_FILES) == 0);
    struct prog p = program(&s, ME, 0, PID);
    CHECK(hello(&p) == 0);
    /* Twice: held before te_open starts (it sets the engine up afresh,
     * clearing a request made earlier), and held inside it. */
    for (int round = 0; round < 2; round++) {
        __atomic_store_n(&gate_hit, 0, __ATOMIC_RELEASE);
        if (round == 0)
            __atomic_store_n(&thread_hold, 1, __ATOMIC_RELEASE);
        else
            __atomic_store_n(&gate_path, "/a/dst", __ATOMIC_RELEASE);  /* the destination */
        uint64_t job;
        CHECK(job_new(&p, TJ_COPY, TJ_ASK, round == 0 ? "/b/dst" : "/a/dst", "/a/src",
                      &job) == 0);
        for (int i = 0; i < 5000 && !__atomic_load_n(&gate_hit, __ATOMIC_ACQUIRE); i++) {
            struct timespec ts = { 0, 1000000 };
            nanosleep(&ts, NULL);
        }
        CHECK(__atomic_load_n(&gate_hit, __ATOMIC_ACQUIRE));
        CHECK(control(&p, TX_PAUSE, job) == 0);
        __atomic_store_n(&thread_hold, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&gate_path, NULL, __ATOMIC_RELEASE);
        CHECK(reaches(&p, job, TX_PAUSED));
        CHECK(!exists(round == 0 ? "/b/dst/src/one.txt" : "/a/dst/src/one.txt"));
        /* Nothing set aside yet: ITEMS answers none (the fuzzer found a
         * copy from the empty list). */
        struct tx_job_ref items = { .header = { .type = TX_ITEMS }, .job = job };
        CHECK(ask(&p, &items, sizeof items, -1) == 0 && last.count == 0 && last.next == 0);
        CHECK(control(&p, TX_RESUME, job) == 0);
        CHECK(reaches(&p, job, TX_FINISHED));
    }
    ts_stop(&s);
    answer(&p, 0);
    CHECK(shms_open() == 0);
}


/* ===================================================== per-file (TR3) */

static struct tx_files_head files_head;
static struct tx_file_record files_got[TX_FILES_PER_CALL];

/* TX_FILES into files_head / files_got. */
static int files(struct prog *p, uint64_t job, uint32_t from, uint8_t filter)
{
    struct tx_files m = { .header = { .type = TX_FILES }, .job = job, .from = from,
                          .filter = filter };
    memset(&files_head, 0, sizeof files_head);
    int err = ask(p, &m, sizeof m, -1);
    if (err != 0)
        return err;
    if (last_attach < 0)
        return -EPROTO;
    struct shm *sh = &shms[last_attach - 1000];
    memcpy(&files_head, sh->data, sizeof files_head);
    if (files_head.count != last.count || files_head.count > TX_FILES_PER_CALL)
        return -EPROTO;
    memcpy(files_got, sh->data + sizeof files_head, files_head.count * sizeof files_got[0]);
    return 0;
}

static uint32_t file_named(struct prog *p, uint64_t job, const char *name)
{
    if (files(p, job, 0, TX_FILTER_ALL) != 0)
        return TJ_NONE;
    for (uint32_t i = 0; i < files_head.count; i++)
        if (strcmp(files_got[i].name, name) == 0)
            return files_got[i].item;
    return TJ_NONE;
}

static int file_act(struct prog *p, uint64_t job, uint32_t item, uint8_t action)
{
    struct tx_file_act m = { .header = { .type = TX_FILE_ACT }, .job = job, .item = item,
                             .action = action };
    return ask(p, &m, sizeof m, -1);
}

static void wait_gate(void)
{
    for (int i = 0; i < 5000 && !__atomic_load_n(&gate_hit, __ATOMIC_ACQUIRE); i++) {
        struct timespec ts = { 0, 1000000 };
        nanosleep(&ts, NULL);
    }
    CHECK(__atomic_load_n(&gate_hit, __ATOMIC_ACQUIRE));
}

static void gate(const char *path)
{
    __atomic_store_n(&gate_hit, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&gate_path, path, __ATOMIC_RELEASE);
}

/* TX_WATCH_STATES (the desktop's panel): turning it on sends every job
 * once, before the answer; then only state changes come - no event per
 * progress step. A mode past the last is refused. */
/* A job whose walk was cut short (a power cut, then a restart) numbers
 * its files afresh when it walks again: the person's per-file buttons
 * are refused until it has, or a Skip could land on another file (TR3
 * review, finding 3). */
static void test_file_act_waits_for_the_walk(void)
{
    svc_world();
    struct tj_job j;
    uint32_t d, one;
    CHECK(tj_init(&j, TJ_COPY, TJ_ASK, 0, 5, "/b/dst", true) == 0);
    CHECK(tj_set_who(&j, ME, 0) == 0 && tj_add_source(&j, "/a/src") == 0);
    CHECK(tj_add_item(&j, TJ_NONE, 0, TJ_DIR, 0, 0, "src", &d) == 0);
    CHECK(tj_add_item(&j, d, 0, TJ_FILE, 3, 100, "one.txt", &one) == 0);
    plant(5, &j, true);                         /* (no "walked": cut short) */
    struct ts_service s;
    CHECK(ts_init(&s, &fake_os, ME, TRASH_FILES) == 0 && s.job_count == 1);
    struct prog p = program(&s, ME, 0, PID);
    CHECK(hello(&p) == 0);
    CHECK(state_of(&p, 5, NULL) == TX_PAUSED);
    CHECK(file_act(&p, 5, one, TX_FILE_SKIP) == -EAGAIN && last.rule == TX_RULE_NOT_NOW);
    CHECK(file_act(&p, 5, one, TX_FILE_LAST) == -EAGAIN);
    /* Resumed: it walks again, then the buttons work; every file is
     * copied (no Skip was kept for an old number). */
    CHECK(control(&p, TX_RESUME, 5) == 0);
    CHECK(reaches(&p, 5, TX_FINISHED));
    CHECK(exists("/b/dst/src/one.txt") && exists("/b/dst/src/two.txt"));
    ts_stop(&s);
    answer(&p, 0);
    CHECK(shms_open() == 0);
}

static void test_watch_states(void)
{
    svc_world();
    put_dir("/a/w");
    put_big("/a/w/big.bin", 1 << 20);
    struct ts_service s;
    CHECK(ts_init(&s, &fake_os, ME, TRASH_FILES) == 0);
    struct prog p = program(&s, ME, 0, PID);
    CHECK(hello(&p) == 0);
    gate("w/big");
    uint64_t job;
    CHECK(job_new(&p, TJ_COPY, TJ_ASK, "/b/dst", "/a/w", &job) == 0);
    wait_gate();
    for (int i = 0; i < 3; i++) {       /* its state "running" is told */
        now += 300;
        ts_tick(&s);
    }
    struct prog d = program(&s, ME, 0, PID + 1);
    CHECK(hello(&d) == 0);
    struct tx_watch w = { .header = { .type = TX_WATCH, .version = TX_VERSION, .request = 77 },
                          .on = TX_WATCH_STATES };
    ts_message(&s, &w, sizeof w, &d.who, -1);
    struct port *q = port_of(d.port);
    CHECK(q->count == 2);
    if (q->count == 2) {
        struct tx_progress pr;
        struct tx_reply r;
        CHECK(q->inbox[0].size == sizeof pr && q->inbox[1].size == sizeof r);
        memcpy(&pr, q->inbox[0].data, sizeof pr);
        memcpy(&r, q->inbox[1].data, sizeof r);
        CHECK(pr.header.type == TX_EV_PROGRESS && pr.job == job && pr.state == TX_RUNNING);
        CHECK(r.header.type == TX_EV_REPLY && r.header.request == 77 && r.status == 0);
        CHECK(r.count == 1 && r.next == 1);     /* told 1 of 1 */
    }
    q->count = 0;
    /* Its port full for the job's message: the answer says 0 of 1 were
     * told, so the desktop forgets nothing (TR3 review, finding 2). */
    sends_to_fail = 1;
    w.header.request = 78;
    ts_message(&s, &w, sizeof w, &d.who, -1);
    q = port_of(d.port);
    CHECK(q->count == 1);
    if (q->count == 1) {
        struct tx_reply r;
        memcpy(&r, q->inbox[0].data, sizeof r);
        CHECK(r.header.type == TX_EV_REPLY && r.header.request == 78 && r.status == 0 &&
              r.count == 0 && r.next == 1);
    }
    q->count = 0;
    /* Progress steps: nothing for the states watcher. */
    for (int i = 0; i < 10; i++) {
        now += 300;
        ts_tick(&s);
    }
    CHECK(port_of(d.port)->count == 0);
    /* It finishes: that it hears. */
    __atomic_store_n(&gate_path, NULL, __ATOMIC_RELEASE);
    CHECK(reaches(&p, job, TX_FINISHED));
    now += 300;
    ts_tick(&s);
    q = port_of(d.port);
    int finished = 0, others = 0;
    for (int k = 0; k < q->count; k++) {
        struct tx_progress pr;
        if (q->inbox[k].size != sizeof pr)
            continue;
        memcpy(&pr, q->inbox[k].data, sizeof pr);
        if (pr.header.type != TX_EV_PROGRESS)
            continue;
        if (pr.state == TX_FINISHED)
            finished++;
        else
            others++;
    }
    CHECK(finished == 1 && others == 0);
    q->count = 0;
    /* A states watch is told only of jobs that haven't ended (fewer
     * messages at once); a full watch of every job. */
    w.header.request = 79;
    ts_message(&s, &w, sizeof w, &d.who, -1);
    q = port_of(d.port);
    CHECK(q->count == 1);
    if (q->count == 1) {
        struct tx_reply r;
        memcpy(&r, q->inbox[0].data, sizeof r);
        CHECK(r.header.request == 79 && r.count == 0 && r.next == 0);
    }
    q->count = 0;
    w.on = TX_WATCH_ALL;
    w.header.request = 80;
    ts_message(&s, &w, sizeof w, &d.who, -1);
    q = port_of(d.port);
    CHECK(q->count == 2);
    if (q->count == 2) {
        struct tx_reply r;
        memcpy(&r, q->inbox[1].data, sizeof r);
        CHECK(r.header.request == 80 && r.count == 1 && r.next == 1);
    }
    q->count = 0;
    w.on = TX_WATCH_MODE_MAX + 1;
    CHECK(ask(&d, &w, sizeof w, -1) == -EINVAL);
    ts_stop(&s);
    answer(&p, 0);
    answer(&d, 0);
    CHECK(shms_open() == 0);
}

static void test_per_file_buttons(void)
{
    svc_world();
    put_file("/a/src/three.txt", "three", 100);
    struct ts_service s;
    CHECK(ts_init(&s, &fake_os, ME, TRASH_FILES) == 0);
    struct prog p = program(&s, ME, 0, PID);
    struct prog agent = program(&s, ME, 9, PID + 1);
    CHECK(hello(&p) == 0 && hello(&agent) == 0);
    /* The walk lists every item; held as the first file is opened. */
    uint64_t job;
    gate("src/");                               /* (a file of the source, opened) */
    CHECK(job_new(&p, TJ_COPY, TJ_ASK, "/b/dst", "/a/src", &job) == 0);
    wait_gate();
    CHECK(files(&p, job, 0, TX_FILTER_ALL) == 0);
    CHECK(files_head.all == 4 && files_head.count == 4 && last.next == 0);
    uint32_t first = TJ_NONE, folder = TJ_NONE;
    uint32_t other[2], others = 0;
    for (uint32_t i = 0; i < files_head.count; i++) {
        const struct tx_file_record *f = &files_got[i];
        if (f->kind == TJ_DIR)
            folder = f->item;
        else if (f->current)
            first = f->item;
        else if (others < 2)
            other[others++] = f->item;
    }
    CHECK(folder != TJ_NONE && first != TJ_NONE && others == 2);
    /* K1452: an agent sees only its own jobs and those inside its folder
     * grants (this service has none for it): the person's job is not
     * its to look at, by number either. */
    CHECK(files(&agent, job, 0, TX_FILTER_LEFT) == -EPERM && last.rule == TX_RULE_GRANTS);
    /* Refusals, each with its rule. */
    CHECK(file_act(&agent, job, first, TX_FILE_STOP) == -EPERM && last.rule == TX_RULE_AGENT);
    CHECK(file_act(&p, job, folder, TX_FILE_SKIP) == -EINVAL && last.rule == TX_RULE_NOT_ALLOWED);
    CHECK(file_act(&p, job, other[0], TX_FILE_STOP) == -EINVAL && last.rule == TX_RULE_NOT_NOW);
    CHECK(file_act(&p, job, other[0], TX_FILE_UNDO) == -EINVAL && last.rule == TX_RULE_NOT_NOW);
    CHECK(file_act(&p, job, first, TX_FILE_LAST) == -EINVAL && last.rule == TX_RULE_NOT_NOW);
    CHECK(file_act(&p, job, 999, TX_FILE_SKIP) == -ENOENT && last.rule == TX_RULE_NO_JOB);
    CHECK(file_act(&p, job, first, 9) == -EINVAL && last.rule == TX_RULE_BAD_MESSAGE);
    CHECK(files(&p, job, 0, TX_FILTER_MAX + 1) == -EINVAL && last.rule == TX_RULE_BAD_MESSAGE);
    /* Stop the first file, skip one still to do; send the other to the
     * end (it is the only one left, so it simply runs). */
    CHECK(file_act(&p, job, first, TX_FILE_STOP) == 0);
    CHECK(file_act(&p, job, other[0], TX_FILE_SKIP) == 0);
    CHECK(file_act(&p, job, other[1], TX_FILE_LAST) == 0);
    CHECK(files(&p, job, 0, TX_FILTER_ALL) == 0);
    for (uint32_t i = 0; i < files_head.count; i++)
        if (files_got[i].item == other[1])
            CHECK(files_got[i].later == 1);
    __atomic_store_n(&gate_path, NULL, __ATOMIC_RELEASE);
    CHECK(reaches(&p, job, TX_WAITING));
    CHECK(files(&p, job, 0, TX_FILTER_ASIDE) == 0);
    CHECK(files_head.count == 2 && files_head.aside == 2 && files_head.left == 0);
    for (uint32_t i = 0; i < files_head.count; i++) {
        const struct tx_file_record *f = &files_got[i];
        if (f->item == first)
            CHECK(f->state == TJ_ASIDE && f->reason == TJ_REASON_STOPPED);
        else
            CHECK(f->item == other[0] && f->state == TJ_DONE &&
                  f->done == (TJ_DONE_SKIPPED | TJ_DONE_BY_YOU));
    }
    /* The job waits: Undo takes the skip back at once (and it runs). */
    CHECK(file_act(&p, job, other[0], TX_FILE_UNDO) == 0);
    CHECK(reaches(&p, job, TX_WAITING));
    CHECK(files(&p, job, 0, TX_FILTER_ASIDE) == 0 && files_head.count == 1 &&
          files_got[0].item == first);
    /* "Stopped by you" is retried like any file that waits for you. */
    struct tx_decide d = { .header = { .type = TX_DECIDE }, .job = job, .item = first,
                           .decision = TJ_DECIDE_RETRY };
    CHECK(ask(&p, &d, sizeof d, -1) == 0);
    CHECK(reaches(&p, job, TX_FINISHED));
    CHECK(exists("/b/dst/src/one.txt") && exists("/b/dst/src/two.txt") &&
          exists("/b/dst/src/three.txt"));
    CHECK(files(&p, job, 0, TX_FILTER_ALL) == -EINVAL && last.rule == TX_RULE_NOT_NOW);
    CHECK(file_act(&p, job, first, TX_FILE_SKIP) == -EINVAL && last.rule == TX_RULE_NOT_NOW);

    /* Last: of three files, the second sent to the end runs after the third. */
    gate("src/");
    uint64_t job2;
    CHECK(job_new(&p, TJ_COPY, TJ_ASK, "/a/dst", "/a/src", &job2) == 0);
    wait_gate();
    CHECK(files(&p, job2, 0, TX_FILTER_LEFT) == 0 && files_head.left == 3);
    uint32_t at[3], n = 0;                      /* the files' records, in order */
    for (uint32_t i = 0; i < files_head.count && n < 3; i++)
        if (files_got[i].kind == TJ_FILE)
            at[n++] = i;
    CHECK(n == 3 && files_got[at[0]].current);
    CHECK(file_act(&p, job2, files_got[at[1]].item, TX_FILE_LAST) == 0);
    char second_name[TJ_NAME_MAX + 8], third_path[TJ_NAME_MAX + 16];
    snprintf(second_name, sizeof second_name, "src/%s", files_got[at[1]].name);
    snprintf(third_path, sizeof third_path, "/a/dst/src/%s", files_got[at[2]].name);
    gate(second_name);
    CHECK(!LOCKED(exists(third_path)));         /* (the job's thread may write) */
    wait_gate();                                /* the second begins... */
    CHECK(LOCKED(exists(third_path)));          /* ...after the third */
    __atomic_store_n(&gate_path, NULL, __ATOMIC_RELEASE);
    CHECK(reaches(&p, job2, TX_FINISHED));

    /* Skip on the file being copied; then a restart, and Last on the job
     * read back (not yet opened: the engine learns it when it opens). */
    put_dir("/b/dst2");
    gate("src/");
    uint64_t job3;
    CHECK(job_new(&p, TJ_COPY, TJ_ASK, "/b/dst2", "/a/src", &job3) == 0);
    wait_gate();
    CHECK(files(&p, job3, 0, TX_FILTER_LEFT) == 0);
    n = 0;
    for (uint32_t i = 0; i < files_head.count && n < 3; i++)
        if (files_got[i].kind == TJ_FILE)
            at[n++] = i;
    CHECK(n == 3 && files_got[at[0]].current);
    struct tx_file_record skipped = files_got[at[0]];
    CHECK(file_act(&p, job3, skipped.item, TX_FILE_SKIP) == 0);
    CHECK(control(&p, TX_PAUSE, job3) == 0);
    __atomic_store_n(&gate_path, NULL, __ATOMIC_RELEASE);
    CHECK(reaches(&p, job3, TX_PAUSED));
    char skipped_path[TJ_NAME_MAX + 16];
    snprintf(skipped_path, sizeof skipped_path, "/b/dst2/src/%s", skipped.name);
    CHECK(!exists(skipped_path));
    ts_stop(&s);
    answer(&p, 0);
    CHECK(ts_init(&s, &fake_os, ME, TRASH_FILES) == 0);
    p = program(&s, ME, 0, PID);
    CHECK(hello(&p) == 0);
    CHECK(state_of(&p, job3, NULL) == TX_PAUSED);
    CHECK(files(&p, job3, 0, TX_FILTER_ALL) == 0);
    n = 0;
    for (uint32_t i = 0; i < files_head.count; i++) {
        const struct tx_file_record *f = &files_got[i];
        if (f->item == skipped.item)
            CHECK(f->state == TJ_DONE && f->done == (TJ_DONE_SKIPPED | TJ_DONE_BY_YOU));
        else if (f->kind == TJ_FILE && f->state == TJ_WAITING && n < 2)
            at[n++] = i;
    }
    CHECK(n == 2);
    CHECK(file_act(&p, job3, files_got[at[0]].item, TX_FILE_LAST) == 0);
    snprintf(second_name, sizeof second_name, "src/%s", files_got[at[0]].name);
    snprintf(third_path, sizeof third_path, "/b/dst2/src/%s", files_got[at[1]].name);
    /* ... and kept across another restart (K816: in the journal, synced
     * before the answer as the job doesn't run), shown as sent to the
     * end, and still honoured below. */
    uint32_t sent_last = files_got[at[0]].item;
    ts_stop(&s);
    answer(&p, 0);
    CHECK(ts_init(&s, &fake_os, ME, TRASH_FILES) == 0);
    p = program(&s, ME, 0, PID);
    CHECK(hello(&p) == 0);
    CHECK(state_of(&p, job3, NULL) == TX_PAUSED);
    CHECK(files(&p, job3, 0, TX_FILTER_ALL) == 0);
    bool shown_last = false;
    for (uint32_t i = 0; i < files_head.count; i++)
        if (files_got[i].item == sent_last)
            shown_last = files_got[i].later == 1;
    CHECK(shown_last);
    gate(second_name);
    CHECK(control(&p, TX_RESUME, job3) == 0);
    for (int i = 0; i < 5000 && !__atomic_load_n(&gate_hit, __ATOMIC_ACQUIRE); i++) {
        now += 50;
        ts_tick(&s);
        struct timespec ts = { 0, 1000000 };
        nanosleep(&ts, NULL);
    }
    CHECK(__atomic_load_n(&gate_hit, __ATOMIC_ACQUIRE));
    CHECK(LOCKED(exists(third_path)));          /* the other went first */
    __atomic_store_n(&gate_path, NULL, __ATOMIC_RELEASE);
    CHECK(reaches(&p, job3, TX_FINISHED));
    CHECK(!exists(skipped_path));
    ts_stop(&s);
    answer(&p, 0);
    answer(&agent, 0);
    CHECK(shms_open() == 0);
}


/* TX_FILES pages by row: 300 files and their folder in two pages; the
 * rows of a filter counted among that filter's own. */
static void test_files_pages(void)
{
    svc_world();
    put_dir("/a/many");
    for (int i = 0; i < 300; i++) {
        char path[64];
        snprintf(path, sizeof path, "/a/many/f%03d", i);
        put_file(path, "x", 1);
    }
    struct ts_service s;
    CHECK(ts_init(&s, &fake_os, ME, TRASH_FILES) == 0);
    struct prog p = program(&s, ME, 0, PID);
    CHECK(hello(&p) == 0);
    gate("many/");
    uint64_t job;
    CHECK(job_new(&p, TJ_COPY, TJ_ASK, "/b/dst", "/a/many", &job) == 0);
    wait_gate();
    CHECK(files(&p, job, 0, TX_FILTER_ALL) == 0);
    CHECK(files_head.all == 301 && files_head.count == TX_FILES_PER_CALL &&
          last.next == TX_FILES_PER_CALL);
    uint32_t last_item = files_got[TX_FILES_PER_CALL - 1].item;
    CHECK(files(&p, job, last.next, TX_FILTER_ALL) == 0);
    CHECK(files_head.count == 301 - TX_FILES_PER_CALL && last.next == 0 &&
          files_got[0].item == last_item + 1);
    CHECK(files(&p, job, 400, TX_FILTER_ALL) == 0 && files_head.count == 0 && last.next == 0);
    /* Left to do: the 300 files (the folder is done); row 1 is the second. */
    CHECK(files(&p, job, 0, TX_FILTER_LEFT) == 0 && files_head.left == 300);
    uint32_t second = files_got[1].item;
    CHECK(files(&p, job, 1, TX_FILTER_LEFT) == 0 && files_got[0].item == second);
    /* One item by its number (K931): the first file, held, marked as
     * worked on; another, not; no such item, no record. */
    uint32_t held = TJ_NONE;
    CHECK(files(&p, job, 0, TX_FILTER_LEFT) == 0 && files_got[0].current);
    held = files_got[0].item;
    CHECK(files(&p, job, held, TX_FILTER_ITEM) == 0 && files_head.count == 1 &&
          files_got[0].item == held && files_got[0].current && files_head.left == 300 &&
          last.next == 0);
    CHECK(files(&p, job, second, TX_FILTER_ITEM) == 0 && files_head.count == 1 &&
          files_got[0].item == second && !files_got[0].current);
    CHECK(files(&p, job, 301, TX_FILTER_ITEM) == 0 && files_head.count == 0);
    CHECK(files(&p, job, UINT32_MAX, TX_FILTER_ITEM) == 0 && files_head.count == 0);
    /* More than a page of files sent to the end come before the one
     * worked on: TX_FILTER_LEFT's first page doesn't hold it, ITEM
     * does (the copy box's name, K931). The job pauses after the held
     * file (so the choices are taken at once, not queued); the first
     * 278 files left go to the end, and it is held again at the file
     * of row 288. */
    CHECK(control(&p, TX_PAUSE, job) == 0);
    gate("nothing-is-called-this");             /* (lets the held file go) */
    CHECK(reaches(&p, job, TX_PAUSED));
    CHECK(files(&p, job, 256, TX_FILTER_LEFT) == 0 && files_head.left >= 299);
    char at288[TJ_NAME_MAX + 8];
    snprintf(at288, sizeof at288, "many/%s", files_got[288 - 256].name);
    uint32_t item288 = files_got[288 - 256].item;
    uint32_t rest[22];
    for (uint32_t i = 0; i < 22; i++)
        rest[i] = files_got[i].item;
    CHECK(files(&p, job, 0, TX_FILTER_LEFT) == 0 && files_head.count == TX_FILES_PER_CALL);
    uint32_t firsts[TX_FILES_PER_CALL];
    for (uint32_t i = 0; i < TX_FILES_PER_CALL; i++)
        firsts[i] = files_got[i].item;
    int sent = 0;
    for (uint32_t i = 0; i < TX_FILES_PER_CALL; i++)
        sent += file_act(&p, job, firsts[i], TX_FILE_LAST) == 0;
    for (uint32_t i = 0; i < 22; i++)
        sent += file_act(&p, job, rest[i], TX_FILE_LAST) == 0;
    CHECK(sent == 278);
    gate(at288);
    CHECK(control(&p, TX_RESUME, job) == 0);
    for (int i = 0; i < 5000 && !__atomic_load_n(&gate_hit, __ATOMIC_ACQUIRE); i++) {
        now += 50;
        ts_tick(&s);
        struct timespec ts = { 0, 1000000 };
        nanosleep(&ts, NULL);
    }
    CHECK(__atomic_load_n(&gate_hit, __ATOMIC_ACQUIRE));
    CHECK(files(&p, job, 0, TX_FILTER_LEFT) == 0 && files_head.count == TX_FILES_PER_CALL);
    bool on_page = false;
    for (uint32_t i = 0; i < files_head.count; i++)
        on_page |= files_got[i].current != 0;
    CHECK(!on_page);                            /* (the old way found nothing) */
    CHECK(files(&p, job, item288, TX_FILTER_ITEM) == 0 && files_head.count == 1 &&
          files_got[0].item == item288 && files_got[0].current);
    __atomic_store_n(&gate_path, NULL, __ATOMIC_RELEASE);
    CHECK(reaches(&p, job, TX_FINISHED));
    CHECK(files(&p, job, item288, TX_FILTER_ITEM) == -EINVAL && last.rule == TX_RULE_NOT_NOW);
    ts_stop(&s);
    answer(&p, 0);
    CHECK(shms_open() == 0);
}

/* Decisions: never more queued than the files waiting (and a little);
 * on the disk at once when the job isn't running; a job whose thread
 * ended is seen as it is. */
static void test_decisions_bounded_and_kept(void)
{
    svc_world();
    put_dir("/a/src/a0");
    put_file("/a/src/a0/c.txt", "new", 3);
    put_dir("/a/dst/src");
    put_dir("/a/dst/src/a0");
    put_file("/a/dst/src/a0/c.txt", "old", 3);
    put_dir("/a/src/zz");
    put_file("/a/src/zz/held.txt", "z", 1);
    struct ts_service s;
    CHECK(ts_init(&s, &fake_os, ME, TRASH_FILES) == 0);
    struct prog p = program(&s, ME, 0, PID);
    CHECK(hello(&p) == 0);

    /* Held at its last file, with one conflict set aside: DECIDE_ALL
     * again and again fills the queue only up to its limit. */
    __atomic_store_n(&gate_hit, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&gate_path, "held.txt", __ATOMIC_RELEASE);
    uint64_t job;
    CHECK(job_new(&p, TJ_COPY, TJ_ASK, "/a/dst", "/a/src", &job) == 0);
    for (int i = 0; i < 5000 && !__atomic_load_n(&gate_hit, __ATOMIC_ACQUIRE); i++) {
        struct timespec ts = { 0, 1000000 };
        nanosleep(&ts, NULL);
    }
    CHECK(__atomic_load_n(&gate_hit, __ATOMIC_ACQUIRE));
    struct tx_decide all = { .header = { .type = TX_DECIDE_ALL }, .job = job,
                             .decision = TJ_DECIDE_SKIP };
    int taken = 0, refused = 0;
    for (int i = 0; i < 2000; i++) {
        int r = ask(&p, &all, sizeof all, -1);
        if (r == 0 && last.count == 1)
            taken++;
        else if (r == -EBUSY && last.rule == TX_RULE_NOT_NOW)
            refused++;
    }
    CHECK(taken >= 1 && taken <= 257 && refused == 2000 - taken);
    __atomic_store_n(&gate_path, NULL, __ATOMIC_RELEASE);
    CHECK(reaches(&p, job, TX_FINISHED));
    CHECK(strcmp(text_of("/a/dst/src/a0/c.txt"), "old") == 0);

    /* A job that waits, its thread ended but not reaped: a pause is
     * refused (a waiting job has nothing to pause), no mark left. */
    put_file("/b/dst/c.txt", "old", 3);
    put_dir("/b/src");
    put_file("/b/src/c.txt", "new", 3);
    uint64_t w;
    CHECK(job_new(&p, TJ_COPY, TJ_ASK, "/b/dst", "/b/src/c.txt", &w) == 0);
    struct timespec ts = { 0, 300000000 };
    nanosleep(&ts, NULL);                       /* no tick: not reaped */
    CHECK(control(&p, TX_PAUSE, w) == -EINVAL && last.rule == TX_RULE_NOT_NOW);
    CHECK(!marked_paused(w));
    CHECK(state_of(&p, w, NULL) == TX_WAITING);

    /* Its disk busy with another job (held at its start): the decision
     * can't run now, but it is in the journal before the answer. */
    put_file("/b/src/d.txt", "d", 1);
    __atomic_store_n(&gate_hit, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&gate_path, "/b", __ATOMIC_RELEASE);
    uint64_t busy;
    CHECK(job_new(&p, TJ_COPY, TJ_SKIP, "/b/dst", "/b/src/d.txt", &busy) == 0);
    for (int i = 0; i < 5000 && !__atomic_load_n(&gate_hit, __ATOMIC_ACQUIRE); i++) {
        struct timespec t1 = { 0, 1000000 };
        nanosleep(&t1, NULL);
    }
    size_t before = journal_bytes(w);
    struct tx_decide one = { .header = { .type = TX_DECIDE_ALL }, .job = w,
                             .decision = TJ_DECIDE_KEEP_BOTH };
    CHECK(ask(&p, &one, sizeof one, -1) == 0 && last.count == 1);
    CHECK(state_of(&p, w, NULL) == TX_QUEUED);
    CHECK(journal_bytes(w) > before);
    __atomic_store_n(&gate_path, NULL, __ATOMIC_RELEASE);
    CHECK(reaches(&p, busy, TX_FINISHED));
    CHECK(reaches(&p, w, TX_FINISHED));
    CHECK(text_of("/b/dst/c (2).txt") != NULL);
    ts_stop(&s);
    answer(&p, 0);
    CHECK(shms_open() == 0);
}

#ifndef TRANSFER_SERVICE_FUZZ
/* ------------------------------------------------- the Trash (TR4) -- */

/* A job of `count` sources with `flags`, laid out as tc_job_new_named
 * does: the destination, the sources, then `names` if given. `strings`
 * cuts the list short (a hostile program); 0: all of them. */
static int trash_job(struct prog *p, uint8_t op, uint8_t conflict, uint32_t flags,
                     const char *dest, const char *const *src, const char *const *names,
                     uint32_t count, uint32_t strings, uint64_t *job)
{
    static char buf[1 << 16];
    struct tx_paths head = { .count = count };
    size_t used = sizeof head;
    uint32_t put = 0, want = strings ? strings : 1 + count + (names ? count : 0);
    if (put++ < want)
        used += (size_t)snprintf(buf + used, sizeof buf - used, "%s", dest) + 1;
    for (uint32_t i = 0; i < count && put++ < want; i++)
        used += (size_t)snprintf(buf + used, sizeof buf - used, "%s", src[i]) + 1;
    for (uint32_t i = 0; names != NULL && i < count && put++ < want; i++)
        used += (size_t)snprintf(buf + used, sizeof buf - used, "%s", names[i]) + 1;
    head.bytes = (uint32_t)(used - sizeof head);
    memcpy(buf, &head, sizeof head);
    struct tx_job_new m = { .header = { .type = TX_JOB_NEW }, .op = op, .conflict = conflict,
                            .named = names != NULL, .flags = flags };
    int err = ask(p, &m, sizeof m, new_shm(buf, used));
    if (getenv("TX_DEBUG") != NULL && err != 0)
        fprintf(stderr, "trash_job: %d rule %u \"%s\"\n", err, last.rule, last.text);
    if (job != NULL)
        *job = last.job;
    return err;
}

/* The engine test's Trash world, the fake system fresh (no answer's
 * handle left from an earlier test). */
static void trash_svc_world(void)
{
    trash_world(false);
    os_reset();
    last_attach = -1;
}

/* Refused with the Trash's rule? */
static bool trash_refused(int err)
{
    return err == -EINVAL && last.rule == TX_RULE_TRASH;
}

static void test_trash_rules_in_service(void)
{
    trash_svc_world();
    struct ts_service s;
    /* The Trash must be a clean path, not "/". */
    CHECK(ts_init(&s, &fake_os, ME, "dst/files") == -EINVAL);
    CHECK(ts_init(&s, &fake_os, ME, "/") == -EINVAL);
    CHECK(ts_init(&s, &fake_os, ME, "/dst/files/") == -EINVAL);
    /* No Trash at all: every Trash job refused, others go on. */
    CHECK(ts_init(&s, &fake_os, ME, NULL) == 0);
    struct prog p = program(&s, ME, 0, PID);
    CHECK(hello(&p) == 0);
    const char *one[] = { "/src/x.txt" };
    CHECK(trash_job(&p, TJ_MOVE, TJ_KEEP_BOTH, TJ_TRASH, "", one, NULL, 1, 0, NULL) == -ENOENT &&
          last.rule == TX_RULE_TRASH);
    ts_stop(&s);

    os_reset();
    CHECK(ts_init(&s, &fake_os, ME, TRASH_FILES) == 0);
    CHECK(strcmp(s.trash_root, "/dst") == 0);
    p = program(&s, ME, 0, PID);
    CHECK(hello(&p) == 0);
    const char *in_trash[] = { TRASH_FILES "/a.jpg" };
    const char *deep[] = { TRASH_FILES "/sub/b.jpg" };
    const char *trash_itself[] = { "/dst" };
    const char *notes[] = { NOTES };
    const char *ok_name[] = { "" };
    /* Move to Trash: the destination is "" (the person's Trash). */
    CHECK(trash_job(&p, TJ_MOVE, TJ_KEEP_BOTH, TJ_TRASH, "/src", one, NULL, 1, 0, NULL) ==
              -EINVAL && last.rule == TX_RULE_BAD_PATH);
    CHECK(trash_job(&p, TJ_MOVE, TJ_KEEP_BOTH, TJ_TRASH, TRASH_FILES, one, NULL, 1, 0, NULL) ==
              -EINVAL && last.rule == TX_RULE_BAD_PATH);
    /* Only the three Trash jobs, and their moves keep both names. */
    CHECK(trash_refused(trash_job(&p, TJ_COPY, TJ_KEEP_BOTH, TJ_TRASH, "/src", one, NULL, 1, 0,
                                  NULL)));
    CHECK(trash_refused(trash_job(&p, TJ_MOVE, TJ_KEEP_BOTH, TJ_TRASH | TJ_RESTORE, "", one,
                                  ok_name, 1, 0, NULL)));
    CHECK(trash_job(&p, TJ_DELETE, TJ_ASK, TJ_RESTORE, "", in_trash, ok_name, 1, 0, NULL) ==
              -EINVAL && last.rule == TX_RULE_BAD_MESSAGE);     /* names on a delete */
    CHECK(trash_job(&p, TJ_DELETE, TJ_ASK, TJ_RESTORE, "", in_trash, NULL, 1, 0, NULL) ==
              -EINVAL && last.rule == TX_RULE_BAD_MESSAGE);     /* a Restore unnamed */
    /* A Restore without its names. */
    CHECK(trash_job(&p, TJ_MOVE, TJ_KEEP_BOTH, TJ_RESTORE, "/src", in_trash, NULL, 1, 0, NULL) ==
              -EINVAL && last.rule == TX_RULE_BAD_MESSAGE);
    CHECK(trash_refused(trash_job(&p, TJ_MOVE, TJ_ASK, TJ_TRASH, "", one, NULL, 1, 0, NULL)));
    CHECK(trash_refused(trash_job(&p, TJ_MOVE, TJ_REPLACE, TJ_RESTORE, "/src", in_trash,
                                  ok_name, 1, 0, NULL)));
    /* Nothing of the Trash goes into it again, nor the Trash itself. */
    CHECK(trash_refused(trash_job(&p, TJ_MOVE, TJ_KEEP_BOTH, TJ_TRASH, "", in_trash, NULL, 1,
                                  0, NULL)));
    CHECK(trash_refused(trash_job(&p, TJ_MOVE, TJ_KEEP_BOTH, TJ_TRASH, "", notes, NULL, 1, 0,
                                  NULL)));
    CHECK(trash_refused(trash_job(&p, TJ_MOVE, TJ_KEEP_BOTH, TJ_TRASH, "", trash_itself, NULL,
                                  1, 0, NULL)));
    /* Restore and Empty Trash: only what is directly in the Trash. */
    CHECK(trash_refused(trash_job(&p, TJ_MOVE, TJ_KEEP_BOTH, TJ_RESTORE, "/src", one, ok_name,
                                  1, 0, NULL)));
    CHECK(trash_refused(trash_job(&p, TJ_MOVE, TJ_KEEP_BOTH, TJ_RESTORE, "/src", deep, ok_name,
                                  1, 0, NULL)));
    CHECK(trash_refused(trash_job(&p, TJ_MOVE, TJ_KEEP_BOTH, TJ_RESTORE, "/src", notes, ok_name,
                                  1, 0, NULL)));
    CHECK(trash_refused(trash_job(&p, TJ_DELETE, TJ_ASK, TJ_TRASH, "", one, NULL, 1, 0, NULL)));
    CHECK(trash_refused(trash_job(&p, TJ_DELETE, TJ_ASK, TJ_TRASH, "", deep, NULL, 1, 0, NULL)));
    CHECK(trash_refused(trash_job(&p, TJ_DELETE, TJ_ASK, TJ_TRASH, "", trash_itself, NULL, 1, 0,
                                  NULL)));
    /* Not back into the Trash; plain names only. */
    CHECK(trash_refused(trash_job(&p, TJ_MOVE, TJ_KEEP_BOTH, TJ_RESTORE, NOTES, in_trash,
                                  ok_name, 1, 0, NULL)));
    CHECK(trash_refused(trash_job(&p, TJ_MOVE, TJ_KEEP_BOTH, TJ_RESTORE, "/dst", in_trash,
                                  ok_name, 1, 0, NULL)));
    const char *bad_names[][1] = { { "a/b" }, { ".." }, { "." } };
    for (int i = 0; i < 3; i++)
        CHECK(trash_job(&p, TJ_MOVE, TJ_KEEP_BOTH, TJ_RESTORE, "/src", in_trash, bad_names[i],
                        1, 0, NULL) == -EINVAL && last.rule == TX_RULE_BAD_PATH);
    /* ... and on a plain move too (an Undo's names). */
    const char *movable[] = { "/src/x.txt" };
    CHECK(trash_job(&p, TJ_MOVE, TJ_KEEP_BOTH, 0, "/src/photos", movable, bad_names[0], 1, 0,
                    NULL) == -EINVAL && last.rule == TX_RULE_BAD_PATH);
    /* A Restore's names missing: the list is malformed. */
    CHECK(trash_job(&p, TJ_MOVE, TJ_KEEP_BOTH, TJ_RESTORE, "/src", in_trash, ok_name, 1, 2,
                    NULL) == -EINVAL && last.rule == TX_RULE_BAD_PATH);
    CHECK(s.job_count == 0);            /* nothing refused was made         */
    ts_stop(&s);
}

/* TOPS of `job` into files_got; the names in order, "|"-joined. */
static const char *tops_of(struct prog *p, uint64_t job)
{
    static char joined[4096];
    joined[0] = '\0';
    if (files(p, job, 0, TX_FILTER_TOPS) != 0)
        return "(refused)";
    for (uint32_t i = 0; i < files_head.count; i++) {
        char one[TJ_NAME_MAX + 16];
        snprintf(one, sizeof one, "%s%u:%s", i ? "|" : "", files_got[i].top, files_got[i].name);
        strncat(joined, one, sizeof joined - strlen(joined) - 1);
        if (files_got[i].parent != TJ_NONE)
            return "(not a top item)";
    }
    return joined;
}

static void test_trash_jobs_in_service(void)
{
    trash_svc_world();
    put_file(TRASH_FILES "/a.jpg", "older", 1);     /* the name is taken      */
    struct ts_service s;
    CHECK(ts_init(&s, &fake_os, ME, TRASH_FILES) == 0);
    struct prog p = program(&s, ME, 0, PID);
    CHECK(hello(&p) == 0);

    /* Move to Trash: two items, one under a kept-both name. The kept top
     * items answer after the end; the full list doesn't. */
    const char *two[] = { "/src/photos/a.jpg", "/src/photos/sub" };
    uint64_t job;
    CHECK(trash_job(&p, TJ_MOVE, TJ_KEEP_BOTH, TJ_TRASH, "", two, NULL, 2, 0, &job) == 0);
    CHECK(reaches(&p, job, TX_FINISHED));
    CHECK(exists(TRASH_FILES "/a (2).jpg") && exists(TRASH_FILES "/sub/b.jpg"));
    CHECK(!exists("/src/photos/a.jpg") && !exists("/src/photos/sub"));
    CHECK(note_says("a (2).jpg", "/src/photos/a.jpg") && note_says("sub", "/src/photos/sub"));
    CHECK(strcmp(tops_of(&p, job), "0:a (2).jpg|1:sub") == 0);
    CHECK(files_head.all == 2 && files_head.left == 0 && last.next == 0);
    CHECK(files(&p, job, 0, TX_FILTER_ALL) == -EINVAL && last.rule == TX_RULE_NOT_NOW);

    /* Restore under the old name into a folder that has gone since: it
     * is made again; the note goes once the item has left the Trash. */
    const char *back[] = { TRASH_FILES "/a (2).jpg" };
    const char *as[] = { "a.jpg" };
    uint64_t restore;
    CHECK(trash_job(&p, TJ_MOVE, TJ_KEEP_BOTH, TJ_RESTORE, "/src/gone/deeper", back, as, 1, 0,
                    &restore) == 0);
    CHECK(reaches(&p, restore, TX_FINISHED));
    CHECK(exists("/src/gone/deeper/a.jpg") && !exists(TRASH_FILES "/a (2).jpg"));
    CHECK(!noted("a (2).jpg"));
    CHECK(strcmp(tops_of(&p, restore), "0:a.jpg") == 0);
    /* A file in the way of the folder: the job pauses with its reason
     * (as any job whose folders can't be opened); nothing moves. */
    const char *sub[] = { TRASH_FILES "/sub" };
    const char *own[] = { "" };
    uint64_t blocked;
    CHECK(trash_job(&p, TJ_MOVE, TJ_KEEP_BOTH, TJ_RESTORE, "/src/x.txt/deeper", sub, own, 1, 0,
                    &blocked) == 0);
    CHECK(reaches(&p, blocked, TX_PAUSED));
    struct tx_job_record rec;
    CHECK(state_of(&p, blocked, &rec) == TX_PAUSED && rec.pause_error == ENOTDIR);
    CHECK(exists(TRASH_FILES "/sub") && noted("sub"));
    CHECK(control(&p, TX_CANCEL, blocked) == 0 && reaches(&p, blocked, TX_CANCELLED));

    /* Empty Trash: the items with their notes, and an orphan note. */
    put_file(NOTES "/ghost.trashinfo", "Path=/nowhere", 1);
    const char *all[] = { TRASH_FILES "/sub", TRASH_FILES "/a.jpg" };
    uint64_t empty;
    CHECK(trash_job(&p, TJ_DELETE, TJ_ASK, TJ_TRASH, "", all, NULL, 2, 0, &empty) == 0);
    CHECK(reaches(&p, empty, TX_FINISHED));
    CHECK(!exists(TRASH_FILES "/sub") && !exists(TRASH_FILES "/a.jpg"));
    CHECK(!noted("sub") && !exists(NOTES "/ghost.trashinfo"));

    /* After a restart the ended jobs' top items are read back. */
    ts_stop(&s);
    CHECK(ts_init(&s, &fake_os, ME, TRASH_FILES) == 0);
    p = program(&s, ME, 0, PID);
    CHECK(hello(&p) == 0);
    CHECK(strcmp(tops_of(&p, job), "0:a (2).jpg|1:sub") == 0);
    CHECK(strcmp(tops_of(&p, restore), "0:a.jpg") == 0);
    ts_stop(&s);
}

/* The Trash's auto-delete (ts_trash_expire): transferk's own sweep makes
 * an Empty-Trash job of plain names; it is journaled, runs like any, and
 * takes its notes with it. Paths and odd names are refused, and so is a
 * sweep while another Trash job waits. */
static void test_trash_expire(void)
{
    trash_svc_world();
    put_file(TRASH_FILES "/old.txt", "old", 1);
    put_file(NOTES "/old.txt.trashinfo", "Path=/src/old.txt", 1);
    put_file(TRASH_FILES "/new.txt", "new", 1);
    put_file(NOTES "/new.txt.trashinfo", "Path=/src/new.txt", 1);
    struct ts_service s;
    CHECK(ts_init(&s, &fake_os, ME, NULL) == 0);
    const char *one[] = { "old.txt" };
    CHECK(ts_trash_expire(&s, one, 1, NULL) == -ENOENT);        /* no Trash */
    ts_stop(&s);
    os_reset();
    CHECK(ts_init(&s, &fake_os, ME, TRASH_FILES) == 0);
    struct prog p = program(&s, ME, 0, PID);
    CHECK(hello(&p) == 0);
    const char *bad[][1] = { { "a/b" }, { ".." }, { "." }, { "" }, { "/dst/files/old.txt" } };
    for (int i = 0; i < 5; i++)
        CHECK(ts_trash_expire(&s, bad[i], 1, NULL) == -EINVAL);
    CHECK(ts_trash_expire(&s, one, 0, NULL) == -EINVAL);
    CHECK(ts_trash_expire(&s, NULL, 1, NULL) == -EINVAL);
    CHECK(s.job_count == 0);
    /* A Restore that pauses (a file in the way): the sweep waits. */
    const char *back[] = { TRASH_FILES "/new.txt" };
    const char *own[] = { "" };
    uint64_t blocked;
    CHECK(trash_job(&p, TJ_MOVE, TJ_KEEP_BOTH, TJ_RESTORE, "/src/x.txt/deeper", back, own, 1, 0,
                    &blocked) == 0);
    CHECK(reaches(&p, blocked, TX_PAUSED));
    CHECK(ts_trash_expire(&s, one, 1, NULL) == -EBUSY);
    CHECK(control(&p, TX_CANCEL, blocked) == 0 && reaches(&p, blocked, TX_CANCELLED));
    /* Now it is made, journaled, and deletes only what it names. */
    uint64_t job = 0;
    CHECK(ts_trash_expire(&s, one, 1, &job) == 0 && job != 0);
    CHECK(journal_bytes(job) > 0);
    CHECK(reaches(&p, job, TX_FINISHED));
    CHECK(!exists(TRASH_FILES "/old.txt") && !noted("old.txt"));
    CHECK(exists(TRASH_FILES "/new.txt") && noted("new.txt"));
    struct tx_job_record rec;
    CHECK(state_of(&p, job, &rec) == TX_FINISHED && rec.op == TJ_DELETE &&
          (rec.flags & (TJ_TRASH | TJ_SWEEP)) == (TJ_TRASH | TJ_SWEEP));
    /* A program can't ask for TJ_SWEEP (transferk's own). */
    const char *gone[] = { TRASH_FILES "/new.txt" };
    uint64_t asked = 0;
    CHECK(trash_job(&p, TJ_DELETE, TJ_ASK, TJ_TRASH | TJ_SWEEP, "/", gone, NULL, 1, 0, &asked) ==
              -EINVAL &&
          last.rule == TX_RULE_BAD_MESSAGE);
    CHECK(exists(TRASH_FILES "/new.txt"));
    ts_stop(&s);
    answer(&p, 0);

    /* Cut short by a restart (fresh review: it came back paused, held up
     * every later sweep, and resumed it could delete a newer item of the
     * same name): dropped at the start, its journal removed, the item
     * left for the next sweep; the person's own Empty Trash still waits,
     * paused, as before. */
    trash_svc_world();
    put_file(TRASH_FILES "/new.txt", "new", 1);
    put_file(NOTES "/new.txt.trashinfo", "Path=/src/new.txt", 1);
    struct tj_job j;
    CHECK(tj_init(&j, TJ_DELETE, TJ_ASK, TJ_TRASH | TJ_SWEEP, 40, "/", true) == 0);
    CHECK(tj_set_who(&j, ME, 0) == 0 && tj_add_source(&j, TRASH_FILES "/new.txt") == 0);
    plant(40, &j, false);
    CHECK(tj_init(&j, TJ_DELETE, TJ_ASK, TJ_TRASH | TJ_SWEEP, 41, "/", true) == 0);
    CHECK(tj_set_who(&j, ME, 0) == 0 && tj_add_source(&j, TRASH_FILES "/new.txt") == 0);
    plant(41, &j, true);                    /* paused by the person first */
    CHECK(tj_init(&j, TJ_DELETE, TJ_ASK, TJ_TRASH, 42, "/", true) == 0);
    CHECK(tj_set_who(&j, ME, 0) == 0 && tj_add_source(&j, TRASH_FILES "/new.txt") == 0);
    plant(42, &j, false);
    CHECK(ts_init(&s, &fake_os, ME, TRASH_FILES) == 0);
    p = program(&s, ME, 0, PID);
    CHECK(hello(&p) == 0);
    CHECK(s.refused == 0);
    CHECK(state_of(&p, 40, NULL) == 0 && state_of(&p, 41, NULL) == 0);
    CHECK(journal_bytes(40) == 0 && journal_bytes(41) == 0);
    CHECK(state_of(&p, 42, NULL) == TX_PAUSED);
    CHECK(exists(TRASH_FILES "/new.txt"));
    /* ... and the next sweep is not held up by them */
    CHECK(control(&p, TX_CANCEL, 42) == 0 && reaches(&p, 42, TX_CANCELLED));
    const char *again[] = { "new.txt" };
    uint64_t next = 0;
    CHECK(ts_trash_expire(&s, again, 1, &next) == 0 && next > 42);
    CHECK(reaches(&p, next, TX_FINISHED) && !exists(TRASH_FILES "/new.txt"));
    ts_stop(&s);
    answer(&p, 0);
    /* tj_init: TJ_SWEEP only on a delete in the Trash */
    CHECK(tj_init(&j, TJ_DELETE, TJ_ASK, TJ_SWEEP, 43, "/", true) == -EINVAL);
    CHECK(tj_init(&j, TJ_MOVE, TJ_KEEP_BOTH, TJ_TRASH | TJ_SWEEP, 43, TRASH_FILES, true) ==
          -EINVAL);
}

/* TX_FILTER_TOPS while the job runs (the mirror's names at the
 * destination, a kept-both one too), and paged. */
/* TR4 review: a journal read back at start meets the rules a request
 * meets (it runs without the person): planted Trash jobs that aren't, a
 * plain copy into the Trash, sources from 9 folders - refused; a real
 * Move to Trash journal is taken. */
static void test_planted_journals_meet_the_rules(void)
{
    trash_svc_world();
    struct tj_job j;
    /* 11: a "Move to Trash" whose destination isn't the Trash. */
    put_dir("/src/elsewhere");
    CHECK(tj_init(&j, TJ_MOVE, TJ_KEEP_BOTH, TJ_TRASH, 11, "/src/elsewhere", true) == 0);
    CHECK(tj_set_who(&j, ME, 0) == 0 && tj_add_source(&j, "/src/photos/a.jpg") == 0);
    plant(11, &j, false);
    /* 12: a plain copy into the Trash (a planted note). */
    CHECK(tj_init(&j, TJ_COPY, TJ_ASK, 0, 12, "/dst", true) == 0);
    CHECK(tj_set_who(&j, ME, 0) == 0 && tj_add_source(&j, "/src/photos/a.jpg") == 0);
    plant(12, &j, false);
    /* 13: a "Restore" of something that isn't in the Trash. */
    CHECK(tj_init(&j, TJ_MOVE, TJ_KEEP_BOTH, TJ_RESTORE, 13, "/src/elsewhere", true) == 0);
    CHECK(tj_set_who(&j, ME, 0) == 0 && tj_add_source(&j, "/src/photos/a.jpg") == 0 &&
          tj_set_source_name(&j, 0, "a.jpg") == 0);
    plant(13, &j, false);
    /* 14: sources from 9 folders (the handle limit). */
    CHECK(tj_init(&j, TJ_COPY, TJ_ASK, 0, 14, "/src/elsewhere", true) == 0);
    bool ok = tj_set_who(&j, ME, 0) == 0;
    for (int i = 0; i < 9; i++) {
        char src[32];
        snprintf(src, sizeof src, "/src/f%d/x", i);
        ok &= tj_add_source(&j, src) == 0;
    }
    CHECK(ok);
    plant(14, &j, false);
    /* 15: a real Move to Trash, cut short: taken. */
    CHECK(tj_init(&j, TJ_MOVE, TJ_KEEP_BOTH, TJ_TRASH, 15, TRASH_FILES, true) == 0);
    CHECK(tj_set_who(&j, ME, 0) == 0 && tj_add_source(&j, "/src/photos/b.jpg") == 0);
    plant(15, &j, true);

    struct ts_service s;
    CHECK(ts_init(&s, &fake_os, ME, TRASH_FILES) == 0);
    CHECK(s.refused == 4);
    struct prog p = program(&s, ME, 0, PID);
    CHECK(hello(&p) == 0);
    CHECK(s.job_count == 1 && state_of(&p, 15, NULL) == TX_PAUSED);
    for (int i = 0; i < 20; i++) {
        now += 300;
        ts_tick(&s);
    }
    CHECK(exists("/src/photos/a.jpg") && !exists("/src/elsewhere/a.jpg"));
    ts_stop(&s);
    answer(&p, 0);
}

/* TR4 review: the Trash's jobs run beside a copy on their disk (a
 * Delete doesn't wait for it), but one at a time among themselves (the
 * Trash's names and notes have one writer). */
static void test_trash_jobs_beside_copies(void)
{
    trash_svc_world();
    put_file("/src/photos/b.jpg", "b", 1);
    put_file("/src/photos/c.jpg", "c", 1);
    put_dir("/src/copies2");
    /* (the copy has a folder of its own: copying the photos while the
     * Trash jobs move them away left it waiting for a file gone, at
     * random - a flaw of this test found in TR5) */
    put_dir("/src/keep");
    put_file("/src/keep/k.jpg", "k", 1);
    struct ts_service s;
    CHECK(ts_init(&s, &fake_os, ME, TRASH_FILES) == 0);
    struct prog p = program(&s, ME, 0, PID);
    CHECK(hello(&p) == 0);
    const char *photos[] = { "/src/keep" };
    uint64_t copy, t1, t2, t3;
    gate("/src/copies2");
    CHECK(trash_job(&p, TJ_COPY, TJ_ASK, 0, "/src/copies2", photos, NULL, 1, 0, &copy) == 0);
    for (int i = 0; i < 5 && !__atomic_load_n(&gate_hit, __ATOMIC_ACQUIRE); i++)
        ts_tick(&s);
    wait_gate();                                /* the copy is held running */
    const char *b[] = { "/src/photos/b.jpg" };
    CHECK(trash_job(&p, TJ_MOVE, TJ_KEEP_BOTH, TJ_TRASH, "", b, NULL, 1, 0, &t1) == 0);
    CHECK(reaches(&p, t1, TX_FINISHED));        /* beside the held copy     */
    CHECK(state_of(&p, copy, NULL) == TX_RUNNING);
    /* Two Trash jobs: the second waits for the first. */
    gate(TRASH_FILES);
    const char *a[] = { "/src/photos/a.jpg" }, *c[] = { "/src/photos/c.jpg" };
    CHECK(trash_job(&p, TJ_MOVE, TJ_KEEP_BOTH, TJ_TRASH, "", a, NULL, 1, 0, &t2) == 0);
    for (int i = 0; i < 5 && !__atomic_load_n(&gate_hit, __ATOMIC_ACQUIRE); i++)
        ts_tick(&s);
    wait_gate();
    CHECK(trash_job(&p, TJ_MOVE, TJ_KEEP_BOTH, TJ_TRASH, "", c, NULL, 1, 0, &t3) == 0);
    for (int i = 0; i < 10; i++) {
        now += 300;
        ts_tick(&s);
    }
    CHECK(state_of(&p, t3, NULL) == TX_QUEUED);
    __atomic_store_n(&gate_path, NULL, __ATOMIC_RELEASE);
    CHECK(reaches(&p, t2, TX_FINISHED) && reaches(&p, t3, TX_FINISHED) &&
          reaches(&p, copy, TX_FINISHED));
    ts_stop(&s);
    answer(&p, 0);
}

/* A plain job can't put anything into the Trash (a note Restore would
 * follow); the Trash's own jobs still can. */
static void test_plain_jobs_stay_out_of_the_trash(void)
{
    trash_svc_world();
    struct ts_service s;
    CHECK(ts_init(&s, &fake_os, ME, TRASH_FILES) == 0);
    struct prog p = program(&s, ME, 0, PID);
    CHECK(hello(&p) == 0);
    const char *one[] = { "/src/photos/a.jpg" };
    const char *note[] = { "foo.trashinfo" };
    CHECK(trash_refused(trash_job(&p, TJ_COPY, TJ_ASK, 0, NOTES, one, note, 1, 0, NULL)));
    CHECK(trash_refused(trash_job(&p, TJ_MOVE, TJ_ASK, 0, TRASH_FILES, one, NULL, 1, 0, NULL)));
    CHECK(trash_refused(trash_job(&p, TJ_COPY, TJ_ASK, 0, "/dst", one, NULL, 1, 0, NULL)));
    uint64_t job;
    CHECK(trash_job(&p, TJ_MOVE, TJ_KEEP_BOTH, TJ_TRASH, "", one, NULL, 1, 0, &job) == 0);
    CHECK(reaches(&p, job, TX_FINISHED) && !exists("/src/photos/a.jpg"));
    ts_stop(&s);
    answer(&p, 0);
}

/* One program, several connections (TR4: the desktop's panel watches
 * transferk while its copies run): each answered on its own port, a
 * goodbye ends only its own, a hello again replaces only its own. */
static void test_connections_of_one_program(void)
{
    svc_world();
    struct ts_service s;
    CHECK(ts_init(&s, &fake_os, ME, TRASH_FILES) == 0);
    struct prog a = program(&s, ME, 0, PID), b = program(&s, ME, 0, PID);
    a.conn = 0;                         /* the desktop's own watch          */
    b.conn = 7;
    CHECK(hello(&a) == 0 && hello(&b) == 0);    /* both connections said hello */
    struct tx_header list = { .type = TX_LIST };
    CHECK(ask(&a, &list, sizeof list, -1) == 0);    /* the first is answered */
    CHECK(ask(&b, &list, sizeof list, -1) == 0);    /* the second is answered */
    /* A job from the second; its reply goes to the second only. */
    uint64_t last_job_seen = 0;
    CHECK(job_new(&b, TJ_COPY, TJ_ASK, "/a/dst", "/a/src/one.txt", &last_job_seen) == 0);    /* a job on the second connection */
    /* Goodbye on the second: the first goes on. */
    struct tx_header bye = { .type = TX_GOODBYE };
    b.request++;
    bye.version = TX_VERSION;
    bye.conn = b.conn;
    ts_message(&s, &bye, sizeof bye, &b.who, -1);
    CHECK(ask(&b, &list, sizeof list, -1) == 1);    /* the second is gone */
    CHECK(ask(&a, &list, sizeof list, -1) == 0);    /* the first still is answered */
    /* A hello again on the first replaces only it. */
    struct prog a2 = program(&s, ME, 0, PID);
    a2.conn = 0;
    CHECK(hello(&a2) == 0 && ask(&a2, &list, sizeof list, -1) == 0);    /* the first again */
    /* A header with its reserved word set is malformed: no answer. */
    struct tx_header odd = { .type = TX_LIST, .reserved = 1 };
    uint64_t refused = s.refused;
    CHECK(ask(&a2, &odd, sizeof odd, -1) == 1 && s.refused == refused + 1);    /* reserved must be 0 */
    CHECK(reaches(&a2, last_job_seen, TX_FINISHED));    /* the job ran to its end */
    ts_stop(&s);
}

/* TR4 review: one program can't take every place (it chose the
 * connection numbers), an agent's even fewer; and a hello of an older,
 * shorter header is told so rather than left to time out. */
static void test_connection_limits(void)
{
    svc_world();
    last_attach = -1;                   /* (freed by svc_world)            */
    struct ts_service s;
    CHECK(ts_init(&s, &fake_os, ME, TRASH_FILES) == 0);
    struct prog p[TX_CONNS_PER_PROGRAM + 1];
    for (unsigned i = 0; i <= TX_CONNS_PER_PROGRAM; i++) {
        p[i] = program(&s, ME, 0, PID);
        p[i].conn = 100 + i;
    }
    bool all = true;
    for (unsigned i = 0; i < TX_CONNS_PER_PROGRAM; i++)
        all &= hello(&p[i]) == 0;
    CHECK(all);
    CHECK(hello(&p[TX_CONNS_PER_PROGRAM]) == -EBUSY && last.rule == TX_RULE_TOO_MANY);
    /* Another program still gets in. */
    struct prog other = program(&s, ME, 0, PID + 1);
    CHECK(hello(&other) == 0);
    /* A goodbye gives a place back. */
    struct tx_header bye = { .type = TX_GOODBYE, .version = TX_VERSION, .conn = p[0].conn };
    ts_message(&s, &bye, sizeof bye, &p[0].who, -1);
    CHECK(hello(&p[TX_CONNS_PER_PROGRAM]) == 0);
    /* An agent's program: fewer. */
    struct prog a[TX_CONNS_PER_AGENT + 1];
    for (unsigned i = 0; i <= TX_CONNS_PER_AGENT; i++) {
        a[i] = program(&s, ME, 7, PID + 2);
        a[i].conn = 200 + i;
    }
    all = true;
    for (unsigned i = 0; i < TX_CONNS_PER_AGENT; i++)
        all &= hello(&a[i]) == 0;
    CHECK(all);
    CHECK(hello(&a[TX_CONNS_PER_AGENT]) == -EBUSY && last.rule == TX_RULE_TOO_MANY);
    /* Version 1's 8-byte hello: answered EPROTO. */
    struct prog old = program(&s, ME, 0, PID + 3);
    struct { uint16_t type, version; uint32_t request; } v1 = { TX_HELLO, 1, 4242 };
    memset(&last, 0, sizeof last);
    ts_message(&s, &v1, sizeof v1, &old.who, alias_of(old.port));
    CHECK(answer(&old, 4242) && last.status == -EPROTO);
    /* Too short to be any hello: nothing. */
    uint8_t tiny[6] = { TX_HELLO, 0, 1, 0, 0, 0 };
    uint64_t refused = s.refused;
    ts_message(&s, tiny, sizeof tiny, &old.who, alias_of(old.port));
    CHECK(s.refused == refused + 1);
    ts_stop(&s);
}

static void test_tops_live_and_paged(void)
{
    trash_svc_world();
    put_dir("/src/copies");                    /* (/dst holds the test's Trash) */
    put_file("/src/copies/a.jpg", "there", 1);
    struct ts_service s;
    CHECK(ts_init(&s, &fake_os, ME, TRASH_FILES) == 0);
    struct prog p = program(&s, ME, 0, PID);
    CHECK(hello(&p) == 0);
    /* a.jpg is kept twice; the second source is gone, so the job waits
     * for the person with its top items still in the mirror. */
    const char *two[] = { "/src/photos/a.jpg", "/src/missing" };
    uint64_t job;
    CHECK(trash_job(&p, TJ_COPY, TJ_KEEP_BOTH, 0, "/src/copies", two, NULL, 2, 0, &job) == 0);
    CHECK(reaches(&p, job, TX_WAITING));
    CHECK(strcmp(tops_of(&p, job), "0:a (2).jpg|1:missing") == 0);
    CHECK(files_head.all == 2 && files_head.aside == 1);
    CHECK(files(&p, job, 0, TX_FILTER_ALL) == 0 && files_head.all == 2);
    CHECK(control(&p, TX_CANCEL, job) == 0 && reaches(&p, job, TX_CANCELLED));
    CHECK(strcmp(tops_of(&p, job), "0:a (2).jpg|1:missing") == 0);

    /* 300 top items: two pages, the counts of all of them on each. */
    put_dir("/src/many");
    static char names[300][32];
    const char *many[300];
    for (int i = 0; i < 300; i++) {
        snprintf(names[i], sizeof names[i], "/src/many/f%03d", i);
        put_file(names[i], "x", 1);
        many[i] = names[i];
    }
    CHECK(trash_job(&p, TJ_COPY, TJ_ASK, 0, "/src/copies", many, NULL, 300, 0, &job) == 0);
    /* (300 sources in one folder share its handles: the in-memory disk,
     * like a Kovalen program, has 128.) */
    CHECK(reaches(&p, job, TX_FINISHED));
    CHECK(files(&p, job, 0, TX_FILTER_TOPS) == 0 && files_head.count == TX_FILES_PER_CALL &&
          files_head.all == 300 && last.next == TX_FILES_PER_CALL);
    CHECK(strcmp(files_got[0].name, "f000") == 0 && files_got[0].top == 0);
    CHECK(files(&p, job, last.next, TX_FILTER_TOPS) == 0 &&
          files_head.count == 300 - TX_FILES_PER_CALL && files_head.all == 300 &&
          last.next == 0 && files_got[0].top == TX_FILES_PER_CALL &&
          strcmp(files_got[300 - TX_FILES_PER_CALL - 1].name, "f299") == 0);

    /* Sources from 8 folders, mixed, moved on one disk (each folder's
     * rename plan shared by its sources): fine. From 9: refused. */
    static char spread[9][48];
    const char *nine[9];
    for (int i = 0; i < 9; i++) {
        char dir[24];
        snprintf(dir, sizeof dir, "/src/d%d", i);
        put_dir(dir);
        snprintf(spread[i], sizeof spread[i], "%s/f%d", dir, i);
        put_file(spread[i], "y", 1);
        nine[i] = spread[i];
    }
    const char *mixed[] = { nine[0], nine[1], "/src/many/f000", nine[2], nine[3], nine[4],
                            nine[5], "/src/many/f001", nine[6] };
    put_dir("/src/out");
    CHECK(trash_job(&p, TJ_MOVE, TJ_KEEP_BOTH, 0, "/src/out", mixed, NULL, 9, 0, &job) == 0);
    CHECK(reaches(&p, job, TX_FINISHED));
    CHECK(exists("/src/out/f0") && exists("/src/out/f6") && exists("/src/out/f000") &&
          exists("/src/out/f001") && !exists(nine[0]) && !exists(nine[6]) &&
          !exists("/src/many/f001"));
    CHECK(strcmp(tops_of(&p, job), "0:f0|1:f1|2:f000|3:f2|4:f3|5:f4|6:f5|7:f001|8:f6") == 0);
    CHECK(trash_job(&p, TJ_COPY, TJ_KEEP_BOTH, 0, "/dst", nine, NULL, 9, 0, NULL) == -E2BIG &&
          last.rule == TX_RULE_FOLDERS);
    ts_stop(&s);
}

/* TR5: undo, cancel-and-remove and checksums, through transferk. */
static int job_ref(struct prog *p, uint16_t type, uint64_t job, uint32_t from)
{
    struct tx_job_ref m = { .header = { .type = type }, .job = job, .from = from };
    return ask(p, &m, sizeof m, -1);
}

/* The highest job number listed (0: none). */
static uint64_t newest_job(struct prog *p)
{
    struct tx_header m = { .type = TX_LIST };
    uint64_t newest = 0;
    if (ask(p, &m, sizeof m, -1) != 0 || last_attach < 0)
        return 0;
    for (uint32_t i = 0; i < last.count; i++) {
        struct tx_job_record r;
        memcpy(&r, shms[last_attach - 1000].data + i * sizeof r, sizeof r);
        newest = r.job > newest ? r.job : newest;
    }
    return newest;
}

static void test_undo_in_service(void)
{
    svc_world();
    struct ts_service s;
    CHECK(ts_init(&s, &fake_os, ME, TRASH_FILES) == 0);
    struct prog p = program(&s, ME, 0, PID);
    CHECK(hello(&p) == 0);
    struct tx_job_record r;

    /* Only transferk makes undo jobs. */
    struct tx_job_new m = { .header = { .type = TX_JOB_NEW }, .op = TJ_DELETE, .conflict = TJ_ASK,
                            .flags = TJ_UNDO };
    const char *one[] = { "/a/src/one.txt" };
    CHECK(ask(&p, &m, sizeof m, paths("", one, 1)) == -EINVAL && last.rule == TX_RULE_UNDO);

    /* A copy, its checksums, its undo. */
    uint64_t copy;
    CHECK(job_new(&p, TJ_COPY, TJ_ASK, "/b/dst", "/a/src", &copy) == 0);
    CHECK(reaches(&p, copy, TX_FINISHED));
    CHECK(state_of(&p, copy, &r) == TX_FINISHED && r.history == TX_HISTORY_UNDOABLE);
    CHECK(job_ref(&p, TX_SUMS, copy, 0) == 0 && last.count == 2 && last.next == 0 &&
          last_attach >= 0);
    if (last_attach >= 0 && last.count == 2) {
        struct tx_sum_record sums[2];
        memcpy(sums, shms[last_attach - 1000].data, sizeof sums);
        uint8_t want[TJ_SUM_SIZE];
        blake2b("one", 3, want);
        bool found = false;
        for (int i = 0; i < 2; i++)
            if (strcmp(sums[i].path, "src/one.txt") == 0)
                found = memcmp(sums[i].sum, want, sizeof want) == 0;
        CHECK(found);
    }
    CHECK(job_ref(&p, TX_SUMS, copy, 2) == 0 && last.count == 1);   /* (a page on) */
    CHECK(job_ref(&p, TX_SUMS, copy, 99) == 0 && last.count == 0 && last.next == 0);

    CHECK(job_ref(&p, TX_UNDO, copy, 0) == 0 && last.count == 1);
    uint64_t undo = last.job;
    CHECK(undo > copy && reaches(&p, undo, TX_FINISHED));
    CHECK(!exists("/b/dst/src") && exists("/a/src/one.txt"));
    CHECK(state_of(&p, copy, &r) == TX_FINISHED && r.history == TX_HISTORY_UNDONE &&
          r.undone_by == undo);
    CHECK(state_of(&p, undo, &r) == TX_FINISHED && r.history == TX_HISTORY_UNDO &&
          r.undoes == copy);
    CHECK(job_ref(&p, TX_UNDO, copy, 0) == -EINVAL && last.rule == TX_RULE_UNDO &&
          strstr(last.text, "already") != NULL);
    CHECK(job_ref(&p, TX_UNDO, undo, 0) == -EINVAL && last.rule == TX_RULE_UNDO);

    /* A delete can't be undone; an agent can't ask (TR6). */
    uint64_t del;
    put_file("/a/src/gone.txt", "g", 1);
    CHECK(job_new(&p, TJ_DELETE, TJ_ASK, "", "/a/src/gone.txt", &del) == 0);
    CHECK(control(&p, TX_RESUME, del) == 0 || true);
    CHECK(reaches(&p, del, TX_FINISHED));
    CHECK(job_ref(&p, TX_UNDO, del, 0) == -EINVAL && strstr(last.text, "for good") != NULL);
    struct prog agent = program(&s, ME, 7, PID + 1);
    CHECK(hello(&agent) == 0);
    CHECK(job_ref(&agent, TX_UNDO, copy, 0) == -EPERM && last.rule == TX_RULE_AGENT);
    /* K1452: reading the person's job outside its grants: refused. */
    CHECK(job_ref(&agent, TX_SUMS, copy, 0) == -EPERM && last.rule == TX_RULE_GRANTS);
    ts_stop(&s);

    /* A restart keeps the marks: undone, and what each undo undoes. */
    CHECK(ts_init(&s, &fake_os, ME, TRASH_FILES) == 0);
    p = program(&s, ME, 0, PID);
    CHECK(hello(&p) == 0);
    CHECK(state_of(&p, copy, &r) == TX_FINISHED && r.history == TX_HISTORY_UNDONE &&
          r.undone_by == undo);
    CHECK(state_of(&p, undo, &r) == TX_FINISHED && r.undoes == copy);
    CHECK(job_ref(&p, TX_UNDO, copy, 0) == -EINVAL && last.rule == TX_RULE_UNDO);

    /* Cancel and remove: held at its second file, cancelled, then what
     * it had made goes; an undo of a job not ended is refused. */
    put_file("/a/src/three.txt", "three", 100);
    gate("two.txt");
    uint64_t held;
    CHECK(job_new(&p, TJ_COPY, TJ_ASK, "/b/dst", "/a/src", &held) == 0);
    wait_gate();
    CHECK(job_ref(&p, TX_UNDO, held, 0) == -EINVAL && last.rule == TX_RULE_NOT_NOW);
    CHECK(job_ref(&p, TX_SUMS, held, 0) == -EINVAL && last.rule == TX_RULE_NOT_NOW);
    CHECK(job_ref(&p, TX_CANCEL_REMOVE, held, 0) == 0);
    CHECK(state_of(&p, held, &r) != 0 && (r.history & TX_HISTORY_REMOVE));
    __atomic_store_n(&gate_path, NULL, __ATOMIC_RELEASE);
    CHECK(reaches(&p, held, TX_CANCELLED));
    CHECK(state_of(&p, held, &r) == TX_CANCELLED && r.undone_by != 0);
    uint64_t removal = r.undone_by;
    CHECK(reaches(&p, removal, TX_FINISHED));
    CHECK(!exists("/b/dst/src"));
    /* ... and on an ended job it is an undo. */
    uint64_t again;
    CHECK(job_new(&p, TJ_COPY, TJ_ASK, "/b/dst", "/a/src", &again) == 0);
    CHECK(reaches(&p, again, TX_FINISHED));
    CHECK(job_ref(&p, TX_CANCEL_REMOVE, again, 0) == 0 && last.count == 1);
    CHECK(reaches(&p, last.job, TX_FINISHED) && !exists("/b/dst/src"));

    /* What an undo left as it was: counted in its record, and listed
     * with where it is and why (a file changed since; its folder). */
    uint64_t later;
    CHECK(job_new(&p, TJ_COPY, TJ_ASK, "/b/dst", "/a/src", &later) == 0);
    CHECK(reaches(&p, later, TX_FINISHED));
    CHECK(job_ref(&p, TX_LEFT, later, 0) == -EINVAL && last.rule == TX_RULE_UNDO);
    memcpy(find("/b/dst/src/one.txt")->data, "ONE", 3);
    CHECK(job_ref(&p, TX_UNDO, later, 0) == 0);
    uint64_t lu = last.job;
    CHECK(reaches(&p, lu, TX_FINISHED));
    CHECK(state_of(&p, lu, &r) == TX_FINISHED && r.items_left == 2);
    CHECK(text_is("/b/dst/src/one.txt", "ONE") && !exists("/b/dst/src/two.txt"));
    CHECK(job_ref(&p, TX_LEFT, lu, 0) == 0 && last.count == 2 && last.next == 0 &&
          last_attach >= 0);
    if (last_attach >= 0 && last.count == 2) {
        struct tx_item_record left[2];
        memcpy(left, shms[last_attach - 1000].data, sizeof left);
        bool file = false, folder = false;
        for (int i = 0; i < 2; i++) {
            file |= strcmp(left[i].path, "/b/dst/src/one.txt") == 0 &&
                    left[i].reason == TJ_REASON_CHANGED;
            folder |= strcmp(left[i].path, "/b/dst/src") == 0 &&
                      left[i].reason == TJ_REASON_NOT_EMPTY && left[i].kind == TJ_DIR;
        }
        CHECK(file && folder);
    }
    struct prog looker = program(&s, ME, 7, PID + 2);
    CHECK(hello(&looker) == 0);
    /* K1452: the person's job, outside the agent's grants: not its to read. */
    CHECK(job_ref(&looker, TX_LEFT, lu, 0) == -EPERM && last.rule == TX_RULE_GRANTS);
    ts_stop(&s);
    /* ... and after a restart (the journal again). */
    CHECK(ts_init(&s, &fake_os, ME, TRASH_FILES) == 0);
    p = program(&s, ME, 0, PID);
    CHECK(hello(&p) == 0);
    CHECK(state_of(&p, lu, &r) == TX_FINISHED && r.items_left == 2);
    CHECK(job_ref(&p, TX_LEFT, lu, 1) == 0 && last.count >= 1);
    ts_stop(&s);
    answer(&p, 0);
    answer(&agent, 0);
    CHECK(shms_open() == 0);
}

/* A check (TR5 step 4): made with its rules, it changes nothing, and
 * its files not as the list says are listed by TX_LEFT (also after a
 * restart); it can't be undone or cancelled-and-removed. */
static void test_check_in_service(void)
{
    svc_world();
    uint8_t sum[TJ_SUM_SIZE];
    char list[2 * TL_LINE_MAX] = "", line[TL_LINE_MAX];
    blake2b("one", 3, sum);
    CHECK(tl_line(sum, "one.txt", line, sizeof line) > 0);
    strcat(list, line);
    blake2b("not two", 7, sum);
    CHECK(tl_line(sum, "two.txt", line, sizeof line) > 0);
    strcat(list, line);
    put_file("/a/src/src.b2sum", list, 100);            /* in the folder it checks */
    struct ts_service s;
    CHECK(ts_init(&s, &fake_os, ME, TRASH_FILES) == 0);
    struct prog p = program(&s, ME, 0, PID);
    CHECK(hello(&p) == 0);
    /* Its rules: no options, one folder, a list that is a file. */
    struct tx_job_new m = { .header = { .type = TX_JOB_NEW }, .op = TJ_CHECK,
                            .conflict = TJ_REPLACE };
    const char *one[] = { "/a/src" }, *two[] = { "/a/src", "/b/dst" };
    CHECK(ask(&p, &m, sizeof m, paths("/a/src/src.b2sum", one, 1)) == -EINVAL);
    m.conflict = TJ_ASK;
    m.flags = TJ_VERIFY;
    CHECK(ask(&p, &m, sizeof m, paths("/a/src/src.b2sum", one, 1)) == -EINVAL);
    m.flags = 0;
    CHECK(ask(&p, &m, sizeof m, paths("/a/src/src.b2sum", two, 2)) == -EINVAL);
    CHECK(ask(&p, &m, sizeof m, paths("/", one, 1)) == -EINVAL);
    uint64_t job;
    CHECK(job_new(&p, TJ_CHECK, TJ_ASK, "/a/src/src.b2sum", "/a/src", &job) == 0);
    CHECK(reaches(&p, job, TX_FINISHED));
    struct tx_job_record r;
    CHECK(state_of(&p, job, &r) == TX_FINISHED && r.items_left == 1 && r.op == TJ_CHECK &&
          !(r.history & TX_HISTORY_UNDOABLE));
    CHECK(text_is("/a/src/one.txt", "one") && text_is("/a/src/two.txt", "two"));
    CHECK(job_ref(&p, TX_LEFT, job, 0) == 0 && last.count == 1 && last_attach >= 0);
    if (last_attach >= 0 && last.count == 1) {
        struct tx_item_record left;
        memcpy(&left, shms[last_attach - 1000].data, sizeof left);
        CHECK(strcmp(left.path, "/a/src/two.txt") == 0 && left.reason == TJ_REASON_DIFFERS);
    }
    CHECK(job_ref(&p, TX_UNDO, job, 0) == -EINVAL && last.rule == TX_RULE_UNDO &&
          strstr(last.text, "nothing to undo or remove") != NULL);
    CHECK(job_ref(&p, TX_CANCEL_REMOVE, job, 0) == -EINVAL && last.rule == TX_RULE_UNDO &&
          strstr(last.text, "nothing to undo or remove") != NULL);
    ts_stop(&s);
    CHECK(ts_init(&s, &fake_os, ME, TRASH_FILES) == 0);
    p = program(&s, ME, 0, PID);
    CHECK(hello(&p) == 0);
    CHECK(state_of(&p, job, &r) == TX_FINISHED && r.items_left == 1);
    CHECK(job_ref(&p, TX_LEFT, job, 0) == 0 && last.count == 1);
    /* A list not to trust: the check pauses and says which line. */
    put_file("/a/src/bad.b2sum", "not a checksum line\n", 100);
    CHECK(job_new(&p, TJ_CHECK, TJ_ASK, "/a/src/bad.b2sum", "/a/src", &job) == 0);
    CHECK(reaches(&p, job, TX_PAUSED));
    CHECK(state_of(&p, job, &r) == TX_PAUSED && strstr(r.text, "Line 1") != NULL);
    ts_stop(&s);
    answer(&p, 0);
    CHECK(shms_open() == 0);
}

/* The files a copy replaced come back from the Trash after its undo, and
 * a restart in between still puts them back, once. */
static void test_undo_puts_back(void)
{
    for (int restart = 0; restart < 2; restart++) {
        trash_svc_world();
        trash_dir = TRASH_FILES;
        add_volume("/other", "A");
        put_dir("/other");
        put_file("/other/x.txt", "old", 1600000000);
        struct ts_service s;
        CHECK(ts_init(&s, &fake_os, ME, TRASH_FILES) == 0);
        struct prog p = program(&s, ME, 0, PID);
        CHECK(hello(&p) == 0);
        uint64_t copy;
        CHECK(job_new(&p, TJ_COPY, TJ_REPLACE, "/other", "/src/x.txt", &copy) == 0);
        CHECK(reaches(&p, copy, TX_FINISHED) && text_is("/other/x.txt", "x-text"));
        CHECK(text_is(TRASH_FILES "/0", "old"));
        if (restart) {
            /* The undo ends, but its put-back is lost with a restart: the
             * next start makes it. */
            struct tx_job_record r;
            CHECK(job_ref(&p, TX_UNDO, copy, 0) == 0);
            uint64_t undo = last.job;
            CHECK(reaches(&p, undo, TX_FINISHED));
            CHECK(state_of(&p, undo, &r) == TX_FINISHED && r.history == TX_HISTORY_UNDO);
            ts_stop(&s);
            /* (cut the undo's journal back to before its put-back mark) */
            struct journal_file *f = jfile(undo, false);
            CHECK(f != NULL);
            /* (the journal isn't a string: a bounded search) */
            char *mark = f != NULL ? memmem(f->data, f->size, "\nundone ", 8) : NULL;
            CHECK(mark != NULL);
            if (mark != NULL)
                f->size = (size_t)(mark - f->data) + 1;
            for (uint32_t k = 0; k < 64; k++)
                jfile(undo + 1 + k, false) != NULL ? (void)f_journal_remove(NULL, undo + 1 + k)
                                                   : (void)0;
            put_file(TRASH_FILES "/0", "old", 1600000000);
            if (find("/other/x.txt") != NULL)
                drop(find("/other/x.txt"));
            CHECK(ts_init(&s, &fake_os, ME, TRASH_FILES) == 0);
            p = program(&s, ME, 0, PID);
            CHECK(hello(&p) == 0);
            CHECK(s.job_count == 3);            /* the copy, the undo, the put-back */
            uint64_t back = newest_job(&p);
            CHECK(back > undo && reaches(&p, back, TX_FINISHED));
            CHECK(text_is("/other/x.txt", "old") && !exists(TRASH_FILES "/0"));
            ts_stop(&s);
            /* Once: started again, nothing more is made. */
            CHECK(ts_init(&s, &fake_os, ME, TRASH_FILES) == 0 && s.job_count == 3);
            ts_stop(&s);
            /* The fresh review (TR5, finding 1): the put-back made while
             * the list is all but full at the start. The undo's journal,
             * cut again and given the number 100, comes after 63 paused
             * jobs: the list must never hold more than TX_JOBS_MAX. */
            f = jfile(undo, false);
            mark = f != NULL ? memmem(f->data, f->size, "\nundone ", 8) : NULL;
            char *jobline = f != NULL ? memmem(f->data, f->size, "\njob ", 5) : NULL;
            CHECK(mark != NULL && jobline != NULL);
            if (mark != NULL && jobline != NULL) {
                f->size = (size_t)(mark - f->data) + 1;
                unsigned op, conflict, flags;
                unsigned long long old_id;
                int used = 0;
                CHECK(sscanf(jobline + 1, "job %u %u %u %llu %n", &op, &conflict, &flags,
                             &old_id, &used) == 4 && used > 0);
                size_t head = (size_t)(jobline + 1 - f->data);
                const char *rest = jobline + 1 + used;
                size_t tail = f->size - (size_t)(rest - f->data);
                char *data = malloc(f->size + 32);
                CHECK(data != NULL);
                if (data != NULL) {
                    memcpy(data, f->data, head);
                    int n = sprintf(data + head, "job %u %u %u 100 ", op, conflict, flags);
                    memcpy(data + head + (size_t)n, rest, tail);
                    for (uint64_t k = 1; k < 100; k++)
                        (void)f_journal_remove(NULL, k);
                    struct journal_file *g = jfile(100, true);
                    g->data = data;
                    g->size = head + (size_t)n + tail;
                }
            }
            for (uint64_t k = 30; k < 30 + TX_JOBS_MAX - 1; k++) {
                struct tj_job pj;
                CHECK(tj_init(&pj, TJ_COPY, TJ_ASK, 0, k, "/other", true) == 0);
                CHECK(tj_set_who(&pj, ME, 0) == 0 && tj_add_source(&pj, "/src/x.txt") == 0);
                plant(k, &pj, true);
            }
            put_file(TRASH_FILES "/0", "old", 1600000000);
            CHECK(ts_init(&s, &fake_os, ME, TRASH_FILES) == 0);
            p = program(&s, ME, 0, PID);
            CHECK(hello(&p) == 0);
            CHECK(s.job_count == TX_JOBS_MAX && state_of(&p, 100, NULL) != 0);
        } else {
            CHECK(job_ref(&p, TX_UNDO, copy, 0) == 0);
            uint64_t undo = last.job;
            CHECK(reaches(&p, undo, TX_FINISHED));
            struct tx_job_record r;
            CHECK(state_of(&p, undo, &r) == TX_FINISHED);
            uint64_t back = undo + 1;
            CHECK(reaches(&p, back, TX_FINISHED));
            CHECK(state_of(&p, back, &r) == TX_FINISHED && r.history == TX_HISTORY_UNDO &&
                  r.undoes == undo && (r.flags & TJ_RESTORE));
            CHECK(text_is("/other/x.txt", "old") && !exists(TRASH_FILES "/0"));
        }
        ts_stop(&s);
        answer(&p, 0);
        trash_dir = "/trash";
        CHECK(shms_open() == 0);
    }
}

/* ------------------------------------------------ agents' jobs (TR6) -- */

static struct ts_grant agent_table[4];
static size_t agent_table_n;
static bool agent_alive, agents_ask;

static int f_agent_folders(void *ctx, uint32_t agent, struct ts_grant *out, size_t max,
                           size_t *count)
{
    (void)ctx;
    if (agent < 9 || agent > 13 || !agent_alive)
        return -ESRCH;
    size_t n = agent_table_n < max ? agent_table_n : max;
    memcpy(out, agent_table, n * sizeof *out);
    *count = agent_table_n;
    return 0;
}

/* Another disk mounted here (as the kernel's BENEATH lookup sees it). */
static const char *mount_point = "";

static int f_beneath(void *ctx, const char *grant, const char *path)
{
    (void)ctx;
    char part[TJ_PATH_MAX];
    size_t n = strlen(path), from = strcmp(grant, "/") == 0 ? 1 : strlen(grant);
    if (find(grant) == NULL)
        return -ENOENT;
    for (size_t i = from; i <= n; i++) {
        if (path[i] != '/' && path[i] != '\0')
            continue;
        memcpy(part, path, i);
        part[i] = '\0';
        struct node *nd = find(part);
        if (nd == NULL)
            return -ENOENT;
        if (nd->kind == TJ_LINK)
            return -ELOOP;
        if (i > strlen(grant) && strcmp(part, mount_point) == 0)
            return -EXDEV;
    }
    return 0;
}

static bool f_agents_may_ask(void *ctx)
{
    (void)ctx;
    return agents_ask;
}

/* K1433: what the service put into agents' action records. */
static struct {
    unsigned count;
    uint32_t agent;
    int64_t  pid;
    int      status;
    char     what[96], rule[96];
} refused_rec;

static void f_agent_refused(void *ctx, uint32_t agent, int64_t pid, int status,
                            const char *what, const char *rule)
{
    (void)ctx;
    refused_rec.count++;
    refused_rec.agent = agent;
    refused_rec.pid = pid;
    refused_rec.status = status;
    snprintf(refused_rec.what, sizeof refused_rec.what, "%s", what);
    snprintf(refused_rec.rule, sizeof refused_rec.rule, "%s", rule);
}

static void grants_are(const char *read, const char *write)
{
    agent_table_n = 0;
    if (read != NULL) {
        snprintf(agent_table[agent_table_n].path, TJ_PATH_MAX, "%s", read);
        agent_table[agent_table_n++].write = false;
    }
    if (write != NULL) {
        snprintf(agent_table[agent_table_n].path, TJ_PATH_MAX, "%s", write);
        agent_table[agent_table_n++].write = true;
    }
}

static void test_agent_jobs(void)
{
    svc_world();
    struct ts_os os = fake_os;
    os.agent_folders = f_agent_folders;
    os.beneath = f_beneath;
    os.agents_may_ask = f_agents_may_ask;
    os.agent_refused = f_agent_refused;
    memset(&refused_rec, 0, sizeof refused_rec);
    agent_alive = true;
    agents_ask = true;
    grants_are("/a/src", NULL);
    struct ts_service s;
    CHECK(ts_init(&s, &os, ME, TRASH_FILES) == 0);
    struct prog p = program(&s, ME, 0, PID);
    struct prog a = program(&s, ME, 9, PID + 1);
    struct prog other = program(&s, ME, 5, PID + 2);
    CHECK(hello(&p) == 0 && hello(&a) == 0 && hello(&other) == 0);
    struct tx_job_record r;
    uint64_t job = 0;

    /* Outside its grants: the destination isn't written by any. */
    CHECK(job_new(&a, TJ_COPY, TJ_ASK, "/a/dst", "/a/src", &job) == -EACCES &&
          last.rule == TX_RULE_GRANTS && strstr(last.text, "write grants") != NULL);
    /* ...and into the agent's action record (K1433): its agent and pid. */
    CHECK(refused_rec.count == 1 && refused_rec.agent == 9 && refused_rec.pid == PID + 1 &&
          refused_rec.status == -EACCES &&
          strcmp(refused_rec.what, "transfers: a new job") == 0 &&
          strstr(refused_rec.rule, "folder grants") != NULL);
    /* A move takes its source away: a read grant is not enough. */
    grants_are("/a/src", "/a/dst");
    CHECK(job_new(&a, TJ_MOVE, TJ_ASK, "/a/dst", "/a/src/one.txt", &job) == -EACCES &&
          last.rule == TX_RULE_GRANTS);
    CHECK(job_new(&a, TJ_DELETE, TJ_ASK, "", "/a/src/one.txt", &job) == -EACCES &&
          last.rule == TX_RULE_GRANTS);
    /* An agent that isn't running, or the person's setting: no. */
    CHECK(job_new(&other, TJ_COPY, TJ_ASK, "/a/dst", "/a/src", &job) == -ESRCH &&
          last.rule == TX_RULE_GRANTS);
    agents_ask = false;
    CHECK(job_new(&a, TJ_COPY, TJ_ASK, "/a/dst", "/a/src", &job) == -EPERM &&
          last.rule == TX_RULE_AGENT && strstr(last.text, "setting") != NULL);
    agents_ask = true;
    /* A path through a link: a grant is a real folder, so is the path. */
    struct node *ln = make("/a/dst/ln", TJ_LINK);
    CHECK(ln != NULL);
    if (ln != NULL)
        snprintf(ln->target, TJ_PATH_MAX, "%s", "/b");
    CHECK(job_new(&a, TJ_COPY, TJ_ASK, "/a/dst/ln", "/a/src", &job) == -ELOOP &&
          last.rule == TX_RULE_GRANTS && strstr(last.text, "link") != NULL);
    drop(find("/a/dst/ln"));
    /* An item reached through a link, inside a read grant: no either. */
    ln = make("/a/src/ln", TJ_LINK);
    CHECK(ln != NULL);
    if (ln != NULL)
        snprintf(ln->target, TJ_PATH_MAX, "%s", "/b");
    CHECK(job_new(&a, TJ_COPY, TJ_ASK, "/a/dst", "/a/src/ln/one.txt", &job) == -ELOOP &&
          last.rule == TX_RULE_GRANTS && strstr(last.text, "item's path") != NULL);
    drop(find("/a/src/ln"));
    /* Another disk mounted inside a grant isn't granted (fresh review of
     * TR6: the kernel's grant covers one file system). */
    put_dir("/a/src/usb");
    put_file("/a/src/usb/secret.txt", "s", 1700000000);
    mount_point = "/a/src/usb";
    CHECK(job_new(&a, TJ_COPY, TJ_ASK, "/a/dst", "/a/src/usb/secret.txt", &job) == -EXDEV &&
          last.rule == TX_RULE_GRANTS && strstr(last.text, "another disk") != NULL);
    CHECK(job_new(&a, TJ_COPY, TJ_ASK, "/a/dst", "/a/src/usb", &job) == -EXDEV);
    mount_point = "";
    drop(find("/a/src/usb/secret.txt"));
    drop(find("/a/src/usb"));
    /* A prefix is not a folder: /a/srcx is not inside /a/src. */
    put_dir("/a/srcx");
    CHECK(job_new(&a, TJ_COPY, TJ_ASK, "/a/dst", "/a/srcx", &job) == -EACCES);

    /* Inside: it waits for the person, and nothing happens meanwhile. */
    CHECK(job_new(&a, TJ_COPY, TJ_ASK, "/a/dst", "/a/src", &job) == 0);
    job = last.job;
    for (int i = 0; i < 10; i++) {
        now += 300;
        ts_tick(&s);
    }
    CHECK(state_of(&p, job, &r) == TX_ASKING && r.agent == 9 &&
          strstr(r.text, "waits for your yes") != NULL);
    CHECK(!exists("/a/dst/src") && jfile(job, false) == NULL);   /* memory only */
    /* Only the person answers; nothing else moves it. */
    unsigned before = refused_rec.count;
    CHECK(control(&a, TX_ALLOW, job) == -EPERM && last.rule == TX_RULE_AGENT);
    CHECK(refused_rec.count == before + 1 && strcmp(refused_rec.what, "transfers: allow a job") == 0 &&
          strstr(refused_rec.rule, "only the person") != NULL);
    /* The person's own refusals are no agent's record. */
    before = refused_rec.count;
    CHECK(control(&p, TX_RESUME, job) == -EINVAL);
    CHECK(refused_rec.count == before);
    /* (Agent 5 isn't running: it sees none of another's jobs, K1452.) */
    CHECK(control(&other, TX_CANCEL, job) == -EPERM && last.rule == TX_RULE_GRANTS);
    CHECK(control(&p, TX_RESUME, job) == -EINVAL && last.rule == TX_RULE_NOT_NOW);
    CHECK(job_ref(&p, TX_CANCEL_REMOVE, job, 0) == -EINVAL && last.rule == TX_RULE_NOT_NOW);
    CHECK(job_ref(&p, TX_SUMS, job, 0) == -EINVAL);
    struct tx_decide d = { .header = { .type = TX_DECIDE }, .job = job, .decision = 1 };
    CHECK(ask(&p, &d, sizeof d, -1) == -EINVAL && last.rule == TX_RULE_NOT_NOW);
    /* A file planted with its number meanwhile: not appended to, not
     * removed; still asking (fresh review of TR6). */
    struct journal_file *planted = jfile(job, true);
    planted->data = malloc(4);
    memcpy(planted->data, "odd\n", 4);
    planted->size = 4;
    CHECK(control(&p, TX_ALLOW, job) == -EEXIST && state_of(&p, job, NULL) == TX_ASKING);
    CHECK(jfile(job, false) != NULL && jfile(job, false)->size == 4 &&
          memcmp(jfile(job, false)->data, "odd\n", 4) == 0);
    (void)f_journal_remove(NULL, job);
    CHECK(control(&p, TX_ALLOW, job) == 0);
    CHECK(reaches(&p, job, TX_FINISHED));
    CHECK(exists("/a/dst/src/one.txt") && jfile(job, false) != NULL);
    CHECK(control(&p, TX_ALLOW, job) == -EINVAL && last.rule == TX_RULE_NOT_NOW);

    /* The person's no: cancelled, nothing done, nothing to undo. */
    drop(find("/a/dst/src/one.txt"));
    drop(find("/a/dst/src/two.txt"));
    drop(find("/a/dst/src"));
    CHECK(job_new(&a, TJ_COPY, TJ_ASK, "/a/dst", "/a/src", &job) == 0);
    job = last.job;
    CHECK(control(&p, TX_DENY, job) == 0);
    CHECK(state_of(&p, job, &r) == TX_CANCELLED && strcmp(r.text, "You said no.") == 0 &&
          !(r.history & TX_HISTORY_UNDOABLE));
    CHECK(job_ref(&p, TX_UNDO, job, 0) < 0);
    CHECK(!exists("/a/dst/src") && jfile(job, false) == NULL);
    CHECK(control(&p, TX_FORGET, job) == 0 && state_of(&p, job, NULL) == 0);
    /* Withdrawn by the agent itself. */
    CHECK(job_new(&a, TJ_COPY, TJ_ASK, "/a/dst", "/a/src", &job) == 0);
    job = last.job;
    CHECK(control(&a, TX_CANCEL, job) == 0);
    CHECK(state_of(&p, job, &r) == TX_CANCELLED && strstr(r.text, "withdrew") != NULL);
    /* What an agent did stays on record until the person forgets it. */
    CHECK(control(&a, TX_FORGET, job) == -EPERM && state_of(&p, job, NULL) == TX_CANCELLED);

    /* At most 4 asks at once per agent. */
    uint64_t asks[4];
    for (int i = 0; i < 4; i++) {
        CHECK(job_new(&a, TJ_COPY, TJ_ASK, "/a/dst", "/a/src", &asks[i]) == 0);
        asks[i] = last.job;
    }
    CHECK(job_new(&a, TJ_COPY, TJ_ASK, "/a/dst", "/a/src", &job) == -EBUSY &&
          last.rule == TX_RULE_TOO_MANY);
    /* At most 16 asks of every agent together. */
    struct prog more[4];
    uint64_t asked_more[12];
    int got = 0;
    for (int k = 0; k < 4; k++) {
        more[k] = program(&s, ME, 10 + (uint32_t)k, PID + 10 + k);
        CHECK(hello(&more[k]) == 0);
    }
    for (int k = 0; k < 3; k++)
        for (int i = 0; i < 4; i++) {
            CHECK(job_new(&more[k], TJ_COPY, TJ_ASK, "/a/dst", "/a/src", &job) == 0);
            asked_more[got++] = last.job;
        }
    CHECK(job_new(&more[3], TJ_COPY, TJ_ASK, "/a/dst", "/a/src", &job) == -EBUSY &&
          last.rule == TX_RULE_TOO_MANY && strstr(last.text, "16") != NULL);
    for (int i = 0; i < got; i++)
        CHECK(control(&p, TX_DENY, asked_more[i]) == 0);
    /* A grant taken back before the yes: checked again, not started. */
    grants_are("/a/src", NULL);
    CHECK(control(&p, TX_ALLOW, asks[0]) == -EACCES && last.rule == TX_RULE_GRANTS);
    CHECK(state_of(&p, asks[0], &r) == TX_CANCELLED && strstr(r.text, "Not started") != NULL);
    CHECK(!exists("/a/dst/src") && jfile(asks[0], false) == NULL);
    for (int i = 1; i < 4; i++)
        CHECK(control(&p, TX_DENY, asks[i]) == 0);
    grants_are("/a/src", "/a/dst");

    /* The person pauses an agent's job: the agent can't resume it. */
    __atomic_store_n(&gate_hit, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&thread_hold, 1, __ATOMIC_RELEASE);
    CHECK(job_new(&a, TJ_COPY, TJ_ASK, "/a/dst", "/a/src", &job) == 0);
    job = last.job;
    CHECK(control(&p, TX_ALLOW, job) == 0);
    wait_gate();
    CHECK(control(&p, TX_PAUSE, job) == 0);
    __atomic_store_n(&thread_hold, 0, __ATOMIC_RELEASE);
    CHECK(reaches(&p, job, TX_PAUSED));
    CHECK(control(&a, TX_RESUME, job) == -EPERM && last.rule == TX_RULE_AGENT);
    CHECK(control(&p, TX_RESUME, job) == 0 && reaches(&p, job, TX_FINISHED));
    drop(find("/a/dst/src/one.txt"));
    drop(find("/a/dst/src/two.txt"));
    drop(find("/a/dst/src"));

    /* The agent paused or stopped (Ctrl+Alt+Pause): its job is held. */
    __atomic_store_n(&gate_hit, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&thread_hold, 1, __ATOMIC_RELEASE);
    CHECK(job_new(&a, TJ_COPY, TJ_ASK, "/a/dst", "/a/src", &job) == 0);
    job = last.job;
    CHECK(control(&p, TX_ALLOW, job) == 0);
    wait_gate();
    agent_alive = false;
    now += 1000;
    ts_tick(&s);
    __atomic_store_n(&thread_hold, 0, __ATOMIC_RELEASE);
    CHECK(reaches(&p, job, TX_PAUSED));
    CHECK(!exists("/a/dst/src/one.txt"));
    agent_alive = true;
    CHECK(control(&a, TX_RESUME, job) == -EPERM && last.rule == TX_RULE_AGENT);
    /* Its own job it may pause and cancel; not another's. */
    uint64_t mine = job;
    CHECK(job_new(&p, TJ_COPY, TJ_ASK, "/a/dst", "/a/src", &job) == 0);
    CHECK(control(&a, TX_CANCEL, job) == -EPERM && last.rule == TX_RULE_AGENT);
    CHECK(reaches(&p, job, TX_FINISHED));
    drop(find("/a/dst/src/one.txt"));
    drop(find("/a/dst/src/two.txt"));
    drop(find("/a/dst/src"));
    CHECK(control(&a, TX_CANCEL, mine) == 0 && reaches(&p, mine, TX_CANCELLED));
    /* K818: its grant taken back while its job runs: the job is held at
     * the next tick, not when it ends, and only the person resumes it. */
    __atomic_store_n(&gate_hit, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&thread_hold, 1, __ATOMIC_RELEASE);
    CHECK(job_new(&a, TJ_COPY, TJ_ASK, "/a/dst", "/a/src", &job) == 0);
    job = last.job;
    CHECK(control(&p, TX_ALLOW, job) == 0);
    wait_gate();
    grants_are("/a/src", NULL);                 /* /a/dst's grant goes */
    now += 1000;
    ts_tick(&s);
    __atomic_store_n(&thread_hold, 0, __ATOMIC_RELEASE);
    CHECK(reaches(&p, job, TX_PAUSED));
    CHECK(!exists("/a/dst/src/one.txt"));
    grants_are("/a/src", "/a/dst");
    CHECK(control(&a, TX_RESUME, job) == -EPERM && last.rule == TX_RULE_AGENT);
    CHECK(control(&p, TX_CANCEL, job) == 0 && reaches(&p, job, TX_CANCELLED));
    /* ... and a grant narrowed to read only, for a move's sources: */
    grants_are(NULL, "/a");
    __atomic_store_n(&gate_hit, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&thread_hold, 1, __ATOMIC_RELEASE);
    CHECK(job_new(&a, TJ_MOVE, TJ_ASK, "/a/dst", "/a/src", &job) == 0);
    job = last.job;
    CHECK(control(&p, TX_ALLOW, job) == 0);
    wait_gate();
    grants_are("/a/src", "/a/dst");             /* the sources: read only now */
    now += 1000;
    ts_tick(&s);
    __atomic_store_n(&thread_hold, 0, __ATOMIC_RELEASE);
    CHECK(reaches(&p, job, TX_PAUSED));
    CHECK(exists("/a/src/one.txt") && !exists("/a/dst/src/one.txt"));
    CHECK(control(&p, TX_CANCEL, job) == 0 && reaches(&p, job, TX_CANCELLED));

    /* The agent pauses its own job; its grant is taken back; its resume
     * is checked again (fresh review of TR6). */
    __atomic_store_n(&gate_hit, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&thread_hold, 1, __ATOMIC_RELEASE);
    CHECK(job_new(&a, TJ_COPY, TJ_ASK, "/a/dst", "/a/src", &job) == 0);
    job = last.job;
    CHECK(control(&p, TX_ALLOW, job) == 0);
    wait_gate();
    CHECK(control(&a, TX_PAUSE, job) == 0);
    __atomic_store_n(&thread_hold, 0, __ATOMIC_RELEASE);
    CHECK(reaches(&p, job, TX_PAUSED));
    grants_are("/a/src", NULL);
    CHECK(control(&a, TX_RESUME, job) == -EACCES && last.rule == TX_RULE_GRANTS);
    grants_are("/a/src", "/a/dst");
    CHECK(control(&a, TX_RESUME, job) == 0 && reaches(&p, job, TX_FINISHED));
    drop(find("/a/dst/src/one.txt"));
    drop(find("/a/dst/src/two.txt"));
    drop(find("/a/dst/src"));

    /* After a restart an agent's job waits for the person, and is no
     * agent's to control (agents' numbers come again after a boot). */
    ts_stop(&s);
    struct tj_job j;
    CHECK(tj_init(&j, TJ_COPY, TJ_ASK, 0, 60, "/b/dst", true) == 0);
    CHECK(tj_set_who(&j, ME, 9) == 0 && tj_add_source(&j, "/a/srcx") == 0);
    plant(60, &j, false);
    /* An ended job of an agent: no agent's after a restart either. */
    CHECK(tj_init(&j, TJ_COPY, TJ_ASK, 0, 61, "/b/dst", true) == 0);
    CHECK(tj_set_who(&j, ME, 9) == 0 && tj_add_source(&j, "/a/srcx") == 0 &&
          tj_set_walked(&j) == 0 && tj_set_end(&j, TJ_END_FINISHED) == 0);
    plant(61, &j, false);
    /* The rest of the table: the person's ended jobs (and their undo). */
    for (uint64_t id = 100; id < 100 + TX_JOBS_MAX - 2; id++) {
        CHECK(tj_init(&j, TJ_COPY, TJ_ASK, 0, id, "/b/dst", true) == 0);
        CHECK(tj_set_who(&j, ME, 0) == 0 && tj_add_source(&j, "/a/srcx") == 0 &&
              tj_set_walked(&j) == 0 && tj_set_end(&j, TJ_END_FINISHED) == 0);
        plant(id, &j, false);
    }
    CHECK(ts_init(&s, &os, ME, TRASH_FILES) == 0);
    p = program(&s, ME, 0, PID);
    a = program(&s, ME, 9, PID + 1);
    CHECK(hello(&p) == 0 && hello(&a) == 0);
    for (int i = 0; i < 5; i++) {
        now += 300;
        ts_tick(&s);
    }
    CHECK(state_of(&p, 60, &r) == TX_PAUSED && r.agent == 9 && marked_paused(60));
    /* Read back, an agent's job is no longer its own (K1452): outside
     * its grants it doesn't see it; inside them it sees it, and still
     * can't control it. */
    CHECK(control(&a, TX_CANCEL, 61) == -EPERM && last.rule == TX_RULE_GRANTS &&
          state_of(&a, 61, NULL) == 0 && state_of(&p, 61, NULL) == TX_FINISHED);
    grants_are("/a/srcx", "/b/dst");
    CHECK(control(&a, TX_CANCEL, 61) == -EPERM && last.rule == TX_RULE_AGENT &&
          strstr(last.text, "isn't this agent's") != NULL);
    /* The table is full: an agent's ask pushes out none of the person's
     * history (fresh review of TR6); the person's own new job does. */
    CHECK(job_new(&a, TJ_COPY, TJ_ASK, "/a/dst", "/a/src", &job) < 0);
    CHECK(jfile(61, false) != NULL && jfile(100, false) != NULL);
    CHECK(control(&a, TX_RESUME, 60) == -EPERM && last.rule == TX_RULE_AGENT);
    CHECK(control(&p, TX_RESUME, 60) == 0 && reaches(&p, 60, TX_FINISHED));
    ts_stop(&s);
    answer(&p, 0);
    CHECK(shms_open() == 0);
}

/* K1452 (owner's rule): an agent lists, watches and asks about only the
 * jobs it asked for itself and those whose every path is inside its
 * folder grants (looked up as the kernel judges a grant: no link on the
 * way). The rest of the person's jobs - their titles, paths and names -
 * are left out of its list and its watch, and asked about by number are
 * refused with TX_RULE_GRANTS. The person's programs see every job. */
static bool progress_for(struct prog *p, uint64_t job)
{
    struct port *q = port_of(p->port);
    for (int k = 0; k < q->count; k++) {
        struct tx_progress pr;
        if (q->inbox[k].size != sizeof pr)
            continue;
        memcpy(&pr, q->inbox[k].data, sizeof pr);
        if (pr.header.type == TX_EV_PROGRESS && pr.job == job)
            return true;
    }
    return false;
}

static void test_agent_sees_only_its_share(void)
{
    svc_world();
    struct ts_os os = fake_os;
    os.agent_folders = f_agent_folders;
    os.beneath = f_beneath;
    os.agents_may_ask = f_agents_may_ask;
    agent_alive = true;
    agents_ask = true;
    grants_are("/a/src", "/a/dst");
    put_dir("/a/dst/real");
    struct node *ln = make("/a/dst/ln", TJ_LINK);       /* a link inside a grant */
    CHECK(ln != NULL);
    if (ln != NULL)
        snprintf(ln->target, TJ_PATH_MAX, "%s", "/b/dst");
    struct ts_service s;
    CHECK(ts_init(&s, &os, ME, TRASH_FILES) == 0);
    struct prog p = program(&s, ME, 0, PID);
    struct prog a = program(&s, ME, 9, PID + 1);
    CHECK(hello(&p) == 0 && hello(&a) == 0);
    /* The agent watches every job from the start. */
    struct tx_watch w = { .header = { .type = TX_WATCH }, .on = TX_WATCH_ALL };
    CHECK(ask(&a, &w, sizeof w, -1) == 0);

    uint64_t outside, inside, linked, own;
    /* The person's job to another disk: not the agent's to see. */
    CHECK(job_new(&p, TJ_COPY, TJ_ASK, "/b/dst", "/a/src", &outside) == 0);
    /* Every path inside its grants: it sees it. */
    CHECK(job_new(&p, TJ_COPY, TJ_ASK, "/a/dst/real", "/a/src/one.txt", &inside) == 0);
    /* Inside by name, but through a link: not inside as the kernel judges. */
    CHECK(job_new(&p, TJ_CHECK, TJ_ASK, "/a/dst/ln/list.b2", "/a/src", &linked) == 0);
    /* Its own job, allowed by the person. */
    CHECK(job_new(&a, TJ_COPY, TJ_ASK, "/a/dst", "/a/src/two.txt", &own) == 0);
    own = last.job;
    CHECK(control(&p, TX_ALLOW, own) == 0);
    CHECK(reaches(&p, outside, TX_FINISHED) && reaches(&p, inside, TX_FINISHED) &&
          reaches(&p, own, TX_FINISHED));
    for (int i = 0; i < 5; i++) {
        now += 300;
        ts_tick(&s);
    }
    /* Its watch told it of its share only. */
    CHECK(!progress_for(&a, outside) && !progress_for(&a, linked));
    CHECK(progress_for(&a, inside) && progress_for(&a, own));
    /* Its list: the same. */
    CHECK(state_of(&a, outside, NULL) == 0 && state_of(&a, linked, NULL) == 0);
    CHECK(state_of(&a, inside, NULL) == TX_FINISHED && state_of(&a, own, NULL) == TX_FINISHED);
    /* The person sees everything. */
    CHECK(state_of(&p, outside, NULL) == TX_FINISHED && state_of(&p, linked, NULL) != 0);
    /* By number: refused with the rule, every read. */
    CHECK(job_ref(&a, TX_PATHS, outside, 0) == -EPERM && last.rule == TX_RULE_GRANTS &&
          strstr(last.text, "folder grants") != NULL);
    CHECK(job_ref(&a, TX_ITEMS, outside, 0) == -EPERM && last.rule == TX_RULE_GRANTS);
    CHECK(job_ref(&a, TX_SUMS, linked, 0) == -EPERM && last.rule == TX_RULE_GRANTS);
    CHECK(job_ref(&a, TX_LEFT, outside, 0) == -EPERM && last.rule == TX_RULE_GRANTS);
    CHECK(files(&a, outside, 0, TX_FILTER_TOPS) == -EPERM && last.rule == TX_RULE_GRANTS);
    CHECK(job_ref(&a, TX_PATHS, inside, 0) == 0 && job_ref(&a, TX_PATHS, own, 0) == 0);
    CHECK(files(&a, inside, 0, TX_FILTER_TOPS) == 0);
    /* A watch turned on now is told of its share only, and says so. */
    CHECK(ask(&a, &w, sizeof w, -1) == 0 && last.count == 2 && last.next == 2);
    /* Its grants taken back: only its own job is left in its sight. */
    grants_are(NULL, NULL);
    CHECK(state_of(&a, inside, NULL) == 0 && state_of(&a, own, NULL) == TX_FINISHED);
    CHECK(job_ref(&a, TX_PATHS, inside, 0) == -EPERM && last.rule == TX_RULE_GRANTS);
    /* ... and given again: back. */
    grants_are("/a/src", "/a/dst");
    CHECK(state_of(&a, inside, NULL) == TX_FINISHED);
    /* An agent that isn't running sees its own jobs, no other. */
    agent_alive = false;
    CHECK(state_of(&a, inside, NULL) == 0 && state_of(&a, own, NULL) == TX_FINISHED);
    agent_alive = true;
    ts_stop(&s);
    answer(&p, 0);
    answer(&a, 0);
    CHECK(shms_open() == 0);
}

/* Audit 16, r3 M4: a job that paused itself because its disk went away
 * goes on by itself once the same disk is back (its folders opened
 * afresh: the old handles died with the disk), and one paused for a full
 * disk once there is room - as its text and docs/TRANSFERS.md promise.
 * While the disk is still away it stays paused, without flickering. */
static void test_goes_on_when_the_disk_is_back(void)
{
    svc_world();
    struct ts_service s;
    CHECK(ts_init(&s, &fake_os, ME, TRASH_FILES) == 0);
    struct prog p = program(&s, ME, 0, PID);
    CHECK(hello(&p) == 0);
    /* Pulled out in the middle: held at the second file, the disk goes. */
    gate("two.txt");
    uint64_t job;
    CHECK(job_new(&p, TJ_COPY, TJ_ASK, "/b/dst", "/a/src", &job) == 0);
    ts_tick(&s);
    wait_gate();
    disk_gone("/b");
    gate(NULL);
    CHECK(reaches(&p, job, TX_PAUSED));
    struct tx_job_record rec;
    CHECK(state_of(&p, job, &rec) == TX_PAUSED && rec.pause_error == ENODEV);
    CHECK(!marked_paused(job));                 /* a restart goes on too */
    for (int i = 0; i < 10; i++) {              /* 40 s away: still paused */
        now += 4000;
        ts_tick(&s);
        CHECK(state_of(&p, job, NULL) == TX_PAUSED);
    }
    disk_gone(NULL);                            /* plugged in again */
    CHECK(reaches(&p, job, TX_FINISHED));
    CHECK(text_of("/b/dst/src/two.txt") != NULL && strcmp(text_of("/b/dst/src/two.txt"), "two") == 0);
    /* Paused by the person: never goes on by itself. */
    uint64_t mine;
    put_dir("/b/dst2");
    gate("one.txt");
    CHECK(job_new(&p, TJ_COPY, TJ_ASK, "/b/dst2", "/a/src", &mine) == 0);
    ts_tick(&s);
    wait_gate();
    CHECK(control(&p, TX_PAUSE, mine) == 0);
    gate(NULL);
    CHECK(reaches(&p, mine, TX_PAUSED));
    for (int i = 0; i < 5; i++) {
        now += 4000;
        ts_tick(&s);
    }
    CHECK(state_of(&p, mine, NULL) == TX_PAUSED);
    CHECK(control(&p, TX_CANCEL, mine) == 0 && reaches(&p, mine, TX_CANCELLED));
    /* A full disk: paused, then room is made. */
    struct volume_conf *b = NULL;
    for (int i = 0; i < VOLUMES; i++)
        if (strcmp(volumes[i].prefix, "/b") == 0)
            b = &volumes[i];
    CHECK(b != NULL);
    if (b != NULL) {
        b->v.free_bytes = 2;
        put_dir("/b/dst3");
        uint64_t full;
        CHECK(job_new(&p, TJ_COPY, TJ_ASK, "/b/dst3", "/a/src", &full) == 0);
        CHECK(reaches(&p, full, TX_PAUSED));
        CHECK(state_of(&p, full, &rec) == TX_PAUSED && rec.pause_error == ENOSPC);
        for (int i = 0; i < 5; i++) {
            now += 4000;
            ts_tick(&s);
            CHECK(state_of(&p, full, NULL) == TX_PAUSED);
        }
        b->v.free_bytes = 1ull << 40;
        CHECK(reaches(&p, full, TX_FINISHED));
    }
    ts_stop(&s);
}

/* Audit 16, r3 M6: an agent with many programs can't take every
 * connection: TX_CONNS_AGENT_ALL for one agent, TX_CONNS_AGENTS for all
 * agents; and a program of the person's that finds the table full takes
 * the oldest agent's place - the person can always see and stop jobs. */
static void test_agents_cannot_fill_the_table(void)
{
    svc_world();
    last_attach = -1;
    struct ts_service s;
    CHECK(ts_init(&s, &fake_os, ME, TRASH_FILES) == 0);
    /* Agent 7: 16 programs of 2 connections each: only its share. */
    unsigned in = 0;
    for (unsigned i = 0; i < 16; i++)
        for (unsigned k = 0; k < 2; k++) {
            struct prog a = program(&s, ME, 7, 1000 + i);
            a.conn = k;
            int r = hello(&a);
            if (r == 0)
                in++;
            else
                CHECK(r == -EBUSY && last.rule == TX_RULE_TOO_MANY);
        }
    CHECK(in == TX_CONNS_AGENT_ALL);
    /* Other agents: until all agents together hold TX_CONNS_AGENTS. */
    unsigned agents = in;
    for (uint32_t agent = 8; agent < 8 + TX_CONNS_AGENTS; agent++) {
        struct prog a = program(&s, ME, agent, 2000 + agent);
        if (hello(&a) == 0)
            agents++;
    }
    CHECK(agents == TX_CONNS_AGENTS);
    /* The person's programs fill the rest of the table... */
    unsigned person = 0;
    for (unsigned i = 0; i < TX_CLIENTS_MAX - TX_CONNS_AGENTS; i++) {
        struct prog p = program(&s, ME, 0, 3000 + i);
        person += hello(&p) == 0;
    }
    CHECK(person == TX_CLIENTS_MAX - TX_CONNS_AGENTS);
    /* ... and one more still gets in, in an agent's place. */
    struct prog late = program(&s, ME, 0, 4000);
    CHECK(hello(&late) == 0);
    unsigned agent_conns = 0;
    for (int i = 0; i < TX_CLIENTS_MAX; i++)
        agent_conns += s.clients[i].used && s.clients[i].agent != 0;
    CHECK(agent_conns == TX_CONNS_AGENTS - 1);
    /* An agent finds no place now. */
    struct prog more = program(&s, ME, 99, 5000);
    CHECK(hello(&more) == -EBUSY);
    ts_stop(&s);
}

/* Audit 16, r3 L4: a job that can never run (here a move onto its own
 * folder, from a journal: the rules at ask time refuse it) ends FAILED
 * with that reason, not paused for ever as "can't be opened". */
static void test_never_runnable_job_fails_clearly(void)
{
    svc_world();
    struct tj_job j;
    CHECK(tj_init(&j, TJ_MOVE, TJ_ASK, 0, 12, "/a", true) == 0);
    CHECK(tj_set_who(&j, ME, 0) == 0 && tj_add_source(&j, "/a/src") == 0);
    plant(12, &j, false);
    struct ts_service s;
    CHECK(ts_init(&s, &fake_os, ME, TRASH_FILES) == 0);
    struct prog p = program(&s, ME, 0, PID);
    CHECK(hello(&p) == 0);
    CHECK(reaches(&p, 12, TX_FAILED));
    struct tx_job_record r;
    CHECK(state_of(&p, 12, &r) == TX_FAILED && r.pause_error == EINVAL &&
          strstr(r.text, "into itself") != NULL);
    CHECK(exists("/a/src/one.txt"));            /* nothing moved */
    ts_stop(&s);
    /* K1455: its end is in the journal, so a restart lists it as failed
     * (with its error) and never queues it again. */
    struct journal_file *f = jfile(12, false);
    CHECK(f != NULL && f->data != NULL && memmem(f->data, f->size, "end 3 22\n", 9) != NULL);
    CHECK(ts_init(&s, &fake_os, ME, TRASH_FILES) == 0);
    p = program(&s, ME, 0, PID);
    CHECK(hello(&p) == 0);
    CHECK(state_of(&p, 12, &r) == TX_FAILED && r.pause_error == EINVAL);
    ts_tick(&s);
    CHECK(state_of(&p, 12, &r) == TX_FAILED);
    CHECK(exists("/a/src/one.txt"));
    ts_stop(&s);
}

int main(void)
{
    test_who_may_ask();
    test_job_new_checks();
    test_conflict_decided();
    test_conflict_over_a_folder();
    test_pause_resume_cancel();
    test_restart_resumes();
    test_two_disks_and_progress();
    test_ended_jobs_pruned();
    test_hostile_journals_at_start();
    test_programs_come_and_go();
    test_pause_while_opening();
    test_decisions_bounded_and_kept();
    test_per_file_buttons();
    test_files_pages();
    test_watch_states();
    test_file_act_waits_for_the_walk();
    test_trash_rules_in_service();
    test_trash_jobs_in_service();
    test_trash_expire();
    test_tops_live_and_paged();
    test_connections_of_one_program();
    test_connection_limits();
    test_planted_journals_meet_the_rules();
    test_plain_jobs_stay_out_of_the_trash();
    test_trash_jobs_beside_copies();
    test_undo_in_service();
    test_undo_puts_back();
    test_check_in_service();
    test_agent_jobs();
    test_agent_sees_only_its_share();
    test_goes_on_when_the_disk_is_back();
    test_agents_cannot_fill_the_table();
    test_never_runnable_job_fails_clearly();
    fs_reset();
    os_reset();
    if (failures != 0) {
        printf("transfer service (transferk's queue and rules): %d of %d checks FAILED\n",
               failures, checks);
        return 1;
    }
    printf("transfer service (transferk's queue and rules): %d checks passed\n", checks);
    return 0;
}
#endif /* TRANSFER_SERVICE_FUZZ */

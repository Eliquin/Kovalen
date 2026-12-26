/*
 * fuzz_service.c - transferk's request handling (user/transfer/
 * service.c) fed hostile messages, on the fake ports and in-memory disk
 * of tests/host/transfer_service_test.c (included; its main left out).
 *
 * Any program of the session can send transferk anything a port carries:
 * 256 bytes and a handle. Whatever arrives, from whichever sender:
 *  - nothing crashes, leaks or touches freed memory (ASan, UBSan);
 *  - every answer is a whole protocol message (a reply or progress, of
 *    its exact size), a reply's status is 0 or an errno, its words end;
 *  - another account's program and a program that never said hello get
 *    nothing but a refusal; an agent never changes a job;
 *  - every handle transferk was given or made is closed by the end;
 *  - if no job was accepted, nothing on the disk changed at all (what an
 *    accepted job may do is the engine's business, fuzzed by
 *    fuzz_resume.c).
 *
 * The input is a list of messages: [who][attach][length][bytes...].
 *   who:    bits 0-1 the sender (0 the person, 1 the person's second
 *           program, 2 another account, 3 an agent of the person);
 *           bit 2: tick the service afterwards.
 *   attach: 0 none, 1 the sender's port, 2 shared memory holding the
 *           next [length2][bytes] of the input, 3 a port that isn't the
 *           sender's.
 * Two-byte message types are mapped onto the real ones so the fuzzer
 * reaches every request quickly (the raw value is used as well).
 *
 * An input starting with 'J' first plants journal files, as transferk
 * finds them at start in the person's folder (any program of theirs can
 * write there): 'J', a count (0-3 used), then per file [id][length lo]
 * [length hi][bytes]. Whatever they hold, ts_init doesn't crash or leak,
 * and the checks above hold. A planted journal may be a real job that
 * then runs: the disk check is left out then (fuzz_resume.c checks what
 * a resumed job may do).
 */
#define TRANSFER_SERVICE_FUZZ 1
#include "../../../tests/host/transfer_service_test.c"

#define MUST(c) do { if (!(c)) abort(); } while (0)

static void check_inbox(struct port *q, bool may_be_served)
{
    for (int i = 0; i < q->count; i++) {
        struct message *m = &q->inbox[i];
        struct tx_header h;
        MUST(m->size >= sizeof h);
        memcpy(&h, m->data, sizeof h);
        MUST(h.version == TX_VERSION);
        if (h.type == TX_EV_REPLY) {
            struct tx_reply r;
            MUST(m->size == sizeof r);
            memcpy(&r, m->data, sizeof r);
            MUST(r.status <= 0);
            MUST(memchr(r.text, '\0', sizeof r.text) != NULL);
            MUST(r.rule <= TX_RULE_LAST);
            if (!may_be_served)
                MUST(r.status < 0);
            MUST(r.status == 0 || m->attach < 0);   /* nothing shared with a refusal */
        } else {
            MUST(h.type == TX_EV_PROGRESS && m->size == sizeof(struct tx_progress));
            MUST(may_be_served);
            MUST(m->attach < 0);
        }
        if (m->attach >= 0)
            f_close(NULL, m->attach);
    }
    q->count = 0;
}

/* Every port, not only the programs' own: a hello may name any port a
 * program holds. The other account's own port may only get refusals. */
static void check_all(struct port *other)
{
    for (int i = 0; i < PORTS; i++)
        if (ports[i].count > 0)
            check_inbox(&ports[i], &ports[i] != other);
}

struct snap {
    char     path[TJ_PATH_MAX];
    uint8_t  kind;
    size_t   size;
    uint64_t hash;
};
static struct snap before[NODES];
static unsigned before_count;

static uint64_t hash_of(const struct node *n)
{
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; n->data != NULL && i < n->size; i++)
        h = (h ^ n->data[i]) * 1099511628211ull;
    return h;
}

static const uint16_t types[] = {
    TX_HELLO, TX_JOB_NEW, TX_LIST, TX_ITEMS, TX_PATHS, TX_DECIDE, TX_DECIDE_ALL,
    TX_PAUSE, TX_RESUME, TX_CANCEL, TX_FORGET, TX_WATCH, TX_FILES, TX_FILE_ACT,
};

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    svc_world();
    put_dir("/b/src");
    put_file("/b/src/x.txt", "x", 1);
    put_dir("/a/dst/src");
    put_file("/a/dst/src/two.txt", "old", 5);           /* a conflict */
    put_dir("/dst");                                    /* the Trash (TR4) */
    put_dir(TRASH_FILES);
    put_dir(NOTES);
    put_file(TRASH_FILES "/old.txt", "old", 5);
    before_count = 0;
    for (int i = 0; i < NODES; i++)
        if (nodes[i].used) {
            before[before_count] = (struct snap){ .kind = nodes[i].kind, .size = nodes[i].size,
                                                  .hash = hash_of(&nodes[i]) };
            snprintf(before[before_count].path, TJ_PATH_MAX, "%s", nodes[i].path);
            before_count++;
        }

    size_t at = 0;
    if (size >= 2 && data[0] == 'J') {
        unsigned count = data[1] & 3;
        at = 2;
        for (unsigned k = 0; k < count && at + 3 <= size; k++) {
            uint64_t id = (uint64_t)(data[at] % 60) + 1;
            size_t len = (size_t)data[at + 1] | (size_t)data[at + 2] << 8;
            at += 3;
            if (len > size - at)
                len = size - at;
            struct journal_file *f = jfile(id, true);
            if (f == NULL)
                break;
            free(f->data);
            f->data = malloc(len > 0 ? len : 1);
            MUST(f->data != NULL);
            memcpy(f->data, data + at, len);
            f->size = len;
            at += len;
        }
    }
    static struct ts_service s;
    MUST(ts_init(&s, &fake_os, ME, TRASH_FILES) == 0);
    bool planted_ran = s.job_count > 0;
    uint64_t first_id = s.next_id;          /* past every planted number */
    struct prog progs[4] = {
        program(&s, ME, 0, PID), program(&s, ME, 0, PID + 1),
        program(&s, ME + 1, 0, PID + 2), program(&s, ME, 5, PID + 3),
    };
    int steps = 0;
    while (at + 3 <= size && steps++ < 64) {
        uint8_t who = data[at], attach_kind = data[at + 1];
        size_t len = data[at + 2];          /* at most 255: within PORT_MESSAGE_MAX */
        at += 3;
        if (len > size - at)
            len = size - at;
        uint8_t msg[PORT_MESSAGE_MAX] = { 0 };
        memcpy(msg, data + at, len);
        at += len;
        if (len >= 2) {
            /* Map the type onto a real request half of the time, and
             * give it the right version (the raw bytes stay otherwise). */
            uint16_t t;
            memcpy(&t, msg, 2);
            if (t & 0x8000) {
                t = types[(t & 0x7FFF) % (sizeof types / sizeof types[0])];
                memcpy(msg, &t, 2);
                if (len >= 4) {
                    uint16_t v = TX_VERSION;
                    memcpy(msg + 2, &v, 2);
                }
            }
        }
        struct prog *p = &progs[who & 3];
        int attach = -1;
        switch (attach_kind & 3) {
        case 1: attach = alias_of(p->port); break;
        case 2: {
            size_t n = at < size ? data[at++] : 0;
            n = n * 4;                                  /* up to 1020 bytes */
            if (n > size - at)
                n = size - at;
            attach = new_shm(data + at, n);
            at += n;
            break;
        }
        case 3: attach = new_port(); break;
        default: break;
        }
        ts_message(&s, msg, len, &p->who, attach);
        if (who & 4) {
            now += 300;
            ts_tick(&s);
        }
        check_all(port_of(progs[2].port));
    }
    ts_stop(&s);
    check_all(port_of(progs[2].port));
    /* Every handle given or made is closed: the programs' ports stay
     * theirs (open in this fake), nothing else. */
    MUST(shms_open() == 0);
    MUST(open_handles() == 0);

    /* No job accepted: the disk is exactly as it was. */
    if (s.next_id == first_id && !planted_ran) {
        unsigned now_count = 0;
        for (int i = 0; i < NODES; i++)
            now_count += nodes[i].used;
        MUST(now_count == before_count);
        for (unsigned i = 0; i < before_count; i++) {
            struct node *n = find(before[i].path);
            MUST(n != NULL && n->kind == before[i].kind && n->size == before[i].size &&
                 hash_of(n) == before[i].hash);
        }
    }
    return 0;
}

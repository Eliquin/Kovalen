/*
 * client.c - talking to transferk (client.h says how; protocol.h is the
 * contract).
 *
 * One port of ours gets everything transferk sends: answers (matched by
 * the request number we chose) and, after tc_watch, progress. Shared
 * memory transferk attaches (lists) is copied out and closed at once, so
 * a program holds nothing of the service's after a call. Anything that
 * doesn't fit the protocol is dropped (its handle closed), never trusted.
 */
#include "kovalen.h"
#include "transfer/client.h"
#include "transfer/journal.h"
#include "wm/protocol.h"

static void reset(struct tc_client *c)
{
    memset(c, 0, sizeof *c);
    c->service = -1;
    c->port = -1;
    c->next_request = 1;
}

/* A number for a new connection, unique in this program (0 is left to
 * the desktop's own watch of transferk, which builds its messages). */
static uint32_t new_conn(void)
{
    static uint32_t next;
    uint32_t n;
    do
        n = __atomic_add_fetch(&next, 1, __ATOMIC_RELAXED);
    while (n == 0);
    return n;
}

void tc_close(struct tc_client *c)
{
    if (c->service >= 0) {
        /* Our place in transferk goes at once (no answer comes). */
        struct tx_header bye = { .type = TX_GOODBYE, .version = TX_VERSION, .conn = c->conn };
        (void)port_send(c->service, &bye, sizeof bye, NO_HANDLE, 0);
        handle_close(c->service);
    }
    if (c->port >= 0)
        handle_close(c->port);
    reset(c);
}

/* Wait for the answer to `request`; progress meanwhile goes on. The
 * attached handle (if any) is given back in *handle, else closed. */
static int await(struct tc_client *c, uint32_t request, struct tx_reply *reply, int *handle)
{
    uint64_t until = uptime_ms() + TC_ANSWER_MS;
    if (handle != NULL)
        *handle = -1;
    for (;;) {
        uint64_t now = uptime_ms();
        if (now >= until)
            return -ETIMEDOUT;
        uint8_t buf[PORT_MESSAGE_MAX];
        struct port_message_info info;
        long n = port_receive(c->port, buf, sizeof buf, &info, until - now);
        if (n == -ETIMEDOUT)
            return -ETIMEDOUT;
        if (n == -EINTR)
            continue;                   /* a signal (Ctrl+C): the answer
                                           still comes; the caller looks
                                           at its flag after the call   */
        if (n < 0)
            return (int)n;
        struct tx_header h;
        if ((size_t)n < sizeof h) {
            if (info.handle >= 0)
                handle_close(info.handle);
            continue;
        }
        memcpy(&h, buf, sizeof h);
        if (h.type == TX_EV_PROGRESS && n == (long)sizeof(struct tx_progress)) {
            if (info.handle >= 0)
                handle_close(info.handle);
            if (c->on_progress != NULL) {
                struct tx_progress p;
                memcpy(&p, buf, sizeof p);
                p.title[sizeof p.title - 1] = '\0';
                c->on_progress(c->progress_arg, &p);
            }
            continue;
        }
        if (h.type != TX_EV_REPLY || n != (long)sizeof(struct tx_reply) ||
            h.request != request) {
            if (info.handle >= 0)
                handle_close(info.handle);
            continue;                   /* a late answer to an old request */
        }
        memcpy(reply, buf, sizeof *reply);
        reply->text[sizeof reply->text - 1] = '\0';
        if (handle != NULL && reply->status == 0)
            *handle = info.handle;
        else if (info.handle >= 0)
            handle_close(info.handle);
        return reply->status;
    }
}

static int call(struct tc_client *c, void *msg, size_t size, int attach,
                struct tx_reply *reply, int *handle)
{
    struct tx_reply scratch;
    if (reply == NULL)
        reply = &scratch;
    memset(reply, 0, sizeof *reply);
    if (c->service < 0)
        return -ENOTCONN;
    struct tx_header *h = msg;
    h->version = TX_VERSION;
    h->conn = c->conn;
    h->request = c->next_request++;
    if (c->next_request == 0)
        c->next_request = 1;
    int err = port_send(c->service, msg, size, attach, attach >= 0 ? RIGHT_READ : 0);
    if (err < 0)
        return err;
    return await(c, h->request, reply, handle);
}

static int hello(struct tc_client *c)
{
    c->conn = new_conn();
    struct tx_header h = { .type = TX_HELLO, .version = TX_VERSION, .request = c->next_request++,
                           .conn = c->conn };
    int err = port_send(c->service, &h, sizeof h, c->port, RIGHT_SEND);
    if (err < 0)
        return err;
    struct tx_reply r;
    return await(c, h.request, &r, NULL);
}

static int start(struct tc_client *c)
{
    reset(c);
    c->port = port_create();
    if (c->port < 0) {
        int err = c->port;
        c->port = -1;
        return err;
    }
    return 0;
}

int tc_connect_name(struct tc_client *c, const char *name)
{
    int err = start(c);
    if (err < 0)
        return err;
    c->service = port_lookup(name);
    if (c->service < 0) {
        err = c->service;
        c->service = -1;
        tc_close(c);
        return err;
    }
    err = hello(c);
    if (err < 0)
        tc_close(c);
    return err;
}

int tc_show_window(void)
{
    int desktop = port_lookup("desktop");
    if (desktop < 0)
        return desktop;
    struct wm_transfer_connect m = { .header = { .type = WM_TRANSFER_SHOW } };
    int err = port_send(desktop, &m, sizeof m, NO_HANDLE, 0);
    handle_close(desktop);
    return err;
}

int tc_connect(struct tc_client *c)
{
    int err = start(c);
    if (err < 0)
        return err;
    int desktop = port_lookup("desktop");
    if (desktop < 0) {
        tc_close(c);
        return desktop;
    }
    struct wm_transfer_connect m = { .header = { .type = WM_TRANSFER_CONNECT } };
    err = port_send(desktop, &m, sizeof m, c->port, RIGHT_SEND);
    handle_close(desktop);
    if (err < 0) {
        tc_close(c);
        return err;
    }
    uint64_t until = uptime_ms() + TC_ANSWER_MS;
    while (c->service < 0) {
        uint64_t now = uptime_ms();
        if (now >= until) {
            tc_close(c);
            return -ETIMEDOUT;
        }
        uint8_t buf[PORT_MESSAGE_MAX];
        struct port_message_info info;
        long n = port_receive(c->port, buf, sizeof buf, &info, until - now);
        if (n < 0) {
            tc_close(c);
            return (int)n;
        }
        struct wm_ev_transfer_port ev;
        if (n != (long)sizeof ev) {
            if (info.handle >= 0)
                handle_close(info.handle);
            continue;
        }
        memcpy(&ev, buf, sizeof ev);
        if (ev.header.type != WM_EV_TRANSFER_PORT) {
            if (info.handle >= 0)
                handle_close(info.handle);
            continue;
        }
        if (ev.status < 0 || info.handle < 0 || ev.version != TX_VERSION) {
            if (info.handle >= 0)
                handle_close(info.handle);
            tc_close(c);
            return ev.status < 0 ? ev.status : -EPROTO;
        }
        c->service = info.handle;
    }
    err = hello(c);
    if (err < 0)
        tc_close(c);
    return err;
}

/* Copy `want` bytes out of shared memory `handle` (closed here). */
static int take(int handle, size_t want, void **out)
{
    *out = NULL;
    void *copy = malloc(want > 0 ? want : 1);
    if (copy == NULL) {
        handle_close(handle);
        return -ENOMEM;
    }
    int err = 0;
    if (want > 0) {
        long size = shm_size(handle);
        void *map = size >= (long)want ? shm_map(handle, MAP_READ, &err) : NULL;
        if (map == NULL) {
            free(copy);
            handle_close(handle);
            return size < (long)want ? -EPROTO : err;
        }
        memcpy(copy, map, want);
        memory_unmap(map);
    }
    handle_close(handle);
    *out = copy;
    return 0;
}

int tc_job_new(struct tc_client *c, uint8_t op, uint8_t conflict, uint32_t flags,
               const char *dest, const char *const *sources, uint32_t count,
               uint64_t *job, struct tx_reply *reply)
{
    return tc_job_new_named(c, op, conflict, flags, dest, sources, NULL, count, job, reply);
}

int tc_job_new_named(struct tc_client *c, uint8_t op, uint8_t conflict, uint32_t flags,
                     const char *dest, const char *const *sources, const char *const *names,
                     uint32_t count, uint64_t *job, struct tx_reply *reply)
{
    if (count == 0 || count > TJ_SOURCES_MAX || ((flags & TJ_RESTORE) && names == NULL) ||
        (names != NULL && op == TJ_DELETE))
        return -EINVAL;
    if (dest == NULL)
        dest = "";
    size_t bytes = strlen(dest) + 1;
    for (uint32_t i = 0; i < count; i++)
        bytes += strlen(sources[i]) + 1 + (names != NULL ? strlen(names[i]) + 1 : 0);
    size_t total = sizeof(struct tx_paths) + bytes;
    if (total > TX_PATHS_MAX_BYTES)
        return -E2BIG;
    int shm = shm_create(total);
    if (shm < 0)
        return shm;
    int err;
    char *map = shm_map(shm, MAP_READ | MAP_WRITE, &err);
    if (map == NULL) {
        handle_close(shm);
        return err;
    }
    struct tx_paths head = { .count = count, .bytes = (uint32_t)bytes };
    memcpy(map, &head, sizeof head);
    char *p = map + sizeof head;
    memcpy(p, dest, strlen(dest) + 1);
    p += strlen(dest) + 1;
    for (uint32_t i = 0; i < count; i++) {
        size_t n = strlen(sources[i]) + 1;
        memcpy(p, sources[i], n);
        p += n;
    }
    for (uint32_t i = 0; names != NULL && i < count; i++) {
        size_t n = strlen(names[i]) + 1;
        memcpy(p, names[i], n);
        p += n;
    }
    memory_unmap(map);
    struct tx_job_new m = { .header = { .type = TX_JOB_NEW }, .op = op, .conflict = conflict,
                            .named = names != NULL, .flags = flags };
    struct tx_reply r;
    if (reply == NULL)
        reply = &r;
    err = call(c, &m, sizeof m, shm, reply, NULL);
    handle_close(shm);
    if (err == 0 && job != NULL)
        *job = reply->job;
    return err;
}

int tc_list(struct tc_client *c, struct tx_job_record **records, uint32_t *count,
            struct tx_reply *reply)
{
    struct tx_reply r;
    if (reply == NULL)
        reply = &r;
    struct tx_header m = { .type = TX_LIST };
    int handle;
    int err = call(c, &m, sizeof m, -1, reply, &handle);
    *records = NULL;
    *count = 0;
    if (err < 0)
        return err;
    if (handle < 0 || reply->count > TX_JOBS_MAX) {
        if (handle >= 0)
            handle_close(handle);
        return -EPROTO;
    }
    err = take(handle, (size_t)reply->count * sizeof **records, (void **)records);
    if (err == 0)
        *count = reply->count;
    return err;
}

int tc_items(struct tc_client *c, uint64_t job, uint32_t from, struct tx_item_record **items,
             uint32_t *count, uint32_t *next, struct tx_reply *reply)
{
    struct tx_reply r;
    if (reply == NULL)
        reply = &r;
    struct tx_job_ref m = { .header = { .type = TX_ITEMS }, .job = job, .from = from };
    int handle;
    int err = call(c, &m, sizeof m, -1, reply, &handle);
    *items = NULL;
    *count = 0;
    *next = 0;
    if (err < 0)
        return err;
    if (handle < 0 || reply->count > TX_ITEMS_PER_CALL) {
        if (handle >= 0)
            handle_close(handle);
        return -EPROTO;
    }
    err = take(handle, (size_t)reply->count * sizeof **items, (void **)items);
    if (err == 0) {
        for (uint32_t i = 0; i < reply->count; i++)
            (*items)[i].path[sizeof (*items)[i].path - 1] = '\0';
        *count = reply->count;
        *next = reply->next;
    }
    return err;
}

int tc_files(struct tc_client *c, uint64_t job, uint32_t from, uint8_t filter,
             struct tx_files_head *head, struct tx_file_record **files, uint32_t *next,
             struct tx_reply *reply)
{
    struct tx_reply r;
    if (reply == NULL)
        reply = &r;
    struct tx_files m = { .header = { .type = TX_FILES }, .job = job, .from = from,
                          .filter = filter };
    int handle;
    int err = call(c, &m, sizeof m, -1, reply, &handle);
    *files = NULL;
    *next = 0;
    memset(head, 0, sizeof *head);
    if (err < 0)
        return err;
    if (handle < 0 || reply->count > TX_FILES_PER_CALL) {
        if (handle >= 0)
            handle_close(handle);
        return -EPROTO;
    }
    uint8_t *data = NULL;
    size_t size = sizeof *head + (size_t)reply->count * sizeof **files;
    err = take(handle, size, (void **)&data);
    if (err < 0)
        return err;
    /* transferk wrote it, but check what is read: the head must agree. */
    struct tx_files_head h;
    memcpy(&h, data, sizeof h);
    if (h.count != reply->count) {
        free(data);
        return -EPROTO;
    }
    /* (The records move to the front of the same copy.) */
    memmove(data, data + sizeof h, (size_t)h.count * sizeof **files);
    struct tx_file_record *list = (struct tx_file_record *)(void *)data;
    for (uint32_t i = 0; i < h.count; i++)
        list[i].name[sizeof list[i].name - 1] = '\0';
    *head = h;
    *files = list;
    *next = reply->next;
    return 0;
}

int tc_file_act(struct tc_client *c, uint64_t job, uint32_t item, uint8_t action,
                struct tx_reply *reply)
{
    struct tx_file_act m = { .header = { .type = TX_FILE_ACT }, .job = job, .item = item,
                             .action = action };
    return call(c, &m, sizeof m, -1, reply, NULL);
}

int tc_decide(struct tc_client *c, uint64_t job, uint32_t item, uint8_t decision,
              struct tx_reply *reply)
{
    struct tx_decide m = { .header = { .type = TX_DECIDE }, .job = job, .item = item,
                           .decision = decision };
    return call(c, &m, sizeof m, -1, reply, NULL);
}

int tc_decide_all(struct tc_client *c, uint64_t job, uint8_t reason, uint8_t decision,
                  struct tx_reply *reply)
{
    struct tx_decide m = { .header = { .type = TX_DECIDE_ALL }, .job = job,
                           .decision = decision, .reason = reason };
    return call(c, &m, sizeof m, -1, reply, NULL);
}

int tc_sums(struct tc_client *c, uint64_t job, uint32_t from, struct tx_sum_record **sums,
            uint32_t *count, uint32_t *next, struct tx_reply *reply)
{
    struct tx_reply r;
    if (reply == NULL)
        reply = &r;
    struct tx_job_ref m = { .header = { .type = TX_SUMS }, .job = job, .from = from };
    int handle;
    int err = call(c, &m, sizeof m, -1, reply, &handle);
    *sums = NULL;
    *count = 0;
    *next = 0;
    if (err < 0)
        return err;
    if (handle < 0 || reply->count > TX_SUMS_PER_CALL ||
        (reply->next != 0 && reply->next <= from)) {
        if (handle >= 0)
            handle_close(handle);
        return -EPROTO;                 /* (a `next` that doesn't move on: never ends) */
    }
    err = take(handle, (size_t)reply->count * sizeof **sums, (void **)sums);
    if (err == 0) {
        for (uint32_t i = 0; i < reply->count; i++)
            (*sums)[i].path[sizeof (*sums)[i].path - 1] = '\0';
        *count = reply->count;
        *next = reply->next;
    }
    return err;
}

int tc_left(struct tc_client *c, uint64_t job, uint32_t from, struct tx_item_record **items,
            uint32_t *count, uint32_t *next, struct tx_reply *reply)
{
    struct tx_reply r;
    if (reply == NULL)
        reply = &r;
    struct tx_job_ref m = { .header = { .type = TX_LEFT }, .job = job, .from = from };
    int handle;
    int err = call(c, &m, sizeof m, -1, reply, &handle);
    *items = NULL;
    *count = 0;
    *next = 0;
    if (err < 0)
        return err;
    if (handle < 0 || reply->count > TX_ITEMS_PER_CALL ||
        (reply->next != 0 && reply->next <= from)) {
        if (handle >= 0)
            handle_close(handle);
        return -EPROTO;
    }
    err = take(handle, (size_t)reply->count * sizeof **items, (void **)items);
    if (err == 0) {
        for (uint32_t i = 0; i < reply->count; i++)
            (*items)[i].path[sizeof (*items)[i].path - 1] = '\0';
        *count = reply->count;
        *next = reply->next;
    }
    return err;
}

int tc_control(struct tc_client *c, uint16_t type, uint64_t job, struct tx_reply *reply)
{
    if (type != TX_PAUSE && type != TX_RESUME && type != TX_CANCEL && type != TX_FORGET &&
        type != TX_UNDO && type != TX_CANCEL_REMOVE)
        return -EINVAL;
    struct tx_job_ref m = { .header = { .type = type }, .job = job };
    return call(c, &m, sizeof m, -1, reply, NULL);
}

int tc_watch(struct tc_client *c, bool on, struct tx_reply *reply)
{
    struct tx_watch m = { .header = { .type = TX_WATCH }, .on = on ? 1 : 0 };
    return call(c, &m, sizeof m, -1, reply, NULL);
}

int tc_wait(struct tc_client *c, uint64_t ms)
{
    uint64_t until = uptime_ms() + ms;
    for (;;) {
        uint64_t now = uptime_ms();
        if (now >= until)
            return -ETIMEDOUT;
        uint8_t buf[PORT_MESSAGE_MAX];
        struct port_message_info info;
        long n = port_receive(c->port, buf, sizeof buf, &info, until - now);
        if (n < 0)
            return (int)n;
        if (info.handle >= 0)
            handle_close(info.handle);
        struct tx_progress p;
        if (n != (long)sizeof p)
            continue;
        memcpy(&p, buf, sizeof p);
        if (p.header.type != TX_EV_PROGRESS)
            continue;
        p.title[sizeof p.title - 1] = '\0';
        if (c->on_progress != NULL)
            c->on_progress(c->progress_arg, &p);
        return 0;
    }
}

int tc_poll(struct tc_client *c)
{
    int taken = 0;
    for (int i = 0; i < 64; i++) {              /* (a full port: the rest next time) */
        uint8_t buf[PORT_MESSAGE_MAX];
        struct port_message_info info;
        long n = port_receive(c->port, buf, sizeof buf, &info, 0);
        if (n == -ETIMEDOUT || n == -EAGAIN)
            return taken;
        if (n < 0)
            return (int)n;
        taken++;
        if (info.handle >= 0)
            handle_close(info.handle);
        struct tx_progress p;
        if (n != (long)sizeof p)
            continue;
        memcpy(&p, buf, sizeof p);
        if (p.header.type != TX_EV_PROGRESS)
            continue;
        p.title[sizeof p.title - 1] = '\0';
        if (c->on_progress != NULL)
            c->on_progress(c->progress_arg, &p);
    }
    return taken;
}

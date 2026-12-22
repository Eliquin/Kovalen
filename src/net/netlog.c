/*
 * netlog.c - every program's connections (netlog.h says what and why).
 *
 * THE RING: the last NET_CONN_LOG_MAX connections that ended, oldest
 * overwritten first, under ring_lock. netlog_socket_gone may run with
 * inet_lock held (a socket's last reference often goes in
 * sock_table_remove), so the order is inet_lock -> ring_lock, and
 * netlog_collect takes them one after the other, never nested the other
 * way round.
 *
 * EACH APP'S USE (netlog.h). apps[0] is the system's programs,
 * apps[1..NETLOG_APPS] the apps in the order they first used the
 * network, apps[OTHERS] every app there was no room for. The byte counts
 * are written under inet_lock (where the sockets' own are) and read
 * without it; names, caps and the hour under apps_lock, a leaf taken
 * alone or under inet_lock (netlog_socket_owned finds the entry first,
 * then takes inet_lock: never the other way round there).
 */
#include "net/netlog.h"
#include "net/inet.h"
#include "proc/process.h"
#include "proc/cred.h"
#include "security/security.h"
#include "drivers/timer.h"
#include "lib/klog.h"
#include "sync/spinlock.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "abi/net.h"

static struct spinlock ring_lock = SPINLOCK_INIT("connection log");
static struct net_conn_record ring[NET_CONN_LOG_MAX];  /* under ring_lock */
static size_t ring_next, ring_count;
static uint64_t written;

_Static_assert(NETLOG_PROGRAM_MAX == sizeof(((struct net_conn_record *)0)->program),
               "the tag's program name fits the record's");
_Static_assert(NETLOG_APP_MAX <= sizeof(((struct net_conn_record *)0)->app),
               "the tag's app name fits the record's");
_Static_assert(NETLOG_APP_MAX == sizeof(((struct process *)0)->net_app),
               "the tag's app name is the process's");

/* ------------------------------------------------------ each app's use -- */

#define OTHERS      (NETLOG_APPS + 1)
#define APP_ENTRIES (NETLOG_APPS + 2)

struct app_use {
    char     name[NETLOG_APP_MAX];      /* "" for apps[0] and apps[OTHERS]   */
    bool     used;
    /* Written under inet_lock, read without it. */
    uint64_t in, out, local_in, local_out;
    /* apps_lock. */
    uint64_t cap;                       /* bytes per hour; 0: none           */
    uint64_t hour_start;                /* uptime the cap's hour began       */
    uint64_t hour_base;                 /* in + out when it began            */
    uint64_t refused;
    bool     told;                      /* the refusal in this hour logged   */
};

static struct spinlock apps_lock = SPINLOCK_INIT("network use per app");
static struct app_use apps[APP_ENTRIES];
static uint64_t apps_test_now;          /* 0: uptime (atomic) */

static uint64_t apps_now(void)
{
    uint64_t t = __atomic_load_n(&apps_test_now, __ATOMIC_ACQUIRE);
    return t != 0 ? t : timer_uptime_ms();
}

/* The entry for app `name` ("": the system's), made if need be (lock
 * held). `make` false: only an existing one, else -1. */
static int app_find(const char *name, bool make)
{
    if (name[0] == '\0') {
        apps[0].used = true;
        return 0;
    }
    for (int i = 1; i <= NETLOG_APPS; i++)
        if (apps[i].used && strcmp(apps[i].name, name) == 0)
            return i;
    if (!make)
        return -1;
    for (int i = 1; i <= NETLOG_APPS; i++) {
        if (!apps[i].used) {
            apps[i].used = true;
            strlcpy(apps[i].name, name, sizeof apps[i].name);
            return i;
        }
    }
    apps[OTHERS].used = true;
    return OTHERS;
}

/* Is the far end this machine (loopback, or one of our addresses)? */
static bool is_local(uint32_t peer)
{
    return (peer >> 24) == 127 || ip_is_local(peer);
}

/* An add only inet_lock's holder makes, seen whole by a reader without
 * it (an aligned 64-bit store). */
static inline void add(uint64_t *counter, uint64_t n)
{
    __atomic_store_n(counter, __atomic_load_n(counter, __ATOMIC_RELAXED) + n, __ATOMIC_RELAXED);
}

void netlog_count_in(struct sock *s, size_t n, uint32_t peer)
{
    if (s->log.born_ms == 0 || n == 0)
        return;                                 /* the kernel's own */
    struct app_use *e = &apps[s->log.app_slot];
    add(is_local(peer) ? &e->local_in : &e->in, n);
}

void netlog_count_out(struct sock *s, size_t n, uint32_t peer)
{
    if (s->log.born_ms == 0 || n == 0)
        return;
    struct app_use *e = &apps[s->log.app_slot];
    add(is_local(peer) ? &e->local_out : &e->out, n);
}

static uint64_t network_bytes(const struct app_use *e)
{
    return __atomic_load_n(&e->in, __ATOMIC_RELAXED) + __atomic_load_n(&e->out, __ATOMIC_RELAXED);
}

/* Start the cap's hour over if it has run out (lock held). Whole hours
 * are skipped at once; bytes counted between the hour's end and this look
 * (only receives: a send looks first) go to the hour that ended. */
static void roll_hour(struct app_use *e, uint64_t now)
{
    if (now - e->hour_start < NET_APP_HOUR_MS)
        return;
    e->hour_start += (now - e->hour_start) / NET_APP_HOUR_MS * NET_APP_HOUR_MS;
    e->hour_base = network_bytes(e);
    e->told = false;
}

int netlog_may_send(struct sock *s, uint32_t address)
{
    if (__atomic_load_n(&s->log.born_ms, __ATOMIC_RELAXED) == 0)
        return 0;
    uint16_t slot = __atomic_load_n(&s->log.app_slot, __ATOMIC_RELAXED);
    if (slot >= APP_ENTRIES)
        return 0;
    struct app_use *e = &apps[slot];
    if (__atomic_load_n(&e->cap, __ATOMIC_RELAXED) == 0)
        return 0;                               /* the common case: one load */
    /* The peer: read without inet_lock - a connect racing this send only
     * decides whether this one piece is checked. */
    uint32_t to = address != 0 ? address : __atomic_load_n(&s->remote_address, __ATOMIC_RELAXED);
    if (to != 0 && is_local(to))
        return 0;                               /* loopback is never capped */
    uint64_t now = apps_now();
    uint64_t flags = spin_lock_irqsave(&apps_lock);
    bool over = false, tell = false;
    uint64_t cap = e->cap, used = 0;
    if (cap != 0) {
        roll_hour(e, now);
        used = network_bytes(e) - e->hour_base;
        over = used >= cap;
        if (over) {
            e->refused++;
            tell = !e->told;
            e->told = true;
        }
    }
    char name[NETLOG_APP_MAX];
    strlcpy(name, slot == 0 ? NET_APP_SYSTEM_NAME : slot == OTHERS ? "(others)" : e->name,
            sizeof name);
    spin_unlock_irqrestore(&apps_lock, flags);
    if (tell) {
        /* Once an hour per app: a program retrying in a loop can't flood
         * the logs; NET_APP_USAGE counts every refusal. */
        struct process *p = process_current();
        security_event(SECURITY_EVENT_NETWORK_CAPPED, p ? p->cred.uid : UID_ROOT,
                       p ? process_pid(p) : 0, p ? p->name : "kernel",
                       "app %s over its network cap: %lu of %lu bytes this hour; sends "
                       "fail", name, (unsigned long)used, (unsigned long)cap);
    }
    return over ? -EDQUOT : 0;
}

bool netlog_receive_paused(struct sock *s)
{
    if (s->log.born_ms == 0)
        return false;                           /* the kernel's own */
    uint16_t slot = s->log.app_slot;
    if (slot >= APP_ENTRIES)
        return false;
    struct app_use *e = &apps[slot];
    if (__atomic_load_n(&e->cap, __ATOMIC_RELAXED) == 0)
        return false;                           /* the common case: one load */
    if (s->remote_address == 0 || is_local(s->remote_address))
        return false;                           /* loopback is never capped */
    uint64_t now = apps_now();
    uint64_t flags = spin_lock_irqsave(&apps_lock);   /* (a leaf, under inet_lock) */
    bool over = false;
    if (e->cap != 0) {
        roll_hour(e, now);
        over = network_bytes(e) - e->hour_base >= e->cap;
    }
    spin_unlock_irqrestore(&apps_lock, flags);
    return over;
}

size_t netlog_app_usage(struct net_app_usage *out, size_t max)
{
    uint64_t now = apps_now();
    size_t n = 0;
    uint64_t flags = spin_lock_irqsave(&apps_lock);
    for (int i = 0; i < APP_ENTRIES; i++) {
        struct app_use *e = &apps[i];
        if (!e->used)
            continue;
        if (n < max) {
            struct net_app_usage *u = &out[n];
            memset(u, 0, sizeof *u);
            strlcpy(u->app, i == 0 ? NET_APP_SYSTEM_NAME : i == OTHERS ? "(others)" : e->name,
                    sizeof u->app);
            u->flags = i == 0 ? NET_APP_SYSTEM : i == OTHERS ? NET_APP_OTHERS : 0;
            u->bytes_in = __atomic_load_n(&e->in, __ATOMIC_RELAXED);
            u->bytes_out = __atomic_load_n(&e->out, __ATOMIC_RELAXED);
            u->local_in = __atomic_load_n(&e->local_in, __ATOMIC_RELAXED);
            u->local_out = __atomic_load_n(&e->local_out, __ATOMIC_RELAXED);
            u->sends_refused = e->refused;
            if (e->cap != 0) {
                roll_hour(e, now);
                u->flags |= NET_APP_CAPPED;
                u->cap_bytes = e->cap;
                u->hour_used = network_bytes(e) - e->hour_base;
                u->hour_left_ms = e->hour_start + NET_APP_HOUR_MS - now;
                if (u->hour_used >= e->cap)
                    u->flags |= NET_APP_OVER_CAP;
            }
        }
        n++;
    }
    spin_unlock_irqrestore(&apps_lock, flags);
    return n;
}

int netlog_app_cap(const char *app, uint64_t bytes)
{
    bool system = strcmp(app, NET_APP_SYSTEM_NAME) == 0;
    if (!netlog_cap_name_ok(app))
        return -EINVAL;
    if (bytes != 0 && bytes < NET_APP_CAP_MIN)
        return -EINVAL;
    uint64_t now = apps_now();
    uint64_t flags = spin_lock_irqsave(&apps_lock);
    int i = system ? app_find("", true) : app_find(app, bytes != 0);
    if (i == OTHERS) {
        /* An app the table has no room for can't have a cap of its own:
         * refused, rather than capping every other app with it. The entry
         * stays in use: its name is not in it. */
        spin_unlock_irqrestore(&apps_lock, flags);
        return -ENOSPC;
    }
    if (i < 0) {
        spin_unlock_irqrestore(&apps_lock, flags);
        return -ENOENT;                         /* no cap to take away */
    }
    {
        struct app_use *e = &apps[i];
        __atomic_store_n(&e->cap, bytes, __ATOMIC_RELAXED);
        e->hour_start = now;
        e->hour_base = network_bytes(e);
        e->told = false;
    }
    spin_unlock_irqrestore(&apps_lock, flags);
    return 0;
}

size_t netlog_caps_get(struct netlog_cap *out, size_t max)
{
    size_t n = 0;
    uint64_t flags = spin_lock_irqsave(&apps_lock);
    /* The system's entry and the apps' own; "(others)" never has a cap. */
    for (int i = 0; i <= NETLOG_APPS && n < max; i++) {
        const struct app_use *e = &apps[i];
        if (!e->used || e->cap == 0)
            continue;
        strlcpy(out[n].app, i == 0 ? NET_APP_SYSTEM_NAME : e->name, sizeof out[n].app);
        out[n].bytes = e->cap;
        n++;
    }
    spin_unlock_irqrestore(&apps_lock, flags);
    return n;
}

size_t netlog_caps_replace(const struct netlog_cap *caps, size_t count)
{
    uint64_t now = apps_now();
    size_t refused = 0;
    uint64_t flags = spin_lock_irqsave(&apps_lock);
    /* Which entries the file caps: the rest lose theirs. */
    bool keep[APP_ENTRIES] = { false };
    for (size_t k = 0; k < count; k++) {
        const struct netlog_cap *c = &caps[k];
        /* The reader checked these; checked again, as this is the table. */
        if (memchr(c->app, '\0', sizeof c->app) == NULL || !netlog_cap_name_ok(c->app) ||
            c->bytes < NET_APP_CAP_MIN) {
            refused++;
            continue;
        }
        bool system = strcmp(c->app, NET_APP_SYSTEM_NAME) == 0;
        int i = app_find(system ? "" : c->app, true);
        if (i == OTHERS) {
            refused++;                          /* no room: as NET_APP_CAP's -ENOSPC */
            continue;
        }
        struct app_use *e = &apps[i];
        keep[i] = true;
        if (e->cap == c->bytes)
            continue;                           /* the same cap: its hour goes on */
        __atomic_store_n(&e->cap, c->bytes, __ATOMIC_RELAXED);
        e->hour_start = now;
        e->hour_base = network_bytes(e);
        e->told = false;
    }
    for (int i = 0; i < APP_ENTRIES; i++)
        if (!keep[i] && apps[i].cap != 0)
            __atomic_store_n(&apps[i].cap, 0, __ATOMIC_RELAXED);
    spin_unlock_irqrestore(&apps_lock, flags);
    return refused;
}

/* Hold `s` for `app` (inet_lock is taken here; apps_lock first, apart). */
static void tag(struct sock *s, int64_t pid, const char *program, const char *app)
{
    uint64_t flags = spin_lock_irqsave(&apps_lock);
    int slot = app_find(app, true);
    spin_unlock_irqrestore(&apps_lock, flags);
    /* Under inet_lock: the socket's other fields are read under it, and
     * a second owner (a handle passed on and installed again) must not
     * tear the names. The first start stays; its bytes from now on count
     * for the new holder's app. */
    flags = spin_lock_irqsave(&inet_lock);
    struct netlog_tag *t = &s->log;
    bool first = t->born_ms == 0;
    t->pid = pid;
    strlcpy(t->program, program, sizeof t->program);
    strlcpy(t->app, app, sizeof t->app);
    __atomic_store_n(&t->app_slot, (uint16_t)slot, __ATOMIC_RELAXED);
    if (first) {
        /* What it carried before a program held it (an accepted
         * connection's first bytes) is this app's too. */
        uint32_t peer = s->remote_address;
        __atomic_store_n(&t->born_ms, timer_uptime_ms() | 1, __ATOMIC_RELAXED);
        netlog_count_in(s, (size_t)s->bytes_received, peer);
        netlog_count_out(s, (size_t)s->bytes_sent, peer);
    }
    spin_unlock_irqrestore(&inet_lock, flags);
}

void netlog_socket_owned(struct sock *s)
{
    struct process *p = process_current();
    if (p == NULL)
        return;
    tag(s, process_pid(p), p->name, p->net_app);
}

void netlog_test_tag(struct sock *s, const char *app)
{
    tag(s, 0, "kernel test", app);
}

void netlog_test_apps_reset(void)
{
    /* inet_lock too: the counts' writers hold it (order: inet_lock, then
     * apps_lock - nothing takes them the other way round). */
    uint64_t inet = spin_lock_irqsave(&inet_lock);
    uint64_t flags = spin_lock_irqsave(&apps_lock);
    for (int i = 0; i < APP_ENTRIES; i++) {
        struct app_use *e = &apps[i];
        e->cap = e->hour_start = e->hour_base = e->refused = 0;
        e->told = false;
        __atomic_store_n(&e->in, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&e->out, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&e->local_in, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&e->local_out, 0, __ATOMIC_RELAXED);
    }
    spin_unlock_irqrestore(&apps_lock, flags);
    spin_unlock_irqrestore(&inet_lock, inet);
}

void netlog_test_clock(uint64_t ms)
{
    __atomic_store_n(&apps_test_now, ms, __ATOMIC_RELEASE);
}

/* The remote end an unconnected UDP socket talked to last (its peers'
 * list, udp.c), or nothing. */
static void last_peer(const struct sock *s, uint32_t *address, uint16_t *port)
{
    uint64_t newest = 0;
    for (size_t i = 0; i < UDP_PEERS; i++) {
        if (s->udp_peers[i].sent_ms > newest) {
            newest = s->udp_peers[i].sent_ms;
            *address = s->udp_peers[i].address;
            *port = s->udp_peers[i].port;
        }
    }
}

/* A record of `s` as it is now; end_ms 0 for one still open. */
static void describe(const struct sock *s, uint64_t end_ms, struct net_conn_record *r)
{
    memset(r, 0, sizeof *r);
    r->pid = s->log.pid;
    r->uid = s->uid;
    r->protocol = s->type == SOCKET_STREAM ? NET_FW_PROTO_TCP : NET_FW_PROTO_UDP;
    r->local_address = s->local_address;
    r->local_port = s->local_port;
    r->remote_address = s->remote_address;
    r->remote_port = s->remote_port;
    if (s->type == SOCKET_STREAM && s->tcp.state == SOCKET_STATE_LISTEN)
        r->flags |= NET_CONN_LISTEN;
    if (s->type == SOCKET_DATAGRAM && !s->connected) {
        r->flags |= NET_CONN_UNCONNECTED;
        last_peer(s, &r->remote_address, &r->remote_port);
    }
    if ((r->remote_address >> 24) == 127 || (r->local_address >> 24) == 127)
        r->flags |= NET_CONN_LOOPBACK;
    r->bytes_in = s->bytes_received;
    r->bytes_out = s->bytes_sent;
    r->start_ms = s->log.born_ms;
    r->end_ms = end_ms;
    if (end_ms == 0)
        r->flags |= NET_CONN_LIVE;
    memcpy(r->program, s->log.program, sizeof r->program);
    r->program[sizeof r->program - 1] = '\0';
    memcpy(r->app, s->log.app, NETLOG_APP_MAX);
    r->app[sizeof r->app - 1] = '\0';
}

void netlog_socket_gone(struct sock *s)
{
    if (s->log.born_ms == 0)
        return;                                 /* the kernel's own */
    struct net_conn_record r;
    describe(s, timer_uptime_ms() | 1, &r);
    uint64_t flags = spin_lock_irqsave(&ring_lock);
    ring[ring_next] = r;
    ring_next = (ring_next + 1) % NET_CONN_LOG_MAX;
    if (ring_count < NET_CONN_LOG_MAX)
        ring_count++;
    written++;
    spin_unlock_irqrestore(&ring_lock, flags);
}

uint64_t netlog_test_written(void)
{
    uint64_t flags = spin_lock_irqsave(&ring_lock);
    uint64_t n = written;
    spin_unlock_irqrestore(&ring_lock, flags);
    return n;
}

long netlog_collect(struct net_conn_record *out, size_t max)
{
    struct cred me = cred_current();
    bool root = cred_is_root(&me);
    size_t total = 0;
    /* The ended ones, oldest first: a copy of the ring taken under its
     * lock (records are 144 bytes; NET_CONN_LOG_MAX of them on the heap,
     * never on the kernel stack). */
    struct net_conn_record *copy = kmalloc(sizeof ring);
    if (copy == NULL)
        return -ENOMEM;
    uint64_t flags = spin_lock_irqsave(&ring_lock);
    size_t count = ring_count;
    size_t first = (ring_next + NET_CONN_LOG_MAX - count) % NET_CONN_LOG_MAX;
    for (size_t i = 0; i < count; i++)
        copy[i] = ring[(first + i) % NET_CONN_LOG_MAX];
    spin_unlock_irqrestore(&ring_lock, flags);
    for (size_t i = 0; i < count; i++) {
        if (!root && copy[i].uid != me.uid)
            continue;
        if (total < max)
            out[total] = copy[i];
        total++;
    }
    kfree(copy);
    /* Then the open ones, from the socket table. A program's socket is in
     * it from its bind or connect on; one only created is nothing yet. */
    flags = spin_lock_irqsave(&inet_lock);
    list_for_each(node, &sock_table) {
        struct sock *s = list_entry(node, struct sock, node);
        if (s->log.born_ms == 0 || (!root && s->uid != me.uid))
            continue;
        if (total < max)
            describe(s, 0, &out[total]);
        total++;
    }
    spin_unlock_irqrestore(&inet_lock, flags);
    return (long)total;
}

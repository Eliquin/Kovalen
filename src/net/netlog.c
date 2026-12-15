/*
 * netlog.c - every program's connections (netlog.h says what and why).
 *
 * THE RING: the last NET_CONN_LOG_MAX connections that ended, oldest
 * overwritten first, under ring_lock. netlog_socket_gone may run with
 * inet_lock held (a socket's last reference often goes in
 * sock_table_remove), so the order is inet_lock -> ring_lock, and
 * netlog_collect takes them one after the other, never nested the other
 * way round.
 */
#include "net/netlog.h"
#include "net/inet.h"
#include "proc/process.h"
#include "proc/cred.h"
#include "drivers/timer.h"
#include "sync/spinlock.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/errno.h"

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

void netlog_socket_owned(struct sock *s)
{
    struct process *p = process_current();
    if (p == NULL)
        return;
    /* Under inet_lock: the socket's other fields are read under it, and
     * a second owner (a handle passed on and installed again) must not
     * tear the names. The first start stays. */
    uint64_t flags = spin_lock_irqsave(&inet_lock);
    struct netlog_tag *t = &s->log;
    if (t->born_ms == 0)
        t->born_ms = timer_uptime_ms() | 1;     /* never 0: "a program's" */
    t->pid = process_pid(p);
    strlcpy(t->program, p->name, sizeof t->program);
    strlcpy(t->app, p->net_app, sizeof t->app);
    spin_unlock_irqrestore(&inet_lock, flags);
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

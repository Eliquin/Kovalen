/*
 * socket.c - sockets: the handles programs hold for TCP and UDP, the
 * table of them, port numbers, waiting, and the system call SYS_SOCKET
 * (abi/socket.h).
 *
 * TWO LIFETIMES
 * A socket is a kernel object (proc/object.h) the program holds a handle
 * to. But a TCP connection may outlive the handle: closing it sends a
 * FIN, and the connection must stay to resend it, to receive the peer's
 * FIN and to wait in TIME_WAIT. So the socket TABLE holds a reference of
 * its own while the stack still needs the socket. Closing the handle
 * (sock_handle_closed) only says "the program is done"; the socket is
 * freed when the last reference - the table's, usually - goes.
 *
 * WAITING
 * A blocking call sleeps on the socket's wait queue with inet_lock (the
 * lock the stack holds when it changes anything); sock_wake() wakes it
 * and also tells SYS_HANDLE_WAIT pollers (sched/poll.h). Every wait has a
 * deadline (the socket's timeouts) and ends with -EINTR when the program
 * is killed. Non-blocking sockets never wait: -EAGAIN.
 *
 * USER MEMORY is never touched with inet_lock held: the system call
 * copies through a kernel buffer, a piece at a time, outside the lock.
 *
 * MEMORY. Buffers - TCP's, and every datagram queued for UDP - are
 * counted against SOCKET_MEMORY_MAX for the whole system, sockets against
 * SOCKETS_MAX, and an account's sockets against SOCKETS_PER_USER (root's
 * only against SOCKETS_MAX): a program can't use up the kernel's memory
 * by opening connections, nor one account all the sockets (-ENOBUFS).
 * A connection a listener accepts counts for the listener's account -
 * from the accept on: before that the network made it, not the account,
 * and TCP keeps it small (4 KiB buffers each way, grown here at accept;
 * tcp.c, WHAT A CHILD COSTS).
 *
 * EACH ACCOUNT'S SHARE (K1061). Before K1061 only the socket COUNT had
 * a per-account limit; the 32 MiB of buffers and the last sockets of the
 * table were first come, first served: one account opening 64 loopback
 * pairs with 256 KiB buffers that it never reads took all the memory,
 * and every connect in the system - root's services', the person's
 * DNS - failed. Now:
 *   - an account other than root may have SOCKET_MEMORY_PER_USER (half
 *     the system's) in buffers: its sockets' TCP buffers and queued
 *     datagrams; a listener's children count from the accept, as the
 *     socket does;
 *   - every account other than root together leaves the last
 *     SOCKET_MEMORY_ROOT_RESERVE of memory and SOCKETS_ROOT_RESERVE of
 *     the table to root, so the system's own services (netk's DHCP,
 *     root's tools) still get a socket when the accounts have taken the
 *     rest; a non-root listener's children are made within the same
 *     limit (past it: SYN cookies, which take no socket), and their
 *     small buffers too, before the accept (nonroot_unaccepted; past
 *     it: a reset at the handshake's end). The check is a 64-bit sum
 *     against the fixed bound on every path, the accept's included, so
 *     the accounts' total can never pass it (fresh review).
 * Refused with the errors there were (-ENOBUFS; a child: a cookie, or a
 * reset at the handshake's end), and once in ten seconds a line in the
 * kernel log says which rule refused whom (refused_note).
 */
#include "net/inet.h"
#include "net/netaccess.h"
#include "net/net.h"
#include "net/firewall.h"
#include "security/agents.h"
#include "proc/object.h"
#include "proc/process.h"
#include "proc/cred.h"
#include "proc/uaccess.h"
#include "abi/syscall.h"
#include "sched/poll.h"
#include "drivers/timer.h"
#include "mm/kheap.h"
#include "mm/memory.h"
#include "lib/random.h"
#include "lib/sha256.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/panic.h"
#include "lib/klog.h"

struct spinlock inet_lock = SPINLOCK_INIT("inet");
struct list_node sock_table = LIST_INIT(sock_table);
static size_t sockets_alive;            /* allocated (atomic)                */
static uint32_t memory_used;            /* buffer bytes charged (atomic)     */

/* Sockets per account (not root's): a small table, uids_lock. An account
 * leaves it when its last socket goes; with USER_SLOTS accounts holding
 * sockets at once, a further one gets -ENOBUFS. */
#define USER_SLOTS      32
static struct spinlock uids_lock = SPINLOCK_INIT("socket uids");
/* count: its sockets (SOCKETS_PER_USER); memory: their buffer bytes
 * (K1061, SOCKET_MEMORY_PER_USER), charged only while count > 0. */
static struct { uint32_t uid, count, memory; } user_sockets[USER_SLOTS];
static uint32_t nonroot_memory;         /* every account but root's, uids_lock */
/* The buffers of non-root listeners' children nobody accepted yet: no
 * account's (they move to the listener's account at accept), but they
 * leave root's reserve alone too (uids_lock; fresh review of K1061). */
static uint32_t nonroot_unaccepted;

/* K1061 (fresh review): would `bytes` more of the accounts' buffers cut
 * into root's reserve? Summed in 64 bits and compared with the fixed
 * bound, so nothing can wrap: before, `MAX - RESERVE - nonroot_memory`
 * in 32 bits wrapped once the accept path had pushed nonroot_memory past
 * MAX - RESERVE, and from then on every account's charge passed. */
static bool into_root_reserve(uint32_t bytes)
{
    return (uint64_t)nonroot_memory + nonroot_unaccepted + bytes >
           SOCKET_MEMORY_MAX - SOCKET_MEMORY_ROOT_RESERVE;
}

#define COPY_CHUNK      (64u * 1024)    /* user memory is copied this much at a time */

/* --------------------------------------------------------- the object -- */

static struct sock *to_sock(struct kobject *object)
{
    return (struct sock *)object;       /* the kobject comes first */
}

/* K1061: a line in the kernel log saying which rule refused whom - at
 * most one in ten seconds, so a program that retries in a loop can't
 * fill the log. */
#define REFUSED_NOTE_MS 10000
static uint64_t refused_note_at;
static uint64_t refused_count;          /* every refusal, noted or not */

static void refused_note(uint32_t uid, const char *rule)
{
    __atomic_fetch_add(&refused_count, 1, __ATOMIC_RELAXED);
    uint64_t now = timer_uptime_ms();
    uint64_t last = __atomic_load_n(&refused_note_at, __ATOMIC_RELAXED);
    if (last != 0 && now - last < REFUSED_NOTE_MS)
        return;
    if (!__atomic_compare_exchange_n(&refused_note_at, &last, now != 0 ? now : 1, false,
                                     __ATOMIC_RELAXED, __ATOMIC_RELAXED))
        return;
    klog_warn("Sockets: account %u refused a socket or buffer: %s (K1061)", uid, rule);
}

uint64_t sock_refusals(void)
{
    return __atomic_load_n(&refused_count, __ATOMIC_RELAXED);
}

/* The account's slot (uids_lock): -1 if it holds no socket. */
static int user_slot(uint32_t uid)
{
    for (int i = 0; i < USER_SLOTS; i++)
        if (user_sockets[i].count > 0 && user_sockets[i].uid == uid)
            return i;
    return -1;
}

/* One more socket for `uid`, holding `memory` bytes of buffers already
 * (a child at accept, counted in nonroot_unaccepted until now when the
 * listener is not root's; else 0). False: over SOCKETS_PER_USER, out of
 * slots, or over the account's memory share. The child's buffers move
 * from nonroot_unaccepted to the account, so the reserve check holds
 * for them already; it is made again all the same, so no path can ever
 * add to nonroot_memory past root's reserve (fresh review of K1061). */
static bool user_charge(uint32_t uid, uint32_t memory)
{
    if (uid == UID_ROOT)
        return true;
    uint64_t flags = spin_lock_irqsave(&uids_lock);
    KASSERT(nonroot_unaccepted >= memory);
    nonroot_unaccepted -= memory;               /* (put back if refused) */
    int slot = user_slot(uid);
    const char *refused = NULL;
    if (slot < 0) {
        for (int i = 0; i < USER_SLOTS && slot < 0; i++)
            if (user_sockets[i].count == 0)
                slot = i;
        if (slot >= 0) {
            user_sockets[slot].uid = uid;
            user_sockets[slot].memory = 0;
        }
    }
    if (slot < 0)
        refused = "too many accounts hold sockets at once";
    else if (user_sockets[slot].count >= SOCKETS_PER_USER)
        refused = "its sockets are at the account limit (SOCKETS_PER_USER)";
    else if ((uint64_t)user_sockets[slot].memory + memory > SOCKET_MEMORY_PER_USER)
        refused = "its buffers are at the account's share (SOCKET_MEMORY_PER_USER)";
    else if (into_root_reserve(memory))
        refused = "the accounts' buffers reached root's reserve (SOCKET_MEMORY_ROOT_RESERVE)";
    if (refused == NULL) {
        user_sockets[slot].count++;
        user_sockets[slot].memory += memory;
        nonroot_memory += memory;
    } else {
        nonroot_unaccepted += memory;           /* still the child's, unaccepted */
    }
    spin_unlock_irqrestore(&uids_lock, flags);
    if (refused != NULL)
        refused_note(uid, refused);
    return refused == NULL;
}

static void user_uncharge(uint32_t uid)
{
    if (uid == UID_ROOT)
        return;
    uint64_t flags = spin_lock_irqsave(&uids_lock);
    int slot = user_slot(uid);
    KASSERT(slot >= 0);
    user_sockets[slot].count--;
    /* Its sockets' buffers were uncharged before (sock_destroy). */
    KASSERT(user_sockets[slot].count > 0 || user_sockets[slot].memory == 0);
    spin_unlock_irqrestore(&uids_lock, flags);
}

/* K1061: `bytes` more of buffers for the account of `s` - only a socket
 * counted against an account (uid_charged), and never root's. False:
 * over the account's share, or every account together would cut into
 * root's reserve. A non-root listener's child not accepted yet (not
 * uid_charged) is held to root's reserve only: it is no account's yet
 * (fresh review of K1061: before, up to SOCKETS_MAX of them, 8 KiB
 * each, came out of the reserve). */
static bool user_memory_charge(const struct sock *s, uint32_t bytes)
{
    if (s->uid == UID_ROOT || bytes == 0)
        return true;
    uint64_t flags = spin_lock_irqsave(&uids_lock);
    const char *refused = NULL;
    if (!s->uid_charged) {
        if (into_root_reserve(bytes))
            refused = "the accounts' buffers reached root's reserve (SOCKET_MEMORY_ROOT_RESERVE)";
        else
            nonroot_unaccepted += bytes;
        spin_unlock_irqrestore(&uids_lock, flags);
        if (refused != NULL)
            refused_note(s->uid, refused);
        return refused == NULL;
    }
    int slot = user_slot(s->uid);
    KASSERT(slot >= 0);                         /* uid_charged: it holds one */
    if ((uint64_t)user_sockets[slot].memory + bytes > SOCKET_MEMORY_PER_USER)
        refused = "its buffers are at the account's share (SOCKET_MEMORY_PER_USER)";
    else if (into_root_reserve(bytes))
        refused = "the accounts' buffers reached root's reserve (SOCKET_MEMORY_ROOT_RESERVE)";
    if (refused == NULL) {
        user_sockets[slot].memory += bytes;
        nonroot_memory += bytes;
    }
    spin_unlock_irqrestore(&uids_lock, flags);
    if (refused != NULL)
        refused_note(s->uid, refused);
    return refused == NULL;
}

static void user_memory_uncharge(const struct sock *s, uint32_t bytes)
{
    if (s->uid == UID_ROOT || bytes == 0)
        return;
    uint64_t flags = spin_lock_irqsave(&uids_lock);
    if (!s->uid_charged) {                      /* a child nobody accepted */
        KASSERT(nonroot_unaccepted >= bytes);
        nonroot_unaccepted -= bytes;
        spin_unlock_irqrestore(&uids_lock, flags);
        return;
    }
    int slot = user_slot(s->uid);
    KASSERT(slot >= 0 && user_sockets[slot].memory >= bytes && nonroot_memory >= bytes);
    user_sockets[slot].memory -= bytes;
    nonroot_memory -= bytes;
    spin_unlock_irqrestore(&uids_lock, flags);
}

/* The system's socket memory and (K1061) the account's share, both or
 * neither. */
bool sock_charge_for(struct sock *s, uint32_t bytes)
{
    if (!sock_charge(bytes))
        return false;
    if (!user_memory_charge(s, bytes)) {
        sock_uncharge(bytes);
        return false;
    }
    return true;
}

void sock_uncharge_for(struct sock *s, uint32_t bytes)
{
    user_memory_uncharge(s, bytes);
    sock_uncharge(bytes);
}

/* The account's memory in use (the tests); 0 for root or none. */
uint32_t sock_user_memory(uint32_t uid)
{
    uint64_t flags = spin_lock_irqsave(&uids_lock);
    int slot = user_slot(uid);
    uint32_t memory = slot >= 0 ? user_sockets[slot].memory : 0;
    spin_unlock_irqrestore(&uids_lock, flags);
    return memory;
}

static void sock_destroy(struct kobject *object)
{
    struct sock *s = to_sock(object);
    KASSERT(!s->in_table);
    netlog_socket_gone(s);              /* G7: the connection log (netlog.h) */
    udp_release(s);
    sock_free_buffers(s);
    if (s->uid_charged)
        user_uncharge(s->uid);
    kfree(s);
    __atomic_fetch_sub(&sockets_alive, 1, __ATOMIC_RELAXED);
}

/* The program closed its handle (or ended): TCP closes the connection
 * gracefully and keeps it until it is done; UDP just goes. */
static void sock_handle_closed(struct kobject *object, uint32_t rights)
{
    (void)rights;
    struct sock *s = to_sock(object);
    uint64_t flags = spin_lock_irqsave(&inet_lock);
    s->user_closed = true;
    s->pid = 0;
    if (s->type == SOCKET_STREAM)
        tcp_user_close(s);
    else if (s->in_table)
        sock_table_remove(s);
    spin_unlock_irqrestore(&inet_lock, flags);
}

static uint32_t sock_poll_op(struct kobject *object, uint32_t rights)
{
    (void)rights;
    uint64_t flags = spin_lock_irqsave(&inet_lock);
    uint32_t ready = sock_poll(to_sock(object));
    spin_unlock_irqrestore(&inet_lock, flags);
    return ready;
}

static const struct kobject_ops sock_ops = {
    .destroy = sock_destroy,
    .handle_closed = sock_handle_closed,
    .poll = sock_poll_op,
};

void sock_wake(struct sock *s)
{
    wait_queue_wake_all(&s->waiters);
    poll_notify(&s->object);
}

/* ------------------------------------------------------------ the table -- */

void sock_table_add(struct sock *s)
{
    if (s->in_table)
        return;
    kobject_get(&s->object);
    list_push_back(&sock_table, &s->node);
    s->in_table = true;
}

void sock_table_remove(struct sock *s)
{
    if (!s->in_table)
        return;
    list_remove(&s->node);
    s->in_table = false;
    kobject_put(&s->object);
}

size_t sock_count(void)
{
    return __atomic_load_n(&sockets_alive, __ATOMIC_RELAXED);
}

static bool address_overlaps(uint32_t a, uint32_t b)
{
    return a == 0 || b == 0 || a == b;
}

struct sock *sock_lookup_udp(uint32_t local, uint16_t local_port, uint32_t remote,
                             uint16_t remote_port)
{
    /* A connected socket for exactly this peer first, then any socket
     * bound to the port (and to this address, or to all of ours). */
    struct sock *best = NULL;
    list_for_each(node, &sock_table) {
        struct sock *s = list_entry(node, struct sock, node);
        if (s->type != SOCKET_DATAGRAM || s->local_port != local_port ||
            !address_overlaps(s->local_address, local))
            continue;
        if (s->connected) {
            if (s->remote_address == remote && s->remote_port == remote_port)
                return s;
        } else if (best == NULL || (best->local_address == 0 && s->local_address != 0)) {
            best = s;
        }
    }
    return best;
}

struct sock *sock_lookup_tcp(uint32_t local, uint16_t local_port, uint32_t remote,
                             uint16_t remote_port)
{
    struct sock *listener = NULL;
    list_for_each(node, &sock_table) {
        struct sock *s = list_entry(node, struct sock, node);
        if (s->type != SOCKET_STREAM || s->local_port != local_port)
            continue;
        uint32_t state = s->tcp.state;
        if (state == SOCKET_STATE_LISTEN) {
            if (address_overlaps(s->local_address, local) &&
                (listener == NULL || (listener->local_address == 0 && s->local_address != 0)))
                listener = s;
        } else if (state != SOCKET_STATE_CLOSED && s->local_address == local &&
                   s->remote_address == remote && s->remote_port == remote_port) {
            return s;
        }
    }
    return listener;
}

/* The listener a new connection to `local`:`local_port` would reach
 * (inet_lock held), NULL if none - as sock_lookup_tcp picks it, but past
 * a connection with the same four numbers (K1060, fresh review: a SYN
 * ends TIME_WAIT only when a listener is there to take it). */
struct sock *sock_lookup_tcp_listener(uint32_t local, uint16_t local_port)
{
    struct sock *listener = NULL;
    list_for_each(node, &sock_table) {
        struct sock *s = list_entry(node, struct sock, node);
        if (s->type != SOCKET_STREAM || s->local_port != local_port ||
            s->tcp.state != SOCKET_STATE_LISTEN || !address_overlaps(s->local_address, local))
            continue;
        if (listener == NULL || (listener->local_address == 0 && s->local_address != 0))
            listener = s;
    }
    return listener;
}

/* Is `port` taken for a new socket `self` bound to `address`? Without
 * REUSEADDR any socket on the port counts, and a TIME_WAIT record there
 * (K1059: as the socket it replaced did); with it, only sockets that are
 * bound or listening there (not old connections, TIME_WAIT). */
static bool port_taken(const struct sock *self, uint32_t address, uint16_t port)
{
    list_for_each(node, &sock_table) {
        struct sock *s = list_entry(node, struct sock, node);
        if (s == self || s->type != self->type || s->local_port != port ||
            !address_overlaps(s->local_address, address))
            continue;
        if (self->type == SOCKET_DATAGRAM || !self->reuseaddr)
            return true;
        if (s->tcp.state == SOCKET_STATE_LISTEN ||
            (s->tcp.state == SOCKET_STATE_CLOSED && s->remote_port == 0))
            return true;
    }
    return self->type == SOCKET_STREAM && !self->reuseaddr && tcp_tw_port_used(address, port);
}

static bool tuple_taken(const struct sock *self, uint32_t local, uint16_t port, uint32_t remote,
                        uint16_t remote_port)
{
    list_for_each(node, &sock_table) {
        struct sock *s = list_entry(node, struct sock, node);
        if (s != self && s->type == self->type && s->local_port == port &&
            s->local_address == local && s->remote_address == remote &&
            s->remote_port == remote_port)
            return true;
    }
    /* K1059: a connection with these four numbers is still in TIME_WAIT
     * (a record now; before, its socket said so above). */
    return self->type == SOCKET_STREAM && tcp_tw_lookup(local, port, remote, remote_port) != NULL;
}

/* RFC 6056 "simple random": start anywhere in the range, take the first
 * free port. Guessing the next port then tells an attacker nothing.
 *
 * random_bytes, not a READY-only key as TCP's secrets (tcp_out.c): a
 * port is no secret that guards anything by itself - a blind attacker
 * must still guess TCP's sequence numbers (keyed, READY only) or a DNS
 * query's ID (SOCKET_RANDOM, READY only) - and bind/sendto must not wait
 * a second, or fail, at boot for it. An early port is "the best there
 * is so far", and random_bytes logs that such bytes were used. */
uint16_t sock_ephemeral_port(uint32_t type)
{
    uint32_t range = 65536 - SOCKET_EPHEMERAL_FIRST;
    uint32_t start;
    random_bytes(&start, sizeof start);
    struct sock probe = { .type = type };
    for (uint32_t i = 0; i < range; i++) {
        uint16_t port = (uint16_t)(SOCKET_EPHEMERAL_FIRST + (start + i) % range);
        if (!port_taken(&probe, 0, port))
            return port;
    }
    return 0;
}

/* ------------------------------------------------------------ memory -- */

bool sock_charge(uint32_t bytes)
{
    uint32_t used = __atomic_add_fetch(&memory_used, bytes, __ATOMIC_RELAXED);
    if (used <= SOCKET_MEMORY_MAX)
        return true;
    __atomic_fetch_sub(&memory_used, bytes, __ATOMIC_RELAXED);
    return false;
}

void sock_uncharge(uint32_t bytes)
{
    __atomic_fetch_sub(&memory_used, bytes, __ATOMIC_RELAXED);
}

uint32_t sock_memory_used(void)
{
    return __atomic_load_n(&memory_used, __ATOMIC_RELAXED);
}

int sock_alloc_buffers_sized(struct sock *s, uint32_t send, uint32_t receive)
{
    struct tcp_conn *c = &s->tcp;
    if (c->sbuf != NULL)
        return 0;
    uint32_t bytes = send + receive;
    if (!sock_charge_for(s, bytes))
        return -ENOBUFS;
    c->sbuf = kmalloc(send);
    c->rbuf = kmalloc(receive);
    if (c->sbuf == NULL || c->rbuf == NULL) {
        kfree(c->sbuf);
        kfree(c->rbuf);
        c->sbuf = c->rbuf = NULL;
        sock_uncharge_for(s, bytes);
        return -ENOBUFS;
    }
    s->charged = bytes;
    c->sbuf_size = send;
    c->rbuf_size = receive;
    return 0;
}

int sock_alloc_buffers(struct sock *s)
{
    return sock_alloc_buffers_sized(s, s->sndbuf_size, s->rcvbuf_size);
}

/* `length` bytes of a ring of `size` from `head`, to the start of `to`. */
static void unwrap(uint8_t *to, const uint8_t *ring, uint32_t size, uint32_t head,
                   uint32_t length)
{
    uint32_t first = size - head < length ? size - head : length;
    memcpy(to, ring + head, first);
    memcpy(to + first, ring, length - first);
}

/* At accept (inet_lock held): the small buffers of a connection nobody
 * had accepted (K154) become the socket's own sizes. Both rings are
 * copied unwrapped - the whole receive ring, so the pieces that came out
 * of order keep their places after the in-order data. */
int sock_grow_buffers(struct sock *s)
{
    struct tcp_conn *c = &s->tcp;
    if (c->sbuf == NULL)
        return 0;
    uint32_t send = s->sndbuf_size > c->sbuf_size ? s->sndbuf_size : c->sbuf_size;
    uint32_t receive = s->rcvbuf_size > c->rbuf_size ? s->rcvbuf_size : c->rbuf_size;
    if (send == c->sbuf_size && receive == c->rbuf_size)
        return 0;
    uint32_t more = (send - c->sbuf_size) + (receive - c->rbuf_size);
    uint8_t *sbuf = NULL, *rbuf = NULL;
    if (!sock_charge_for(s, more))
        goto stay_small;
    sbuf = kmalloc(send);
    rbuf = kmalloc(receive);
    if (sbuf == NULL || rbuf == NULL) {
        kfree(sbuf);
        kfree(rbuf);
        sock_uncharge_for(s, more);
        goto stay_small;
    }
    unwrap(sbuf, c->sbuf, c->sbuf_size, c->sbuf_head, c->sbuf_len);
    unwrap(rbuf, c->rbuf, c->rbuf_size, c->rbuf_head, c->rbuf_size);
    kfree(c->sbuf);
    kfree(c->rbuf);
    c->sbuf = sbuf;
    c->rbuf = rbuf;
    c->sbuf_head = c->rbuf_head = 0;
    c->sbuf_size = send;
    c->rbuf_size = receive;
    s->charged += more;
    return 0;
stay_small:
    /* It works with what it has; the options say so. */
    s->sndbuf_size = c->sbuf_size;
    s->rcvbuf_size = c->rbuf_size;
    return -ENOBUFS;
}

void sock_free_buffers(struct sock *s)
{
    struct tcp_conn *c = &s->tcp;
    kfree(c->sbuf);
    kfree(c->rbuf);
    c->sbuf = c->rbuf = NULL;
    c->sbuf_len = c->rbuf_len = 0;
    c->sbuf_size = c->rbuf_size = 0;
    c->ooo_count = 0;
    sock_uncharge_for(s, s->charged);
    s->charged = 0;
}

/* --------------------------------------------------------- creating -- */

/* A new socket for account `uid`: NULL when there is no memory, or the
 * system or (if `charge`) the account has as many sockets as it may. */
static struct sock *sock_alloc(uint32_t type, uint32_t uid, bool charge)
{
    /* K1061: an account other than root leaves the table's last
     * SOCKETS_ROOT_RESERVE to root (its listeners' children too). */
    size_t limit = uid == UID_ROOT ? SOCKETS_MAX : SOCKETS_MAX - SOCKETS_ROOT_RESERVE;
    if (__atomic_add_fetch(&sockets_alive, 1, __ATOMIC_RELAXED) > limit) {
        __atomic_fetch_sub(&sockets_alive, 1, __ATOMIC_RELAXED);
        if (uid != UID_ROOT && charge)
            refused_note(uid, "the sockets left are root's reserve (SOCKETS_ROOT_RESERVE)");
        return NULL;
    }
    if (charge && !user_charge(uid, 0)) {
        __atomic_fetch_sub(&sockets_alive, 1, __ATOMIC_RELAXED);
        return NULL;
    }
    struct sock *s = kzalloc(sizeof *s);
    if (s == NULL) {
        if (charge)
            user_uncharge(uid);
        __atomic_fetch_sub(&sockets_alive, 1, __ATOMIC_RELAXED);
        return NULL;
    }
    kobject_init(&s->object, KOBJECT_SOCKET, &sock_ops);
    list_node_init(&s->node);
    list_init(&s->udp_queue);
    wait_queue_init(&s->waiters, "socket");
    s->type = type;
    s->recv_timeout = s->send_timeout = TIMEOUT_FOREVER;
    s->rcvbuf_size = type == SOCKET_STREAM ? SOCKET_BUFFER_DEFAULT : UDP_QUEUE_DEFAULT;
    s->sndbuf_size = SOCKET_BUFFER_DEFAULT;
    s->uid = uid;
    s->uid_charged = charge;
    s->fw_adapter = FIREWALL_ADAPTER_UNKNOWN;   /* (0 is an adapter: K422) */
    struct process *p = process_current();
    s->pid = p != NULL ? p->pid : 0;
    tcp_init_conn(s);
    return s;
}

int sock_create(uint32_t type, struct sock **out)
{
    if (type != SOCKET_STREAM && type != SOCKET_DATAGRAM)
        return -EINVAL;
    /* G7, FR-05: an app whose app.conf says `network = no` gets no socket
     * (net/netaccess.h says why here, once, and not at each send). */
    int refused = netaccess_check("a socket");
    if (refused < 0)
        return refused;
    struct cred me = cred_current();
    struct sock *s = sock_alloc(type, me.uid, true);
    if (s == NULL)
        return -ENOBUFS;
    s->agent = me.agent;                /* K1071: its listener's SYNs */
    *out = s;
    return 0;
}

/* A connection a listener received: like its parent, not in a program's
 * hands yet (inet_lock held). It counts against the listener's account
 * only once accepted (sock_accept): until then the network makes them,
 * not the account, and TCP bounds how many (K154). */
struct sock *sock_new_child(struct sock *listener)
{
    struct sock *s = sock_alloc(SOCKET_STREAM, listener->uid, false);
    if (s == NULL)
        return NULL;
    s->pid = 0;
    s->nodelay = listener->nodelay;
    s->keepalive = listener->keepalive;
    s->rcvbuf_size = listener->rcvbuf_size;
    s->sndbuf_size = listener->sndbuf_size;
    s->recv_timeout = listener->recv_timeout;
    s->send_timeout = listener->send_timeout;
    s->bound = true;
    s->local_port = listener->local_port;
    return s;
}

/* The kernel's own way to let go of a socket it created (the tests): as
 * if a program closed its handle. */
void sock_close(struct sock *s)
{
    sock_handle_closed(&s->object, 0);
    kobject_put(&s->object);
}

/* ---------------------------------------------------------- waiting -- */

/* inet_lock held. -EAGAIN for non-blocking or when the deadline passed,
 * -EINTR when being killed, 0 when woken (look again). */
static int sock_wait(struct sock *s, uint64_t deadline)
{
    if (s->nonblock || deadline == 0)
        return -EAGAIN;
    if (deadline != WAIT_FOREVER && timer_ticks() >= deadline)
        return -EAGAIN;
    int err = wait_queue_wait_interruptible(&s->waiters, &inet_lock, deadline);
    if (err == -EINTR)
        return -EINTR;
    return 0;
}

static uint64_t deadline_for(uint64_t timeout_ms)
{
    if (timeout_ms == TIMEOUT_FOREVER)
        return WAIT_FOREVER;
    if (timeout_ms == 0)
        return 0;
    return timer_deadline_ms(timeout_ms);
}

static int take_error(struct sock *s)
{
    int err = s->error;
    s->error = 0;
    return err;
}

/* ------------------------------------------------------- operations -- */

static int bind_locked(struct sock *s, uint32_t address, uint16_t port)
{
    /* A closed socket must never (re)enter the table: a sendto() or
     * connect() racing the close on another thread would leak it there. */
    if (s->user_closed)
        return -EBADF;
    if (s->bound)
        return -EINVAL;
    if (address != 0 && !ip_is_local(address))
        return -EADDRNOTAVAIL;
    if (port != 0 && port < 1024) {
        struct cred me = cred_current();
        if (!cred_is_root(&me))
            return -EACCES;
    }
    if (port == 0) {
        port = sock_ephemeral_port(s->type);
        if (port == 0)
            return -EADDRINUSE;
    } else if (port_taken(s, address, port)) {
        return -EADDRINUSE;
    }
    s->local_address = address;
    s->local_port = port;
    s->bound = true;
    sock_table_add(s);
    return 0;
}

int sock_bind(struct sock *s, uint32_t address, uint16_t port)
{
    if ((address >> 28) >= 0xE && address != 0)
        return -EADDRNOTAVAIL;
    uint64_t flags = spin_lock_irqsave(&inet_lock);
    int err = s->user_closed ? -EBADF : bind_locked(s, address, port);
    spin_unlock_irqrestore(&inet_lock, flags);
    return err;
}

int sock_listen(struct sock *s, uint32_t backlog)
{
    if (s->type != SOCKET_STREAM)
        return -EINVAL;
    /* Its children's sequence numbers and SYN cookies need TCP's keys,
     * from a READY generator: up to a second's wait, once (tcp_out.c). */
    int prepared = tcp_secrets_prepare();
    if (prepared < 0)
        return prepared;
    uint64_t flags = spin_lock_irqsave(&inet_lock);
    int err = 0;
    struct tcp_conn *c = &s->tcp;
    if (s->user_closed) {
        err = -EBADF;
    } else if (c->state == SOCKET_STATE_LISTEN) {
        /* A second listen() just changes the backlog. */
    } else if (c->state != SOCKET_STATE_CLOSED || s->remote_port != 0) {
        err = -EISCONN;
    } else if (!s->bound) {
        err = bind_locked(s, 0, 0);
    }
    if (err == 0) {
        if (backlog < 1)
            backlog = 1;
        c->backlog = backlog > SOCKET_BACKLOG_MAX ? SOCKET_BACKLOG_MAX : backlog;
        c->state = SOCKET_STATE_LISTEN;
    }
    spin_unlock_irqrestore(&inet_lock, flags);
    return err;
}

/*
 * K889: what comes in to an agent's program. inet_lock held: is the
 * datagram or connection from `peer`:`peer_port` to `local_port` one
 * agent `agent`'s grants cover (security/agents.c, INCOMING)? If not, the
 * refusal is counted on `s` and *note says whether to record it (the 1st,
 * 2nd, 4th, 8th... on the socket: a peer flooding an agent's socket
 * can't flood its log, and the count still grows in the records).
 */
static bool incoming_allowed(struct sock *s, uint32_t agent, uint32_t peer, uint16_t peer_port,
                             bool *note)
{
    *note = false;
    uint8_t protocol = s->type == SOCKET_STREAM ? NET_FW_PROTO_TCP : NET_FW_PROTO_UDP;
    if (agent == 0 ||
        agent_net_incoming_ok(agent, s->fw_adapter, protocol, peer, peer_port, s->local_port))
        return true;
    if (s->agent_refused < UINT32_MAX)
        s->agent_refused++;
    *note = (s->agent_refused & (s->agent_refused - 1)) == 0;     /* a power of two */
    return false;
}

/*
 * SYN REFUSALS' RECORDS (K1071; fresh review r2). A SYN an agent's
 * listener refuses is judged under inet_lock, in whatever thread carries
 * the segment (the inet thread, or a loopback sender), where the agent's
 * record can't be written: it reads the clock, which may take its time.
 * Before, the record waited for the listener's next accept - which a
 * program driven by poll never makes, since refused SYNs make nothing to
 * accept - and then carried the ACCEPTING thread's uid. Now each note goes
 * into this small queue (inet_lock), with the listener's owner (its uid
 * and pid) and the inet thread writes the records (sock_flush_syn_notes).
 * A full queue counts what it drops: the next record's count, the
 * socket's total, still says how many were refused.
 */
#define SYN_NOTES_MAX 16

struct syn_note {
    uint32_t agent, uid, peer, count;
    int64_t  pid;
    uint16_t peer_port, local_port;
};
static struct syn_note syn_notes[SYN_NOTES_MAX];      /* inet_lock */
static size_t syn_notes_head, syn_notes_count;
static uint64_t syn_notes_dropped;

/* K1071: inet_lock held, a SYN or a returning SYN cookie to listener `l`:
 * may it start a connection? Yes unless `l` was made by an agent's program
 * and that agent's grants don't cover the peer; then it is counted, and
 * (the 1st, 2nd, 4th... time) queued for the inet thread to record. */
bool sock_listener_admits(struct sock *l, uint8_t adapter, uint32_t peer, uint16_t peer_port)
{
    if (l->agent == 0 ||
        agent_net_incoming_ok(l->agent, adapter, NET_FW_PROTO_TCP, peer, peer_port,
                              l->local_port))
        return true;
    if (l->agent_refused < UINT32_MAX)
        l->agent_refused++;
    if ((l->agent_refused & (l->agent_refused - 1)) == 0) {      /* a power of two */
        if (syn_notes_count == SYN_NOTES_MAX) {
            syn_notes_dropped++;
        } else {
            syn_notes[(syn_notes_head + syn_notes_count) % SYN_NOTES_MAX] = (struct syn_note){
                .agent = l->agent, .uid = l->uid, .pid = l->pid, .peer = peer,
                .count = l->agent_refused, .peer_port = peer_port,
                .local_port = l->local_port,
            };
            syn_notes_count++;
            ip_kick();                          /* the inet thread records it */
        }
    }
    return false;
}

void sock_flush_syn_notes(void)
{
    for (;;) {
        uint64_t flags = spin_lock_irqsave(&inet_lock);
        if (syn_notes_count == 0) {
            spin_unlock_irqrestore(&inet_lock, flags);
            return;
        }
        struct syn_note n = syn_notes[syn_notes_head];
        syn_notes_head = (syn_notes_head + 1) % SYN_NOTES_MAX;
        syn_notes_count--;
        spin_unlock_irqrestore(&inet_lock, flags);
        agent_net_incoming_refused_for(n.agent, NET_FW_PROTO_TCP, n.peer, n.peer_port,
                                       n.local_port, n.count, n.pid, n.uid);
    }
}

uint64_t sock_syn_notes_dropped(void)
{
    uint64_t flags = spin_lock_irqsave(&inet_lock);
    uint64_t dropped = syn_notes_dropped;
    spin_unlock_irqrestore(&inet_lock, flags);
    return dropped;
}

/* The record of a refusal incoming_allowed asked for (no lock held). */
struct incoming_note {
    bool     due;
    uint32_t peer, count;
    uint16_t peer_port, local_port;
};

static void incoming_note_take(struct sock *s, struct incoming_note *n, uint32_t peer,
                               uint16_t peer_port)
{
    n->due = true;
    n->peer = peer;
    n->peer_port = peer_port;
    n->local_port = s->local_port;
    n->count = s->agent_refused;
}

static void incoming_note_record(struct sock *s, uint32_t agent, struct incoming_note *n)
{
    if (!n->due)
        return;
    n->due = false;
    agent_net_incoming_refused(agent, s->type == SOCKET_STREAM ? NET_FW_PROTO_TCP
                                                               : NET_FW_PROTO_UDP,
                               n->peer, n->peer_port, n->local_port, n->count);
}

int sock_accept(struct sock *s, struct sock **out)
{
    if (s->type != SOCKET_STREAM)
        return -EINVAL;
    uint32_t agent = agent_current();
    struct incoming_note note = { 0 };
    uint64_t deadline = deadline_for(s->recv_timeout);
    uint64_t flags = spin_lock_irqsave(&inet_lock);
    int err;
    for (;;) {
        struct tcp_conn *c = &s->tcp;
        if (c->state != SOCKET_STATE_LISTEN) {
            err = -EINVAL;
            break;
        }
        struct list_node *node = list_pop_front(&c->ready);
        if (node != NULL) {
            struct sock *child = list_entry(node, struct sock, tcp.child_node);
            c->ready_count--;
            child->tcp.parent = NULL;
            child->tcp.t_accept = 0;
            /* An agent's program accepts only peers its grants cover
             * (K889); another is reset, never seen, and the next one is
             * looked at. */
            bool record_it;
            if (!incoming_allowed(s, agent, child->remote_address, child->remote_port,
                                  &record_it)) {
                if (record_it)
                    incoming_note_take(s, &note, child->remote_address, child->remote_port);
                tcp_abort(child, 0);
                if (note.due) {
                    spin_unlock_irqrestore(&inet_lock, flags);
                    incoming_note_record(s, agent, &note);
                    flags = spin_lock_irqsave(&inet_lock);
                }
                continue;
            }
            /* Now it is the account's, and gets its full buffers. */
            /* (K1061: with the buffers it already has, against the
             * account's memory share.) */
            if (!user_charge(child->uid, child->charged)) {
                tcp_abort(child, 0);
                err = -ENOBUFS;
                break;
            }
            child->uid_charged = true;
            sock_grow_buffers(child);
            tcp_send_window_update(child);
            struct process *p = process_current();
            child->pid = p != NULL ? p->pid : 0;
            kobject_get(&child->object);        /* the caller's */
            *out = child;
            err = 0;
            break;
        }
        if ((err = sock_wait(s, deadline)) < 0)
            break;
    }
    spin_unlock_irqrestore(&inet_lock, flags);
    return err;
}

static int connect_udp(struct sock *s, uint32_t address, uint16_t port)
{
    uint32_t source, mtu, adapter;
    int err = ip_route_on(address, &source, &mtu, &adapter);
    if (err < 0)
        return err;
    if (!s->bound && (err = bind_locked(s, 0, 0)) < 0)
        return err;
    s->remote_address = address;
    s->remote_port = port;
    s->connected = true;
    s->error = 0;
    s->fw_adapter = (uint8_t)adapter;           /* K422: its profile's adapter */
    return 0;
}

static int connect_tcp_start(struct sock *s, uint32_t address, uint16_t port)
{
    struct tcp_conn *c = &s->tcp;
    /* (A simultaneous open half done is still this connect: K1071.) */
    if (c->state == SOCKET_STATE_SYN_SENT || c->state == SOCKET_STATE_SYN_RECEIVED)
        return -EALREADY;
    if (c->state == SOCKET_STATE_LISTEN)
        return -EINVAL;
    if (c->state != SOCKET_STATE_CLOSED || s->remote_port != 0)
        return -EISCONN;
    uint32_t source, mtu, adapter;
    int err = ip_route_on(address, &source, &mtu, &adapter);
    if (err < 0)
        return err;
    if (s->bound && s->local_address != 0)
        source = s->local_address;
    if (!s->bound) {
        if ((err = bind_locked(s, 0, 0)) < 0)
            return err;
    }
    if (tuple_taken(s, source, s->local_port, address, port))
        return -EADDRINUSE;
    if ((err = sock_alloc_buffers(s)) < 0)
        return err;
    s->local_address = source;
    s->remote_address = address;
    s->remote_port = port;
    s->mtu = mtu;
    s->error = 0;
    s->fw_adapter = (uint8_t)adapter;           /* K422: its profile's adapter */
    if ((err = tcp_connect(s)) < 0) {
        /* (Only without the ISN key, which a test can take away between
         * tcp_secrets_prepare and here.) As if never asked: the socket
         * can try again. */
        s->remote_address = 0;
        s->remote_port = 0;
        sock_free_buffers(s);
    }
    return err;
}

/* For the tests only (sock_test_connect_hook): run between the connect's
 * firewall check and the connection's start, where a change of the rules
 * would otherwise race it. NULL: nothing. */
static void (*connect_checked_hook)(void);

void sock_test_connect_hook(void (*hook)(void))
{
    __atomic_store_n(&connect_checked_hook, hook, __ATOMIC_RELEASE);
}

int sock_connect(struct sock *s, uint32_t address, uint16_t port)
{
    if (address == 0 || port == 0 || address == IPV4_BROADCAST || (address >> 28) >= 0xE)
        return -EINVAL;
    /* THE FIREWALL, what goes out (firewall.h; G7b): checked once per
     * connection, here, never per packet. -EACCES: a block rule, or the
     * app's outgoing rules, refused it (audited). The rules' change
     * count first: a change between this check and the socket being
     * seen by the change scans (out_by, below) is caught there. */
    uint64_t rules_seen = firewall_generation();
    int refused = firewall_outgoing(s->type == SOCKET_STREAM ? FIREWALL_TCP : FIREWALL_UDP,
                                    address, port, true);
    if (refused < 0)
        return refused;
    void (*hook)(void) = __atomic_load_n(&connect_checked_hook, __ATOMIC_ACQUIRE);
    if (hook != NULL)
        hook();
    /* Who the check was for (K420: an app's list changing later judges
     * the connection again; an agent's is judged by its own rules). */
    uint32_t agent_id = agent_current();
    uint8_t out_by = agent_id != 0 ? SOCK_OUT_AGENT : SOCK_OUT_PROGRAM;
    /* K430: and which agent - by the name root's rules use, looked up
     * before inet_lock (the registry's lock is not taken under it). One
     * removed meanwhile has none (""): no rule is about it. */
    char agent_name[NET_FW_APP_NAME_MAX] = "";
    if (agent_id != 0 && !agent_name_of(agent_id, agent_name))
        agent_name[0] = '\0';
    /* TCP: the ISN key, from a READY generator - up to a second's wait,
     * once, before the lock (tcp_out.c). Non-blocking sockets wait too:
     * the wait can only come in the first moments after boot, and
     * -EAGAIN then says "try again" as everywhere else. */
    if (s->type == SOCKET_STREAM) {
        int prepared = tcp_secrets_prepare();
        if (prepared < 0)
            return prepared;
    }
    uint64_t flags = spin_lock_irqsave(&inet_lock);
    int err;
    if (s->user_closed) {
        err = -EBADF;
    } else if (s->type == SOCKET_DATAGRAM) {
        err = connect_udp(s, address, port);
    } else if ((err = connect_tcp_start(s, address, port)) == 0) {
        s->out_by = out_by;
        strlcpy(s->out_agent, agent_name, sizeof s->out_agent);
        /* K420 review: the rules changed since the check above. A change
         * from now on finds this socket (out_by is set, under inet_lock)
         * and ends it if its list refuses it; one before now did not, so
         * judge it again here, as the scan would (no second audit: the
         * scan doesn't audit either). fw_lock is a leaf under inet_lock,
         * as in the scans. An agent's is judged by the block rules alone
         * (K430: what end_blocked_connections would end; its grants and
         * allow rules are its own rules' business, as there). */
        bool raced = firewall_generation() != rules_seen && !ip_is_local(address);
        if (raced && (out_by == SOCK_OUT_PROGRAM
                          ? !firewall_outgoing_still_allowed(s->fw_adapter, FIREWALL_TCP,
                                                             address, port)
                          : firewall_agent_blocked(s->fw_adapter, agent_name, FIREWALL_TCP,
                                                   address, port))) {
            tcp_abort(s, -EACCES);
            take_error(s);
            err = -EACCES;
        } else if (s->nonblock) {
            err = -EINPROGRESS;
        } else {
            uint64_t deadline = deadline_for(s->send_timeout);
            /* Until the handshake is really over (K1071): a simultaneous
             * open (both sides sent a SYN, tcp.c) passes through
             * SYN_RECEIVED, where the peer has not yet acknowledged our
             * SYN - success there would hand the program a connection
             * that may still be refused or time out, and its first send
             * would wait anyway. RFC 9293 3.5: ESTABLISHED only once the
             * ACK of our SYN came. */
            while (s->tcp.state == SOCKET_STATE_SYN_SENT ||
                   s->tcp.state == SOCKET_STATE_SYN_RECEIVED) {
                if ((err = sock_wait(s, deadline)) < 0)
                    break;
            }
            if (err == -EAGAIN) {
                tcp_abort(s, -ETIMEDOUT);       /* gave up waiting */
                take_error(s);
                err = -ETIMEDOUT;
            } else if (err == 0 && s->tcp.state == SOCKET_STATE_CLOSED) {
                err = take_error(s);
                if (err == 0)
                    err = -ECONNREFUSED;
            }
        }
    }
    spin_unlock_irqrestore(&inet_lock, flags);
    return err;
}

static bool can_send(uint32_t state)
{
    return state == SOCKET_STATE_ESTABLISHED || state == SOCKET_STATE_CLOSE_WAIT;
}

static long send_tcp(struct sock *s, const uint8_t *data, size_t size, bool dontwait)
{
    struct tcp_conn *c = &s->tcp;
    uint64_t deadline = dontwait ? 0 : deadline_for(s->send_timeout);
    size_t done = 0;
    long err = 0;
    while (done < size) {
        if (s->error != 0 && c->state == SOCKET_STATE_CLOSED) {
            /* After a partial write the count is the answer, and the
             * error stays for the next call - else the program would
             * never learn why its connection ended (it would only see
             * -EPIPE next). Found by the G7 stress tests. */
            if (done == 0)
                err = take_error(s);
            break;
        }
        if (c->state == SOCKET_STATE_SYN_SENT || c->state == SOCKET_STATE_SYN_RECEIVED) {
            if ((err = sock_wait(s, deadline)) < 0)
                break;
            continue;
        }
        if (!can_send(c->state) || s->shut_write || c->fin_queued) {
            err = c->state == SOCKET_STATE_CLOSED && s->remote_port == 0 ? -ENOTCONN : -EPIPE;
            break;
        }
        uint32_t room = c->sbuf_size - c->sbuf_len;
        if (room == 0) {
            tcp_output(s);
            if ((err = sock_wait(s, deadline)) < 0)
                break;
            continue;
        }
        uint32_t n = size - done < room ? (uint32_t)(size - done) : room;
        uint32_t at = (c->sbuf_head + c->sbuf_len) % c->sbuf_size;
        uint32_t first = c->sbuf_size - at < n ? c->sbuf_size - at : n;
        memcpy(c->sbuf + at, data + done, first);
        memcpy(c->sbuf, data + done + first, n - first);
        c->sbuf_len += n;
        done += n;
        s->bytes_sent += n;
        netlog_count_out(s, n, s->remote_address);      /* G7b: per app (netlog.h) */
        tcp_output(s);
    }
    return done > 0 ? (long)done : err;
}

/* A send on a stream; `dontwait`: this call never waits (SOCKET_CALL_
 * DONTWAIT, audit 14) - deadline 0 makes sock_wait answer -EAGAIN, the
 * socket's own mode untouched. */
static long send_stream(struct sock *s, const void *data, size_t size, bool dontwait)
{
    if (size == 0)
        return 0;
    uint64_t flags = spin_lock_irqsave(&inet_lock);
    long result = send_tcp(s, data, size, dontwait);
    spin_unlock_irqrestore(&inet_lock, flags);
    return result;
}

long sock_send(struct sock *s, const void *data, size_t size)
{
    if (s->type == SOCKET_DATAGRAM)
        return sock_sendto(s, data, size, 0, 0);
    return send_stream(s, data, size, false);
}

static long sendto_call(struct sock *s, const void *data, size_t size, uint32_t address,
                        uint16_t port, bool dontwait);

long sock_sendto(struct sock *s, const void *data, size_t size, uint32_t address, uint16_t port)
{
    return sendto_call(s, data, size, address, port, false);
}

/* (A datagram is never waited for: udp_send queues it or refuses it, so
 * `dontwait` matters only on a stream.) */
static long sendto_call(struct sock *s, const void *data, size_t size, uint32_t address,
                        uint16_t port, bool dontwait)
{
    if (s->type == SOCKET_STREAM)
        return address == 0 ? send_stream(s, data, size, dontwait) : -EISCONN;
    /* THE FIREWALL, what goes out (firewall.h; G7b), before the lock (a
     * refusal is audited): a datagram to an address given with it is a
     * new conversation, checked in full; on a connected socket (checked
     * at its connect) only a block rule added since can stop it - one
     * load while there are none. The peer is read without the lock: a
     * connect racing this send was itself checked. */
    uint32_t peer = address != 0 ? address
                  : __atomic_load_n(&s->remote_address, __ATOMIC_RELAXED);
    uint16_t peer_port = address != 0 ? port
                       : __atomic_load_n(&s->remote_port, __ATOMIC_RELAXED);
    int refused = peer != 0 ? firewall_outgoing(FIREWALL_UDP, peer, peer_port, address != 0)
                            : 0;                /* (not connected: said below) */
    if (refused < 0)
        return refused;
    uint64_t flags = spin_lock_irqsave(&inet_lock);
    long result;
    if (s->shut_write) {
        result = -EPIPE;
    } else if (address == 0) {
        if (!s->connected)
            result = -ENOTCONN;
        else if (s->error != 0)
            result = take_error(s);
        else
            result = udp_send(s, data, size, s->remote_address, s->remote_port);
    } else if (port == 0 || address == IPV4_BROADCAST || (address >> 28) >= 0xE) {
        result = address == IPV4_BROADCAST ? -EACCES : -EINVAL;
    } else if (!s->bound && (result = bind_locked(s, 0, 0)) < 0) {
        /* result holds the error */
    } else {
        result = udp_send(s, data, size, address, port);
    }
    spin_unlock_irqrestore(&inet_lock, flags);
    return result;
}

static long recv_tcp(struct sock *s, uint8_t *buffer, size_t size, bool dontwait)
{
    struct tcp_conn *c = &s->tcp;
    uint64_t deadline = dontwait ? 0 : deadline_for(s->recv_timeout);
    for (;;) {
        if (c->state == SOCKET_STATE_LISTEN ||
            (c->state == SOCKET_STATE_CLOSED && s->remote_port == 0))
            return -ENOTCONN;
        if (c->rbuf_len > 0 && !s->shut_read) {
            uint32_t n = size < c->rbuf_len ? (uint32_t)size : c->rbuf_len;
            uint32_t first = c->rbuf_size - c->rbuf_head < n ? c->rbuf_size - c->rbuf_head : n;
            memcpy(buffer, c->rbuf + c->rbuf_head, first);
            memcpy(buffer + first, c->rbuf, n - first);
            c->rbuf_head = (c->rbuf_head + n) % c->rbuf_size;
            c->rbuf_len -= n;
            tcp_send_window_update(s);
            return n;
        }
        if (s->error != 0)
            return take_error(s);
        if (c->fin_received || s->shut_read || c->state == SOCKET_STATE_CLOSED)
            return 0;                           /* the end of the stream */
        int err = sock_wait(s, deadline);
        if (err < 0)
            return err;
    }
}

/* inet_lock held, and dropped and taken again only to record a refusal
 * (`*flags`: the saved interrupt state). An agent's program (`agent`)
 * gets only datagrams from peers its grants cover (K889); the others are
 * dropped unseen. */
static long recv_udp(struct sock *s, uint8_t *buffer, size_t size, uint32_t *address,
                     uint16_t *port, size_t *whole, uint32_t agent, uint64_t *flags,
                     bool dontwait)
{
    uint64_t deadline = dontwait ? 0 : deadline_for(s->recv_timeout);
    struct incoming_note note = { 0 };
    for (;;) {
        struct list_node *node = list_pop_front(&s->udp_queue);
        if (node != NULL) {
            struct udp_datagram *d = list_entry(node, struct udp_datagram, node);
            bool record_it;
            if (!incoming_allowed(s, agent, d->source, d->port, &record_it)) {
                if (record_it)
                    incoming_note_take(s, &note, d->source, d->port);
                udp_datagram_free(s, d);
                if (note.due) {
                    spin_unlock_irqrestore(&inet_lock, *flags);
                    incoming_note_record(s, agent, &note);
                    *flags = spin_lock_irqsave(&inet_lock);
                }
                continue;
            }
            size_t n = size < d->length ? size : d->length;
            memcpy(buffer, d->data, n);
            if (address != NULL)
                *address = d->source;
            if (port != NULL)
                *port = d->port;
            if (whole != NULL)
                *whole = d->length;
            udp_datagram_free(s, d);
            return (long)n;
        }
        if (s->error != 0)
            return take_error(s);
        if (s->shut_read)
            return 0;
        int err = sock_wait(s, deadline);
        if (err < 0)
            return err;
    }
}

static long recvfrom_call(struct sock *s, void *buffer, size_t size, uint32_t *address,
                          uint16_t *port, bool dontwait);

long sock_recvfrom(struct sock *s, void *buffer, size_t size, uint32_t *address, uint16_t *port)
{
    return recvfrom_call(s, buffer, size, address, port, false);
}

static long recvfrom_call(struct sock *s, void *buffer, size_t size, uint32_t *address,
                          uint16_t *port, bool dontwait)
{
    uint32_t agent = s->type == SOCKET_DATAGRAM ? agent_current() : 0;
    uint64_t flags = spin_lock_irqsave(&inet_lock);
    long result;
    if (s->type == SOCKET_DATAGRAM) {
        result = recv_udp(s, buffer, size, address, port, NULL, agent, &flags, dontwait);
    } else {
        result = size == 0 ? 0 : recv_tcp(s, buffer, size, dontwait);
        if (result >= 0 && address != NULL) {
            *address = s->remote_address;
            *port = s->remote_port;
        }
    }
    spin_unlock_irqrestore(&inet_lock, flags);
    return result;
}

long sock_recv(struct sock *s, void *buffer, size_t size)
{
    return sock_recvfrom(s, buffer, size, NULL, NULL);
}

int sock_shutdown(struct sock *s, uint32_t how)
{
    if (how < SOCKET_SHUT_READ || how > SOCKET_SHUT_BOTH)
        return -EINVAL;
    uint64_t flags = spin_lock_irqsave(&inet_lock);
    int err = 0;
    if (s->type == SOCKET_STREAM && !can_send(s->tcp.state) &&
        s->tcp.state != SOCKET_STATE_FIN_WAIT_1 && s->tcp.state != SOCKET_STATE_FIN_WAIT_2 &&
        s->tcp.state != SOCKET_STATE_CLOSING && s->tcp.state != SOCKET_STATE_LAST_ACK &&
        s->tcp.state != SOCKET_STATE_TIME_WAIT) {
        err = -ENOTCONN;
    } else {
        if (how & SOCKET_SHUT_READ)
            s->shut_read = true;
        if (how & SOCKET_SHUT_WRITE) {
            s->shut_write = true;
            if (s->type == SOCKET_STREAM)
                tcp_shutdown_write(s);
        }
        sock_wake(s);
    }
    spin_unlock_irqrestore(&inet_lock, flags);
    return err;
}

static uint32_t clamp_buffer(uint64_t value)
{
    if (value < SOCKET_BUFFER_MIN)
        return SOCKET_BUFFER_MIN;
    return value > SOCKET_BUFFER_MAX ? SOCKET_BUFFER_MAX : (uint32_t)value;
}

int sock_setopt(struct sock *s, uint32_t option, uint64_t value)
{
    uint64_t flags = spin_lock_irqsave(&inet_lock);
    int err = 0;
    bool on = value != 0;
    switch (option) {
    case SOCKET_OPT_NONBLOCK:  s->nonblock = on; break;
    case SOCKET_OPT_REUSEADDR: s->reuseaddr = on; break;
    case SOCKET_OPT_RECV_TIMEOUT: s->recv_timeout = value; break;
    case SOCKET_OPT_SEND_TIMEOUT: s->send_timeout = value; break;
    case SOCKET_OPT_NODELAY:
        s->nodelay = on;
        if (on && s->type == SOCKET_STREAM)
            tcp_output(s);                      /* what Nagle held back goes now */
        break;
    case SOCKET_OPT_KEEPALIVE:
        if (s->type != SOCKET_STREAM) {
            err = -EINVAL;
            break;
        }
        s->keepalive = on;
        s->tcp.t_keep = 0;
        if (on && s->tcp.state == SOCKET_STATE_ESTABLISHED)
            tcp_set_timer(s, &s->tcp.t_keep, tcp_keepalive_idle_ms);
        break;
    case SOCKET_OPT_RECV_BUFFER:
    case SOCKET_OPT_SEND_BUFFER:
        /* Fixed once a connection has its buffers. */
        if (s->type == SOCKET_STREAM && s->tcp.sbuf != NULL) {
            err = -EISCONN;
            break;
        }
        if (option == SOCKET_OPT_RECV_BUFFER)
            s->rcvbuf_size = clamp_buffer(value);
        else
            s->sndbuf_size = clamp_buffer(value);
        break;
    default:
        err = -EINVAL;
    }
    spin_unlock_irqrestore(&inet_lock, flags);
    return err;
}

static uint32_t socket_state(const struct sock *s)
{
    if (s->type == SOCKET_STREAM)
        return s->tcp.state;
    return s->connected ? SOCKET_STATE_CONNECTED
         : s->bound ? SOCKET_STATE_BOUND : SOCKET_STATE_CLOSED;
}

int64_t sock_getopt(struct sock *s, uint32_t option)
{
    uint64_t flags = spin_lock_irqsave(&inet_lock);
    int64_t value;
    switch (option) {
    case SOCKET_OPT_NONBLOCK:     value = s->nonblock; break;
    case SOCKET_OPT_NODELAY:      value = s->nodelay; break;
    case SOCKET_OPT_REUSEADDR:    value = s->reuseaddr; break;
    case SOCKET_OPT_KEEPALIVE:    value = s->keepalive; break;
    case SOCKET_OPT_RECV_TIMEOUT: value = (int64_t)s->recv_timeout; break;
    case SOCKET_OPT_SEND_TIMEOUT: value = (int64_t)s->send_timeout; break;
    case SOCKET_OPT_RECV_BUFFER:  value = s->rcvbuf_size; break;
    case SOCKET_OPT_SEND_BUFFER:  value = s->sndbuf_size; break;
    case SOCKET_OPT_ERROR:        value = -take_error(s); break;
    case SOCKET_OPT_TYPE:         value = s->type; break;
    case SOCKET_OPT_STATE:        value = socket_state(s); break;
    case SOCKET_OPT_FIREWALL:
        /* A server asks after bind/listen, to tell its user when nobody on
         * the network could reach it (firewall.h). */
        value = !s->bound ? -ENOTCONN
              : firewall_check(s->type == SOCKET_STREAM ? FIREWALL_TCP : FIREWALL_UDP,
                               s->local_port, s->log.app);     /* this socket's app (K423) */
        break;
    case SOCKET_OPT_FIREWALL_DROPS: value = s->firewall_drops; break;
    default:                      value = -EINVAL; break;
    }
    spin_unlock_irqrestore(&inet_lock, flags);
    return value;
}

/* What SYS_HANDLE_WAIT sees (inet_lock held). */
uint32_t sock_poll(struct sock *s)
{
    uint32_t ready = 0;
    if (s->type == SOCKET_DATAGRAM) {
        if (!list_empty(&s->udp_queue) || s->error != 0 || s->shut_read)
            ready |= HANDLE_READABLE;
        if (s->bound || s->connected)
            ready |= HANDLE_WRITABLE;
        return ready;
    }
    struct tcp_conn *c = &s->tcp;
    if (c->state == SOCKET_STATE_LISTEN)
        return c->ready_count > 0 ? HANDLE_READABLE : 0;
    bool was_connected = s->remote_port != 0;
    if (!was_connected)
        return 0;                               /* nothing to wait for yet */
    if (c->rbuf_len > 0 || c->fin_received || s->error != 0 || s->shut_read ||
        c->state == SOCKET_STATE_CLOSED)
        ready |= HANDLE_READABLE;
    if ((can_send(c->state) && !s->shut_write && c->sbuf_len < c->sbuf_size) ||
        s->error != 0 || c->state == SOCKET_STATE_CLOSED)
        ready |= HANDLE_WRITABLE;
    if (c->state == SOCKET_STATE_CLOSED || c->state == SOCKET_STATE_TIME_WAIT)
        ready |= HANDLE_HUNG_UP;
    return ready;
}

void sock_info(struct sock *s, struct socket_info *out)
{
    memset(out, 0, sizeof *out);
    out->type = s->type;
    out->state = socket_state(s);
    out->local = (struct socket_address){ s->local_address, s->local_port, 0 };
    out->remote = (struct socket_address){ s->remote_address, s->remote_port, 0 };
    out->pid = s->pid;
    out->uid = s->uid;
    out->flags = s->user_closed ? SOCKET_INFO_ORPHAN : 0;
    out->bytes_received = s->bytes_received;
    out->bytes_sent = s->bytes_sent;
    if (s->type == SOCKET_STREAM) {
        out->receive_queue = s->tcp.rbuf_len;
        out->send_queue = s->tcp.sbuf_len;
        out->retransmits = s->tcp.retransmits;
        out->rtt_ms = s->tcp.srtt8 / 8;
        out->cwnd = s->tcp.cwnd;
    } else {
        out->receive_queue = s->udp_queued;
    }
}

/* ------------------------------------------------------ SYS_SOCKET (70) -- */

/* The socket behind handle `h`, with a reference. */
static int get_sock(uint64_t h, struct sock **out)
{
    if (h > INT32_MAX)
        return -EBADF;
    struct handle_table *handles = &process_current()->handles;
    struct kobject *object;
    int err = handle_get(handles, (int)h, KOBJECT_SOCKET, 0, &object, NULL);
    if (err == 0) {
        *out = to_sock(object);
        return 0;
    }
    if (handle_get(handles, (int)h, KOBJECT_ANY, 0, &object, NULL) == 0) {
        kobject_put(object);
        return -ENOTSOCK;
    }
    return err;
}

static int read_address(uint64_t user, uint32_t *address, uint16_t *port)
{
    struct socket_address a;
    if (copy_from_user(&a, (const void *)user, sizeof a) < 0)
        return -EFAULT;
    if (a.reserved != 0)
        return -EINVAL;
    *address = a.address;
    *port = a.port;
    return 0;
}

static int write_address(uint64_t user, uint32_t address, uint16_t port)
{
    struct socket_address a = { address, port, 0 };
    return copy_to_user((void *)user, &a, sizeof a) < 0 ? -EFAULT : 0;
}

static int64_t install(struct sock *s)
{
    int h = handle_install(&process_current()->handles, &s->object, RIGHT_READ | RIGHT_WRITE);
    if (h >= 0)
        netlog_socket_owned(s);         /* G7: the connection log (netlog.h) */
    return h;
}

static int64_t sys_create(uint64_t type, uint64_t flags)
{
    if (type > UINT32_MAX || (flags & ~(uint64_t)SOCKET_NONBLOCK) != 0)
        return -EINVAL;
    struct sock *s;
    int err = sock_create((uint32_t)type, &s);
    if (err < 0)
        return err;
    s->nonblock = flags & SOCKET_NONBLOCK;
    int64_t h = install(s);
    kobject_put(&s->object);                    /* the handle holds it now */
    return h;
}

/* The tests' window between accept's check and the handle's install
 * (agents_reach_test.c): called with agent_map_lock held. */
static void (*agent_accept_hook)(void);

void sock_test_agent_accept_hook(void (*hook)(void))
{
    __atomic_store_n(&agent_accept_hook, hook, __ATOMIC_RELEASE);
}

/* For the test runner (src/test/ktest_knobs.c): switched off after every
 * test; true if it was still on. */
bool sock_test_agent_accept_hook_disarm(void)
{
    return __atomic_exchange_n(&agent_accept_hook, NULL, __ATOMIC_ACQ_REL) != NULL;
}

/* A connection sock_accept handed out that never reaches the program
 * (no handle slot, or an agent's grant taken back meanwhile): reset, not
 * closed (K1071). The peer must learn its connection was refused - a FIN
 * would tell it the program read nothing and said goodbye, and it might
 * go on writing into a connection nobody will ever read (RFC 9293 3.10.4:
 * ABORT, not CLOSE, for a connection whose user is gone). Drops the
 * caller's reference. */
static void reset_unaccepted(struct sock *child)
{
    uint64_t flags = spin_lock_irqsave(&inet_lock);
    child->user_closed = true;                  /* (buffers freed with it) */
    child->pid = 0;
    tcp_abort(child, 0);
    spin_unlock_irqrestore(&inet_lock, flags);
    kobject_put(&child->object);
}

static int64_t sys_accept(struct sock *s, uint64_t peer)
{
    /* Prove `peer` writable first: a connection must not be taken and
     * then lost for a bad pointer. */
    if (peer != 0 && write_address(peer, 0, 0) < 0)
        return -EFAULT;
    /* An agent's program (K889 review): sock_accept checked the peer
     * against its grants under inet_lock; a grant taken back between
     * that check and the install would leave it a live connection the
     * revocation's closing never saw (recv_tcp checks nothing). So, as
     * FILE_OPEN does: the agent's revocation count before, and the
     * install under agent_map_lock - the closing scans the table under
     * it - with the peer looked at again if a grant went meanwhile. */
    struct process *me = process_current();
    uint32_t agent = agent_current();
    uint64_t revocations = agent != 0 ? agent_revocations(agent) : 0;
    struct sock *child;
    int err = sock_accept(s, &child);
    if (err < 0)
        return err;
    if (agent != 0) {
        mutex_lock(&me->agent_map_lock);
        void (*hook)(void) = __atomic_load_n(&agent_accept_hook, __ATOMIC_ACQUIRE);
        if (hook != NULL)
            hook();                     /* the tests' window: checked, not installed */
        if (agent_revocations(agent) != revocations &&
            !agent_net_incoming_ok(agent, child->fw_adapter, NET_FW_PROTO_TCP,
                                   child->remote_address, child->remote_port,
                                   child->local_port)) {
            mutex_unlock(&me->agent_map_lock);
            agent_net_incoming_refused(agent, NET_FW_PROTO_TCP, child->remote_address,
                                       child->remote_port, child->local_port, 1);
            reset_unaccepted(child);            /* never seen (its reference) */
            return -EACCES;
        }
    }
    int64_t h = install(child);
    if (agent != 0)
        mutex_unlock(&me->agent_map_lock);
    if (h < 0) {
        reset_unaccepted(child);                /* no room: reset it (K1071) */
        return h;
    }
    if (peer != 0)
        write_address(peer, child->remote_address, child->remote_port);
    kobject_put(&child->object);
    return h;
}

/* send / sendto: user memory a piece at a time, through a kernel buffer. */
static int64_t sys_send(struct sock *s, uint64_t data, uint64_t size, uint32_t address,
                        uint16_t port, bool dontwait)
{
    if (!user_range_ok(data, size))
        return -EFAULT;
    if (s->type == SOCKET_DATAGRAM && size > IP_DATAGRAM_MAX)
        return -EMSGSIZE;
    size_t chunk = size < COPY_CHUNK ? (size_t)size : COPY_CHUNK;
    uint8_t *bounce = kmalloc(chunk > 0 ? chunk : 1);
    if (bounce == NULL)
        return -ENOMEM;
    uint64_t done = 0;
    int64_t result = 0;
    do {
        size_t n = size - done < chunk ? (size_t)(size - done) : chunk;
        if ((result = netlog_may_send(s, address)) < 0)    /* G7b: its app's cap (netlog.h) */
            break;
        if (copy_from_user(bounce, (const void *)(data + done), n) < 0) {
            result = -EFAULT;
            break;
        }
        long sent = sendto_call(s, bounce, n, address, port, dontwait);
        if (sent < 0) {
            result = sent;
            break;
        }
        done += (uint64_t)sent;
        if ((size_t)sent < n || s->type == SOCKET_DATAGRAM)
            break;                              /* partial: timeout, non-blocking */
    } while (done < size);
    kfree(bounce);
    return done > 0 ? (int64_t)done : result;
}

/* Can the program's buffer really be written? Checked before data is
 * taken from the socket, so it is not then lost for a bad pointer (a
 * read-only or unmapped page). Each page gets an atomic write that changes
 * nothing (K1071: it read each byte and wrote it back, which undid a write
 * another thread of the program made in between). */
static bool buffer_writable(uint64_t buffer, size_t size)
{
    return user_fault_in_writable((void *)buffer, size) == 0;
}

static int64_t sys_recv(struct sock *s, uint64_t buffer, uint64_t size, uint64_t from,
                        bool dontwait)
{
    if (!user_range_ok(buffer, size))
        return -EFAULT;
    if (from != 0 && write_address(from, 0, 0) < 0)
        return -EFAULT;
    size_t n = size < COPY_CHUNK ? (size_t)size : COPY_CHUNK;
    if (s->type == SOCKET_DATAGRAM && size > IP_DATAGRAM_MAX)
        n = IP_DATAGRAM_MAX;
    if (!buffer_writable(buffer, n))
        return -EFAULT;
    uint8_t *bounce = kmalloc(n > 0 ? n : 1);
    if (bounce == NULL)
        return -ENOMEM;
    uint32_t address = 0;
    uint16_t port = 0;
    long got = recvfrom_call(s, bounce, n, &address, &port, dontwait);
    int64_t result = got;
    if (got > 0 && copy_to_user((void *)buffer, bounce, (size_t)got) < 0)
        result = -EFAULT;
    if (got >= 0 && from != 0 && write_address(from, address, port) < 0)
        result = -EFAULT;
    kfree(bounce);
    return result;
}

static long recv_datagram_call(struct sock *s, void *buffer, size_t size, uint32_t *address,
                               uint16_t *port, size_t *whole, bool dontwait)
{
    if (s->type != SOCKET_DATAGRAM)
        return -EINVAL;
    uint32_t agent = agent_current();
    uint64_t flags = spin_lock_irqsave(&inet_lock);
    long result = recv_udp(s, buffer, size, address, port, whole, agent, &flags, dontwait);
    spin_unlock_irqrestore(&inet_lock, flags);
    return result;
}

long sock_recv_datagram(struct sock *s, void *buffer, size_t size, uint32_t *address,
                        uint16_t *port, size_t *whole)
{
    return recv_datagram_call(s, buffer, size, address, port, whole, false);
}

static int64_t sys_recv_datagram(struct sock *s, uint64_t buffer, uint64_t size, uint64_t info,
                                 bool dontwait)
{
    if (s->type != SOCKET_DATAGRAM)
        return -EINVAL;
    if (!user_range_ok(buffer, size) || !user_range_ok(info, sizeof(struct socket_datagram)))
        return -EFAULT;
    size_t n = size < IP_DATAGRAM_MAX ? (size_t)size : IP_DATAGRAM_MAX;
    if (!buffer_writable(buffer, n))
        return -EFAULT;
    uint8_t *bounce = kmalloc(n > 0 ? n : 1);
    if (bounce == NULL)
        return -ENOMEM;
    uint32_t address = 0;
    uint16_t port = 0;
    size_t whole = 0;
    long got = recv_datagram_call(s, bounce, n, &address, &port, &whole, dontwait);
    int64_t result = got;
    if (got > 0 && copy_to_user((void *)buffer, bounce, (size_t)got) < 0)
        result = -EFAULT;
    if (got >= 0) {
        struct socket_datagram d = { 0 };
        d.from.address = address;
        d.from.port = port;
        d.length = whole > UINT32_MAX ? UINT32_MAX : (uint32_t)whole;
        d.flags = whole > (size_t)got ? SOCKET_DATAGRAM_TRUNCATED : 0;
        if (copy_to_user((void *)info, &d, sizeof d) < 0)
            result = -EFAULT;
    }
    kfree(bounce);
    return result;
}

/* SOCKET_LIST's rule (K410), the connection log's (netlog_collect): root
 * sees every account's sockets, anyone else only those its own account
 * made - which other programs talk to whom is not another account's
 * business. (An agent never gets here: SOCKET_LIST is outside an agent's
 * calls, as NET_CONN_LOG is; security/agents.c.) */
size_t sock_list_visible(struct socket_info *out, size_t max)
{
    struct cred me = cred_current();
    bool root = cred_is_root(&me);
    size_t count = 0;
    uint64_t flags = spin_lock_irqsave(&inet_lock);
    list_for_each(node, &sock_table) {
        struct sock *s = list_entry(node, struct sock, node);
        if (!root && s->uid != me.uid)
            continue;
        if (count < max)
            sock_info(s, &out[count]);
        count++;
    }
    /* K1059: connections in TIME_WAIT kept as records are listed too,
     * for whose they were (no program: "-" in netstat, as before). */
    count += tcp_tw_list(count < max ? out + count : NULL, count < max ? max - count : 0, root,
                         me.uid);
    spin_unlock_irqrestore(&inet_lock, flags);
    return count;
}

static int64_t sys_list(uint64_t out, uint64_t max)
{
    if (max > SOCKETS_MAX + TCP_TIME_WAIT_MAX)
        max = SOCKETS_MAX + TCP_TIME_WAIT_MAX;     /* (K1059: the records too) */
    if (max > 0 && !user_range_ok(out, max * sizeof(struct socket_info)))
        return -EFAULT;
    struct socket_info *infos = max > 0 ? kmalloc(max * sizeof *infos) : NULL;
    if (max > 0 && infos == NULL)
        return -ENOMEM;
    size_t count = sock_list_visible(infos, (size_t)max);
    int64_t result = (int64_t)count;
    size_t written = count < max ? count : (size_t)max;
    if (written > 0 && copy_to_user((void *)out, infos, written * sizeof *infos) < 0)
        result = -EFAULT;
    kfree(infos);
    return result;
}

#define SOCKET_RANDOM_WAIT_MS 1000

static int64_t sys_random(uint64_t out, uint64_t size)
{
    if (size > SOCKET_RANDOM_MAX)
        return -EINVAL;
    uint8_t bytes[SOCKET_RANDOM_MAX];
    /* A promise of unpredictable bytes (abi/socket.h): only from a seeded
     * generator - waiting up to a second for it, else -EAGAIN. */
    int err = random_bytes_secure(bytes, size, SOCKET_RANDOM_WAIT_MS);
    if (err < 0)
        return err;
    err = copy_to_user((void *)out, bytes, size) < 0 ? -EFAULT : 0;
    secure_zero(bytes, size);
    return err;
}

/* K14: the caller's network byte counts (proc/process.h). */
static int64_t counted(unsigned kind, int64_t result)
{
    process_count_io(kind, result);
    return result;
}

/* One operation on a socket the caller holds. */
static int64_t socket_op(struct sock *s, uint64_t op, uint64_t a2, uint64_t a3, uint64_t a4,
                         bool dontwait)
{
    uint32_t address;
    uint16_t port;
    int err;
    switch (op) {
    case SOCKET_BIND:
        if ((err = read_address(a2, &address, &port)) < 0)
            return err;
        return sock_bind(s, address, port);
    case SOCKET_LISTEN:
        return sock_listen(s, a2 > SOCKET_BACKLOG_MAX ? SOCKET_BACKLOG_MAX : (uint32_t)a2);
    case SOCKET_ACCEPT:
        return sys_accept(s, a2);
    case SOCKET_CONNECT:
        if ((err = read_address(a2, &address, &port)) < 0)
            return err;
        return sock_connect(s, address, port);
    case SOCKET_SEND:
        return counted(PROCESS_IO_NET_SENT, sys_send(s, a2, a3, 0, 0, dontwait));
    case SOCKET_SENDTO:
        if ((err = read_address(a4, &address, &port)) < 0)
            return err;
        if (address == 0)
            return -EINVAL;
        return counted(PROCESS_IO_NET_SENT, sys_send(s, a2, a3, address, port, dontwait));
    case SOCKET_RECV:
        return counted(PROCESS_IO_NET_RECEIVED, sys_recv(s, a2, a3, 0, dontwait));
    case SOCKET_RECVFROM:
        return counted(PROCESS_IO_NET_RECEIVED, sys_recv(s, a2, a3, a4, dontwait));
    case SOCKET_RECV_DATAGRAM:
        return counted(PROCESS_IO_NET_RECEIVED, sys_recv_datagram(s, a2, a3, a4, dontwait));
    case SOCKET_SHUTDOWN:
        return a2 > SOCKET_SHUT_BOTH ? -EINVAL : sock_shutdown(s, (uint32_t)a2);
    case SOCKET_NAME: {
        if (a3 > 1)
            return -EINVAL;
        uint64_t flags = spin_lock_irqsave(&inet_lock);
        bool peer = a3 == 1;
        bool has_peer = s->type == SOCKET_DATAGRAM ? s->connected
                      : s->tcp.state != SOCKET_STATE_CLOSED && s->tcp.state != SOCKET_STATE_LISTEN &&
                        s->remote_port != 0;
        address = peer ? s->remote_address : s->local_address;
        port = peer ? s->remote_port : s->local_port;
        spin_unlock_irqrestore(&inet_lock, flags);
        if (peer && !has_peer)
            return -ENOTCONN;
        return write_address(a2, address, port);
    }
    case SOCKET_SETOPT:
        return a2 > UINT32_MAX ? -EINVAL : sock_setopt(s, (uint32_t)a2, a3);
    case SOCKET_GETOPT:
        return a2 > UINT32_MAX ? -EINVAL : sock_getopt(s, (uint32_t)a2);
    case SOCKET_POLL: {
        uint64_t flags = spin_lock_irqsave(&inet_lock);
        uint32_t ready = sock_poll(s);
        spin_unlock_irqrestore(&inet_lock, flags);
        return ready;
    }
    default:
        return -EINVAL;
    }
}

/*
 * The system call. Every argument is hostile (proc/syscall.c): handles
 * are looked up with their type, addresses copied in whole and checked,
 * buffers only touched through copy_from_user / copy_to_user, sizes
 * bounded by what the kernel copies at a time.
 */
int64_t socket_syscall(uint64_t op, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4)
{
    /* SOCKET_CALL_DONTWAIT (audit 14): only on a send or a receive, and
     * looked at before anything else - an op with the bit is never taken
     * for another op (SOCKET_LIST's agent rule compares the whole op). */
    bool dontwait = false;
    if (op & ~(uint64_t)SOCKET_OP_MASK) {
        uint64_t base = op & SOCKET_OP_MASK;
        if ((op & ~(uint64_t)SOCKET_OP_MASK) != SOCKET_CALL_DONTWAIT ||
            (base != SOCKET_SEND && base != SOCKET_SENDTO && base != SOCKET_RECV &&
             base != SOCKET_RECVFROM && base != SOCKET_RECV_DATAGRAM))
            return -EINVAL;
        op = base;
        dontwait = true;
    }
    if (op == SOCKET_CREATE)
        return sys_create(a1, a2);
    if (op == SOCKET_LIST)
        return sys_list(a1, a2);
    if (op == SOCKET_RANDOM)
        return sys_random(a1, a2);
    if (op > SOCKET_RECV_DATAGRAM)
        return -EINVAL;
    struct sock *s = NULL;
    int err = get_sock(a1, &s);
    if (err < 0)
        return err;
    int64_t result = socket_op(s, op, a2, a3, a4, dontwait);
    kobject_put(&s->object);
    return result;
}

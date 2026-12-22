/*
 * fwguard.c - the scan and flood guard. fwguard.h says what it does, the
 * thresholds and why; this file is how.
 *
 * THE TABLE: FWGUARD_SETS sets of FWGUARD_WAYS entries. A source's set is
 * a keyed hash of its address; its entry is the way holding its address.
 * Each set keeps its 8 addresses together at the front (one cache line),
 * so a lookup reads one line, then the entry it found. Address 0 marks a
 * free way: no packet "from" 0.0.0.0 gets this far (ip.c drops martians).
 *
 * Blocks end by themselves: an entry whose time is up is settled (its
 * block taken off the count) the next time anything looks at it. The
 * count of running blocks (`blocked_count`) is what makes fwguard_refuses
 * one load while nothing is blocked: it is raised under the lock when a
 * block starts, and lowered exactly once when that block is settled,
 * lifted, or its entry reset - so it is never 0 while a block runs (it may
 * be above the truth for a while, which costs a lookup, never a miss).
 *
 * TOKENS are kept in thousandths, refilled by the milliseconds since the
 * last refill times the rate per second: exact integer arithmetic, no
 * drift, and a long silence fills the bucket in one step.
 */
#include "net/fwguard.h"
#include "net/firewall.h"
#include "net/inet.h"
#include "net/net.h"
#include "drivers/net/netdev.h"
#include "drivers/timer.h"
#include "security/security.h"
#include "proc/cred.h"
#include "proc/process.h"
#include "proc/uaccess.h"
#include "sync/spinlock.h"
#include "mm/kheap.h"
#include "lib/random.h"
#include "lib/kprintf.h"
#include "lib/klog.h"
#include "lib/string.h"
#include "lib/errno.h"

/* TCP's flags (RFC 9293 3.1), as tcp.c names them. */
#define SEG_SYN     0x02
#define SEG_RST     0x04
#define SEG_ACK     0x10

#define TOKEN       1000u               /* one token, in thousandths */
#define AUDIT_QUEUE 16                  /* blocks waiting to be written */

enum { BUCKET_TCP = 0, BUCKET_UDP = 1 };

struct guard_entry {
    uint64_t last_ms;                   /* the last packet noted             */
    uint64_t fast_start, slow_start;    /* the two scan windows' starts      */
    /* The different ports probed in each window: exact, kept until the
     * window is full - reaching the end is what starts a block. */
    uint16_t fast_ports[FWGUARD_SCAN_PORTS];
    uint16_t slow_ports[FWGUARD_SLOW_PORTS];
    uint8_t  fast_n, slow_n;
    uint64_t since_ms, until_ms;        /* the block (until 0: none)         */
    uint64_t last_end_ms;               /* the end of the last block         */
    uint64_t dropped;                   /* during this block (or limiting)   */
    uint64_t refill_ms[2];              /* the buckets' last refill          */
    uint32_t tokens[2];                 /* thousandths                       */
    uint32_t overflow[2];               /* dropped since the bucket was full */
    uint32_t ports;                     /* closed ports, when it was blocked */
    uint8_t  reason;                    /* NET_GUARD_*, while blocked        */
    uint8_t  strikes;                   /* blocks so far (this one included) */
    bool     counted;                   /* in blocked_count                  */
    uint8_t  adapter;                   /* its last packet came in on (K422) */
};

struct guard_set {
    uint32_t address[FWGUARD_WAYS];     /* 0: free                           */
    struct guard_entry e[FWGUARD_WAYS];
};

/* A source's past blocks when its entry was given up (fwguard.h). */
struct guard_bucket {
    uint8_t  strikes;
    uint64_t last_end_ms;
};

struct audit_record {
    uint32_t address, reason, strikes, ports;
    uint64_t duration_ms;
    uint64_t lost;                      /* blocks before it not recorded     */
};

static struct spinlock guard_lock = SPINLOCK_INIT("firewall guard");

/* Everything below: guard_lock (blocked_count: also read without it). */
static struct guard_set sets[FWGUARD_SETS];
static struct guard_bucket buckets[FWGUARD_BUCKETS];
static uint64_t key[1];
static bool have_key;
static uint32_t blocked_count;
static struct {
    uint64_t blocks, scans, floods, dropped_blocked, dropped_limited, untracked;
    uint64_t audit_suppressed;
} stats;
/* Connections this machine ended (K497; fwguard.h, STRAGGLERS): a ring,
 * the oldest overwritten. at_ms 0: a free slot. */
struct ended_conn {
    uint32_t local, peer;
    uint16_t local_port, peer_port;
    uint64_t at_ms;
};
static struct ended_conn ended[FWGUARD_ENDED_SLOTS];
static size_t ended_next;
static uint64_t stragglers;             /* segments not counted as probes     */
/* Root's settings (K413): off, and the allow-list. `guard_off` is also
 * read without the lock (fwguard_refuses' first load). */
static bool guard_off;
static struct net_guard_allow allow_list[NET_GUARD_ALLOW_MAX];
static size_t allow_count;
static uint64_t allowed_packets;        /* from allow-listed sources          */
static struct audit_record audit[AUDIT_QUEUE];
static size_t audit_head, audit_count;
static uint64_t audit_minute;           /* the minute (uptime / 60 s) counted */
static uint32_t audit_in_minute;
static uint64_t audit_lost;             /* not queued since the last record   */
static uint64_t test_now;               /* 0: uptime (atomic)                 */

static uint64_t now_ms(void)
{
    uint64_t t = __atomic_load_n(&test_now, __ATOMIC_ACQUIRE);
    return t != 0 ? t : timer_uptime_ms();
}

/* ------------------------------------------------------------- hashing -- */

/* A keyed mix of a 32-bit value (the finaliser of SplitMix64 over the
 * value and a secret). Not a cryptographic MAC: what it must do is keep
 * an outsider from choosing addresses that share a set or a bucket, and
 * the outsider never sees its output. */
static uint64_t mix(uint64_t value, uint64_t secret)
{
    uint64_t z = value + secret + 0x9E3779B97F4A7C15ull;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}

static void ensure_key(void)
{
    if (have_key)
        return;
    /* random_bytes never waits (random.h): the first packet may come
     * before the generator is READY, and the guard must work then too.
     * The key only spreads sources over sets; a weak one at the very
     * start lets nobody past the firewall. */
    random_bytes(key, sizeof key);
    have_key = true;
}

static struct guard_set *set_of(uint32_t address)
{
    return &sets[mix(address, key[0]) % FWGUARD_SETS];
}

static struct guard_bucket *bucket_of(uint32_t address)
{
    return &buckets[(mix(address, key[0]) >> 32) % FWGUARD_BUCKETS];
}

/* Add `port` to a window's list if it isn't there; its new count. */
static unsigned port_add(uint16_t *list, uint8_t *n, unsigned max, uint16_t port)
{
    for (unsigned i = 0; i < *n; i++)
        if (list[i] == port)
            return *n;
    if (*n < max)
        list[(*n)++] = port;
    return *n;
}

/* -------------------------------------------------------------- entries -- */

static int find(const struct guard_set *set, uint32_t address)
{
    for (int w = 0; w < FWGUARD_WAYS; w++)
        if (set->address[w] == address)
            return w;
    return -1;
}

/* A block whose time is up ends here. True: `e` is blocked now. */
static bool settle(struct guard_entry *e, uint64_t now)
{
    if (e->until_ms == 0)
        return false;
    if (now < e->until_ms)
        return true;
    e->last_end_ms = e->until_ms;
    e->until_ms = 0;
    e->reason = 0;
    e->dropped = 0;
    if (e->counted) {
        e->counted = false;
        __atomic_store_n(&blocked_count, blocked_count - 1, __ATOMIC_RELEASE);
    }
    return false;
}

static void entry_init(struct guard_entry *e, uint32_t address, uint64_t now)
{
    memset(e, 0, sizeof *e);
    e->adapter = FIREWALL_ADAPTER_UNKNOWN;
    e->last_ms = now;
    e->fast_start = e->slow_start = now;
    for (int b = 0; b < 2; b++) {
        e->refill_ms[b] = now;
        e->tokens[b] = (b == BUCKET_TCP ? FWGUARD_TCP_BURST : FWGUARD_UDP_BURST) * TOKEN;
    }
    /* A source that was pushed out comes back with its past blocks. */
    const struct guard_bucket *k = bucket_of(address);
    if (k->strikes != 0 && now - k->last_end_ms < FWGUARD_FORGET_MS) {
        e->strikes = k->strikes;
        e->last_end_ms = k->last_end_ms;
    }
}

/* Give up way `w` (not blocked): its past blocks go to its bucket. */
static void evict(struct guard_set *set, int w)
{
    struct guard_entry *e = &set->e[w];
    if (e->strikes != 0) {
        struct guard_bucket *k = bucket_of(set->address[w]);
        if (e->strikes > k->strikes)
            k->strikes = e->strikes;
        if (e->last_end_ms > k->last_end_ms)
            k->last_end_ms = e->last_end_ms;
    }
    set->address[w] = 0;
}

/* Is a worse candidate to give up than b? (Fewer blocks, less scan
 * progress, quiet longer: fwguard.h, SPOOFED SOURCES.) */
static bool keep_rather(const struct guard_entry *a, const struct guard_entry *b)
{
    if (a->strikes != b->strikes)
        return a->strikes > b->strikes;
    unsigned pa = (unsigned)a->fast_n + a->slow_n;
    unsigned pb = (unsigned)b->fast_n + b->slow_n;
    if (pa != pb)
        return pa > pb;
    return a->last_ms > b->last_ms;
}

/* The entry of `address`, made if need be; NULL when every way of its
 * set is blocked (counted as untracked). */
static struct guard_entry *take(uint32_t address, uint64_t now)
{
    struct guard_set *set = set_of(address);
    int w = find(set, address);
    if (w >= 0)
        return &set->e[w];
    int victim = -1;
    for (int i = 0; i < FWGUARD_WAYS && victim < 0; i++)
        if (set->address[i] == 0)
            victim = i;
    if (victim < 0) {
        for (int i = 0; i < FWGUARD_WAYS; i++) {
            if (settle(&set->e[i], now))
                continue;                       /* a running block: never */
            if (victim < 0 || keep_rather(&set->e[victim], &set->e[i]))
                victim = i;
        }
        if (victim < 0) {
            stats.untracked++;
            return NULL;
        }
        evict(set, victim);
    }
    set->address[victim] = address;
    entry_init(&set->e[victim], address, now);
    return &set->e[victim];
}

/* --------------------------------------------------------------- blocks -- */

/* Is `address` the gateway or a DNS server of an adapter? Read without
 * net_lock, as ip_is_local reads the addresses (aligned 32-bit words; a
 * change racing with this only moves the answer by one packet). */
static bool is_infrastructure(uint32_t address)
{
    for (size_t i = 0; i < netdev_count(); i++) {
        const struct netdev_ipv4 *ip = &netdev_at(i)->ip;
        if (ip->address == 0)
            continue;
        if (address == ip->gateway)
            return true;
        uint32_t n = ip->dns_count < NET_DNS_SERVERS_MAX ? ip->dns_count : NET_DNS_SERVERS_MAX;
        for (uint32_t k = 0; k < n; k++)
            if (address == ip->dns_servers[k])
                return true;
    }
    return false;
}

/* Queue the audit record of a block (lock held). At most
 * FWGUARD_AUDIT_PER_MINUTE a minute: a storm of spoofed scans must not
 * push real events out of the security log's ring. */
static bool audit_queue(uint32_t address, const struct guard_entry *e, uint64_t now)
{
    uint64_t minute = now / 60000;
    if (minute != audit_minute) {
        audit_minute = minute;
        audit_in_minute = 0;
    }
    if (audit_in_minute >= FWGUARD_AUDIT_PER_MINUTE || audit_count == AUDIT_QUEUE) {
        stats.audit_suppressed++;
        audit_lost++;
        return false;
    }
    audit_in_minute++;
    struct audit_record *r = &audit[(audit_head + audit_count++) % AUDIT_QUEUE];
    r->address = address;
    r->reason = e->reason;
    r->strikes = e->strikes;
    r->ports = e->ports;
    r->duration_ms = e->until_ms - e->since_ms;
    r->lost = audit_lost;               /* told with the next one written */
    audit_lost = 0;
    return true;
}

/* Block `address` (lock held). True: an audit record was queued (the
 * caller kicks the inet thread once the lock is let go). */
static bool start_block(uint32_t address, struct guard_entry *e, uint32_t reason,
                        uint32_t ports, uint64_t now)
{
    /* Never this machine (fwguard.h, WHO IS NEVER BLOCKED). Callers only
     * pass packets from the network; this is the last word. */
    if ((address >> 24) == 127 || ip_is_local(address))
        return false;
    if (e->last_end_ms != 0 && now - e->last_end_ms >= FWGUARD_FORGET_MS)
        e->strikes = 0;
    if (e->strikes < UINT8_MAX)
        e->strikes++;
    uint64_t duration = FWGUARD_BLOCK_MAX_MS;
    if (e->strikes <= 7) {
        duration = (uint64_t)FWGUARD_BLOCK_FIRST_MS << (e->strikes - 1);
        if (duration > FWGUARD_BLOCK_MAX_MS)
            duration = FWGUARD_BLOCK_MAX_MS;
    }
    e->reason = (uint8_t)reason;
    e->ports = ports;
    e->since_ms = now;
    e->until_ms = now + duration;
    e->dropped = 0;
    e->fast_n = e->slow_n = 0;
    e->fast_start = e->slow_start = now;
    e->overflow[0] = e->overflow[1] = 0;
    if (!e->counted) {
        e->counted = true;
        __atomic_store_n(&blocked_count, blocked_count + 1, __ATOMIC_RELEASE);
    }
    stats.blocks++;
    if (reason == NET_GUARD_SCAN)
        stats.scans++;
    else
        stats.floods++;
    return audit_queue(address, e, now);
}

/* A probe of a closed port (lock held). True: it got its source blocked;
 * *queued: an audit record waits. */
static bool note_probe(uint32_t address, struct guard_entry *e, uint16_t port, uint64_t now,
                       bool *queued)
{
    e->last_ms = now;
    if (now - e->fast_start >= FWGUARD_SCAN_WINDOW_MS) {
        e->fast_start = now;
        e->fast_n = 0;
    }
    if (now - e->slow_start >= FWGUARD_SLOW_WINDOW_MS) {
        e->slow_start = now;
        e->slow_n = 0;
    }
    unsigned fast = port_add(e->fast_ports, &e->fast_n, FWGUARD_SCAN_PORTS, port);
    unsigned slow = port_add(e->slow_ports, &e->slow_n, FWGUARD_SLOW_PORTS, port);
    if (fast < FWGUARD_SCAN_PORTS && slow < FWGUARD_SLOW_PORTS)
        return false;
    *queued = start_block(address, e, NET_GUARD_SCAN, fast >= FWGUARD_SCAN_PORTS ? fast : slow,
                          now);
    return e->until_ms != 0;
}

/* Something new to an open port (lock held): a token, or false. */
static bool take_token(uint32_t address, struct guard_entry *e, int b, uint64_t now,
                       bool *queued)
{
    uint32_t rate = b == BUCKET_TCP ? FWGUARD_TCP_PER_S : FWGUARD_UDP_PER_S;
    uint32_t burst = (b == BUCKET_TCP ? FWGUARD_TCP_BURST : FWGUARD_UDP_BURST) * TOKEN;
    e->last_ms = now;
    if (now > e->refill_ms[b]) {
        uint64_t add = (now - e->refill_ms[b]) * rate;   /* thousandths: ms x per-second */
        e->tokens[b] = add >= burst - e->tokens[b] ? burst : e->tokens[b] + (uint32_t)add;
        e->refill_ms[b] = now;
    }
    if (e->tokens[b] == burst)
        e->overflow[b] = 0;                     /* calm again */
    if (e->tokens[b] >= TOKEN) {
        e->tokens[b] -= TOKEN;
        return true;
    }
    /* The gateway and DNS servers are never limited (fwguard.h). Asked
     * only here, when a bucket is empty: rare, and never per packet. */
    if (is_infrastructure(address))
        return true;
    stats.dropped_limited++;
    e->dropped++;
    if (++e->overflow[b] >= burst / TOKEN)
        *queued = start_block(address, e, NET_GUARD_FLOOD, 0, now);
    return false;
}

static void kick_if(bool queued)
{
    if (queued)
        ip_kick();                              /* the inet thread writes it */
}

/* ------------------------------------------------------ the packet path -- */

bool fwguard_refuses(uint32_t source)
{
    /* Off (K413): every block was lifted when it was switched off, so
     * blocked_count is 0 and this is still one load. */
    if (__atomic_load_n(&blocked_count, __ATOMIC_ACQUIRE) == 0 || source == 0)
        return false;
    uint64_t flags = spin_lock_irqsave(&guard_lock);
    bool blocked = false;
    if (have_key) {
        struct guard_set *set = set_of(source);
        int w = find(set, source);
        /* The clock only for a source with a block: on QEMU a reading is
         * an emulated HPET access (K81), the dearest step here. */
        if (w >= 0 && set->e[w].until_ms != 0 && settle(&set->e[w], now_ms())) {
            blocked = true;
            set->e[w].dropped++;
            stats.dropped_blocked++;
        }
    }
    spin_unlock_irqrestore(&guard_lock, flags);
    return blocked;
}

/* Is `address` in root's allow-list (lock held)? */
static bool allow_listed(uint32_t address)
{
    for (size_t i = 0; i < allow_count; i++) {
        uint8_t prefix = allow_list[i].prefix;
        uint32_t mask = prefix >= 32 ? 0xFFFFFFFFu : ~(0xFFFFFFFFu >> prefix);
        if ((address & mask) == allow_list[i].address)
            return true;
    }
    return false;
}

/* A probe or a new packet from `source`, come in on `adapter` (lock
 * taken here). */
static bool inbound(uint32_t adapter, uint32_t source, uint16_t port, int bucket, bool open)
{
    /* Loopback: never (callers don't ask either). 0.0.0.0 never gets
     * here (ip.c drops it as a martian), and 0 marks a free way. Root
     * switched the guard off: nothing is counted (K413). */
    if ((source >> 24) == 127 || source == 0 || __atomic_load_n(&guard_off, __ATOMIC_ACQUIRE))
        return false;
    uint64_t now = now_ms();
    bool queued = false, drop = false;
    uint64_t flags = spin_lock_irqsave(&guard_lock);
    /* Root's allow-list (K413): never counted, so never blocked. */
    if (allow_count > 0 && allow_listed(source)) {
        allowed_packets++;
        spin_unlock_irqrestore(&guard_lock, flags);
        return false;
    }
    ensure_key();
    struct guard_entry *e = take(source, now);
    if (e != NULL)
        e->adapter = adapter < NET_ADAPTERS_MAX ? (uint8_t)adapter : FIREWALL_ADAPTER_UNKNOWN;
    if (e != NULL && !settle(e, now)) {
        if (open)
            drop = !take_token(source, e, bucket, now, &queued);
        else
            drop = note_probe(source, e, port, now, &queued);
    } else if (e != NULL) {
        drop = true;                            /* (blocked meanwhile) */
        e->dropped++;
        stats.dropped_blocked++;
    }
    spin_unlock_irqrestore(&guard_lock, flags);
    kick_if(queued);
    return drop;
}

bool fwguard_tcp(uint32_t adapter, uint32_t source, uint16_t port, uint8_t flags, bool open)
{
    /* A reset is never a probe (it may be someone else's back-scatter),
     * and only a bare SYN opens a connection: an ACK to a listener is a
     * handshake (or a cookie) coming back. */
    if (flags & SEG_RST)
        return false;
    if (open && (flags & (SEG_SYN | SEG_ACK)) != SEG_SYN)
        return false;
    return inbound(adapter, source, port, BUCKET_TCP, open);
}

bool fwguard_udp(uint32_t adapter, uint32_t source, uint32_t destination, uint16_t port,
                 bool open)
{
    if (ip_is_broadcast(destination))
        return false;                           /* not aimed at us */
    return inbound(adapter, source, port, BUCKET_UDP, open);
}

void fwguard_tcp_ended(uint32_t local, uint16_t local_port, uint32_t peer, uint16_t peer_port)
{
    if (peer == 0 || (peer >> 24) == 127 || ip_is_local(peer))
        return;                                 /* loopback never meets the guard */
    uint64_t now = now_ms();
    uint64_t flags = spin_lock_irqsave(&guard_lock);
    struct ended_conn *slot = &ended[ended_next];
    ended_next = (ended_next + 1) % FWGUARD_ENDED_SLOTS;
    slot->local = local;
    slot->peer = peer;
    slot->local_port = local_port;
    slot->peer_port = peer_port;
    slot->at_ms = now != 0 ? now : 1;           /* 0 marks a free slot */
    spin_unlock_irqrestore(&guard_lock, flags);
}

bool fwguard_tcp_after_end(uint32_t source, uint16_t source_port, uint32_t destination,
                           uint16_t port)
{
    uint64_t now = now_ms();
    bool found = false;
    uint64_t flags = spin_lock_irqsave(&guard_lock);
    /* 64 slots of 16 bytes: a few cache lines, read only for a segment
     * that found no socket - never on an established flow's path. */
    for (size_t i = 0; i < FWGUARD_ENDED_SLOTS && !found; i++) {
        const struct ended_conn *c = &ended[i];
        found = c->at_ms != 0 && c->peer == source && c->peer_port == source_port &&
                c->local_port == port && (c->local == 0 || c->local == destination) &&
                now - c->at_ms < FWGUARD_ENDED_MS;
    }
    if (found)
        stragglers++;
    spin_unlock_irqrestore(&guard_lock, flags);
    return found;
}

/* ------------------------------------------------------------ the audit -- */

static void address_text(uint32_t a, char *out, size_t size)
{
    ksnprintf(out, size, "%u.%u.%u.%u", a >> 24, (a >> 16) & 0xFF, (a >> 8) & 0xFF, a & 0xFF);
}

void fwguard_flush_audit(void)
{
    if (__atomic_load_n(&audit_count, __ATOMIC_ACQUIRE) == 0)
        return;
    for (;;) {
        struct audit_record r;
        uint64_t flags = spin_lock_irqsave(&guard_lock);
        if (audit_count == 0) {
            spin_unlock_irqrestore(&guard_lock, flags);
            return;
        }
        r = audit[audit_head];
        audit_head = (audit_head + 1) % AUDIT_QUEUE;
        audit_count--;
        spin_unlock_irqrestore(&guard_lock, flags);
        char who[16];
        address_text(r.address, who, sizeof who);
        /* The security log's detail holds 95 characters: kept short. */
        char more[40] = "";
        if (r.lost > 0)
            ksnprintf(more, sizeof more, "; %lu before unrecorded", (unsigned long)r.lost);
        if (r.reason == NET_GUARD_SCAN)
            security_event(SECURITY_EVENT_NETWORK_BLOCKED, UID_ROOT, 0, "firewall guard",
                           "blocked %s %lu s: port scan (%u ports), block %u%s", who,
                           (unsigned long)(r.duration_ms / 1000), r.ports, r.strikes, more);
        else
            security_event(SECURITY_EVENT_NETWORK_BLOCKED, UID_ROOT, 0, "firewall guard",
                           "blocked %s %lu s: flood of new connections, block %u%s", who,
                           (unsigned long)(r.duration_ms / 1000), r.strikes, more);
    }
}

/* ---------------------------------------------------- reading, lifting -- */

bool fwguard_blocked(uint32_t address, uint64_t *until_ms, uint32_t *reason)
{
    if (address == 0 || __atomic_load_n(&blocked_count, __ATOMIC_ACQUIRE) == 0)
        return false;
    uint64_t now = now_ms();
    uint64_t flags = spin_lock_irqsave(&guard_lock);
    bool blocked = false;
    if (have_key) {
        struct guard_set *set = set_of(address);
        int w = find(set, address);
        if (w >= 0 && settle(&set->e[w], now)) {
            blocked = true;
            if (until_ms != NULL)
                *until_ms = set->e[w].until_ms;
            if (reason != NULL)
                *reason = set->e[w].reason;
        }
    }
    spin_unlock_irqrestore(&guard_lock, flags);
    return blocked;
}

long fwguard_list(struct net_guard_entry *out, size_t max)
{
    const size_t all = (size_t)FWGUARD_SETS * FWGUARD_WAYS;
    struct net_guard_entry *list = kcalloc(all, sizeof *list);
    if (list == NULL)
        return -ENOMEM;
    uint64_t now = now_ms();
    size_t n = 0;
    uint64_t flags = spin_lock_irqsave(&guard_lock);
    for (size_t s = 0; s < FWGUARD_SETS; s++) {
        for (int w = 0; w < FWGUARD_WAYS; w++) {
            struct guard_entry *e = &sets[s].e[w];
            if (sets[s].address[w] == 0 || !settle(e, now))
                continue;
            struct net_guard_entry *o = &list[n++];
            o->address = sets[s].address[w];
            o->reason = e->reason;
            o->strikes = e->strikes;
            o->ports = e->ports;
            o->since_ms = e->since_ms;
            o->until_ms = e->until_ms;
            o->left_ms = e->until_ms - now;
            o->dropped = e->dropped;
        }
    }
    spin_unlock_irqrestore(&guard_lock, flags);
    /* The newest first (insertion sort: at most 512, outside the lock). */
    for (size_t i = 1; i < n; i++) {
        struct net_guard_entry x = list[i];
        size_t j = i;
        while (j > 0 && list[j - 1].since_ms < x.since_ms) {
            list[j] = list[j - 1];
            j--;
        }
        list[j] = x;
    }
    for (size_t i = 0; i < n && i < max; i++)
        out[i] = list[i];
    kfree(list);
    return (long)n;
}

void fwguard_get_status(struct net_guard_status *out)
{
    memset(out, 0, sizeof *out);
    out->version = NET_GUARD_STATUS_VERSION;
    out->size = sizeof *out;
    uint64_t now = now_ms();
    uint64_t flags = spin_lock_irqsave(&guard_lock);
    for (size_t s = 0; s < FWGUARD_SETS; s++) {
        for (int w = 0; w < FWGUARD_WAYS; w++) {
            if (sets[s].address[w] == 0)
                continue;
            out->tracked++;
            if (settle(&sets[s].e[w], now))
                out->blocked_now++;
        }
    }
    out->blocks_started = stats.blocks;
    out->scans = stats.scans;
    out->floods = stats.floods;
    out->dropped_blocked = stats.dropped_blocked;
    out->dropped_limited = stats.dropped_limited;
    out->untracked = stats.untracked;
    out->audit_suppressed = stats.audit_suppressed;
    out->stragglers = stragglers;
    out->flags = guard_off ? NET_GUARD_STATUS_OFF : 0;
    out->allow_count = (uint32_t)allow_count;
    memcpy(out->allow, allow_list, allow_count * sizeof allow_list[0]);
    out->allowed = allowed_packets;
    spin_unlock_irqrestore(&guard_lock, flags);
    out->table_size = FWGUARD_SETS * FWGUARD_WAYS;
    out->scan_ports = FWGUARD_SCAN_PORTS;
    out->scan_window_ms = FWGUARD_SCAN_WINDOW_MS;
    out->block_first_ms = FWGUARD_BLOCK_FIRST_MS;
    out->block_max_ms = FWGUARD_BLOCK_MAX_MS;
    out->tcp_per_s = FWGUARD_TCP_PER_S;
    out->tcp_burst = FWGUARD_TCP_BURST;
    out->udp_per_s = FWGUARD_UDP_PER_S;
    out->udp_burst = FWGUARD_UDP_BURST;
    out->uptime_ms = now;
}

/* Forget one entry's block and past blocks (lock held). */
static void lift(struct guard_entry *e)
{
    if (e->counted) {
        e->counted = false;
        __atomic_store_n(&blocked_count, blocked_count - 1, __ATOMIC_RELEASE);
    }
    e->until_ms = 0;
    e->reason = 0;
    e->strikes = 0;
    e->last_end_ms = 0;
    e->dropped = 0;
    e->overflow[0] = e->overflow[1] = 0;
    e->fast_n = e->slow_n = 0;
}

int fwguard_unblock(uint32_t address)
{
    uint64_t now = now_ms();
    int result = -ENOENT;
    uint64_t flags = spin_lock_irqsave(&guard_lock);
    if (address == 0) {
        for (size_t s = 0; s < FWGUARD_SETS; s++)
            for (int w = 0; w < FWGUARD_WAYS; w++)
                if (sets[s].address[w] != 0)
                    lift(&sets[s].e[w]);
        memset(buckets, 0, sizeof buckets);
        result = 0;
    } else if (have_key) {
        struct guard_set *set = set_of(address);
        int w = find(set, address);
        if (w >= 0) {
            if (settle(&set->e[w], now))
                result = 0;
            lift(&set->e[w]);
        }
        /* Its bucket is shared with others: their past blocks stay. */
    }
    spin_unlock_irqrestore(&guard_lock, flags);
    return result;
}

size_t fwguard_forget_adapter(uint32_t adapter)
{
    if (adapter >= NET_ADAPTERS_MAX)
        return 0;                               /* (unknown: never matched) */
    uint64_t now = now_ms();
    size_t lifted = 0;
    uint64_t flags = spin_lock_irqsave(&guard_lock);
    for (size_t s = 0; s < FWGUARD_SETS; s++) {
        for (int w = 0; w < FWGUARD_WAYS; w++) {
            struct guard_entry *e = &sets[s].e[w];
            if (sets[s].address[w] == 0 || e->adapter != adapter)
                continue;
            lifted += settle(e, now);
            lift(e);
        }
    }
    spin_unlock_irqrestore(&guard_lock, flags);
    return lifted;
}

/* --------------------------------------------------- root's settings -- */

/* Lift every block whose address `allow` holds (allow NULL: every block);
 * lock held. How many were running. */
static size_t lift_in(const struct net_guard_allow *allow, uint64_t now)
{
    size_t lifted = 0;
    uint32_t mask = allow == NULL ? 0 : allow->prefix >= 32 ? 0xFFFFFFFFu
                                       : ~(0xFFFFFFFFu >> allow->prefix);
    for (size_t s = 0; s < FWGUARD_SETS; s++)
        for (int w = 0; w < FWGUARD_WAYS; w++) {
            uint32_t a = sets[s].address[w];
            if (a == 0 || (allow != NULL && (a & mask) != allow->address))
                continue;
            if (settle(&sets[s].e[w], now))
                lifted++;
            lift(&sets[s].e[w]);
        }
    return lifted;
}

static bool same_allow(const struct net_guard_allow *a, const struct net_guard_allow *b)
{
    return a->address == b->address && a->prefix == b->prefix;
}

void fwguard_config_get(struct fwguard_config *out)
{
    memset(out, 0, sizeof *out);
    uint64_t flags = spin_lock_irqsave(&guard_lock);
    out->on = !guard_off;
    out->allow_count = allow_count;
    memcpy(out->allow, allow_list, allow_count * sizeof allow_list[0]);
    spin_unlock_irqrestore(&guard_lock, flags);
}

size_t fwguard_config_replace(const struct fwguard_config *config)
{
    uint64_t now = now_ms();
    size_t refused = 0;
    uint64_t flags = spin_lock_irqsave(&guard_lock);
    allow_count = 0;
    size_t n = config->allow_count < NET_GUARD_ALLOW_MAX ? config->allow_count
                                                         : NET_GUARD_ALLOW_MAX;
    refused += config->allow_count - n;
    for (size_t i = 0; i < n; i++) {
        const struct net_guard_allow *a = &config->allow[i];
        bool twice = false;
        for (size_t k = 0; k < allow_count && !twice; k++)
            twice = same_allow(&allow_list[k], a);
        if (!net_guard_allow_valid(a) || twice) {
            refused++;
            continue;
        }
        allow_list[allow_count++] = *a;
        lift_in(a, now);
    }
    __atomic_store_n(&guard_off, !config->on, __ATOMIC_RELEASE);
    if (!config->on)
        lift_in(NULL, now);
    spin_unlock_irqrestore(&guard_lock, flags);
    return refused;
}

int fwguard_change(const struct net_guard_change *change, size_t *lifted)
{
    *lifted = 0;
    const struct net_guard_allow *a = &change->allow;
    bool list_op = change->op == NET_GUARD_SET_ALLOW_ADD ||
                   change->op == NET_GUARD_SET_ALLOW_REMOVE;
    if (change->reserved != 0 || (list_op && !net_guard_allow_valid(a)))
        return -EINVAL;
    if (!list_op) {
        static const struct net_guard_allow none;
        if (change->op != NET_GUARD_SET_ON && change->op != NET_GUARD_SET_OFF)
            return -EINVAL;
        if (memcmp(a, &none, sizeof none) != 0)
            return -EINVAL;                     /* (all 0: the struct's rule) */
    }
    uint64_t now = now_ms();
    int err = 0;
    uint64_t flags = spin_lock_irqsave(&guard_lock);
    if (change->op == NET_GUARD_SET_ON) {
        __atomic_store_n(&guard_off, false, __ATOMIC_RELEASE);
    } else if (change->op == NET_GUARD_SET_OFF) {
        __atomic_store_n(&guard_off, true, __ATOMIC_RELEASE);
        *lifted = lift_in(NULL, now);
    } else {
        size_t at = allow_count;
        for (size_t i = 0; i < allow_count; i++)
            if (same_allow(&allow_list[i], a))
                at = i;
        if (change->op == NET_GUARD_SET_ALLOW_ADD) {
            if (at < allow_count)
                err = -EEXIST;
            else if (allow_count >= NET_GUARD_ALLOW_MAX)
                err = -ENOSPC;
            else {
                allow_list[allow_count++] = *a;
                *lifted = lift_in(a, now);
            }
        } else if (at == allow_count) {
            err = -ENOENT;
        } else {
            for (size_t i = at + 1; i < allow_count; i++)
                allow_list[i - 1] = allow_list[i];
            allow_count--;
        }
    }
    spin_unlock_irqrestore(&guard_lock, flags);
    return err;
}

/* ------------------------------------------------------------ the calls -- */

int64_t fwguard_syscall(uint64_t op, uint64_t a1, uint64_t a2)
{
    switch (op) {
    case NET_GUARD_LIST: {
        const uint64_t all = (uint64_t)FWGUARD_SETS * FWGUARD_WAYS;
        uint64_t max = a2 > all ? all : a2;
        if (max > 0 && !user_range_ok(a1, max * sizeof(struct net_guard_entry)))
            return -EFAULT;
        struct net_guard_entry *list = max > 0 ? kcalloc(max, sizeof *list) : NULL;
        if (max > 0 && list == NULL)
            return -ENOMEM;
        long n = fwguard_list(list, max);
        int64_t result = n;
        size_t written = n < 0 ? 0 : (uint64_t)n < max ? (size_t)n : (size_t)max;
        if (written > 0 && copy_to_user((void *)a1, list, written * sizeof *list) < 0)
            result = -EFAULT;
        kfree(list);
        return result;
    }
    case NET_GUARD_STATUS: {
        if (a2 < NET_GUARD_STATUS_SIZE_V1)
            return -EINVAL;
        struct net_guard_status status;
        fwguard_get_status(&status);
        size_t size = a2 < sizeof status ? (size_t)a2 : sizeof status;
        status.size = (uint32_t)size;
        if (size < NET_GUARD_STATUS_SIZE_V3)
            status.version = 2;                 /* never a version cut off */
        return copy_to_user((void *)a1, &status, size) < 0 ? -EFAULT : 0;
    }
    case NET_GUARD_UNBLOCK: {
        struct cred me = cred_current();
        if (!cred_is_root(&me))
            return -EPERM;
        if (a1 > UINT32_MAX)
            return -EINVAL;
        int err = fwguard_unblock((uint32_t)a1);
        if (err < 0)
            return err;
        struct process *p = process_current();
        char who[16] = "every source";
        if (a1 != 0)
            address_text((uint32_t)a1, who, sizeof who);
        security_event(SECURITY_EVENT_NETWORK_BLOCKED, me.uid, p ? process_pid(p) : 0,
                       p ? p->name : "kernel", "lifted the guard's block on %s", who);
        return 0;
    }
    case NET_GUARD_SET: {
        /* Root's, never an agent's (fwguard.h, ROOT'S SETTINGS), checked
         * before the pointer is touched; firewall.c keeps it in the file. */
        struct net_guard_change change;
        int err = firewall_guard_set_allowed();
        if (err < 0)
            return err;
        if (copy_from_user(&change, (const void *)a1, sizeof change) < 0)
            return -EFAULT;
        return firewall_guard_set(&change);
    }
    default:
        return -EINVAL;
    }
}

/* -------------------------------------------------------------- tests -- */

void fwguard_test_reset(void)
{
    uint64_t flags = spin_lock_irqsave(&guard_lock);
    for (size_t s = 0; s < FWGUARD_SETS; s++)
        for (int w = 0; w < FWGUARD_WAYS; w++)
            if (sets[s].address[w] != 0) {
                lift(&sets[s].e[w]);
                sets[s].address[w] = 0;
            }
    memset(buckets, 0, sizeof buckets);
    memset(&stats, 0, sizeof stats);
    __atomic_store_n(&guard_off, false, __ATOMIC_RELEASE);
    allow_count = 0;
    allowed_packets = 0;
    memset(ended, 0, sizeof ended);
    ended_next = 0;
    stragglers = 0;
    audit_head = audit_count = 0;
    audit_in_minute = 0;
    audit_lost = 0;
    spin_unlock_irqrestore(&guard_lock, flags);
}

void fwguard_test_clock(uint64_t ms)
{
    __atomic_store_n(&test_now, ms, __ATOMIC_RELEASE);
}

size_t fwguard_test_audit_queued(void)
{
    uint64_t flags = spin_lock_irqsave(&guard_lock);
    size_t n = audit_count;
    spin_unlock_irqrestore(&guard_lock, flags);
    return n;
}

unsigned fwguard_test_set_of(uint32_t address)
{
    uint64_t flags = spin_lock_irqsave(&guard_lock);
    ensure_key();
    unsigned set = (unsigned)(set_of(address) - sets);
    spin_unlock_irqrestore(&guard_lock, flags);
    return set;
}

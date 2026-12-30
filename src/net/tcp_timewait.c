/*
 * tcp_timewait.c - connections in TIME_WAIT that no program holds any
 * more, kept as small records in a bounded table of their own (K1059).
 *
 * WHY
 * TIME_WAIT lasts 2 x MSL (60 s; tcp.c) so that stray segments of an
 * ended connection die before its four numbers are used again, and so
 * that a lost last ACK can be sent again when the peer repeats its FIN.
 * For that the stack needs a dozen numbers - not a whole socket. Before
 * K1059 the whole socket stayed (struct sock, about 1 KiB), in the
 * system's table of SOCKETS_MAX (512) and charged to its account's
 * SOCKETS_PER_USER: a program that closes connections first could make
 * at most 512 / 60 s, about 4 a second, and then every socket call of the
 * whole account failed with -ENOBUFS for up to a minute.
 *
 * Now, when a connection in TIME_WAIT has been let go of by its program
 * (or is let go of while in TIME_WAIT), tcp.c copies what TIME_WAIT needs
 * into a record here and frees the socket at once: the slot in the
 * socket table, the account's charge and the memory all come back. The
 * idea is Linux's "timewait sockets" (net/ipv4/tcp_minisocks.c,
 * inet_timewait_sock.c: a small object that replaces the socket at
 * tcp_time_wait()); nothing of its code is used.
 *
 * THE TABLE
 * TCP_TIME_WAIT_MAX records in a static array (no allocation on the
 * packet path, nothing to fail), found by a hash of the four numbers
 * (keyed per boot, so nobody outside can aim many at one chain), and
 * kept in one list by age. Every record lives 2 x MSL from the moment
 * it is made (a repeated FIN starts that again, and moves it to the
 * young end), so the oldest is always at the old end: expiry looks only
 * there, and when the table is full the oldest record gives way - as
 * Linux's tw buckets do when tcp_max_tw_buckets is reached. Losing one
 * early is safe enough: what TIME_WAIT guards against needs an old
 * duplicate to arrive within the minute AND the same four numbers to be
 * in use again; the oldest has the least time left anyway. Evictions are
 * counted (tcp_stats.time_wait_evicted).
 *
 * What a record does with a segment is tcp.c's (tw_input): RFC 9293's
 * TIME_WAIT rules, RFC 1337 (an RST is ignored), RFC 5961 (challenge
 * ACKs), RFC 7323 (PAWS), and RFC 6191 / K1060 (a new SYN that is
 * provably newer ends it and goes to the listener).
 *
 * LOCKING: everything here runs with inet_lock held, as the socket table.
 * The records hold no references and no memory.
 */
#include "net/inet.h"
#include "net/net.h"
#include "lib/random.h"
#include "lib/string.h"
#include "lib/panic.h"

#define TW_HASH_BUCKETS     512         /* a power of two */
#define TW_NONE             (-1)

static struct tcp_tw tw_table[TCP_TIME_WAIT_MAX];
static int16_t tw_hash[TW_HASH_BUCKETS];
static int16_t tw_free = TW_NONE;       /* unused records, through hash_next */
static int16_t tw_oldest = TW_NONE, tw_youngest = TW_NONE;
static size_t tw_count;
static bool tw_ready;
static uint64_t tw_key[2];              /* the hash's key (ip_siphash24)  */
static uint8_t tw_key_state;            /* 0 none, 1 early bytes, 2 ready */

static void tw_setup(void)
{
    if (tw_ready)
        return;
    for (int i = 0; i < TW_HASH_BUCKETS; i++)
        tw_hash[i] = TW_NONE;
    for (int i = TCP_TIME_WAIT_MAX - 1; i >= 0; i--) {
        tw_table[i].used = false;
        tw_table[i].hash_next = tw_free;
        tw_free = (int16_t)i;
    }
    tw_ready = true;
}

/* The chain for four numbers. The key is only there to spread an
 * attacker's records (it can make us close first and so choose tuples):
 * random_bytes is enough, and early bytes are rekeyed once the generator
 * is ready - only while the table is empty, so no record is lost. */
static unsigned tw_bucket(uint32_t local, uint16_t local_port, uint32_t remote,
                          uint16_t remote_port)
{
    if (tw_key_state == 0 || (tw_key_state == 1 && tw_count == 0 && random_ready())) {
        random_bytes(tw_key, sizeof tw_key);
        tw_key_state = random_ready() ? 2 : 1;
    }
    uint8_t tuple[12];
    put_be32(tuple, local);
    put_be16(tuple + 4, local_port);
    put_be32(tuple + 6, remote);
    put_be16(tuple + 10, remote_port);
    return (unsigned)ip_siphash24((const uint8_t *)tw_key, tuple, sizeof tuple) &
           (TW_HASH_BUCKETS - 1);
}

static void age_unlink(struct tcp_tw *tw)
{
    if (tw->older != TW_NONE)
        tw_table[tw->older].newer = tw->newer;
    else
        tw_oldest = tw->newer;
    if (tw->newer != TW_NONE)
        tw_table[tw->newer].older = tw->older;
    else
        tw_youngest = tw->older;
    tw->older = tw->newer = TW_NONE;
}

static void age_push_young(struct tcp_tw *tw)
{
    int16_t index = (int16_t)(tw - tw_table);
    tw->older = tw_youngest;
    tw->newer = TW_NONE;
    if (tw_youngest != TW_NONE)
        tw_table[tw_youngest].newer = index;
    else
        tw_oldest = index;
    tw_youngest = index;
}

void tcp_tw_remove(struct tcp_tw *tw)
{
    KASSERT(tw >= tw_table && tw < tw_table + TCP_TIME_WAIT_MAX && tw->used);
    int16_t index = (int16_t)(tw - tw_table);
    int16_t *link = &tw_hash[tw->bucket];
    while (*link != index) {
        KASSERT(*link != TW_NONE);              /* it must be on its chain */
        link = &tw_table[*link].hash_next;
    }
    *link = tw->hash_next;
    age_unlink(tw);
    tw->used = false;
    tw->hash_next = tw_free;
    tw_free = index;
    tw_count--;
}

struct tcp_tw *tcp_tw_lookup(uint32_t local, uint16_t local_port, uint32_t remote,
                             uint16_t remote_port)
{
    if (tw_count == 0)
        return NULL;
    for (int16_t i = tw_hash[tw_bucket(local, local_port, remote, remote_port)]; i != TW_NONE;
         i = tw_table[i].hash_next) {
        struct tcp_tw *tw = &tw_table[i];
        if (tw->local == local && tw->local_port == local_port && tw->remote == remote &&
            tw->remote_port == remote_port)
            return tw;
    }
    return NULL;
}

struct tcp_tw *tcp_tw_add(const struct tcp_tw *from)
{
    tw_setup();
    struct tcp_tw *old = tcp_tw_lookup(from->local, from->local_port, from->remote,
                                       from->remote_port);
    if (old != NULL)
        tcp_tw_remove(old);                     /* (can't be: the socket had the tuple) */
    if (tw_free == TW_NONE) {
        KASSERT(tw_oldest != TW_NONE);
        tcp_stats.time_wait_evicted++;
        tcp_tw_remove(&tw_table[tw_oldest]);
    }
    int16_t index = tw_free;
    struct tcp_tw *tw = &tw_table[index];
    tw_free = tw->hash_next;
    *tw = *from;
    tw->used = true;
    tw->bucket = (uint16_t)tw_bucket(tw->local, tw->local_port, tw->remote, tw->remote_port);
    tw->hash_next = tw_hash[tw->bucket];
    tw_hash[tw->bucket] = index;
    age_push_young(tw);
    tw_count++;
    return tw;
}

/* A repeated FIN: the peer did not get our last ACK. 2 x MSL again from
 * now (RFC 9293 3.10.7.4, TIME_WAIT: "restart the 2 MSL timeout"). */
void tcp_tw_restart(struct tcp_tw *tw, uint64_t expires)
{
    tw->expires = expires;
    age_unlink(tw);
    age_push_young(tw);
}

uint64_t tcp_tw_expire(uint64_t now)
{
    while (tw_oldest != TW_NONE && tw_table[tw_oldest].expires <= now)
        tcp_tw_remove(&tw_table[tw_oldest]);
    return tw_oldest != TW_NONE ? tw_table[tw_oldest].expires : UINT64_MAX;
}

void tcp_tw_clear(void)
{
    while (tw_oldest != TW_NONE)
        tcp_tw_remove(&tw_table[tw_oldest]);
}

size_t tcp_tw_count(void)
{
    return tw_count;
}

/* The test clock stopped (tcp.c, tcp_test_clock_stop): every expiry and
 * TSval moves from the test's time `was` to uptime `now`, as a socket's. */
void tcp_tw_rebase(uint64_t was, uint64_t now)
{
    for (int16_t i = tw_oldest; i != TW_NONE; i = tw_table[i].newer) {
        struct tcp_tw *tw = &tw_table[i];
        tw->expires = now + (tw->expires > was ? tw->expires - was : 1);
        tw->ts_offset += (uint32_t)was - (uint32_t)now;
        tw->challenge_start = tw->oow_start = 0;
    }
}

bool tcp_tw_port_used(uint32_t address, uint16_t port)
{
    for (int16_t i = tw_oldest; i != TW_NONE; i = tw_table[i].newer) {
        const struct tcp_tw *tw = &tw_table[i];
        if (tw->local_port == port &&
            (address == 0 || tw->local == 0 || tw->local == address))
            return true;
    }
    return false;
}

size_t tcp_tw_list(struct socket_info *out, size_t max, bool root, uint32_t uid)
{
    size_t count = 0;
    for (int16_t i = tw_oldest; i != TW_NONE; i = tw_table[i].newer) {
        const struct tcp_tw *tw = &tw_table[i];
        if (!root && tw->uid != uid)
            continue;
        if (count < max) {
            struct socket_info *info = &out[count];
            memset(info, 0, sizeof *info);
            info->type = SOCKET_STREAM;
            info->state = SOCKET_STATE_TIME_WAIT;
            info->local = (struct socket_address){ tw->local, tw->local_port, 0 };
            info->remote = (struct socket_address){ tw->remote, tw->remote_port, 0 };
            info->uid = tw->uid;
            info->flags = SOCKET_INFO_ORPHAN;
        }
        count++;
    }
    return count;
}

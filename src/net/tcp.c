/*
 * tcp.c - TCP (RFC 9293): the state machine, segments arriving, timers,
 * closing. tcp_out.c sends.
 *
 * THE STATES (a connection's life; SOCKET_STATE_* in abi/socket.h):
 *
 *   active open  CLOSED -SYN-> SYN_SENT -SYN+ACK/ACK-> ESTABLISHED
 *   passive      LISTEN -SYN/SYN+ACK-> SYN_RECEIVED (a child) -ACK-> ESTABLISHED
 *   both at once SYN_SENT -SYN/SYN+ACK-> SYN_RECEIVED -ACK-> ESTABLISHED
 *   we close     ESTABLISHED -FIN-> FIN_WAIT_1 -ACK-> FIN_WAIT_2 -FIN/ACK-> TIME_WAIT
 *   they close   ESTABLISHED -FIN/ACK-> CLOSE_WAIT -FIN-> LAST_ACK -ACK-> CLOSED
 *   both at once FIN_WAIT_1 -FIN/ACK-> CLOSING -ACK-> TIME_WAIT
 *   TIME_WAIT lasts 2 x MSL (60 s), so stray segments of this connection
 *   die before the same addresses and ports can be used again.
 *
 * A SEGMENT ARRIVES (RFC 9293 3.10.7.4, in this order):
 *   1. is its sequence number inside our receive window? If not: answer
 *      with an ACK (it is a duplicate, or a probe) and drop it;
 *   2. RST: only exactly at rcv_nxt does it reset the connection; in the
 *      window but elsewhere, a "challenge ACK" asks the sender to prove
 *      it (RFC 5961): a blind attacker who guesses a sequence number
 *      somewhere in the window can't kill the connection;
 *   3. SYN in a synchronized state, in the window or not: also a
 *      challenge ACK (RFC 5961 4) - checked before step 1, as RFC 5961
 *      4.2 says; challenge ACKs are limited per connection (see
 *      challenge_allowed for why not system-wide); in TIME_WAIT a
 *      provably new SYN for a listener may end it instead (K1060,
 *      below);
 *   4. ACK: frees acknowledged data, measures the round trip, grows the
 *      congestion window - or counts duplicates (3 = a segment was
 *      lost: fast retransmit, NewReno fast recovery, RFC 6582); an ACK
 *      for something never sent is answered, not believed;
 *   5. data: into the receive buffer; pieces after a hole wait at their
 *      place (out-of-order queue, bounded) and are taken in when the
 *      hole fills; an immediate ACK for anything out of order;
 *   6. FIN: the stream from the other side ends.
 *
 * TIMESTAMPS (RFC 7323; K401). Our SYN always offers the option; a
 * SYN-ACK offers it back only when the peer's SYN carried it (a SYN
 * cookie's never: it can't be remembered), and a connection whose two
 * SYNs both carried it (ts_ok) sends it in every segment after: TSval
 * our millisecond clock plus a keyed per-connection offset (tcp_out.c),
 * TSecr the peer's last TSval we took (TS.Recent). Received:
 *   - every option is hostile: only kind 8 with length exactly 10 is a
 *     timestamp; another length, or one running past the header, is
 *     ignored as parse_options ignores any malformed option (a host that
 *     agreed to nothing skips them, as RFC 7323 3.2 asks);
 *   - on a ts_ok connection a segment without one, except an RST, is
 *     dropped without a word (RFC 7323 3.2's SHOULD; counted);
 *   - PAWS (5.3 R1): a TSval older than TS.Recent (in 32-bit sequence
 *     arithmetic), not an RST, is an old duplicate from a previous turn
 *     of the sequence space: dropped, answered with an ACK (rate limited,
 *     as out-of-window ones are). TS.Recent untouched for 24 days (5.5)
 *     no longer counts: our 1 ms clock could have wrapped half-way;
 *   - TS.Recent takes the TSval of an acceptable segment that is not
 *     older and starts at or before the ACK we last sent (4.3, R3);
 *   - RTT (4.1): every ACK of new data with a TSecr of ours that is not
 *     in the future and under TCP_RTO_MAX old gives a sample, weighted
 *     down by the samples a window gives (Appendix G, so rttvar doesn't
 *     shrink only because there are many); without timestamps, one timed
 *     segment a window as before (RFC 6298, Karn).
 * So an old duplicate from the previous turn of the 2^32 space - which
 * needs 2 GiB within the time a segment lingers, about 70 MB/s with our
 * 30 s MSL - is refused on a connection that agreed to timestamps.
 *
 * TIMERS (about every 10 ms, on the inet thread): retransmission (RFC
 * 6298: RTO from the smoothed RTT, doubling on every expiry; Karn: no
 * RTT samples from retransmitted segments), delayed ACK (40 ms; every
 * second full segment is ACKed at once), persist (zero window), keepalive,
 * TIME_WAIT and a child idle with nobody to accept it. Their clock is
 * tcp_now(): uptime, or a kernel test's clock (inet.h, K36).
 *
 * SYN FLOODS. A listener keeps at most its backlog of children, the
 * system TCP_HALF_OPEN_MAX half-open ones, and one remote address at most
 * TCP_PER_REMOTE_MAX children of a listener. A SYN that finds no room
 * gets a SYN COOKIE (below): a SYN-ACK whose sequence number proves, when
 * the client's ACK comes back, that we sent it. So a flood of fake SYNs,
 * which never answer, costs nothing and pushes nobody out, and a real
 * client gets in however many there are. A proven client that then
 * finds the queue full makes the oldest half-open connection give way
 * (its listener's, or any listener's when the system is out of sockets).
 *
 * TIME_WAIT WITHOUT A PROGRAM (K1059). A connection in TIME_WAIT that
 * its program let go of (or lets go of then) becomes a small record in
 * a table of its own (tcp_timewait.c says why) and its socket is freed:
 * the socket table's slot and the account's charge come back at once,
 * not a minute later. tw_input answers for the record as the socket
 * would: the repeated FIN ACKed again (and the 2 x MSL started again),
 * PAWS, RFC 1337, RFC 5961.
 *
 * A NEW SYN FOR A TIME_WAIT CONNECTION (K1060; RFC 6191, and RFC 1122
 * 4.2.2.13 before it). A SYN whose sequence number is beyond what the
 * old connection used - or, when both ends use timestamps, whose TSval
 * is newer - cannot belong to the old connection: TIME_WAIT ends and
 * the SYN goes to the listener, whose new connection starts its
 * sequence numbers beyond the old ones (the old snd_nxt + 65537, as
 * Linux's tcp_timewait_state_process does: no old duplicate of ours can
 * fall into the new window). With timestamps on both sides the TSval
 * alone decides (RFC 6191 2): an equal one is not newer, whatever the
 * sequence number. Any other SYN still gets a challenge ACK (RFC 5961
 * 4.2). Before K1060 every SYN did, and the client's answer, a reset,
 * was ignored (RFC 1337): the port could not be used again for 60 s.
 *
 * The sequence test alone holds for half of the sequence space, so it
 * does NOT keep a blind attacker out: a spoofed SYN with a random number
 * passes it about one time in two. What bounds the harm (fresh review of
 * K1060): TIME_WAIT ends only when a listener is there to take the SYN
 * and the firewall and the scan guard let it through as a new
 * connection - as Linux's tcp_v4_rcv ends a timewait entry (TCP_TW_SYN)
 * only when it finds a listener. A client's TIME_WAIT (an ephemeral
 * port, no listener) is never ended by a SYN, and a SYN the firewall
 * drops leaves TIME_WAIT as it was.
 *
 * WHAT A CHILD COSTS (K154). Half-open: no buffers, a few hundred bytes,
 * and nothing against the listener's account - SOCKETS_PER_USER counts
 * it only once accepted, so a flood can't use up the account's sockets.
 * Established but not accepted yet: TCP_UNACCEPTED_BUFFER each way (8
 * KiB, not the socket's 256 KiB), grown at accept (socket.c); left idle
 * and unaccepted for TCP_UNACCEPTED_IDLE_MS, it is reset.
 */
#include "net/inet.h"
#include "net/net.h"
#include "net/firewall.h"
#include "net/fwguard.h"
#include "drivers/timer.h"
#include "mm/kheap.h"
#include "lib/sha256.h"
#include "lib/random.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/panic.h"

#define TCP_FIN     0x01
#define TCP_SYN     0x02
#define TCP_RST     0x04
#define TCP_PSH     0x08
#define TCP_ACK     0x10

#define TCP_SYNACK_RETRIES      3
#define TCP_KEEPALIVE_INTERVAL  75000
#define TCP_KEEPALIVE_PROBES    9
#define CHALLENGES_PER_SECOND   10

static uint32_t half_open_total;

struct segment {
    uint32_t source, destination;
    uint32_t seq, ack;
    uint16_t source_port, destination_port;
    uint16_t window;
    uint8_t  flags;
    const uint8_t *data;
    uint32_t length;                    /* data bytes                      */
    uint16_t mss;                       /* option; 0 = none                */
    int      wscale;                    /* option; -1 = none               */
    bool     ts;                        /* RFC 7323 option seen (K401)     */
    uint32_t tsval, tsecr;
    const uint8_t *raw;
    size_t   raw_length;
    uint8_t  adapter;                   /* it came in on (K422; tcp_input)  */
};

static uint32_t min32(uint32_t a, uint32_t b) { return a < b ? a : b; }
static uint32_t max32(uint32_t a, uint32_t b) { return a > b ? a : b; }

/* ------------------------------------------------------------ parsing -- */

static void parse_options(struct segment *seg, const uint8_t *o, size_t length)
{
    seg->mss = 0;
    seg->wscale = -1;
    seg->ts = false;
    seg->tsval = seg->tsecr = 0;
    for (size_t i = 0; i < length;) {
        uint8_t kind = o[i];
        if (kind == 0)
            break;
        if (kind == 1) {
            i++;
            continue;
        }
        if (i + 1 >= length || o[i + 1] < 2 || i + o[i + 1] > length)
            break;                              /* malformed: ignore the rest */
        uint8_t size = o[i + 1];
        if (kind == 2 && size == 4)
            seg->mss = be16(o + i + 2);
        else if (kind == 3 && size == 3)
            seg->wscale = o[i + 2] > 14 ? 14 : o[i + 2];   /* RFC 7323 2.3 */
        else if (kind == 8 && size == 10 && !seg->ts) {      /* RFC 7323 3.2 (the first) */
            seg->ts = true;
            seg->tsval = be32(o + i + 2);
            seg->tsecr = be32(o + i + 6);
        }
        i += size;
    }
}

static bool parse(struct segment *seg, uint32_t source, uint32_t destination,
                  const uint8_t *t, size_t length)
{
    if (length < TCP_HEADER)
        return false;
    size_t header = (size_t)(t[12] >> 4) * 4;
    if (header < TCP_HEADER || header > length)
        return false;
    if (inet_checksum(source, destination, IP_PROTO_TCP, t, length) != 0) {
        tcp_stats.bad_checksum++;    /* (no lock) */
        return false;
    }
    seg->source = source;
    seg->destination = destination;
    seg->source_port = be16(t);
    seg->destination_port = be16(t + 2);
    seg->seq = be32(t + 4);
    seg->ack = be32(t + 8);
    seg->flags = t[13] & 0x3F;
    seg->window = be16(t + 14);
    seg->data = t + header;
    seg->length = (uint32_t)(length - header);
    seg->raw = t;
    seg->raw_length = length;
    parse_options(seg, t + TCP_HEADER, header - TCP_HEADER);
    return seg->source_port != 0 && seg->destination_port != 0;
}

/* ----------------------------------------------------------- closing -- */

static void unlink_child(struct sock *s)
{
    struct tcp_conn *c = &s->tcp;
    struct sock *parent = c->parent;
    if (parent == NULL)
        return;
    list_remove(&c->child_node);
    if (c->state == SOCKET_STATE_SYN_RECEIVED) {
        parent->tcp.half_open_count--;
        half_open_total--;
    } else {
        parent->tcp.ready_count--;
    }
    c->parent = NULL;
}

/* The connection is over. Waiters learn `error` (0: a normal end). The
 * socket leaves the table - which may free it: don't touch it after. */
void tcp_enter_closed(struct sock *s, int error)
{
    struct tcp_conn *c = &s->tcp;
    unlink_child(s);                            /* (before the state changes) */
    c->state = SOCKET_STATE_CLOSED;
    c->t_rexmt = c->t_delack = c->t_persist = c->t_keep = c->t_2msl = c->t_accept = 0;
    if (error != 0)
        s->error = error;
    if (s->user_closed)
        sock_free_buffers(s);
    sock_wake(s);
    sock_table_remove(s);
}

void tcp_enter_time_wait(struct sock *s)
{
    struct tcp_conn *c = &s->tcp;
    c->state = SOCKET_STATE_TIME_WAIT;
    c->t_rexmt = c->t_persist = c->t_keep = c->t_delack = c->t_accept = 0;
    tcp_set_timer(s, &c->t_2msl, 2ull * tcp_msl_ms);
    if (s->user_closed)
        sock_free_buffers(s);
    sock_wake(s);
}

/* The tests: end every connection waiting out TIME_WAIT now, as if its
 * 2*MSL had passed. A leak check that measures across that minute would
 * otherwise see those sockets freed in the middle of it (K84). */
void tcp_end_time_wait_for_tests(void)
{
    uint64_t flags = spin_lock_irqsave(&inet_lock);
    list_for_each_safe(node, &sock_table) {
        struct sock *s = list_entry(node, struct sock, node);
        if (s->type != SOCKET_STREAM || s->tcp.state != SOCKET_STATE_TIME_WAIT)
            continue;
        kobject_get(&s->object);
        tcp_enter_closed(s, 0);
        kobject_put(&s->object);
    }
    tcp_tw_clear();                             /* K1059: and the records */
    spin_unlock_irqrestore(&inet_lock, flags);
}

/* K1060 (RFC 6191; Linux's tcp_timewait_state_process does the same):
 * is `seg` a SYN that can only start a NEW connection with the four
 * numbers of one in TIME_WAIT - its sequence number beyond the old
 * connection's (rcv_nxt), or, with timestamps on both sides, a newer
 * TSval - and not an old duplicate PAWS would refuse? */
static bool syn_ends_time_wait(bool ts_ok, uint32_t ts_recent, uint32_t rcv_nxt,
                               const struct segment *seg)
{
    if ((seg->flags & (TCP_SYN | TCP_RST | TCP_ACK | TCP_FIN)) != TCP_SYN)
        return false;
    /* With timestamps on both sides, the TSval alone (RFC 6191 2): older
     * is an old duplicate (PAWS), equal is not provably new. */
    if (ts_ok && seg->ts)
        return (int32_t)(seg->tsval - ts_recent) > 0;
    return SEQ_GT(seg->seq, rcv_nxt);
}

/* K1059: `s`, in TIME_WAIT and let go of by its program, becomes a
 * record (tcp_timewait.c) and leaves the table - which frees it, with
 * its slot and its account's charge. An ACK still owed is sent first.
 * The caller holds a reference. */
static void time_wait_to_record(struct sock *s)
{
    struct tcp_conn *c = &s->tcp;
    KASSERT(c->state == SOCKET_STATE_TIME_WAIT && s->user_closed);
    if (c->ack_now || c->t_delack != 0)
        tcp_send_ack(s);
    struct tcp_tw tw;
    memset(&tw, 0, sizeof tw);
    tw.local = s->local_address;
    tw.remote = s->remote_address;
    tw.local_port = s->local_port;
    tw.remote_port = s->remote_port;
    tw.snd_nxt = c->snd_nxt;
    tw.rcv_nxt = c->rcv_nxt;
    tw.ts_ok = c->ts_ok;
    tw.ts_offset = c->ts_offset;
    tw.ts_recent = c->ts_recent;
    tw.uid = s->uid;
    tw.window = tcp_window_field_now(s);
    tw.fw_adapter = s->fw_adapter;
    tw.expires = c->t_2msl != 0 ? c->t_2msl : tcp_now() + 2ull * tcp_msl_ms;
    tcp_tw_add(&tw);
    tcp_stats.time_wait_records++;
    tcp_enter_closed(s, 0);
}

size_t tcp_time_wait_records(void)
{
    uint64_t flags = spin_lock_irqsave(&inet_lock);
    size_t n = tcp_tw_count();
    spin_unlock_irqrestore(&inet_lock, flags);
    return n;
}

static bool synchronized(uint32_t state)
{
    return state != SOCKET_STATE_CLOSED && state != SOCKET_STATE_LISTEN &&
           state != SOCKET_STATE_SYN_SENT;
}

void tcp_abort(struct sock *s, int error)
{
    bool reset = synchronized(s->tcp.state) && s->tcp.state != SOCKET_STATE_TIME_WAIT;
    if (reset)
        tcp_send_rst_for(s);
    /* K497: what the peer still had in flight (or a late SYN-ACK, for a
     * connect given up) will find no socket; the guard must not count it
     * as a probe (fwguard.h, STRAGGLERS). */
    if (reset || s->tcp.state == SOCKET_STATE_SYN_SENT)
        fwguard_tcp_ended(s->local_address, s->local_port, s->remote_address, s->remote_port);
    tcp_enter_closed(s, error);
}

/* K1071: the connections of an address that went (ip.c, ADDRESSES THAT
 * WENT). Ended without a reset: the address is not ours any more, and a
 * segment from it would speak for whoever holds it next (the network
 * may give it to another machine at once). The peer finds out as for any
 * machine that left the network: its own retransmissions run out, or
 * the address's next holder answers with a reset. Listeners stay - one
 * bound to the address just hears nothing until it comes back, as with
 * the network switched off (netaccess.c) - and so does TIME_WAIT, which
 * has no program waiting and ends by itself. */
size_t tcp_address_gone(uint32_t address, int error)
{
    /* Back already (a link that blinked, the same lease again): its
     * connections live on. Looked at under net_lock, which every address
     * change holds: a change made of several steps in one hold (released
     * and set again) is seen whole. (It is let go before inet_lock is
     * taken: the two are never held together here.) */
    if (address != 0) {
        uint64_t net_flags = spin_lock_irqsave(&net_lock);
        bool back = ip_is_local(address);
        spin_unlock_irqrestore(&net_lock, net_flags);
        if (back)
            return 0;
    }
    size_t n = 0;
    uint64_t flags = spin_lock_irqsave(&inet_lock);
    list_for_each_safe(node, &sock_table) {
        struct sock *s = list_entry(node, struct sock, node);
        uint32_t state = s->tcp.state;
        if (s->type != SOCKET_STREAM || state == SOCKET_STATE_CLOSED ||
            state == SOCKET_STATE_LISTEN || state == SOCKET_STATE_TIME_WAIT ||
            s->local_address == 0)
            continue;
        if (address != 0 ? s->local_address != address
                         : ip_address_still_usable(s->local_address))
            continue;
        kobject_get(&s->object);
        tcp_stats.address_gone++;
        tcp_enter_closed(s, error);
        kobject_put(&s->object);
        n++;
    }
    spin_unlock_irqrestore(&inet_lock, flags);
    return n;
}

void tcp_shutdown_write(struct sock *s)
{
    struct tcp_conn *c = &s->tcp;
    if (c->fin_queued)
        return;
    if (c->state == SOCKET_STATE_ESTABLISHED)
        c->state = SOCKET_STATE_FIN_WAIT_1;
    else if (c->state == SOCKET_STATE_CLOSE_WAIT)
        c->state = SOCKET_STATE_LAST_ACK;
    else
        return;
    c->fin_queued = true;
    tcp_output(s);
}

/* The program closed its handle (inet_lock held). */
void tcp_user_close(struct sock *s)
{
    struct tcp_conn *c = &s->tcp;
    switch (c->state) {
    case SOCKET_STATE_LISTEN:
        /* Children nobody accepted are reset. */
        while (!list_empty(&c->half_open))
            tcp_abort(list_entry(c->half_open.next, struct sock, tcp.child_node), 0);
        while (!list_empty(&c->ready))
            tcp_abort(list_entry(c->ready.next, struct sock, tcp.child_node), 0);
        tcp_enter_closed(s, 0);
        break;
    case SOCKET_STATE_CLOSED:
    case SOCKET_STATE_SYN_SENT:
    case SOCKET_STATE_SYN_RECEIVED:
        tcp_abort(s, 0);
        break;
    case SOCKET_STATE_ESTABLISHED:
    case SOCKET_STATE_CLOSE_WAIT:
        /* Unread data: the peer must learn it was not delivered (RFC 2525
         * 2.17), so reset instead of the usual FIN. */
        if (c->rbuf_len > 0) {
            tcp_abort(s, 0);
            break;
        }
        tcp_shutdown_write(s);
        break;
    case SOCKET_STATE_FIN_WAIT_2:
        tcp_set_timer(s, &c->t_2msl, TCP_FIN_WAIT2_MS);
        break;
    case SOCKET_STATE_TIME_WAIT:
        time_wait_to_record(s);                 /* K1059: the socket goes now */
        break;
    default:                                    /* FIN_WAIT_1, CLOSING, LAST_ACK */
        break;
    }
}

/* ---------------------------------------------------------- listening -- */

/* The half-open child that has waited longest, of all listeners (the
 * heads of their queues are each one's oldest). NULL: none. */
static struct sock *oldest_half_open(void)
{
    struct sock *oldest = NULL;
    list_for_each(node, &sock_table) {
        struct sock *l = list_entry(node, struct sock, node);
        if (l->type != SOCKET_STREAM || l->tcp.state != SOCKET_STATE_LISTEN ||
            list_empty(&l->tcp.half_open))
            continue;
        struct sock *child = list_entry(l->tcp.half_open.next, struct sock, tcp.child_node);
        if (oldest == NULL || child->tcp.last_receive_ms < oldest->tcp.last_receive_ms)
            oldest = child;
    }
    return oldest;
}

/* How many of a listener's children come from `remote`: half-open, and
 * established (proven: the address is real) but not accepted yet. This
 * machine's own programs (loopback) are not strangers: never counted. */
static void count_from(struct sock *l, uint32_t remote, uint32_t *half, uint32_t *proven)
{
    *half = *proven = 0;
    if (ip_is_local(remote))
        return;
    list_for_each(node, &l->tcp.half_open)
        if (list_entry(node, struct sock, tcp.child_node)->remote_address == remote)
            (*half)++;
    list_for_each(node, &l->tcp.ready)
        if (list_entry(node, struct sock, tcp.child_node)->remote_address == remote)
            (*proven)++;
}

/* -------------------------------------------------------- SYN cookies --
 *
 * When there is no room for a half-open connection, the SYN-ACK's
 * sequence number carries what we would have kept (Bernstein's SYN
 * cookies, much as Linux makes them), and nothing is kept:
 *
 *   bits 31-27  the period (TCP_COOKIE_PERIOD_MS) it was made in, mod 32
 *   bits 26-24  the client's MSS, as an index into cookie_mss[]
 *   bits 23-0   HMAC-SHA256(the period's key; our address and port, the
 *               client's address, port and initial sequence number, the
 *               period), cut to 24 bits
 *
 * The client's ACK acknowledges cookie + 1 and carries its ISN + 1, so
 * both come back: the hash proves we made the cookie, the period that it
 * is fresh. A cookie is good in the period it was made and the next (64
 * to 128 s). Each period has its own key from the kernel's random source,
 * and only the last two are kept, so an older cookie fails for want of
 * its key. Cookies are looked at only while we have sent some lately;
 * otherwise an ACK to a listener gets its reset as before. A blind
 * attacker must guess 24 bits per try, and a wrong guess earns a reset
 * at most (rate limited).
 *
 * WHAT IS LOST. Of the SYN's options only the MSS is kept, rounded down
 * to one of eight sizes. No window scaling for such a connection (its
 * windows stay below 64 KiB each way), so the SYN-ACK doesn't offer it.
 * The stack does neither SACK nor timestamps, so nothing else is lost.
 * And cookies are used only when there is no room: normally a half-open
 * child is made and every option honoured. */
static const uint16_t cookie_mss[8] = { 536, 1200, 1360, 1400, 1440, 1460, 8960, 16344 };

static struct cookie_key {
    uint64_t period;
    bool     set;
    uint8_t  key[32];
} cookie_keys[2];                               /* by period & 1; inet_lock */
static uint64_t cookie_sent_ms;                 /* the last one; 0: never */

/* The key of `period`: NULL if it is gone or was never made (made now
 * if `make`).
 *
 * A key comes only from a READY generator (tcp_random_key; tcp_out.c,
 * SECRETS). When it can't be had, the period gets no key, and no cookies
 * go out (FAIL CLOSED: send_cookie drops the SYN). Not "keep the old
 * key": readiness never goes back, so a period without a key can only
 * come before the generator was first ready - when no older key exists
 * either - and a key made from an unseeded generator would let anyone
 * who can predict it forge connections past every limit above. Dropping
 * the SYN is what a full queue does anyway: the client sends it again. */
static const uint8_t *cookie_key(uint64_t period, bool make)
{
    struct cookie_key *k = &cookie_keys[period & 1];
    if (k->set && k->period == period)
        return k->key;
    if (!make)
        return NULL;
    if (!tcp_random_key(k->key, sizeof k->key))
        return NULL;                            /* (k unchanged: its old period stays) */
    k->period = period;
    k->set = true;
    return k->key;
}

void tcp_forget_cookie_keys(void)
{
    for (size_t i = 0; i < sizeof cookie_keys / sizeof cookie_keys[0]; i++) {
        secure_zero(cookie_keys[i].key, sizeof cookie_keys[i].key);
        cookie_keys[i].set = false;
    }
    cookie_sent_ms = 0;
}

static uint32_t cookie_hash(const uint8_t *key, const struct segment *seg, uint32_t irs,
                            uint64_t period)
{
    uint8_t message[20], hash[SHA256_SIZE];
    put_be32(message, seg->destination);
    put_be16(message + 4, seg->destination_port);
    put_be32(message + 6, seg->source);
    put_be16(message + 10, seg->source_port);
    put_be32(message + 12, irs);
    put_be32(message + 16, (uint32_t)period);
    hmac_sha256(key, 32, message, sizeof message, hash);
    return be32(hash) & 0xFFFFFF;
}

/* Answer the SYN `seg` with a cookie (`mtu`: the route's). */
static void send_cookie(struct sock *l, const struct segment *seg, uint32_t mtu)
{
    uint64_t now = tcp_now();
    uint64_t period = now / TCP_COOKIE_PERIOD_MS;
    uint16_t mss = seg->mss != 0 ? seg->mss : TCP_DEFAULT_MSS;
    uint32_t index = 0;
    while (index < 7 && cookie_mss[index + 1] <= mss)
        index++;
    const uint8_t *key = cookie_key(period, true);
    if (key == NULL) {
        tcp_stats.syn_dropped++;                /* fail closed: see cookie_key */
        tcp_stats.cookies_unready++;
        return;
    }
    uint32_t cookie = (uint32_t)(period & 31) << 27 | index << 24 |
                      cookie_hash(key, seg, seg->seq, period);
    tcp_send_syn_cookie(seg->destination, seg->destination_port, seg->source,
                        seg->source_port, cookie, seg->seq + 1,
                        (uint16_t)min32(l->rcvbuf_size, TCP_UNACCEPTED_BUFFER),
                        (uint16_t)min32(mtu - IP_HEADER - TCP_HEADER, 65535));
    cookie_sent_ms = now != 0 ? now : 1;
    tcp_stats.cookies_sent++;
}

/* Does the ACK `seg` answer a cookie of ours? Its MSS in *mss. */
static bool cookie_valid(const struct segment *seg, uint16_t *mss)
{
    uint64_t now = tcp_now();
    if (cookie_sent_ms == 0 || now - cookie_sent_ms >= 2ull * TCP_COOKIE_PERIOD_MS)
        return false;
    uint32_t cookie = seg->ack - 1;
    uint64_t period = now / TCP_COOKIE_PERIOD_MS;
    if ((cookie >> 27) != (period & 31)) {
        if (period == 0 || (cookie >> 27) != ((period - 1) & 31))
            return false;
        period--;
    }
    const uint8_t *key = cookie_key(period, false);
    if (key == NULL || (cookie & 0xFFFFFF) != cookie_hash(key, seg, seg->seq - 1, period))
        return false;
    *mss = cookie_mss[(cookie >> 24) & 7];
    return true;
}

static void synchronized_input(struct sock *s, const struct segment *seg);
static void listen_input(struct sock *l, const struct segment *seg, const uint32_t *isn_floor);

/* A cookie came back: the connection its SYN would have made is made
 * now and handed the ACK (which may carry data). False: not a cookie. */
static bool cookie_ack(struct sock *l, const struct segment *seg)
{
    struct tcp_conn *lc = &l->tcp;
    uint16_t mss;
    if (!cookie_valid(seg, &mss)) {
        if (cookie_sent_ms != 0)
            tcp_stats.cookies_refused++;
        return false;
    }
    tcp_stats.cookies_accepted++;
    /* (A cookie answers a SYN that was admitted; the grants may have
     * changed since - and a cookie is only a hash. K1071.) */
    if (!sock_listener_admits(l, seg->adapter, seg->source, seg->source_port)) {
        tcp_stats.agent_syn_refused++;
        return true;                            /* dropped, no reset */
    }
    uint32_t half, proven;
    count_from(l, seg->source, &half, &proven);
    if (lc->ready_count >= lc->backlog || proven >= TCP_PER_REMOTE_MAX) {
        /* No room for it even now: dropped, as its SYN would have been.
         * The client sends this ACK (or its first data, with the same
         * sequence number) again, and may find room then. */
        tcp_stats.syn_dropped++;
        if (proven >= TCP_PER_REMOTE_MAX)
            tcp_stats.remote_limited++;
        return true;
    }
    /* A proven client before the unproven: the oldest half-open one gives
     * way - of this listener when its queue is full... */
    if (lc->half_open_count + lc->ready_count >= lc->backlog && lc->half_open_count > 0)
        tcp_enter_closed(list_entry(lc->half_open.next, struct sock, tcp.child_node), 0);
    uint32_t source, mtu;
    if (ip_route(seg->source, &source, &mtu) < 0)
        return true;
    struct sock *child = sock_new_child(l);
    if (child == NULL) {
        /* ...or of any listener, when the system is out of sockets. */
        struct sock *oldest = oldest_half_open();
        if (oldest != NULL) {
            tcp_enter_closed(oldest, 0);
            child = sock_new_child(l);
        }
    }
    if (child == NULL) {
        tcp_stats.syn_dropped++;
        return true;
    }
    struct tcp_conn *c = &child->tcp;
    uint32_t cookie = seg->ack - 1;
    child->local_address = seg->destination;
    child->remote_address = seg->source;
    child->remote_port = seg->source_port;
    child->mtu = mtu;
    child->fw_adapter = seg->adapter;           /* K422: its SYN's adapter */
    if (tcp_prepare(child) < 0) {               /* (no ISN key: never, past listen) */
        tcp_stats.syn_dropped++;
        kobject_put(&child->object);            /* not in the table: freed */
        return true;
    }
    /* As if its SYN had made it and our SYN-ACK had just gone out. */
    c->iss = c->snd_una = c->recover = cookie;
    c->snd_nxt = c->snd_max = c->sbuf_seq = cookie + 1;
    c->irs = seg->seq - 1;
    c->rcv_nxt = seg->seq;
    c->rcv_adv = c->rcv_nxt + min32(l->rcvbuf_size, TCP_UNACCEPTED_BUFFER);
    c->peer_mss = mss;
    c->ws_ok = c->syn_ws = false;               /* not in the cookie: see above */
    c->ts_ok = c->syn_ts = false;               /* (K401: neither) */
    c->snd_wscale = c->rcv_wscale = 0;
    c->snd_wnd = c->max_snd_wnd = seg->window;
    c->snd_wl1 = seg->seq - 1;
    c->snd_wl2 = cookie;
    c->state = SOCKET_STATE_SYN_RECEIVED;
    c->parent = l;
    c->last_receive_ms = tcp_now();
    list_push_back(&lc->half_open, &c->child_node);
    lc->half_open_count++;
    half_open_total++;
    sock_table_add(child);
    tcp_stats.passive_opens++;
    synchronized_input(child, seg);             /* completes the handshake */
    kobject_put(&child->object);                /* the table holds it */
    return true;
}

/* A segment to a listener. A SYN makes a half-open child, answered with
 * SYN-ACK - or, with no room for one, gets a SYN cookie; an ACK may be a
 * cookie coming back. */
/* `isn_floor` (K1060): the SYN ended a TIME_WAIT connection, whose
 * sequence numbers the new one must start beyond; NULL: none. */
static void listen_input(struct sock *l, const struct segment *seg, const uint32_t *isn_floor)
{
    struct tcp_conn *lc = &l->tcp;
    if (seg->flags & TCP_RST)
        return;
    if (seg->flags & TCP_ACK) {
        if ((seg->flags & TCP_SYN) || !cookie_ack(l, seg))
            tcp_send_reset(seg->source, seg->destination, seg->raw, seg->raw_length);
        return;
    }
    if (!(seg->flags & TCP_SYN))
        return;
    /* An agent's listener: a peer its grants don't cover gets no answer
     * at all, as if a firewall had dropped its SYN (K1071). A SYN that
     * ended TIME_WAIT (isn_floor) was judged by tcp_input before that. */
    if (isn_floor == NULL &&
        !sock_listener_admits(l, seg->adapter, seg->source, seg->source_port)) {
        tcp_stats.agent_syn_refused++;
        return;
    }
    if (lc->ready_count >= lc->backlog) {
        tcp_stats.syn_dropped++;                /* nobody accepts: no room */
        return;
    }
    uint32_t half, proven;
    count_from(l, seg->source, &half, &proven);
    if (proven >= TCP_PER_REMOTE_MAX) {
        tcp_stats.syn_dropped++;                /* it has enough waiting already */
        tcp_stats.remote_limited++;
        return;
    }
    uint32_t source, mtu;
    if (ip_route(seg->source, &source, &mtu) < 0)
        return;
    /* No room for another half-open one - the listener's queue, the
     * system's, or this address's share is full (a flood?), or no socket
     * can be had: a cookie. A flood of those costs nothing and pushes
     * nobody out; the SYN's sender can't take what is ours to keep from
     * the listener's account either, as no socket is made. */
    bool full = lc->half_open_count + lc->ready_count >= lc->backlog ||
                half_open_total >= TCP_HALF_OPEN_MAX || half + proven >= TCP_PER_REMOTE_MAX;
    struct sock *child = full ? NULL : sock_new_child(l);
    if (child == NULL) {
        send_cookie(l, seg, mtu);
        return;
    }
    struct tcp_conn *c = &child->tcp;
    child->local_address = seg->destination;
    child->remote_address = seg->source;
    child->remote_port = seg->source_port;
    child->mtu = mtu;
    child->fw_adapter = seg->adapter;           /* K422: its SYN's adapter */
    if (tcp_prepare(child) < 0) {               /* (no ISN key: never, past listen) */
        tcp_stats.syn_dropped++;
        kobject_put(&child->object);
        return;
    }
    if (isn_floor != NULL && SEQ_LT(c->iss, *isn_floor)) {
        c->iss = *isn_floor;                    /* K1060: beyond the old one's */
        c->snd_una = c->snd_nxt = c->snd_max = c->iss;
        c->sbuf_seq = c->iss + 1;
        c->recover = c->iss;
    }
    c->irs = seg->seq;
    c->rcv_nxt = seg->seq + 1;
    c->peer_mss = seg->mss != 0 ? seg->mss : TCP_DEFAULT_MSS;
    c->syn_ws = c->ws_ok = seg->wscale >= 0;
    c->snd_wscale = c->ws_ok ? (uint8_t)seg->wscale : 0;
    if (!c->ws_ok)
        c->rcv_wscale = 0;
    /* K401: its SYN offered timestamps - our SYN-ACK agrees. */
    c->syn_ts = c->ts_ok = seg->ts;
    c->ts_recent = seg->tsval;
    c->ts_recent_at = tcp_now();
    c->snd_wnd = seg->window;
    c->max_snd_wnd = seg->window;
    c->snd_wl1 = seg->seq;
    c->snd_wl2 = c->iss;
    c->state = SOCKET_STATE_SYN_RECEIVED;
    c->parent = l;
    c->last_receive_ms = tcp_now();             /* its age, for oldest_half_open */
    list_push_back(&lc->half_open, &c->child_node);
    lc->half_open_count++;
    half_open_total++;
    sock_table_add(child);
    kobject_put(&child->object);                /* the table holds it */
    tcp_stats.passive_opens++;
    tcp_send_syn(child);
}

/* ---------------------------------------------------------- SYN_SENT -- */

static void syn_sent_input(struct sock *s, const struct segment *seg)
{
    struct tcp_conn *c = &s->tcp;
    bool ack = seg->flags & TCP_ACK;
    if (ack && (SEQ_LEQ(seg->ack, c->iss) || SEQ_GT(seg->ack, c->snd_max))) {
        if (!(seg->flags & TCP_RST))
            tcp_send_reset(seg->source, seg->destination, seg->raw, seg->raw_length);
        return;
    }
    if (seg->flags & TCP_RST) {
        if (ack)                                /* (else it can't be trusted) */
            tcp_enter_closed(s, -ECONNREFUSED);
        return;
    }
    if (!(seg->flags & TCP_SYN))
        return;
    c->irs = seg->seq;
    c->rcv_nxt = seg->seq + 1;
    c->peer_mss = seg->mss != 0 ? seg->mss : TCP_DEFAULT_MSS;
    c->ws_ok = seg->wscale >= 0;
    c->snd_wscale = c->ws_ok ? (uint8_t)seg->wscale : 0;
    /* K401: our SYN offered timestamps; the peer's SYN answers. */
    c->ts_ok = seg->ts;
    c->ts_recent = seg->tsval;
    c->ts_recent_at = tcp_now();
    c->snd_wnd = seg->window;                   /* a SYN's window is never scaled */
    c->max_snd_wnd = seg->window;
    c->snd_wl1 = seg->seq;
    c->snd_wl2 = seg->ack;
    if (ack) {
        c->snd_una = seg->ack;
        if (c->timing && SEQ_GT(seg->ack, c->timed_seq)) {
            uint32_t r = (uint32_t)(tcp_now() - c->timed_at);
            c->srtt8 = max32(r, 1) << 3;
            c->rttvar4 = max32(r, 1) << 1;
            c->rto = max32(c->srtt8 / 8 + c->rttvar4, TCP_RTO_MIN);
            c->have_rtt = true;
        }
        c->timing = false;
        c->rcv_adv = c->rcv_nxt + min32(s->rcvbuf_size, 65535);
        tcp_established(s);
        c->ack_now = true;
        sock_wake(s);
    } else {
        /* Simultaneous open: both sent a SYN. Answer with SYN-ACK. */
        c->state = SOCKET_STATE_SYN_RECEIVED;
        c->syn_ws = c->ws_ok;
        c->syn_ts = c->ts_ok;
        c->snd_nxt = c->iss;
        c->backoff = 0;
    }
    tcp_output(s);
}

/* ------------------------------------------------------- acknowledging -- */

/* One RTT sample `r` (ms), one of `weight` this window (RFC 7323
 * Appendix G: with timestamps a window gives many samples; each counts
 * 1/weight, so the averages move as fast as with one a window). */
static void rtt_sample(struct tcp_conn *c, uint32_t r, uint32_t weight)
{
    if (r == 0)
        r = 1;
    if (weight == 0)
        weight = 1;
    if (!c->have_rtt) {
        c->srtt8 = r << 3;
        c->rttvar4 = r << 1;
        c->have_rtt = true;
    } else {
        int32_t delta = (int32_t)r - (int32_t)(c->srtt8 >> 3);
        c->srtt8 = (uint32_t)((int32_t)c->srtt8 + delta / (int32_t)weight);
        int32_t magnitude = delta < 0 ? -delta : delta;
        c->rttvar4 = (uint32_t)((int32_t)c->rttvar4 +
                                (magnitude - (int32_t)(c->rttvar4 >> 2)) / (int32_t)weight);
    }
    uint32_t rto = (c->srtt8 >> 3) + max32(c->rttvar4, 1);
    c->rto = rto < TCP_RTO_MIN ? TCP_RTO_MIN : rto > TCP_RTO_MAX ? TCP_RTO_MAX : rto;
}

/* Challenge ACKs (RFC 5961 3.2, 4.2, 5.2) at most CHALLENGES_PER_SECOND
 * a second PER CONNECTION. RFC 5961 section 7 also suggests a limit for
 * the whole system; none is kept, on purpose: a shared counter is a side
 * channel - an off-path attacker who fills it and counts the challenge
 * ACKs it still gets learns whether a guessed connection exists and
 * where its window is (CVE-2016-5696, against exactly such a global
 * limit). Per connection, each limit only ever answers that
 * connection's own peer. */
static bool challenge_allowed(struct tcp_conn *c)
{
    uint64_t now = tcp_now();
    if (now - c->challenge_start >= 1000) {
        c->challenge_start = now;
        c->challenges = 0;
    }
    return ++c->challenges <= CHALLENGES_PER_SECOND;
}

static void challenge_ack(struct sock *s)
{
    if (challenge_allowed(&s->tcp)) {
        tcp_stats.challenge_acks++;
        tcp_send_ack(s);
    }
}

/* "That's not in my window" (RFC 9293 3.10.7.4): an ACK - at most
 * TCP_ACKS_PER_S a second per connection. Unlimited, a forged segment
 * could make two machines answer each other's ACKs forever. */
static void out_of_window_ack(struct sock *s)
{
    struct tcp_conn *c = &s->tcp;
    uint64_t now = tcp_now();
    if (c->oow_start == 0 || now - c->oow_start >= 1000) {
        c->oow_start = now;
        c->oow_acks = 0;
    }
    if (++c->oow_acks > TCP_ACKS_PER_S) {
        tcp_stats.acks_limited++;
        return;
    }
    tcp_send_ack(s);
}

/* New data acknowledged: congestion control (RFC 5681, 6582). */
static void on_new_ack(struct sock *s, uint32_t acked)
{
    struct tcp_conn *c = &s->tcp;
    if (c->in_recovery) {
        if (SEQ_GT(c->snd_una, c->recover)) {   /* a full ACK: recovery over */
            uint32_t flight = c->snd_max - c->snd_una;
            c->cwnd = min32(c->ssthresh, max32(flight, c->mss) + c->mss);
            c->in_recovery = false;
            c->dupacks = 0;
        } else {                                /* partial: the next hole */
            tcp_retransmit_first(s);
            c->cwnd = c->cwnd > acked ? c->cwnd - acked : 0;
            if (acked >= c->mss)
                c->cwnd += c->mss;
            c->cwnd = max32(c->cwnd, c->mss);
            tcp_set_timer(s, &c->t_rexmt, c->rto);
        }
        return;
    }
    c->dupacks = 0;
    if (c->cwnd < c->ssthresh)
        c->cwnd += min32(acked, c->mss);                        /* slow start */
    else
        c->cwnd += max32((uint32_t)c->mss * c->mss / max32(c->cwnd, 1), 1);
    if (c->cwnd > (1u << 30))
        c->cwnd = 1u << 30;
}

/* The third duplicate ACK: a segment was lost, the ones after it came. */
static void on_dupack(struct sock *s)
{
    struct tcp_conn *c = &s->tcp;
    c->dupacks++;
    if (c->in_recovery) {
        c->cwnd += c->mss;                      /* one more left the network */
        return;
    }
    if (c->dupacks != 3 || !SEQ_GT(c->snd_una, c->recover))
        return;                                 /* RFC 6582 3.2 step 2 */
    uint32_t flight = c->snd_max - c->snd_una;
    c->ssthresh = max32(flight / 2, 2u * c->mss);
    c->recover = c->snd_max - 1;
    c->in_recovery = true;
    tcp_stats.fast_retransmits++;
    tcp_retransmit_first(s);
    c->cwnd = c->ssthresh + 3u * c->mss;
}

/* Step 4 for a synchronized connection. False if it ended. */
static bool process_ack(struct sock *s, const struct segment *seg)
{
    struct tcp_conn *c = &s->tcp;
    uint32_t ack = seg->ack;
    uint32_t window = (uint32_t)seg->window << (c->ws_ok ? c->snd_wscale : 0);
    bool window_update = SEQ_LT(c->snd_wl1, seg->seq) ||
                         (c->snd_wl1 == seg->seq && SEQ_LEQ(c->snd_wl2, ack));

    if (SEQ_GT(ack, c->snd_max)) {              /* acknowledges the unsent */
        out_of_window_ack(s);
        return false;
    }
    if (SEQ_LT(ack, c->snd_una - c->max_snd_wnd)) {
        challenge_ack(s);                       /* RFC 5961 5.2 */
        return false;
    }
    bool fin_acked = false;
    if (SEQ_GT(ack, c->snd_una)) {
        uint32_t acked = ack - c->snd_una;
        /* K401, RFC 7323 4.1: the TSecr of an ACK of new data is when we
         * sent what it answers - a sample per ACK, retransmissions too
         * (the peer echoes the segment that moved its ACK on, 4.3). A
         * TSecr in the future, or older than RTO_MAX, is no sample. */
        uint32_t r = c->ts_ok && seg->ts ? tcp_ts_value(c) - seg->tsecr : UINT32_MAX;
        if (r <= TCP_RTO_MAX) {
            uint32_t flight = c->snd_max - c->snd_una;
            rtt_sample(c, r, flight / (2u * c->mss));
            c->timing = false;
        } else if (c->timing && SEQ_GT(ack, c->timed_seq)) {
            rtt_sample(c, (uint32_t)(tcp_now() - c->timed_at), 1);
            c->timing = false;
        }
        if (SEQ_GT(ack, c->sbuf_seq)) {
            uint32_t n = min32(ack - c->sbuf_seq, c->sbuf_len);
            c->sbuf_head = c->sbuf_size ? (c->sbuf_head + n) % c->sbuf_size : 0;
            c->sbuf_len -= n;
            c->sbuf_seq += n;
            if (n > 0)
                sock_wake(s);                   /* room to send */
        }
        fin_acked = c->fin_queued && c->sbuf_len == 0 && ack == c->sbuf_seq + 1;
        c->snd_una = ack;
        if (SEQ_LT(c->snd_nxt, c->snd_una))
            c->snd_nxt = c->snd_una;
        c->backoff = 0;
        on_new_ack(s, acked);
        if (c->snd_una == c->snd_max)
            c->t_rexmt = 0;
        else if (!c->in_recovery)
            tcp_set_timer(s, &c->t_rexmt, c->rto);
    } else if (ack == c->snd_una && seg->length == 0 && !(seg->flags & (TCP_SYN | TCP_FIN)) &&
               window == c->snd_wnd && c->snd_una != c->snd_max) {
        on_dupack(s);
    }
    if (window_update) {
        c->snd_wnd = window;
        c->snd_wl1 = seg->seq;
        c->snd_wl2 = ack;
        c->max_snd_wnd = max32(c->max_snd_wnd, window);
        if (window > 0) {
            c->t_persist = 0;
            c->persist_backoff = 0;
        }
    }
    if (!fin_acked)
        return true;
    switch (c->state) {
    case SOCKET_STATE_FIN_WAIT_1:
        c->state = SOCKET_STATE_FIN_WAIT_2;
        if (s->user_closed)
            tcp_set_timer(s, &c->t_2msl, TCP_FIN_WAIT2_MS);
        sock_wake(s);
        return true;
    case SOCKET_STATE_CLOSING:
        tcp_enter_time_wait(s);
        return true;
    case SOCKET_STATE_LAST_ACK:
        tcp_enter_closed(s, 0);
        return false;
    default:
        return true;
    }
}

/* ---------------------------------------------------------------- data -- */

static void ring_put(struct tcp_conn *c, uint32_t offset, const uint8_t *data, uint32_t length)
{
    uint32_t at = (c->rbuf_head + c->rbuf_len + offset) % c->rbuf_size;
    uint32_t first = min32(c->rbuf_size - at, length);
    memcpy(c->rbuf + at, data, first);
    memcpy(c->rbuf, data + first, length - first);
}

/* Remember [start, end) as received beyond a hole, merged with its
 * neighbours. When the list is full the piece is just not remembered:
 * the sender will send it again. */
static void ooo_add(struct tcp_conn *c, uint32_t start, uint32_t end)
{
    /* The pieces are kept apart (never touching), so taking in each
     * one that touches [start, end) can't make it touch another. */
    for (uint32_t i = 0; i < c->ooo_count;) {
        struct tcp_range *r = &c->ooo[i];
        if (SEQ_LEQ(start, r->end) && SEQ_GEQ(end, r->start)) {
            if (SEQ_LT(r->start, start))
                start = r->start;
            if (SEQ_GT(r->end, end))
                end = r->end;
            c->ooo[i] = c->ooo[--c->ooo_count];
            continue;
        }
        i++;
    }
    if (c->ooo_count < TCP_OOO_MAX)
        c->ooo[c->ooo_count++] = (struct tcp_range){ start, end };
}

/* rcv_nxt moved: pieces it reached join the in-order data. */
static bool ooo_take(struct sock *s)
{
    struct tcp_conn *c = &s->tcp;
    bool filled = false;
    for (uint32_t i = 0; i < c->ooo_count;) {
        struct tcp_range *r = &c->ooo[i];
        if (SEQ_GT(r->start, c->rcv_nxt)) {
            i++;
            continue;
        }
        if (SEQ_GT(r->end, c->rcv_nxt)) {
            uint32_t grow = r->end - c->rcv_nxt;
            c->rbuf_len += grow;
            s->bytes_received += grow;
            netlog_count_in(s, grow, s->remote_address);    /* G7b: per app (netlog.h) */
            c->rcv_nxt = r->end;
            filled = true;
        }
        c->ooo[i] = c->ooo[--c->ooo_count];
        i = 0;                                  /* rcv_nxt moved: from the top */
    }
    return filled;
}

static void process_fin(struct sock *s)
{
    struct tcp_conn *c = &s->tcp;
    c->rcv_nxt++;
    c->fin_received = true;
    c->fin_early = false;
    c->ack_now = true;
    switch (c->state) {
    case SOCKET_STATE_ESTABLISHED:
        c->state = SOCKET_STATE_CLOSE_WAIT;
        break;
    case SOCKET_STATE_FIN_WAIT_1:
        if (c->fin_queued && c->snd_una == c->sbuf_seq + c->sbuf_len + 1) {
            tcp_send_ack(s);
            tcp_enter_time_wait(s);
        } else {
            c->state = SOCKET_STATE_CLOSING;
        }
        break;
    case SOCKET_STATE_FIN_WAIT_2:
        tcp_send_ack(s);
        tcp_enter_time_wait(s);
        break;
    default:
        break;
    }
    sock_wake(s);
}

/* Steps 5 and 6. False if the connection ended. */
static bool receive_data(struct sock *s, const struct segment *seg)
{
    struct tcp_conn *c = &s->tcp;
    uint32_t state = c->state;
    bool fin = seg->flags & TCP_FIN;
    if (seg->length == 0 && !fin)
        return true;
    if (state != SOCKET_STATE_ESTABLISHED && state != SOCKET_STATE_FIN_WAIT_1 &&
        state != SOCKET_STATE_FIN_WAIT_2)
        return true;                            /* their FIN came already */
    if (s->user_closed && seg->length > 0) {
        tcp_abort(s, 0);                        /* nobody will ever read it */
        return false;
    }
    if (c->rbuf == NULL)
        return true;
    uint32_t seq = seg->seq, length = seg->length;
    const uint8_t *data = seg->data;
    uint32_t fin_at = seq + length;
    if (SEQ_LT(seq, c->rcv_nxt)) {              /* already have the start */
        uint32_t skip = min32(c->rcv_nxt - seq, length);
        seq += skip;
        data += skip;
        length -= skip;
    }
    uint32_t right = c->rcv_nxt + (c->rbuf_size - c->rbuf_len);
    if (SEQ_GT(seq + length, right)) {          /* beyond the window */
        length = SEQ_LT(seq, right) ? right - seq : 0;
        fin = false;
    }
    if (length > 0) {
        uint32_t offset = seq - c->rcv_nxt;
        ring_put(c, offset, data, length);
        if (offset == 0) {
            c->rcv_nxt += length;
            c->rbuf_len += length;
            s->bytes_received += length;
            netlog_count_in(s, length, s->remote_address);  /* G7b: per app (netlog.h) */
            bool filled = ooo_take(s);
            if (filled || ++c->delack_segments >= 2)
                c->ack_now = true;
            else if (c->t_delack == 0)
                tcp_set_timer(s, &c->t_delack, TCP_DELACK_MS);
        } else {
            ooo_add(c, seq, seq + length);
            tcp_stats.ooo_segments++;
            c->ack_now = true;                  /* a duplicate ACK: "hole here" */
        }
        sock_wake(s);
    }
    if (fin && SEQ_GT(fin_at, c->rcv_nxt)) {
        c->fin_early = true;
        c->fin_seq = fin_at;
        c->ack_now = true;
    } else if (fin && fin_at == c->rcv_nxt) {
        process_fin(s);
        return c->state != SOCKET_STATE_CLOSED;
    }
    if (c->fin_early && c->fin_seq == c->rcv_nxt)
        process_fin(s);
    return true;
}

/* -------------------------------------------------- synchronized states -- */

static bool acceptable(const struct tcp_conn *c, const struct segment *seg, uint32_t window)
{
    uint32_t length = seg->length + ((seg->flags & TCP_SYN) ? 1 : 0) +
                      ((seg->flags & TCP_FIN) ? 1 : 0);
#define IN_WINDOW(x) (SEQ_LEQ(c->rcv_nxt, (x)) && SEQ_LT((x), c->rcv_nxt + window))
    if (length == 0)
        return window == 0 ? seg->seq == c->rcv_nxt : IN_WINDOW(seg->seq);
    if (window == 0)
        return false;
    return IN_WINDOW(seg->seq) || IN_WINDOW(seg->seq + length - 1);
#undef IN_WINDOW
}

/* RFC 7323 5.3 R1 (K401): is `seg`'s TSval older than TS.Recent - an old
 * duplicate? TS.Recent unrefreshed for TCP_PAWS_IDLE_MS (5.5: 24 days, a
 * 1 ms clock's half turn) is no longer valid: then the segment is not
 * refused, and its TSval is TS.Recent from now on. */
#define TCP_PAWS_IDLE_MS (24ull * 24 * 3600 * 1000)

static bool paws_rejects(struct tcp_conn *c, const struct segment *seg)
{
    if ((int32_t)(seg->tsval - c->ts_recent) >= 0)
        return false;
    uint64_t now = tcp_now();
    if (now - c->ts_recent_at > TCP_PAWS_IDLE_MS) {
        c->ts_recent = seg->tsval;
        c->ts_recent_at = now;
        return false;
    }
    return true;
}

/* SYN_RECEIVED: the handshake's last ACK. False if it was refused. */
static bool complete_handshake(struct sock *s, const struct segment *seg)
{
    struct tcp_conn *c = &s->tcp;
    if (!(SEQ_LT(c->snd_una, seg->ack) && SEQ_LEQ(seg->ack, c->snd_max))) {
        tcp_send_reset(seg->source, seg->destination, seg->raw, seg->raw_length);
        return false;
    }
    /* A listener's child: small buffers until a program accepts it. */
    int err = c->parent != NULL
            ? sock_alloc_buffers_sized(s, min32(s->sndbuf_size, TCP_UNACCEPTED_BUFFER),
                                       min32(s->rcvbuf_size, TCP_UNACCEPTED_BUFFER))
            : sock_alloc_buffers(s);
    if (err < 0) {
        tcp_abort(s, -ENOBUFS);                 /* no memory: refuse politely */
        return false;
    }
    if (c->timing && SEQ_GT(seg->ack, c->timed_seq))
        rtt_sample(c, (uint32_t)(tcp_now() - c->timed_at), 1);
    c->timing = false;
    c->snd_una = seg->ack;
    c->snd_wnd = (uint32_t)seg->window << (c->ws_ok ? c->snd_wscale : 0);
    c->max_snd_wnd = c->snd_wnd;
    c->snd_wl1 = seg->seq;
    c->snd_wl2 = seg->ack;
    tcp_established(s);
    struct sock *parent = c->parent;
    if (parent != NULL) {
        list_remove(&c->child_node);
        parent->tcp.half_open_count--;
        half_open_total--;
        list_push_back(&parent->tcp.ready, &c->child_node);
        parent->tcp.ready_count++;
        tcp_set_timer(s, &c->t_accept, TCP_UNACCEPTED_IDLE_MS);
        sock_wake(parent);
    }
    sock_wake(s);
    return true;
}

static void synchronized_input(struct sock *s, const struct segment *seg)
{
    struct tcp_conn *c = &s->tcp;
    /* A repeated SYN while we are half open: our SYN-ACK was lost. */
    if (c->state == SOCKET_STATE_SYN_RECEIVED && (seg->flags & TCP_SYN) &&
        !(seg->flags & TCP_ACK) && seg->seq == c->irs) {
        c->snd_nxt = c->iss;
        tcp_send_syn(s);
        return;
    }
    /* Any other SYN on a synchronized connection, wherever its sequence
     * number falls (RFC 5961 4.2: "irrespective of the sequence number"):
     * a challenge ACK, and the SYN is dropped. A real peer that lost the
     * connection answers it with a reset at exactly rcv_nxt; a blind
     * attacker learns nothing and kills nothing. (With RST also set, the
     * RST rules below decide.) */
    if ((seg->flags & (TCP_SYN | TCP_RST)) == TCP_SYN) {
        challenge_ack(s);
        return;
    }
    /* K401, RFC 7323: timestamps before the window (TIMESTAMPS above). */
    if (c->ts_ok && !(seg->flags & TCP_RST)) {
        if (!seg->ts) {
            tcp_stats.ts_missing_dropped++;     /* 3.2: dropped, no answer */
            return;
        }
        if (paws_rejects(c, seg)) {
            tcp_stats.paws_dropped++;           /* 5.3 R1: an ACK, then dropped */
            out_of_window_ack(s);
            return;
        }
    }
    uint32_t window = SEQ_GT(c->rcv_adv, c->rcv_nxt) ? c->rcv_adv - c->rcv_nxt : 0;
    struct segment trimmed = *seg;
    if (!acceptable(c, seg, window)) {
        if (window == 0 && seg->seq == c->rcv_nxt) {
            trimmed.length = 0;                 /* a closed window: ACK/RST only */
            trimmed.flags &= (uint8_t)~TCP_FIN;
        } else {
            if (!(seg->flags & TCP_RST)) {
                if (c->state == SOCKET_STATE_TIME_WAIT && (seg->flags & TCP_FIN))
                    tcp_set_timer(s, &c->t_2msl, 2ull * tcp_msl_ms);
                out_of_window_ack(s);
            }
            return;
        }
    }
    /* K401, RFC 7323 4.3 (R3): an acceptable segment's TSval becomes
     * TS.Recent when it is not older and starts at or before what we
     * last acknowledged. */
    if (c->ts_ok && seg->ts && (int32_t)(seg->tsval - c->ts_recent) >= 0 &&
        SEQ_LEQ(seg->seq, c->last_ack_sent)) {
        c->ts_recent = seg->tsval;
        c->ts_recent_at = tcp_now();
    }
    seg = &trimmed;
    if (seg->flags & TCP_RST) {
        tcp_stats.resets_in++;
        if (seg->seq != c->rcv_nxt) {
            challenge_ack(s);                   /* RFC 5961 3.2 */
            return;
        }
        if (c->state == SOCKET_STATE_TIME_WAIT)
            return;                             /* RFC 1337 */
        int error = c->state == SOCKET_STATE_SYN_RECEIVED ? (c->parent ? 0 : -ECONNREFUSED)
                  : (c->state == SOCKET_STATE_CLOSING || c->state == SOCKET_STATE_LAST_ACK) ? 0
                  : -ECONNRESET;
        tcp_enter_closed(s, error);
        return;
    }
    if (seg->flags & TCP_SYN) {
        challenge_ack(s);                       /* RFC 5961 4.2 (RST+SYN, not exact) */
        return;
    }
    if (!(seg->flags & TCP_ACK))
        return;
    c->last_receive_ms = tcp_now();
    c->keep_probes = 0;
    if (c->t_accept != 0)                       /* not accepted yet, but not idle */
        tcp_set_timer(s, &c->t_accept, TCP_UNACCEPTED_IDLE_MS);
    if (s->keepalive && c->state == SOCKET_STATE_ESTABLISHED)
        tcp_set_timer(s, &c->t_keep, tcp_keepalive_idle_ms);
    if (c->state == SOCKET_STATE_SYN_RECEIVED && !complete_handshake(s, seg))
        return;
    if (!process_ack(s, seg))
        return;
    if (!receive_data(s, seg))
        return;
    if (c->state != SOCKET_STATE_CLOSED)
        tcp_output(s);
}

/* Rate limits of a record: as challenge_allowed and out_of_window_ack. */
static void tw_challenge_ack(struct tcp_tw *tw)
{
    uint64_t now = tcp_now();
    if (tw->challenge_start == 0 || now - tw->challenge_start >= 1000) {
        tw->challenge_start = now;
        tw->challenges = 0;
    }
    if (++tw->challenges <= CHALLENGES_PER_SECOND) {
        tcp_stats.challenge_acks++;
        tcp_tw_send_ack(tw);
    }
}

static void tw_ack(struct tcp_tw *tw)
{
    uint64_t now = tcp_now();
    if (tw->oow_start == 0 || now - tw->oow_start >= 1000) {
        tw->oow_start = now;
        tw->oow_acks = 0;
    }
    if (++tw->oow_acks > TCP_ACKS_PER_S) {
        tcp_stats.acks_limited++;
        return;
    }
    tcp_tw_send_ack(tw);
}

/* A segment for a TIME_WAIT record (K1059), with the rules the socket
 * followed in synchronized_input (a SYN that ends TIME_WAIT never gets
 * here: tcp_input handed it to the listener, K1060). */
static void tw_input(struct tcp_tw *tw, const struct segment *seg)
{
    if (tw->ts_ok && !(seg->flags & TCP_RST)) {
        if (!seg->ts) {
            tcp_stats.ts_missing_dropped++;     /* RFC 7323 3.2 */
            return;
        }
        if ((int32_t)(seg->tsval - tw->ts_recent) < 0) {
            tcp_stats.paws_dropped++;           /* 5.3 R1: an ACK, then dropped */
            tw_ack(tw);
            return;
        }
    }
    if (seg->flags & TCP_RST) {
        tcp_stats.resets_in++;
        if (seg->seq != tw->rcv_nxt)
            tw_challenge_ack(tw);               /* RFC 5961 3.2 */
        return;                                 /* exact: RFC 1337, ignored */
    }
    if (seg->flags & TCP_SYN) {
        tw_challenge_ack(tw);                   /* RFC 5961 4.2 */
        return;
    }
    if (!(seg->flags & TCP_ACK))
        return;
    if (seg->flags & TCP_FIN) {
        /* The peer's FIN again: our ACK of it was lost. ACK it again and
         * wait 2 x MSL from now (RFC 9293 3.10.7.4). */
        tcp_tw_restart(tw, tcp_now() + 2ull * tcp_msl_ms);
        tw_ack(tw);
        return;
    }
    /* Data, or a sequence number that isn't where the connection ended:
     * answered with an ACK, rate limited. A bare ACK at rcv_nxt needs no
     * answer (it would start an ACK loop). */
    if (seg->length > 0 || seg->seq != tw->rcv_nxt)
        tw_ack(tw);
}

void tcp_input(uint32_t adapter, uint32_t source, uint32_t destination, const uint8_t *tcp,
               size_t length)
{
    struct segment seg;
    tcp_stats.segments_in++;   /* (no lock yet) */
    if (!parse(&seg, source, destination, tcp, length)) {
        tcp_stats.dropped++;
        return;
    }
    if (adapter >= NET_ADAPTERS_MAX)
        adapter = FIREWALL_ADAPTER_UNKNOWN;
    seg.adapter = (uint8_t)adapter;
    /* From this machine (loopback) the firewall has nothing to say. */
    bool from_network = !ip_is_local(source);
    uint64_t flags = spin_lock_irqsave(&inet_lock);
    struct sock *s = sock_lookup_tcp(destination, seg.destination_port, source,
                                     seg.source_port);
    /* TIME_WAIT (K1059, K1060): a record when no socket has the four
     * numbers. A SYN that is provably newer, for a port with a listener,
     * is judged below as a SYN for that listener; only once the firewall
     * and the guard let it through does TIME_WAIT end - a record's, or
     * a socket's still held by its program (ending_sock / ending_tw).
     * With no listener, or refused, TIME_WAIT stays (fresh review of
     * K1060: before, a spoofed SYN ended it first, and a client's
     * TIME_WAIT on a port nobody listens on went with it). */
    struct tcp_tw *tw = NULL, *ending_tw = NULL;
    struct sock *ending_sock = NULL;
    uint32_t isn_floor = 0;
    bool reopened = false;
    if (s != NULL && s->tcp.state == SOCKET_STATE_TIME_WAIT &&
        syn_ends_time_wait(s->tcp.ts_ok, s->tcp.ts_recent, s->tcp.rcv_nxt, &seg)) {
        struct sock *l = sock_lookup_tcp_listener(destination, seg.destination_port);
        if (l != NULL) {
            isn_floor = s->tcp.snd_nxt + 65537;
            reopened = true;
            ending_sock = s;
            s = l;
        }
    } else if (s == NULL || s->tcp.state == SOCKET_STATE_LISTEN) {
        tw = tcp_tw_lookup(destination, seg.destination_port, source, seg.source_port);
        if (tw != NULL && s != NULL &&          /* (s: the listener) */
            syn_ends_time_wait(tw->ts_ok, tw->ts_recent, tw->rcv_nxt, &seg)) {
            isn_floor = tw->snd_nxt + 65537;
            reopened = true;
            ending_tw = tw;
            tw = NULL;
        }
    }
    /* THE FIREWALL (firewall.h): a segment of an existing connection
     * passes, unless root blocked its peer (G7b: one load while nobody
     * is); one for a listener, or for nobody, only as the rules say -
     * which may name the listening program's app. The rest is dropped
     * without a word - not even a reset. In the profile of the adapter
     * it came in on (K422). */
    bool new_one = tw == NULL && (s == NULL || s->tcp.state == SOCKET_STATE_LISTEN);
    bool fresh = new_one && from_network;
    /* G7b: the scan and flood guard (fwguard.h), on this path only - a
     * blocked source first (before the rules), then probes and new SYNs. */
    if (fresh && fwguard_refuses(source)) {
        spin_unlock_irqrestore(&inet_lock, flags);
        return;
    }
    bool allowed = !from_network ||
                   (new_one ? firewall_allows_in(adapter, FIREWALL_TCP, source,
                                                 seg.destination_port,
                                                 s != NULL ? s->log.app : NULL)
                            : !firewall_peer_blocked(adapter, source));
    /* K497: a straggler of a connection we just ended is no probe. */
    bool straggler = fresh && s == NULL &&
                     fwguard_tcp_after_end(source, seg.source_port, destination,
                                           seg.destination_port);
    if (fresh && !straggler &&
        fwguard_tcp(adapter, source, seg.destination_port, seg.flags, allowed && s != NULL)) {
        spin_unlock_irqrestore(&inet_lock, flags);
        return;
    }
    if (!allowed) {
        if (s != NULL && (seg.flags & (TCP_SYN | TCP_ACK | TCP_RST)) == TCP_SYN)
            s->firewall_drops++;                /* SOCKET_OPT_FIREWALL_DROPS */
        spin_unlock_irqrestore(&inet_lock, flags);
        firewall_dropped(FIREWALL_TCP, source, seg.source_port, destination,
                         seg.destination_port);
        return;
    }
    /* An agent's listener (K1071): a peer its grants don't cover gets no
     * answer - and its SYN ends no TIME_WAIT either (fresh review r2 of
     * K1060: the check ran in listen_input, after TIME_WAIT had ended, so
     * a newer SYN from a peer no longer granted - or spoofed - ended the
     * old connection's TIME_WAIT and then got nothing). Judged once, here;
     * listen_input skips it for a reopening SYN. */
    if (reopened && !sock_listener_admits(s, seg.adapter, source, seg.source_port)) {
        tcp_stats.agent_syn_refused++;
        spin_unlock_irqrestore(&inet_lock, flags);
        return;
    }
    /* K1060: the firewall, the guard and the listener's agent passed the
     * SYN - now TIME_WAIT ends, and the listener takes it. */
    if (ending_sock != NULL) {
        kobject_get(&ending_sock->object);
        tcp_enter_closed(ending_sock, 0);
        kobject_put(&ending_sock->object);
    } else if (ending_tw != NULL) {
        tcp_tw_remove(ending_tw);
    }
    if (reopened)
        tcp_stats.time_wait_reopened++;
    if (tw != NULL) {
        tw_input(tw, &seg);                     /* (may restart or keep it) */
        spin_unlock_irqrestore(&inet_lock, flags);
        return;
    }
    if (s == NULL) {
        spin_unlock_irqrestore(&inet_lock, flags);
        tcp_send_reset(source, destination, tcp, length);    /* nobody here */
        return;
    }
    kobject_get(&s->object);                    /* it may leave the table */
    switch (s->tcp.state) {
    case SOCKET_STATE_LISTEN:
        listen_input(s, &seg, reopened ? &isn_floor : NULL);
        break;
    case SOCKET_STATE_SYN_SENT:
        syn_sent_input(s, &seg);
        break;
    default:
        synchronized_input(s, &seg);
        break;
    }
    /* K1059: it reached TIME_WAIT, and no program holds it: a record. */
    if (s->tcp.state == SOCKET_STATE_TIME_WAIT && s->user_closed && s->in_table)
        time_wait_to_record(s);
    kobject_put(&s->object);
    spin_unlock_irqrestore(&inet_lock, flags);
}

/* An ICMP error about one of our segments (RFC 5927: believed only if
 * its sequence number is one we have outstanding). */
void tcp_icmp_error(uint32_t source, uint32_t destination, uint16_t source_port,
                    uint16_t destination_port, uint32_t sequence, int error, uint32_t mtu)
{
    uint64_t flags = spin_lock_irqsave(&inet_lock);
    struct sock *s = sock_lookup_tcp(source, source_port, destination, destination_port);
    if (s == NULL || s->tcp.state == SOCKET_STATE_LISTEN || s->remote_address != destination ||
        s->remote_port != destination_port || SEQ_LT(sequence, s->tcp.snd_una) ||
        SEQ_GEQ(sequence, s->tcp.snd_max)) {
        spin_unlock_irqrestore(&inet_lock, flags);
        return;
    }
    struct tcp_conn *c = &s->tcp;
    kobject_get(&s->object);
    if (error == -EMSGSIZE) {
        /* PATH MTU (RFC 1191; K1071). A router can't pass segments this
         * big. Never below TCP_PMTU_MIN, whatever the message says: RFC
         * 791's 68 bytes would let one forged ICMP (it only has to quote
         * a sequence number in flight) cut a connection to segments of a
         * few dozen bytes - each with 40 of headers and an ACK - for as
         * long as it lasts. Linux holds the same floor (ip_rt_min_pmtu,
         * 552). Below it, or 0 (a router older than RFC 1191), the
         * connection sends floor-sized segments without "don't fragment"
         * (as Linux does when it clamps): a link that really is smaller
         * fragments them instead of losing every one. */
        bool floored = mtu < TCP_PMTU_MIN;
        if (floored)
            mtu = TCP_PMTU_MIN;
        uint32_t mss = mtu - IP_HEADER - TCP_HEADER;
        /* (K401: the timestamps' 12 bytes come out of the data.) */
        uint32_t data = c->ts_ok ? mss - TCP_TS_OPTION : mss;
        bool lower = data < c->mss;
        if (lower || (floored && !c->pmtu_may_fragment)) {
            if (lower) {
                c->mss = (uint16_t)data;
                c->path_mss = (uint16_t)min32(mss, c->path_mss);
            }
            if (floored) {
                c->pmtu_may_fragment = true;
                tcp_stats.pmtu_floored++;
            }
            /* The time since the last lowering decides when the route's
             * own size is tried again (tcp_out.c, pmtu_raise). */
            c->pmtu_lowered = true;
            c->pmtu_lowered_at = tcp_now();
            tcp_stats.pmtu_lowered++;
            c->snd_nxt = c->snd_una;
            tcp_output(s);
        }
    } else if (c->state == SOCKET_STATE_SYN_SENT && error == -ECONNREFUSED) {
        tcp_enter_closed(s, error);
    }
    kobject_put(&s->object);
    spin_unlock_irqrestore(&inet_lock, flags);
}

/* ------------------------------------------------------------- timers -- */

static void retransmit_timeout(struct sock *s)
{
    struct tcp_conn *c = &s->tcp;
    tcp_stats.timeouts++;
    if (c->state == SOCKET_STATE_SYN_SENT || c->state == SOCKET_STATE_SYN_RECEIVED) {
        uint32_t limit = c->parent != NULL ? TCP_SYNACK_RETRIES : TCP_SYN_RETRIES;
        if (++c->backoff > limit) {
            tcp_enter_closed(s, -ETIMEDOUT);
            return;
        }
        c->snd_nxt = c->iss;
        tcp_send_syn(s);
        return;
    }
    if (c->snd_una == c->snd_max)
        return;                                 /* everything was acknowledged */
    if (++c->backoff > TCP_DATA_RETRIES) {
        tcp_abort(s, -ETIMEDOUT);
        return;
    }
    if (c->backoff == 1)                        /* RFC 5681 (4): first timeout only */
        c->ssthresh = max32((c->snd_max - c->snd_una) / 2, 2u * c->mss);
    c->cwnd = c->mss;                           /* the loss window */
    c->in_recovery = false;
    c->dupacks = 0;
    c->recover = c->snd_max - 1;
    c->timing = false;                          /* Karn */
    c->snd_nxt = c->snd_una;                    /* go back */
    tcp_output(s);
}

static void keepalive_timeout(struct sock *s)
{
    struct tcp_conn *c = &s->tcp;
    if (c->state != SOCKET_STATE_ESTABLISHED || !s->keepalive)
        return;
    if (c->keep_probes >= TCP_KEEPALIVE_PROBES) {
        tcp_abort(s, -ETIMEDOUT);
        return;
    }
    c->keep_probes++;
    tcp_send_probe(s);
    tcp_set_timer(s, &c->t_keep, TCP_KEEPALIVE_INTERVAL);
}

static bool due(uint64_t *timer, uint64_t now)
{
    if (*timer == 0 || *timer > now)
        return false;
    *timer = 0;
    return true;
}

/* One connection's timers. */
static void run_timers(struct sock *s, uint64_t now)
{
    struct tcp_conn *c = &s->tcp;
    if (due(&c->t_2msl, now)) {
        tcp_enter_closed(s, 0);                 /* TIME_WAIT over, or FIN_WAIT_2 gave up */
        return;
    }
    if (due(&c->t_accept, now) && c->parent != NULL) {
        tcp_stats.unaccepted_timeouts++;        /* nobody wants it (K154) */
        tcp_abort(s, -ETIMEDOUT);
        return;
    }
    if (due(&c->t_rexmt, now)) {
        retransmit_timeout(s);
        if (c->state == SOCKET_STATE_CLOSED)
            return;
    }
    if (due(&c->t_persist, now)) {
        if (c->snd_wnd == 0) {
            /* A peer may keep its window shut for as long as it answers
             * the probes (RFC 9293 3.8.6.1) - but for a connection no
             * program holds any more, that would be forever: a way to
             * pin sockets and their buffers until none are left. */
            if (s->user_closed && c->persist_backoff >= TCP_ORPHAN_PROBES) {
                tcp_stats.orphans_given_up++;
                tcp_abort(s, -ETIMEDOUT);
                return;
            }
            tcp_send_probe(s);
            c->persist_backoff++;
        }
        tcp_output(s);                          /* sets it again if still shut */
    }
    if (due(&c->t_delack, now))
        tcp_send_ack(s);
    if (due(&c->t_keep, now))
        keepalive_timeout(s);
}

static uint64_t earliest(const struct tcp_conn *c, uint64_t next)
{
    const uint64_t timers[] = { c->t_rexmt, c->t_delack, c->t_persist, c->t_keep, c->t_2msl,
                                c->t_accept };
    for (size_t i = 0; i < sizeof timers / sizeof timers[0]; i++)
        if (timers[i] != 0 && timers[i] < next)
            next = timers[i];
    return next;
}

/* ---------------------------------------------------------- the clock -- */

/* The test clock (inet.h, K36): 0 = TCP runs on uptime. */
static uint64_t test_now;

uint64_t tcp_now(void)
{
    uint64_t t = __atomic_load_n(&test_now, __ATOMIC_ACQUIRE);
    return t != 0 ? t : timer_uptime_ms();
}

uint64_t tcp_timers(uint64_t now_ms)
{
    uint64_t next = UINT64_MAX;
    uint64_t flags = spin_lock_irqsave(&inet_lock);
    /* Under a test clock the inet thread's uptime means nothing: TCP's
     * time is where the test has put it. */
    uint64_t frozen = __atomic_load_n(&test_now, __ATOMIC_ACQUIRE);
    if (frozen != 0)
        now_ms = frozen;
    /* Each socket is held while its timers run: running them may take
     * it (and only it) out of the table. */
    list_for_each_safe(node, &sock_table) {
        struct sock *s = list_entry(node, struct sock, node);
        if (s->type != SOCKET_STREAM)
            continue;
        kobject_get(&s->object);
        run_timers(s, now_ms);
        if (s->in_table)
            next = earliest(&s->tcp, next);
        kobject_put(&s->object);
    }
    uint64_t records = tcp_tw_expire(now_ms);   /* K1059 */
    if (records < next)
        next = records;
    spin_unlock_irqrestore(&inet_lock, flags);
    return next;
}

void tcp_test_clock_start(void)
{
    uint64_t now = timer_uptime_ms();
    __atomic_store_n(&test_now, now != 0 ? now : 1, __ATOMIC_RELEASE);
}

/* Steps to each timer that comes due on the way, so the timer a running
 * one sets (the next probe, with its back-off) runs in its turn. */
void tcp_test_clock_advance(uint64_t ms)
{
    uint64_t target = __atomic_load_n(&test_now, __ATOMIC_ACQUIRE) + ms;
    for (;;) {
        uint64_t now = __atomic_load_n(&test_now, __ATOMIC_ACQUIRE);
        uint64_t next = tcp_timers(now);
        if (next > target)
            break;
        __atomic_store_n(&test_now, next > now ? next : now + 1, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&test_now, target, __ATOMIC_RELEASE);
    tcp_timers(target);
}

void tcp_test_clock_stop(void)
{
    uint64_t flags = spin_lock_irqsave(&inet_lock);
    uint64_t was = __atomic_load_n(&test_now, __ATOMIC_ACQUIRE);
    uint64_t now = timer_uptime_ms();
    if (was == 0) {
        spin_unlock_irqrestore(&inet_lock, flags);
        return;                                 /* (it wasn't running) */
    }
    list_for_each(node, &sock_table) {
        struct sock *s = list_entry(node, struct sock, node);
        if (s->type != SOCKET_STREAM)
            continue;
        struct tcp_conn *c = &s->tcp;
        uint64_t *timers[] = { &c->t_rexmt, &c->t_delack, &c->t_persist, &c->t_keep,
                               &c->t_2msl, &c->t_accept };
        for (size_t i = 0; i < sizeof timers / sizeof timers[0]; i++)
            if (*timers[i] != 0)
                *timers[i] = now + (*timers[i] > was ? *timers[i] - was : 1);
        /* K401: TSvals must never go back (the peer's PAWS would drop
         * them): the offset takes up the jump, and TS.Recent's age stays. */
        c->ts_offset += (uint32_t)was - (uint32_t)now;
        if (c->ts_recent_at != 0) {
            uint64_t age = was > c->ts_recent_at ? was - c->ts_recent_at : 0;
            c->ts_recent_at = age < now ? now - age : 1;
        }
    }
    tcp_tw_rebase(was, now);                    /* K1059: the records, as the sockets */
    __atomic_store_n(&test_now, 0, __ATOMIC_RELEASE);
    spin_unlock_irqrestore(&inet_lock, flags);
    ip_kick();
}

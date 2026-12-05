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
 *   3. SYN in a synchronized state: also a challenge ACK (RFC 5961 4);
 *   4. ACK: frees acknowledged data, measures the round trip, grows the
 *      congestion window - or counts duplicates (3 = a segment was
 *      lost: fast retransmit, NewReno fast recovery, RFC 6582); an ACK
 *      for something never sent is answered, not believed;
 *   5. data: into the receive buffer; pieces after a hole wait at their
 *      place (out-of-order queue, bounded) and are taken in when the
 *      hole fills; an immediate ACK for anything out of order;
 *   6. FIN: the stream from the other side ends.
 *
 * TIMERS (about every 10 ms, on the inet thread): retransmission (RFC
 * 6298: RTO from the smoothed RTT, doubling on every expiry; Karn: no
 * RTT samples from retransmitted segments), delayed ACK (40 ms; every
 * second full segment is ACKed at once), persist (zero window), keepalive
 * and TIME_WAIT.
 *
 * SYN FLOODS. A listener keeps at most its backlog of children, and the
 * system TCP_HALF_OPEN_MAX half-open ones; when a listener's queue is
 * full of half-open connections the oldest gives way, so a flood of fake
 * SYNs slows real clients down but doesn't lock them out. Half-open
 * children have no buffers yet: they cost a few hundred bytes each.
 */
#include "net/inet.h"
#include "net/net.h"
#include "net/firewall.h"
#include "drivers/timer.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/errno.h"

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
    const uint8_t *raw;
    size_t   raw_length;
};

static uint32_t min32(uint32_t a, uint32_t b) { return a < b ? a : b; }
static uint32_t max32(uint32_t a, uint32_t b) { return a > b ? a : b; }

/* ------------------------------------------------------------ parsing -- */

static void parse_options(struct segment *seg, const uint8_t *o, size_t length)
{
    seg->mss = 0;
    seg->wscale = -1;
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
        __atomic_fetch_add(&tcp_stats.bad_checksum, 1, __ATOMIC_RELAXED);    /* (no lock) */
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
    c->t_rexmt = c->t_delack = c->t_persist = c->t_keep = c->t_2msl = 0;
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
    c->t_rexmt = c->t_persist = c->t_keep = c->t_delack = 0;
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
    spin_unlock_irqrestore(&inet_lock, flags);
}

static bool synchronized(uint32_t state)
{
    return state != SOCKET_STATE_CLOSED && state != SOCKET_STATE_LISTEN &&
           state != SOCKET_STATE_SYN_SENT;
}

void tcp_abort(struct sock *s, int error)
{
    if (synchronized(s->tcp.state) && s->tcp.state != SOCKET_STATE_TIME_WAIT)
        tcp_send_rst_for(s);
    tcp_enter_closed(s, error);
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
        sock_free_buffers(s);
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

/* A SYN to a listener: a half-open child, answered with SYN-ACK. */
static void listen_input(struct sock *l, const struct segment *seg)
{
    struct tcp_conn *lc = &l->tcp;
    if (seg->flags & TCP_RST)
        return;
    if (seg->flags & TCP_ACK) {
        tcp_send_reset(seg->source, seg->destination, seg->raw, seg->raw_length);
        return;
    }
    if (!(seg->flags & TCP_SYN))
        return;
    if (lc->ready_count >= lc->backlog) {
        tcp_stats.syn_dropped++;                /* nobody accepts: no room */
        return;
    }
    if (lc->half_open_count + lc->ready_count >= lc->backlog) {
        if (lc->half_open_count == 0) {
            tcp_stats.syn_dropped++;
            return;
        }
        /* Full of half-open ones (a flood?): the oldest gives way. */
        tcp_stats.syn_dropped++;
        tcp_enter_closed(list_entry(lc->half_open.next, struct sock, tcp.child_node), 0);
    } else if (half_open_total >= TCP_HALF_OPEN_MAX) {
        /* The whole system is full of half-open connections: the oldest
         * one of ANY listener gives way - so a flood against one port
         * can't lock every other listener out. */
        struct sock *oldest = oldest_half_open();
        tcp_stats.syn_dropped++;
        if (oldest == NULL)
            return;
        tcp_enter_closed(oldest, 0);
    }
    uint32_t source, mtu;
    if (ip_route(seg->source, &source, &mtu) < 0)
        return;
    struct sock *child = sock_new_child(l);
    if (child == NULL) {
        tcp_stats.syn_dropped++;
        return;
    }
    struct tcp_conn *c = &child->tcp;
    child->local_address = seg->destination;
    child->remote_address = seg->source;
    child->remote_port = seg->source_port;
    child->mtu = mtu;
    tcp_prepare(child);
    c->irs = seg->seq;
    c->rcv_nxt = seg->seq + 1;
    c->peer_mss = seg->mss != 0 ? seg->mss : TCP_DEFAULT_MSS;
    c->syn_ws = c->ws_ok = seg->wscale >= 0;
    c->snd_wscale = c->ws_ok ? (uint8_t)seg->wscale : 0;
    if (!c->ws_ok)
        c->rcv_wscale = 0;
    c->snd_wnd = seg->window;
    c->max_snd_wnd = seg->window;
    c->snd_wl1 = seg->seq;
    c->snd_wl2 = c->iss;
    c->state = SOCKET_STATE_SYN_RECEIVED;
    c->parent = l;
    c->last_receive_ms = timer_uptime_ms();     /* its age, for oldest_half_open */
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
    c->snd_wnd = seg->window;                   /* a SYN's window is never scaled */
    c->max_snd_wnd = seg->window;
    c->snd_wl1 = seg->seq;
    c->snd_wl2 = seg->ack;
    if (ack) {
        c->snd_una = seg->ack;
        if (c->timing && SEQ_GT(seg->ack, c->timed_seq)) {
            uint32_t r = (uint32_t)(timer_uptime_ms() - c->timed_at);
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
        c->snd_nxt = c->iss;
        c->backoff = 0;
    }
    tcp_output(s);
}

/* ------------------------------------------------------- acknowledging -- */

static void rtt_sample(struct tcp_conn *c, uint32_t r)
{
    if (r == 0)
        r = 1;
    if (!c->have_rtt) {
        c->srtt8 = r << 3;
        c->rttvar4 = r << 1;
        c->have_rtt = true;
    } else {
        int32_t delta = (int32_t)r - (int32_t)(c->srtt8 >> 3);
        c->srtt8 = (uint32_t)((int32_t)c->srtt8 + delta);
        int32_t magnitude = delta < 0 ? -delta : delta;
        c->rttvar4 = (uint32_t)((int32_t)c->rttvar4 + magnitude - (int32_t)(c->rttvar4 >> 2));
    }
    uint32_t rto = (c->srtt8 >> 3) + max32(c->rttvar4, 1);
    c->rto = rto < TCP_RTO_MIN ? TCP_RTO_MIN : rto > TCP_RTO_MAX ? TCP_RTO_MAX : rto;
}

static bool challenge_allowed(struct tcp_conn *c)
{
    uint64_t now = timer_uptime_ms();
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
    uint64_t now = timer_uptime_ms();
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
        if (c->timing && SEQ_GT(ack, c->timed_seq)) {
            rtt_sample(c, (uint32_t)(timer_uptime_ms() - c->timed_at));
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

/* SYN_RECEIVED: the handshake's last ACK. False if it was refused. */
static bool complete_handshake(struct sock *s, const struct segment *seg)
{
    struct tcp_conn *c = &s->tcp;
    if (!(SEQ_LT(c->snd_una, seg->ack) && SEQ_LEQ(seg->ack, c->snd_max))) {
        tcp_send_reset(seg->source, seg->destination, seg->raw, seg->raw_length);
        return false;
    }
    if (sock_alloc_buffers(s) < 0) {
        tcp_abort(s, -ENOBUFS);                 /* no memory: refuse politely */
        return false;
    }
    if (c->timing && SEQ_GT(seg->ack, c->timed_seq))
        rtt_sample(c, (uint32_t)(timer_uptime_ms() - c->timed_at));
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
        challenge_ack(s);                       /* RFC 5961 4.2 */
        return;
    }
    if (!(seg->flags & TCP_ACK))
        return;
    c->last_receive_ms = timer_uptime_ms();
    c->keep_probes = 0;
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

void tcp_input(uint32_t source, uint32_t destination, const uint8_t *tcp, size_t length)
{
    struct segment seg;
    __atomic_fetch_add(&tcp_stats.segments_in, 1, __ATOMIC_RELAXED);   /* (no lock yet) */
    if (!parse(&seg, source, destination, tcp, length)) {
        __atomic_fetch_add(&tcp_stats.dropped, 1, __ATOMIC_RELAXED);
        return;
    }
    /* From this machine (loopback) the firewall has nothing to say. */
    bool from_network = !ip_is_local(source);
    uint64_t flags = spin_lock_irqsave(&inet_lock);
    struct sock *s = sock_lookup_tcp(destination, seg.destination_port, source,
                                     seg.source_port);
    /* THE FIREWALL (firewall.h): a segment of an existing connection
     * passes; one for a listener, or for nobody, only to an allowed port.
     * The rest is dropped without a word - not even a reset. */
    if ((s == NULL || s->tcp.state == SOCKET_STATE_LISTEN) && from_network &&
        !firewall_allows(FIREWALL_TCP, source, seg.destination_port)) {
        if (s != NULL && (seg.flags & (TCP_SYN | TCP_ACK | TCP_RST)) == TCP_SYN)
            s->firewall_drops++;                /* SOCKET_OPT_FIREWALL_DROPS */
        spin_unlock_irqrestore(&inet_lock, flags);
        firewall_dropped(FIREWALL_TCP, source, seg.source_port, destination,
                         seg.destination_port);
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
        listen_input(s, &seg);
        break;
    case SOCKET_STATE_SYN_SENT:
        syn_sent_input(s, &seg);
        break;
    default:
        synchronized_input(s, &seg);
        break;
    }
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
    if (error == -EMSGSIZE && mtu >= 68 + IP_HEADER) {
        /* Path MTU discovery: a router can't pass segments this big. */
        uint32_t mss = mtu - IP_HEADER - TCP_HEADER;
        if (mss < c->mss && mss >= 88) {
            c->mss = (uint16_t)mss;
            c->path_mss = (uint16_t)mss;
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
    const uint64_t timers[] = { c->t_rexmt, c->t_delack, c->t_persist, c->t_keep, c->t_2msl };
    for (size_t i = 0; i < sizeof timers / sizeof timers[0]; i++)
        if (timers[i] != 0 && timers[i] < next)
            next = timers[i];
    return next;
}

uint64_t tcp_timers(uint64_t now_ms)
{
    uint64_t next = UINT64_MAX;
    uint64_t flags = spin_lock_irqsave(&inet_lock);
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
    spin_unlock_irqrestore(&inet_lock, flags);
    return next;
}

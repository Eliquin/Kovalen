/*
 * tcp_out.c - TCP's sending side: building segments, deciding how much
 * may go now, the windows, and the timers' arithmetic.
 *
 * HOW MUCH MAY BE SENT. Three limits, the smallest wins:
 *   - the peer's window (snd_wnd): how much more it can buffer;
 *   - the congestion window (cwnd): how much the NETWORK seems to carry.
 *     It starts small (RFC 5681: 2-4 segments), doubles every round trip
 *     ("slow start") up to ssthresh, then grows by one segment per round
 *     trip ("congestion avoidance"). A loss halves it (tcp.c);
 *   - what the program gave us (the send buffer).
 * And two politeness rules for small pieces:
 *   - Nagle (RFC 896): while data is unacknowledged, don't send a segment
 *     smaller than the MSS - collect more first. SOCKET_OPT_NODELAY turns
 *     it off for programs that send small messages and want them at once;
 *   - silly window avoidance (RFC 1122 4.2.3.3/4): neither offer nor use
 *     a tiny sliver of window.
 *
 * WINDOW SCALING (RFC 7323). The window field has 16 bits: 64 KiB at
 * most, too little for a fast long line. Both SYNs may carry a shift;
 * then every window after the SYNs is shifted by it. Our shift is chosen
 * so the receive buffer fits.
 *
 * TIMESTAMPS (RFC 7323; K401, tcp.c says the receiving half). Our SYN
 * offers the option, a SYN-ACK only when the peer's SYN did, and on a
 * connection both agreed to every segment carries it: TSval =
 * tcp_ts_value (TCP's ms clock plus a keyed offset per connection),
 * TSecr = TS.Recent. Its 12 bytes come out of each segment's data.
 *
 * ZERO WINDOWS. When the peer's window is closed and nothing is in
 * flight, nothing would ever tell us it opened again if its update got
 * lost: the persist timer sends a probe (an old sequence number, so the
 * peer answers with an ACK and its window) with backoff, forever.
 *
 * Segments are built in one buffer, under inet_lock, and copied by ip.c.
 */
#include "net/inet.h"
#include "net/net.h"
#include "net/netlog.h"
#include "drivers/timer.h"
#include "lib/sha256.h"
#include "lib/random.h"
#include "lib/string.h"
#include "lib/errno.h"

#define TCP_FIN     0x01
#define TCP_SYN     0x02
#define TCP_RST     0x04
#define TCP_PSH     0x08
#define TCP_ACK     0x10

struct tcp_stats tcp_stats;
uint32_t tcp_msl_ms = 30000;                    /* TIME_WAIT: 60 s */
uint32_t tcp_keepalive_idle_ms = 2 * 3600 * 1000;

static uint8_t segment[LOOPBACK_MTU];           /* inet_lock */

void tcp_get_stats(struct tcp_stats *out)
{
    *out = tcp_stats;
}

/* --------------------------------------------------------- arithmetic -- */

static uint32_t min32(uint32_t a, uint32_t b) { return a < b ? a : b; }

void tcp_set_timer(struct sock *s, uint64_t *timer, uint64_t delay_ms)
{
    (void)s;
    *timer = tcp_now() + (delay_ms > 0 ? delay_ms : 1);
    tcp_timer_hint(*timer);
}

static uint32_t current_rto(const struct tcp_conn *c)
{
    uint64_t rto = (uint64_t)c->rto << (c->backoff < 16 ? c->backoff : 16);
    return rto > TCP_RTO_MAX ? TCP_RTO_MAX : (uint32_t)rto;
}

/* ------------------------------------------------------------ secrets --
 *
 * TCP's two secrets - the ISN key below and the SYN-cookie keys (tcp.c)
 * - are made only by a READY generator (lib/random.h: 256 bits of
 * entropy credited). Owner's decision (G7, 15 December 2026): a connect
 * or listen that finds the ISN key not made yet waits up to
 * TCP_RANDOM_WAIT_MS for the generator, then fails with -EAGAIN; nothing
 * at boot waits for it, so the boot is never held. Readiness never goes
 * back, so this wait can only happen in the first moments after boot, on
 * a machine with no CPU source (the Legion's RDSEED makes it ready at
 * once). Before G7 the key came from random_bytes, which never waits: on
 * a machine with nothing seeded, sequence numbers an attacker might
 * predict.
 *
 * The tests swap the generator (tcp_set_random_for_tests) to see the
 * refusals without an unseeded machine. */
static int (*secure_bytes)(void *, size_t, uint64_t) = random_bytes_secure;
static bool (*generator_ready)(void) = random_ready;

static uint8_t isn_secret[32];          /* inet_lock                       */
static bool have_isn_secret;            /* inet_lock to set; atomic to peek */

/* Fills `key` from the ready generator - never from an unseeded one -
 * without waiting (inet_lock may be held). False: not ready, nothing
 * written. */
bool tcp_random_key(uint8_t *key, size_t size)
{
    if (!generator_ready())
        return false;
    /* READY: random_bytes now gives what random_bytes_secure would, and
     * returns at once (it waits only before READY). */
    if (secure_bytes(key, size, 0) < 0)
        return false;
    return true;
}

int tcp_secrets_prepare(void)
{
    if (__atomic_load_n(&have_isn_secret, __ATOMIC_ACQUIRE))
        return 0;
    uint8_t key[32];
    /* May sleep: the caller holds no lock. */
    int err = secure_bytes(key, sizeof key, TCP_RANDOM_WAIT_MS);
    if (err < 0) {
        __atomic_fetch_add(&tcp_stats.random_not_ready, 1, __ATOMIC_RELAXED);
        return -EAGAIN;
    }
    uint64_t flags = spin_lock_irqsave(&inet_lock);
    if (!have_isn_secret) {                     /* (another caller may have won) */
        memcpy(isn_secret, key, sizeof key);
        __atomic_store_n(&have_isn_secret, true, __ATOMIC_RELEASE);
    }
    spin_unlock_irqrestore(&inet_lock, flags);
    secure_zero(key, sizeof key);
    return 0;
}

void tcp_set_random_for_tests(int (*secure)(void *, size_t, uint64_t), bool (*ready)(void))
{
    secure_bytes = secure != NULL ? secure : random_bytes_secure;
    generator_ready = ready != NULL ? ready : random_ready;
}

void tcp_forget_secrets_for_tests(void)
{
    uint64_t flags = spin_lock_irqsave(&inet_lock);
    secure_zero(isn_secret, sizeof isn_secret);
    __atomic_store_n(&have_isn_secret, false, __ATOMIC_RELEASE);
    tcp_forget_cookie_keys();
    spin_unlock_irqrestore(&inet_lock, flags);
}

/* The tests: every new connection's ISN is this (tcp_set_isn_for_tests),
 * so sequence numbers can be made to wrap around 2^32 mid-transfer. */
static bool isn_override_set;
static uint32_t isn_override;

void tcp_set_isn_for_tests(bool on, uint32_t isn)
{
    uint64_t flags = spin_lock_irqsave(&inet_lock);
    isn_override_set = on;
    isn_override = isn;
    spin_unlock_irqrestore(&inet_lock, flags);
}

/* The ISN and (K401) the timestamp offset from one keyed hash of the
 * connection's numbers: the ISN as RFC 6528 says (below, tcp_isn), the
 * offset from the hash's next 32 bits (RFC 7323 5.4: a TSval that is
 * uptime would tell anyone how long the machine has run, and let a
 * watcher link connections from behind one address; the same four
 * numbers get the same offset, so a new connection's TSvals still
 * follow the last one's, as PAWS between them wants). `ts_offset` may
 * be NULL. inet_lock. */
static int isn_and_ts_offset(uint32_t local, uint16_t local_port, uint32_t remote,
                             uint16_t remote_port, uint32_t *isn, uint32_t *ts_offset)
{
    if (!have_isn_secret)
        return -EAGAIN;
    uint8_t tuple[12], hash[SHA256_SIZE];
    put_be32(tuple, local);
    put_be16(tuple + 4, local_port);
    put_be32(tuple + 6, remote);
    put_be16(tuple + 10, remote_port);
    hmac_sha256(isn_secret, sizeof isn_secret, tuple, sizeof tuple, hash);
    *isn = (uint32_t)(tcp_now() * 250) + be32(hash);
    if (isn_override_set)                       /* the tests: sequence wrap */
        *isn = isn_override;
    if (ts_offset != NULL)
        *ts_offset = be32(hash + 4);
    return 0;
}

/* RFC 6528: ISN = a clock ticking every 4 us + a keyed hash of the
 * connection's addresses and ports. The clock keeps successive
 * connections between the same ends apart; the secret key makes the
 * numbers unguessable from outside (no blind injection). -EAGAIN when
 * the key isn't made (tcp_secrets_prepare never succeeded): a connection
 * is then refused, never given a number made without it. inet_lock. */
int tcp_isn(uint32_t local, uint16_t local_port, uint32_t remote, uint16_t remote_port,
            uint32_t *isn)
{
    return isn_and_ts_offset(local, local_port, remote, remote_port, isn, NULL);
}

uint32_t tcp_ts_value(const struct tcp_conn *c)
{
    return (uint32_t)tcp_now() + c->ts_offset;
}

/* ------------------------------------------------------------ windows -- */

/* The window to offer: the free room in the receive buffer, grown only
 * by useful amounts (receiver-side silly window avoidance), never
 * shrunk below what was already offered. */
uint32_t tcp_receive_window(struct sock *s)
{
    struct tcp_conn *c = &s->tcp;
    if (c->rbuf == NULL) {
        if (c->state != SOCKET_STATE_SYN_RECEIVED && c->state != SOCKET_STATE_SYN_SENT)
            return 0;
        /* A listener's child gets small buffers until it is accepted
         * (K154): offer only what they will hold. */
        if (c->parent != NULL)
            return min32(s->rcvbuf_size, TCP_UNACCEPTED_BUFFER);
        return min32(s->rcvbuf_size, 65535u << c->rcv_wscale);
    }
    uint32_t free = c->rbuf_size - c->rbuf_len;
    uint32_t offered = SEQ_GT(c->rcv_adv, c->rcv_nxt) ? c->rcv_adv - c->rcv_nxt : 0;
    if (free <= offered)
        return offered;
    /* K411: its app over its network cap - the window doesn't grow, so
     * it closes as what was offered fills: the download pauses, and
     * nothing that came is dropped (netlog.h THE CAP). */
    if (netlog_receive_paused(s))
        return offered;
    if (free - offered < min32(c->rbuf_size / 2, c->mss))
        return offered;
    return free;
}

static uint16_t window_field(struct sock *s, bool syn)
{
    struct tcp_conn *c = &s->tcp;
    uint32_t window = tcp_receive_window(s);
    if (syn) {
        uint32_t field = min32(window, 65535);      /* never scaled in a SYN */
        if (c->state == SOCKET_STATE_SYN_RECEIVED)
            c->rcv_adv = c->rcv_nxt + field;
        return (uint16_t)field;
    }
    uint8_t shift = c->ws_ok ? c->rcv_wscale : 0;
    uint32_t field = window >> shift;
    /* Rounding down must not pull the right edge back. */
    if (SEQ_LT(c->rcv_nxt + (field << shift), c->rcv_adv))
        field = (c->rcv_adv - c->rcv_nxt + (1u << shift) - 1) >> shift;
    field = min32(field, 65535);
    if (SEQ_GT(c->rcv_nxt + (field << shift), c->rcv_adv))
        c->rcv_adv = c->rcv_nxt + (field << shift);
    return (uint16_t)field;
}

/* ----------------------------------------------------------- segments -- */

/* Copy `length` bytes of the send buffer, from sequence number `seq`. */
static void copy_send_data(struct tcp_conn *c, uint8_t *out, uint32_t seq, uint32_t length)
{
    uint32_t at = (c->sbuf_head + (seq - c->sbuf_seq)) % c->sbuf_size;
    uint32_t first = min32(c->sbuf_size - at, length);
    memcpy(out, c->sbuf + at, first);
    memcpy(out + first, c->sbuf, length - first);
}

static void send_segment(struct sock *s, uint32_t seq, uint8_t flags, uint32_t length)
{
    struct tcp_conn *c = &s->tcp;
    bool syn = flags & TCP_SYN;
    /* K401, RFC 7323 3.2: our SYN always offers timestamps; a SYN-ACK
     * only if the peer's SYN did; after that every segment of a
     * connection that agreed carries them (an RST too: "SHOULD"). */
    bool ts = syn ? c->state == SOCKET_STATE_SYN_SENT || c->syn_ts : c->ts_ok;
    size_t header = TCP_HEADER + (syn ? 8 : 0) + (ts ? TCP_TS_OPTION : 0);
    uint8_t *t = segment;
    put_be16(t, s->local_port);
    put_be16(t + 2, s->remote_port);
    put_be32(t + 4, seq);
    put_be32(t + 8, flags & TCP_ACK ? c->rcv_nxt : 0);
    t[12] = (uint8_t)((header / 4) << 4);
    t[13] = flags;
    put_be16(t + 14, window_field(s, syn));
    put_be16(t + 16, 0);
    put_be16(t + 18, 0);
    if (syn) {
        t[20] = 2;                              /* MSS */
        t[21] = 4;
        put_be16(t + 22, c->path_mss);
        bool scale = c->state == SOCKET_STATE_SYN_SENT || c->syn_ws;
        t[24] = 1;                              /* NOP, then window scale */
        t[25] = scale ? 3 : 1;
        t[26] = scale ? 3 : 1;
        t[27] = scale ? c->rcv_wscale : 1;
    }
    if (ts) {
        uint8_t *o = t + TCP_HEADER + (syn ? 8 : 0);
        o[0] = 1;                               /* NOP, NOP: TSval on 4 bytes */
        o[1] = 1;
        o[2] = 8;
        o[3] = 10;
        put_be32(o + 4, tcp_ts_value(c));
        /* TSecr: TS.Recent, valid only with ACK (a first SYN: 0). */
        put_be32(o + 8, (flags & TCP_ACK) ? c->ts_recent : 0);
    }
    if (length > 0)
        copy_send_data(c, t + header, seq, length);
    put_be16(t + 16, inet_checksum(s->local_address, s->remote_address, IP_PROTO_TCP, t,
                                   header + length));
    ip_send_flags(s->local_address, s->remote_address, IP_PROTO_TCP, t, header + length,
                  c->pmtu_may_fragment ? IP_SEND_MAY_FRAGMENT : 0);
    tcp_stats.segments_out++;
    c->last_send_ms = tcp_now();
    if (flags & TCP_ACK) {
        c->last_ack_sent = c->rcv_nxt;          /* K401: Last.ACK.sent */
        c->t_delack = 0;
        c->delack_segments = 0;
        c->ack_now = false;
    }
}

void tcp_send_ack(struct sock *s)
{
    send_segment(s, s->tcp.snd_nxt, TCP_ACK, 0);
}

/* The window field an ACK would carry now (K1059: kept in a TIME_WAIT
 * record, whose ACKs repeat it). */
uint16_t tcp_window_field_now(struct sock *s)
{
    return window_field(s, false);
}

/* An ACK from a TIME_WAIT record (K1059; tcp_timewait.c): as
 * send_segment's, from the dozen numbers the record keeps - the
 * timestamp option too when the connection agreed to it, with TSval on
 * the same clock and offset as before, so the peer's PAWS takes it. */
void tcp_tw_send_ack(const struct tcp_tw *tw)
{
    size_t header = TCP_HEADER + (tw->ts_ok ? TCP_TS_OPTION : 0);
    uint8_t *t = segment;
    memset(t, 0, header);
    put_be16(t, tw->local_port);
    put_be16(t + 2, tw->remote_port);
    put_be32(t + 4, tw->snd_nxt);
    put_be32(t + 8, tw->rcv_nxt);
    t[12] = (uint8_t)((header / 4) << 4);
    t[13] = TCP_ACK;
    put_be16(t + 14, tw->window);
    if (tw->ts_ok) {
        uint8_t *o = t + TCP_HEADER;
        o[0] = 1;                               /* NOP, NOP, then the option */
        o[1] = 1;
        o[2] = 8;
        o[3] = 10;
        put_be32(o + 4, (uint32_t)tcp_now() + tw->ts_offset);
        put_be32(o + 8, tw->ts_recent);
    }
    put_be16(t + 16, inet_checksum(tw->local, tw->remote, IP_PROTO_TCP, t, header));
    ip_send(tw->local, tw->remote, IP_PROTO_TCP, t, header);
    tcp_stats.segments_out++;
}

/* SYN (active open) or SYN-ACK (passive or simultaneous open). */
void tcp_send_syn(struct sock *s)
{
    struct tcp_conn *c = &s->tcp;
    bool ack = c->state == SOCKET_STATE_SYN_RECEIVED;
    if (c->backoff == 0) {                      /* Karn: time first sends only */
        c->timing = true;
        c->timed_seq = c->iss;
        c->timed_at = tcp_now();
    } else {
        c->timing = false;
        c->retransmits++;
        tcp_stats.retransmits++;
    }
    send_segment(s, c->iss, TCP_SYN | (ack ? TCP_ACK : 0), 0);
    c->snd_nxt = c->iss + 1;
    if (SEQ_GT(c->snd_nxt, c->snd_max))
        c->snd_max = c->snd_nxt;
    tcp_set_timer(s, &c->t_rexmt, current_rto(c));
}

/* A SYN cookie's SYN-ACK (tcp.c, SYN COOKIES): no connection is kept,
 * so everything comes from the SYN. Only an MSS option: the window scale
 * the client asked for can't be remembered, so it is not offered. */
void tcp_send_syn_cookie(uint32_t local, uint16_t local_port, uint32_t remote,
                         uint16_t remote_port, uint32_t seq, uint32_t ack, uint16_t window,
                         uint16_t mss)
{
    uint8_t *t = segment;
    memset(t, 0, TCP_HEADER + 4);
    put_be16(t, local_port);
    put_be16(t + 2, remote_port);
    put_be32(t + 4, seq);
    put_be32(t + 8, ack);
    t[12] = (uint8_t)(((TCP_HEADER + 4) / 4) << 4);
    t[13] = TCP_SYN | TCP_ACK;
    put_be16(t + 14, window);
    t[20] = 2;                                  /* MSS */
    t[21] = 4;
    put_be16(t + 22, mss);
    put_be16(t + 16, inet_checksum(local, remote, IP_PROTO_TCP, t, TCP_HEADER + 4));
    ip_send(local, remote, IP_PROTO_TCP, t, TCP_HEADER + 4);
    tcp_stats.segments_out++;
}

bool tcp_has_unsent_fin(struct sock *s)
{
    struct tcp_conn *c = &s->tcp;
    return c->fin_queued && SEQ_LEQ(c->snd_nxt, c->sbuf_seq + c->sbuf_len);
}

/* The first unacknowledged segment again (fast retransmit, partial ACK). */
void tcp_retransmit_first(struct sock *s)
{
    struct tcp_conn *c = &s->tcp;
    uint32_t length = min32(c->sbuf_len, c->mss);
    uint8_t flags = TCP_ACK;
    if (c->snd_una != c->sbuf_seq)
        length = 0;                             /* only a SYN or FIN is out */
    if (c->fin_queued && length == c->sbuf_len && SEQ_GT(c->snd_max, c->sbuf_seq + c->sbuf_len))
        flags |= TCP_FIN;
    if (length == 0 && !(flags & TCP_FIN))
        return;
    if (length > 0)
        flags |= TCP_PSH;
    send_segment(s, c->snd_una, flags, length);
    c->timing = false;
    c->retransmits++;
    tcp_stats.retransmits++;
}

static uint32_t initial_window(const struct tcp_conn *c)
{
    /* RFC 5681 3.1: min(4 * MSS, max(2 * MSS, 4380 bytes)). */
    uint32_t a = 2 * (uint32_t)c->mss > 4380 ? 2 * (uint32_t)c->mss : 4380;
    return min32(4 * (uint32_t)c->mss, a);
}

/* Is a segment of `length` bytes (ending at `off` + length in the
 * buffer) worth sending now, or better collected (Nagle, SWS)? */
static bool worth_sending(struct sock *s, uint32_t off, uint32_t length, uint32_t flight)
{
    struct tcp_conn *c = &s->tcp;
    if (length >= c->mss)
        return true;
    bool all_of_it = off + length == c->sbuf_len;
    if (!all_of_it)     /* window-limited: wait for more room, unless idle */
        return length > 0 && (flight == 0 || length >= c->max_snd_wnd / 2);
    return s->nodelay || flight == 0;                          /* Nagle */
}

/* The most data a segment of a synchronized connection carries: what
 * both the peer (its SYN's MSS) and the path allow, less the timestamps
 * (K401: the MSS options leave TCP options out, RFC 6691, so every
 * segment's 12 bytes of timestamp come out of the data). */
static uint16_t data_mss(const struct tcp_conn *c)
{
    uint32_t mss = min32(c->peer_mss, c->path_mss);
    if (c->ts_ok)
        mss = mss > 64 + TCP_TS_OPTION ? mss - TCP_TS_OPTION : 64;
    return (uint16_t)(mss < 64 ? 64 : mss);
}

/* K1071, RFC 1191 6.3: TCP_PMTU_RAISE_MS after the path MTU was last
 * lowered, the route's own size is tried again - a route that changed
 * back, or a forged "fragmentation needed", must not shrink a long
 * connection for good. If the path is still small, a router says so
 * again and it is lowered again (tcp.c, PATH MTU). Looked at when there
 * may be something to send, not on a timer: an idle connection needs no
 * bigger segments. */
static void pmtu_raise(struct sock *s)
{
    struct tcp_conn *c = &s->tcp;
    if (tcp_now() - c->pmtu_lowered_at < TCP_PMTU_RAISE_MS)
        return;
    uint32_t mtu = s->mtu != 0 ? s->mtu : ETHERNET_MTU;
    c->path_mss = (uint16_t)min32(mtu - IP_HEADER - TCP_HEADER, 65535);
    c->mss = data_mss(c);
    c->pmtu_lowered = false;
    c->pmtu_may_fragment = false;
    tcp_stats.pmtu_raised++;
}

void tcp_output(struct sock *s)
{
    struct tcp_conn *c = &s->tcp;
    uint32_t state = c->state;
    if (state == SOCKET_STATE_SYN_SENT || state == SOCKET_STATE_SYN_RECEIVED) {
        if (c->snd_nxt == c->iss)
            tcp_send_syn(s);
        else if (c->ack_now && state == SOCKET_STATE_SYN_RECEIVED)
            tcp_send_ack(s);
        return;
    }
    if (c->pmtu_lowered)                        /* (one test when it isn't) */
        pmtu_raise(s);
    bool sending_state = state == SOCKET_STATE_ESTABLISHED || state == SOCKET_STATE_CLOSE_WAIT ||
                         state == SOCKET_STATE_FIN_WAIT_1 || state == SOCKET_STATE_CLOSING ||
                         state == SOCKET_STATE_LAST_ACK;
    if (!sending_state || c->sbuf == NULL) {
        if (c->ack_now && state != SOCKET_STATE_CLOSED && state != SOCKET_STATE_LISTEN)
            tcp_send_ack(s);
        return;
    }
    uint64_t now = tcp_now();
    if (c->snd_una == c->snd_max && c->last_send_ms != 0 && now - c->last_send_ms > c->rto)
        c->cwnd = min32(c->cwnd, initial_window(c));    /* RFC 5681 4.1: idle restart */

    bool sent = false;
    for (;;) {
        uint32_t off = c->snd_nxt - c->sbuf_seq;
        uint32_t avail = off < c->sbuf_len ? c->sbuf_len - off : 0;
        uint32_t flight = c->snd_nxt - c->snd_una;
        uint32_t window = min32(c->snd_wnd, c->cwnd);
        uint32_t usable = window > flight ? window - flight : 0;
        uint32_t length = min32(min32(avail, c->mss), usable);
        bool fin = c->fin_queued && off <= c->sbuf_len && off + length == c->sbuf_len;
        if (length == 0 && !fin)
            break;
        if (!fin && !worth_sending(s, off, length, flight))
            break;
        uint8_t flags = TCP_ACK | (fin ? TCP_FIN : 0);
        if (length > 0 && off + length == c->sbuf_len)
            flags |= TCP_PSH;
        bool fresh = SEQ_GEQ(c->snd_nxt, c->snd_max);
        if (fresh && !c->timing) {
            c->timing = true;
            c->timed_seq = c->snd_nxt;
            c->timed_at = now;
        }
        if (!fresh) {
            c->retransmits++;
            tcp_stats.retransmits++;
        }
        send_segment(s, c->snd_nxt, flags, length);
        c->snd_nxt += length + (fin ? 1 : 0);
        if (SEQ_GT(c->snd_nxt, c->snd_max))
            c->snd_max = c->snd_nxt;
        if (c->t_rexmt == 0)
            tcp_set_timer(s, &c->t_rexmt, current_rto(c));
        c->t_persist = 0;
        sent = true;
        if (fin)
            break;
    }
    /* Data waits, nothing is in flight, and the peer's window is shut:
     * only a probe will ever learn when it opens. */
    bool waiting = SEQ_LT(c->snd_nxt, c->sbuf_seq + c->sbuf_len) || tcp_has_unsent_fin(s);
    if (!sent && waiting && c->snd_wnd == 0 && c->snd_nxt == c->snd_una && c->t_persist == 0) {
        uint64_t delay = (uint64_t)c->rto << (c->persist_backoff < 7 ? c->persist_backoff : 7);
        tcp_set_timer(s, &c->t_persist, delay < 500 ? 500 : delay > TCP_RTO_MAX ? TCP_RTO_MAX : delay);
    }
    if (c->ack_now && !sent)
        tcp_send_ack(s);
}

/* An old sequence number with no data: the peer must answer with an ACK
 * carrying its window (zero-window probes, keepalives). */
void tcp_send_probe(struct sock *s)
{
    send_segment(s, s->tcp.snd_una - 1, TCP_ACK, 0);
}

/* After the program read: tell the peer about the room if it grew
 * enough to matter (a closed window opening above all). */
void tcp_send_window_update(struct sock *s)
{
    struct tcp_conn *c = &s->tcp;
    if (c->state != SOCKET_STATE_ESTABLISHED && c->state != SOCKET_STATE_FIN_WAIT_1 &&
        c->state != SOCKET_STATE_FIN_WAIT_2)
        return;
    uint32_t free = c->rbuf_size - c->rbuf_len;
    uint32_t offered = SEQ_GT(c->rcv_adv, c->rcv_nxt) ? c->rcv_adv - c->rcv_nxt : 0;
    if (free > offered && (free - offered >= 2u * c->mss || free - offered >= c->rbuf_size / 2) &&
        !netlog_receive_paused(s))              /* (K411: it would offer nothing more) */
        tcp_send_ack(s);
}

/* A reset in answer to `tcp` (no connection, or an unacceptable ACK):
 * RFC 9293 3.10.7.1 - its sequence number is what the segment
 * acknowledged, or else it acknowledges the segment. */
/* Resets to the network, at most TCP_RESETS_PER_S a second (all of them
 * together; atomics, as callers may or may not hold inet_lock): a flood
 * of segments to closed ports must not turn this machine into a flood of
 * answers. Our own programs over loopback always hear "refused". */
static uint64_t reset_window_start;
static uint32_t reset_window_count;

static bool reset_allowed(uint32_t to)
{
    if (ip_is_local(to))
        return true;
    uint64_t now = timer_uptime_ms();           /* real seconds, even under a test clock */
    uint64_t start = __atomic_load_n(&reset_window_start, __ATOMIC_RELAXED);
    if (start == 0 || now - start >= 1000) {
        __atomic_store_n(&reset_window_start, now, __ATOMIC_RELAXED);
        __atomic_store_n(&reset_window_count, 0, __ATOMIC_RELAXED);
    }
    return __atomic_add_fetch(&reset_window_count, 1, __ATOMIC_RELAXED) <= TCP_RESETS_PER_S;
}

void tcp_reset_rate_limits(void)
{
    __atomic_store_n(&reset_window_start, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&reset_window_count, 0, __ATOMIC_RELAXED);
}

void tcp_send_reset(uint32_t source, uint32_t destination, const uint8_t *tcp, size_t length)
{
    uint8_t flags = tcp[13];
    if (flags & TCP_RST)
        return;
    if (!reset_allowed(source)) {
        __atomic_fetch_add(&tcp_stats.resets_limited, 1, __ATOMIC_RELAXED);
        return;
    }
    size_t header = (size_t)(tcp[12] >> 4) * 4;
    uint32_t seg_len = (uint32_t)(length - header) + ((flags & TCP_SYN) ? 1 : 0) +
                       ((flags & TCP_FIN) ? 1 : 0);
    uint8_t r[TCP_HEADER];
    memset(r, 0, sizeof r);
    put_be16(r, be16(tcp + 2));
    put_be16(r + 2, be16(tcp));
    if (flags & TCP_ACK) {
        put_be32(r + 4, be32(tcp + 8));
        r[13] = TCP_RST;
    } else {
        put_be32(r + 8, be32(tcp + 4) + seg_len);
        r[13] = TCP_RST | TCP_ACK;
    }
    r[12] = 5 << 4;
    put_be16(r + 16, inet_checksum(destination, source, IP_PROTO_TCP, r, sizeof r));
    ip_send(destination, source, IP_PROTO_TCP, r, sizeof r);
    __atomic_fetch_add(&tcp_stats.resets_out, 1, __ATOMIC_RELAXED);
}

/* RST for one of our connections (aborting it). */
void tcp_send_rst_for(struct sock *s)
{
    send_segment(s, s->tcp.snd_nxt, TCP_RST | TCP_ACK, 0);
    tcp_stats.resets_out++;
}

/* ------------------------------------------------------------ opening -- */

static uint8_t choose_wscale(uint32_t buffer)
{
    uint8_t shift = 0;
    while ((buffer >> shift) > 65535 && shift < 14)
        shift++;
    return shift;
}

void tcp_init_conn(struct sock *s)
{
    struct tcp_conn *c = &s->tcp;
    c->state = SOCKET_STATE_CLOSED;
    list_init(&c->half_open);
    list_init(&c->ready);
    list_node_init(&c->child_node);
    c->rto = TCP_RTO_INITIAL;
    c->mss = TCP_DEFAULT_MSS;
    c->ssthresh = UINT32_MAX / 2;
}

/* Sequence numbers, MSS and windows for a new connection to/from
 * `s->remote_*` (both opens). */
int tcp_prepare(struct sock *s)
{
    struct tcp_conn *c = &s->tcp;
    int err = isn_and_ts_offset(s->local_address, s->local_port, s->remote_address,
                                s->remote_port, &c->iss, &c->ts_offset);
    if (err < 0)
        return err;
    c->snd_una = c->snd_nxt = c->snd_max = c->iss;
    c->sbuf_seq = c->iss + 1;
    c->recover = c->iss;
    uint32_t mtu = s->mtu != 0 ? s->mtu : ETHERNET_MTU;
    c->path_mss = (uint16_t)min32(mtu - IP_HEADER - TCP_HEADER, 65535);
    c->mss = (uint16_t)min32(c->path_mss, TCP_DEFAULT_MSS);
    c->rcv_wscale = choose_wscale(s->rcvbuf_size);
    c->rto = TCP_RTO_INITIAL;
    c->backoff = 0;
    c->ssthresh = UINT32_MAX / 2;
    c->ts_ok = c->syn_ts = false;               /* (until the SYNs say) */
    c->ts_recent = c->last_ack_sent = 0;
    c->ts_recent_at = 0;
    c->pmtu_lowered = c->pmtu_may_fragment = false;
    c->pmtu_lowered_at = 0;
    return 0;
}

int tcp_connect(struct sock *s)
{
    struct tcp_conn *c = &s->tcp;
    int err = tcp_prepare(s);
    if (err < 0)
        return err;
    c->state = SOCKET_STATE_SYN_SENT;
    tcp_stats.active_opens++;
    tcp_send_syn(s);
    return 0;
}

/* Both opens end here: the handshake is complete. */
void tcp_established(struct sock *s)
{
    struct tcp_conn *c = &s->tcp;
    c->state = SOCKET_STATE_ESTABLISHED;
    c->mss = data_mss(c);
    c->cwnd = initial_window(c);
    c->t_rexmt = 0;
    c->backoff = 0;
    c->last_receive_ms = tcp_now();
    if (!c->ws_ok)
        c->rcv_wscale = c->snd_wscale = 0;
    if (s->keepalive)
        tcp_set_timer(s, &c->t_keep, tcp_keepalive_idle_ms);
}

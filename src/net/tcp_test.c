/*
 * tcp_test.c - TCP driven by hand-made segments, and over a bad link.
 *
 * THE HARNESS. ip.c's test tap (ip_set_test_tap) catches every packet
 * sent to the documentation networks 192.0.2.0/24 and 198.51.100.0/24.
 * Our sockets live at 198.51.100.1 and talk to a pretend peer at
 * 192.0.2.2: each test reads what the stack sent (take()) and answers
 * with segments it builds itself (inject()) - exactly the bytes a real
 * peer would send, through the normal receive path. So every rule of
 * RFC 9293 can be checked one segment at a time.
 *
 * THE LOSSY LINK. For retransmission and congestion control, both ends
 * are real sockets of this stack (client at 198.51.100.1, server at
 * 192.0.2.2), and the test is the wire between them: it drops,
 * duplicates, reorders and delays packets with a fixed random sequence,
 * and the data must still arrive exactly.
 */
#include "test/ktest.h"
#include "net/inet.h"
#include "net/net.h"
#include "net/firewall.h"
#include "net/fwguard.h"
#include "net/netlog.h"
#include "proc/cred.h"
#include "proc/accounts.h"
#include "security/agents.h"
#include "drivers/timer.h"
#include "sched/thread.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/kprintf.h"

#define F_FIN 0x01
#define F_SYN 0x02
#define F_RST 0x04
#define F_PSH 0x08
#define F_ACK 0x10

#define ME      TEST_NET_A              /* 198.51.100.1: our sockets */
#define PEER    TEST_NET_B              /* 192.0.2.2: the pretend peer */

/* ------------------------------------------------------------ the tap -- */

struct captured {
    struct list_node node;
    size_t length;
    uint8_t data[];
};
static struct spinlock tap_lock = SPINLOCK_INIT("test tap");
static struct list_node tap_queue = LIST_INIT(tap_queue);

static void tap(const uint8_t *ip, size_t length)
{
    struct captured *c = kmalloc(sizeof *c + length);
    if (c == NULL)
        return;
    c->length = length;
    memcpy(c->data, ip, length);
    uint64_t flags = spin_lock_irqsave(&tap_lock);
    list_push_back(&tap_queue, &c->node);
    spin_unlock_irqrestore(&tap_lock, flags);
}

static struct captured *tap_pop(void)
{
    uint64_t flags = spin_lock_irqsave(&tap_lock);
    struct list_node *node = list_pop_front(&tap_queue);
    spin_unlock_irqrestore(&tap_lock, flags);
    return node ? list_entry(node, struct captured, node) : NULL;
}

static void tap_clear(void)
{
    struct captured *c;
    while ((c = tap_pop()) != NULL)
        kfree(c);
}

/* A test that failed half-way leaves its connection behind (a failed
 * check returns at once); it must not talk into the next test. */
static void abort_leftovers(void)
{
    uint64_t flags = spin_lock_irqsave(&inet_lock);
    list_for_each_safe(node, &sock_table) {
        struct sock *s = list_entry(node, struct sock, node);
        uint32_t net = s->remote_address & 0xFFFFFF00u;
        bool ours = net == (PEER & 0xFFFFFF00u) || net == (ME & 0xFFFFFF00u);
        if (s->type != SOCKET_STREAM || !ours || s->tcp.state == SOCKET_STATE_CLOSED)
            continue;
        kobject_get(&s->object);
        tcp_enter_closed(s, -ECONNABORTED);
        kobject_put(&s->object);
    }
    tcp_tw_clear();                             /* K1059: TIME_WAIT records too */
    spin_unlock_irqrestore(&inet_lock, flags);
}

/* The ports the tests' listeners use, and the closed port 9: the pretend
 * peer is "the network" for the firewall (firewall.h), so they must be
 * allowed - temporarily, never saved. */
static const uint16_t open_ports[] = { 9, 7070, 18080 };

static void harness_start(uint32_t mtu)
{
    tcp_test_clock_stop();                      /* (a failed test may have left it) */
    abort_leftovers();
    tap_clear();
    tcp_reset_rate_limits();
    /* The pretend peer's SYNs all come from a few addresses: each test
     * starts with the guard's buckets full (fwguard.h; its own tests are
     * in fwguard_test.c). */
    fwguard_test_reset();
    for (size_t i = 0; i < sizeof open_ports / sizeof open_ports[0]; i++)
        firewall_allow_temporary(FIREWALL_TCP, open_ports[i], open_ports[i]);
    ip_set_test_tap(tap, mtu);
}

static void harness_stop(void)
{
    ip_set_test_tap(NULL, 0);
    thread_sleep_ms(5);
    tap_clear();
    for (size_t i = 0; i < sizeof open_ports / sizeof open_ports[0]; i++)
        firewall_remove_temporary(FIREWALL_TCP, open_ports[i], open_ports[i]);
}

/* A segment as the peer sees it. */
struct seen {
    bool ok;
    uint32_t source, destination;
    uint16_t source_port, destination_port;
    uint32_t seq, ack;
    uint8_t flags;
    uint16_t window;
    uint32_t length;
    uint16_t mss;
    int wscale;
    bool df;                            /* K1071: IP's "don't fragment" */
    bool ts;                            /* K401: a timestamp option */
    uint32_t tsval, tsecr;
    uint8_t data[64];                   /* the first bytes only */
};

static bool decode(const struct captured *c, struct seen *out)
{
    memset(out, 0, sizeof *out);
    const uint8_t *ip = c->data;
    if (c->length < 40 || ip[9] != IP_PROTO_TCP || net_checksum(ip, 20) != 0)
        return false;
    const uint8_t *t = ip + 20;
    size_t length = c->length - 20;
    if (inet_checksum(be32(ip + 12), be32(ip + 16), IP_PROTO_TCP, t, length) != 0)
        return false;
    size_t header = (size_t)(t[12] >> 4) * 4;
    out->source = be32(ip + 12);
    out->destination = be32(ip + 16);
    out->df = (be16(ip + 6) & 0x4000) != 0;
    out->source_port = be16(t);
    out->destination_port = be16(t + 2);
    out->seq = be32(t + 4);
    out->ack = be32(t + 8);
    out->flags = t[13];
    out->window = be16(t + 14);
    out->length = (uint32_t)(length - header);
    out->wscale = -1;
    for (size_t i = 20; i < header;) {
        if (t[i] == 0)
            break;
        if (t[i] == 1) {
            i++;
            continue;
        }
        if (t[i] == 2)
            out->mss = be16(t + i + 2);
        if (t[i] == 3)
            out->wscale = t[i + 2];
        if (t[i] == 8 && t[i + 1] == 10 && i + 10 <= header) {
            out->ts = true;
            out->tsval = be32(t + i + 2);
            out->tsecr = be32(t + i + 6);
        }
        i += t[i + 1] ? t[i + 1] : 1;
    }
    size_t copy = out->length < sizeof out->data ? out->length : sizeof out->data;
    memcpy(out->data, t + header, copy);
    out->ok = true;
    return true;
}

/* The next segment the stack sends, waiting up to `ms`. */
static bool take(struct seen *out, uint64_t ms)
{
    uint64_t end = timer_uptime_ms() + ms;
    for (;;) {
        struct captured *c = tap_pop();
        if (c != NULL) {
            bool ok = decode(c, out);
            kfree(c);
            if (ok)
                return true;
            continue;
        }
        if (timer_uptime_ms() >= end) {
            memset(out, 0, sizeof *out);
            return false;
        }
        thread_sleep_ms(1);
    }
}

/* Nothing sent for `ms`. */
static bool quiet(uint64_t ms)
{
    struct seen s;
    return !take(&s, ms);
}

/* A pretend machine at `from` sends a segment to our address `to`.
 * `options` (a multiple of 4 bytes) may be NULL. */
static void inject_between(uint32_t from, uint32_t to, uint16_t source_port,
                           uint16_t destination_port, uint32_t seq, uint32_t ack,
                           uint8_t flags, uint16_t window, const uint8_t *options,
                           size_t options_length, const void *data, size_t length)
{
    size_t header = 20 + options_length;
    size_t total = 20 + header + length;
    uint8_t *p = kzalloc(total);
    if (p == NULL)
        return;
    p[0] = 0x45;
    put_be16(p + 2, (uint16_t)total);
    p[8] = 64;
    p[9] = IP_PROTO_TCP;
    put_be32(p + 12, from);
    put_be32(p + 16, to);
    put_be16(p + 10, net_checksum(p, 20));
    uint8_t *t = p + 20;
    put_be16(t, source_port);
    put_be16(t + 2, destination_port);
    put_be32(t + 4, seq);
    put_be32(t + 8, ack);
    t[12] = (uint8_t)((header / 4) << 4);
    t[13] = flags;
    put_be16(t + 14, window);
    if (options_length)
        memcpy(t + 20, options, options_length);
    if (length)
        memcpy(t + header, data, length);
    put_be16(t + 16, inet_checksum(from, to, IP_PROTO_TCP, t, header + length));
    ip_input_packet(p, total);
    kfree(p);
}

/* A pretend machine at `from` (in 192.0.2.0/24) sends a segment to us. */
static void inject_from(uint32_t from, uint16_t source_port, uint16_t destination_port,
                        uint32_t seq, uint32_t ack, uint8_t flags, uint16_t window,
                        const uint8_t *options, size_t options_length, const void *data,
                        size_t length)
{
    inject_between(from, ME, source_port, destination_port, seq, ack, flags, window, options,
                   options_length, data, length);
}

/* The peer (192.0.2.2) sends a segment. */
static void inject(uint16_t source_port, uint16_t destination_port, uint32_t seq, uint32_t ack,
                   uint8_t flags, uint16_t window, const uint8_t *options, size_t options_length,
                   const void *data, size_t length)
{
    inject_from(PEER, source_port, destination_port, seq, ack, flags, window, options,
                options_length, data, length);
}

#define PEER_PORT   4000
#define WAIT_MS     500

/* A connected pair: our socket `s` (non-blocking) and the peer's
 * numbers. The peer offers `window` with scale `wscale` (-1: none). */
struct conn {
    struct sock *s;
    uint16_t port;              /* ours */
    uint32_t peer_seq;          /* next sequence number the peer sends */
    uint32_t our_seq;           /* next one we send (what the peer ACKs) */
};

static bool open_active_isn(struct conn *k, uint16_t window, int wscale, uint16_t mss,
                            uint32_t peer_isn);

static bool open_active(struct conn *k, uint16_t window, int wscale, uint16_t mss)
{
    return open_active_isn(k, window, wscale, mss, 1000000);
}

/* As open_active, the peer's initial sequence number `peer_isn`. */
static bool open_active_isn(struct conn *k, uint16_t window, int wscale, uint16_t mss,
                            uint32_t peer_isn)
{
    if (sock_create(SOCKET_STREAM, &k->s) < 0)
        return false;
    sock_setopt(k->s, SOCKET_OPT_NONBLOCK, 1);
    if (sock_connect(k->s, PEER, 80) != -EINPROGRESS)
        return false;
    struct seen syn;
    if (!take(&syn, WAIT_MS) || syn.flags != F_SYN || syn.destination_port != 80)
        return false;
    k->port = syn.source_port;
    k->our_seq = syn.seq + 1;
    k->peer_seq = peer_isn;
    uint8_t options[8] = { 2, 4, (uint8_t)(mss >> 8), (uint8_t)mss, 1, 3, 3, 0 };
    options[7] = wscale < 0 ? 0 : (uint8_t)wscale;
    if (wscale < 0)
        options[5] = options[6] = options[7] = 1;   /* NOPs: no scaling */
    inject(80, k->port, k->peer_seq, k->our_seq, F_SYN | F_ACK, window, options, 8, NULL, 0);
    k->peer_seq++;
    struct seen ack;
    if (!take(&ack, WAIT_MS) || ack.flags != F_ACK || ack.ack != k->peer_seq ||
        ack.seq != k->our_seq)
        return false;
    return k->s->tcp.state == SOCKET_STATE_ESTABLISHED;
}

static void conn_drop(struct conn *k)
{
    if (k->s == NULL)
        return;
    uint64_t flags = spin_lock_irqsave(&inet_lock);
    if (k->s->tcp.state != SOCKET_STATE_CLOSED)
        tcp_abort(k->s, 0);
    spin_unlock_irqrestore(&inet_lock, flags);
    sock_close(k->s);
    k->s = NULL;
}

static uint32_t state_of(struct sock *s)
{
    return __atomic_load_n(&s->tcp.state, __ATOMIC_RELAXED);
}

/* ---------------------------------------------------------- the tests -- */

KTEST(tcp_active_open_sends_a_proper_syn_and_completes)
{
    harness_start(1500);
    size_t sockets = sock_count();
    struct sock *s;
    KCHECK_EQ(sock_create(SOCKET_STREAM, &s), 0);
    sock_setopt(s, SOCKET_OPT_NONBLOCK, 1);
    KCHECK_EQ(sock_connect(s, PEER, 80), -EINPROGRESS);
    KCHECK_EQ(sock_connect(s, PEER, 80), -EALREADY);
    struct seen syn;
    KCHECK(take(&syn, WAIT_MS));
    KCHECK_EQ(syn.flags, F_SYN);
    KCHECK_EQ(syn.source, ME);
    KCHECK_EQ(syn.destination, PEER);
    KCHECK_EQ(syn.mss, 1460);                   /* MTU 1500 - 40 */
    KCHECK_EQ(syn.wscale, 2);                   /* 128 KiB buffer >> 2 fits 16 bits */
    KCHECK(syn.source_port >= SOCKET_EPHEMERAL_FIRST);
    KCHECK_EQ(sock_poll(s) & HANDLE_WRITABLE, 0);

    /* The SYN is sent again (RFC 6298: after 1 s), with the same ISN. */
    struct seen again;
    KCHECK(take(&again, 1500));
    KCHECK_EQ(again.flags, F_SYN);
    KCHECK_EQ(again.seq, syn.seq);

    uint8_t options[8] = { 2, 4, 0x05, 0xB4, 1, 3, 3, 5 };      /* MSS 1460, scale 5 */
    inject(80, syn.source_port, 7777, syn.seq + 1, F_SYN | F_ACK, 1000, options, 8, NULL, 0);
    struct seen ack;
    KCHECK(take(&ack, WAIT_MS));
    KCHECK_EQ(ack.flags, F_ACK);
    KCHECK_EQ(ack.seq, syn.seq + 1);
    KCHECK_EQ(ack.ack, 7778);
    KCHECK_EQ(state_of(s), SOCKET_STATE_ESTABLISHED);
    KCHECK(s->tcp.ws_ok);
    KCHECK_EQ(s->tcp.snd_wnd, 1000);            /* a SYN's window is not scaled */
    KCHECK_EQ(s->tcp.mss, 1460);
    KCHECK(sock_poll(s) & HANDLE_WRITABLE);
    KCHECK_EQ(sock_connect(s, PEER, 80), -EISCONN);

    /* A later window is scaled: 100 << 5. */
    inject(80, syn.source_port, 7778, syn.seq + 1, F_ACK, 100, NULL, 0, NULL, 0);
    KCHECK_EQ(s->tcp.snd_wnd, 3200);

    sock_close(s);                              /* FIN */
    struct seen fin;
    KCHECK(take(&fin, WAIT_MS));
    KCHECK_EQ(fin.flags, F_FIN | F_ACK);
    KCHECK_EQ(fin.seq, syn.seq + 1);
    inject(80, syn.source_port, 7778, syn.seq + 2, F_ACK | F_FIN, 100, NULL, 0, NULL, 0);
    struct seen last;
    KCHECK(take(&last, WAIT_MS));
    KCHECK_EQ(last.flags, F_ACK);
    KCHECK_EQ(last.ack, 7779);
    uint32_t saved = tcp_msl_ms;
    tcp_msl_ms = 20;                            /* TIME_WAIT: shortened for the test */
    inject(80, syn.source_port, 7778, syn.seq + 2, F_ACK | F_FIN, 100, NULL, 0, NULL, 0);
    KCHECK(take(&last, WAIT_MS));               /* a repeated FIN is ACKed again */
    KCHECK_EQ(last.ack, 7779);
    uint64_t end = timer_uptime_ms() + 3000;
    while (sock_count() != sockets && timer_uptime_ms() < end)
        thread_sleep_ms(5);
    tcp_msl_ms = saved;
    KCHECK_EQ(sock_count(), sockets);           /* TIME_WAIT ended: all freed */
    harness_stop();
}

KTEST(tcp_data_flows_both_ways_in_order_and_out_of_order)
{
    harness_start(1500);
    struct conn k = { 0 };
    KCHECK(open_active(&k, 65535, 0, 1460));
    /* We send: one segment, PSH, our sequence numbers. */
    KCHECK_EQ(sock_send(k.s, "hello", 5), 5);
    struct seen d;
    KCHECK(take(&d, WAIT_MS));
    KCHECK_EQ(d.flags, F_ACK | F_PSH);
    KCHECK_EQ(d.seq, k.our_seq);
    KCHECK_EQ(d.length, 5);
    KCHECK_EQ(memcmp(d.data, "hello", 5), 0);
    /* Nagle: while "hello" is unacknowledged, small pieces wait... */
    KCHECK_EQ(sock_send(k.s, "ab", 2), 2);
    KCHECK(quiet(60));
    /* ...and go when it is acknowledged. */
    inject(80, k.port, k.peer_seq, k.our_seq + 5, F_ACK, 65535, NULL, 0, NULL, 0);
    KCHECK(take(&d, WAIT_MS));
    KCHECK_EQ(d.length, 2);
    KCHECK_EQ(d.seq, k.our_seq + 5);
    k.our_seq += 7;
    inject(80, k.port, k.peer_seq, k.our_seq, F_ACK, 65535, NULL, 0, NULL, 0);

    /* The peer sends "WORLD" before "hello ": a hole, so an immediate
     * duplicate ACK; then the hole fills and both are readable. */
    inject(80, k.port, k.peer_seq + 6, k.our_seq, F_ACK, 65535, NULL, 0, "WORLD", 5);
    struct seen dup;
    KCHECK(take(&dup, WAIT_MS));
    KCHECK_EQ(dup.ack, k.peer_seq);
    char buffer[32];
    KCHECK_EQ(sock_recv(k.s, buffer, sizeof buffer), -EAGAIN);
    inject(80, k.port, k.peer_seq, k.our_seq, F_ACK, 65535, NULL, 0, "hello ", 6);
    struct seen ack;
    KCHECK(take(&ack, WAIT_MS));
    KCHECK_EQ(ack.ack, k.peer_seq + 11);        /* both, at once */
    KCHECK_EQ(sock_recv(k.s, buffer, sizeof buffer), 11);
    KCHECK_EQ(memcmp(buffer, "hello WORLD", 11), 0);
    k.peer_seq += 11;

    /* A duplicate (already received) is ACKed and dropped. */
    inject(80, k.port, k.peer_seq - 5, k.our_seq, F_ACK, 65535, NULL, 0, "WORLD", 5);
    KCHECK(take(&ack, WAIT_MS));
    KCHECK_EQ(ack.ack, k.peer_seq);
    KCHECK_EQ(sock_recv(k.s, buffer, sizeof buffer), -EAGAIN);

    /* Delayed ACK: one small segment is acknowledged after ~40 ms, not
     * at once; the second segment in a row is acknowledged at once. */
    inject(80, k.port, k.peer_seq, k.our_seq, F_ACK, 65535, NULL, 0, "x", 1);
    KCHECK(quiet(15));
    KCHECK(take(&ack, 200));
    KCHECK_EQ(ack.ack, k.peer_seq + 1);
    inject(80, k.port, k.peer_seq + 1, k.our_seq, F_ACK, 65535, NULL, 0, "y", 1);
    inject(80, k.port, k.peer_seq + 2, k.our_seq, F_ACK, 65535, NULL, 0, "z", 1);
    KCHECK(take(&ack, 10));
    KCHECK_EQ(ack.ack, k.peer_seq + 3);
    k.peer_seq += 3;

    /* The peer closes: we read the end of the stream (0). */
    inject(80, k.port, k.peer_seq, k.our_seq, F_ACK | F_FIN, 65535, NULL, 0, NULL, 0);
    KCHECK(take(&ack, WAIT_MS));
    KCHECK_EQ(ack.ack, k.peer_seq + 1);
    KCHECK_EQ(state_of(k.s), SOCKET_STATE_CLOSE_WAIT);
    KCHECK_EQ(sock_recv(k.s, buffer, sizeof buffer), 3);
    KCHECK_EQ(sock_recv(k.s, buffer, sizeof buffer), 0);
    KCHECK(sock_poll(k.s) & HANDLE_READABLE);
    /* We close too: LAST_ACK, then CLOSED when our FIN is ACKed. */
    KCHECK_EQ(sock_shutdown(k.s, SOCKET_SHUT_WRITE), 0);
    struct seen fin;
    KCHECK(take(&fin, WAIT_MS));
    KCHECK(fin.flags & F_FIN);
    KCHECK_EQ(state_of(k.s), SOCKET_STATE_LAST_ACK);
    inject(80, k.port, k.peer_seq + 1, fin.seq + 1, F_ACK, 65535, NULL, 0, NULL, 0);
    KCHECK_EQ(state_of(k.s), SOCKET_STATE_CLOSED);
    KCHECK(sock_poll(k.s) & HANDLE_HUNG_UP);
    KCHECK_EQ(sock_send(k.s, "late", 4), -EPIPE);
    sock_close(k.s);
    harness_stop();
}

KTEST(tcp_resets_need_the_exact_sequence_number_rfc5961)
{
    harness_start(1500);
    struct conn k = { 0 };
    KCHECK(open_active(&k, 65535, 0, 1460));
    /* In the window but not exact: a challenge ACK, the connection lives. */
    inject(80, k.port, k.peer_seq + 100, 0, F_RST, 0, NULL, 0, NULL, 0);
    struct seen ack;
    KCHECK(take(&ack, WAIT_MS));
    KCHECK_EQ(ack.flags, F_ACK);
    KCHECK_EQ(ack.ack, k.peer_seq);
    KCHECK_EQ(state_of(k.s), SOCKET_STATE_ESTABLISHED);
    /* Outside the window: ignored silently. */
    inject(80, k.port, k.peer_seq - 70000, 0, F_RST, 0, NULL, 0, NULL, 0);
    KCHECK(quiet(30));
    KCHECK_EQ(state_of(k.s), SOCKET_STATE_ESTABLISHED);
    /* A SYN on an established connection: a challenge ACK too. */
    inject(80, k.port, k.peer_seq + 5, 0, F_SYN, 1000, NULL, 0, NULL, 0);
    KCHECK(take(&ack, WAIT_MS));
    KCHECK_EQ(ack.flags, F_ACK);
    KCHECK_EQ(state_of(k.s), SOCKET_STATE_ESTABLISHED);
    /* An ACK for data never sent is answered, not believed. */
    inject(80, k.port, k.peer_seq, k.our_seq + 5000, F_ACK, 1000, NULL, 0, NULL, 0);
    KCHECK(take(&ack, WAIT_MS));
    KCHECK_EQ(k.s->tcp.snd_una, k.our_seq);
    /* Challenge ACKs are rate limited: a flood gets at most 10 a second. */
    tap_clear();
    for (int i = 0; i < 50; i++)
        inject(80, k.port, k.peer_seq + 200 + (uint32_t)i, 0, F_RST, 0, NULL, 0, NULL, 0);
    int answers = 0;
    while (take(&ack, 20))
        answers++;
    KCHECK(answers <= 10);
    /* Exactly at rcv_nxt: reset. */
    inject(80, k.port, k.peer_seq, 0, F_RST, 0, NULL, 0, NULL, 0);
    KCHECK_EQ(state_of(k.s), SOCKET_STATE_CLOSED);
    char b[4];
    KCHECK_EQ(sock_recv(k.s, b, 4), -ECONNRESET);
    KCHECK_EQ(sock_recv(k.s, b, 4), 0);
    sock_close(k.s);
    harness_stop();
}

KTEST(tcp_refused_connections_and_resets_for_closed_ports)
{
    harness_start(1500);
    struct sock *s;
    KCHECK_EQ(sock_create(SOCKET_STREAM, &s), 0);
    sock_setopt(s, SOCKET_OPT_NONBLOCK, 1);
    KCHECK_EQ(sock_connect(s, PEER, 81), -EINPROGRESS);
    struct seen syn;
    KCHECK(take(&syn, WAIT_MS));
    /* A RST without an ACK of our SYN can't be trusted: ignored. */
    inject(81, syn.source_port, 0, 0, F_RST, 0, NULL, 0, NULL, 0);
    KCHECK_EQ(state_of(s), SOCKET_STATE_SYN_SENT);
    /* An ACK for the wrong number gets a reset back. */
    inject(81, syn.source_port, 5, syn.seq + 99, F_ACK, 0, NULL, 0, NULL, 0);
    struct seen rst;
    KCHECK(take(&rst, WAIT_MS));
    KCHECK_EQ(rst.flags, F_RST);
    KCHECK_EQ(rst.seq, syn.seq + 99);
    /* "Connection refused": RST+ACK for our SYN. */
    inject(81, syn.source_port, 0, syn.seq + 1, F_RST | F_ACK, 0, NULL, 0, NULL, 0);
    KCHECK_EQ(state_of(s), SOCKET_STATE_CLOSED);
    KCHECK_EQ(sock_getopt(s, SOCKET_OPT_ERROR), ECONNREFUSED);
    sock_close(s);

    /* A segment for a port where nobody listens: RST (RFC 9293 3.10.7.1). */
    inject(5555, 9, 1234, 0, F_SYN, 1000, NULL, 0, NULL, 0);
    KCHECK(take(&rst, WAIT_MS));
    KCHECK_EQ(rst.flags, F_RST | F_ACK);
    KCHECK_EQ(rst.ack, 1235);
    KCHECK_EQ(rst.seq, 0);
    inject(5555, 9, 1234, 777, F_ACK, 1000, NULL, 0, "data", 4);
    KCHECK(take(&rst, WAIT_MS));
    KCHECK_EQ(rst.flags, F_RST);
    KCHECK_EQ(rst.seq, 777);
    inject(5555, 9, 1234, 777, F_RST, 1000, NULL, 0, NULL, 0);
    KCHECK(quiet(30));                          /* never a RST for a RST */
    harness_stop();
}

KTEST(tcp_passive_open_backlog_and_syn_flood)
{
    harness_start(1500);
    size_t sockets = sock_count();
    struct sock *l;
    KCHECK_EQ(sock_create(SOCKET_STREAM, &l), 0);
    sock_setopt(l, SOCKET_OPT_NONBLOCK, 1);
    KCHECK_EQ(sock_bind(l, 0, 18080), 0);
    KCHECK_EQ(sock_listen(l, 4), 0);
    struct sock *child;
    KCHECK_EQ(sock_accept(l, &child), -EAGAIN);
    KCHECK_EQ(sock_poll(l) & HANDLE_READABLE, 0);

    /* A flood of SYNs that never complete: at most the backlog is kept. */
    for (uint16_t i = 0; i < 40; i++)
        inject((uint16_t)(20000 + i), 18080, 1000u * i, 0, F_SYN, 8192, NULL, 0, NULL, 0);
    KCHECK(l->tcp.half_open_count <= 4);
    tap_clear();

    /* A real client still gets in: the oldest half-open one gives way. */
    uint8_t options[4] = { 2, 4, 0x02, 0x18 };                  /* MSS 536 */
    inject(31000, 18080, 5000, 0, F_SYN, 8192, options, 4, NULL, 0);
    struct seen synack;
    KCHECK(take(&synack, WAIT_MS));
    KCHECK_EQ(synack.flags, F_SYN | F_ACK);
    KCHECK_EQ(synack.ack, 5001);
    KCHECK_EQ(synack.destination_port, 31000);
    KCHECK_EQ(synack.wscale, -1);               /* the client didn't offer scaling */
    /* Its SYN repeated (our SYN-ACK was lost): the SYN-ACK again. */
    inject(31000, 18080, 5000, 0, F_SYN, 8192, options, 4, NULL, 0);
    struct seen again;
    KCHECK(take(&again, WAIT_MS));
    KCHECK_EQ(again.seq, synack.seq);
    inject(31000, 18080, 5001, synack.seq + 1, F_ACK, 8192, NULL, 0, "GET", 3);
    KCHECK(sock_poll(l) & HANDLE_READABLE);
    KCHECK_EQ(sock_accept(l, &child), 0);
    KCHECK_EQ(child->remote_port, 31000);
    KCHECK_EQ(child->tcp.mss, 536);
    char b[8];
    KCHECK_EQ(sock_recv(child, b, sizeof b), 3);    /* data with the last ACK */
    KCHECK_EQ(memcmp(b, "GET", 3), 0);
    /* A bare ACK to the listener (no such half-open connection): RST. */
    tap_clear();
    inject(31001, 18080, 1, 12345, F_ACK, 8192, NULL, 0, NULL, 0);
    struct seen rst;
    KCHECK(take(&rst, WAIT_MS));
    KCHECK_EQ(rst.flags, F_RST);
    KCHECK_EQ(rst.seq, 12345);

    /* Closing the listener resets what nobody accepted. */
    tap_clear();
    sock_close(l);
    child->user_closed = false;                 /* (still ours) */
    uint64_t flags = spin_lock_irqsave(&inet_lock);
    tcp_abort(child, 0);
    spin_unlock_irqrestore(&inet_lock, flags);
    sock_close(child);
    uint64_t end = timer_uptime_ms() + 1000;
    while (sock_count() != sockets && timer_uptime_ms() < end)
        thread_sleep_ms(5);
    KCHECK_EQ(sock_count(), sockets);
    harness_stop();
}

KTEST(tcp_simultaneous_open_and_simultaneous_close)
{
    harness_start(1500);
    struct sock *s;
    KCHECK_EQ(sock_create(SOCKET_STREAM, &s), 0);
    sock_setopt(s, SOCKET_OPT_NONBLOCK, 1);
    KCHECK_EQ(sock_connect(s, PEER, 90), -EINPROGRESS);
    struct seen syn;
    KCHECK(take(&syn, WAIT_MS));
    /* The peer connects to us at the same time: its own SYN, no ACK. */
    uint8_t options[8] = { 2, 4, 0x05, 0xB4, 1, 3, 3, 1 };
    inject(90, syn.source_port, 500, 0, F_SYN, 4000, options, 8, NULL, 0);
    struct seen synack;
    KCHECK(take(&synack, WAIT_MS));
    KCHECK_EQ(synack.flags, F_SYN | F_ACK);
    KCHECK_EQ(synack.seq, syn.seq);
    KCHECK_EQ(synack.ack, 501);
    KCHECK_EQ(state_of(s), SOCKET_STATE_SYN_RECEIVED);
    /* Its SYN-ACK arrives: our ACK (it is "old" by one), then its ACK. */
    inject(90, syn.source_port, 500, syn.seq + 1, F_SYN | F_ACK, 4000, options, 8, NULL, 0);
    inject(90, syn.source_port, 501, syn.seq + 1, F_ACK, 4000, NULL, 0, NULL, 0);
    KCHECK_EQ(state_of(s), SOCKET_STATE_ESTABLISHED);
    tap_clear();
    /* Both close at once: FIN_WAIT_1 -> CLOSING -> TIME_WAIT. */
    KCHECK_EQ(sock_shutdown(s, SOCKET_SHUT_WRITE), 0);
    struct seen fin;
    KCHECK(take(&fin, WAIT_MS));
    KCHECK(fin.flags & F_FIN);
    inject(90, syn.source_port, 501, syn.seq + 1, F_FIN | F_ACK, 4000, NULL, 0, NULL, 0);
    KCHECK_EQ(state_of(s), SOCKET_STATE_CLOSING);
    inject(90, syn.source_port, 502, syn.seq + 2, F_ACK, 4000, NULL, 0, NULL, 0);
    KCHECK_EQ(state_of(s), SOCKET_STATE_TIME_WAIT);
    KCHECK(sock_poll(s) & HANDLE_HUNG_UP);
    uint64_t flags = spin_lock_irqsave(&inet_lock);
    tcp_enter_closed(s, 0);
    spin_unlock_irqrestore(&inet_lock, flags);
    sock_close(s);
    harness_stop();
}

/* K1071: a router at 192.0.2.1 says "fragmentation needed, the next hop
 * takes `mtu`" about our segment `seq` on connection `k` (RFC 1191: the
 * original IP header and the first 8 bytes of TCP quoted). */
static void inject_frag_needed(const struct conn *k, uint32_t seq, uint16_t mtu)
{
    uint8_t p[20 + 8 + 28];
    memset(p, 0, sizeof p);
    p[0] = 0x45;
    put_be16(p + 2, sizeof p);
    p[8] = 64;
    p[9] = IP_PROTO_ICMP;
    put_be32(p + 12, NET_IPV4(192, 0, 2, 1));
    put_be32(p + 16, ME);
    put_be16(p + 10, net_checksum(p, 20));
    uint8_t *icmp = p + 20;
    icmp[0] = 3;                                /* destination unreachable */
    icmp[1] = 4;                                /* fragmentation needed */
    put_be16(icmp + 6, mtu);
    uint8_t *q = icmp + 8;                      /* our segment's header */
    q[0] = 0x45;
    put_be16(q + 2, 1500);
    put_be16(q + 6, 0x4000);
    q[8] = 64;
    q[9] = IP_PROTO_TCP;
    put_be32(q + 12, ME);
    put_be32(q + 16, PEER);
    put_be16(q + 10, net_checksum(q, 20));
    put_be16(q + 20, k->port);
    put_be16(q + 22, 80);
    put_be32(q + 24, seq);
    put_be16(icmp + 2, net_checksum(icmp, 8 + 28));
    ip_input_packet(p, sizeof p);
}

/* The peer acknowledges everything sent, again and again, until the send
 * buffer is empty (Nagle holds a short tail back until then). */
static void ack_all(struct conn *k)
{
    for (int i = 0; i < 64 && __atomic_load_n(&k->s->tcp.sbuf_len, __ATOMIC_RELAXED) > 0; i++) {
        uint32_t sent = __atomic_load_n(&k->s->tcp.snd_max, __ATOMIC_RELAXED);
        if (k->s->tcp.fin_queued)
            break;
        inject(80, k->port, k->peer_seq, sent, F_ACK, 65535, NULL, 0, NULL, 0);
        k->our_seq = sent;
    }
    tap_clear();
}

/* The first data segment the stack sends next (pure ACKs skipped). */
static bool take_data(struct seen *d)
{
    while (take(d, WAIT_MS))
        if (d->length > 0)
            return true;
    return false;
}

static void path_mtu_body(struct ktest_context *ktest_ctx, struct conn *k, uint8_t *data,
                          size_t size)
{
    KCHECK(open_active(k, 65535, 0, 1460));
    if (k->s == NULL)
        return;
    KCHECK_EQ(k->s->tcp.mss, 1460);
    KCHECK_EQ(sock_send(k->s, data, size), (long)size);
    struct seen d;
    KCHECK(take_data(&d));
    KCHECK_EQ(d.length, 1460);
    KCHECK(d.df);
    /* A router takes 1000: the segment goes again, smaller, still DF. */
    tap_clear();
    inject_frag_needed(k, k->our_seq, 1000);
    KCHECK(take_data(&d));
    KCHECK_EQ(d.seq, k->our_seq);
    KCHECK_EQ(d.length, 1000 - 40);
    KCHECK(d.df);
    /* One that claims 200 (a forged one could say 68): held at the floor,
     * 552 - 40 bytes, and "don't fragment" off so a link that small
     * really passes it. Before K1071: 160-byte segments, still DF. */
    tap_clear();
    inject_frag_needed(k, k->our_seq, 200);
    KCHECK(take_data(&d));
    KCHECK_EQ(d.seq, k->our_seq);
    KCHECK_EQ(d.length, TCP_PMTU_MIN - 40);
    KCHECK(!d.df);
    KCHECK_EQ(k->s->tcp.mss, TCP_PMTU_MIN - 40);
    /* And 0 (a router older than RFC 1191): nothing lower than that. */
    tap_clear();
    inject_frag_needed(k, k->our_seq, 0);
    KCHECK_EQ(k->s->tcp.mss, TCP_PMTU_MIN - 40);
    /* Everything acknowledged; ten quiet minutes later the route's own
     * size is tried again (RFC 1191 6.3), with DF. */
    ack_all(k);
    KCHECK_EQ(k->s->tcp.sbuf_len, 0);
    KCHECK_EQ(k->s->tcp.snd_una, k->our_seq);
    tcp_test_clock_advance(TCP_PMTU_RAISE_MS - 1000);
    tap_clear();
    KCHECK_EQ(sock_send(k->s, data, 600), 600);
    KCHECK(take_data(&d));
    KCHECK_EQ(d.length, TCP_PMTU_MIN - 40);     /* not yet */
    KCHECK(!d.df);
    ack_all(k);                                 /* (the 600's last bytes too) */
    KCHECK_EQ(k->s->tcp.sbuf_len, 0);
    tcp_test_clock_advance(1000);
    tap_clear();
    KCHECK_EQ(sock_send(k->s, data, size), (long)size);
    KCHECK(take_data(&d));
    KCHECK_EQ(d.length, 1460);
    KCHECK(d.df);
    KCHECK_EQ(k->s->tcp.mss, 1460);
}

KTEST(tcp_path_mtu_has_a_floor_and_is_raised_again_after_ten_minutes)
{
    harness_start(1500);
    struct tcp_stats before, after;
    tcp_get_stats(&before);
    size_t size = 3000;
    uint8_t *data = kzalloc(size);
    KCHECK(data != NULL);
    struct conn k = { 0 };
    tcp_test_clock_start();
    if (data != NULL)
        path_mtu_body(ktest_ctx, &k, data, size);
    tcp_test_clock_stop();
    tcp_get_stats(&after);
    KCHECK(after.pmtu_lowered >= before.pmtu_lowered + 2);
    KCHECK(after.pmtu_floored >= before.pmtu_floored + 1);
    KCHECK(after.pmtu_raised >= before.pmtu_raised + 1);
    conn_drop(&k);
    kfree(data);
    harness_stop();
}

/* K1071: a program's blocking connect through a simultaneous open. */
struct connector {
    struct sock *s;
    uint16_t port;
    int result;
    int done;
};

static int connector_main(void *argument)
{
    struct connector *k = argument;
    k->result = sock_connect(k->s, PEER, k->port);
    __atomic_store_n(&k->done, 1, __ATOMIC_RELEASE);
    return 0;
}

/* How the peer ends the simultaneous open: it acknowledges our SYN, it
 * resets, or it says nothing more (the connect's time limit decides). */
enum peer_answer { PEER_ACKS, PEER_RESETS, PEER_SILENT };

static void simultaneous_connect_body(struct ktest_context *ktest_ctx, struct connector *k,
                                      struct thread **thread, enum peer_answer answer)
{
    KCHECK_EQ(sock_create(SOCKET_STREAM, &k->s), 0);
    if (k->s == NULL)
        return;
    sock_setopt(k->s, SOCKET_OPT_SEND_TIMEOUT, answer == PEER_SILENT ? 800 : 5000);
    *thread = thread_create("kt tcp connector", connector_main, k);
    KCHECK(*thread != NULL);
    if (*thread == NULL)
        return;
    struct seen syn;
    KCHECK(take(&syn, 2000));
    KCHECK_EQ(syn.flags, F_SYN);
    /* The peer's own SYN, no ACK: both open at once. */
    uint8_t options[8] = { 2, 4, 0x05, 0xB4, 1, 3, 3, 1 };
    inject(k->port, syn.source_port, 500, 0, F_SYN, 4000, options, 8, NULL, 0);
    struct seen synack;
    KCHECK(take(&synack, WAIT_MS));
    KCHECK_EQ(synack.flags, F_SYN | F_ACK);
    KCHECK_EQ(state_of(k->s), SOCKET_STATE_SYN_RECEIVED);
    /* Half done: our SYN is not acknowledged yet, so the connect has not
     * succeeded - even when its waiter wakes for another reason (any
     * wait may; before K1071 such a wake-up, or its time limit running
     * out here, returned 0). */
    uint64_t flags = spin_lock_irqsave(&inet_lock);
    sock_wake(k->s);
    spin_unlock_irqrestore(&inet_lock, flags);
    thread_sleep_ms(200);
    KCHECK_EQ(__atomic_load_n(&k->done, __ATOMIC_ACQUIRE), 0);
    /* Another connect meanwhile: it is still in progress. */
    KCHECK_EQ(sock_connect(k->s, PEER, k->port), -EALREADY);
    if (answer == PEER_RESETS)
        inject(k->port, syn.source_port, 501, 0, F_RST, 0, NULL, 0, NULL, 0);
    else if (answer == PEER_ACKS)
        inject(k->port, syn.source_port, 501, syn.seq + 1, F_ACK, 4000, NULL, 0, NULL, 0);
    uint64_t end = timer_uptime_ms() + 3000;
    while (!__atomic_load_n(&k->done, __ATOMIC_ACQUIRE) && timer_uptime_ms() < end)
        thread_sleep_ms(2);
    KCHECK_EQ(__atomic_load_n(&k->done, __ATOMIC_ACQUIRE), 1);
    switch (answer) {
    case PEER_ACKS:
        KCHECK_EQ(k->result, 0);
        KCHECK_EQ(state_of(k->s), SOCKET_STATE_ESTABLISHED);
        break;
    case PEER_RESETS:
        KCHECK_EQ(k->result, -ECONNREFUSED);
        KCHECK_EQ(state_of(k->s), SOCKET_STATE_CLOSED);
        break;
    case PEER_SILENT:
        KCHECK_EQ(k->result, -ETIMEDOUT);
        KCHECK_EQ(state_of(k->s), SOCKET_STATE_CLOSED);
        break;
    }
}

KTEST(tcp_connect_succeeds_only_when_a_simultaneous_open_is_complete)
{
    for (int answer = PEER_ACKS; answer <= PEER_SILENT; answer++) {
        harness_start(1500);
        struct connector k = { .port = (uint16_t)(92 + answer) };
        struct thread *thread = NULL;
        simultaneous_connect_body(ktest_ctx, &k, &thread, (enum peer_answer)answer);
        abort_leftovers();                      /* (wakes a connect a failed check left) */
        if (thread != NULL)
            thread_join(thread);
        if (k.s != NULL) {
            uint64_t flags = spin_lock_irqsave(&inet_lock);
            if (k.s->tcp.state != SOCKET_STATE_CLOSED)
                tcp_abort(k.s, 0);
            spin_unlock_irqrestore(&inet_lock, flags);
            sock_close(k.s);
        }
        harness_stop();
    }
}

KTEST(tcp_zero_window_is_probed_and_reopens)
{
    harness_start(1500);
    struct conn k = { 0 };
    KCHECK(open_active(&k, 65535, 0, 1460));
    /* The peer's window closes after 10 bytes. */
    KCHECK_EQ(sock_send(k.s, "0123456789", 10), 10);
    struct seen d;
    KCHECK(take(&d, WAIT_MS));
    inject(80, k.port, k.peer_seq, k.our_seq + 10, F_ACK, 0, NULL, 0, NULL, 0);
    k.our_seq += 10;
    KCHECK_EQ(sock_send(k.s, "more", 4), 4);
    /* Nothing may be sent... except probes, with an old sequence number. */
    struct seen probe;
    KCHECK(take(&probe, 2000));
    KCHECK_EQ(probe.length, 0);
    KCHECK_EQ(probe.seq, k.our_seq - 1);
    /* The window opens: the data goes. */
    inject(80, k.port, k.peer_seq, k.our_seq, F_ACK, 1000, NULL, 0, NULL, 0);
    KCHECK(take(&d, WAIT_MS));
    while (d.length == 0 && take(&d, WAIT_MS))
        ;
    KCHECK_EQ(d.length, 4);
    KCHECK_EQ(d.seq, k.our_seq);
    conn_drop(&k);
    harness_stop();
}

KTEST(tcp_buffers_are_bounded_both_ways)
{
    harness_start(1500);
    struct conn k = { 0 };
    KCHECK_EQ(sock_create(SOCKET_STREAM, &k.s), 0);
    KCHECK_EQ(sock_setopt(k.s, SOCKET_OPT_SEND_BUFFER, 8192), 0);
    KCHECK_EQ(sock_setopt(k.s, SOCKET_OPT_RECV_BUFFER, 1), 0);  /* rounded up to 4096 */
    KCHECK_EQ(sock_getopt(k.s, SOCKET_OPT_RECV_BUFFER), 4096);
    sock_setopt(k.s, SOCKET_OPT_NONBLOCK, 1);
    KCHECK_EQ(sock_connect(k.s, PEER, 80), -EINPROGRESS);
    struct seen syn;
    KCHECK(take(&syn, WAIT_MS));
    KCHECK_EQ(syn.wscale, 0);                   /* 4 KiB needs no scaling */
    KCHECK_EQ(syn.window, 4096);
    k.port = syn.source_port;
    k.our_seq = syn.seq + 1;
    k.peer_seq = 1;
    inject(80, k.port, 0, k.our_seq, F_SYN | F_ACK, 0, NULL, 0, NULL, 0);
    struct seen ack;
    KCHECK(take(&ack, WAIT_MS));
    KCHECK_EQ(sock_setopt(k.s, SOCKET_OPT_SEND_BUFFER, 65536), -EISCONN);
    /* The peer's window is 0: the send buffer fills to 8 KiB and stops. */
    static uint8_t big[20000];
    KCHECK_EQ(sock_send(k.s, big, sizeof big), 8192);
    KCHECK_EQ(sock_send(k.s, big, 1), -EAGAIN);
    KCHECK_EQ(sock_poll(k.s) & HANDLE_WRITABLE, 0);
    /* The peer sends more than our 4 KiB window: the rest is cut off. */
    static uint8_t data[6000];
    for (size_t i = 0; i < sizeof data; i++)
        data[i] = (uint8_t)i;
    tap_clear();
    inject(80, k.port, 1, k.our_seq, F_ACK, 0, NULL, 0, data, 1400);
    inject(80, k.port, 1401, k.our_seq, F_ACK, 0, NULL, 0, data + 1400, 1400);
    inject(80, k.port, 2801, k.our_seq, F_ACK, 0, NULL, 0, data + 2800, 1400);
    KCHECK_EQ(k.s->tcp.rbuf_len, 4096);
    KCHECK(take(&ack, WAIT_MS));
    /* The last one counts. Wait for it by what it says, not by a pause:
     * on a busy machine the acks can come more than 50 ms apart. */
    uint64_t until = timer_uptime_ms() + WAIT_MS;
    while (ack.ack != 1 + 4096 && timer_uptime_ms() < until) {
        struct seen later;
        if (take(&later, 50))
            ack = later;
    }
    KCHECK_EQ(ack.ack, 1 + 4096);
    KCHECK_EQ(ack.window, 0);                   /* full */
    /* Reading opens the window again: a window update goes out. */
    uint8_t got[4096];
    KCHECK_EQ(sock_recv(k.s, got, sizeof got), 4096);
    KCHECK_EQ(memcmp(got, data, 4096), 0);
    KCHECK(take(&ack, WAIT_MS));
    KCHECK_EQ(ack.window, 4096);
    conn_drop(&k);
    harness_stop();
}

KTEST(tcp_retransmits_with_exponential_backoff)
{
    harness_start(1500);
    struct conn k = { 0 };
    KCHECK(open_active(&k, 65535, 0, 1460));
    KCHECK_EQ(sock_send(k.s, "lost", 4), 4);
    struct seen first, second, third;
    KCHECK(take(&first, WAIT_MS));
    uint64_t t0 = timer_uptime_ms();
    KCHECK(take(&second, 3000));                /* RTO, then 2 x RTO */
    uint64_t t1 = timer_uptime_ms();
    KCHECK(take(&third, 5000));
    uint64_t t2 = timer_uptime_ms();
    KCHECK_EQ(second.seq, first.seq);
    KCHECK_EQ(third.seq, first.seq);
    KCHECK_EQ(second.length, 4);
    KCHECK(t2 - t1 >= (t1 - t0) * 3 / 2);       /* it doubled */
    KCHECK(k.s->tcp.retransmits >= 2);
    KCHECK_EQ(k.s->tcp.cwnd, k.s->tcp.mss);     /* the loss window */
    /* An ACK ends it: the RTO comes back down, backoff is cleared. */
    inject(80, k.port, k.peer_seq, k.our_seq + 4, F_ACK, 65535, NULL, 0, NULL, 0);
    KCHECK_EQ(k.s->tcp.backoff, 0);
    KCHECK_EQ(k.s->tcp.t_rexmt, 0);
    conn_drop(&k);
    harness_stop();
}

KTEST(tcp_fast_retransmit_after_three_duplicate_acks)
{
    harness_start(1500);
    struct conn k = { 0 };
    KCHECK(open_active(&k, 65535, 0, 1000));
    k.s->nodelay = true;
    /* Let cwnd grow: send and ACK a few segments. */
    static uint8_t block[1000];
    for (int round = 0; round < 6; round++) {
        KCHECK_EQ(sock_send(k.s, block, 1000), 1000);
        struct seen d;
        KCHECK(take(&d, WAIT_MS));
        k.our_seq += d.length;
        inject(80, k.port, k.peer_seq, k.our_seq, F_ACK, 65535, NULL, 0, NULL, 0);
    }
    uint32_t cwnd = k.s->tcp.cwnd;
    KCHECK(cwnd >= 6000);
    /* Five segments out; the first is "lost". */
    for (int i = 0; i < 5; i++)
        KCHECK_EQ(sock_send(k.s, block, 1000), 1000);
    struct seen segs[5];
    for (int i = 0; i < 5; i++)
        KCHECK(take(&segs[i], WAIT_MS));
    for (int i = 0; i < 3; i++)                 /* the others arrive: 3 dup ACKs */
        inject(80, k.port, k.peer_seq, k.our_seq, F_ACK, 65535, NULL, 0, NULL, 0);
    struct seen re;
    KCHECK(take(&re, 100));                     /* at once, not after an RTO */
    KCHECK_EQ(re.seq, k.our_seq);
    KCHECK_EQ(re.length, 1000);
    KCHECK(k.s->tcp.in_recovery);
    KCHECK(k.s->tcp.ssthresh <= 5000 / 2 + 2000);
    KCHECK(tcp_stats.fast_retransmits > 0);
    /* A partial ACK (up to the 3rd segment): the next hole goes at once. */
    inject(80, k.port, k.peer_seq, k.our_seq + 2000, F_ACK, 65535, NULL, 0, NULL, 0);
    KCHECK(take(&re, 100));
    KCHECK_EQ(re.seq, k.our_seq + 2000);
    KCHECK(k.s->tcp.in_recovery);
    /* The full ACK ends the recovery. */
    inject(80, k.port, k.peer_seq, k.our_seq + 5000, F_ACK, 65535, NULL, 0, NULL, 0);
    KCHECK(!k.s->tcp.in_recovery);
    KCHECK(k.s->tcp.cwnd <= k.s->tcp.ssthresh);
    conn_drop(&k);
    harness_stop();
}

/* ------------------------------------------------------ the lossy link -- */

/* Delivery between two of our sockets, with losses: each packet taken
 * from the tap is dropped, doubled or held back (reordered) at random. */
struct link {
    uint64_t random;
    unsigned drop, duplicate, reorder;          /* percent */
    struct captured *held;
    uint64_t delivered, dropped;
};

static unsigned roll(struct link *l)
{
    l->random ^= l->random << 13;
    l->random ^= l->random >> 7;
    l->random ^= l->random << 17;
    return (unsigned)(l->random % 100);
}

static void link_pump(struct link *l)
{
    struct captured *c;
    while ((c = tap_pop()) != NULL) {
        if (roll(l) < l->drop) {
            l->dropped++;
            kfree(c);
            continue;
        }
        if (l->held == NULL && roll(l) < l->reorder) {
            l->held = c;                        /* it comes after the next one */
            continue;
        }
        ip_input_packet(c->data, c->length);
        if (roll(l) < l->duplicate)
            ip_input_packet(c->data, c->length);
        l->delivered++;
        kfree(c);
        if (l->held != NULL) {
            ip_input_packet(l->held->data, l->held->length);
            kfree(l->held);
            l->held = NULL;
        }
    }
}

static uint8_t pattern(size_t i)
{
    return (uint8_t)(i * 7 + i / 251);
}

/* Send `total` bytes from a client to a server over `l`; true if every
 * byte arrived in order within the time limit. */
static bool transfer(struct link *l, size_t total, uint64_t limit_ms, struct sock **client_out)
{
    struct sock *server_l, *client, *server = NULL;
    if (sock_create(SOCKET_STREAM, &server_l) < 0 || sock_create(SOCKET_STREAM, &client) < 0)
        return false;
    sock_setopt(server_l, SOCKET_OPT_NONBLOCK, 1);
    sock_setopt(client, SOCKET_OPT_NONBLOCK, 1);
    sock_bind(server_l, 0, 7070);
    sock_listen(server_l, 4);
    sock_connect(client, PEER, 7070);
    uint8_t *chunk = kmalloc(8192);
    size_t sent = 0, received = 0;
    bool ok = true;
    uint64_t end = timer_uptime_ms() + limit_ms;
    while (received < total && timer_uptime_ms() < end) {
        link_pump(l);
        if (server == NULL && sock_accept(server_l, &server) == 0)
            sock_setopt(server, SOCKET_OPT_NONBLOCK, 1);
        if (sent < total) {
            size_t n = total - sent < 8192 ? total - sent : 8192;
            for (size_t i = 0; i < n; i++)
                chunk[i] = pattern(sent + i);
            long r = sock_send(client, chunk, n);
            if (r > 0)
                sent += (size_t)r;
        }
        if (server != NULL) {
            long r;
            while ((r = sock_recv(server, chunk, 8192)) > 0) {
                for (long i = 0; i < r; i++)
                    if (chunk[i] != pattern(received + (size_t)i))
                        ok = false;
                received += (size_t)r;
            }
        }
        thread_sleep_ms(1);
    }
    kfree(chunk);
    *client_out = client;
    sock_close(server_l);
    if (server != NULL) {
        uint64_t flags = spin_lock_irqsave(&inet_lock);
        tcp_abort(server, 0);
        spin_unlock_irqrestore(&inet_lock, flags);
        sock_close(server);
    }
    return ok && received == total;
}

KTEST(tcp_survives_a_lossy_link_drop_duplicate_reorder)
{
    harness_start(1500);
    size_t sockets = sock_count();
    struct tcp_stats before;
    tcp_get_stats(&before);
    struct link l = { .random = 0x9E3779B97F4A7C15ull, .drop = 5, .duplicate = 3, .reorder = 5 };
    struct sock *client;
    bool ok = transfer(&l, 300 * 1024, 60000, &client);
    uint32_t retransmits = client->tcp.retransmits;
    uint32_t ssthresh = client->tcp.ssthresh;
    uint64_t flags = spin_lock_irqsave(&inet_lock);
    if (client->tcp.state != SOCKET_STATE_CLOSED)
        tcp_abort(client, 0);
    spin_unlock_irqrestore(&inet_lock, flags);
    sock_close(client);
    struct tcp_stats after;
    tcp_get_stats(&after);
    kprintf("(%lu packets dropped, %u retransmitted, %lu fast) ", l.dropped, retransmits,
            after.fast_retransmits - before.fast_retransmits);
    KCHECK(ok);
    KCHECK(l.dropped > 0);
    KCHECK(retransmits > 0);
    KCHECK(ssthresh < UINT32_MAX / 2);          /* losses cut the threshold */
    KCHECK(after.ooo_segments > before.ooo_segments);
    harness_stop();
    uint64_t end = timer_uptime_ms() + 1000;
    while (sock_count() != sockets && timer_uptime_ms() < end)
        thread_sleep_ms(5);
    KCHECK_EQ(sock_count(), sockets);
}

KTEST(tcp_clean_link_grows_the_congestion_window)
{
    harness_start(1500);
    struct link l = { .random = 1 };
    struct sock *client;
    KCHECK(transfer(&l, 512 * 1024, 30000, &client));
    KCHECK_EQ(client->tcp.retransmits, 0);
    KCHECK(client->tcp.cwnd > 20 * 1460);       /* slow start took it far */
    KCHECK(client->tcp.have_rtt);
    uint64_t flags = spin_lock_irqsave(&inet_lock);
    if (client->tcp.state != SOCKET_STATE_CLOSED)
        tcp_abort(client, 0);
    spin_unlock_irqrestore(&inet_lock, flags);
    sock_close(client);
    harness_stop();
}

KTEST(tcp_garbage_segments_never_crash)
{
    harness_start(1500);
    struct conn k = { 0 };
    KCHECK(open_active(&k, 65535, 3, 1460));
    uint64_t r = 12345;
    uint8_t packet[200];
    for (int i = 0; i < 20000; i++) {
        r ^= r << 13; r ^= r >> 7; r ^= r << 17;
        size_t length = 20 + r % 160;
        for (size_t j = 0; j < length; j++) {
            r ^= r << 13; r ^= r >> 7; r ^= r << 17;
            packet[j] = (uint8_t)r;
        }
        /* Often a valid-looking header to our connection, so the bytes
         * get past the checksum into the state machine. */
        if (i % 2 == 0) {
            put_be16(packet, 80);
            put_be16(packet + 2, k.port);
            if (i % 4 == 0)
                put_be32(packet + 4, k.peer_seq + (uint32_t)(r % 3000));
            packet[12] = (uint8_t)((5 + r % 4) << 4);
            put_be16(packet + 16, 0);
            put_be16(packet + 16, inet_checksum(PEER, ME, IP_PROTO_TCP, packet, length));
        }
        tcp_input(FIREWALL_ADAPTER_UNKNOWN, PEER, ME, packet, length);
        if (i % 1000 == 0)
            tap_clear();
    }
    tap_clear();
    conn_drop(&k);
    harness_stop();
}

/* ------------------------------------- the firewall, and the limits -- */

/* The peer sends a UDP datagram (no checksum: allowed in IPv4). */
static void inject_udp(uint16_t source_port, uint16_t destination_port, const void *data,
                       size_t length)
{
    size_t total = 20 + 8 + length;
    uint8_t *p = kzalloc(total);
    if (p == NULL)
        return;
    p[0] = 0x45;
    put_be16(p + 2, (uint16_t)total);
    p[8] = 64;
    p[9] = IP_PROTO_UDP;
    put_be32(p + 12, PEER);
    put_be32(p + 16, ME);
    put_be16(p + 10, net_checksum(p, 20));
    put_be16(p + 20, source_port);
    put_be16(p + 22, destination_port);
    put_be16(p + 24, (uint16_t)(8 + length));
    if (length)
        memcpy(p + 28, data, length);
    ip_input_packet(p, total);
    kfree(p);
}

KTEST(firewall_drops_new_connections_to_ports_nobody_allowed)
{
    harness_start(1500);
    firewall_clear_counters();
    struct sock *l;
    KCHECK_EQ(sock_create(SOCKET_STREAM, &l), 0);
    sock_setopt(l, SOCKET_OPT_NONBLOCK, 1);
    KCHECK_EQ(sock_bind(l, 0, 7100), 0);
    KCHECK_EQ(sock_listen(l, 4), 0);
    KCHECK_EQ(sock_getopt(l, SOCKET_OPT_FIREWALL), NET_FW_CHECK_BLOCKED);

    /* A SYN from the network to a listener nobody allowed: no answer at
     * all, counted, remembered, and the server can tell. */
    inject(20001, 7100, 1000, 0, F_SYN, 8192, NULL, 0, NULL, 0);
    KCHECK(quiet(30));
    KCHECK_EQ(l->tcp.half_open_count, 0);
    KCHECK_EQ(sock_getopt(l, SOCKET_OPT_FIREWALL_DROPS), 1);
    inject(20002, 7100, 2000, 0, F_SYN, 8192, NULL, 0, NULL, 0);
    struct net_fw_drop drops[NET_FW_DROPS_MAX];
    KCHECK_EQ(firewall_get_drops(drops, NET_FW_DROPS_MAX), 1);     /* folded */
    KCHECK_EQ(drops[0].count, 2);
    KCHECK_EQ(drops[0].protocol, NET_FW_PROTO_TCP);
    KCHECK_EQ(drops[0].source, PEER);
    KCHECK_EQ(drops[0].destination_port, 7100);
    KCHECK_EQ(drops[0].source_port, 20002);

    /* A closed port nobody allowed: not even a reset (a scan learns nothing). */
    inject(20003, 7101, 3000, 0, F_SYN, 8192, NULL, 0, NULL, 0);
    KCHECK(quiet(30));
    KCHECK_EQ(firewall_get_drops(drops, NET_FW_DROPS_MAX), 2);
    KCHECK_EQ(drops[0].destination_port, 7101);
    struct net_fw_status st;
    firewall_get_status(&st);
    KCHECK_EQ(st.dropped_tcp, 3);
    KCHECK(st.flags & NET_FW_ENABLED);

    /* Allowed from another network only: still dropped. */
    struct net_fw_rule other;
    KCHECK(net_fw_rule_parse("tcp 7100 from 10.0.0.0/8", &other));
    KCHECK_EQ(firewall_add(&other, false), 0);
    KCHECK_EQ(sock_getopt(l, SOCKET_OPT_FIREWALL), NET_FW_CHECK_SOME);
    inject(20004, 7100, 4000, 0, F_SYN, 8192, NULL, 0, NULL, 0);
    KCHECK(quiet(30));
    /* Allowed from the peer's network: the handshake starts. */
    struct net_fw_rule ours;
    KCHECK(net_fw_rule_parse("tcp 7090-7110 from 192.0.2.0/24", &ours));
    KCHECK_EQ(firewall_add(&ours, false), 0);
    inject(20005, 7100, 5000, 0, F_SYN, 8192, NULL, 0, NULL, 0);
    struct seen synack;
    KCHECK(take(&synack, WAIT_MS));
    KCHECK_EQ(synack.flags, F_SYN | F_ACK);
    firewall_get_status(&st);
    KCHECK_EQ(st.allowed, 1);
    /* The connection, once in, stays in when the rule goes. */
    KCHECK_EQ(firewall_remove(&ours), 0);
    inject(20005, 7100, 5001, synack.seq + 1, F_ACK, 8192, NULL, 0, "hi", 2);
    struct sock *child;
    KCHECK_EQ(sock_accept(l, &child), 0);
    char b[4];
    KCHECK_EQ(sock_recv(child, b, sizeof b), 2);
    KCHECK_EQ(firewall_remove(&other), 0);
    KCHECK_EQ(sock_getopt(l, SOCKET_OPT_FIREWALL), NET_FW_CHECK_BLOCKED);

    /* Switched off, every port is open (and back on: closed again). */
    KCHECK_EQ(firewall_set(NET_FW_OPT_ENABLED, false, false), 0);
    KCHECK_EQ(sock_getopt(l, SOCKET_OPT_FIREWALL), NET_FW_CHECK_ALLOWED);
    tap_clear();
    inject(20006, 7101, 6000, 0, F_SYN, 8192, NULL, 0, NULL, 0);
    struct seen rst;
    KCHECK(take(&rst, WAIT_MS));
    KCHECK_EQ(rst.flags, F_RST | F_ACK);
    KCHECK_EQ(firewall_set(NET_FW_OPT_ENABLED, true, false), 0);
    inject(20007, 7101, 7000, 0, F_SYN, 8192, NULL, 0, NULL, 0);
    KCHECK(quiet(30));

    uint64_t flags = spin_lock_irqsave(&inet_lock);
    tcp_abort(child, 0);
    spin_unlock_irqrestore(&inet_lock, flags);
    sock_close(child);
    sock_close(l);
    harness_stop();
}

KTEST(firewall_lets_replies_to_our_own_traffic_in)
{
    harness_start(1500);
    /* TCP: a connection we open to port 80 completes, though nothing is
     * allowed in: the SYN-ACK and everything after belong to it. */
    struct conn k = { 0 };
    KCHECK(open_active(&k, 65535, 3, 1460));
    inject(80, k.port, k.peer_seq, k.our_seq, F_ACK | F_PSH, 65535, NULL, 0, "abc", 3);
    char b[8];
    KCHECK_EQ(sock_recv(k.s, b, sizeof b), 3);
    conn_drop(&k);

    /* UDP: an answer from where we sent to comes in; from elsewhere not. */
    struct sock *u;
    KCHECK_EQ(sock_create(SOCKET_DATAGRAM, &u), 0);
    sock_setopt(u, SOCKET_OPT_NONBLOCK, 1);
    KCHECK_EQ(sock_bind(u, 0, 7200), 0);
    KCHECK_EQ(sock_sendto(u, "q", 1, PEER, 53), 1);
    inject_udp(53, 7200, "answer", 6);
    uint32_t from;
    uint16_t port;
    KCHECK_EQ(sock_recvfrom(u, b, sizeof b, &from, &port), 6);
    KCHECK_EQ(port, 53);
    inject_udp(54, 7200, "forged", 6);
    KCHECK_EQ(sock_recv(u, b, sizeof b), -EAGAIN);
    KCHECK_EQ(sock_getopt(u, SOCKET_OPT_FIREWALL_DROPS), 1);
    /* A connected socket hears its peer. */
    KCHECK_EQ(sock_connect(u, PEER, 123), 0);
    inject_udp(123, 7200, "time", 4);
    KCHECK_EQ(sock_recv(u, b, sizeof b), 4);
    sock_close(u);
    harness_stop();
}

/* G7b: a blocked address. Its connections end when the rule comes, its
 * segments and datagrams - replies included - are dropped, nothing goes
 * out to it; when the rule goes, replies pass again. */
KTEST(firewall_blocked_address_stops_replies_and_its_connections)
{
    harness_start(1500);
    struct conn k = { 0 };
    KCHECK(open_active(&k, 65535, 3, 1460));
    struct sock *u;
    KCHECK_EQ(sock_create(SOCKET_DATAGRAM, &u), 0);
    sock_setopt(u, SOCKET_OPT_NONBLOCK, 1);
    KCHECK_EQ(sock_bind(u, 0, 7202), 0);
    KCHECK_EQ(sock_connect(u, PEER, 123), 0);
    inject_udp(123, 7202, "time", 4);
    char b[8];
    KCHECK_EQ(sock_recv(u, b, sizeof b), 4);

    struct net_fw_rule2 r;
    KCHECK(net_fw_rule2_parse("block both with 192.0.2.0/24", &r));
    int64_t id = firewall_rule_add(&r, false);
    KCHECK(id > 0);
    /* The connection ended (a reset went out), with -EACCES. */
    KCHECK_EQ(k.s->tcp.state, SOCKET_STATE_CLOSED);
    KCHECK_EQ(sock_getopt(k.s, SOCKET_OPT_ERROR), EACCES);
    /* A reply from it: dropped, counted. */
    uint64_t dropped_before;
    struct net_fw_status st;
    firewall_get_status(&st);
    dropped_before = st.dropped_udp;
    inject_udp(123, 7202, "time", 4);
    KCHECK_EQ(sock_recv(u, b, sizeof b), -EAGAIN);
    firewall_get_status(&st);
    KCHECK_EQ(st.dropped_udp, dropped_before + 1);
    /* Nothing goes out to it: not on the connected socket, not a new
     * connection. */
    KCHECK_EQ(sock_send(u, "q", 1), -EACCES);
    struct sock *t;
    KCHECK_EQ(sock_create(SOCKET_STREAM, &t), 0);
    KCHECK_EQ(sock_connect(t, PEER, 80), -EACCES);
    sock_close(t);

    KCHECK_EQ(firewall_rule_remove((uint32_t)id), 0);
    inject_udp(123, 7202, "time", 4);
    KCHECK_EQ(sock_recv(u, b, sizeof b), 4);
    sock_close(u);
    conn_drop(&k);
    harness_stop();
}

/* K420: an app's outgoing list changing ends the app's connections the
 * new list refuses - as a block rule ends what it blocks. Three moments
 * change a list: an allow rule about the app added (its first one makes
 * a list where everything was allowed), removed, or ended (a timed one).
 * Another app's connection is never touched; nor is one the list still
 * allows. */
static int64_t add_rule_text(const char *text)
{
    struct net_fw_rule2 r;
    return net_fw_rule2_parse(text, &r) ? firewall_rule_add(&r, false) : -EINVAL;
}

static bool open_as(struct conn *k, const char *app)
{
    firewall_test_app(app);                     /* the connect's check: as the app */
    bool ok = open_active(k, 65535, 3, 1460);
    firewall_test_app(NULL);
    if (k->s != NULL)
        netlog_test_tag(k->s, app);             /* the socket's app, as a program's */
    tap_clear();
    return ok;
}

static void list_change_body(struct ktest_context *ktest_ctx, struct conn *mine,
                             struct conn *other, int64_t *ids)
{
    KCHECK(open_as(mine, "ktlist"));
    KCHECK(open_as(other, "ktother"));
    /* The first rule of ktlist's list allows what it is connected to:
     * nothing ends. A second rule, for elsewhere, neither. */
    ids[0] = add_rule_text("allow out tcp 80 to 192.0.2.0/24 app ktlist profile all");
    ids[1] = add_rule_text("allow out tcp 443 app ktlist profile all");
    KCHECK(ids[0] > 0 && ids[1] > 0);
    KCHECK_EQ(state_of(mine->s), SOCKET_STATE_ESTABLISHED);
    /* The rule that allowed it removed: the list refuses port 80 now -
     * ended with -EACCES and a reset; ktother's is not ktlist's. */
    KCHECK_EQ(firewall_rule_remove((uint32_t)ids[0]), 0);
    ids[0] = 0;
    KCHECK_EQ(state_of(mine->s), SOCKET_STATE_CLOSED);
    KCHECK_EQ(sock_getopt(mine->s, SOCKET_OPT_ERROR), EACCES);
    struct seen rst;
    KCHECK(take(&rst, WAIT_MS) && (rst.flags & F_RST) && rst.source_port == mine->port);
    KCHECK_EQ(state_of(other->s), SOCKET_STATE_ESTABLISHED);
    /* ktother's first rule makes a list without port 80: ended. */
    ids[2] = add_rule_text("allow out tcp 443 app ktother profile all");
    KCHECK(ids[2] > 0);
    KCHECK_EQ(state_of(other->s), SOCKET_STATE_CLOSED);
    KCHECK_EQ(sock_getopt(other->s, SOCKET_OPT_ERROR), EACCES);
    conn_drop(mine);
    conn_drop(other);
    tap_clear();
    /* A timed rule that allowed it ends: so does the connection. */
    ids[3] = add_rule_text("allow out tcp 80 app ktlist profile all for 1m");
    KCHECK(ids[3] > 0);
    KCHECK(open_as(mine, "ktlist"));
    firewall_test_clock_advance(61000);
    ids[3] = 0;                                 /* (ended: gone by itself) */
    KCHECK_EQ(state_of(mine->s), SOCKET_STATE_CLOSED);
    KCHECK_EQ(sock_getopt(mine->s, SOCKET_OPT_ERROR), EACCES);
}

KTEST(firewall_an_apps_new_list_ends_the_connections_it_refuses)
{
    harness_start(1500);
    firewall_test_network(NULL);
    firewall_test_clock_start();
    struct conn mine = { 0 }, other = { 0 };
    int64_t ids[4] = { 0, 0, 0, 0 };
    list_change_body(ktest_ctx, &mine, &other, ids);
    for (size_t i = 0; i < 4; i++)
        if (ids[i] > 0)
            firewall_rule_remove((uint32_t)ids[i]);
    firewall_test_clock_stop();
    firewall_test_app(NULL);
    conn_drop(&mine);
    conn_drop(&other);
    harness_stop();
}

/*
 * K420 review: an app's list made between a connect's firewall check and
 * the connection's start. The change's scan can't see the socket yet, so
 * the connect judges itself again: refused and reset. Before, it went
 * through and kept going until it closed.
 */
static int64_t raced_rule;

static void add_list_in_the_race(void)
{
    raced_rule = add_rule_text("allow out tcp 443 app ktrace profile all");
}

KTEST(firewall_a_list_made_while_connecting_still_refuses_the_connection)
{
    harness_start(1500);
    firewall_test_network(NULL);
    struct sock *s = NULL;
    raced_rule = 0;
    KCHECK_EQ(sock_create(SOCKET_STREAM, &s), 0);
    if (s != NULL) {
        sock_setopt(s, SOCKET_OPT_NONBLOCK, 1);
        firewall_test_app("ktrace");
        sock_test_connect_hook(add_list_in_the_race);
        KCHECK_EQ(sock_connect(s, PEER, 80), -EACCES);
        sock_test_connect_hook(NULL);
        KCHECK(raced_rule > 0);
        KCHECK_EQ(state_of(s), SOCKET_STATE_CLOSED);
        /* Port 443 is on the list: allowed as before. */
        struct sock *ok = NULL;
        KCHECK_EQ(sock_create(SOCKET_STREAM, &ok), 0);
        if (ok != NULL) {
            sock_setopt(ok, SOCKET_OPT_NONBLOCK, 1);
            KCHECK_EQ(sock_connect(ok, PEER, 443), -EINPROGRESS);
            sock_close(ok);
        }
        firewall_test_app(NULL);
        sock_close(s);
    }
    sock_test_connect_hook(NULL);
    if (raced_rule > 0)
        firewall_rule_remove((uint32_t)raced_rule);
    firewall_test_app(NULL);
    tap_clear();
    harness_stop();
}

KTEST(udp_queue_is_bounded_even_for_empty_datagrams)
{
    harness_start(1500);
    firewall_allow_temporary(FIREWALL_UDP, 7201, 7201);
    struct sock *u;
    KCHECK_EQ(sock_create(SOCKET_DATAGRAM, &u), 0);
    sock_setopt(u, SOCKET_OPT_NONBLOCK, 1);
    KCHECK_EQ(sock_bind(u, 0, 7201), 0);
    /* Empty datagrams cost the byte limit nothing: the count stops them. */
    for (int i = 0; i < 3 * UDP_QUEUE_DATAGRAMS; i++)
        inject_udp(9999, 7201, NULL, 0);
    KCHECK_EQ(u->udp_count, UDP_QUEUE_DATAGRAMS);
    KCHECK_EQ(u->udp_charged, UDP_QUEUE_DATAGRAMS * UDP_DATAGRAM_COST(0));
    char b[4];
    KCHECK_EQ(sock_recv(u, b, sizeof b), 0);    /* one empty datagram */
    KCHECK_EQ(u->udp_count, UDP_QUEUE_DATAGRAMS - 1);
    sock_close(u);                              /* the rest is given back */
    firewall_remove_temporary(FIREWALL_UDP, 7201, 7201);
    harness_stop();
}

KTEST(firewall_rule_checks_and_limits)
{
    struct net_fw_rule r = { .protocol = FIREWALL_TCP, .port_first = 10, .port_last = 9 };
    KCHECK_EQ(firewall_add(&r, false), -EINVAL);
    r = (struct net_fw_rule){ .protocol = 1, .port_first = 1, .port_last = 1 };
    KCHECK_EQ(firewall_add(&r, false), -EINVAL);
    r = (struct net_fw_rule){ .protocol = FIREWALL_UDP, .port_first = 1, .port_last = 1,
                              .prefix = 8, .source = NET_IPV4(10, 0, 0, 1) };
    KCHECK_EQ(firewall_add(&r, false), -EINVAL);    /* host bits set */
    r.source = NET_IPV4(10, 0, 0, 0);
    KCHECK_EQ(firewall_add(&r, false), 0);
    KCHECK_EQ(firewall_add(&r, false), -EEXIST);
    KCHECK(firewall_allows(FIREWALL_ADAPTER_UNKNOWN, FIREWALL_UDP, NET_IPV4(10, 9, 8, 7), 1));
    KCHECK(!firewall_allows(FIREWALL_ADAPTER_UNKNOWN, FIREWALL_UDP, NET_IPV4(11, 0, 0, 1), 1));
    KCHECK(!firewall_allows(FIREWALL_ADAPTER_UNKNOWN, FIREWALL_TCP, NET_IPV4(10, 0, 0, 1), 1));
    KCHECK_EQ(firewall_remove(&r), 0);
    KCHECK_EQ(firewall_remove(&r), -ENOENT);
    /* At most NET_FW_RULES2_MAX (G7b; there may be others' rules). */
    size_t added = 0;
    int err = 0;
    for (uint16_t p = 60000; err == 0 && added <= NET_FW_RULES2_MAX; p++) {
        err = firewall_allow_temporary(FIREWALL_TCP, p, p);
        if (err == 0)
            added++;
    }
    KCHECK_EQ(err, -ENOSPC);
    for (size_t i = 0; i < added; i++)
        KCHECK_EQ(firewall_remove_temporary(FIREWALL_TCP, (uint16_t)(60000 + i),
                                            (uint16_t)(60000 + i)), 0);
    KCHECK_EQ(firewall_set(99, true, false), -EINVAL);
}

/* (firewall.conf's text: firewall_test.c.) */

KTEST(sockets_per_account_are_limited)
{
    static struct sock *list[SOCKETS_PER_USER + 1];
    /* An account of its own: CRED_USER's may still have sockets in
     * TIME_WAIT from the tests before. */
    const struct cred lonely = { 4242, 4242, 0 };
    struct cred old = cred_set_current(lonely);
    size_t n = 0;
    int err = 0;
    while (n <= SOCKETS_PER_USER && (err = sock_create(SOCKET_DATAGRAM, &list[n])) == 0)
        n++;
    cred_set_current(old);
    size_t alive = sock_count();
    /* Root is not held back by the account's limit (unless the system's
     * is reached too). */
    struct sock *mine = NULL;
    int root_err = sock_create(SOCKET_DATAGRAM, &mine);
    if (root_err == 0)
        sock_close(mine);
    for (size_t i = 0; i < n; i++)          /* first: a failed check must not leak them */
        sock_close(list[i]);
    KCHECK_EQ(err, -ENOBUFS);
    KCHECK(n <= SOCKETS_PER_USER);
    /* Stopped by the account's limit - or by the system's, when other
     * sockets were still alive. */
    KCHECK(n == SOCKETS_PER_USER || alive >= SOCKETS_MAX - SOCKETS_ROOT_RESERVE);   /* K1061 */
    KCHECK(root_err == 0 || alive >= SOCKETS_MAX);
    old = cred_set_current(lonely);
    err = sock_create(SOCKET_DATAGRAM, &mine);  /* room again */
    cred_set_current(old);
    KCHECK_EQ(err, 0);
    sock_close(mine);
}

KTEST(tcp_resets_and_out_of_window_acks_are_rate_limited)
{
    harness_start(1500);
    /* Resets for a closed (allowed) port: at most TCP_RESETS_PER_S. */
    for (uint16_t i = 0; i < TCP_RESETS_PER_S + 50; i++)
        inject((uint16_t)(30000 + i), 9, 1000, 0, F_SYN, 8192, NULL, 0, NULL, 0);
    unsigned resets = 0;
    struct seen s;
    while (take(&s, 20))
        resets += (s.flags & F_RST) != 0;
    KCHECK(resets >= TCP_RESETS_PER_S - 5);
    KCHECK(resets <= TCP_RESETS_PER_S);
    tcp_reset_rate_limits();

    /* Out-of-window segments get an ACK each - at most TCP_ACKS_PER_S. */
    struct conn k = { 0 };
    KCHECK(open_active(&k, 65535, 3, 1460));
    for (int i = 0; i < 3 * TCP_ACKS_PER_S; i++)
        inject(80, k.port, k.peer_seq + 0x40000000u, k.our_seq, F_ACK, 65535, NULL, 0, "x", 1);
    unsigned acks = 0;
    while (take(&s, 20))
        acks += s.flags == F_ACK;
    KCHECK(acks >= 1);
    KCHECK(acks <= TCP_ACKS_PER_S);
    conn_drop(&k);
    harness_stop();
}

KTEST(tcp_half_open_flood_on_one_port_does_not_lock_out_another)
{
    harness_start(1500);
    firewall_allow_temporary(FIREWALL_TCP, 7300, 7302);
    struct sock *l[3];
    uint32_t backlogs[3] = { SOCKET_BACKLOG_MAX, SOCKET_BACKLOG_MAX, 4 };
    for (int i = 0; i < 3; i++) {
        KCHECK_EQ(sock_create(SOCKET_STREAM, &l[i]), 0);
        sock_setopt(l[i], SOCKET_OPT_NONBLOCK, 1);
        KCHECK_EQ(sock_bind(l[i], 0, (uint16_t)(7300 + i)), 0);
        KCHECK_EQ(sock_listen(l[i], backlogs[i]), 0);
    }
    /* Fill the whole system's half-open pool on two ports, from 128
     * addresses (one SYN each per port: under TCP_PER_REMOTE_MAX)... */
    for (uint32_t i = 0; i < TCP_HALF_OPEN_MAX; i++)
        inject_from(NET_IPV4(192, 0, 2, 10 + (i / 2) % 128), (uint16_t)(10000 + i),
                    (uint16_t)(7300 + i % 2), i * 1000u, 0, F_SYN, 8192, NULL, 0, NULL, 0);
    tap_clear();
    KCHECK_EQ(l[0]->tcp.half_open_count + l[1]->tcp.half_open_count, TCP_HALF_OPEN_MAX);
    /* ...a real client of the third still gets its SYN-ACK: a cookie,
     * as there is no room to remember it (K33)... */
    struct tcp_stats before, after;
    tcp_get_stats(&before);
    inject(40000, 7302, 77, 0, F_SYN, 8192, NULL, 0, NULL, 0);
    struct seen synack;
    KCHECK(take(&synack, WAIT_MS));
    KCHECK_EQ(synack.flags, F_SYN | F_ACK);
    KCHECK_EQ(synack.source_port, 7302);
    tcp_get_stats(&after);
    KCHECK_EQ(after.cookies_sent, before.cookies_sent + 1);
    KCHECK_EQ(l[0]->tcp.half_open_count + l[1]->tcp.half_open_count, TCP_HALF_OPEN_MAX);
    /* ...and its ACK makes the connection, flood or not. */
    inject(40000, 7302, 78, synack.seq + 1, F_ACK, 8192, NULL, 0, NULL, 0);
    struct sock *child;
    KCHECK_EQ(sock_accept(l[2], &child), 0);
    KCHECK_EQ(state_of(child), SOCKET_STATE_ESTABLISHED);
    KCHECK_EQ(child->remote_port, 40000);
    conn_drop(&(struct conn){ .s = child });
    for (int i = 0; i < 3; i++)
        sock_close(l[i]);
    firewall_remove_temporary(FIREWALL_TCP, 7300, 7302);
    harness_stop();
}

/* A saved rule (as `firewall allow` by root) kicks the firewall's thread
 * to write firewall.conf. The kick once ran with interrupts on and
 * panicked the kernel - the first time a root program saved a rule. */
KTEST(saving_a_firewall_rule_wakes_the_writer_safely)
{
    struct net_fw_rule rule;
    KCHECK(net_fw_rule_parse("udp 47123", &rule));
    KCHECK_EQ(firewall_add(&rule, true), 0);
    KCHECK_EQ(firewall_remove(&rule), 0);
    KCHECK_EQ(firewall_set(NET_FW_OPT_PING, false, true), 0);
}

/* ------------------------------------- K154, K33, K36: listeners, clock -- */

/* The next segment the stack sends to `to`:`port`, others skipped. */
static bool take_to(uint32_t to, uint16_t port, struct seen *out, uint64_t ms)
{
    uint64_t end = timer_uptime_ms() + ms;
    for (;;) {
        uint64_t now = timer_uptime_ms();
        if (!take(out, end > now ? end - now : 0))
            return false;
        if (out->destination == to && out->destination_port == port)
            return true;
    }
}

/* A listener on 18080 with `backlog`, non-blocking. */
static struct sock *listener(uint32_t backlog)
{
    struct sock *l;
    if (sock_create(SOCKET_STREAM, &l) < 0)
        return NULL;
    sock_setopt(l, SOCKET_OPT_NONBLOCK, 1);
    if (sock_bind(l, 0, 18080) < 0 || sock_listen(l, backlog) < 0) {
        sock_close(l);
        return NULL;
    }
    return l;
}

/* `from`:`port` connects to 18080 (MSS 1460, window scale 7 offered):
 * the SYN-ACK in *synack, then the last ACK, with `data`. */
static bool connect_from(uint32_t from, uint16_t port, uint32_t isn, struct seen *synack,
                         const void *data, size_t length)
{
    static const uint8_t options[8] = { 2, 4, 0x05, 0xB4, 1, 3, 3, 7 };
    inject_from(from, port, 18080, isn, 0, F_SYN, 8192, options, 8, NULL, 0);
    if (!take_to(from, port, synack, WAIT_MS) || synack->flags != (F_SYN | F_ACK) ||
        synack->ack != isn + 1)
        return false;
    inject_from(from, port, 18080, isn + 1, synack->seq + 1, F_ACK, 8192, NULL, 0, data,
                length);
    return true;
}

/* The first child waiting on `l` (not accepted yet), or NULL. */
static struct sock *first_ready(struct sock *l)
{
    uint64_t flags = spin_lock_irqsave(&inet_lock);
    struct sock *child = list_empty(&l->tcp.ready) ? NULL
                       : list_entry(l->tcp.ready.next, struct sock, tcp.child_node);
    spin_unlock_irqrestore(&inet_lock, flags);
    return child;
}

/* SYNs from new addresses until `l`'s queue is full (of half-open ones). */
static void fill_half_open(struct sock *l)
{
    static uint32_t n;
    for (int i = 0; i < 8 && l->tcp.half_open_count + l->tcp.ready_count < l->tcp.backlog; i++) {
        inject_from(NET_IPV4(192, 0, 2, 100 + n % 100), (uint16_t)(25000 + n), 18080, n, 0,
                    F_SYN, 8192, NULL, 0, NULL, 0);
        n++;
    }
}

/* The tests on the test clock put their checks in a function of their
 * own, so a failed check still gives TCP its real clock back. */
static void cookies_body(struct ktest_context *ktest_ctx, struct sock *l)
{
    struct tcp_stats before, after;
    tcp_get_stats(&before);
    /* Four half-open children fill the backlog; 40 more SYNs, from other
     * addresses, find no room: cookies, and nothing is kept. */
    for (uint32_t i = 0; i < 44; i++)
        inject_from(NET_IPV4(192, 0, 2, 10 + i), 20000, 18080, 1000u * i, 0, F_SYN, 8192,
                    NULL, 0, NULL, 0);
    KCHECK_EQ(l->tcp.half_open_count, 4);
    tcp_get_stats(&after);
    KCHECK_EQ(after.cookies_sent, before.cookies_sent + 40);
    unsigned synacks = 0;
    struct seen s;
    while (take(&s, 20))
        synacks += s.flags == (F_SYN | F_ACK);
    KCHECK_EQ(synacks, 44);

    /* A real client: its SYN-ACK is a cookie - the MSS kept, no window
     * scale (it can't be remembered), the small window of a connection
     * nobody accepted yet. Its ACK, with data, makes the connection. */
    struct seen synack;
    KCHECK(connect_from(NET_IPV4(192, 0, 2, 77), 31000, 5000, &synack, "hello", 5));
    KCHECK_EQ(synack.wscale, -1);
    KCHECK_EQ(synack.mss, 1460);
    KCHECK_EQ(synack.window, TCP_UNACCEPTED_BUFFER);
    KCHECK_EQ(l->tcp.half_open_count, 3);       /* the oldest gave way to it */
    struct sock *child;
    KCHECK_EQ(sock_accept(l, &child), 0);
    struct conn k = { .s = child };
    KCHECK_EQ(child->remote_address, NET_IPV4(192, 0, 2, 77));
    KCHECK_EQ(state_of(child), SOCKET_STATE_ESTABLISHED);
    KCHECK_EQ(child->tcp.mss, 1460);
    KCHECK(!child->tcp.ws_ok);
    char b[8];
    KCHECK_EQ(sock_recv(child, b, sizeof b), 5);
    KCHECK_EQ(memcmp(b, "hello", 5), 0);
    conn_drop(&k);

    /* A forged ACK (a guessed cookie) gets a reset, and no connection. */
    tap_clear();
    tcp_get_stats(&before);
    inject_from(NET_IPV4(192, 0, 2, 78), 31001, 18080, 7001, synack.seq + 1, F_ACK, 8192,
                NULL, 0, NULL, 0);
    KCHECK(take_to(NET_IPV4(192, 0, 2, 78), 31001, &s, WAIT_MS));
    KCHECK_EQ(s.flags, F_RST);
    tcp_get_stats(&after);
    KCHECK_EQ(after.cookies_refused, before.cookies_refused + 1);
    KCHECK_EQ(sock_accept(l, &child), -EAGAIN);

    /* A cookie is good in the period it was made in and the next... (The
     * half-open children die while the clock runs: the queue is filled
     * again each time, so the SYNs get cookies.) */
    uint32_t a = NET_IPV4(192, 0, 2, 80), late = NET_IPV4(192, 0, 2, 81);
    fill_half_open(l);
    inject_from(a, 32000, 18080, 900, 0, F_SYN, 8192, NULL, 0, NULL, 0);
    KCHECK(take_to(a, 32000, &synack, WAIT_MS));
    KCHECK_EQ(synack.wscale, -1);               /* (a cookie) */
    tcp_test_clock_advance(TCP_COOKIE_PERIOD_MS - tcp_now() % TCP_COOKIE_PERIOD_MS + 1000);
    inject_from(a, 32000, 18080, 901, synack.seq + 1, F_ACK, 8192, NULL, 0, NULL, 0);
    KCHECK_EQ(sock_accept(l, &child), 0);
    k.s = child;
    conn_drop(&k);
    /* ...not later: its key is gone, even while cookies are being sent. */
    fill_half_open(l);
    inject_from(late, 32001, 18080, 950, 0, F_SYN, 8192, NULL, 0, NULL, 0);
    KCHECK(take_to(late, 32001, &synack, WAIT_MS));
    KCHECK_EQ(synack.wscale, -1);
    tcp_test_clock_advance(2 * TCP_COOKIE_PERIOD_MS + 1000);
    fill_half_open(l);
    inject_from(a, 32002, 18080, 990, 0, F_SYN, 8192, NULL, 0, NULL, 0);    /* (a fresh one) */
    tap_clear();
    inject_from(late, 32001, 18080, 951, synack.seq + 1, F_ACK, 8192, NULL, 0, NULL, 0);
    KCHECK(take_to(late, 32001, &s, WAIT_MS));
    KCHECK_EQ(s.flags, F_RST);
    KCHECK_EQ(sock_accept(l, &child), -EAGAIN);
}

KTEST(tcp_syn_cookies_when_the_queue_is_full_and_a_real_client_still_connects)
{
    harness_start(1500);
    struct sock *l = listener(4);
    KCHECK(l != NULL);
    tcp_test_clock_start();
    cookies_body(ktest_ctx, l);
    tcp_test_clock_stop();
    sock_close(l);
    abort_leftovers();
    harness_stop();
}

static void per_remote_body(struct ktest_context *ktest_ctx, struct sock *l)
{
    /* One address completes TCP_PER_REMOTE_MAX handshakes nobody
     * accepts; its next SYN gets nothing at all. */
    struct seen synack, s;
    for (uint16_t i = 0; i < TCP_PER_REMOTE_MAX; i++)
        KCHECK(connect_from(PEER, (uint16_t)(21000 + i), 100u * i, &synack, NULL, 0));
    KCHECK_EQ(l->tcp.ready_count, TCP_PER_REMOTE_MAX);
    struct tcp_stats before, after;
    tcp_get_stats(&before);
    tap_clear();
    inject(21100, 18080, 5, 0, F_SYN, 8192, NULL, 0, NULL, 0);
    KCHECK(quiet(100));
    tcp_get_stats(&after);
    KCHECK_EQ(after.remote_limited, before.remote_limited + 1);
    /* Another address is not held back. */
    uint32_t other = NET_IPV4(192, 0, 2, 3);
    KCHECK(connect_from(other, 21200, 7, &synack, NULL, 0));
    KCHECK_EQ(synack.wscale, 2);                /* a half-open child: options kept */
    KCHECK_EQ(l->tcp.ready_count, TCP_PER_REMOTE_MAX + 1);

    /* Half-open ones from one address: past its share, cookies instead -
     * so SYNs forged "from" a real client can't lock it out. */
    abort_leftovers();
    tap_clear();
    for (uint16_t i = 0; i < TCP_PER_REMOTE_MAX; i++)
        inject((uint16_t)(22000 + i), 18080, 1000u * i, 0, F_SYN, 8192, NULL, 0, NULL, 0);
    KCHECK_EQ(l->tcp.half_open_count, TCP_PER_REMOTE_MAX);
    tcp_get_stats(&before);
    inject(22100, 18080, 77, 0, F_SYN, 8192, NULL, 0, NULL, 0);
    KCHECK(take_to(PEER, 22100, &s, WAIT_MS));
    KCHECK_EQ(s.flags, F_SYN | F_ACK);
    tcp_get_stats(&after);
    KCHECK_EQ(after.cookies_sent, before.cookies_sent + 1);
    KCHECK_EQ(l->tcp.half_open_count, TCP_PER_REMOTE_MAX);
}

KTEST(tcp_one_address_gets_only_its_share_of_a_listener)
{
    harness_start(1500);
    struct sock *l = listener(SOCKET_BACKLOG_MAX);
    KCHECK(l != NULL);
    per_remote_body(ktest_ctx, l);
    sock_close(l);
    abort_leftovers();
    harness_stop();
}

static void unaccepted_body(struct ktest_context *ktest_ctx, struct sock *l)
{
    struct seen synack, s;
    KCHECK(connect_from(PEER, 23000, 400, &synack, NULL, 0));
    KCHECK_EQ(l->tcp.ready_count, 1);
    /* Still there just before its time is up; a segment from the peer
     * starts the count again. */
    tcp_test_clock_advance(TCP_UNACCEPTED_IDLE_MS - 1000);
    KCHECK_EQ(l->tcp.ready_count, 1);
    inject(23000, 18080, 401, synack.seq + 1, F_ACK, 8192, NULL, 0, "x", 1);
    tcp_test_clock_advance(TCP_UNACCEPTED_IDLE_MS - 1000);
    KCHECK_EQ(l->tcp.ready_count, 1);
    /* Idle for the whole time: reset and forgotten. */
    struct tcp_stats before, after;
    tcp_get_stats(&before);
    tap_clear();
    tcp_test_clock_advance(2000);
    KCHECK_EQ(l->tcp.ready_count, 0);
    tcp_get_stats(&after);
    KCHECK_EQ(after.unaccepted_timeouts, before.unaccepted_timeouts + 1);
    bool reset = false;
    while (take_to(PEER, 23000, &s, 50))
        reset |= (s.flags & F_RST) != 0;
    KCHECK(reset);
    struct sock *child;
    KCHECK_EQ(sock_accept(l, &child), -EAGAIN);
    /* One accepted in time has no such timer. */
    KCHECK(connect_from(PEER, 23001, 500, &synack, NULL, 0));
    KCHECK_EQ(sock_accept(l, &child), 0);
    struct conn k = { .s = child };
    KCHECK_EQ(child->tcp.t_accept, 0);
    tcp_test_clock_advance(2 * TCP_UNACCEPTED_IDLE_MS);
    KCHECK_EQ(state_of(child), SOCKET_STATE_ESTABLISHED);
    conn_drop(&k);
}

KTEST(tcp_connection_nobody_accepts_is_reset_when_idle)
{
    harness_start(1500);
    struct sock *l = listener(8);
    KCHECK(l != NULL);
    tcp_test_clock_start();
    unaccepted_body(ktest_ctx, l);
    tcp_test_clock_stop();
    sock_close(l);
    abort_leftovers();
    harness_stop();
}

static void orphan_body(struct ktest_context *ktest_ctx)
{
    struct conn k = { 0 };
    KCHECK(open_active(&k, 65535, 0, 1460));
    /* The peer's window shuts; more data waits; the program closes. */
    KCHECK_EQ(sock_send(k.s, "0123456789", 10), 10);
    struct seen d;
    KCHECK(take(&d, WAIT_MS));
    inject(80, k.port, k.peer_seq, k.our_seq + 10, F_ACK, 0, NULL, 0, NULL, 0);
    k.our_seq += 10;
    KCHECK_EQ(sock_send(k.s, "more", 4), 4);
    struct tcp_stats before, after;
    tcp_get_stats(&before);
    sock_close(k.s);
    k.s = NULL;
    /* It is probed TCP_ORPHAN_PROBES times - the peer answers each, its
     * window still shut - and then given up with a reset: minutes of
     * back-off, run in an instant on the test clock. */
    unsigned probes = 0;
    bool reset = false;
    for (int round = 0; round < 40 && !reset; round++) {
        tcp_test_clock_advance(TCP_RTO_MAX);
        while (take(&d, 20)) {
            if (d.flags & F_RST) {
                reset = true;
            } else if (d.length == 0 && d.seq == k.our_seq - 1) {
                probes++;
                inject(80, k.port, k.peer_seq, k.our_seq, F_ACK, 0, NULL, 0, NULL, 0);
            }
        }
    }
    KCHECK(reset);
    KCHECK_EQ(probes, TCP_ORPHAN_PROBES);
    tcp_get_stats(&after);
    KCHECK_EQ(after.orphans_given_up, before.orphans_given_up + 1);
}

KTEST(tcp_orphan_with_a_shut_window_is_given_up_on_the_test_clock)
{
    harness_start(1500);
    tcp_test_clock_start();
    orphan_body(ktest_ctx);
    tcp_test_clock_stop();
    abort_leftovers();
    harness_stop();
}

static void small_buffers_body(struct ktest_context *ktest_ctx, struct sock *l)
{
    static uint8_t data[3000];
    for (size_t i = 0; i < sizeof data; i++)
        data[i] = (uint8_t)(i * 7);
    /* The SYN-ACK offers only the small buffer (scaled as the full one
     * will be), and the connection gets 4 KiB each way... */
    struct seen synack;
    KCHECK(connect_from(PEER, 24000, 1000, &synack, data, 1000));
    KCHECK_EQ(synack.window, TCP_UNACCEPTED_BUFFER);
    KCHECK_EQ(synack.wscale, 2);
    /* (a piece beyond a hole waits at its place) */
    inject(24000, 18080, 1001 + 2000, synack.seq + 1, F_ACK, 8192, NULL, 0, data + 2000, 1000);
    struct sock *waiting = first_ready(l);
    KCHECK(waiting != NULL);
    KCHECK_EQ(waiting->tcp.rbuf_size, TCP_UNACCEPTED_BUFFER);
    KCHECK_EQ(waiting->tcp.sbuf_size, TCP_UNACCEPTED_BUFFER);
    KCHECK_EQ(waiting->charged, 2 * TCP_UNACCEPTED_BUFFER);
    KCHECK(!waiting->uid_charged);              /* not the account's yet */
    KCHECK_EQ(waiting->tcp.rbuf_len, 1000);
    KCHECK_EQ(waiting->tcp.ooo_count, 1);
    /* ...until it is accepted: the socket's sizes, what came is kept,
     * and the peer is told of the room. */
    tap_clear();
    struct sock *child;
    KCHECK_EQ(sock_accept(l, &child), 0);
    struct conn k = { .s = child };
    KCHECK(child == waiting);
    KCHECK_EQ(child->tcp.rbuf_size, SOCKET_BUFFER_DEFAULT);
    KCHECK_EQ(child->tcp.sbuf_size, SOCKET_BUFFER_DEFAULT);
    KCHECK_EQ(child->charged, 2 * SOCKET_BUFFER_DEFAULT);
    KCHECK(child->uid_charged);
    struct seen update;
    KCHECK(take_to(PEER, 24000, &update, WAIT_MS));
    KCHECK_EQ(update.flags, F_ACK);
    KCHECK(((uint32_t)update.window << 2) > TCP_UNACCEPTED_BUFFER);
    /* The hole fills: all 3000 bytes, in order. */
    inject(24000, 18080, 1001 + 1000, synack.seq + 1, F_ACK, 8192, NULL, 0, data + 1000, 1000);
    static uint8_t got[4000];
    KCHECK_EQ(sock_recv(child, got, sizeof got), 3000);
    KCHECK_EQ(memcmp(got, data, 3000), 0);
    conn_drop(&k);
}

KTEST(tcp_child_buffers_are_small_until_accepted)
{
    harness_start(1500);
    struct sock *l = listener(4);
    KCHECK(l != NULL);
    small_buffers_body(ktest_ctx, l);
    sock_close(l);
    abort_leftovers();
    harness_stop();
}

/* ------------------------------------------- G7: keys and stress tests --
 *
 * TCP's keys from a READY generator only (tcp_out.c, SECRETS), and the
 * stress cases of the G7 plan: sequence numbers wrapping around 2^32,
 * ACKs arriving during retransmission, duplicate and overlapping pieces
 * out of order, a window shut and reopened again and again, the peer
 * gone while a program waits in a write, a listener closed with
 * connections still pending, and a long connection retransmitting over
 * and over without memory creeping up. Most run on the test clock
 * (inet.h, K36): minutes of TCP timers in an instant, and deterministic.
 */

/* No socket and no socket memory more than at the start: what a test
 * made is gone. (At most, not exactly: a socket an earlier test left in
 * a short TIME_WAIT may be freed meanwhile, and the system's own sockets
 * - netk's DHCP - may let go of a queued datagram.) */
static bool settled(size_t sockets, uint32_t memory)
{
    uint64_t end = timer_uptime_ms() + 2000;
    while ((sock_count() > sockets || sock_memory_used() > memory) && timer_uptime_ms() < end)
        thread_sleep_ms(5);
    return sock_count() <= sockets && sock_memory_used() <= memory;
}

/* A generator that never becomes ready: what a machine without a CPU
 * source looks like before the jitter or the keyboard has seeded it. */
static uint64_t unready_wait_ms;
static unsigned unready_calls;

static int unready_secure(void *out, size_t size, uint64_t timeout_ms)
{
    (void)out;
    (void)size;
    unready_wait_ms = timeout_ms;
    unready_calls++;
    return -EAGAIN;
}

static bool unready(void)
{
    return false;
}

static void unready_body(struct ktest_context *ktest_ctx)
{
    struct tcp_stats before, after;
    tcp_get_stats(&before);
    struct sock *s;
    KCHECK_EQ(sock_create(SOCKET_STREAM, &s), 0);
    struct conn k = { .s = s };
    sock_setopt(s, SOCKET_OPT_NONBLOCK, 1);
    /* No key yet, none to be had: connect waited its second (as the
     * generator was asked to), then refused - and sent nothing. */
    unready_wait_ms = 0;
    KCHECK_EQ(sock_connect(s, PEER, 80), -EAGAIN);
    KCHECK_EQ(unready_wait_ms, TCP_RANDOM_WAIT_MS);
    KCHECK(quiet(30));
    KCHECK_EQ(state_of(s), SOCKET_STATE_CLOSED);
    KCHECK_EQ(s->remote_port, 0);
    /* listen too. */
    KCHECK_EQ(sock_listen(s, 4), -EAGAIN);
    KCHECK_EQ(state_of(s), SOCKET_STATE_CLOSED);
    tcp_get_stats(&after);
    KCHECK_EQ(after.random_not_ready, before.random_not_ready + 2);
    /* UDP has no such key: it doesn't wait. */
    struct sock *u;
    KCHECK_EQ(sock_create(SOCKET_DATAGRAM, &u), 0);
    unready_calls = 0;
    KCHECK_EQ(sock_connect(u, PEER, 53), 0);
    KCHECK_EQ(unready_calls, 0);
    sock_close(u);
    /* The generator is ready: the same socket connects. */
    tcp_set_random_for_tests(NULL, NULL);
    KCHECK_EQ(sock_connect(s, PEER, 80), -EINPROGRESS);
    struct seen syn;
    KCHECK(take(&syn, WAIT_MS));
    KCHECK_EQ(syn.flags, F_SYN);
    conn_drop(&k);
}

KTEST(tcp_keys_come_only_from_a_ready_generator)
{
    harness_start(1500);
    tcp_set_random_for_tests(unready_secure, unready);
    tcp_forget_secrets_for_tests();
    unready_body(ktest_ctx);
    tcp_set_random_for_tests(NULL, NULL);       /* (the next connect makes a key) */
    abort_leftovers();
    harness_stop();
}

static void cookies_unready_body(struct ktest_context *ktest_ctx, struct sock *l)
{
    fill_half_open(l);
    KCHECK_EQ(l->tcp.half_open_count, 4);
    tap_clear();
    /* The queue is full, and no cookie key can be made: the SYN is
     * dropped (fail closed), nothing answered, nothing kept. */
    tcp_set_random_for_tests(unready_secure, unready);
    uint64_t flags = spin_lock_irqsave(&inet_lock);
    tcp_forget_cookie_keys();
    spin_unlock_irqrestore(&inet_lock, flags);
    struct tcp_stats before, after;
    tcp_get_stats(&before);
    uint32_t from = NET_IPV4(192, 0, 2, 90);
    inject_from(from, 33000, 18080, 5, 0, F_SYN, 8192, NULL, 0, NULL, 0);
    struct seen s;
    KCHECK(!take_to(from, 33000, &s, 50));
    tcp_get_stats(&after);
    KCHECK_EQ(after.cookies_unready, before.cookies_unready + 1);
    KCHECK_EQ(after.cookies_sent, before.cookies_sent);
    KCHECK_EQ(l->tcp.half_open_count, 4);
    /* Ready again: the client's next SYN gets its cookie. */
    tcp_set_random_for_tests(NULL, NULL);
    inject_from(from, 33000, 18080, 5, 0, F_SYN, 8192, NULL, 0, NULL, 0);
    KCHECK(take_to(from, 33000, &s, WAIT_MS));
    KCHECK_EQ(s.flags, F_SYN | F_ACK);
    KCHECK_EQ(s.wscale, -1);                    /* (a cookie) */
    tcp_get_stats(&after);
    KCHECK_EQ(after.cookies_sent, before.cookies_sent + 1);
}

KTEST(tcp_syn_cookies_fail_closed_without_a_ready_key)
{
    harness_start(1500);
    struct sock *l = listener(4);
    KCHECK(l != NULL);
    if (l != NULL) {
        cookies_unready_body(ktest_ctx, l);
        sock_close(l);
    }
    tcp_set_random_for_tests(NULL, NULL);
    abort_leftovers();
    harness_stop();
}

KTEST(tcp_sequence_numbers_wrap_around_2_32_on_a_lossy_link)
{
    harness_start(1500);
    size_t sockets = sock_count();
    /* Both ends start 40,000 bytes before the wrap; 200 KiB go over a
     * link that drops, doubles and reorders - retransmissions, holes and
     * duplicates on both sides of 2^32. */
    const uint32_t isn = 0xFFFFFFFFu - 40000;
    tcp_set_isn_for_tests(true, isn);
    struct link l = { .random = 0xC0FFEE1234567ull, .drop = 5, .duplicate = 5, .reorder = 10 };
    struct sock *client = NULL;
    bool ok = transfer(&l, 200 * 1024, 60000, &client);
    tcp_set_isn_for_tests(false, 0);
    KCHECK(client != NULL);
    if (client == NULL) {
        harness_stop();
        return;
    }
    uint32_t iss = client->tcp.iss, una = client->tcp.snd_una;
    uint32_t retransmits = client->tcp.retransmits;
    uint64_t flags = spin_lock_irqsave(&inet_lock);
    if (client->tcp.state != SOCKET_STATE_CLOSED)
        tcp_abort(client, 0);
    spin_unlock_irqrestore(&inet_lock, flags);
    sock_close(client);
    kprintf("(%lu dropped, %u retransmitted) ", l.dropped, retransmits);
    KCHECK(ok);
    KCHECK_EQ(iss, isn);
    KCHECK(una < iss);                          /* it went round */
    KCHECK(l.dropped > 0);
    KCHECK(retransmits > 0);
    harness_stop();
    KCHECK(settled(sockets, UINT32_MAX));
}

KTEST(tcp_sequence_wrap_by_hand_both_ways_with_pieces_out_of_order)
{
    harness_start(1500);
    /* Our ISN 16 bytes before the wrap, the peer's 255. */
    tcp_set_isn_for_tests(true, 0xFFFFFFF0u);
    struct conn k = { 0 };
    bool opened = open_active_isn(&k, 65535, 0, 1460, 0xFFFFFF00u);
    tcp_set_isn_for_tests(false, 0);
    KCHECK(opened);
    if (!opened) {
        conn_drop(&k);
        harness_stop();
        return;
    }
    KCHECK_EQ(k.our_seq, 0xFFFFFFF1u);
    /* We send 100 bytes across the wrap; the peer acknowledges them. */
    static uint8_t out[100];
    for (size_t i = 0; i < sizeof out; i++)
        out[i] = (uint8_t)(i + 1);
    KCHECK_EQ(sock_send(k.s, out, sizeof out), 100);
    struct seen d;
    KCHECK(take(&d, WAIT_MS));
    KCHECK_EQ(d.seq, k.our_seq);
    KCHECK_EQ(d.length, 100);
    inject(80, k.port, k.peer_seq, k.our_seq + 100, F_ACK, 65535, NULL, 0, NULL, 0);
    KCHECK_EQ(k.s->tcp.snd_una, k.our_seq + 100);
    KCHECK(k.s->tcp.snd_una < 100);             /* wrapped */
    KCHECK_EQ(k.s->tcp.sbuf_len, 0);
    KCHECK_EQ(k.s->tcp.t_rexmt, 0);
    k.our_seq += 100;

    /* The peer sends 600 bytes across its wrap (after 255): the last
     * piece first, then the middle one (which crosses), then the first. */
    static uint8_t data[600];
    for (size_t i = 0; i < sizeof data; i++)
        data[i] = (uint8_t)(i * 31 + 7);
    uint32_t b = k.peer_seq;
    struct seen ack;
    inject(80, k.port, b + 400, k.our_seq, F_ACK, 65535, NULL, 0, data + 400, 200);
    KCHECK(take(&ack, WAIT_MS));
    KCHECK_EQ(ack.ack, b);                      /* "hole here" */
    inject(80, k.port, b + 200, k.our_seq, F_ACK, 65535, NULL, 0, data + 200, 200);
    KCHECK(take(&ack, WAIT_MS));
    KCHECK_EQ(ack.ack, b);
    KCHECK_EQ(k.s->tcp.ooo_count, 1);           /* the two touch: one piece */
    inject(80, k.port, b, k.our_seq, F_ACK, 65535, NULL, 0, data, 200);
    KCHECK(take(&ack, WAIT_MS));
    KCHECK_EQ(ack.ack, b + 600);
    KCHECK(b + 600 < b);                        /* wrapped */
    static uint8_t got[700];
    KCHECK_EQ(sock_recv(k.s, got, sizeof got), 600);
    KCHECK_EQ(memcmp(got, data, 600), 0);
    conn_drop(&k);
    harness_stop();
}

static void rexmit_ack_body(struct ktest_context *ktest_ctx)
{
    struct conn k = { 0 };
    KCHECK(open_active(&k, 65535, 0, 1000));
    k.s->nodelay = true;
    static uint8_t block[5000];
    for (size_t i = 0; i < sizeof block; i++)
        block[i] = (uint8_t)(i * 3);
    KCHECK_EQ(sock_send(k.s, block, sizeof block), 5000);
    /* The initial window (RFC 5681: 4000 bytes at MSS 1000): four. */
    struct seen d;
    unsigned segments = 0;
    while (take(&d, 20))
        segments += d.length == 1000;
    KCHECK_EQ(segments, 4);
    uint32_t srtt8 = k.s->tcp.srtt8;
    /* Nothing acknowledged: the timer goes off, and only the first goes
     * again (the loss window is one segment). */
    tcp_test_clock_advance(k.s->tcp.rto);
    KCHECK(take(&d, WAIT_MS));
    KCHECK_EQ(d.seq, k.our_seq);
    KCHECK_EQ(d.length, 1000);
    KCHECK(quiet(20));
    KCHECK_EQ(k.s->tcp.backoff, 1);
    /* The ACK for the first two arrives now (the originals got through,
     * late). It counts: the back-off ends, but no RTT sample is taken
     * from a range sent twice (Karn), and sending goes on from there. */
    inject(80, k.port, k.peer_seq, k.our_seq + 2000, F_ACK, 65535, NULL, 0, NULL, 0);
    KCHECK_EQ(k.s->tcp.snd_una, k.our_seq + 2000);
    KCHECK_EQ(k.s->tcp.backoff, 0);
    KCHECK_EQ(k.s->tcp.srtt8, srtt8);
    KCHECK(take(&d, WAIT_MS));
    KCHECK_EQ(d.seq, k.our_seq + 2000);
    KCHECK(take(&d, WAIT_MS));
    KCHECK_EQ(d.seq, k.our_seq + 3000);
    KCHECK(quiet(20));
    /* A stale ACK (behind what is acknowledged) changes nothing. */
    inject(80, k.port, k.peer_seq, k.our_seq + 1000, F_ACK, 65535, NULL, 0, NULL, 0);
    KCHECK_EQ(k.s->tcp.snd_una, k.our_seq + 2000);
    KCHECK(quiet(20));
    /* A second timeout, from the new snd_una. */
    tcp_test_clock_advance(k.s->tcp.rto);
    KCHECK(take(&d, WAIT_MS));
    KCHECK_EQ(d.seq, k.our_seq + 2000);
    KCHECK_EQ(k.s->tcp.backoff, 1);
    /* Everything sent is acknowledged; the last segment goes; that too. */
    inject(80, k.port, k.peer_seq, k.our_seq + 4000, F_ACK, 65535, NULL, 0, NULL, 0);
    KCHECK(take(&d, WAIT_MS));
    KCHECK_EQ(d.seq, k.our_seq + 4000);
    KCHECK_EQ(d.length, 1000);
    inject(80, k.port, k.peer_seq, k.our_seq + 5000, F_ACK, 65535, NULL, 0, NULL, 0);
    KCHECK_EQ(k.s->tcp.snd_una, k.our_seq + 5000);
    KCHECK_EQ(k.s->tcp.sbuf_len, 0);
    KCHECK_EQ(k.s->tcp.t_rexmt, 0);
    KCHECK_EQ(k.s->tcp.backoff, 0);
    conn_drop(&k);
}

KTEST(tcp_acks_during_retransmission)
{
    harness_start(1500);
    tcp_test_clock_start();
    rexmit_ack_body(ktest_ctx);
    tcp_test_clock_stop();
    abort_leftovers();
    harness_stop();
}

KTEST(tcp_duplicate_and_overlapping_pieces_out_of_order)
{
    harness_start(1500);
    struct conn k = { 0 };
    KCHECK(open_active(&k, 65535, 0, 1460));
    static uint8_t data[3000];
    for (size_t i = 0; i < sizeof data; i++)
        data[i] = (uint8_t)(i * 13 + 5);
    uint32_t b = k.peer_seq;
#define PIECE(from, to) inject(80, k.port, b + (from), k.our_seq, F_ACK, 65535, NULL, 0,     \
                               data + (from), (to) - (from))
    /* Beyond the hole at 0: overlapping, repeated, nested pieces. */
    PIECE(1000, 1200);
    PIECE(1100, 1400);
    PIECE(1000, 1200);
    PIECE(2000, 2100);
    PIECE(2050, 2060);
    PIECE(1900, 2050);
    PIECE(500, 1050);
    KCHECK_EQ(k.s->tcp.rbuf_len, 0);
    KCHECK_EQ(k.s->tcp.ooo_count, 2);           /* [500, 1400) and [1900, 2100) */
    /* The hole fills, overlapping the first piece: up to 1400 at once. */
    PIECE(0, 600);
    KCHECK_EQ(k.s->tcp.rcv_nxt, b + 1400);
    PIECE(1300, 1950);
    KCHECK_EQ(k.s->tcp.rcv_nxt, b + 2100);
    KCHECK_EQ(k.s->tcp.ooo_count, 0);
    /* More separate pieces than are remembered: at most TCP_OOO_MAX are,
     * and the peer's sending it all again in order brings every byte. */
    for (uint32_t i = 0; i < 12; i++)
        PIECE(2200 + i * 60, 2230 + i * 60);
    KCHECK(k.s->tcp.ooo_count <= TCP_OOO_MAX);
    PIECE(2100, 2600);
    PIECE(2600, 3000);
#undef PIECE
    KCHECK_EQ(k.s->tcp.rcv_nxt, b + 3000);
    KCHECK_EQ(k.s->tcp.ooo_count, 0);
    static uint8_t got[3100];
    size_t have = 0;
    long r;
    while (have < sizeof got && (r = sock_recv(k.s, got + have, sizeof got - have)) > 0)
        have += (size_t)r;
    KCHECK_EQ(have, 3000);
    KCHECK_EQ(memcmp(got, data, 3000), 0);
    conn_drop(&k);
    harness_stop();
}

static void window_body(struct ktest_context *ktest_ctx)
{
    struct conn k = { 0 };
    KCHECK(open_active(&k, 500, 0, 1460));
    k.s->nodelay = true;
    static uint8_t data[10000];
    for (size_t i = 0; i < sizeof data; i++)
        data[i] = (uint8_t)(i * 7 + i / 300);
    KCHECK_EQ(sock_send(k.s, data, sizeof data), 10000);
    uint32_t next = k.our_seq;
    unsigned probes = 0;
    for (int round = 0; round < 20; round++) {
        /* The window is 500: exactly the next 500 bytes come, in order. */
        struct seen d;
        uint32_t got = 0;
        while (take(&d, 20)) {
            if (d.length == 0)
                continue;
            KCHECK_EQ(d.seq, next + got);
            size_t at = next + got - k.our_seq;
            KCHECK_EQ(memcmp(d.data, data + at, d.length < 64 ? d.length : 64), 0);
            got += d.length;
        }
        KCHECK_EQ(got, 500);
        next += got;
        /* Acknowledged, with the window shut. */
        inject(80, k.port, k.peer_seq, next, F_ACK, 0, NULL, 0, NULL, 0);
        if (round == 19)
            break;
        /* Shut: only probes (an old sequence number, no data); the peer
         * answers that it is still shut. */
        tcp_test_clock_advance(1000);
        unsigned these = 0;
        while (take(&d, 20)) {
            KCHECK_EQ(d.length, 0);
            KCHECK_EQ(d.seq, next - 1);
            these++;
            inject(80, k.port, k.peer_seq, next, F_ACK, 0, NULL, 0, NULL, 0);
        }
        KCHECK(these >= 1);
        probes += these;
        /* It opens again: the probing stops, from scratch next time. */
        inject(80, k.port, k.peer_seq, next, F_ACK, 500, NULL, 0, NULL, 0);
        KCHECK_EQ(k.s->tcp.t_persist, 0);
        KCHECK_EQ(k.s->tcp.persist_backoff, 0);
    }
    KCHECK_EQ(next, k.our_seq + 10000);
    KCHECK_EQ(k.s->tcp.sbuf_len, 0);
    KCHECK_EQ(k.s->tcp.retransmits, 0);         /* probes only, no data twice */
    KCHECK(probes >= 19);
    conn_drop(&k);
}

KTEST(tcp_window_shut_and_reopened_again_and_again)
{
    harness_start(1500);
    tcp_test_clock_start();
    window_body(ktest_ctx);
    tcp_test_clock_stop();
    abort_leftovers();
    harness_stop();
}

/* A program's write that waits for room - while the peer is gone. */
struct writer {
    struct sock *s;
    const uint8_t *data;
    size_t size;
    long first, second, third;
};

static int writer_main(void *argument)
{
    struct writer *w = argument;
    w->first = sock_send(w->s, w->data, w->size);
    w->second = sock_send(w->s, w->data, 1);
    w->third = sock_send(w->s, w->data, 1);
    return 0;
}

static struct thread *writer_thread;

static void peer_gone_body(struct ktest_context *ktest_ctx, struct writer *w)
{
    struct conn k = { 0 };
    KCHECK(open_active(&k, 65535, 0, 1460));
    if (k.s == NULL)
        return;
    sock_setopt(k.s, SOCKET_OPT_NONBLOCK, 0);   /* the writer waits */
    w->s = k.s;
    writer_thread = thread_create("kt tcp writer", writer_main, w);
    KCHECK(writer_thread != NULL);
    if (writer_thread == NULL)
        return;
    /* It fills the send buffer and waits for room. */
    uint64_t end = timer_uptime_ms() + 5000;
    while (k.s->tcp.sbuf_len < k.s->tcp.sbuf_size && timer_uptime_ms() < end)
        thread_sleep_ms(2);
    KCHECK_EQ(k.s->tcp.sbuf_len, k.s->tcp.sbuf_size);
    uint32_t buffered = k.s->tcp.sbuf_size;
    /* The peer never answers again: the retransmissions back off to
     * TCP_DATA_RETRIES, then the connection is reset and the writer
     * woken. */
    tap_clear();
    for (int i = 0; i < 40 && state_of(k.s) != SOCKET_STATE_CLOSED; i++) {
        tcp_test_clock_advance(TCP_RTO_MAX);
        tap_clear();
    }
    KCHECK_EQ(state_of(k.s), SOCKET_STATE_CLOSED);
    KCHECK(k.s->tcp.retransmits >= TCP_DATA_RETRIES);
    thread_join(writer_thread);
    writer_thread = NULL;
    /* What it had taken is its answer; the reason comes next, once. */
    KCHECK_EQ(w->first, (long)buffered);
    KCHECK_EQ(w->second, -ETIMEDOUT);
    KCHECK_EQ(w->third, -EPIPE);
    KCHECK(sock_poll(k.s) & HANDLE_HUNG_UP);
    conn_drop(&k);
}

KTEST(tcp_peer_gone_while_a_program_waits_in_a_write)
{
    harness_start(1500);
    size_t sockets = sock_count();
    uint32_t memory = sock_memory_used();
    struct writer w = { .size = 300 * 1024, .first = 1, .second = 1, .third = 1 };
    uint8_t *data = kzalloc(w.size);
    KCHECK(data != NULL);
    if (data == NULL) {
        harness_stop();
        return;
    }
    w.data = data;
    tcp_test_clock_start();
    peer_gone_body(ktest_ctx, &w);
    tcp_test_clock_stop();
    abort_leftovers();                          /* (wakes a writer a failed check left) */
    if (writer_thread != NULL) {
        thread_join(writer_thread);
        writer_thread = NULL;
    }
    kfree(data);
    harness_stop();
    KCHECK(settled(sockets, memory));
}

static void listener_close_body(struct ktest_context *ktest_ctx, struct sock *l,
                                size_t sockets)
{
    /* Three half-open... */
    for (uint32_t i = 0; i < 3; i++)
        inject_from(NET_IPV4(192, 0, 2, 40 + i), (uint16_t)(26000 + i), 18080, 100 * i, 0,
                    F_SYN, 8192, NULL, 0, NULL, 0);
    /* ...and three established nobody accepted, one with data waiting. */
    struct seen synack;
    for (uint32_t i = 0; i < 3; i++)
        KCHECK(connect_from(NET_IPV4(192, 0, 2, 50 + i), (uint16_t)(26100 + i), 1000 * i,
                            &synack, i == 0 ? "unread" : NULL, i == 0 ? 6 : 0));
    KCHECK_EQ(l->tcp.half_open_count, 3);
    KCHECK_EQ(l->tcp.ready_count, 3);
    KCHECK(sock_count() >= sockets + 7);
    /* The program closes the listener: each of the six is reset - the
     * peers must not wait for a server that is gone - and freed. */
    tap_clear();
    sock_close(l);
    unsigned resets = 0;
    struct seen s;
    while (take(&s, 50)) {
        uint32_t host = s.destination & 0xFF;
        if ((s.flags & F_RST) && s.source_port == 18080 &&
            ((host >= 40 && host < 43) || (host >= 50 && host < 53)))
            resets++;
    }
    KCHECK_EQ(resets, 6);
    KCHECK(settled(sockets, UINT32_MAX));
    /* Late segments for them, and a new SYN, find nobody: resets. */
    inject_from(NET_IPV4(192, 0, 2, 40), 26000, 18080, 1, 12345, F_ACK, 8192, NULL, 0, NULL, 0);
    KCHECK(take_to(NET_IPV4(192, 0, 2, 40), 26000, &s, WAIT_MS));
    KCHECK_EQ(s.flags, F_RST);
    inject_from(NET_IPV4(192, 0, 2, 51), 26200, 18080, 7, 0, F_SYN, 8192, NULL, 0, NULL, 0);
    KCHECK(take_to(NET_IPV4(192, 0, 2, 51), 26200, &s, WAIT_MS));
    KCHECK_EQ(s.flags, F_RST | F_ACK);
}

KTEST(tcp_listener_closed_with_half_open_and_unaccepted_connections)
{
    harness_start(1500);
    size_t sockets = sock_count();
    uint32_t memory = sock_memory_used();
    struct sock *l = listener(8);
    KCHECK(l != NULL);
    if (l != NULL)
        listener_close_body(ktest_ctx, l, sockets);
    abort_leftovers();
    harness_stop();
    KCHECK(settled(sockets, memory));
}

static void long_body(struct ktest_context *ktest_ctx)
{
    struct conn k = { 0 };
    KCHECK(open_active(&k, 65535, 0, 1460));
    if (k.s == NULL)
        return;
    k.s->nodelay = true;
    uint32_t memory = sock_memory_used();
    static uint8_t out[1000], in[100];
    for (size_t i = 0; i < sizeof in; i++)
        in[i] = (uint8_t)(i + 9);
    tap_clear();
    struct kheap_stats h0, h1;
    kheap_get_stats(&h0);
    const int rounds = 300;
    for (int round = 0; round < rounds; round++) {
        /* 1000 bytes out; the first copy is "lost"; the timer sends it
         * again. */
        KCHECK_EQ(sock_send(k.s, out, sizeof out), 1000);
        struct seen d;
        KCHECK(take(&d, WAIT_MS));
        KCHECK_EQ(d.seq, k.our_seq);
        tcp_test_clock_advance(k.s->tcp.rto);
        KCHECK(take(&d, WAIT_MS));
        KCHECK_EQ(d.seq, k.our_seq);
        KCHECK_EQ(d.length, 1000);
        /* The peer's 100 bytes come back to front, then its ACK. */
        inject(80, k.port, k.peer_seq + 50, k.our_seq, F_ACK, 65535, NULL, 0, in + 50, 50);
        inject(80, k.port, k.peer_seq, k.our_seq, F_ACK, 65535, NULL, 0, in, 50);
        inject(80, k.port, k.peer_seq + 100, k.our_seq + 1000, F_ACK, 65535, NULL, 0, NULL, 0);
        k.our_seq += 1000;
        k.peer_seq += 100;
        uint8_t got[128];
        KCHECK_EQ(sock_recv(k.s, got, sizeof got), 100);
        KCHECK_EQ(memcmp(got, in, 100), 0);
        tap_clear();
        if (ktest_ctx->failed)
            break;
    }
    KCHECK(k.s->tcp.retransmits >= (uint32_t)rounds);
    KCHECK_EQ(k.s->tcp.backoff, 0);
    KCHECK_EQ(k.s->tcp.t_rexmt, 0);
    KCHECK_EQ(k.s->tcp.sbuf_len, 0);
    KCHECK_EQ(k.s->tcp.rbuf_len, 0);
    KCHECK_EQ(k.s->tcp.ooo_count, 0);
    /* Memory settled: the socket memory no more than it was, and the
     * heap holds no more than it did (a little slack for the rest of the
     * machine, which allocates meanwhile; a leak per round would be
     * hundreds). */
    KCHECK(sock_memory_used() <= memory);
    tap_clear();
    kheap_get_stats(&h1);
    KCHECK(h1.live_allocations <= h0.live_allocations + 64);
    conn_drop(&k);
}

KTEST(tcp_long_connection_retransmitting_again_and_again_leaks_nothing)
{
    harness_start(1500);
    size_t sockets = sock_count();
    uint32_t memory = sock_memory_used();
    tcp_test_clock_start();
    long_body(ktest_ctx);
    tcp_test_clock_stop();
    abort_leftovers();
    harness_stop();
    KCHECK(settled(sockets, memory));
}

/*
 * K411: an app over its network cap - the TCP download it has under way
 * pauses: the window it offers stops growing, so it closes as the peer
 * fills what was offered, though the program reads everything at once.
 * Every byte sent is kept and read, in order. Probes are answered "shut"
 * until the cap's hour starts over; then the room is offered again.
 * Before K411 the window reopened with every read and the download went
 * on past the cap.
 */
#define CAP_T0 5000000ull

static void cap_window_body(struct ktest_context *ktest_ctx, struct conn *k)
{
    KCHECK(open_as(k, "ktcapwin"));
    if (k->s == NULL)
        return;
    netlog_test_clock(CAP_T0);
    KCHECK_EQ(netlog_app_cap("ktcapwin", NET_APP_CAP_MIN), 0);
    static uint8_t piece[1000], got[1000];
    uint32_t sent = 0, nread = 0;
    bool shut = false, in_order = true;
    while (sent < 4u * 1024 * 1024) {
        uint64_t flags = spin_lock_irqsave(&inet_lock);
        uint32_t adv = k->s->tcp.rcv_adv;
        spin_unlock_irqrestore(&inet_lock, flags);
        uint32_t room = SEQ_GT(adv, k->peer_seq) ? adv - k->peer_seq : 0;
        if (room == 0) {
            shut = true;
            break;
        }
        uint32_t n = room < sizeof piece ? room : sizeof piece;
        for (uint32_t i = 0; i < n; i++)
            piece[i] = (uint8_t)((sent + i) * 13 + (sent + i) / 251);
        inject(80, k->port, k->peer_seq, k->our_seq, F_ACK | F_PSH, 65535, NULL, 0, piece, n);
        k->peer_seq += n;
        sent += n;
        /* The program reads at once: the buffer is never what shuts it. */
        long r;
        while ((r = sock_recv(k->s, got, sizeof got)) > 0) {
            for (long i = 0; i < r; i++)
                if (got[i] != (uint8_t)((nread + i) * 13 + (nread + i) / 251))
                    in_order = false;
            nread += (uint32_t)r;
        }
        tap_clear();
    }
    KCHECK(shut);                               /* paused, not run on */
    KCHECK_EQ(nread, sent);                      /* nothing that came was lost */
    KCHECK(in_order);
    /* At most the cap and the window offered before it was reached. */
    KCHECK(sent < NET_APP_CAP_MIN + k->s->tcp.rbuf_size + sizeof piece);
    /* A probe (an old byte's number): the answer says still shut. */
    struct seen a;
    inject(80, k->port, k->peer_seq - 1, k->our_seq, F_ACK, 65535, NULL, 0, NULL, 0);
    KCHECK(take(&a, WAIT_MS));
    KCHECK((a.flags & F_ACK) && a.ack == k->peer_seq);
    KCHECK_EQ(a.window, 0);
    KCHECK_EQ(state_of(k->s), SOCKET_STATE_ESTABLISHED);
    /* The hour starts over: the next probe's answer offers room again. */
    netlog_test_clock(CAP_T0 + NET_APP_HOUR_MS);
    tcp_reset_rate_limits();
    inject(80, k->port, k->peer_seq - 1, k->our_seq, F_ACK, 65535, NULL, 0, NULL, 0);
    KCHECK(take(&a, WAIT_MS));
    KCHECK(a.window > 0);
    /* And the data flows again. */
    inject(80, k->port, k->peer_seq, k->our_seq, F_ACK | F_PSH, 65535, NULL, 0, "abc", 3);
    k->peer_seq += 3;
    char three[4];
    KCHECK_EQ(sock_recv(k->s, three, sizeof three), 3);
}

KTEST(tcp_an_app_over_its_cap_has_its_download_paused_by_the_window)
{
    netlog_test_apps_reset();
    harness_start(1500);
    firewall_test_network(NULL);
    struct conn k = { 0 };
    cap_window_body(ktest_ctx, &k);
    netlog_app_cap("ktcapwin", 0);
    netlog_test_clock(0);
    conn_drop(&k);
    harness_stop();
    netlog_test_apps_reset();
}

/*
 * K430: a block rule about an agent ends the TCP connections its
 * programs started - as a block rule about an app ends the app's - and
 * nobody else's; a connect whose check raced the rule's adding is
 * refused too. Before, the agent's open connections went on (its next
 * connect was refused).
 */
#define AGENT_OWNER "kttcpagentowner"

static int64_t agent_raced_rule;

static void add_agent_block_in_the_race(void)
{
    agent_raced_rule = add_rule_text("block out tcp 80 to 192.0.2.2 agent kttcp-b profile all");
}

static bool open_as_agent(struct conn *k, const struct cred *as)
{
    struct cred saved = cred_set_current(*as);
    bool ok = open_active(k, 65535, 3, 1460);
    cred_set_current(saved);
    tap_clear();
    return ok;
}

static void agent_block_body(struct ktest_context *ktest_ctx, uint32_t a, uint32_t b,
                             struct cred owner, struct conn *ka, struct conn *kb,
                             struct conn *plain, int64_t *rule)
{
    struct agent_grant g;
    KCHECK(agent_grant_parse("net tcp to 192.0.2.2 port 80", &g));
    KCHECK(agent_grant_add(a, &g, UID_ROOT) > 0);
    KCHECK(agent_grant_add(b, &g, UID_ROOT) > 0);
    struct cred as_a = owner, as_b = owner;
    as_a.agent = a;
    as_b.agent = b;
    KCHECK(open_as_agent(ka, &as_a));
    KCHECK(open_as_agent(kb, &as_b));
    KCHECK(open_active(plain, 65535, 3, 1460));
    tap_clear();
    KCHECK_EQ(ka->s->out_by, SOCK_OUT_AGENT);
    KCHECK_EQ(strcmp(ka->s->out_agent, "kttcp-a"), 0);
    /* The block about kttcp-a: its connection ends (-EACCES, a reset);
     * kttcp-b's and the program's go on. */
    *rule = add_rule_text("block out tcp 80 to 192.0.2.2 agent kttcp-a profile all");
    KCHECK(*rule > 0);
    KCHECK_EQ(state_of(ka->s), SOCKET_STATE_CLOSED);
    KCHECK_EQ(sock_getopt(ka->s, SOCKET_OPT_ERROR), EACCES);
    struct seen rst;
    KCHECK(take(&rst, WAIT_MS) && (rst.flags & F_RST) && rst.source_port == ka->port);
    KCHECK_EQ(state_of(kb->s), SOCKET_STATE_ESTABLISHED);
    KCHECK_EQ(state_of(plain->s), SOCKET_STATE_ESTABLISHED);
    /* A block about kttcp-b made between its connect's check and the
     * connection's start: refused all the same. */
    struct sock *s = NULL;
    struct cred saved = cred_set_current(as_b);
    KCHECK_EQ(sock_create(SOCKET_STREAM, &s), 0);
    if (s != NULL) {
        sock_setopt(s, SOCKET_OPT_NONBLOCK, 1);
        sock_test_connect_hook(add_agent_block_in_the_race);
        KCHECK_EQ(sock_connect(s, PEER, 80), -EACCES);
        sock_test_connect_hook(NULL);
        KCHECK_EQ(state_of(s), SOCKET_STATE_CLOSED);
    }
    cred_set_current(saved);
    KCHECK(agent_raced_rule > 0);
    /* ... and that rule ended kttcp-b's open one too. */
    KCHECK_EQ(state_of(kb->s), SOCKET_STATE_CLOSED);
    KCHECK_EQ(state_of(plain->s), SOCKET_STATE_ESTABLISHED);
    if (s != NULL)
        sock_close(s);
}

KTEST(firewall_a_block_rule_about_an_agent_ends_its_connections)
{
    harness_start(1500);
    firewall_test_network(NULL);
    uint32_t uid = 0, a = 0, b = 0;
    struct account_entry e;
    bool have = account_by_name(AGENT_OWNER, &e) ? (uid = e.uid, true)
                : account_create(AGENT_OWNER, "tcp agent test password 1", &uid) == 0;
    KCHECK(have);
    have = have && account_by_uid(uid, &e);
    KCHECK(have);
    struct conn ka = { 0 }, kb = { 0 }, plain = { 0 };
    int64_t rule = 0;
    agent_raced_rule = 0;
    if (have) {
        KCHECK_EQ(agent_create("kttcp-a", uid, UID_ROOT, &a), 0);
        KCHECK_EQ(agent_create("kttcp-b", uid, UID_ROOT, &b), 0);
        if (a != 0 && b != 0)
            agent_block_body(ktest_ctx, a, b, (struct cred){ uid, e.gid, 0 }, &ka, &kb, &plain,
                             &rule);
    }
    sock_test_connect_hook(NULL);
    if (rule > 0)
        firewall_rule_remove((uint32_t)rule);
    if (agent_raced_rule > 0)
        firewall_rule_remove((uint32_t)agent_raced_rule);
    conn_drop(&ka);
    conn_drop(&kb);
    conn_drop(&plain);
    if (a != 0)
        agent_remove(a, UID_ROOT);
    if (b != 0)
        agent_remove(b, UID_ROOT);
    if (have)
        account_delete(AGENT_OWNER);
    tap_clear();
    harness_stop();
}

/*
 * K401: RFC 7323 timestamps. An active open offers them; a SYN-ACK
 * that carries them makes every later segment carry them (TSecr echoing
 * TS.Recent), the data per segment 12 bytes smaller. PAWS drops an old
 * TSval (with an ACK) and a segment without the option; malformed
 * options count as none; an RST needs none. RTT comes from TSecr, and
 * a TSecr from the future gives no sample. A passive open agrees only
 * when the client's SYN offered them; the 24-day rule; the test clock's
 * stop never takes TSval back.
 */
static void ts_option(uint8_t out[12], uint32_t tsval, uint32_t tsecr)
{
    out[0] = 1;
    out[1] = 1;
    out[2] = 8;
    out[3] = 10;
    put_be32(out + 4, tsval);
    put_be32(out + 8, tsecr);
}

/* The peer sends `length` bytes with TSval `tsval` (TSecr `tsecr`). */
static void ts_data(struct conn *k, uint32_t seq, uint32_t tsval, uint32_t tsecr,
                    const void *data, size_t length)
{
    uint8_t o[12];
    ts_option(o, tsval, tsecr);
    inject(80, k->port, seq, k->our_seq, F_ACK | F_PSH, 65535, o, sizeof o, data, length);
}

static void tcp_send_ack_now(struct conn *k);

static void ts_active_body(struct ktest_context *ktest_ctx, struct conn *k)
{
    KCHECK_EQ(sock_create(SOCKET_STREAM, &k->s), 0);
    if (k->s == NULL)
        return;
    sock_setopt(k->s, SOCKET_OPT_NONBLOCK, 1);
    KCHECK_EQ(sock_connect(k->s, PEER, 80), -EINPROGRESS);
    struct seen syn;
    KCHECK(take(&syn, WAIT_MS));
    KCHECK_EQ(syn.flags, F_SYN);
    KCHECK(syn.ts);                             /* offered */
    KCHECK_EQ(syn.tsecr, 0u);
    KCHECK_EQ(syn.mss, 1460);
    k->port = syn.source_port;
    k->our_seq = syn.seq + 1;
    k->peer_seq = 50000;
    /* Our TSval is no uptime: a keyed offset (two such numbers are equal
     * once in 2^32). */
    KCHECK(syn.tsval != (uint32_t)tcp_now());
    uint8_t o[20] = { 2, 4, 0x05, 0xB4, 1, 3, 3, 0 };
    ts_option(o + 8, 1000, syn.tsval);
    inject(80, k->port, k->peer_seq, k->our_seq, F_SYN | F_ACK, 65535, o, 20, NULL, 0);
    k->peer_seq++;
    struct seen a;
    KCHECK(take(&a, WAIT_MS));
    KCHECK_EQ(a.flags, F_ACK);
    KCHECK(a.ts);
    KCHECK_EQ(a.tsecr, 1000u);                  /* TS.Recent: the SYN-ACK's */
    KCHECK(k->s->tcp.ts_ok);
    KCHECK_EQ(k->s->tcp.mss, 1460 - 12);
    KCHECK_EQ(state_of(k->s), SOCKET_STATE_ESTABLISHED);

    /* In order, a newer TSval: taken, and echoed. */
    char buf[64];
    ts_data(k, k->peer_seq, 1001, a.tsval, "hello", 5);
    k->peer_seq += 5;
    KCHECK_EQ(sock_recv(k->s, buf, sizeof buf), 5);
    KCHECK_EQ(k->s->tcp.ts_recent, 1001u);
    tcp_send_ack_now(k);
    KCHECK(take(&a, WAIT_MS) && a.ts && a.tsecr == 1001);

    /* PAWS: an older TSval, in the window - an old duplicate: dropped,
     * answered with an ACK. */
    uint64_t paws = tcp_stats.paws_dropped, missing = tcp_stats.ts_missing_dropped;
    ts_data(k, k->peer_seq, 999, a.tsval, "OLD!!", 5);
    KCHECK_EQ(sock_recv(k->s, buf, sizeof buf), -EAGAIN);
    KCHECK_EQ(k->s->tcp.rcv_nxt, k->peer_seq);
    KCHECK_EQ(tcp_stats.paws_dropped, paws + 1);
    KCHECK(take(&a, WAIT_MS) && a.flags == F_ACK && a.ack == k->peer_seq);
    /* Without the option: dropped, without a word. */
    inject(80, k->port, k->peer_seq, k->our_seq, F_ACK | F_PSH, 65535, NULL, 0, "bare!", 5);
    KCHECK_EQ(sock_recv(k->s, buf, sizeof buf), -EAGAIN);
    KCHECK_EQ(tcp_stats.ts_missing_dropped, missing + 1);
    /* Malformed timestamp options are none: length 9, 11, cut short. */
    static const uint8_t bad[3][12] = {
        { 1, 1, 8, 9, 0, 0, 4, 0, 0, 0, 0, 1 },
        { 1, 8, 11, 0, 0, 4, 0, 0, 0, 0, 0, 0 },
        { 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 8, 10 },
    };
    for (int i = 0; i < 3; i++)
        inject(80, k->port, k->peer_seq, k->our_seq, F_ACK | F_PSH, 65535, bad[i], 12, "bad!!", 5);
    KCHECK_EQ(sock_recv(k->s, buf, sizeof buf), -EAGAIN);
    KCHECK_EQ(tcp_stats.ts_missing_dropped, missing + 4);
    tap_clear();
    /* A TSval far ahead in 32-bit order (past 2^31 up is "older"; just
     * under is newer): wraps as sequence numbers do. */
    ts_data(k, k->peer_seq, 1001u + 0x7FFFFFF0u, 0, "wrap1", 5);
    k->peer_seq += 5;
    KCHECK_EQ(sock_recv(k->s, buf, sizeof buf), 5);
    KCHECK_EQ(k->s->tcp.ts_recent, 1001u + 0x7FFFFFF0u);
    uint32_t recent = k->s->tcp.ts_recent;
    ts_data(k, k->peer_seq, recent + 0x80000000u, 0, "older", 5);
    KCHECK_EQ(sock_recv(k->s, buf, sizeof buf), -EAGAIN);
    KCHECK_EQ(tcp_stats.paws_dropped, paws + 2);
    tap_clear();

    /* RTT from TSecr: our data, ACKed 120 ms later echoing its TSval. */
    KCHECK_EQ(sock_send(k->s, "ping", 4), 4);
    struct seen d;
    KCHECK(take(&d, WAIT_MS));
    while (d.length == 0 && take(&d, WAIT_MS))
        ;
    KCHECK_EQ(d.length, 4u);
    KCHECK(d.ts);
    k->s->tcp.have_rtt = false;                 /* (this sample is the first) */
    tcp_test_clock_advance(120);
    uint8_t to[12];
    ts_option(to, recent + 1, d.tsval);
    inject(80, k->port, k->peer_seq, k->our_seq + 4, F_ACK, 65535, to, 12, NULL, 0);
    k->our_seq += 4;
    KCHECK(k->s->tcp.have_rtt);
    KCHECK_EQ(k->s->tcp.srtt8 >> 3, 120u);
    /* A TSecr from the future (hostile): no sample. */
    KCHECK_EQ(sock_send(k->s, "pong", 4), 4);
    KCHECK(take(&d, WAIT_MS));
    while (d.length == 0 && take(&d, WAIT_MS))
        ;
    uint32_t srtt = k->s->tcp.srtt8;
    k->s->tcp.timing = false;                   /* (only the timestamp could sample) */
    ts_option(to, recent + 2, d.tsval + 1000000u);
    inject(80, k->port, k->peer_seq, k->our_seq + 4, F_ACK, 65535, to, 12, NULL, 0);
    k->our_seq += 4;
    KCHECK_EQ(k->s->tcp.snd_una, k->our_seq);   /* (the ACK itself counts) */
    KCHECK_EQ(k->s->tcp.srtt8, srtt);

    /* TS.Recent untouched for over 24 days: an older TSval is taken. */
    tcp_test_clock_advance(25ull * 24 * 3600 * 1000);
    ts_data(k, k->peer_seq, 5, 0, "late!", 5);
    k->peer_seq += 5;
    KCHECK_EQ(sock_recv(k->s, buf, sizeof buf), 5);
    KCHECK_EQ(k->s->tcp.ts_recent, 5u);
    tap_clear();

    /* The test clock's stop sends uptime back by 25 days: our TSval
     * must still not go back. */
    tcp_send_ack_now(k);
    KCHECK(take(&a, WAIT_MS) && a.ts);
    uint32_t before = a.tsval;
    tcp_test_clock_stop();
    tcp_send_ack_now(k);
    KCHECK(take(&a, WAIT_MS) && a.ts);
    KCHECK((int32_t)(a.tsval - before) >= 0);

    /* An RST needs no timestamp. */
    inject(80, k->port, k->peer_seq, 0, F_RST, 0, NULL, 0, NULL, 0);
    KCHECK_EQ(state_of(k->s), SOCKET_STATE_CLOSED);
}

/* The test's ACK, now (no delayed ACK to wait for). */
static void tcp_send_ack_now(struct conn *k)
{
    uint64_t flags = spin_lock_irqsave(&inet_lock);
    tcp_send_ack(k->s);
    spin_unlock_irqrestore(&inet_lock, flags);
}

static void ts_passive_body(struct ktest_context *ktest_ctx, struct sock *l)
{
    /* A SYN that offers timestamps: the SYN-ACK agrees, echoing it. */
    uint8_t o[20] = { 2, 4, 0x05, 0xB4, 1, 3, 3, 7 };
    ts_option(o + 8, 777, 0);
    inject_from(PEER, 30001, 18080, 9000, 0, F_SYN, 8192, o, 20, NULL, 0);
    struct seen sa;
    KCHECK(take_to(PEER, 30001, &sa, WAIT_MS));
    KCHECK_EQ(sa.flags, F_SYN | F_ACK);
    KCHECK(sa.ts);
    KCHECK_EQ(sa.tsecr, 777u);
    /* The last ACK must carry one too: without, dropped (not accepted). */
    inject_from(PEER, 30001, 18080, 9001, sa.seq + 1, F_ACK, 8192, NULL, 0, NULL, 0);
    KCHECK(first_ready(l) == NULL);
    uint8_t t[12];
    ts_option(t, 778, sa.tsval);
    inject_from(PEER, 30001, 18080, 9001, sa.seq + 1, F_ACK, 8192, t, 12, NULL, 0);
    struct sock *child = first_ready(l);
    KCHECK(child != NULL);
    if (child != NULL) {
        KCHECK(child->tcp.ts_ok);
        KCHECK_EQ(child->tcp.mss, 1460 - 12);
    }
    /* A SYN without: none in the SYN-ACK, none after. */
    static const uint8_t plain[8] = { 2, 4, 0x05, 0xB4, 1, 3, 3, 7 };
    inject_from(PEER, 30002, 18080, 19000, 0, F_SYN, 8192, plain, 8, NULL, 0);
    KCHECK(take_to(PEER, 30002, &sa, WAIT_MS));
    KCHECK_EQ(sa.flags, F_SYN | F_ACK);
    KCHECK(!sa.ts);
}

KTEST(tcp_timestamps_and_paws_rfc7323)
{
    harness_start(1500);
    tcp_test_clock_start();
    struct conn k = { 0 };
    ts_active_body(ktest_ctx, &k);
    tcp_test_clock_stop();
    conn_drop(&k);
    tap_clear();
    struct sock *l = listener(4);
    KCHECK(l != NULL);
    if (l != NULL) {
        ts_passive_body(ktest_ctx, l);
        sock_close(l);
    }
    abort_leftovers();
    harness_stop();
}

/*
 * K422: each adapter has its own profile. The test link's two networks
 * sit behind two pretend adapters (ip_set_test_adapters): 198.51.100.0/24
 * behind adapter 0, on a network marked Home, and 192.0.2.0/24 behind
 * adapter 1, on a Public one. A Home-only rule opens a port to what comes
 * in on adapter 0 and not on adapter 1, and an app's Home-only list lets
 * it reach a machine behind adapter 0 and not behind adapter 1. The
 * report says each one's; where the adapter can't be known, the
 * strictest (Public) holds. A block rule for Public ends the connection
 * that runs on adapter 1 and leaves the one on adapter 0.
 */
#define K422_HOME_PEER      NET_IPV4(198, 51, 100, 7)   /* behind adapter 0 */
#define K422_PUBLIC_PEER    NET_IPV4(192, 0, 2, 9)      /* behind adapter 1 */
#define K422_PORT           7470

static void k422_networks(struct net_fw_network n[2])
{
    memset(n, 0, 2 * sizeof n[0]);
    static const uint8_t home[6] = { 0x02, 0x00, 0x00, 0x00, 0x04, 0x22 };
    static const uint8_t cafe[6] = { 0x02, 0x00, 0x00, 0x00, 0x04, 0x23 };
    memcpy(n[0].gateway_mac, home, 6);
    memcpy(n[1].gateway_mac, cafe, 6);
    n[0].profile = NET_FW_PROFILE_HOME;
    n[1].profile = NET_FW_PROFILE_PUBLIC;
}

/* A connection this machine starts to `peer`:80 (a system program, so
 * no list of its own), completed by hand. Our address on that side is
 * the one the route gives. */
static bool k422_open_to(struct conn *k, uint32_t peer)
{
    if (sock_create(SOCKET_STREAM, &k->s) < 0)
        return false;
    sock_setopt(k->s, SOCKET_OPT_NONBLOCK, 1);
    if (sock_connect(k->s, peer, 80) != -EINPROGRESS)
        return false;
    struct seen syn;
    if (!take_to(peer, 80, &syn, WAIT_MS) || syn.flags != F_SYN)
        return false;
    k->port = syn.source_port;
    k->our_seq = syn.seq + 1;
    k->peer_seq = 5000000;
    inject_between(peer, syn.source, 80, k->port, k->peer_seq, k->our_seq, F_SYN | F_ACK,
                   65535, NULL, 0, NULL, 0);
    k->peer_seq++;
    struct seen ack;
    return take_to(peer, 80, &ack, WAIT_MS) && ack.flags == F_ACK &&
           k->s->tcp.state == SOCKET_STATE_ESTABLISHED;
}

static void k422_body(struct ktest_context *ktest_ctx, int64_t *ids, struct sock **sockets)
{
    KCHECK_EQ(firewall_profile_on(0), NET_FW_PROFILE_HOME);
    KCHECK_EQ(firewall_profile_on(1), NET_FW_PROFILE_PUBLIC);
    KCHECK_EQ(firewall_profile_on(2), NET_FW_PROFILE_PUBLIC);        /* no network */
    KCHECK_EQ(firewall_profile(), NET_FW_PROFILE_PUBLIC);            /* the strictest */
    struct net_fw_report *r = kzalloc(sizeof *r);
    KCHECK(r != NULL);
    if (r != NULL) {
        firewall_get_report(r);
        KCHECK_EQ(r->version, NET_FW_REPORT_VERSION);
        KCHECK_EQ(r->profile, NET_FW_PROFILE_PUBLIC);
        KCHECK_EQ(r->adapter_count, 2u);
        KCHECK_EQ(r->adapters[0].adapter, 0u);
        KCHECK_EQ(r->adapters[0].profile, NET_FW_PROFILE_HOME);
        KCHECK(strcmp(r->adapters[0].ifname, "test0") == 0);
        KCHECK_EQ(r->adapters[0].network.gateway_mac[5], 0x22);
        KCHECK_EQ(r->adapters[1].adapter, 1u);
        KCHECK_EQ(r->adapters[1].profile, NET_FW_PROFILE_PUBLIC);
        KCHECK_EQ(r->adapters[1].network.gateway_mac[5], 0x23);
        KCHECK_EQ(r->reserved2, 0u);
        kfree(r);
    }

    /* In: a listener on a port open on Home networks only. */
    ids[0] = add_rule_text("allow in tcp 7470 profile home");
    KCHECK(ids[0] > 0);
    struct sock *l;
    KCHECK_EQ(sock_create(SOCKET_STREAM, &l), 0);
    sockets[0] = l;
    sock_setopt(l, SOCKET_OPT_NONBLOCK, 1);
    KCHECK_EQ(sock_bind(l, 0, K422_PORT), 0);
    KCHECK_EQ(sock_listen(l, 4), 0);
    /* Open to some of the network: those behind the Home adapter. */
    KCHECK_EQ(sock_getopt(l, SOCKET_OPT_FIREWALL), NET_FW_CHECK_SOME);
    struct net_fw_status before, after;
    firewall_get_status(&before);
    struct seen synack;
    inject_between(K422_HOME_PEER, TEST_NET_B, 30001, K422_PORT, 1000, 0, F_SYN, 8192, NULL, 0,
                   NULL, 0);
    KCHECK(take_to(K422_HOME_PEER, 30001, &synack, WAIT_MS));
    KCHECK_EQ(synack.flags, F_SYN | F_ACK);
    inject_from(K422_PUBLIC_PEER, 30002, K422_PORT, 2000, 0, F_SYN, 8192, NULL, 0, NULL, 0);
    KCHECK(quiet(30));                          /* dropped: no answer at all */
    firewall_get_status(&after);
    /* At least this SYN: a late segment of an earlier test's connections
     * (the 600-connection test runs just before) may be dropped in the same
     * window too (seen once in the full run of 1 January 2027: 172 for 171).
     * The drop itself is proven by the silence above and the one half-open. */
    KCHECK(after.dropped_tcp >= before.dropped_tcp + 1);
    KCHECK_EQ(l->tcp.half_open_count, 1u);      /* the Home peer's only */

    /* Out: an app whose list allows port 7471 on Home networks only. */
    ids[1] = add_rule_text("allow out tcp 7471 app ktk422 profile home");
    KCHECK(ids[1] > 0);
    firewall_test_app("ktk422");
    struct sock *t;
    KCHECK_EQ(sock_create(SOCKET_STREAM, &t), 0);
    sockets[1] = t;
    sock_setopt(t, SOCKET_OPT_NONBLOCK, 1);
    KCHECK_EQ(sock_connect(t, K422_HOME_PEER, 7471), -EINPROGRESS);
    struct seen syn;
    KCHECK(take_to(K422_HOME_PEER, 7471, &syn, WAIT_MS));
    KCHECK_EQ(syn.flags, F_SYN);
    KCHECK_EQ(sock_create(SOCKET_STREAM, &t), 0);
    sockets[2] = t;
    KCHECK_EQ(sock_connect(t, K422_PUBLIC_PEER, 7471), -EACCES);
    firewall_test_app(NULL);
    /* explain says the same, each in its adapter's profile. */
    struct net_fw_explain e;
    memset(&e, 0, sizeof e);
    e.direction = NET_FW_OUT;
    e.protocol = NET_FW_PROTO_TCP;
    e.port = 7471;
    e.peer = K422_HOME_PEER;
    strlcpy(e.app, "ktk422", sizeof e.app);
    KCHECK_EQ(firewall_explain(&e), 0);
    KCHECK_EQ(e.verdict, NET_FW_VERDICT_ALLOW);
    KCHECK_EQ(e.profile, NET_FW_PROFILE_HOME);
    e.peer = K422_PUBLIC_PEER;
    KCHECK_EQ(firewall_explain(&e), 0);
    KCHECK_EQ(e.verdict, NET_FW_VERDICT_BLOCK);
    KCHECK_EQ(e.profile, NET_FW_PROFILE_PUBLIC);
    tap_clear();

    /* A block rule for Public ends what runs on the Public adapter only. */
    struct conn home = { 0 }, cafe = { 0 };
    KCHECK(k422_open_to(&home, K422_HOME_PEER));
    KCHECK(k422_open_to(&cafe, K422_PUBLIC_PEER));
    sockets[3] = home.s;
    sockets[4] = cafe.s;
    KCHECK_EQ(home.s != NULL ? home.s->fw_adapter : 0xEE, 0);
    KCHECK_EQ(cafe.s != NULL ? cafe.s->fw_adapter : 0xEE, 1);
    ids[2] = add_rule_text("block out tcp 80 profile public");
    KCHECK(ids[2] > 0);
    KCHECK_EQ(cafe.s != NULL ? state_of(cafe.s) : 0, SOCKET_STATE_CLOSED);
    KCHECK_EQ(cafe.s != NULL ? sock_getopt(cafe.s, SOCKET_OPT_ERROR) : 0, EACCES);
    KCHECK_EQ(home.s != NULL ? state_of(home.s) : 0, SOCKET_STATE_ESTABLISHED);
}

KTEST(firewall_each_adapter_is_judged_by_its_own_network)
{
    harness_start(1500);
    ip_set_test_adapters(0, 1);
    struct net_fw_network n[2];
    k422_networks(n);
    KCHECK_EQ(firewall_network_set(&n[0], false), 0);   /* Home, not saved */
    static const uint8_t both[2] = { 0, 1 };
    firewall_test_networks(n, both, 2);
    int64_t ids[3] = { 0, 0, 0 };
    struct sock *sockets[5] = { NULL, NULL, NULL, NULL, NULL };
    k422_body(ktest_ctx, ids, sockets);
    firewall_test_app(NULL);
    for (size_t i = 0; i < 3; i++)
        if (ids[i] > 0)
            firewall_rule_remove((uint32_t)ids[i]);
    abort_leftovers();
    for (size_t i = 0; i < 5; i++)
        if (sockets[i] != NULL)
            sock_close(sockets[i]);
    struct net_fw_network forget = n[0];
    forget.profile = NET_FW_PROFILE_PUBLIC;
    KCHECK_EQ(firewall_network_set(&forget, false), 0);
    firewall_test_network(NULL);
    tap_clear();
    harness_stop();
}

/* ------------------------------------------- TIME_WAIT records (K1059) -- */

/*
 * K1059: an account's program that closes its connections first. Before,
 * each connection's socket stayed for the 60 s of TIME_WAIT - in the
 * table of 512 and charged to the account (SOCKETS_PER_USER, 256): the
 * 257th connect within a minute failed with -ENOBUFS, and so did every
 * other socket call of the account. Now TIME_WAIT is a record and the
 * socket goes at once: 600 connections in a row, as an ordinary account,
 * all succeed, and the account holds nothing afterwards.
 */
#define K1059_UID   4343

#define WAIT_UNTIL_TCP(condition, ms) ({                                     \
    uint64_t wait_end_ = timer_uptime_ms() + (ms);                           \
    while (!(condition) && timer_uptime_ms() < wait_end_)                    \
        thread_sleep_ms(2);                                                  \
    (condition);                                                             \
})

static void k1059_one(struct ktest_context *ktest_ctx, struct sock *l, size_t records_before,
                      size_t i, bool *ok)
{
    *ok = false;
    const struct cred user = { K1059_UID, K1059_UID, 0 };
    struct cred old = cred_set_current(user);
    struct sock *c = NULL;
    int err = sock_create(SOCKET_STREAM, &c);
    if (err == 0) {
        sock_setopt(c, SOCKET_OPT_NONBLOCK, 1);
        err = sock_connect(c, INET_LOOPBACK, l->local_port);
    }
    cred_set_current(old);
    if (c == NULL || (err != 0 && err != -EINPROGRESS)) {
        kprintf("      connection %lu: %s\n", (uint64_t)i, err == 0 ? "?" : "refused");
        if (c != NULL)
            sock_close(c);
        KCHECK_EQ(err, 0);
        return;
    }
    (void)records_before;
    struct sock *a = NULL;
    uint64_t end = timer_uptime_ms() + 2000;
    while (sock_accept(l, &a) != 0 && timer_uptime_ms() < end)
        thread_sleep_ms(1);
    KCHECK(a != NULL);
    /* The client closes first: its side ends in TIME_WAIT (watched
     * through a reference of our own: as a record its socket is CLOSED
     * and gone from the table; before K1059 it stayed in TIME_WAIT). */
    kobject_get(&c->object);
    sock_close(c);
    end = timer_uptime_ms() + 2000;
    while (!a->tcp.fin_received && timer_uptime_ms() < end)
        thread_sleep_ms(1);
    sock_close(a);
    end = timer_uptime_ms() + 2000;
    while (c->tcp.state != SOCKET_STATE_TIME_WAIT && c->tcp.state != SOCKET_STATE_CLOSED &&
           timer_uptime_ms() < end)
        thread_sleep_ms(1);
    bool ended = c->tcp.state == SOCKET_STATE_TIME_WAIT || c->tcp.state == SOCKET_STATE_CLOSED;
    kobject_put(&c->object);
    KCHECK(ended);
    *ok = true;
}

KTEST(tcp_six_hundred_connections_closed_first_by_an_account_all_succeed)
{
    tcp_end_time_wait_for_tests();
    struct sock *l;
    KCHECK_EQ(sock_create(SOCKET_STREAM, &l), 0);   /* (root's: the server side) */
    sock_setopt(l, SOCKET_OPT_NONBLOCK, 1);
    KCHECK_EQ(sock_bind(l, INET_LOOPBACK, 0), 0);
    KCHECK_EQ(sock_listen(l, 8), 0);
    size_t sockets = sock_count();
    size_t records = tcp_time_wait_records();
    size_t done = 0;
    bool ok = true;
    while (done < 600 && ok) {
        k1059_one(ktest_ctx, l, records, done, &ok);
        done += ok;
    }
    KCHECK_EQ(done, 600);
    /* Every one is waiting out TIME_WAIT as a record; no socket of the
     * account is left, nor any buffer charged to it. */
    KCHECK_EQ(tcp_time_wait_records(), records + 600);
    KCHECK(WAIT_UNTIL_TCP(sock_count() == sockets, 2000));
    KCHECK_EQ(sock_user_memory(K1059_UID), 0);
    /* The account can make a socket at once. */
    const struct cred user = { K1059_UID, K1059_UID, 0 };
    struct cred old = cred_set_current(user);
    struct sock *more = NULL;
    KCHECK_EQ(sock_create(SOCKET_STREAM, &more), 0);
    cred_set_current(old);
    if (more != NULL)
        sock_close(more);
    /* netstat still sees them, as TIME_WAIT, for root. */
    struct socket_info *list = kmalloc(sizeof *list * (SOCKETS_MAX + TCP_TIME_WAIT_MAX));
    KCHECK(list != NULL);
    if (list != NULL) {
        size_t n = sock_list_visible(list, SOCKETS_MAX + TCP_TIME_WAIT_MAX), waiting = 0;
        for (size_t i = 0; i < n && i < SOCKETS_MAX + TCP_TIME_WAIT_MAX; i++)
            waiting += list[i].state == SOCKET_STATE_TIME_WAIT &&
                       list[i].remote.port == l->local_port && list[i].uid == K1059_UID;
        KCHECK_EQ(waiting, 600);
        kfree(list);
    }
    sock_close(l);
    tcp_end_time_wait_for_tests();
    KCHECK_EQ(tcp_time_wait_records(), 0);
}

/* A record answers as the socket did (RFC 9293 TIME_WAIT, RFC 1337,
 * RFC 5961), keeps its port from a bind without REUSEADDR, and goes when
 * 2 x MSL is over. */
static void tw_record_body(struct ktest_context *ktest_ctx)
{
    struct conn k = { 0 };
    KCHECK(open_active(&k, 65535, -1, 1460));
    if (k.s == NULL)
        return;
    size_t records = tcp_time_wait_records();
    size_t sockets = sock_count();
    sock_close(k.s);                            /* FIN: the socket is the stack's now */
    k.s = NULL;
    struct seen fin;
    KCHECK(take(&fin, WAIT_MS));
    KCHECK_EQ(fin.flags, F_FIN | F_ACK);
    inject(80, k.port, k.peer_seq, fin.seq + 1, F_ACK | F_FIN, 65535, NULL, 0, NULL, 0);
    struct seen ack;
    KCHECK(take(&ack, WAIT_MS));
    KCHECK_EQ(ack.flags, F_ACK);
    KCHECK_EQ(ack.ack, k.peer_seq + 1);
    /* A record now; the socket is gone. */
    KCHECK_EQ(tcp_time_wait_records(), records + 1);
    KCHECK_EQ(sock_count(), sockets - 1);
    uint32_t rcv_nxt = k.peer_seq + 1, snd_nxt = fin.seq + 1;

    /* The FIN again (our ACK was lost): ACKed again. */
    inject(80, k.port, k.peer_seq, snd_nxt, F_ACK | F_FIN, 65535, NULL, 0, NULL, 0);
    KCHECK(take(&ack, WAIT_MS));
    KCHECK_EQ(ack.flags, F_ACK);
    KCHECK_EQ(ack.ack, rcv_nxt);
    KCHECK_EQ(ack.seq, snd_nxt);
    /* A stray data segment: ACKed. */
    inject(80, k.port, rcv_nxt, snd_nxt, F_ACK, 65535, NULL, 0, "late", 4);
    KCHECK(take(&ack, WAIT_MS));
    KCHECK_EQ(ack.flags, F_ACK);
    KCHECK_EQ(ack.ack, rcv_nxt);
    /* A bare ACK where the connection ended: nothing to say. */
    inject(80, k.port, rcv_nxt, snd_nxt, F_ACK, 65535, NULL, 0, NULL, 0);
    KCHECK(quiet(50));
    /* RFC 1337: an RST exactly at rcv_nxt is ignored - the record stays. */
    inject(80, k.port, rcv_nxt, 0, F_RST, 0, NULL, 0, NULL, 0);
    KCHECK(quiet(50));
    KCHECK_EQ(tcp_time_wait_records(), records + 1);
    /* RFC 5961: one elsewhere in the window gets a challenge ACK. */
    inject(80, k.port, rcv_nxt + 100, 0, F_RST, 0, NULL, 0, NULL, 0);
    KCHECK(take(&ack, WAIT_MS));
    KCHECK_EQ(ack.flags, F_ACK);
    KCHECK_EQ(ack.ack, rcv_nxt);
    /* An old SYN (not beyond rcv_nxt): a challenge ACK, no reset, kept. */
    inject(80, k.port, rcv_nxt - 1000, 0, F_SYN, 65535, NULL, 0, NULL, 0);
    KCHECK(take(&ack, WAIT_MS));
    KCHECK_EQ(ack.flags, F_ACK);
    KCHECK_EQ(ack.ack, rcv_nxt);
    KCHECK_EQ(tcp_time_wait_records(), records + 1);
    /* Its port is not free for a bind without REUSEADDR; with it, it is. */
    struct sock *b;
    KCHECK_EQ(sock_create(SOCKET_STREAM, &b), 0);
    KCHECK_EQ(sock_bind(b, 0, k.port), -EADDRINUSE);
    sock_close(b);
    KCHECK_EQ(sock_create(SOCKET_STREAM, &b), 0);
    sock_setopt(b, SOCKET_OPT_REUSEADDR, 1);
    KCHECK_EQ(sock_bind(b, 0, k.port), 0);
    sock_close(b);
    /* 2 x MSL later (the test clock), it is gone. */
    tcp_test_clock_advance(2ull * tcp_msl_ms + 1);
    KCHECK_EQ(tcp_time_wait_records(), records);
    /* Nobody answers for it now (the firewall keeps the closed port). */
    inject(80, k.port, rcv_nxt, snd_nxt, F_ACK, 65535, NULL, 0, "x", 1);
    KCHECK(quiet(50));
}

KTEST(tcp_time_wait_record_answers_as_the_socket_did)
{
    harness_start(1500);
    tcp_test_clock_start();
    tw_record_body(ktest_ctx);
    tcp_test_clock_stop();
    abort_leftovers();
    harness_stop();
}

/*
 * K1060: a SYN for the four numbers of a connection in TIME_WAIT. Before,
 * every one got a challenge ACK, and the client's reset that answers it
 * was ignored (RFC 1337): the client could not use its port again for
 * 60 s. Now a SYN beyond the old sequence numbers (or, with timestamps,
 * with a newer TSval) ends TIME_WAIT and reaches the listener, whose new
 * connection starts beyond the old one's numbers; an old SYN is still
 * challenged (RFC 5961). For a record, and for a socket its program still
 * holds.
 */
/* Server side: `from`:`port` connects to l (18080), is accepted, and the
 * server closes first (or only shuts its side, `keep`); the peer's FIN
 * puts our side into TIME_WAIT. With `ts`, both sides use timestamps,
 * the peer's TSvals from `*tsval` on. Our last sequence number in *snd. */
static void server_closes_first(struct ktest_context *ktest_ctx, struct sock *l,
                                uint16_t port, uint32_t isn, bool keep, bool ts,
                                uint32_t *tsval, uint32_t *snd, struct sock **held)
{
    if (held != NULL)
        *held = NULL;
    thread_sleep_ms(5);
    tap_clear();                                /* (what the last one left) */
    uint8_t options[20] = { 2, 4, 0x05, 0xB4, 1, 3, 3, 7 };
    size_t olen = 8;
    if (ts) {
        ts_option(options + 8, (*tsval)++, 0);
        olen = 20;
    }
    inject(port, 18080, isn, 0, F_SYN, 8192, options, olen, NULL, 0);
    struct seen synack;
    KCHECK(take(&synack, WAIT_MS));
    KCHECK_EQ(synack.flags, F_SYN | F_ACK);
    KCHECK_EQ(synack.ack, isn + 1);
    KCHECK_EQ(synack.ts, ts);
    uint8_t t[12];
    ts_option(t, (*tsval)++, synack.tsval);
    inject(port, 18080, isn + 1, synack.seq + 1, F_ACK, 8192, ts ? t : NULL, ts ? 12 : 0,
           NULL, 0);
    struct sock *a = NULL;
    uint64_t end = timer_uptime_ms() + 1000;
    while (sock_accept(l, &a) != 0 && timer_uptime_ms() < end)
        thread_sleep_ms(1);
    KCHECK(a != NULL);
    if (keep)
        KCHECK_EQ(sock_shutdown(a, SOCKET_SHUT_WRITE), 0);
    else
        sock_close(a);
    struct seen fin;
    do                                          /* (the accept's window update first) */
        KCHECK(take(&fin, WAIT_MS));
    while (fin.flags == F_ACK);
    KCHECK_EQ(fin.flags, F_FIN | F_ACK);
    ts_option(t, (*tsval)++, fin.tsval);
    inject(port, 18080, isn + 1, fin.seq + 1, F_ACK | F_FIN, 8192, ts ? t : NULL, ts ? 12 : 0,
           NULL, 0);
    struct seen ack;
    KCHECK(take(&ack, WAIT_MS));
    KCHECK_EQ(ack.flags, F_ACK);
    KCHECK_EQ(ack.ack, isn + 2);
    *snd = fin.seq + 1;
    if (keep) {
        *held = a;                              /* (the caller closes it) */
        KCHECK_EQ(a->tcp.state, SOCKET_STATE_TIME_WAIT);
    }
}

/* A new SYN reaches the listener: SYN-ACK beyond the old numbers, then
 * the connection is accepted. */
static void reuse_reaches_listener(struct ktest_context *ktest_ctx, struct sock *l,
                                   uint16_t port, uint32_t isn, uint32_t old_snd, bool ts,
                                   uint32_t *tsval)
{
    uint8_t options[20] = { 2, 4, 0x05, 0xB4, 1, 3, 3, 7 };
    if (ts)
        ts_option(options + 8, (*tsval)++, 0);
    inject(port, 18080, isn, 0, F_SYN, 8192, options, ts ? 20 : 8, NULL, 0);
    struct seen synack;
    KCHECK(take(&synack, WAIT_MS));
    KCHECK_EQ(synack.flags, F_SYN | F_ACK);
    KCHECK_EQ(synack.ack, isn + 1);
    KCHECK(SEQ_GEQ(synack.seq, old_snd + 65537));   /* beyond the old ones */
    uint8_t t[12];
    ts_option(t, (*tsval)++, synack.tsval);
    inject(port, 18080, isn + 1, synack.seq + 1, F_ACK, 8192, ts ? t : NULL, ts ? 12 : 0,
           NULL, 0);
    struct sock *a = NULL;
    uint64_t end = timer_uptime_ms() + 1000;
    while (sock_accept(l, &a) != 0 && timer_uptime_ms() < end)
        thread_sleep_ms(1);
    KCHECK(a != NULL);
    if (a != NULL) {
        KCHECK_EQ(a->tcp.state, SOCKET_STATE_ESTABLISHED);
        KCHECK_EQ(a->remote_port, port);
        conn_drop(&(struct conn){ .s = a });
    }
    thread_sleep_ms(5);
    tap_clear();                                /* its window update and reset */
}

static void tw_reuse_body(struct ktest_context *ktest_ctx, struct sock *l)
{
    struct tcp_stats before, after;
    tcp_get_stats(&before);
    uint32_t tsval = 0, snd = 0;
    struct seen ack;

    /* 1. A record (the server's program closed first). */
    size_t records = tcp_time_wait_records();
    server_closes_first(ktest_ctx, l, 5101, 50000, false, false, &tsval, &snd, NULL);
    KCHECK_EQ(tcp_time_wait_records(), records + 1);
    /* An old SYN: challenged, never answered with a SYN-ACK. */
    inject(5101, 18080, 50001, 0, F_SYN, 8192, NULL, 0, NULL, 0);
    KCHECK(take(&ack, WAIT_MS));
    KCHECK_EQ(ack.flags, F_ACK);
    KCHECK_EQ(ack.ack, 50002);
    KCHECK_EQ(tcp_time_wait_records(), records + 1);
    /* A newer one (sequence beyond rcv_nxt): a new connection. */
    reuse_reaches_listener(ktest_ctx, l, 5101, 50002 + 100000, snd, false, &tsval);
    KCHECK_EQ(tcp_time_wait_records(), records);

    /* 2. A socket still held by its program (it only shut its side). */
    struct sock *held = NULL;
    server_closes_first(ktest_ctx, l, 5102, 60000, true, false, &tsval, &snd, &held);
    KCHECK(held != NULL);
    reuse_reaches_listener(ktest_ctx, l, 5102, 60002 + 5000, snd, false, &tsval);
    if (held != NULL) {
        KCHECK_EQ(held->tcp.state, SOCKET_STATE_CLOSED);    /* its TIME_WAIT ended */
        sock_close(held);
    }

    /* 3. Timestamps on both sides: a SYN with a LOWER sequence number but
     * a newer TSval is new too (RFC 6191); one with an older TSval is
     * an old duplicate (PAWS) and challenged. */
    tsval = 1000;
    records = tcp_time_wait_records();
    server_closes_first(ktest_ctx, l, 5103, 70000, false, true, &tsval, &snd, NULL);
    KCHECK_EQ(tcp_time_wait_records(), records + 1);
    uint8_t old_ts[20] = { 2, 4, 0x05, 0xB4, 1, 3, 3, 7 };
    ts_option(old_ts + 8, 10, 0);               /* older than TS.Recent */
    inject(5103, 18080, 70002 + 100000, 0, F_SYN, 8192, old_ts, 20, NULL, 0);
    KCHECK(take(&ack, WAIT_MS));
    KCHECK_EQ(ack.flags, F_ACK);                /* challenged (PAWS), not new */
    KCHECK_EQ(tcp_time_wait_records(), records + 1);
    reuse_reaches_listener(ktest_ctx, l, 5103, 70000 - 50000, snd, true, &tsval);
    KCHECK_EQ(tcp_time_wait_records(), records);

    tcp_get_stats(&after);
    KCHECK_EQ(after.time_wait_reopened, before.time_wait_reopened + 3);
}

KTEST(tcp_a_newer_syn_ends_time_wait_and_reaches_the_listener)
{
    harness_start(1500);
    struct sock *l = listener(8);
    KCHECK(l != NULL);
    if (l != NULL) {
        tw_reuse_body(ktest_ctx, l);
        sock_close(l);
    }
    abort_leftovers();
    harness_stop();
}

/*
 * K1060, fresh review: a SYN that passes the sequence (or TSval) test
 * still ends TIME_WAIT only when a listener takes it and the firewall
 * lets it through. The sequence test alone holds for half the sequence
 * space, so before, a blind spoofed SYN ended a client's TIME_WAIT (an
 * ephemeral port nobody listens on) one time in two, and a SYN the
 * firewall then dropped had already ended it. And with timestamps on
 * both sides an equal TSval is not newer (RFC 6191), whatever the
 * sequence number.
 */
/* (Each case a function of its own: a failed check ends only its case.) */
static void tw_kept_client(struct ktest_context *ktest_ctx)
{
    struct seen ack;

    /* 1. A client's record (it closed first; nobody listens on its port):
     * a newer SYN is challenged, the record stays. */
    struct conn k = { 0 };
    KCHECK(open_active(&k, 65535, -1, 1460));
    if (k.s != NULL) {
        size_t records = tcp_time_wait_records();
        sock_close(k.s);
        k.s = NULL;
        struct seen fin;
        KCHECK(take(&fin, WAIT_MS));
        KCHECK_EQ(fin.flags, F_FIN | F_ACK);
        inject(80, k.port, k.peer_seq, fin.seq + 1, F_ACK | F_FIN, 65535, NULL, 0, NULL, 0);
        KCHECK(take(&ack, WAIT_MS));
        KCHECK_EQ(tcp_time_wait_records(), records + 1);
        uint32_t rcv_nxt = k.peer_seq + 1;
        inject(80, k.port, rcv_nxt + 100000, 0, F_SYN, 8192, NULL, 0, NULL, 0);
        KCHECK(take(&ack, WAIT_MS));
        KCHECK_EQ(ack.flags, F_ACK);                /* challenged, not reset */
        KCHECK_EQ(ack.ack, rcv_nxt);
        KCHECK_EQ(tcp_time_wait_records(), records + 1);
    }
}

static void tw_kept_firewall(struct ktest_context *ktest_ctx, struct sock *l)
{
    /* 2. A server's record and a socket still held, the listener there,
     * but the firewall no longer lets new connections in on its port: a
     * newer SYN is dropped, and TIME_WAIT stays. */
    uint32_t tsval = 0, snd = 0;
    size_t records = tcp_time_wait_records();
    server_closes_first(ktest_ctx, l, 5301, 80000, false, false, &tsval, &snd, NULL);
    KCHECK_EQ(tcp_time_wait_records(), records + 1);
    struct sock *held = NULL;
    server_closes_first(ktest_ctx, l, 5302, 81000, true, false, &tsval, &snd, &held);
    KCHECK(held != NULL);
    firewall_remove_temporary(FIREWALL_TCP, 18080, 18080);
    inject(5301, 18080, 80002 + 100000, 0, F_SYN, 8192, NULL, 0, NULL, 0);
    inject(5302, 18080, 81002 + 100000, 0, F_SYN, 8192, NULL, 0, NULL, 0);
    bool silent = quiet(50);
    size_t kept = tcp_time_wait_records();
    uint32_t state = held != NULL ? held->tcp.state : SOCKET_STATE_CLOSED;
    firewall_allow_temporary(FIREWALL_TCP, 18080, 18080);
    fwguard_test_reset();                       /* (the drops counted as probes) */
    if (held != NULL)
        sock_close(held);
    KCHECK(silent);                             /* dropped without a word */
    KCHECK_EQ(kept, records + 1);
    KCHECK_EQ(state, SOCKET_STATE_TIME_WAIT);
}

static void tw_kept_same_tsval(struct ktest_context *ktest_ctx, struct sock *l)
{
    uint32_t tsval = 0, snd = 0;
    struct seen ack;
    size_t records;

    /* 3. Timestamps on both sides: a SYN beyond rcv_nxt but with the
     * same TSval as the last one is not provably new - challenged. */
    records = tcp_time_wait_records();
    server_closes_first(ktest_ctx, l, 5303, 82000, false, true, &tsval, &snd, NULL);
    KCHECK_EQ(tcp_time_wait_records(), records + 1);
    uint8_t same_ts[20] = { 2, 4, 0x05, 0xB4, 1, 3, 3, 7 };
    ts_option(same_ts + 8, tsval - 1, 0);       /* = TS.Recent */
    inject(5303, 18080, 82002 + 100000, 0, F_SYN, 8192, same_ts, 20, NULL, 0);
    KCHECK(take(&ack, WAIT_MS));
    KCHECK_EQ(ack.flags, F_ACK);
    KCHECK_EQ(tcp_time_wait_records(), records + 1);
}

static void tw_kept_body(struct ktest_context *ktest_ctx, struct sock *l)
{
    struct tcp_stats before, after;
    tcp_get_stats(&before);
    tw_kept_client(ktest_ctx);
    tw_kept_firewall(ktest_ctx, l);
    tw_kept_same_tsval(ktest_ctx, l);
    tcp_get_stats(&after);
    KCHECK_EQ(after.time_wait_reopened, before.time_wait_reopened);
}

KTEST(tcp_time_wait_stays_without_a_listener_or_past_the_firewall)
{
    harness_start(1500);
    struct sock *l = listener(8);
    KCHECK(l != NULL);
    if (l != NULL) {
        tw_kept_body(ktest_ctx, l);
        sock_close(l);
    }
    abort_leftovers();
    harness_stop();
}

/*
 * Fresh review r2 of K1060: a listener made by an agent's program judges
 * each SYN by the agent's grants (K1071) - but that check ran in
 * listen_input, after tcp_input had already ended TIME_WAIT for a newer
 * SYN. So a peer the grants no longer cover (or a spoofed source) ended
 * the old connection's TIME_WAIT and then got no answer. Now the agent's
 * refusal comes first: no SYN-ACK, and TIME_WAIT stays - a record's and a
 * socket's still held by its program.
 */
static void tw_kept_agent_body(struct ktest_context *ktest_ctx, struct sock *l)
{
    struct tcp_stats before, after;
    tcp_get_stats(&before);
    uint32_t tsval = 0, snd = 0;
    size_t records = tcp_time_wait_records();
    server_closes_first(ktest_ctx, l, 5401, 90000, false, false, &tsval, &snd, NULL);
    KCHECK_EQ(tcp_time_wait_records(), records + 1);
    struct sock *held = NULL;
    server_closes_first(ktest_ctx, l, 5402, 91000, true, false, &tsval, &snd, &held);
    KCHECK(held != NULL);
    /* The listener as an agent's whose grants cover nobody: an agent
     * number no agent has (agent_net_incoming_ok fails closed for it).
     * Set under inet_lock, where the SYN path reads it. */
    uint64_t flags = spin_lock_irqsave(&inet_lock);
    l->agent = 0x7FFFFFF0u;
    spin_unlock_irqrestore(&inet_lock, flags);
    inject(5401, 18080, 90002 + 100000, 0, F_SYN, 8192, NULL, 0, NULL, 0);
    inject(5402, 18080, 91002 + 100000, 0, F_SYN, 8192, NULL, 0, NULL, 0);
    bool silent = quiet(50);
    size_t kept = tcp_time_wait_records();
    uint32_t state = held != NULL ? held->tcp.state : SOCKET_STATE_CLOSED;
    flags = spin_lock_irqsave(&inet_lock);
    l->agent = 0;
    spin_unlock_irqrestore(&inet_lock, flags);
    tcp_get_stats(&after);
    if (held != NULL)
        sock_close(held);
    KCHECK(silent);                             /* no SYN-ACK, no reset */
    KCHECK_EQ(kept, records + 1);               /* the record stays */
    KCHECK_EQ(state, SOCKET_STATE_TIME_WAIT);   /* the held socket's too */
    KCHECK_EQ(after.agent_syn_refused, before.agent_syn_refused + 2);
    KCHECK_EQ(after.time_wait_reopened, before.time_wait_reopened);
}

KTEST(tcp_time_wait_stays_when_the_listeners_agent_refuses_the_syn)
{
    harness_start(1500);
    struct sock *l = listener(8);
    KCHECK(l != NULL);
    if (l != NULL) {
        tw_kept_agent_body(ktest_ctx, l);
        sock_close(l);
    }
    abort_leftovers();
    harness_stop();
}

/*
 * K1061: one account can't take all the sockets' memory. As uid 4244,
 * connections with the biggest buffers (512 KiB each) until refused: the
 * account stops at its share, half the system's; another account and
 * root still connect. Before, the account took all 32 MiB and every
 * connect in the system failed.
 */
#define K1061_UID   4244

static int k1061_connect(uint32_t uid, struct sock **out)
{
    const struct cred who = { uid, uid, 0 };
    struct cred old = cred_set_current(who);
    struct sock *s = NULL;
    int err = sock_create(SOCKET_STREAM, &s);
    if (err == 0) {
        sock_setopt(s, SOCKET_OPT_NONBLOCK, 1);
        sock_setopt(s, SOCKET_OPT_SEND_BUFFER, SOCKET_BUFFER_MAX);
        sock_setopt(s, SOCKET_OPT_RECV_BUFFER, SOCKET_BUFFER_MAX);
        err = sock_connect(s, PEER, 80);
        if (err == -EINPROGRESS)
            err = 0;
    }
    cred_set_current(old);
    if (err != 0 && s != NULL) {
        sock_close(s);
        s = NULL;
    }
    *out = s;
    return err;
}

KTEST(tcp_one_account_gets_only_its_share_of_socket_memory)
{
    harness_start(1500);
    enum { MOST = SOCKET_MEMORY_MAX / (2 * SOCKET_BUFFER_MAX) + 2 };
    static struct sock *mine[MOST];
    uint64_t refusals = sock_refusals();
    size_t n = 0;
    int err = 0;
    while (n < MOST && (err = k1061_connect(K1061_UID, &mine[n])) == 0)
        n++;
    uint32_t used = sock_user_memory(K1061_UID);
    struct sock *other = NULL, *root = NULL;
    int other_err = k1061_connect(K1061_UID + 1, &other);
    int root_err = k1061_connect(UID_ROOT, &root);
    for (size_t i = 0; i < n; i++)              /* first: a failed check must not leak them */
        conn_drop(&(struct conn){ .s = mine[i] });
    conn_drop(&(struct conn){ .s = other });
    conn_drop(&(struct conn){ .s = root });
    KCHECK_EQ(err, -ENOBUFS);
    KCHECK(n < MOST);
    KCHECK(used <= SOCKET_MEMORY_PER_USER);
    KCHECK(used + 2 * SOCKET_BUFFER_MAX > SOCKET_MEMORY_PER_USER);   /* it got its share */
    KCHECK_EQ(other_err, 0);
    KCHECK_EQ(root_err, 0);
    KCHECK(sock_refusals() > refusals);         /* and the log said which rule */
    KCHECK_EQ(sock_user_memory(K1061_UID), 0);  /* all given back */
    tap_clear();
    harness_stop();
}

/*
 * K1061, fresh review: root's reserve holds on the accept path too. Two
 * accounts take every byte the accounts may have (16 + 12 MiB, up to
 * root's 4 MiB); a third account's listener then gets a connection from
 * the network. Before, its child's buffers were made from the reserve
 * and the accept added them to the accounts' total without the reserve
 * check; the total then passed MAX - RESERVE, the 32-bit subtraction
 * wrapped, and every account's later charge passed - a fourth account
 * took the reserve and root's connect failed. Now the child is refused
 * at the handshake's end, the fourth account is refused, root connects.
 */
static void k1061_reserve_body(struct ktest_context *ktest_ctx)
{
    enum { MOST = SOCKET_MEMORY_MAX / (2 * SOCKET_BUFFER_MAX) + 2 };
    static struct sock *taken[2 * MOST];
    size_t n = 0;
    for (uint32_t uid = K1061_UID; uid <= K1061_UID + 1; uid++)
        while (n < 2 * MOST && k1061_connect(uid, &taken[n]) == 0)
            n++;
    uint32_t accounts = sock_user_memory(K1061_UID) + sock_user_memory(K1061_UID + 1);
    /* (The setting the test relies on: the accounts at the reserve's edge.) */
    KCHECK_EQ(accounts, SOCKET_MEMORY_MAX - SOCKET_MEMORY_ROOT_RESERVE);

    /* A third account's listener, and a connection from the network. */
    const struct cred third = { K1061_UID + 2, K1061_UID + 2, 0 };
    struct cred old = cred_set_current(third);
    struct sock *l = listener(4);
    struct sock *child = NULL;
    if (l != NULL) {
        struct seen synack;
        if (connect_from(PEER, 5201, 90000, &synack, NULL, 0)) {
            uint64_t end = timer_uptime_ms() + 200;
            while (sock_accept(l, &child) != 0 && timer_uptime_ms() < end)
                thread_sleep_ms(1);
        }
    }
    cred_set_current(old);
    KCHECK(l != NULL);
    uint32_t third_memory = sock_user_memory(K1061_UID + 2);

    /* A fourth account, as much as it is let have; then root. */
    static struct sock *fourth[MOST];
    size_t fourths = 0;
    int fourth_err = 0;
    while (fourths < MOST && (fourth_err = k1061_connect(K1061_UID + 3, &fourth[fourths])) == 0)
        fourths++;
    uint32_t fourth_memory = sock_user_memory(K1061_UID + 3);
    struct sock *root = NULL;
    int root_err = k1061_connect(UID_ROOT, &root);

    for (size_t i = 0; i < n; i++)              /* first: a failed check must not leak them */
        conn_drop(&(struct conn){ .s = taken[i] });
    conn_drop(&(struct conn){ .s = child });
    for (size_t i = 0; i < fourths; i++)
        conn_drop(&(struct conn){ .s = fourth[i] });
    conn_drop(&(struct conn){ .s = root });
    if (l != NULL)
        sock_close(l);

    KCHECK_EQ(root_err, 0);                     /* (first: the harm the reserve prevents) */
    KCHECK_EQ(fourth_err, -ENOBUFS);
    KCHECK_EQ(fourths, 0);
    KCHECK_EQ(fourth_memory, 0);
    KCHECK(child == NULL);                      /* its buffers would cut into the reserve */
    KCHECK_EQ(third_memory, 0);
    for (uint32_t uid = K1061_UID; uid <= K1061_UID + 3; uid++)
        KCHECK_EQ(sock_user_memory(uid), 0);    /* all given back */
}

KTEST(tcp_root_reserve_holds_when_a_listener_accepts)
{
    harness_start(1500);
    k1061_reserve_body(ktest_ctx);
    abort_leftovers();
    tap_clear();
    harness_stop();
}

/* ------------------------------------------ counters lose nothing (K1071) -- */

#define COUNTER_THREADS 4
#define COUNTER_RUN_MS  150

static volatile bool counters_stop;
static uint64_t counter_bumps[COUNTER_THREADS];     /* each thread's own count */

static int bump_main(void *argument)
{
    uint64_t *mine = argument, n = 0;
    while (!__atomic_load_n(&counters_stop, __ATOMIC_ACQUIRE)) {
        tcp_stats.paws_dropped++;
        __asm__ volatile("" ::: "memory");      /* one bump per pass, not folded */
        n++;
    }
    *mine = n;
    return 0;
}

/*
 * K1071 (audit 11, net-correctness 8): the TCP counters were bumped with a
 * plain ++ under inet_lock in some places and an atomic add without it in
 * others, so concurrent bumps were lost. They are _Atomic now: four
 * threads bumping one counter for 150 ms (run side by side by the idle
 * processors' work stealing with TEST_SMP=4) lose nothing - the counter
 * rose by exactly what they counted. (paws_dropped: a counter no other
 * path bumps while this runs - no timestamped peer is talking.)
 */
KTEST(tcp_counters_lose_no_bumps_between_processors)
{
    _Static_assert(__builtin_types_compatible_p(__typeof__(tcp_stats.segments_out),
                                                _Atomic uint64_t),
                   "the TCP counters must stay atomic");
    uint64_t before = tcp_stats.paws_dropped;
    counters_stop = false;
    struct thread *t[COUNTER_THREADS];
    for (int i = 0; i < COUNTER_THREADS; i++) {
        counter_bumps[i] = 0;
        t[i] = thread_create("counter bumps", bump_main, &counter_bumps[i]);
    }
    thread_sleep_ms(COUNTER_RUN_MS);
    __atomic_store_n(&counters_stop, true, __ATOMIC_RELEASE);
    uint64_t made = 0;
    for (int i = 0; i < COUNTER_THREADS; i++) {
        KCHECK(t[i] != NULL);
        if (t[i] != NULL)
            thread_join(t[i]);
        made += counter_bumps[i];
    }
    KCHECK(made > 0);
    KCHECK_EQ(tcp_stats.paws_dropped - before, made);
    tcp_stats.paws_dropped = before;           /* as it was, for `net` */
}

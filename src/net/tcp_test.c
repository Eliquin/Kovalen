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
        bool ours = s->remote_address == PEER || s->remote_address == ME;
        if (s->type != SOCKET_STREAM || !ours || s->tcp.state == SOCKET_STATE_CLOSED)
            continue;
        kobject_get(&s->object);
        tcp_enter_closed(s, -ECONNABORTED);
        kobject_put(&s->object);
    }
    spin_unlock_irqrestore(&inet_lock, flags);
}

/* The ports the tests' listeners use, and the closed port 9: the pretend
 * peer is "the network" for the firewall (firewall.h), so they must be
 * allowed - temporarily, never saved. */
static const uint16_t open_ports[] = { 9, 7070, 18080 };

static void harness_start(uint32_t mtu)
{
    abort_leftovers();
    tap_clear();
    tcp_reset_rate_limits();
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

/* The peer sends a segment. `options` (a multiple of 4 bytes) may be NULL. */
static void inject(uint16_t source_port, uint16_t destination_port, uint32_t seq, uint32_t ack,
                   uint8_t flags, uint16_t window, const uint8_t *options, size_t options_length,
                   const void *data, size_t length)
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
    put_be32(p + 12, PEER);
    put_be32(p + 16, ME);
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
    put_be16(t + 16, inet_checksum(PEER, ME, IP_PROTO_TCP, t, header + length));
    ip_input_packet(p, total);
    kfree(p);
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

static bool open_active(struct conn *k, uint16_t window, int wscale, uint16_t mss)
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
    k->peer_seq = 1000000;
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
    struct seen later;
    while (take(&later, 50))
        ack = later;                            /* the last one counts */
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
        tcp_input(PEER, ME, packet, length);
        if (i % 1000 == 0)
            tap_clear();
    }
    tap_clear();
    conn_drop(&k);
    harness_stop();
}

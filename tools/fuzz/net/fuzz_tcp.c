/*
 * fuzz_tcp.c - TCP's state machine, driven by a peer that sends whatever
 * segments it likes while our programs accept, send, read and close
 * (tools/fuzz/net).
 *
 * Random bytes would almost never guess our sequence numbers, so the
 * harness watches what the stack transmits and can make a segment's
 * numbers relative to what has been said so far: that is how the fuzzer
 * gets through the handshake into ESTABLISHED, FIN_WAIT, TIME_WAIT and
 * the rest. Absolute numbers are still possible, for the checks against
 * segments outside the window.
 *
 * The input is a list of records, each starting with an operation byte;
 * its low 3 bits say what:
 *
 *   0 segment   flags(1) mode(1) seq(4) ack(4) window(2) options-length(1)
 *               options data-length(2) data
 *               mode bit 0: seq is added to the next number the peer
 *                           should send (0 = exactly in order)
 *                    bit 1: ack is added to the next number we send
 *                    bit 2: an RFC 7323 timestamp option follows the
 *                           options: tsval(4) tsecr(4) come next in the
 *                           record (after the options, before the data
 *                           length), added as NOP NOP 8 10 (K401)
 *                    bit 3: with bit 2, tsval is added to the peer's
 *                           clock (one past its last TSval) and tsecr
 *                           to the last TSval we sent it - so PAWS and
 *                           the RTT from TSecr see near-real values
 *                    bits 4-5: which of four peer ports it comes from
 *                    bit 6: from port 8003 to our connecting socket,
 *                           not to port 80
 *   1 accept    a connection from the listener's queue
 *   2 send      slot(1) length(2) bytes: a program writes
 *   3 recv      slot(1): a program reads
 *   4 close     slot(1): bit 7 = shutdown(write) only
 *   5 time      ms/10 (2): the clock moves on, timers run
 *   6 connect   an active open to 10.0.2.2 port 8003
 *   7 option    slot(1) option(1) value(4): setopt
 *
 * After each input everything is closed and the clock moves on ten
 * minutes, so connections don't carry over (except as ports in
 * TIME_WAIT, which the stack itself must cope with).
 */
#include <string.h>
#include "fuzz_net.h"
#include "net/net.h"
#include "net/inet.h"
#include "drivers/net/netdev.h"
#include "abi/socket.h"
#include "lib/errno.h"

const char *fuzz_target_name = "tcp";

#define SLOTS 6

static struct sock *listener;
static struct sock *slots[SLOTS];
#define ACTIVE 4                        /* the connect()'s index below       */
#define CONNECT_PORT 8003
static uint32_t our_next[5];            /* per peer port: what we send next */
static uint32_t peer_next[5];           /* what the peer should send next   */
static uint32_t our_ts[5];              /* K401: the last TSval we sent      */
static uint32_t peer_ts[5];             /* the peer's next TSval (bit 3)     */
static uint16_t active_port;            /* our side of the connecting socket */

static int peer_index(uint16_t port)
{
    return port >= 40000 && port < 40004 ? port - 40000 : -1;
}

/* Every frame the stack sends: remember how far our sequence numbers
 * have got, per peer port (and the port a connect() went out from). */
static void on_transmit(const uint8_t *frame, size_t length)
{
    if (length < ETH_HEADER + 40 || be16(frame + 12) != ETHERTYPE_IPV4)
        return;
    const uint8_t *ip = frame + ETH_HEADER;
    size_t header = (size_t)(ip[0] & 0xF) * 4;
    size_t total = be16(ip + 2);
    if (ip[9] != IP_PROTO_TCP || total > length - ETH_HEADER || total < header + 20)
        return;
    const uint8_t *tcp = ip + header;
    size_t offset = (size_t)(tcp[12] >> 4) * 4;
    if (offset < 20 || offset > total - header)
        return;
    uint16_t to = be16(tcp + 2);
    uint8_t flags = tcp[13];
    int p = peer_index(to);
    if (to == CONNECT_PORT) {
        if ((flags & 0x12) == 0x02)
            active_port = be16(tcp);    /* our SYN: the port it went from */
        if (be16(tcp) != active_port)
            return;
        p = ACTIVE;
    }
    if (p < 0)
        return;
    /* Our timestamp option, if any (the options were written by us,
     * but are walked as carefully as anyone's). */
    for (size_t i = 20; i < offset;) {
        uint8_t kind = tcp[i];
        if (kind == 0)
            break;
        if (kind == 1) {
            i++;
            continue;
        }
        if (i + 1 >= offset || tcp[i + 1] < 2 || i + tcp[i + 1] > offset)
            break;
        if (kind == 8 && tcp[i + 1] == 10)
            our_ts[p] = be32(tcp + i + 2);
        i += tcp[i + 1];
    }
    uint32_t end = be32(tcp + 4) + (uint32_t)(total - header - offset) +
                   ((flags & 0x02) ? 1 : 0) + ((flags & 0x01) ? 1 : 0);
    if ((int32_t)(end - our_next[p]) > 0 || our_next[p] == 0)
        our_next[p] = end;
}

static void set_up(void)
{
    if (listener)
        return;
    fuzz_stack_up();
    fuzz_on_transmit = on_transmit;
    /* A backlog of 3 for 4 peer ports: the fourth SYN finds no room and
     * gets a SYN cookie, whose ACK the fuzzer can then send (K33). */
    if (sock_create(SOCKET_STREAM, &listener) != 0 ||
        sock_bind(listener, 0, FUZZ_TCP_PORT) != 0 || sock_listen(listener, 3) != 0)
        __builtin_trap();
    listener->nonblock = true;
}

static int free_slot(void)
{
    for (int i = 0; i < SLOTS; i++)
        if (slots[i] == NULL)
            return i;
    return -1;
}

static void segment(struct fuzz_input *in)
{
    uint8_t flags = fuzz_u8(in), mode = fuzz_u8(in);
    uint32_t seq = fuzz_u32(in), ack = fuzz_u32(in);
    uint16_t window = fuzz_u16(in);
    uint8_t tcp[20 + 40 + 1460];
    size_t options = fuzz_u8(in) & 0x3F;
    if (options > 40)
        options = 40;
    options = (options + 3) & ~(size_t)3;
    memset(tcp + 20, 1, options);       /* NOPs past what the input gives */
    fuzz_bytes(in, tcp + 20, options);
    uint32_t tsval = 0, tsecr = 0;
    bool ts = (mode & 0x04) != 0;
    if (ts) {
        tsval = fuzz_u32(in);
        tsecr = fuzz_u32(in);
    }
    size_t data = fuzz_u16(in) % 1461;
    data = fuzz_bytes(in, tcp + 20 + options, data);

    int p = (mode >> 4) & 3;
    uint16_t from = (uint16_t)(40000 + p), to = FUZZ_TCP_PORT;
    if (mode & 0x40) {
        if (active_port == 0)
            return;
        to = active_port;
        from = CONNECT_PORT;
        p = ACTIVE;
    }
    if (mode & 1)
        seq += peer_next[p];
    if (mode & 2)
        ack += our_next[p];
    /* K401: the timestamp option after the input's options, if it fits
     * (the data moves along to make room). */
    if (ts && options + 12 <= 40) {
        if (mode & 0x08) {
            tsval += peer_ts[p];
            tsecr += our_ts[p];
        }
        memmove(tcp + 20 + options + 12, tcp + 20 + options, data);
        uint8_t *o = tcp + 20 + options;
        o[0] = 1;
        o[1] = 1;
        o[2] = 8;
        o[3] = 10;
        put_be32(o + 4, tsval);
        put_be32(o + 8, tsecr);
        options += 12;
        peer_ts[p] = tsval + 1;
    }
    put_be16(tcp, from);
    put_be16(tcp + 2, to);
    put_be32(tcp + 4, seq);
    put_be32(tcp + 8, ack);
    tcp[12] = (uint8_t)(((20 + options) / 4) << 4);
    tcp[13] = flags;
    put_be16(tcp + 14, window);
    put_be16(tcp + 18, 0);
    if (flags & 0x02)
        our_next[p] = 0;                /* a new connection: learn afresh */
    peer_next[p] = seq + (uint32_t)data + ((flags & 0x02) ? 1 : 0) + ((flags & 0x01) ? 1 : 0);
    uint8_t frame[ETH_FRAME_MAX];
    size_t n = fuzz_ipv4(frame, FUZZ_PEER, FUZZ_ME, IP_PROTO_TCP, tcp, 20 + options + data, true);
    fuzz_receive(frame, n);
}

static void close_slot(int i)
{
    if (slots[i]) {
        sock_close(slots[i]);
        slots[i] = NULL;
    }
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    set_up();
    struct fuzz_input in = { data, size, 0 };
    memset(our_next, 0, sizeof our_next);
    memset(peer_next, 0, sizeof peer_next);
    memset(our_ts, 0, sizeof our_ts);
    memset(peer_ts, 0, sizeof peer_ts);
    active_port = 0;
    uint8_t buffer[4096];
    for (int records = 0; fuzz_left(&in) > 0 && records < 128; records++) {
        uint8_t op = fuzz_u8(&in);
        switch (op & 7) {
        case 0:
            segment(&in);
            break;
        case 1: {
            int i = free_slot();
            struct sock *child;
            if (i >= 0 && sock_accept(listener, &child) == 0) {
                child->nonblock = true;
                slots[i] = child;
            }
            break;
        }
        case 2: {
            struct sock *s = slots[fuzz_u8(&in) % SLOTS];
            size_t n = fuzz_bytes(&in, buffer, fuzz_u16(&in) % sizeof buffer);
            if (s)
                sock_send(s, buffer, n);
            break;
        }
        case 3: {
            struct sock *s = slots[fuzz_u8(&in) % SLOTS];
            if (s)
                sock_recv(s, buffer, sizeof buffer);
            break;
        }
        case 4: {
            uint8_t b = fuzz_u8(&in);
            int i = b % SLOTS;
            if (b & 0x80) {
                if (slots[i])
                    sock_shutdown(slots[i], SOCKET_SHUT_WRITE);
            } else {
                close_slot(i);
            }
            break;
        }
        case 5:
            fuzz_now_ms += (uint64_t)fuzz_u16(&in) * 10;
            tcp_timers(fuzz_now_ms);
            break;
        case 6: {
            int i = free_slot();
            struct sock *s;
            if (i < 0 || sock_create(SOCKET_STREAM, &s) != 0)
                break;
            s->nonblock = true;
            int err = sock_connect(s, FUZZ_PEER, CONNECT_PORT);
            if (err != 0 && err != -EINPROGRESS) {
                sock_close(s);
                break;
            }
            slots[i] = s;
            break;
        }
        case 7: {
            struct sock *s = slots[fuzz_u8(&in) % SLOTS];
            uint8_t option = fuzz_u8(&in) % 14;
            uint32_t value = fuzz_u32(&in);
            if (s) {
                sock_setopt(s, option, value);
                /* Nothing can wake a blocked call here (no other
                 * threads): sockets stay non-blocking whatever was set. */
                s->nonblock = true;
                sock_getopt(s, option);
                sock_poll(s);
            }
            break;
        }
        }
    }
    for (int i = 0; i < SLOTS; i++)
        close_slot(i);
    struct sock *child;
    while (sock_accept(listener, &child) == 0)
        sock_close(child);
    for (int i = 0; i < 20; i++) {      /* ten minutes, in steps the timers like */
        fuzz_now_ms += 30 * 1000;
        tcp_timers(fuzz_now_ms);
    }
    tcp_reset_rate_limits();
    return 0;
}

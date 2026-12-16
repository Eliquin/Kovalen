/*
 * sockets.c - the convenience layer of sockets.h: name lookup plus
 * connect, listening servers, sending everything.
 *
 * tcp_connect shares one time limit between the DNS lookup and the
 * handshake, so "connect within 5 seconds" means 5 seconds in all, not
 * 5 for each step.
 */
#include "sockets.h"
#include "dns.h"

int tcp_connect_address(uint32_t address, uint16_t port, uint64_t timeout_ms)
{
    int s = socket_create(SOCKET_STREAM, 0);
    if (s < 0)
        return s;
    socket_setopt(s, SOCKET_OPT_SEND_TIMEOUT, timeout_ms);
    int err = socket_connect(s, address, port);
    if (err < 0) {
        handle_close(s);
        return err == -EAGAIN ? -ETIMEDOUT : err;
    }
    socket_setopt(s, SOCKET_OPT_SEND_TIMEOUT, TIMEOUT_FOREVER);
    return s;
}

int tcp_connect(const char *host, uint16_t port, uint64_t timeout_ms)
{
    uint64_t start = uptime_ms();
    uint32_t address;
    int err = dns_resolve(host, &address, timeout_ms);
    if (err < 0)
        return err;
    uint64_t spent = uptime_ms() - start;
    if (timeout_ms != TIMEOUT_FOREVER && spent >= timeout_ms)
        return -ETIMEDOUT;
    return tcp_connect_address(address, port,
                               timeout_ms == TIMEOUT_FOREVER ? timeout_ms : timeout_ms - spent);
}

int tcp_listen(uint16_t port, unsigned backlog)
{
    int s = socket_create(SOCKET_STREAM, 0);
    if (s < 0)
        return s;
    socket_setopt(s, SOCKET_OPT_REUSEADDR, 1);
    int err = socket_bind(s, 0, port);
    if (err == 0)
        err = socket_listen(s, backlog);
    if (err < 0) {
        handle_close(s);
        return err;
    }
    return s;
}

int udp_open(uint16_t port)
{
    int s = socket_create(SOCKET_DATAGRAM, 0);
    if (s < 0)
        return s;
    int err = socket_bind(s, 0, port);
    if (err < 0) {
        handle_close(s);
        return err;
    }
    return s;
}

long socket_send_all(int s, const void *data, size_t size)
{
    const uint8_t *p = data;
    size_t sent = 0;
    while (sent < size) {
        long n = socket_send(s, p + sent, size - sent);
        if (n < 0)
            return n;
        sent += (size_t)n;
    }
    return (long)size;
}

int socket_wait(int s, uint32_t events, uint64_t timeout_ms)
{
    struct handle_wait w = { .handle = s, .wanted = events };
    long n = handle_wait(&w, 1, timeout_ms);
    if (n < 0)
        return (int)n;
    return n == 0 ? 0 : (int)w.ready;
}

void socket_format_address(const struct socket_address *a, char *out)
{
    uint32_t x = a->address;
    snprintf(out, 22, "%u.%u.%u.%u:%u", x >> 24, (x >> 16) & 0xFF, (x >> 8) & 0xFF, x & 0xFF,
             a->port);
}

const char *socket_state_name(uint32_t state)
{
    static const char *const names[] = {
        "CLOSED", "LISTEN", "SYN_SENT", "SYN_RECEIVED", "ESTABLISHED", "FIN_WAIT_1",
        "FIN_WAIT_2", "CLOSE_WAIT", "CLOSING", "LAST_ACK", "TIME_WAIT", "BOUND", "CONNECTED",
    };
    return state < sizeof names / sizeof names[0] ? names[state] : "?";
}

int socket_firewall_warning(int s, const char *program)
{
    int64_t answer = socket_getopt(s, SOCKET_OPT_FIREWALL);
    int64_t type = socket_getopt(s, SOCKET_OPT_TYPE);
    struct socket_address local;
    if (answer < 0 || type < 0 || socket_name(s, false, &local) < 0)
        return answer < 0 ? (int)answer : -EINVAL;
    const char *proto = type == SOCKET_STREAM ? "tcp" : "udp";
    if (answer == NET_FW_CHECK_BLOCKED)
        printf("%s: the firewall blocks %s port %u: other machines can't reach it, only this "
               "one. To allow it (as root): firewall allow %s %u (on Home networks; add "
               "'profile all' for every network). Why: firewall explain %s 1.2.3.4:%u\n",
               program, type == SOCKET_STREAM ? "TCP" : "UDP", local.port, proto, local.port,
               proto, local.port);
    else if (answer == NET_FW_CHECK_SOME)
        printf("%s: the firewall lets only some networks reach %s port %u "
               "(see: firewall status)\n", program, type == SOCKET_STREAM ? "TCP" : "UDP",
               local.port);
    return (int)answer;
}

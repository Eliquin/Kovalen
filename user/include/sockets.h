/*
 * sockets.h - the easy way to use the network, on top of the socket
 * system calls in learnos.h (which abi/socket.h explains).
 *
 *   int s = tcp_connect("example.org", 80, 5000);   // name or number
 *   socket_send_all(s, request, length);
 *   long n = socket_recv(s, buffer, sizeof buffer); // 0: they closed
 *   handle_close(s);
 *
 *   int l = tcp_listen(8080, 16);                   // a server
 *   int c = socket_accept(l, &peer);
 *
 * Every function returns a negative error code on failure (error_name()
 * or dns_error_text() for words).
 */
#ifndef USER_SOCKETS_H
#define USER_SOCKETS_H

#include "learnos.h"

/* A TCP connection to `host` (a name, looked up with DNS, or a number
 * like "10.0.2.2") port `port`; the lookup and the connection together
 * take at most `timeout_ms`. Returns the socket handle. */
int tcp_connect(const char *host, uint16_t port, uint64_t timeout_ms);
/* The same, to an address already known. */
int tcp_connect_address(uint32_t address, uint16_t port, uint64_t timeout_ms);

/* A TCP socket listening on `port` of every address of ours (with
 * SOCKET_OPT_REUSEADDR, so a server restarts at once). */
int tcp_listen(uint16_t port, unsigned backlog);

/* A UDP socket bound to `port` (0: any free one). */
int udp_open(uint16_t port);

/* Send all of `data`, as many pieces as it takes. Returns size, or a
 * negative error (then some of it may have gone). */
long socket_send_all(int s, const void *data, size_t size);

/* Wait until `s` is readable / writable (HANDLE_* bits in `events`) or
 * hung up; returns the ready bits, 0 on timeout. */
int socket_wait(int s, uint32_t events, uint64_t timeout_ms);

/* "10.0.2.2:80" (out: at least 22 bytes). */
void socket_format_address(const struct socket_address *a, char *out);

/* A state's name for netstat ("ESTABLISHED", "LISTEN", ...). */
const char *socket_state_name(uint32_t state);

#endif

/*
 * netlog.h - every program's connections, so that nothing goes over the
 * network unseen (G7; docs/AI.md section 9, "no hidden network
 * transfers", FR-08 task inspection; abi/net.h NET_CONN_LOG).
 *
 * WHAT IS RECORDED
 * Every socket a program holds (made with SOCKET_CREATE, or taken from a
 * listener with SOCKET_ACCEPT): its protocol, both ends, the bytes the
 * program sent and received through it, when it got it and when the
 * kernel let go of it, the program's pid, account, name and installed app.
 * Open sockets are read from the socket table when asked; one that ended
 * goes into a ring of the last NET_CONN_LOG_MAX (abi/net.h). The kernel's
 * own sockets (its tests) are not a program's and not recorded.
 *
 * WHEN IT ENDS: when the socket is freed - for TCP after the closing
 * handshake and TIME_WAIT, so a connection's last bytes are counted.
 *
 * WHO SEES WHAT (as the power kit's energy per program): root every
 * account's; anyone else only their own account's. Where a program
 * talks is as private as what it runs.
 *
 * COST: at a socket's start, copying two names into it; at its end, one
 * record into the ring under a spinlock. Nothing per packet: the byte
 * counts are the socket's own (bytes_sent, bytes_received).
 */
#ifndef NET_NETLOG_H
#define NET_NETLOG_H

#include <stdint.h>
#include <stddef.h>

struct sock;
struct net_conn_record;

#define NETLOG_PROGRAM_MAX  32
#define NETLOG_APP_MAX      33

/* In every struct sock (inet.h): whose it is. born_ms 0: no program's. */
struct netlog_tag {
    uint64_t born_ms;
    int64_t  pid;
    char     program[NETLOG_PROGRAM_MAX];
    char     app[NETLOG_APP_MAX];
};

/* socket.c: the calling process holds `s` now (its handle was just
 * made). A second call names the new holder and keeps the first start. */
void netlog_socket_owned(struct sock *s);
/* socket.c: `s` is being freed (any lock may be held: inet_lock often
 * is); a program's socket leaves its record in the ring. */
void netlog_socket_gone(struct sock *s);

/* NET_CONN_LOG: the records the caller may see, ended (oldest first) then
 * open, into `out` (kernel memory, up to `max`); returns how many there
 * are to see, or -ENOMEM. */
long netlog_collect(struct net_conn_record *out, size_t max);

/* Tests: how many records have been written to the ring since boot. */
uint64_t netlog_test_written(void);

#endif

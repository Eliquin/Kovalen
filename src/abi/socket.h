/*
 * abi/socket.h - sockets, as programs see them: the one system call
 * SYS_SOCKET (number 70, abi/syscall.h), its operations and structures.
 * Shared by the kernel (src/net/socket.c) and the programs; fixed-size
 * types only, layouts checked below.
 *
 * A SOCKET is one end of a conversation over the network:
 *   SOCKET_STREAM    TCP - a reliable, ordered stream of bytes to one
 *                    other program (a web server, a chat partner)
 *   SOCKET_DATAGRAM  UDP - single messages ("datagrams") to anyone; they
 *                    may be lost, doubled or arrive out of order (DNS)
 * A socket is a HANDLE (like a file or a terminal): closed with
 * handle_close(), closed for you when the program ends, and it works
 * with SYS_HANDLE_WAIT - readable (data, a connection to accept, the
 * other end closed), writable (room to send, a connection completed)
 * and hung up (the connection is over).
 *
 * THE OPERATIONS: SYS_SOCKET(op, a, b, c, d)
 *
 *   SOCKET_CREATE    (type, flags)                       -> handle
 *                    flags: SOCKET_NONBLOCK
 *   SOCKET_BIND      (h, const struct socket_address *)  -> 0
 *                    address 0 = any of ours; port 0 = pick one. Ports
 *                    below 1024 only for root (-EACCES); -EADDRINUSE.
 *   SOCKET_LISTEN    (h, backlog)                        -> 0   (TCP)
 *                    -EAGAIN: see TCP'S KEYS below.
 *   SOCKET_ACCEPT    (h, struct socket_address *peer)    -> new handle
 *                    peer may be NULL. Waits (receive timeout).
 *   SOCKET_CONNECT   (h, const struct socket_address *)  -> 0
 *                    TCP: the three-way handshake, waiting up to the send
 *                    timeout (non-blocking: -EINPROGRESS; then wait for
 *                    WRITABLE and ask SOCKET_OPT_ERROR). UDP: just sets
 *                    the default destination and filters what comes in.
 *                    TCP -EAGAIN: see TCP'S KEYS below.
 *   SOCKET_SEND      (h, const void *data, size)         -> bytes taken
 *                    TCP: waits for room (send timeout), may take fewer
 *                    than size. UDP: one datagram to the connected peer.
 *   SOCKET_RECV      (h, void *buffer, size)             -> bytes
 *                    TCP: 0 = the other end closed (end of stream).
 *                    UDP: one datagram (the rest cut off if too long).
 *                    Waits (receive timeout).
 *   SOCKET_SENDTO    (h, data, size, const struct socket_address *to)
 *   SOCKET_RECVFROM  (h, buffer, size, struct socket_address *from)
 *   SOCKET_RECV_DATAGRAM (h, buffer, size, struct socket_datagram *info)
 *                    -> bytes copied. UDP only (-EINVAL on TCP). Like
 *                    RECVFROM, and *info says who sent it, the datagram's
 *                    whole length, and SOCKET_DATAGRAM_TRUNCATED if the
 *                    buffer held less than that - so a cut message is
 *                    never taken for a whole one (G4). The rest of a cut
 *                    datagram is dropped, as with RECV.
 *   ONE CALL WITHOUT WAITING (audit 14): SOCKET_SEND, SOCKET_SENDTO,
 *                    SOCKET_RECV, SOCKET_RECVFROM and SOCKET_RECV_DATAGRAM
 *                    take SOCKET_CALL_DONTWAIT or'ed into the op: that one
 *                    call answers -EAGAIN instead of waiting, as on a
 *                    non-blocking socket, and the socket's own mode
 *                    (SOCKET_OPT_NONBLOCK) does not change - so a thread
 *                    using it so (Linux's MSG_DONTWAIT) never makes
 *                    another thread's blocking call on the same socket
 *                    fail, or undoes a mode set meanwhile. With any other
 *                    op, or another bit above SOCKET_OP_MASK: -EINVAL.
 *   SOCKET_SHUTDOWN  (h, SOCKET_SHUT_*)                  -> 0
 *   SOCKET_NAME      (h, struct socket_address *out, which) -> 0
 *                    which: 0 = our end, 1 = the peer (-ENOTCONN)
 *   SOCKET_SETOPT    (h, SOCKET_OPT_*, value)            -> 0
 *   SOCKET_GETOPT    (h, SOCKET_OPT_*)                   -> value (>= 0)
 *   SOCKET_POLL      (h)                                 -> HANDLE_* bits now
 *   SOCKET_LIST      (struct socket_info *out, max)      -> sockets in all
 *                    the sockets the caller may see (netstat); max 0
 *                    counts. Root sees every socket in the system,
 *                    another account only its own account's (as
 *                    NET_CONN_LOG, abi/net.h); an agent may not ask
 *                    (-EACCES, docs/AGENTS.md). Connections in TIME_WAIT
 *                    that no program holds are listed too (K1059: kept
 *                    as small records, flag SOCKET_INFO_ORPHAN, pid 0);
 *                    max is capped at 2560.
 *   SOCKET_RANDOM    (void *out, size)                   -> 0
 *                    up to SOCKET_RANDOM_MAX unpredictable bytes from the
 *                    kernel's generator: network protocols need numbers
 *                    an attacker can't guess (a DNS query's ID); keys and
 *                    salts too. Only once the generator has been seeded
 *                    with 256 bits of entropy (at boot, from the CPU or
 *                    timing jitter): until then the call waits up to a
 *                    second, then fails with -EAGAIN and writes nothing -
 *                    try again later. -EINVAL above SOCKET_RANDOM_MAX.
 *
 * TCP'S KEYS. TCP's sequence numbers and SYN cookies are keyed by
 * secrets made only once the kernel's generator is seeded (as for
 * SOCKET_RANDOM). The first TCP connect or listen after boot that finds
 * them not made yet waits up to a second for the generator (non-blocking
 * sockets too), then fails with -EAGAIN - try again later. On a machine
 * with a CPU source this never happens; nothing at boot waits for it.
 *
 * TIMEOUTS are options (SOCKET_OPT_RECV_TIMEOUT, _SEND_TIMEOUT, in ms,
 * default TIMEOUT_FOREVER); in non-blocking mode nothing waits and
 * -EAGAIN says "not now". A wait ends early with -EINTR when the program
 * is being killed.
 *
 * ERRORS (besides -EBADF, -EFAULT, -EINVAL for bad arguments):
 *   -ECONNREFUSED  nobody listens there (a TCP reset, an ICMP "port
 *                  unreachable" for a connected UDP socket)
 *   -ECONNRESET    the other end aborted the connection
 *   -ETIMEDOUT     no answer (connect), or the connection broke
 *   -ENOTCONN      not connected; -EISCONN already connected
 *   -EPIPE         sending after shutdown or after the peer reset (no
 *                  signal from the kernel; musl adds Linux's SIGPIPE
 *                  unless MSG_NOSIGNAL, K465)
 *   -EMSGSIZE      a datagram bigger than the network can carry
 *   -ENETUNREACH / -EHOSTUNREACH / -ENETDOWN   no way there
 *   -ENOBUFS       the system's socket memory or sockets are used up,
 *                  or the account's share of them (K1061: 256 sockets and
 *                  16 MiB of buffers for an account other than root;
 *                  the last 32 sockets and 4 MiB are root's); the kernel
 *                  log says which rule refused
 *
 * ADDRESSES are host-order numbers, as in abi/net.h: 10.0.2.2 port 80 is
 * { NET_IPV4(10, 0, 2, 2), 80 }. 127.0.0.1 is this machine (loopback).
 */
#ifndef ABI_SOCKET_H
#define ABI_SOCKET_H

#include <stdint.h>

/* SYS_SOCKET operations. */
#define SOCKET_CREATE       0u
#define SOCKET_BIND         1u
#define SOCKET_LISTEN       2u
#define SOCKET_ACCEPT       3u
#define SOCKET_CONNECT      4u
#define SOCKET_SEND         5u
#define SOCKET_RECV         6u
#define SOCKET_SENDTO       7u
#define SOCKET_RECVFROM     8u
#define SOCKET_SHUTDOWN     9u
#define SOCKET_NAME         10u
#define SOCKET_SETOPT       11u
#define SOCKET_GETOPT       12u
#define SOCKET_POLL         13u
#define SOCKET_LIST         14u
#define SOCKET_RANDOM       15u
#define SOCKET_RECV_DATAGRAM 16u
#define SOCKET_RANDOM_MAX   256u
/* Or'ed into the op of a send or a receive (above): this call only, never
 * wait (added for app interface v1, audit 14). */
#define SOCKET_OP_MASK       0xffffu
#define SOCKET_CALL_DONTWAIT (1u << 16)

/* Types and creation flags. */
#define SOCKET_STREAM       1u      /* TCP */
#define SOCKET_DATAGRAM     2u      /* UDP */
#define SOCKET_NONBLOCK     (1u << 0)

/* SOCKET_SHUTDOWN. */
#define SOCKET_SHUT_READ    1u
#define SOCKET_SHUT_WRITE   2u
#define SOCKET_SHUT_BOTH    3u

/* SOCKET_SETOPT / SOCKET_GETOPT. */
#define SOCKET_OPT_NONBLOCK      1u     /* 0/1                                 */
#define SOCKET_OPT_NODELAY       2u     /* 0/1: TCP, send small pieces at once */
#define SOCKET_OPT_REUSEADDR     3u     /* 0/1: bind despite old connections   */
#define SOCKET_OPT_RECV_TIMEOUT  4u     /* ms; TIMEOUT_FOREVER = wait forever  */
#define SOCKET_OPT_SEND_TIMEOUT  5u     /* ms (also connect)                   */
#define SOCKET_OPT_RECV_BUFFER   6u     /* bytes (TCP: before connecting)      */
#define SOCKET_OPT_SEND_BUFFER   7u     /* bytes                               */
#define SOCKET_OPT_ERROR         8u     /* get: the pending error (positive), cleared */
#define SOCKET_OPT_TYPE          9u     /* get: SOCKET_STREAM / _DATAGRAM      */
#define SOCKET_OPT_STATE         10u    /* get: SOCKET_STATE_*                 */
#define SOCKET_OPT_KEEPALIVE     11u    /* 0/1: TCP, probe an idle connection  */
#define SOCKET_OPT_FIREWALL      12u    /* get: may the network reach this bound
                                         * socket's port? NET_FW_CHECK_* (abi/net.h),
                                         * by the rules for this socket's app */
#define SOCKET_OPT_FIREWALL_DROPS 13u   /* get: connections / datagrams from the
                                         * network the firewall kept from it  */

#define SOCKET_BUFFER_MIN        4096u
#define SOCKET_BUFFER_MAX        (256u * 1024u)
#define SOCKET_BACKLOG_MAX       128u
#define SOCKET_EPHEMERAL_FIRST   49152u /* ports picked for you: 49152-65535   */

/* Connection states (SOCKET_OPT_STATE, struct socket_info): TCP's (RFC
 * 9293), plus what a UDP socket can be. */
#define SOCKET_STATE_CLOSED       0u
#define SOCKET_STATE_LISTEN       1u
#define SOCKET_STATE_SYN_SENT     2u
#define SOCKET_STATE_SYN_RECEIVED 3u
#define SOCKET_STATE_ESTABLISHED  4u
#define SOCKET_STATE_FIN_WAIT_1   5u
#define SOCKET_STATE_FIN_WAIT_2   6u
#define SOCKET_STATE_CLOSE_WAIT   7u
#define SOCKET_STATE_CLOSING      8u
#define SOCKET_STATE_LAST_ACK     9u
#define SOCKET_STATE_TIME_WAIT    10u
#define SOCKET_STATE_BOUND        11u   /* UDP: bound, no peer                 */
#define SOCKET_STATE_CONNECTED    12u   /* UDP: has a default peer             */

struct socket_address {
    uint32_t address;           /* host order: NET_IPV4(10, 0, 2, 2)           */
    uint16_t port;              /* host order                                  */
    uint16_t reserved;          /* 0                                           */
};
_Static_assert(sizeof(struct socket_address) == 8, "struct socket_address is ABI");

/* SOCKET_RECV_DATAGRAM's answer about the datagram. */
#define SOCKET_DATAGRAM_TRUNCATED (1u << 0)
struct socket_datagram {
    struct socket_address from; /* who sent it                                 */
    uint32_t length;            /* its whole length, even if cut               */
    uint32_t flags;             /* SOCKET_DATAGRAM_*                           */
    uint64_t reserved;          /* written as 0                                */
};
_Static_assert(sizeof(struct socket_datagram) == 24, "struct socket_datagram is ABI");

/* SOCKET_LIST: one socket. */
#define SOCKET_INFO_ORPHAN  (1u << 0)   /* closed by its program, still finishing */
struct socket_info {
    uint32_t type;              /* SOCKET_STREAM / _DATAGRAM                   */
    uint32_t state;             /* SOCKET_STATE_*                              */
    struct socket_address local, remote;
    int64_t  pid;               /* the program it belongs to (0: none now)     */
    uint32_t uid;               /* who created it                              */
    uint32_t flags;             /* SOCKET_INFO_*                               */
    uint32_t receive_queue;     /* bytes received, not yet read                */
    uint32_t send_queue;        /* bytes not yet acknowledged by the peer      */
    uint64_t bytes_received, bytes_sent;
    uint32_t retransmits;       /* TCP segments sent again                     */
    uint32_t rtt_ms;            /* TCP: smoothed round-trip time               */
    uint32_t cwnd;              /* TCP: congestion window, bytes               */
    uint32_t reserved;
};
_Static_assert(sizeof(struct socket_info) == 80, "struct socket_info is ABI");

#endif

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
 * AN UNCONNECTED UDP SOCKET'S PEERS (K409; abi/net.h NET_CONN_LOG2): a
 * DNS client or a server talks to many machines through one socket, so
 * one record would hide all but one of them. Each peer it sends to or
 * hears from gets its own counts - bytes and datagrams each way, its
 * first and last datagram - in a table made at the socket's first
 * unconnected datagram (struct netlog_peers, about 3.6 KiB, charged to
 * the system's socket memory; none for TCP or a connected socket). The
 * first NET_CONN_PEERS_MAX peers are kept apart; every peer after them
 * is counted in one "other peers" entry, so a flood of datagrams from
 * forged sources costs one table, never more (and the log's ring its
 * NET_CONN_LOG_MAX records on top). The last peer found is looked at
 * first: a socket that talks to one server pays one compare a datagram.
 * Without memory for the table the socket says so (NET_CONN_PEERS_
 * UNTRACKED) and keeps its whole-socket counts. At its end the socket
 * leaves its version 1 record and one record per peer in the ring;
 * NET_CONN_LOG shows the first, NET_CONN_LOG2 the others. A socket
 * connected later shows as one record from then on (its peers' counts
 * stop growing; the connected peer is its remote end).
 *
 * WHO SEES WHAT (as the power kit's energy per program): root every
 * account's; anyone else only their own account's. Where a program
 * talks is as private as what it runs.
 *
 * COST: at a socket's start, copying two names into it; at its end, one
 * record into the ring under a spinlock. Nothing per packet: the byte
 * counts are the socket's own (bytes_sent, bytes_received).
 *
 * EACH APP'S USE AND ITS CAP (G7b; docs/AI.md FR-13, P8; abi/net.h
 * NET_APP_USAGE, NET_APP_CAP)
 * Every byte a socket's bytes_sent and bytes_received count is also
 * counted for the app of the program that holds it - its installed app
 * (the name the kernel checked against the app's hash, process.net_app),
 * or "the system's programs" - summed over all the app's processes, for
 * the whole boot. A system program an app starts counts for the app
 * (netaccess_spawn passes the name on): an app can't hide its traffic in
 * /bin/fetch. Traffic to other machines and loopback are counted apart:
 * a cap is about the network, and an app talking to a local service (an
 * AI model on 127.0.0.1) must not use it up.
 *   The table holds NETLOG_APPS apps; apps beyond that are counted
 * together as "(others)". An app is never pushed out (apps are installed
 * by root, so the table can't be flooded), and an app root caps always
 * has its own entry (NET_APP_CAP says -ENOSPC otherwise).
 *   Where: at the same places as the socket's own counts (udp.c, tcp.c,
 * socket.c), all under inet_lock - so the adds need no atomic operation,
 * only a store a reader may see without the lock (one aligned word). A
 * socket finds its app's entry once, when a program first holds it; per
 * byte counted that is one branch and two adds.
 *
 * THE CAP (root's, NET_APP_CAP): bytes per hour to and from other
 * machines, in and out together. The hour starts when the cap is set and
 * starts over every hour after (a fixed window, checked when the app
 * sends). Over the cap:
 *   - its SENDS fail with -EDQUOT, "over its quota" (EDQUOT is the
 *     error for a used-up quota; -ENOBUFS or -EAGAIN would say "try again
 *     soon", which a program would do in a loop). Checked for every
 *     piece SOCKET_SEND copies (64 KiB at most), so a send can go at most
 *     one piece past the cap. The first refusal in each hour is a
 *     security event and a log line; every refusal is counted.
 *   - what it RECEIVES is not dropped: those bytes have already crossed
 *     the link, so dropping them saves nothing - TCP would only send them
 *     again (costing more), and the app's protocol would break instead of
 *     pausing. Without sending, an app can't ask for more, so its use
 *     stops growing. A TCP download already under way is PAUSED (K411):
 *     the window its connections offer no longer grows
 *     (netlog_receive_paused, tcp_receive_window), so it closes as the
 *     peer fills what was already offered (RFC 9293 forbids taking an
 *     offered window back, so at most one window - the receive buffer -
 *     still comes in), and every byte that came is kept and read as
 *     usual. The peer's zero-window probes keep the connection alive;
 *     when the hour starts over or root lifts the cap, the next probe's
 *     answer, or the program's next read, offers the room again.
 *     Nothing is lost on either side. UDP has no window: datagrams are
 *     counted, never dropped.
 * The caps are root's settings, kept in firewall.conf with the
 * firewall's (K412): NET_APP_CAP goes through firewall_app_cap, which sets
 * the cap here and marks the file unsaved in one step; the firewall
 * thread reads them back at boot (netlog_caps_replace) and writes them
 * with the rules (netlog_caps_get). A cap's hour starts when it is set or
 * read back.
 */
#ifndef NET_NETLOG_H
#define NET_NETLOG_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "abi/net.h"
#include "security/apps.h"
#include "lib/string.h"

struct sock;
struct net_conn_record;

#define NETLOG_PROGRAM_MAX  32
#define NETLOG_APP_MAX      33

#define NETLOG_APPS         64      /* apps with an entry of their own   */

struct net_app_usage;
struct netlog_peers;

/* In every struct sock (inet.h): whose it is. born_ms 0: no program's. */
struct netlog_tag {
    uint64_t born_ms;
    int64_t  pid;
    char     program[NETLOG_PROGRAM_MAX];
    char     app[NETLOG_APP_MAX];
    uint16_t app_slot;          /* its app's entry (when born_ms isn't 0)  */
    /* K409, UDP (inet_lock): datagrams each way, and the peers of its
     * unconnected use (NULL until the first; see above). */
    bool     peers_untracked;   /* no memory for the table                 */
    uint64_t datagrams_in, datagrams_out;
    struct netlog_peers *peers;
};

/* socket.c: the calling process holds `s` now (its handle was just
 * made). A second call names the new holder and keeps the first start. */
void netlog_socket_owned(struct sock *s);
/* socket.c: `s` is being freed (any lock may be held: inet_lock often
 * is); a program's socket leaves its record in the ring. */
void netlog_socket_gone(struct sock *s);

/* udp.c (inet_lock held): `s` sent `bytes` to, or received them from
 * (`in`), address:port while not connected. Nothing for the kernel's own
 * sockets. Counts the datagram for the socket and for its peer. */
void netlog_udp_datagram(struct sock *s, uint32_t address, uint16_t port, size_t bytes,
                         bool in);

/* NET_CONN_LOG (`version` 1: struct net_conn_record) and NET_CONN_LOG2
 * (2: struct net_conn_record_v2): the records the caller may see, ended
 * (oldest first) then open, into `out` (kernel memory, up to `max`);
 * returns how many there are to see, or -ENOMEM. */
long netlog_collect(void *out, size_t max, int version);

/* Tests: how many records have been written to the ring since boot. */
uint64_t netlog_test_written(void);

/* ---- each app's use (G7b) ---------------------------------------------- */

/* tcp.c, udp.c, socket.c, next to the socket's own counts (inet_lock
 * held): `n` bytes in or out of `s`, to or from `peer` (loopback or one
 * of ours is counted apart). Nothing for the kernel's own sockets. */
void netlog_count_in(struct sock *s, size_t n, uint32_t peer);
void netlog_count_out(struct sock *s, size_t n, uint32_t peer);
/* socket.c, before each piece a program sends to `address` (0: the
 * socket's peer) with no lock held: 0, or -EDQUOT when its app is over
 * its cap (counted; the first time in an hour also a security event and a
 * log line). Sends to this machine itself are never refused. */
int  netlog_may_send(struct sock *s, uint32_t address);
/* tcp_out.c, working out the window to offer (inet_lock held; K411):
 * is `s`'s app over its cap, and its peer another machine? Then the
 * window must not grow (tcp_receive_window). No refusal is counted: it
 * is not a send. One load when the app has no cap. */
bool netlog_receive_paused(struct sock *s);

/* NET_APP_USAGE: one record per app with an entry, into `out` (kernel
 * memory, up to `max`); returns how many there are. */
size_t netlog_app_usage(struct net_app_usage *out, size_t max);
/* NET_APP_CAP (the caller checked root): `app` (NET_APP_SYSTEM_NAME for
 * the system's programs) at `bytes` per hour, 0: no cap. 0, -EINVAL (a
 * name no app can have, or a cap below NET_APP_CAP_MIN), -ENOSPC, -ENOENT
 * (0 for an app that never had an entry). */
int  netlog_app_cap(const char *app, uint64_t bytes);

/* Is `name` one NET_APP_CAP takes: NET_APP_SYSTEM_NAME, or a name the
 * installer gives an app (security/apps.h apps_name_ok: a-z, 0-9, '-' and
 * '_', at most 32 bytes)? A cap for a name no app has yet is allowed (root
 * may cap an app before it is installed or first runs). Until K412 any
 * printable name without '/' was taken; a name no app can have never
 * matched an app anyway, and the strict rule is what lets firewall.conf
 * carry the name as it is (no quote, comma or blank in it). Inline: the
 * file's reader (firewall_conf.c) asks the same, in the kernel and in the
 * host fuzzer. */
static inline bool netlog_cap_name_ok(const char *name)
{
    return strcmp(name, NET_APP_SYSTEM_NAME) == 0 || apps_name_ok(name);
}

/* One cap as firewall.conf keeps it (K412). */
struct netlog_cap {
    char     app[NET_APP_NAME_MAX];     /* NET_APP_SYSTEM_NAME or an app's  */
    uint64_t bytes;                     /* per hour, >= NET_APP_CAP_MIN      */
};
/* Every cap set now (at most NETLOG_CAPS_MAX), into `out`; how many. */
#define NETLOG_CAPS_MAX     (NETLOG_APPS + 1)   /* every app and the system  */
size_t netlog_caps_get(struct netlog_cap *out, size_t max);
/* The caps read from firewall.conf: every cap set now is replaced by
 * these (a cap that stays the same keeps its hour). Names and sizes are
 * checked again; returns how many could not be taken (a bad entry, or no
 * room in the table: both logged by the caller). Any context; takes
 * apps_lock (firewall.c calls it with fw_lock held: fw_lock, then
 * apps_lock - nothing takes them the other way round). */
size_t netlog_caps_replace(const struct netlog_cap *caps, size_t count);

/* Tests and benchmarks: hold `s` as if a program of `app` ("" for the
 * system's) had just been given it; forget every app's counts and caps. */
void netlog_test_tag(struct sock *s, const char *app);
void netlog_test_apps_reset(void);
/* The test clock for the caps' hours (0: uptime). */
void netlog_test_clock(uint64_t ms);

#endif

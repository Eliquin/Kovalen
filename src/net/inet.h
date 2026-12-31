/*
 * inet.h - the layers above IPv4: UDP, TCP and the sockets programs use.
 * Shared by ip.c, udp.c, tcp.c, tcp_out.c and socket.c (net.h is the
 * layer below: Ethernet, ARP, ICMP echo, DHCP).
 *
 *   socket.c   sockets as handles, the system call, ports, waiting
 *   tcp.c      TCP's state machine: segments in (RFC 9293), timers
 *   tcp_out.c  TCP's sending side: segments out, windows, congestion
 *   udp.c      UDP: datagrams in and out
 *   ip.c       IPv4 for them: the receive path, reassembling fragments,
 *              routing and ARP waits on the way out, the loopback
 *              interface (127.0.0.1) and the "inet" thread
 *
 * LOCKS. One lock, inet_lock, protects every socket and connection. The
 * order is inet_lock before net_lock (net.h): the transports send while
 * holding theirs, and ip.c takes net_lock to reach the ARP cache. So
 * nothing may call into the transports with net_lock held - which is why
 * ip.c receives without it.
 *
 * THREADS. Frames from the wire are handled on the "net" thread
 * (drivers/net/netdev.c); packets to ourselves and TCP's timers on the
 * "inet" thread (ip.c); system calls on the program's thread.
 */
#ifndef NET_INET_H
#define NET_INET_H

#include "net/netlog.h"
#include "net/firewall.h"
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "abi/socket.h"
#include "abi/net.h"
#include "proc/object.h"
#include "sched/wait.h"
#include "sync/spinlock.h"
#include "lib/list.h"

#define IP_PROTO_TCP        6
#define IP_HEADER           20
#define UDP_HEADER          8
#define TCP_HEADER          20
/* RFC 7323 timestamps (K401): NOP, NOP, kind 8, length 10, TSval, TSecr -
 * 12 bytes in every segment of a connection that agreed to them. */
#define TCP_TS_OPTION       12
#define INET_LOOPBACK       NET_IPV4(127, 0, 0, 1)
#define ETHERNET_MTU        1500
#define LOOPBACK_MTU        16384       /* bigger packets: faster to ourselves */
#define IP_DATAGRAM_MAX     65535

/* Sequence numbers wrap around at 2^32: compare by difference. */
#define SEQ_LT(a, b)        ((int32_t)((uint32_t)(a) - (uint32_t)(b)) < 0)
#define SEQ_LEQ(a, b)       ((int32_t)((uint32_t)(a) - (uint32_t)(b)) <= 0)
#define SEQ_GT(a, b)        SEQ_LT(b, a)
#define SEQ_GEQ(a, b)       SEQ_LEQ(b, a)

extern struct spinlock inet_lock;

/* ------------------------------------------------------------- ip.c -- */

void ip_init(void);

/* Send a transport packet (its header and data, `length` bytes) as IPv4
 * from `source` to `destination`. Never sleeps; inet_lock may be held.
 * When the next machine's MAC address isn't known yet the packet waits
 * (a few, briefly) for ARP. 0 or -ENETUNREACH, -ENETDOWN, -EMSGSIZE,
 * -ENOBUFS... A lost packet is not an error: the transports cope. */
int  ip_send(uint32_t source, uint32_t destination, uint8_t protocol,
             const void *packet, size_t length);
/* The same with IP_SEND_* flags. IP_SEND_MAY_FRAGMENT: a TCP segment
 * without "don't fragment" (a path below TCP's floor, K1071; other
 * protocols never set it). */
int  ip_send_flags(uint32_t source, uint32_t destination, uint8_t protocol,
                   const void *packet, size_t length, uint32_t flags);
#define IP_SEND_MAY_FRAGMENT    0x1

/* For a socket: which of our addresses talks to `destination`, and the
 * largest IP packet that goes there unfragmented. 0 or an error. */
int  ip_route(uint32_t destination, uint32_t *source, uint32_t *mtu);
/* The same, and in *adapter the adapter the route goes out on (its
 * netdev index), or FIREWALL_ADAPTER_UNKNOWN for none (loopback): the
 * firewall judges what goes out by that adapter's profile (K422). */
int  ip_route_on(uint32_t destination, uint32_t *source, uint32_t *mtu, uint32_t *adapter);
/* Only the adapter (FIREWALL_ADAPTER_UNKNOWN: loopback, or no route).
 * Takes net_lock: never with fw_lock held. */
uint32_t ip_route_adapter(uint32_t destination);
/* Is `address` this machine (127.x.x.x, or an adapter's address)? */
bool ip_is_local(uint32_t address);
/* Is `address` one to many: 255.255.255.255, an adapter's network's
 * broadcast address (192.168.1.255 on 192.168.1.0/24) or multicast?
 * Nothing is answered with an ICMP error there (RFC 1122 3.2.2). */
bool ip_is_broadcast(uint32_t address);

/* The Internet checksum over the pseudo header (RFC 793 / 768) and the
 * transport packet: 0 when a received packet is intact. */
uint16_t inet_checksum(uint32_t source, uint32_t destination, uint8_t protocol,
                       const void *packet, size_t length);

/* ICMP "destination unreachable" (code 3: port) back to the sender of
 * the IP packet `ip` (its header and the start of its data), rate
 * limited. */
void icmp_send_unreachable(const uint8_t *ip, size_t length, uint8_t code);

/* Deliver a whole IPv4 packet as if it had arrived (loopback, tests):
 * checks it, then hands it to UDP/TCP/ICMP. No locks held. It arrived on
 * no adapter (FIREWALL_ADAPTER_UNKNOWN) - unless a test put the test
 * link's networks behind pretend adapters (ip_set_test_adapters). */
void ip_input_packet(const uint8_t *ip, size_t length);

/* Wake the inet thread; tcp_timer_hint: only if it would sleep past
 * `when` (uptime ms), because a TCP timer was set sooner than it planned. */
void ip_kick(void);
void tcp_timer_hint(uint64_t when);

/* K1071: an adapter's address `address` went (released: `error`
 * -ENETDOWN; replaced by another: -EADDRNOTAVAIL). Called by
 * net_set_address with net_lock held; the inet thread ends the TCP
 * connections on it (tcp_address_gone) - a replaced one's at once, a
 * released one's after ip_address_grace_ms if it is still not ours (ip.c,
 * ADDRESSES THAT WENT). ip_address_back: it is an adapter's again (also
 * net_set_address): its note goes. */
void ip_address_gone(uint32_t address, int error);
void ip_address_back(uint32_t address);
extern uint32_t ip_address_grace_ms;    /* 60 s; the tests shorten it */
/* Is `address` still one a connection may use: ours, or the test link's
 * while a test has it? */
bool ip_address_still_usable(uint32_t address);

/* Reassembly of fragments (exposed for the tests). Returns the whole
 * datagram (header + data) in *out (kmalloc'd, the caller frees) when
 * this fragment completed one, else NULL. */
uint8_t *ip_reassemble(const uint8_t *ip, size_t length, uint64_t now_ms, size_t *out_length);
/* The same for a piece that came in on adapter `adapter` (ip_reassemble:
 * adapter 0). All of a datagram's pieces must come in on one adapter
 * (the firewall judges the datagram by it, K422): a piece on another
 * throws the datagram away, and its later pieces are refused. */
uint8_t *ip_reassemble_on(const uint8_t *ip, size_t length, uint32_t adapter, uint64_t now_ms,
                          size_t *out_length);
uint64_t ip_reassembly_expire(uint64_t now_ms);   /* the next expiry, or UINT64_MAX */
size_t   ip_reassembly_pending(void);
void     ip_reassembly_flush(void);
#define IP_REASSEMBLY_SLOTS     8       /* datagrams being put together at once */
#define IP_REASSEMBLY_PER_SOURCE 2      /* ...of them from one sender (K1071): its
                                         * next one replaces its own oldest, so
                                         * one sender's flood of first pieces
                                         * can't push everyone else's out   */
#define IP_REASSEMBLY_TIMEOUT   30000   /* ms, RFC 791 suggests 15 s or more */

/* A test link (ip.c): while set, packets to 192.0.2.0/24 and
 * 198.51.100.0/24 (documentation networks, RFC 5737) go to `tap`
 * instead of the network. Two pretend machines: 198.51.100.1 talks to
 * 192.0.2.x and the other way round; `mtu` is the link's. The tap must
 * not call back into the stack (inet_lock may be held): it queues. */
typedef void (*ip_tap_t)(const uint8_t *ip, size_t length);
void ip_set_test_tap(ip_tap_t tap, uint32_t mtu);
/* K422's tests: the test link's two networks behind two pretend adapters
 * - 198.51.100.0/24 behind `net_a`, 192.0.2.0/24 behind `net_b` (indexes
 * below NET_ADAPTERS_MAX, or FIREWALL_ADAPTER_UNKNOWN, the default). A
 * packet the test delivers (ip_input_packet) from a machine on one of
 * them arrived on its adapter, and what is sent to one goes out on it.
 * Back to unknown when the tap is taken away. */
void ip_set_test_adapters(uint32_t net_a, uint32_t net_b);
#define TEST_NET_A          NET_IPV4(198, 51, 100, 1)
#define TEST_NET_B          NET_IPV4(192, 0, 2, 2)

struct ip_stats {
    uint64_t received, delivered, bad_header, not_ours, fragments, reassembled,
             reassembly_failed, sent, send_failed, arp_queued, arp_dropped,
             loopback, loopback_dropped;
    uint64_t zero_source;               /* from 0.0.0.0, not a DHCP answer  */
    uint64_t reassembly_options;        /* first pieces with options refused */
    uint64_t reassembly_refused_pieces; /* later pieces of those, dropped at once (K405) */
    uint64_t reassembly_source_limited; /* a sender's own oldest given way (K1071) */
};
void ip_get_stats(struct ip_stats *out);

/* ------------------------------------------------------- the sockets -- */

struct udp_datagram {
    struct list_node node;
    uint32_t source;
    uint16_t port;
    uint32_t length;
    uint8_t  data[];
};

/* The peers an unconnected UDP socket sent to lately: their answers
 * are "replies to our own traffic" and pass the firewall (firewall.h).
 * The oldest is forgotten first; each is good for UDP_PEER_MS. */
struct udp_peer {
    uint32_t address;
    uint16_t port;
    uint64_t sent_ms;                   /* 0: unused */
};
#define UDP_PEERS           4
#define UDP_PEER_MS         30000       /* as long as a DNS answer may take */

struct tcp_range { uint32_t start, end; };
#define TCP_OOO_MAX         8       /* separate pieces held beyond a hole */

/* A TCP connection (inside struct sock). Sequence numbers as in RFC 9293:
 * snd_una..snd_nxt is sent but not acknowledged; snd_max the highest ever
 * sent (snd_nxt goes back to snd_una for a retransmission). */
struct tcp_conn {
    uint32_t state;                     /* SOCKET_STATE_*                   */
    uint32_t iss, snd_una, snd_nxt, snd_max;
    uint32_t snd_wnd, snd_wl1, snd_wl2, max_snd_wnd;
    uint32_t irs, rcv_nxt, rcv_adv;     /* rcv_adv: right edge we advertised */
    uint8_t  snd_wscale, rcv_wscale;    /* window scale shifts (RFC 7323)    */
    bool     ws_ok;                     /* both sides asked for scaling      */
    bool     syn_ws;                    /* the peer's SYN asked for it       */
    uint16_t mss;                       /* the most data we put in a segment */
    uint16_t peer_mss;                  /* what the peer's SYN allowed       */
    uint16_t path_mss;                  /* what our route allows             */
    /* K1071, path MTU (tcp.c PATH MTU): lowered by an ICMP at
     * pmtu_lowered_at (tcp_now), raised again TCP_PMTU_RAISE_MS later;
     * pmtu_may_fragment: held at the floor, sent without "don't
     * fragment". */
    bool     pmtu_lowered, pmtu_may_fragment;
    uint64_t pmtu_lowered_at;
    /* RFC 7323 timestamps (K401; tcp.c TIMESTAMPS). ts_ok: both SYNs
     * carried the option, so every segment does; syn_ts: the peer's SYN
     * did (our SYN-ACK offers it back). Our TSval is tcp_now() +
     * ts_offset (a keyed hash of the four numbers, RFC 7323 5.4: no
     * uptime given away). ts_recent: the peer's TSval we echo (TS.Recent),
     * set at ts_recent_at (tcp_now); last_ack_sent: the ACK number we last
     * sent (Last.ACK.sent). */
    bool     ts_ok, syn_ts;
    uint32_t ts_offset, ts_recent, last_ack_sent;
    uint64_t ts_recent_at;

    /* Send buffer: a ring of sbuf_len bytes from sequence number sbuf_seq;
     * a FIN follows them when fin_queued. */
    uint8_t *sbuf;
    uint32_t sbuf_size, sbuf_head, sbuf_len, sbuf_seq;
    bool     fin_queued;
    /* Receive buffer: rbuf_len bytes in order, not yet read, from
     * rbuf_head; pieces that came early sit after them, at their place
     * in the window (ooo[] says which). */
    uint8_t *rbuf;
    uint32_t rbuf_size, rbuf_head, rbuf_len;
    struct tcp_range ooo[TCP_OOO_MAX];
    uint32_t ooo_count;
    bool     fin_received;              /* in order: the stream has ended    */
    bool     fin_early;                 /* seen beyond a hole, at fin_seq    */
    uint32_t fin_seq;

    /* Timers: TCP's clock (tcp_now) in ms when they go off, 0 = not
     * running. t_accept: a child nobody accepted, idle for too long. */
    uint64_t t_rexmt, t_delack, t_persist, t_keep, t_2msl, t_accept;
    /* Round-trip time (RFC 6298), in ms: srtt and rttvar scaled by 8, 4. */
    uint32_t srtt8, rttvar4, rto;
    bool     have_rtt, timing;
    uint32_t timed_seq;
    uint64_t timed_at;
    uint32_t backoff, persist_backoff, keep_probes;
    /* Congestion (RFC 5681, NewReno RFC 6582), bytes. */
    uint32_t cwnd, ssthresh, dupacks, recover;
    bool     in_recovery;
    uint64_t last_send_ms, last_receive_ms;
    /* Acknowledging. */
    uint32_t delack_segments;
    bool     ack_now;
    /* RFC 5961: challenge ACKs, rate limited. */
    uint64_t challenge_start;
    uint32_t challenges;
    /* ACKs for segments outside the window, rate limited (TCP_ACKS_PER_S):
     * else two machines - or a forged segment - start an ACK storm. */
    uint64_t oow_start;
    uint32_t oow_acks;
    uint32_t retransmits;

    /* A listening socket's children: half-open (SYN received) and ready
     * (established, waiting for accept). */
    struct list_node half_open, ready;
    uint32_t backlog, half_open_count, ready_count;
    struct sock *parent;                /* a child: its listener, until accepted */
    struct list_node child_node;
};

#define SOCK_OUT_PROGRAM    1
#define SOCK_OUT_AGENT      2

struct sock {
    struct kobject   object;            /* first: a handle's object         */
    struct list_node node;              /* in the socket table              */
    uint32_t type;                      /* SOCKET_STREAM / SOCKET_DATAGRAM  */
    uint32_t local_address, remote_address;
    uint16_t local_port, remote_port;
    bool     bound, in_table;
    bool     user_closed;               /* the program let go of it         */
    bool     nonblock, nodelay, reuseaddr, keepalive;
    bool     shut_read, shut_write;
    bool     connected;                 /* UDP: has a default peer          */
    int      error;                     /* pending, negative; 0 = none      */
    uint64_t recv_timeout, send_timeout;    /* ms                           */
    uint32_t rcvbuf_size, sndbuf_size;
    uint32_t uid;
    int64_t  pid;
    uint32_t mtu;                       /* of the route (UDP: max datagram) */
    uint64_t bytes_received, bytes_sent;
    uint32_t charged;                   /* bytes of buffers counted against
                                         * the system's socket memory        */
    bool     uid_charged;               /* counted against its account's
                                         * SOCKETS_PER_USER (a listener's
                                         * child: only once accepted)        */
    struct wait_queue waiters;          /* threads blocked in a call         */
    /* UDP: datagrams received, not yet read. */
    struct list_node udp_queue;
    uint32_t udp_queued;                /* data bytes in it                  */
    uint32_t udp_count;                 /* datagrams in it                   */
    uint32_t udp_charged;               /* bytes (with headers) charged to the
                                         * system's socket memory            */
    struct udp_peer udp_peers[UDP_PEERS];
    /* Connections or datagrams from the network the firewall kept from
     * this socket (a listener on a port nobody allowed): SOCKET_OPT_FIREWALL. */
    uint32_t firewall_drops;
    /* K889: connections and datagrams an agent's program was not given
     * because no grant of its covers the peer (security/agents.c,
     * INCOMING). inet_lock. */
    uint32_t agent_refused;
    /* K1071 (audit 11): the agent whose program made the socket (0: none).
     * A listener of an agent's program judges each SYN by its grants
     * before any answer goes out - a peer they don't cover no longer
     * completes a handshake (and learns the port is open) only to be reset
     * at accept. The accept still judges by the accepting program's agent
     * (a socket can be handed on). The record of a SYN refusal is written
     * by the inet thread, for the socket's owner (socket.c SYN REFUSALS'
     * RECORDS; fresh review r2: before, only at the next accept). */
    uint32_t agent;
    /* K420: a TCP connection this machine started (sock_connect), and for
     * whom the outgoing check decided: SOCK_OUT_PROGRAM (a system program
     * or an app: its app's list) or SOCK_OUT_AGENT (an agent's program:
     * root's rules about it and its grants). 0: not started here (a
     * listener's child). When an app's outgoing list changes, the
     * firewall ends its connections the new list refuses. */
    uint8_t  out_by;
    /* K430: SOCK_OUT_AGENT - the agent's name as the check saw it (""
     * for one removed meanwhile), set with out_by under inet_lock: a
     * block rule about the agent added later ends this connection
     * (firewall.c end_blocked_connections). */
    char     out_agent[NET_FW_APP_NAME_MAX];
    /* K422: the adapter a TCP connection runs on, for the firewall's
     * profile when a rule change ends connections: a listener's child,
     * the one its SYN came in on; one started here, the one its route
     * went out on (FIREWALL_ADAPTER_UNKNOWN: loopback, or not known). */
    uint8_t  fw_adapter;
    /* Whose it is, for the connection log (netlog.h; G7). */
    struct netlog_tag log;
    struct tcp_conn tcp;
};

/* ---------------------------------------------------------- socket.c -- */

/* The socket API for the kernel (the system call and the tests use it).
 * Buffers here are KERNEL memory. Waiting follows the socket's options
 * (timeouts, non-blocking). */
int  sock_create(uint32_t type, struct sock **out);
void sock_close(struct sock *s);                /* the creator's reference */
/* Tests only (agents_reach_test.c): called in SOCKET_ACCEPT between the
 * agent check and the install, with agent_map_lock held. NULL: none. */
void sock_test_agent_accept_hook(void (*hook)(void));
/* Off again, for the test runner (src/test/ktest_knobs.c); true if it was on. */
bool sock_test_agent_accept_hook_disarm(void);
int  sock_bind(struct sock *s, uint32_t address, uint16_t port);
int  sock_listen(struct sock *s, uint32_t backlog);
int  sock_accept(struct sock *s, struct sock **out);
int  sock_connect(struct sock *s, uint32_t address, uint16_t port);
/* For the tests only: `hook` runs inside each connect right after its
 * firewall check (K420 review: a rules change racing the connect). */
void sock_test_connect_hook(void (*hook)(void));
long sock_send(struct sock *s, const void *data, size_t size);
long sock_recv(struct sock *s, void *buffer, size_t size);
long sock_sendto(struct sock *s, const void *data, size_t size, uint32_t address, uint16_t port);
long sock_recvfrom(struct sock *s, void *buffer, size_t size, uint32_t *address, uint16_t *port);
/* UDP only: one datagram, and its whole length in *whole (more than the
 * bytes returned if it was cut). -EINVAL on a TCP socket. */
long sock_recv_datagram(struct sock *s, void *buffer, size_t size, uint32_t *address,
                        uint16_t *port, size_t *whole);
int  sock_shutdown(struct sock *s, uint32_t how);
int  sock_setopt(struct sock *s, uint32_t option, uint64_t value);
int64_t sock_getopt(struct sock *s, uint32_t option);
uint32_t sock_poll(struct sock *s);
void sock_info(struct sock *s, struct socket_info *out);
/* SOCKET_LIST: the sockets the caller may see (root: all; others: their
 * own account's), into `out` (kernel memory, up to `max`); returns how
 * many there are to see. Takes inet_lock. */
size_t sock_list_visible(struct socket_info *out, size_t max);

/* The system call (proc/syscall.c's table points here). */
int64_t socket_syscall(uint64_t op, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4);

/* inet_lock held: */
void sock_wake(struct sock *s);                 /* something changed: waiters, pollers */
void sock_table_add(struct sock *s);
void sock_table_remove(struct sock *s);         /* drops the table's reference */
struct sock *sock_lookup_udp(uint32_t local, uint16_t local_port, uint32_t remote,
                             uint16_t remote_port);
struct sock *sock_lookup_tcp(uint32_t local, uint16_t local_port, uint32_t remote,
                             uint16_t remote_port);
struct sock *sock_lookup_tcp_listener(uint32_t local, uint16_t local_port);  /* NULL: none */
struct sock *sock_new_child(struct sock *listener);    /* NULL: no memory */
/* K1071, inet_lock held: may a SYN (or a returning cookie) from `peer`
 * start a connection on listener `l`? (Its agent's grants; socket.c.) */
bool sock_listener_admits(struct sock *l, uint8_t adapter, uint32_t peer, uint16_t peer_port);
/* The inet thread (no lock held): write the agents' records of the SYNs
 * their listeners refused (socket.c SYN REFUSALS' RECORDS). The count of
 * notes a full queue dropped (tests, diagnostics). */
void sock_flush_syn_notes(void);
uint64_t sock_syn_notes_dropped(void);
uint16_t sock_ephemeral_port(uint32_t type);           /* 0: none free  */
/* Buffers for a connection, counted against the system's socket memory:
 * the socket's sizes, or (a child nobody accepted yet) `send` and
 * `receive` bytes; sock_grow_buffers brings them up to the socket's sizes
 * at accept, keeping what they hold (-ENOBUFS: they stay small, and the
 * socket's sizes say so). */
int  sock_alloc_buffers(struct sock *s);
int  sock_alloc_buffers_sized(struct sock *s, uint32_t send, uint32_t receive);
int  sock_grow_buffers(struct sock *s);
void sock_free_buffers(struct sock *s);
size_t sock_count(void);
/* Charge / give back `bytes` of the system's socket memory (UDP queues;
 * sock_alloc_buffers does it for TCP). False: the limit is reached. */
bool sock_charge(uint32_t bytes);
void sock_uncharge(uint32_t bytes);
uint32_t sock_memory_used(void);       /* buffer bytes charged now (the tests) */
#define SOCKETS_MAX             512
#define SOCKETS_PER_USER        256     /* one account: half the system's; root
                                         * is limited by SOCKETS_MAX only   */
#define SOCKET_MEMORY_MAX       (32u * 1024 * 1024)    /* all buffers together */
/* K1061 (socket.c, EACH ACCOUNT'S SHARE): one account other than root at
 * most half the buffers; all of them together leave root a reserve of
 * memory and of the table. */
#define SOCKET_MEMORY_PER_USER  (SOCKET_MEMORY_MAX / 2)
#define SOCKET_MEMORY_ROOT_RESERVE (4u * 1024 * 1024)
#define SOCKETS_ROOT_RESERVE    32
bool sock_charge_for(struct sock *s, uint32_t bytes);  /* system + account */
void sock_uncharge_for(struct sock *s, uint32_t bytes);
uint32_t sock_user_memory(uint32_t uid);        /* the tests */
uint64_t sock_refusals(void);                   /* K1061 refusals so far */
#define SOCKET_BUFFER_DEFAULT   (128u * 1024)
/* Every socket (struct sock.node), inet_lock held: walk it with
 * list_for_each_safe. */
extern struct list_node sock_table;

/* ------------------------------------------------------------- udp.c -- */

/* `adapter`: the one it arrived on (netdev index; FIREWALL_ADAPTER_UNKNOWN
 * for loopback and tests): the firewall's profile is that adapter's. */
void udp_input(uint32_t adapter, uint32_t source, uint32_t destination, const uint8_t *ip,
               size_t ip_length, const uint8_t *udp, size_t length);
void udp_icmp_error(uint32_t source, uint32_t destination, uint16_t source_port,
                    uint16_t destination_port, int error);
long udp_send(struct sock *s, const void *data, size_t size, uint32_t address, uint16_t port);
void udp_release(struct sock *s);       /* drop queued datagrams */
void udp_datagram_free(struct sock *s, struct udp_datagram *d);    /* read or dropped */
#define UDP_QUEUE_DEFAULT   (64u * 1024)
#define UDP_QUEUE_DATAGRAMS 256         /* per socket, however small they are */
/* The bookkeeping a queued datagram costs on top of its data. */
#define UDP_DATAGRAM_COST(length)   ((uint32_t)sizeof(struct udp_datagram) + (uint32_t)(length))

/* ------------------------------------------------------ tcp.c, tcp_out.c -- */

void tcp_input(uint32_t adapter, uint32_t source, uint32_t destination, const uint8_t *tcp,
               size_t length);                 /* adapter: as udp_input's */
void tcp_icmp_error(uint32_t source, uint32_t destination, uint16_t source_port,
                    uint16_t destination_port, uint32_t sequence, int error, uint32_t mtu);
/* The timers, about every 10 ms (the inet thread); returns when the next
 * one is due (uptime ms; UINT64_MAX: none). */
uint64_t tcp_timers(uint64_t now_ms);

/* TCP's clock: uptime in ms - or, while a kernel test holds it, a test
 * clock that stands still until the test moves it (K36). TCP reads time
 * only through tcp_now, so a test can run its timers through minutes in
 * an instant; the host fuzzer does the same by faking timer_uptime_ms.
 * Start freezes it at the current uptime; advance moves it by `ms`,
 * running every timer that comes due on the way, in order; stop gives
 * TCP the real clock back, moving the timers still set to the same
 * distance from it. Only the tests call these: nothing else stops TCP's
 * time. */
uint64_t tcp_now(void);
void tcp_test_clock_start(void);
void tcp_test_clock_advance(uint64_t ms);
void tcp_test_clock_stop(void);
void tcp_init_conn(struct sock *s);
int  tcp_connect(struct sock *s);               /* sends the SYN          */
void tcp_user_close(struct sock *s);            /* the handle was closed  */
void tcp_shutdown_write(struct sock *s);        /* queue a FIN            */
void tcp_abort(struct sock *s, int error);      /* RST, and forget it     */
/* K1071 (the inet thread, no lock held): end, with `error`, every
 * connection whose own address is `address` - or, for 0, every one whose
 * address is no longer usable (ip_address_still_usable) - unless it is
 * ours again. Listeners and TIME_WAIT stay. Returns how many ended. */
size_t tcp_address_gone(uint32_t address, int error);
void tcp_output(struct sock *s);                /* send what may be sent  */
void tcp_send_window_update(struct sock *s);    /* after the program read */
void tcp_send_reset(uint32_t source, uint32_t destination, const uint8_t *tcp, size_t length);
/* The tests: forget how many resets went out this second (TCP_RESETS_PER_S). */
void tcp_reset_rate_limits(void);
void tcp_send_ack(struct sock *s);
void tcp_send_probe(struct sock *s);            /* old seq, no data: "your window?" */
void tcp_send_rst_for(struct sock *s);
int  tcp_prepare(struct sock *s);               /* ISN, MSS, scale: both opens;
                                                 * -EAGAIN without the ISN key */
void tcp_established(struct sock *s);           /* the handshake completed */
void tcp_send_syn(struct sock *s);
/* A SYN-ACK for a listener with no connection behind it (a SYN cookie:
 * `seq` is the cookie): only an MSS option, `window` unscaled. */
void tcp_send_syn_cookie(uint32_t local, uint16_t local_port, uint32_t remote,
                         uint16_t remote_port, uint32_t seq, uint32_t ack, uint16_t window,
                         uint16_t mss);
void tcp_retransmit_first(struct sock *s);
void tcp_set_timer(struct sock *s, uint64_t *timer, uint64_t delay_ms);
uint32_t tcp_receive_window(struct sock *s);
int  tcp_isn(uint32_t local, uint16_t local_port, uint32_t remote, uint16_t remote_port,
             uint32_t *isn);
/* RFC 7323 (K401): our TSval for connection `c` now. */
uint32_t tcp_ts_value(const struct tcp_conn *c);

/* TCP's secrets (tcp_out.c, SECRETS): only from a READY generator.
 * tcp_secrets_prepare makes the ISN key if it isn't made yet, waiting up
 * to TCP_RANDOM_WAIT_MS for the generator (may sleep: no lock held), and
 * says -EAGAIN when it stays unready; connect and listen call it first.
 * tcp_random_key fills a key without waiting (inet_lock may be held):
 * false, and nothing written, when the generator isn't ready. */
#define TCP_RANDOM_WAIT_MS  1000
int  tcp_secrets_prepare(void);
bool tcp_random_key(uint8_t *key, size_t size);
void tcp_forget_cookie_keys(void);              /* inet_lock; tcp.c */
/* The tests: swap the generator (NULL, NULL: the real one again), forget
 * both secrets so the next connect or listen must make them anew, and
 * give every new connection the ISN `isn` (sequence wrap). */
void tcp_set_random_for_tests(int (*secure)(void *, size_t, uint64_t), bool (*ready)(void));
void tcp_forget_secrets_for_tests(void);
void tcp_set_isn_for_tests(bool on, uint32_t isn);
void tcp_enter_closed(struct sock *s, int error);
void tcp_enter_time_wait(struct sock *s);
/* The tests: end every TIME_WAIT connection now (K84; takes inet_lock). */
void tcp_end_time_wait_for_tests(void);
bool tcp_has_unsent_fin(struct sock *s);

/* TIME_WAIT records (K1059; tcp_timewait.c says why): a connection in
 * TIME_WAIT that no program holds is kept as one of these, and its
 * socket freed. inet_lock for all of it. */
struct tcp_tw {
    uint32_t local, remote;
    uint16_t local_port, remote_port;
    uint32_t snd_nxt, rcv_nxt;          /* what our last ACK said          */
    uint32_t ts_offset, ts_recent;      /* RFC 7323, when ts_ok            */
    uint32_t uid;                       /* whose it was: listing only - no
                                         * account is charged for it       */
    uint16_t window;                    /* the window field we last sent   */
    bool     ts_ok, used;
    uint8_t  fw_adapter;                /* K422, for the firewall's profile */
    uint64_t expires;                   /* tcp_now() at the end of 2 x MSL */
    uint64_t challenge_start, oow_start;    /* the per-connection limits of */
    uint32_t challenges, oow_acks;          /* tcp.c, kept here too        */
    uint16_t bucket;
    int16_t  hash_next, older, newer;   /* the hash chain, the age list    */
};
#define TCP_TIME_WAIT_MAX   2048        /* records; the oldest gives way    */
struct tcp_tw *tcp_tw_add(const struct tcp_tw *from);
struct tcp_tw *tcp_tw_lookup(uint32_t local, uint16_t local_port, uint32_t remote,
                             uint16_t remote_port);
void tcp_tw_remove(struct tcp_tw *tw);
void tcp_tw_restart(struct tcp_tw *tw, uint64_t expires);
uint64_t tcp_tw_expire(uint64_t now);           /* the next expiry, or UINT64_MAX */
void tcp_tw_clear(void);
size_t tcp_tw_count(void);
void tcp_tw_rebase(uint64_t was, uint64_t now);
bool tcp_tw_port_used(uint32_t address, uint16_t port);
size_t tcp_tw_list(struct socket_info *out, size_t max, bool root, uint32_t uid);
void tcp_tw_send_ack(const struct tcp_tw *tw);  /* tcp_out.c */
uint16_t tcp_window_field_now(struct sock *s);  /* tcp_out.c: as an ACK would say */
size_t tcp_time_wait_records(void);             /* the tests (takes inet_lock) */

/* Tunables (the tests shorten some). */
extern uint32_t tcp_msl_ms;             /* TIME_WAIT lasts 2 x MSL          */
extern uint32_t tcp_keepalive_idle_ms;
#define TCP_RTO_INITIAL     1000
#define TCP_RTO_MIN         200
#define TCP_RTO_MAX         60000
#define TCP_DELACK_MS       40
#define TCP_SYN_RETRIES     5
#define TCP_DATA_RETRIES    12
#define TCP_FIN_WAIT2_MS    60000       /* an orphan waiting for the peer's FIN */
#define TCP_HALF_OPEN_MAX   256         /* in the whole system; when full (or a
                                         * listener's backlog is), SYNs are
                                         * answered with SYN cookies        */
#define TCP_PER_REMOTE_MAX  16          /* a listener's children from one
                                         * address (not loopback): more
                                         * half-open ones get cookies, more
                                         * established ones nothing         */
#define TCP_UNACCEPTED_BUFFER 4096      /* each way, for a connection nobody
                                         * accepted yet; the socket's own
                                         * sizes once it is                 */
#define TCP_UNACCEPTED_IDLE_MS 60000    /* nobody accepted it and nothing came
                                         * for this long: reset             */
#define TCP_COOKIE_PERIOD_MS 64000      /* a SYN cookie's key lives two of these */
#define TCP_DEFAULT_MSS     536         /* RFC 9293, without an MSS option   */
/* Path MTU (K1071; tcp.c PATH MTU). A router's "fragmentation needed"
 * lowers a connection's segments, never below TCP_PMTU_MIN: an MTU
 * reported lower (or 0, from a router older than RFC 1191) holds the
 * connection at the floor with "don't fragment" off, so a really small
 * link fragments it instead of losing it. TCP_PMTU_RAISE_MS after the
 * last lowering the route's own size is tried again (RFC 1191 6.3). */
#define TCP_PMTU_MIN        552         /* 512 bytes of data + 40 of headers */
#define TCP_PMTU_RAISE_MS   600000      /* RFC 1191 6.3: "10 minutes"       */
#define TCP_RESETS_PER_S    100         /* resets to the network, all together */
#define TCP_ACKS_PER_S      20          /* per connection: ACKs that answer
                                         * segments outside the window      */
#define TCP_ORPHAN_PROBES   8           /* zero-window probes a connection no
                                         * program holds may send, then it
                                         * is given up                       */

/* The counters. Every one is _Atomic (K1071, audit 11 net-correctness 8):
 * they are bumped both under inet_lock and outside it (a segment's first
 * checks, resets to unknown peers), and a plain ++ beside an atomic add
 * lost counts - honest machine-readable state must not. With the type,
 * every ++ is an atomic add; a plain one can't be written by mistake. */
struct tcp_stats {
    _Atomic uint64_t segments_in, segments_out, retransmits, fast_retransmits, timeouts,
             resets_in, resets_out, challenge_acks, bad_checksum, dropped,
             syn_dropped, active_opens, passive_opens, ooo_segments,
             resets_limited, acks_limited, orphans_given_up, cookies_sent,
             cookies_accepted, cookies_refused, remote_limited, unaccepted_timeouts,
             random_not_ready, cookies_unready,
             paws_dropped, ts_missing_dropped;  /* K401: RFC 7323 5.3 R1, 3.2 */
    _Atomic uint64_t time_wait_records,         /* K1059: sockets turned into records  */
             time_wait_evicted,         /* ... the oldest given way, table full */
             time_wait_reopened;        /* K1060: ended by a newer SYN          */
    _Atomic uint64_t address_gone,              /* K1071: ended, their address went     */
             pmtu_lowered,              /* ... path MTU lowered by an ICMP      */
             pmtu_floored,              /* ... of those, held at the floor      */
             pmtu_raised;               /* ... raised again after the quiet time */
    _Atomic uint64_t agent_syn_refused;         /* K1071: SYNs an agent's grants refused */
};
void tcp_get_stats(struct tcp_stats *out);
extern struct tcp_stats tcp_stats;

#endif

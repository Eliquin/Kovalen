/*
 * sockets.h - the easy way to use the network, on top of the socket
 * system calls in kovalen.h (which abi/socket.h explains).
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

#include "kovalen.h"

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

/* ---- the firewall (abi/net.h, "THE FIREWALL"; src/net/firewall.h) ---- */
static inline int firewall_status(struct net_fw_status *out)
{ return (int)syscall2(SYS_NET, NET_FW_STATUS, out); }
/* Up to `max` allow rules; returns how many there are. */
static inline int firewall_rules(struct net_fw_rule *out, size_t max)
{ return (int)syscall3(SYS_NET, NET_FW_RULES, out, max); }
/* Root only (-EPERM): allow a rule / take it away / switch an option. */
static inline int firewall_add(const struct net_fw_rule *rule)
{ return (int)syscall2(SYS_NET, NET_FW_ADD, rule); }
static inline int firewall_remove(const struct net_fw_rule *rule)
{ return (int)syscall2(SYS_NET, NET_FW_REMOVE, rule); }
static inline int firewall_set(uint32_t option, int on)
{ return (int)syscall3(SYS_NET, NET_FW_SET, option, on ? 1 : 0); }
/* The last drops, newest first; returns how many are remembered. */
static inline int firewall_drops(struct net_fw_drop *out, size_t max)
{ return (int)syscall3(SYS_NET, NET_FW_DROPS, out, max); }
/* NET_FW_CHECK_BLOCKED / _ALLOWED / _SOME for a port from the network. */
static inline int firewall_check(uint32_t protocol, uint16_t port)
{ return (int)syscall3(SYS_NET, NET_FW_CHECK, protocol, port); }
static inline int firewall_clear(void)
{ return (int)syscall1(SYS_NET, NET_FW_CLEAR); }
/* G7b's rule model (abi/net.h, THE RULE MODEL). add: the new id, or an
 * error; root only for add, remove and networks set. */
static inline int64_t firewall_rule_add(const struct net_fw_rule2 *rule)
{ return syscall2(SYS_NET, NET_FW_RULE_ADD, rule); }
static inline int firewall_rule_remove(uint32_t id)
{ return (int)syscall2(SYS_NET, NET_FW_RULE_REMOVE, id); }
/* The record: a struct net_fw_report, then the rules, in `size` bytes. */
static inline int firewall_report(void *out, size_t size)
{ return (int)syscall3(SYS_NET, NET_FW_REPORT, out, size); }
static inline int firewall_explain(struct net_fw_explain *io)
{ return (int)syscall2(SYS_NET, NET_FW_EXPLAIN, io); }
static inline int firewall_network_set(const struct net_fw_network *n)
{ return (int)syscall2(SYS_NET, NET_FW_NETWORK_SET, n); }
static inline int firewall_networks(struct net_fw_network *out, size_t max)
{ return (int)syscall3(SYS_NET, NET_FW_NETWORKS, out, max); }
/* Pinned ARP entries per network (K807; abi/net.h NET_FW_ARP_PIN_SET). */
static inline int arp_pin_set(const struct net_arp_pin *pin)
{ return (int)syscall2(SYS_NET, NET_FW_ARP_PIN_SET, pin); }
static inline int arp_pins(struct net_arp_pin *out, size_t max)
{ return (int)syscall3(SYS_NET, NET_FW_ARP_PINS, out, max); }

/* For a server that just bound or started listening on socket `s`: if
 * the firewall keeps the network from reaching it, print why and how to
 * change that (prefixed with `program`). Returns the NET_FW_CHECK_*
 * answer, or a negative error. */
int socket_firewall_warning(int s, const char *program);

#endif

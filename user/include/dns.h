/*
 * dns.h - turning names into addresses, for programs.
 *
 *   uint32_t address;
 *   int err = dns_resolve("example.org", &address, 5000);
 *
 * The resolver lives in the program (user/lib/dns_client.c), not in the
 * kernel: it is just a UDP conversation with a DNS server, which a
 * program can have with sockets like any other. In order it tries
 *   1. a number like "10.0.2.2" - no lookup at all;
 *   2. a localhost name - "localhost" and any name ending in
 *      ".localhost" (RFC 6761) - is 127.0.0.1, always, never asked of a
 *      server (an AAAA question about one: -ENODATA, no IPv6 here); then
 *      the file /config/hosts, lines of "ADDRESS NAME [NAME...]" with #
 *      comments;
 *   3. its cache of earlier answers (until their TTL runs out);
 *   4. the DNS servers: your own, if you chose some ([dns] in the
 *      "network" settings, below), else those DHCP gave (net_dns()),
 *      one after another, each
 *      question with a new random ID from a new random port, waiting a
 *      little longer each round, until the time is up. An answer too
 *      long for UDP is asked again over TCP. A name without a dot is
 *      tried with the DHCP domain added first ("printer" -> "printer.lan").
 *
 * The messages themselves - and every check on what comes back - are
 * lib/dns.c, shared with the kernel's tests. No DNSSEC: like most
 * programs, we trust the network's DNS server.
 */
#ifndef USER_DNS_H
#define USER_DNS_H

#include "kovalen.h"
#include "lib/dns.h"

/*
 * YOUR OWN DNS SERVERS (Settings > Network, or `config set network ...`):
 *   [dns] mode    = "custom"            ("automatic", the default: DHCP's)
 *   [dns] servers = ["1.1.1.1", "9.9.9.9"]   up to NET_DNS_SERVERS_MAX
 * in the settings domain "network" (settings.h) - /config is each
 * person's own, so these are the servers YOUR programs ask. A list with
 * no usable address counts as "automatic". dns_custom_servers() reads
 * them: how many there are (0: use DHCP's).
 */
#define DNS_SETTINGS_DOMAIN "network"
size_t dns_custom_servers(uint32_t *out, size_t max);

/* Errors besides the usual: -ENOENT (no such name), -ENODATA (the name
 * exists but has no address of that kind), -ETIMEDOUT (no server
 * answered), -ENETDOWN (no DNS server known: no network?), -EINVAL (not a
 * valid name), -EIO (the servers failed or answered nonsense), -EAGAIN
 * (the kernel's random generator wasn't ready within a second: a question
 * with a guessable ID is never sent). */

/* The first IPv4 address of `host`. 0 or a negative error. */
int dns_resolve(const char *host, uint32_t *address, uint64_t timeout_ms);

struct dns_options {
    uint32_t server;            /* 0: the DHCP servers; else only this one */
    uint16_t port;              /* 0: 53 */
    uint16_t type;              /* 0: DNS_TYPE_A; or DNS_TYPE_AAAA */
    uint64_t timeout_ms;        /* 0: 5000 */
    bool     no_cache;          /* ask the server even if we know */
    bool     no_hosts;          /* skip /config/hosts (localhost names are
                                   still answered here: RFC 6761) */
};

/* The full answer: every address, the canonical name, the TTL, which
 * server said so. `options` may be NULL. 0 or a negative error. */
struct dns_lookup_result {
    struct dns_answer answer;
    uint32_t server;            /* who answered (0: cache, hosts or a number) */
    bool     from_cache;
    bool     from_hosts;
    bool     over_tcp;
    uint32_t attempts;          /* questions sent */
    uint64_t elapsed_ms;
};
int dns_lookup(const char *host, const struct dns_options *options,
               struct dns_lookup_result *out);

/* "93.184.216.34" from a host-order address (`out`: at least 16 bytes). */
void dns_format_ipv4(uint32_t address, char *out);
/* "2001:db8::1" style, compressed (`out`: at least 40 bytes). */
void dns_format_ipv6(const uint8_t address[16], char *out);
/* Readable words for a negative error from dns_lookup. */
const char *dns_error_text(int error);

#endif

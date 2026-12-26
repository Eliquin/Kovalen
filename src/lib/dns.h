/*
 * lib/dns.h - DNS messages (RFC 1035): building a question, reading an
 * answer, and remembering answers for as long as they may be kept.
 *
 * Pure code - no system calls, no memory allocation - so the same file
 * is compiled into the kernel (where the tests feed it hostile packets,
 * src/lib/dns_test.c) and into the user library (where the resolver,
 * user/lib/dns_client.c, uses it to talk to real servers).
 *
 * A DNS message is a 12-byte header, then the question ("what is the A
 * record of example.org?"), then answer records. Names are LABELS -
 * length byte, letters - ending with a 0: "\7example\3org\0". To save
 * space a name may end with a POINTER (two bytes, top bits 11) to the
 * rest of the name somewhere earlier in the message. Everything in an
 * answer comes from the network, so every length, count and pointer is
 * checked before it is believed; pointers may only point BACKWARDS (that
 * alone makes loops impossible) and a name may be at most 255 bytes.
 */
#ifndef LIB_DNS_H
#define LIB_DNS_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#define DNS_PORT            53
#define DNS_UDP_MAX         512     /* a classic UDP answer's limit */
#define DNS_MESSAGE_MAX     4096    /* what we accept at all (TCP too) */
#define DNS_NAME_MAX        253     /* "a.b.c" as text, without the final dot */
#define DNS_TYPE_A          1
#define DNS_TYPE_CNAME      5
#define DNS_TYPE_AAAA       28
#define DNS_CLASS_IN        1
#define DNS_ADDRESSES_MAX   8
#define DNS_IPV6_MAX        4
#define DNS_CNAME_MAX       8       /* links followed in a chain */
#define DNS_TTL_MAX         86400   /* never keep anything longer than a day */

/* What an answer said. */
enum dns_status {
    DNS_OK = 0,             /* records found (count may still be 0: "no data") */
    DNS_NO_SUCH_NAME,       /* NXDOMAIN: the name doesn't exist */
    DNS_SERVER_FAILED,      /* SERVFAIL, REFUSED, ...: ask another server */
    DNS_TRUNCATED,          /* too long for UDP: ask again over TCP */
    DNS_MALFORMED,          /* not a valid answer to our question: ignore it */
};

struct dns_answer {
    enum dns_status status;
    uint32_t count;                         /* addresses[0..count) */
    uint32_t addresses[DNS_ADDRESSES_MAX];  /* host order, as abi/net.h */
    uint32_t ipv6_count;
    uint8_t  ipv6[DNS_IPV6_MAX][16];
    uint32_t ttl;                           /* seconds the answer may be kept */
    char     canonical[DNS_NAME_MAX + 1];   /* the end of the CNAME chain */
};

/* Is `name` a host name we can ask about ("example.org", "a-b.c.")?
 * Labels of 1-63 letters, digits, '-' or '_', 253 characters at most. */
bool dns_name_valid(const char *name);

/* Is `name` a localhost name (RFC 6761 section 6.3): "localhost" or a
 * name ending in ".localhost", with or without one final dot, in any
 * case, and otherwise a valid name (dns_name_valid)? A resolver answers
 * these itself with the loopback address and never asks a server: a
 * server's answer could send "localhost" traffic off the machine. */
bool dns_is_localhost_name(const char *name);

/* A question for `name`'s records of `type`, with recursion wanted.
 * Returns its length, or 0 if the name is invalid or `capacity` too small. */
size_t dns_build_query(uint8_t *out, size_t capacity, uint16_t id, const char *name,
                       uint16_t type);

/* Read the name at `offset` of `message` (following pointers) as text
 * into `out` (DNS_NAME_MAX + 1 bytes). *next = the offset after the name
 * where it was written (not where pointers led). False if malformed. */
bool dns_read_name(const uint8_t *message, size_t length, size_t offset, char *out,
                   size_t *next);

/* Check `message` is the answer to our question (`id`, `name`, `type`)
 * and take out the addresses, following CNAMEs from `name`. *out is
 * always filled in; out->status says what came of it. */
void dns_parse_answer(const uint8_t *message, size_t length, uint16_t id, const char *name,
                      uint16_t type, struct dns_answer *out);

/* ---------------------------------------------------------- the cache -- */

/* Answers remembered until their TTL runs out. "No such name" is
 * remembered too (60 s at most), so a typo isn't asked for again and
 * again. The oldest entry makes room when it is full. */
#define DNS_CACHE_SIZE      32
#define DNS_NEGATIVE_TTL    60

struct dns_cache_entry {
    bool     used;
    uint16_t type;
    uint64_t expires_ms;
    uint64_t stored_ms;
    char     name[DNS_NAME_MAX + 1];        /* lower case */
    struct dns_answer answer;
};

struct dns_cache {
    struct dns_cache_entry entries[DNS_CACHE_SIZE];
};

void dns_cache_clear(struct dns_cache *cache);
/* Remember `answer` (DNS_OK or DNS_NO_SUCH_NAME only) at time `now_ms`. */
void dns_cache_put(struct dns_cache *cache, const char *name, uint16_t type,
                   const struct dns_answer *answer, uint64_t now_ms);
/* True and *out filled in if a live answer is known; its TTL is what is
 * left of it. */
bool dns_cache_get(struct dns_cache *cache, const char *name, uint16_t type,
                   uint64_t now_ms, struct dns_answer *out);

#endif

/*
 * dns_test.c - tests for lib/dns.c: questions built byte for byte,
 * answers read correctly, and - most of it - answers built to hurt:
 * pointer loops, lengths running off the end, forged and off-chain
 * records, then thousands of randomly damaged answers. And the cache.
 */
#include <stdint.h>
#include "lib/dns.h"
#include "lib/string.h"
#include "mm/kheap.h"
#include "lib/format.h"
#include "test/ktest.h"

/* ------------------------------------------- building test answers -- */

struct msg {
    uint8_t b[600];
    size_t n;
};

static void put8(struct msg *m, uint8_t v)  { if (m->n < sizeof m->b) m->b[m->n++] = v; }
static void put16(struct msg *m, uint16_t v) { put8(m, (uint8_t)(v >> 8)); put8(m, (uint8_t)v); }
static void put32(struct msg *m, uint32_t v) { put16(m, (uint16_t)(v >> 16)); put16(m, (uint16_t)v); }

/* "a.b" as labels, ending with a 0 (or a pointer to `pointer` if not 0). */
static void put_name(struct msg *m, const char *name, uint16_t pointer)
{
    while (*name) {
        const char *dot = strchr(name, '.');
        size_t length = dot ? (size_t)(dot - name) : strlen(name);
        put8(m, (uint8_t)length);
        for (size_t i = 0; i < length; i++)
            put8(m, (uint8_t)name[i]);
        name += length + (dot ? 1 : 0);
    }
    if (pointer)
        put16(m, (uint16_t)(0xC000 | pointer));
    else
        put8(m, 0);
}

/* Header and the question "name A?"; flags 0x8180 = answer, RD, RA. */
static void start(struct msg *m, uint16_t id, uint16_t flags, uint16_t answers, const char *name)
{
    m->n = 0;
    put16(m, id);
    put16(m, flags);
    put16(m, 1);
    put16(m, answers);
    put16(m, 0);
    put16(m, 0);
    put_name(m, name, 0);
    put16(m, DNS_TYPE_A);
    put16(m, DNS_CLASS_IN);
}

/* A record header; the owner is a pointer to `owner` (12: the question). */
static void record(struct msg *m, uint16_t owner, uint16_t type, uint32_t ttl, uint16_t length)
{
    put16(m, (uint16_t)(0xC000 | owner));
    put16(m, type);
    put16(m, DNS_CLASS_IN);
    put32(m, ttl);
    put16(m, length);
}

static void parse(const struct msg *m, uint16_t id, const char *name, struct dns_answer *a)
{
    dns_parse_answer(m->b, m->n, id, name, DNS_TYPE_A, a);
}

/* ---------------------------------------------------------- the tests -- */

KTEST(dns_names_are_checked_and_queries_built_exactly)
{
    KCHECK(dns_name_valid("example.org"));
    KCHECK(dns_name_valid("example.org."));
    KCHECK(dns_name_valid("a-b_c.d9"));
    KCHECK(dns_name_valid("localhost"));
    KCHECK(!dns_name_valid(""));
    KCHECK(!dns_name_valid("."));
    KCHECK(!dns_name_valid("a..b"));
    KCHECK(!dns_name_valid(".a"));
    KCHECK(!dns_name_valid("a b"));
    KCHECK(!dns_name_valid("a/b"));
    char label[70];
    memset(label, 'x', 64);
    label[64] = '\0';
    KCHECK(!dns_name_valid(label));             /* a label of 64 */
    label[63] = '\0';
    KCHECK(dns_name_valid(label));
    char longname[300];
    for (int i = 0; i < 127; i++) {
        longname[2 * i] = 'a';
        longname[2 * i + 1] = '.';
    }
    longname[253] = '\0';                       /* "a.a.....a" 253 characters */
    KCHECK(dns_name_valid(longname));
    longname[253] = 'a';
    longname[254] = '\0';
    KCHECK(!dns_name_valid(longname));

    uint8_t q[64];
    size_t n = dns_build_query(q, sizeof q, 0xBEEF, "ab.c", DNS_TYPE_A);
    static const uint8_t expect[] = {
        0xBE, 0xEF, 0x01, 0x00, 0, 1, 0, 0, 0, 0, 0, 0,
        2, 'a', 'b', 1, 'c', 0, 0, 1, 0, 1,
    };
    KCHECK_EQ(n, sizeof expect);
    KCHECK_EQ(memcmp(q, expect, sizeof expect), 0);
    KCHECK_EQ(dns_build_query(q, sizeof q, 1, "ab.c.", DNS_TYPE_A), sizeof expect);
    KCHECK_EQ(dns_build_query(q, 10, 1, "ab.c", DNS_TYPE_A), 0);   /* too small */
    KCHECK_EQ(dns_build_query(q, sizeof q, 1, "a..c", DNS_TYPE_A), 0);
}

KTEST(dns_reads_addresses_and_follows_cname_chains)
{
    struct msg m;
    struct dns_answer a;
    /* example.org -> 93.184.216.34 and .35, TTLs 300 and 100. */
    start(&m, 7, 0x8180, 2, "example.org");
    record(&m, 12, DNS_TYPE_A, 300, 4);
    put32(&m, 0x5DB8D822);
    record(&m, 12, DNS_TYPE_A, 100, 4);
    put32(&m, 0x5DB8D823);
    parse(&m, 7, "EXAMPLE.org.", &a);           /* case and final dot don't matter */
    KCHECK_EQ(a.status, DNS_OK);
    KCHECK_EQ(a.count, 2);
    KCHECK_EQ(a.addresses[0], 0x5DB8D822);
    KCHECK_EQ(a.addresses[1], 0x5DB8D823);
    KCHECK_EQ(a.ttl, 100);                      /* the shortest */

    /* www.x.org -> CNAME cdn.x.org -> CNAME edge.y.net -> 10.1.2.3,
     * records out of order, names compressed against each other; plus
     * an address for a name NOT on the chain, which must be ignored. */
    start(&m, 9, 0x8180, 4, "www.x.org");       /* question name at 12; "x.org" at 16 */
    record(&m, 12, DNS_TYPE_A, 50, 4);          /* www.x.org A: but it's a CNAME... */
    put32(&m, 0x06060606);                      /* ...this is the forged one */
    size_t cdn_record = m.n;
    record(&m, 12, DNS_TYPE_CNAME, 600, 6);
    put8(&m, 3); put8(&m, 'c'); put8(&m, 'd'); put8(&m, 'n'); put16(&m, 0xC000 | 16);
    uint16_t cdn = (uint16_t)(cdn_record + 12); /* the name "cdn.x.org" in that record */
    size_t edge_record = m.n;
    record(&m, 0, DNS_TYPE_A, 900, 4);          /* edge.y.net A (owner fixed below) */
    put32(&m, 0x0A010203);
    record(&m, cdn, DNS_TYPE_CNAME, 200, 12);
    uint16_t edge = (uint16_t)m.n;
    put_name(&m, "edge.y.net", 0);
    /* Point the address record's owner at "edge.y.net" - a pointer
     * FORWARD, which is not allowed... */
    m.b[edge_record] = (uint8_t)(0xC0 | edge >> 8);
    m.b[edge_record + 1] = (uint8_t)edge;
    parse(&m, 9, "www.x.org", &a);
    KCHECK_EQ(a.status, DNS_MALFORMED);
    /* ...so build it the right way round: the address after the CNAME,
     * and the forged address for www.x.org itself still ignored. */
    start(&m, 9, 0x8180, 4, "www.x.org");
    record(&m, 12, DNS_TYPE_A, 50, 4);
    put32(&m, 0x06060606);
    record(&m, 12, DNS_TYPE_CNAME, 600, 6);
    cdn = (uint16_t)(m.n);
    put8(&m, 3); put8(&m, 'c'); put8(&m, 'd'); put8(&m, 'n'); put16(&m, 0xC000 | 16);
    record(&m, cdn, DNS_TYPE_CNAME, 200, 12);
    edge = (uint16_t)m.n;
    put_name(&m, "edge.y.net", 0);
    record(&m, edge, DNS_TYPE_A, 900, 4);
    put32(&m, 0x0A010203);
    parse(&m, 9, "www.x.org", &a);
    KCHECK_EQ(a.status, DNS_OK);
    KCHECK_EQ(a.count, 1);
    KCHECK_EQ(a.addresses[0], 0x0A010203);
    KCHECK_STR_EQ(a.canonical, "edge.y.net");
    KCHECK_EQ(a.ttl, 200);
    (void)cdn_record;
}

KTEST(dns_rejects_answers_that_are_not_ours)
{
    struct msg m;
    struct dns_answer a;
    start(&m, 7, 0x8180, 1, "example.org");
    record(&m, 12, DNS_TYPE_A, 300, 4);
    put32(&m, 0x01020304);
    parse(&m, 8, "example.org", &a);            /* a different ID */
    KCHECK_EQ(a.status, DNS_MALFORMED);
    parse(&m, 7, "example.com", &a);            /* a different question */
    KCHECK_EQ(a.status, DNS_MALFORMED);
    dns_parse_answer(m.b, m.n, 7, "example.org", DNS_TYPE_AAAA, &a);
    KCHECK_EQ(a.status, DNS_MALFORMED);
    m.b[2] &= 0x7F;                             /* QR clear: a question */
    parse(&m, 7, "example.org", &a);
    KCHECK_EQ(a.status, DNS_MALFORMED);
    m.b[2] |= 0x80;
    m.b[5] = 2;                                 /* two questions */
    parse(&m, 7, "example.org", &a);
    KCHECK_EQ(a.status, DNS_MALFORMED);
    m.b[5] = 1;
    m.b[7] = 2;                                 /* says 2 answers, has 1 */
    parse(&m, 7, "example.org", &a);
    KCHECK_EQ(a.status, DNS_MALFORMED);
    m.b[7] = 1;
    parse(&m, 7, "example.org", &a);
    KCHECK_EQ(a.status, DNS_OK);
    /* Every shorter cut of a good answer is refused, never misread. */
    for (size_t cut = 0; cut < m.n; cut++) {
        dns_parse_answer(m.b, cut, 7, "example.org", DNS_TYPE_A, &a);
        KCHECK(a.status != DNS_OK);
    }
    /* An A record with 5 bytes of data isn't an address. */
    start(&m, 7, 0x8180, 1, "example.org");
    record(&m, 12, DNS_TYPE_A, 300, 5);
    put32(&m, 0x01020304);
    put8(&m, 0);
    parse(&m, 7, "example.org", &a);
    KCHECK_EQ(a.status, DNS_OK);
    KCHECK_EQ(a.count, 0);
}

KTEST(dns_survives_pointer_loops_and_bad_lengths)
{
    struct msg m;
    struct dns_answer a;
    char name[DNS_NAME_MAX + 1];
    size_t next;
    /* A pointer to itself, to later bytes, two pointing at each other. */
    uint8_t self[] = { 0xC0, 0x00 };
    KCHECK(!dns_read_name(self, sizeof self, 0, name, &next));
    uint8_t forward[] = { 0xC0, 0x02, 1, 'a', 0 };
    KCHECK(!dns_read_name(forward, sizeof forward, 0, name, &next));
    uint8_t mutual[] = { 1, 'a', 0xC0, 0x04, 1, 'b', 0xC0, 0x00 };
    KCHECK(!dns_read_name(mutual, sizeof mutual, 4, name, &next));  /* b -> a -> (back to b) */
    KCHECK(dns_read_name(mutual, 4, 0, name, &next) == false);      /* cut */
    uint8_t ok[] = { 1, 'a', 0, 1, 'b', 0xC0, 0x00 };
    KCHECK(dns_read_name(ok, sizeof ok, 3, name, &next));
    KCHECK_STR_EQ(name, "b.a");
    KCHECK_EQ(next, 7);
    /* A label running past the end; the reserved 01/10 length bits. */
    uint8_t past[] = { 9, 'a', 'b', 0 };
    KCHECK(!dns_read_name(past, sizeof past, 0, name, &next));
    uint8_t reserved[] = { 0x41, 'a', 0 };
    KCHECK(!dns_read_name(reserved, sizeof reserved, 0, name, &next));
    /* A name longer than 255 bytes made of pointers to pointers. */
    static uint8_t chain[600];
    size_t n = 0;
    chain[n++] = 63;
    memset(chain + n, 'x', 63);
    n += 63;
    chain[n++] = 0;
    for (int i = 0; i < 6; i++) {               /* each adds a label in front */
        size_t previous = i == 0 ? 0 : n - 66;
        chain[n++] = 63;
        memset(chain + n, 'y', 63);
        n += 63;
        chain[n++] = (uint8_t)(0xC0 | previous >> 8);
        chain[n++] = (uint8_t)previous;
    }
    KCHECK(!dns_read_name(chain, n, n - 66, name, &next));
    KCHECK(dns_read_name(chain, n, 65, name, &next));   /* 2 labels: fine */
    /* Dots, spaces or control bytes inside a label: refused. */
    uint8_t dotted[] = { 3, 'a', '.', 'b', 0 };
    KCHECK(!dns_read_name(dotted, sizeof dotted, 0, name, &next));
    uint8_t control[] = { 2, 'a', '\n', 0 };
    KCHECK(!dns_read_name(control, sizeof control, 0, name, &next));

    /* An answer whose record length runs past the end. */
    start(&m, 1, 0x8180, 1, "a.b");
    record(&m, 12, DNS_TYPE_A, 300, 400);
    put32(&m, 0x01020304);
    parse(&m, 1, "a.b", &a);
    KCHECK_EQ(a.status, DNS_MALFORMED);
    /* A CNAME loop: a.b -> c.d -> a.b. */
    start(&m, 1, 0x8180, 2, "a.b");
    record(&m, 12, DNS_TYPE_CNAME, 300, 5);
    uint16_t cd = (uint16_t)m.n;
    put_name(&m, "c.d", 0);
    record(&m, cd, DNS_TYPE_CNAME, 300, 2);
    put16(&m, 0xC000 | 12);
    parse(&m, 1, "a.b", &a);
    KCHECK_EQ(a.status, DNS_MALFORMED);
    /* A CNAME whose target spills out of its record. */
    start(&m, 1, 0x8180, 1, "a.b");
    record(&m, 12, DNS_TYPE_CNAME, 300, 2);
    put_name(&m, "c.d", 0);
    parse(&m, 1, "a.b", &a);
    KCHECK_EQ(a.status, DNS_MALFORMED);
    /* A huge TTL is cut to a day; a "negative" one (top bit) is 0. */
    start(&m, 1, 0x8180, 1, "a.b");
    record(&m, 12, DNS_TYPE_A, 0xFFFFFFF0u, 4);
    put32(&m, 1);
    parse(&m, 1, "a.b", &a);
    KCHECK_EQ(a.ttl, 0);
    start(&m, 1, 0x8180, 1, "a.b");
    record(&m, 12, DNS_TYPE_A, 0x7FFFFFF0u, 4);
    put32(&m, 1);
    parse(&m, 1, "a.b", &a);
    KCHECK_EQ(a.ttl, DNS_TTL_MAX);
}

KTEST(dns_status_codes_and_truncation)
{
    struct msg m;
    struct dns_answer a;
    start(&m, 3, 0x8183, 0, "nope.example");   /* NXDOMAIN */
    parse(&m, 3, "nope.example", &a);
    KCHECK_EQ(a.status, DNS_NO_SUCH_NAME);
    start(&m, 3, 0x8182, 0, "x.example");      /* SERVFAIL */
    parse(&m, 3, "x.example", &a);
    KCHECK_EQ(a.status, DNS_SERVER_FAILED);
    start(&m, 3, 0x8185, 0, "x.example");      /* REFUSED */
    parse(&m, 3, "x.example", &a);
    KCHECK_EQ(a.status, DNS_SERVER_FAILED);
    start(&m, 3, 0x8380, 0, "x.example");      /* TC */
    parse(&m, 3, "x.example", &a);
    KCHECK_EQ(a.status, DNS_TRUNCATED);
    start(&m, 3, 0x8180, 0, "x.example");      /* no records: "no data" */
    parse(&m, 3, "x.example", &a);
    KCHECK_EQ(a.status, DNS_OK);
    KCHECK_EQ(a.count, 0);
    KCHECK(a.ttl <= DNS_NEGATIVE_TTL);
    /* More addresses than we keep: the first DNS_ADDRESSES_MAX. */
    start(&m, 3, 0x8180, 20, "many.example");
    for (uint32_t i = 0; i < 20; i++) {
        record(&m, 12, DNS_TYPE_A, 60, 4);
        put32(&m, i + 1);
    }
    parse(&m, 3, "many.example", &a);
    KCHECK_EQ(a.status, DNS_OK);
    KCHECK_EQ(a.count, DNS_ADDRESSES_MAX);
    KCHECK_EQ(a.addresses[7], 8);
}

KTEST(dns_random_damage_never_crashes_or_misleads)
{
    struct msg good;
    start(&good, 0x4242, 0x8180, 3, "www.x.org");
    record(&good, 12, DNS_TYPE_CNAME, 600, 6);
    uint16_t cdn = (uint16_t)good.n;
    put8(&good, 3); put8(&good, 'c'); put8(&good, 'd'); put8(&good, 'n'); put16(&good, 0xC000 | 16);
    record(&good, cdn, DNS_TYPE_A, 60, 4);
    put32(&good, 0x0A000001);
    record(&good, cdn, DNS_TYPE_A, 60, 4);
    put32(&good, 0x0A000002);
    struct dns_answer a;
    dns_parse_answer(good.b, good.n, 0x4242, "www.x.org", DNS_TYPE_A, &a);
    KCHECK_EQ(a.status, DNS_OK);
    KCHECK_EQ(a.count, 2);

    struct msg m;
    uint64_t r = 0xDEADBEEFCAFEull;
    unsigned ok = 0;
    for (int i = 0; i < 30000; i++) {
        m = good;
        int flips = 1 + (int)(r % 4);
        for (int f = 0; f < flips; f++) {
            r ^= r << 13; r ^= r >> 7; r ^= r << 17;
            m.b[r % m.n] = (uint8_t)(r >> 32);
        }
        if (i % 7 == 0)
            m.n = (size_t)(r % (m.n + 1));
        dns_parse_answer(m.b, m.n, 0x4242, "www.x.org", DNS_TYPE_A, &a);
        KCHECK(a.count <= DNS_ADDRESSES_MAX);
        KCHECK(a.ipv6_count == 0);
        KCHECK(strnlen(a.canonical, sizeof a.canonical) <= DNS_NAME_MAX);
        if (a.status == DNS_OK)
            ok++;
    }
    KCHECK(ok > 0);                             /* some damage is harmless */
    /* Pure garbage, every length up to 600. */
    for (size_t n = 0; n <= 600; n++) {
        for (size_t j = 0; j < n; j++) {
            r ^= r << 13; r ^= r >> 7; r ^= r << 17;
            m.b[j < sizeof m.b ? j : 0] = (uint8_t)r;
        }
        uint16_t id = (uint16_t)(m.b[0] << 8 | m.b[1]);   /* past the first check */
        dns_parse_answer(m.b, n < sizeof m.b ? n : sizeof m.b, id, "a.b", DNS_TYPE_A, &a);
        KCHECK(a.count <= DNS_ADDRESSES_MAX);
    }
}

KTEST(dns_cache_keeps_answers_for_their_ttl_only)
{
    struct dns_cache *cache = kmalloc(sizeof *cache);
    KCHECK(cache != NULL);
    dns_cache_clear(cache);
    struct dns_answer a = { .status = DNS_OK, .count = 1, .addresses = { 0x01020304 }, .ttl = 10 };
    struct dns_answer got;
    KCHECK(!dns_cache_get(cache, "example.org", DNS_TYPE_A, 0, &got));
    dns_cache_put(cache, "Example.ORG.", DNS_TYPE_A, &a, 1000);
    KCHECK(dns_cache_get(cache, "example.org", DNS_TYPE_A, 1000, &got));
    KCHECK_EQ(got.addresses[0], 0x01020304);
    KCHECK_EQ(got.ttl, 10);
    KCHECK(dns_cache_get(cache, "EXAMPLE.org", DNS_TYPE_A, 6000, &got));
    KCHECK_EQ(got.ttl, 5);                      /* what is left */
    KCHECK(!dns_cache_get(cache, "example.org", DNS_TYPE_AAAA, 6000, &got));
    KCHECK(!dns_cache_get(cache, "example.org", DNS_TYPE_A, 11000, &got));  /* expired */
    KCHECK(!dns_cache_get(cache, "example.org", DNS_TYPE_A, 2000, &got));   /* and forgotten */

    /* TTL 0, failures and malformed answers are never kept. */
    a.ttl = 0;
    dns_cache_put(cache, "zero.org", DNS_TYPE_A, &a, 0);
    KCHECK(!dns_cache_get(cache, "zero.org", DNS_TYPE_A, 0, &got));
    struct dns_answer failed = { .status = DNS_SERVER_FAILED, .ttl = 100 };
    dns_cache_put(cache, "fail.org", DNS_TYPE_A, &failed, 0);
    KCHECK(!dns_cache_get(cache, "fail.org", DNS_TYPE_A, 0, &got));
    /* "No such name" is kept, but for 60 s at most. */
    struct dns_answer missing = { .status = DNS_NO_SUCH_NAME, .ttl = 3600 };
    dns_cache_put(cache, "typo.org", DNS_TYPE_A, &missing, 0);
    KCHECK(dns_cache_get(cache, "typo.org", DNS_TYPE_A, 59000, &got));
    KCHECK_EQ(got.status, DNS_NO_SUCH_NAME);
    KCHECK(!dns_cache_get(cache, "typo.org", DNS_TYPE_A, 60000, &got));
    /* A huge TTL is cut to a day. */
    a.ttl = 0xFFFFFFFFu;
    dns_cache_put(cache, "long.org", DNS_TYPE_A, &a, 0);
    KCHECK(dns_cache_get(cache, "long.org", DNS_TYPE_A, 0, &got));
    KCHECK_EQ(got.ttl, DNS_TTL_MAX);

    /* Full: the oldest makes room; the newer ones stay. */
    dns_cache_clear(cache);
    a.ttl = 1000;
    char name[16];
    for (int i = 0; i < DNS_CACHE_SIZE + 1; i++) {
        ksnprintf(name, sizeof name, "h%d.org", i);
        a.addresses[0] = (uint32_t)i;
        dns_cache_put(cache, name, DNS_TYPE_A, &a, (uint64_t)i);
    }
    KCHECK(!dns_cache_get(cache, "h0.org", DNS_TYPE_A, 100, &got));
    KCHECK(dns_cache_get(cache, "h1.org", DNS_TYPE_A, 100, &got));
    ksnprintf(name, sizeof name, "h%d.org", DNS_CACHE_SIZE);
    KCHECK(dns_cache_get(cache, name, DNS_TYPE_A, 100, &got));
    KCHECK_EQ(got.addresses[0], DNS_CACHE_SIZE);
    /* Putting the same name again replaces it, not a second copy. */
    a.addresses[0] = 77;
    dns_cache_put(cache, "h1.org", DNS_TYPE_A, &a, 200);
    KCHECK(dns_cache_get(cache, "h1.org", DNS_TYPE_A, 200, &got));
    KCHECK_EQ(got.addresses[0], 77);
    int copies = 0;
    for (int i = 0; i < DNS_CACHE_SIZE; i++)
        copies += cache->entries[i].used && strcmp(cache->entries[i].name, "h1.org") == 0;
    KCHECK_EQ(copies, 1);
    kfree(cache);
}

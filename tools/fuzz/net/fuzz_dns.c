/*
 * fuzz_dns.c - DNS answers from a server that lies (tools/fuzz/net).
 *
 * src/lib/dns.c is the same code in the kernel and in every program that
 * looks up a name (user/lib/dns_client.c), so this covers both.
 *
 * Input:
 *   type (1)        what we asked for: A, AAAA, CNAME or something else
 *   name-length (1) then the name we asked about (it may be invalid:
 *                   dns_name_valid and dns_build_query get it too)
 *   the rest        the answer. Its id is set to the question's when
 *                   the type byte's top bit is clear, so the parser
 *                   gets past that check.
 *
 * Besides "no crash", it checks what the parser promises: the counts
 * stay within their arrays, the names are terminated and not too long,
 * the TTL is at most a day, and what goes into the cache comes back out.
 */
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include "fuzz_net.h"
#include "lib/dns.h"

const char *fuzz_target_name = "dns";

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "dns: broken promise: %s\n", #c); abort(); } } while (0)

static struct dns_cache cache;

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    struct fuzz_input in = { data, size, 0 };
    uint8_t type_byte = fuzz_u8(&in);
    static const uint16_t types[4] = { DNS_TYPE_A, DNS_TYPE_AAAA, DNS_TYPE_CNAME, 15 };
    uint16_t type = types[type_byte & 3];
    char name[300];
    size_t name_length = fuzz_bytes(&in, (uint8_t *)name, fuzz_u8(&in) % (sizeof name - 1));
    name[name_length] = '\0';

    uint8_t query[DNS_UDP_MAX];
    size_t q = dns_build_query(query, sizeof query, 0x4C4F, name, type);
    CHECK(dns_name_valid(name) ? q > 12 : q == 0);
    if (q) {
        /* What we build, we can read back. */
        char back[DNS_NAME_MAX + 1];
        size_t next;
        CHECK(dns_read_name(query, q, 12, back, &next));
        CHECK(strlen(back) <= DNS_NAME_MAX);
    }

    uint8_t message[DNS_MESSAGE_MAX];
    size_t length = fuzz_bytes(&in, message, sizeof message);
    if (!(type_byte & 0x80) && length >= 2) {
        message[0] = 0x4C;
        message[1] = 0x4F;
    }
    struct dns_answer answer;
    dns_parse_answer(message, length, 0x4C4F, name, type, &answer);
    CHECK(answer.count <= DNS_ADDRESSES_MAX);
    CHECK(answer.ipv6_count <= DNS_IPV6_MAX);
    CHECK(answer.ttl <= DNS_TTL_MAX);
    CHECK(strnlen(answer.canonical, sizeof answer.canonical) <= DNS_NAME_MAX);

    /* Every offset as the start of a name. */
    for (size_t offset = 0; offset < length && offset < 64; offset++) {
        char out[DNS_NAME_MAX + 1];
        size_t next = 0;
        if (dns_read_name(message, length, offset, out, &next)) {
            CHECK(strlen(out) <= DNS_NAME_MAX);
            CHECK(next > offset && next <= length);
        }
    }

    if (answer.status == DNS_OK || answer.status == DNS_NO_SUCH_NAME) {
        static uint64_t now = 1000;
        now += 1000;
        dns_cache_put(&cache, name, type, &answer, now);
        struct dns_answer cached;
        /* (A TTL of 0 means "don't keep it": an older answer stays.) */
        if (answer.ttl > 0 && dns_cache_get(&cache, name, type, now, &cached)) {
            CHECK(cached.status == answer.status);
            CHECK(cached.count == answer.count);
            CHECK(cached.count == 0 ||
                  memcmp(cached.addresses, answer.addresses, cached.count * 4) == 0);
        }
    }
    return 0;
}

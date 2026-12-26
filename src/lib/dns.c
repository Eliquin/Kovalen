/*
 * lib/dns.c - DNS messages and the answer cache (see dns.h).
 *
 * Reading an answer is where the danger is: the bytes come from whoever
 * managed to send us a packet. So the order is
 *   1. the header must be an answer (QR) to OUR question: the same ID,
 *      exactly one question, and that question is ours (name, type,
 *      class) - a forged answer must guess all of it;
 *   2. every answer record is checked once for being well formed
 *      (lengths inside the message, names readable);
 *   3. only then are records believed, and only those on the chain from
 *      our name: name -> CNAME -> CNAME -> addresses. Records about other
 *      names ("glue", or someone's attempt to slip in a false address
 *      for their bank) are ignored. Authority and additional sections
 *      are never read.
 */
#include "lib/dns.h"
#include "lib/string.h"

static uint16_t rd16(const uint8_t *p)
{
    return (uint16_t)(p[0] << 8 | p[1]);
}

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static char lower(char c)
{
    return c >= 'A' && c <= 'Z' ? (char)(c - 'A' + 'a') : c;
}

/* Names compare without regard to case, and "a.org." equals "a.org". */
static bool names_equal(const char *a, const char *b)
{
    size_t la = strlen(a), lb = strlen(b);
    if (la > 0 && a[la - 1] == '.')
        la--;
    if (lb > 0 && b[lb - 1] == '.')
        lb--;
    if (la != lb)
        return false;
    for (size_t i = 0; i < la; i++)
        if (lower(a[i]) != lower(b[i]))
            return false;
    return true;
}

static bool label_char(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
           c == '-' || c == '_';
}

bool dns_name_valid(const char *name)
{
    size_t length = strnlen(name, DNS_NAME_MAX + 2);
    if (length > 0 && name[length - 1] == '.')
        length--;                               /* "example.org." is fine */
    if (length == 0 || length > DNS_NAME_MAX)
        return false;
    size_t label = 0;
    for (size_t i = 0; i < length; i++) {
        if (name[i] == '.') {
            if (label == 0)
                return false;                   /* "a..b", ".a" */
            label = 0;
            continue;
        }
        if (!label_char(name[i]) || ++label > 63)
            return false;
    }
    return label > 0;
}

bool dns_is_localhost_name(const char *name)
{
    if (!dns_name_valid(name))
        return false;
    size_t length = strlen(name);               /* <= DNS_NAME_MAX + 1 now */
    if (name[length - 1] == '.')
        length--;
    static const char last[] = "localhost";
    size_t n = sizeof last - 1;
    if (length < n || (length > n && name[length - n - 1] != '.'))
        return false;
    for (size_t i = 0; i < n; i++) {
        char c = name[length - n + i];
        if ((c >= 'A' && c <= 'Z' ? (char)(c - 'A' + 'a') : c) != last[i])
            return false;
    }
    return true;
}

size_t dns_build_query(uint8_t *out, size_t capacity, uint16_t id, const char *name,
                       uint16_t type)
{
    if (!dns_name_valid(name))
        return 0;
    size_t length = strlen(name);
    if (name[length - 1] == '.')
        length--;
    size_t total = 12 + length + 2 + 4;         /* header, labels, 0, type, class */
    if (capacity < total)
        return 0;
    memset(out, 0, 12);
    out[0] = (uint8_t)(id >> 8);
    out[1] = (uint8_t)id;
    out[2] = 0x01;                              /* RD: recursion desired */
    out[5] = 1;                                 /* one question */
    size_t pos = 12;
    size_t start = 0;
    for (size_t i = 0; i <= length; i++) {
        if (i == length || name[i] == '.') {
            out[pos++] = (uint8_t)(i - start);
            memcpy(out + pos, name + start, i - start);
            pos += i - start;
            start = i + 1;
        }
    }
    out[pos++] = 0;
    out[pos++] = (uint8_t)(type >> 8);
    out[pos++] = (uint8_t)type;
    out[pos++] = 0;
    out[pos++] = DNS_CLASS_IN;
    return pos;
}

/* Append one label's bytes as text; false for characters a host name
 * can't have (they could fool whoever prints or compares the name). */
static bool append_label(const uint8_t *label, size_t size, char *out, size_t *written)
{
    if (*written + (*written ? 1 : 0) + size > DNS_NAME_MAX)
        return false;
    if (*written)
        out[(*written)++] = '.';
    for (size_t i = 0; i < size; i++) {
        char c = (char)label[i];
        if (c == '.' || c <= ' ' || c > '~')
            return false;
        out[(*written)++] = c;
    }
    out[*written] = '\0';
    return true;
}

bool dns_read_name(const uint8_t *message, size_t length, size_t offset, char *out,
                   size_t *next)
{
    size_t pos = offset;
    size_t limit = offset;      /* a pointer must lead before this */
    size_t end = 0;             /* where the name ended in place */
    size_t wire = 1;            /* bytes the name takes uncompressed */
    size_t written = 0;
    out[0] = '\0';
    for (int steps = 0; steps < 256; steps++) {
        if (pos >= length)
            return false;
        uint8_t c = message[pos];
        if ((c & 0xC0) == 0xC0) {               /* a pointer */
            if (pos + 1 >= length)
                return false;
            size_t target = (size_t)(c & 0x3F) << 8 | message[pos + 1];
            if (end == 0)
                end = pos + 2;
            if (target >= limit)
                return false;                   /* forwards or to itself: a loop */
            limit = target;
            pos = target;
            continue;
        }
        if (c & 0xC0)
            return false;                       /* 01 and 10 are not defined */
        if (c == 0) {
            *next = end ? end : pos + 1;
            return true;
        }
        wire += 1u + c;
        if (wire > 255 || pos + 1 + c > length)
            return false;
        if (!append_label(message + pos + 1, c, out, &written))
            return false;
        pos += 1u + c;
    }
    return false;
}

/* One answer record, as found in the message. */
struct record {
    char owner[DNS_NAME_MAX + 1];
    uint16_t type, class_;
    uint32_t ttl;
    size_t data, data_length;
};

/* Read the record at *pos and step past it. */
static bool read_record(const uint8_t *m, size_t length, size_t *pos, struct record *r)
{
    if (!dns_read_name(m, length, *pos, r->owner, pos))
        return false;
    if (*pos + 10 > length)
        return false;
    r->type = rd16(m + *pos);
    r->class_ = rd16(m + *pos + 2);
    r->ttl = rd32(m + *pos + 4);
    if (r->ttl > 0x7FFFFFFFu)
        r->ttl = 0;                             /* RFC 2181: treat as zero */
    if (r->ttl > DNS_TTL_MAX)
        r->ttl = DNS_TTL_MAX;
    r->data_length = rd16(m + *pos + 8);
    r->data = *pos + 10;
    if (r->data + r->data_length > length)
        return false;
    *pos = r->data + r->data_length;
    return true;
}

/* The header and our question; returns where the answers start, 0 if
 * this isn't the answer to our question. */
static size_t check_question(const uint8_t *m, size_t length, uint16_t id, const char *name,
                             uint16_t type)
{
    if (length < 12 || length > DNS_MESSAGE_MAX || rd16(m) != id)
        return 0;
    uint16_t flags = rd16(m + 2);
    if (!(flags & 0x8000) || (flags >> 11 & 0xF) != 0 || rd16(m + 4) != 1)
        return 0;                               /* not an answer, not a QUERY */
    char question[DNS_NAME_MAX + 1];
    size_t pos;
    if (!dns_read_name(m, length, 12, question, &pos) || pos + 4 > length)
        return 0;
    if (rd16(m + pos) != type || rd16(m + pos + 2) != DNS_CLASS_IN ||
        !names_equal(question, name))
        return 0;
    return pos + 4;
}

/* Every answer record is well formed? */
static bool records_valid(const uint8_t *m, size_t length, size_t pos, unsigned count)
{
    struct record r;
    for (unsigned i = 0; i < count; i++)
        if (!read_record(m, length, &pos, &r))
            return false;
    return true;
}

/* Find a CNAME for `current`: 1 and `current` replaced if there is one,
 * 0 if not, -1 if it is malformed (its target spills out of the record). */
static int follow_cname(const uint8_t *m, size_t length, size_t pos, unsigned count,
                        char *current, uint32_t *ttl)
{
    struct record r;
    for (unsigned i = 0; i < count; i++) {
        read_record(m, length, &pos, &r);
        if (r.type != DNS_TYPE_CNAME || r.class_ != DNS_CLASS_IN || !names_equal(r.owner, current))
            continue;
        char target[DNS_NAME_MAX + 1];
        size_t after;
        if (!dns_read_name(m, length, r.data, target, &after) ||
            after > r.data + r.data_length || target[0] == '\0')
            return -1;
        strlcpy(current, target, DNS_NAME_MAX + 1);
        if (r.ttl < *ttl)
            *ttl = r.ttl;
        return 1;
    }
    return 0;
}

static void collect_addresses(const uint8_t *m, size_t length, size_t pos, unsigned count,
                              uint16_t type, struct dns_answer *out, uint32_t *ttl)
{
    struct record r;
    for (unsigned i = 0; i < count; i++) {
        read_record(m, length, &pos, &r);
        if (r.type != type || r.class_ != DNS_CLASS_IN || !names_equal(r.owner, out->canonical))
            continue;
        if (type == DNS_TYPE_A && r.data_length == 4 && out->count < DNS_ADDRESSES_MAX)
            out->addresses[out->count++] = rd32(m + r.data);
        else if (type == DNS_TYPE_AAAA && r.data_length == 16 && out->ipv6_count < DNS_IPV6_MAX)
            memcpy(out->ipv6[out->ipv6_count++], m + r.data, 16);
        else
            continue;
        if (r.ttl < *ttl)
            *ttl = r.ttl;
    }
}

void dns_parse_answer(const uint8_t *message, size_t length, uint16_t id, const char *name,
                      uint16_t type, struct dns_answer *out)
{
    memset(out, 0, sizeof *out);
    out->status = DNS_MALFORMED;
    size_t answers = check_question(message, length, id, name, type);
    if (answers == 0)
        return;
    uint16_t flags = rd16(message + 2);
    unsigned count = rd16(message + 6);
    strlcpy(out->canonical, name, sizeof out->canonical);
    if (flags & 0x0200) {
        out->status = DNS_TRUNCATED;
        return;
    }
    unsigned rcode = flags & 0xF;
    if (rcode == 3) {
        out->status = DNS_NO_SUCH_NAME;
        out->ttl = DNS_NEGATIVE_TTL;
        return;
    }
    if (rcode != 0) {
        out->status = DNS_SERVER_FAILED;
        return;
    }
    if (!records_valid(message, length, answers, count))
        return;
    uint32_t ttl = DNS_TTL_MAX;
    int links = 0, found;
    while ((found = follow_cname(message, length, answers, count, out->canonical, &ttl)) > 0)
        if (++links > DNS_CNAME_MAX)
            return;                             /* a loop, or absurdly long */
    if (found < 0)
        return;
    collect_addresses(message, length, answers, count, type, out, &ttl);
    if (out->count == 0 && out->ipv6_count == 0 && ttl > DNS_NEGATIVE_TTL)
        ttl = DNS_NEGATIVE_TTL;                 /* "no such record": not for long */
    out->ttl = ttl;
    out->status = DNS_OK;
}

/* ---------------------------------------------------------- the cache -- */

void dns_cache_clear(struct dns_cache *cache)
{
    memset(cache, 0, sizeof *cache);
}

static void lower_copy(char *out, const char *name)
{
    size_t i = 0;
    for (; name[i] && i < DNS_NAME_MAX; i++)
        out[i] = lower(name[i]);
    if (i > 0 && out[i - 1] == '.')
        i--;
    out[i] = '\0';
}

static struct dns_cache_entry *find(struct dns_cache *cache, const char *key, uint16_t type)
{
    for (size_t i = 0; i < DNS_CACHE_SIZE; i++) {
        struct dns_cache_entry *e = &cache->entries[i];
        if (e->used && e->type == type && strcmp(e->name, key) == 0)
            return e;
    }
    return NULL;
}

/* A free entry, or the one stored longest ago. */
static struct dns_cache_entry *victim(struct dns_cache *cache)
{
    struct dns_cache_entry *oldest = &cache->entries[0];
    for (size_t i = 0; i < DNS_CACHE_SIZE; i++) {
        struct dns_cache_entry *e = &cache->entries[i];
        if (!e->used)
            return e;
        if (e->stored_ms < oldest->stored_ms)
            oldest = e;
    }
    return oldest;
}

void dns_cache_put(struct dns_cache *cache, const char *name, uint16_t type,
                   const struct dns_answer *answer, uint64_t now_ms)
{
    uint32_t ttl = answer->ttl > DNS_TTL_MAX ? DNS_TTL_MAX : answer->ttl;
    if (answer->status == DNS_NO_SUCH_NAME && ttl > DNS_NEGATIVE_TTL)
        ttl = DNS_NEGATIVE_TTL;
    if ((answer->status != DNS_OK && answer->status != DNS_NO_SUCH_NAME) || ttl == 0 ||
        strlen(name) > DNS_NAME_MAX)
        return;
    char key[DNS_NAME_MAX + 1];
    lower_copy(key, name);
    struct dns_cache_entry *e = find(cache, key, type);
    if (e == NULL)
        e = victim(cache);
    e->used = true;
    e->type = type;
    e->stored_ms = now_ms;
    e->expires_ms = now_ms + (uint64_t)ttl * 1000;
    strlcpy(e->name, key, sizeof e->name);
    e->answer = *answer;
}

bool dns_cache_get(struct dns_cache *cache, const char *name, uint16_t type,
                   uint64_t now_ms, struct dns_answer *out)
{
    if (strlen(name) > DNS_NAME_MAX)
        return false;
    char key[DNS_NAME_MAX + 1];
    lower_copy(key, name);
    struct dns_cache_entry *e = find(cache, key, type);
    if (e == NULL)
        return false;
    if (now_ms >= e->expires_ms) {
        e->used = false;                        /* stale: forget it */
        return false;
    }
    *out = e->answer;
    out->ttl = (uint32_t)((e->expires_ms - now_ms + 999) / 1000);
    return true;
}

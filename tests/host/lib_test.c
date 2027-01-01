/*
 * lib_test.c - src/lib's pure code on the build machine, with
 * AddressSanitizer and UndefinedBehaviorSanitizer (G8c; `make host-tests`):
 *
 *   unicode    UTF-16 to UTF-8 and back: every kind of surrogate, exact
 *              fits, a buffer of size 0 never written (the G8c fix),
 *              malformed UTF-8 refused, random round trips
 *   format     ksnprintf against the host's snprintf for random formats
 *              of the subset Kovalen supports (flags, width, precision,
 *              sizes) and random values, into buffers of every size:
 *              the same text, the same length, always terminated
 *   time       time_from_unix against the host's gmtime_r over the whole
 *              range it gives dates for, the clamp outside it (G8c), the
 *              round trip through time_to_unix, time_format's 23 bytes
 *   dns        TTLs: over 2^31-1 is 0 (RFC 2181 8), at most a day
 *              (DNS_TTL_MAX), in answers and in the cache; random bytes as
 *              answers never read outside the message
 *   log_chain  sealed lines check; an edited, removed or added line and
 *              a removed copy break the chain at the right place; a cut
 *              line (power cut) does not; restarts are seen; random
 *              damage never makes the reader read outside its line
 *   errno      every code abi/errno.h defines has a name and a plain
 *              explanation (the list comes from the header itself:
 *              build/host/errno_codes.h, made by the GNUmakefile)
 *   json_text  user/lib/json_text.c, the /bin commands' and `files --json`'s
 *              JSON strings: escapes, valid UTF-8 kept, every invalid
 *              form (stray, overlong, surrogate, past U+10FFFF, cut short)
 *              one \ufffd per byte; random bytes always give valid UTF-8
 *              and never a raw control character
 *   shutdown   lib/shutdown_record.h (K1105): a record round-trips; every
 *              changed bit, every other size and every field a writer
 *              never makes is refused; texts are cut and cleaned on the
 *              way in, so whatever the kernel hands in parses back
 *   crc32      the constant tables (K442) rebuilt from their polynomials,
 *              entry by entry; the standard check values of CRC-32 and
 *              CRC-32C; pieces give the same result as the whole
 *
 * The library's string functions are the host's here (memcpy, strlen,
 * strlcpy: glibc's): string.c has its own test, string_test.c.
 * Exit code 0 when everything passed; each failure is printed.
 */
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "lib/unicode.h"
#include "lib/format.h"
#include "lib/time.h"
#include "lib/dns.h"
#include "lib/log_chain.h"
#include "lib/errno.h"
#include "lib/entropy_health.h"
#include "lib/random_seed_file.h"
#include "lib/shutdown_record.h"
#include "lib/crc32.h"
#include "lib/safe_name.h"
#include "../../user/include/json_text.h"

static unsigned failures;

#define CHECK(c) do { if (!(c)) { failures++; \
    printf("lib_test %s:%d: %s\n", __func__, __LINE__, #c); } } while (0)

static uint64_t rng = 0x243F6A8885A308D3ull;
static uint64_t rnd(void)
{
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    return rng;
}

/* ------------------------------------------------------------- unicode -- */

static void test_unicode(void)
{
    char out[16];
    /* Size 0: not even the terminator (the buffer is one byte, given as 0). */
    char *one = malloc(1);
    one[0] = 'K';
    const uint16_t empty[1] = { 0 };
    CHECK(!utf16_to_utf8(empty, 1, one, 0));
    const uint16_t abc[3] = { 'a', 'b', 'c' };
    CHECK(!utf16_to_utf8(abc, 3, one, 0));
    CHECK(one[0] == 'K');
    free(one);

    /* Exact fit: "abc" needs 4 bytes. */
    CHECK(utf16_to_utf8(abc, 3, out, 4) && strcmp(out, "abc") == 0);
    CHECK(!utf16_to_utf8(abc, 3, out, 3));
    /* A pair, a lone high, a lone low, a high at the end. */
    const uint16_t pair[2] = { 0xD83D, 0xDE00 };            /* U+1F600 */
    CHECK(utf16_to_utf8(pair, 2, out, sizeof out) && strcmp(out, "\xF0\x9F\x98\x80") == 0);
    const uint16_t lone[3] = { 0xD800, 'x', 0xDC00 };
    CHECK(utf16_to_utf8(lone, 3, out, sizeof out) &&
          strcmp(out, "\xEF\xBF\xBDx\xEF\xBF\xBD") == 0);
    const uint16_t high_last[1] = { 0xDBFF };
    CHECK(utf16_to_utf8(high_last, 1, out, sizeof out) && strcmp(out, "\xEF\xBF\xBD") == 0);
    CHECK(!utf16_to_utf8(empty, 1, out, sizeof out));      /* empty: false */

    /* Malformed UTF-8 refused. */
    uint16_t u[8];
    size_t units;
    CHECK(utf8_to_utf16("\xC0\xAF", 2, u, 8, &units) == -EINVAL);   /* overlong */
    CHECK(utf8_to_utf16("\xED\xA0\x80", 3, u, 8, &units) == -EINVAL); /* a surrogate */
    CHECK(utf8_to_utf16("\xF4\x90\x80\x80", 4, u, 8, &units) == -EINVAL); /* > U+10FFFF */
    CHECK(utf8_to_utf16("\xE2\x82", 2, u, 8, &units) == -EINVAL);     /* cut short */
    CHECK(utf8_to_utf16("\xF0\x9F\x98\x80", 4, u, 1, &units) == -ENAMETOOLONG);

    /* Random code points: UTF-16 -> UTF-8 -> UTF-16 is the identity. */
    for (int round = 0; round < 20000; round++) {
        uint16_t in[24], back[48];
        size_t n = 0;
        size_t want = 1 + (size_t)(rnd() % 10);
        while (n < want) {
            uint32_t cp = (uint32_t)(rnd() % 0x110000);
            if (cp == 0 || (cp >= 0xD800 && cp <= 0xDFFF))
                continue;
            if (cp >= 0x10000) {
                cp -= 0x10000;
                in[n++] = (uint16_t)(0xD800 | (cp >> 10));
                in[n++] = (uint16_t)(0xDC00 | (cp & 0x3FF));
            } else {
                in[n++] = (uint16_t)cp;
            }
        }
        char text[128];
        size_t size = 1 + (size_t)(rnd() % sizeof text);
        bool ok = utf16_to_utf8(in, n, text, size);
        if (!ok)
            continue;                   /* didn't fit that size: fine */
        CHECK(strlen(text) < size);
        CHECK(utf8_to_utf16(text, strlen(text), back, 48, &units) == 0);
        CHECK(units == n && memcmp(back, in, n * sizeof in[0]) == 0);
    }
}

/* -------------------------------------------------------------- format -- */

/* One random conversion of the supported subset, and the same call on
 * the host's snprintf. */
static void format_one(void)
{
    static const char flags_set[] = "-0+ #";
    static const char *const sizes[] = { "", "hh", "h", "l", "ll", "z" };
    static const char letters[] = "diuxXocs";
    char spec[48];
    size_t n = 0;
    /* Literal text around it sometimes (K468: a run up to the '%'). */
    static const char *const around[] = { "", "", "x", "value is " };
    const char *before = around[rnd() % 4];
    n += (size_t)sprintf(spec + n, "%s", before);
    spec[n++] = '%';
    for (int f = 0; f < 3; f++)
        if (rnd() % 3 == 0)
            spec[n++] = flags_set[rnd() % 5];
    if (rnd() % 2)
        n += (size_t)sprintf(spec + n, "%u", (unsigned)(rnd() % 30));
    if (rnd() % 3 == 0)
        n += (size_t)sprintf(spec + n, ".%u", (unsigned)(rnd() % 25));
    char letter = letters[rnd() % 8];
    const char *size = letter == 'c' || letter == 's' ? "" : sizes[rnd() % 6];
    n += (size_t)sprintf(spec + n, "%s%c%s", size, letter, around[rnd() % 4]);
    spec[n] = '\0';
    /* '#' with d/i/u/c/s and '0' with s/c are undefined in C (the host may
     * do anything): leave them out of the comparison. */
    if (strchr(spec, '#') != NULL && strchr("diucs", letter) != NULL)
        return;
    if (strchr(spec, '0') == strchr(spec, '%') + 1 && strchr("cs", letter) != NULL)
        return;
    if ((strchr(spec, '+') != NULL || strchr(spec, ' ') != NULL) && strchr("di", letter) == NULL)
        return;                         /* '+'/' ' are for signed conversions only */

    char mine[256], host[256];
    size_t buffer = (size_t)(rnd() % 80);
    int64_t value = (int64_t)rnd();
    static const char *const strings[] = { "", "a", "Kovalen", "the quick brown fox jumps" };
    const char *text = strings[rnd() % 4];
    size_t got;
    int want;
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wformat-nonliteral"
#pragma GCC diagnostic ignored "-Wformat-truncation"
    if (letter == 's') {
        got = ksnprintf(mine, buffer, spec, text);
        want = snprintf(host, buffer, spec, text);
    } else if (letter == 'c') {
        int c = 'A' + (int)(rnd() % 26);
        got = ksnprintf(mine, buffer, spec, c);
        want = snprintf(host, buffer, spec, c);
    } else if (strcmp(size, "l") == 0 || strcmp(size, "ll") == 0 || strcmp(size, "z") == 0) {
        got = ksnprintf(mine, buffer, spec, value);
        want = snprintf(host, buffer, spec, value);
    } else {
        got = ksnprintf(mine, buffer, spec, (int)value);
        want = snprintf(host, buffer, spec, (int)value);
    }
#pragma GCC diagnostic pop
    CHECK(want >= 0 && got == (size_t)want);
    if (buffer > 0) {
        CHECK(memchr(mine, '\0', buffer) != NULL);
        if (strcmp(mine, host) != 0) {
            failures++;
            printf("lib_test format: \"%s\" into %zu: \"%s\", the host \"%s\"\n", spec, buffer,
                   mine, host);
        }
    }
}

/* kvformat's character path against kvsnprintf's runs (K468): the same
 * text and count for every format. */
struct chars { char text[256]; size_t used; };
static void collect_char(char c, void *context)
{
    struct chars *k = context;
    if (k->used + 1 < sizeof k->text)
        k->text[k->used++] = c;
}
static size_t by_chars(struct chars *k, const char *format, ...)
{
    va_list args;
    va_start(args, format);
    k->used = 0;
    size_t n = kvformat(collect_char, k, format, args);
    k->text[k->used] = '\0';
    va_end(args);
    return n;
}

static void test_format_paths(void)
{
    struct chars k;
    char runs[256];
    size_t a = by_chars(&k, "[%5s|%-4d|%08x|%#o|%c|%%|%p] tail", "ab", -7, 0xbeefu, 8u, 'Z',
                        (void *)0x1234);
    size_t b = ksnprintf(runs, sizeof runs, "[%5s|%-4d|%08x|%#o|%c|%%|%p] tail", "ab", -7,
                         0xbeefu, 8u, 'Z', (void *)0x1234);
    CHECK(a == b && strcmp(k.text, runs) == 0);
    CHECK(strcmp(runs, "[   ab|-7  |0000beef|010|Z|%|0x1234] tail") == 0);
    /* Padding longer than the constant pieces (32), both kinds. */
    a = by_chars(&k, "%70d|%-70s|%070u", 1, "s", 2u);
    b = ksnprintf(runs, sizeof runs, "%70d|%-70s|%070u", 1, "s", 2u);
    CHECK(a == b && a == 212 && strcmp(k.text, runs) == 0);
    /* Cut runs: every buffer size from 0 to past the end. */
    for (size_t size = 0; size < 48; size++) {
        char cut[48];
        memset(cut, 'q', sizeof cut);
        size_t total = ksnprintf(cut, size, "head %s middle %d end", "string", 12345);
        CHECK(total == 28);
        if (size > 0) {
            size_t want = size - 1 < total ? size - 1 : total;
            CHECK(strlen(cut) == want);
            CHECK(strncmp(cut, "head string middle 12345 end", want) == 0);
        }
        else
            CHECK(cut[0] == 'q');       /* nothing written into 0 bytes */
    }
}

/* kvsnprintf with no arguments, for formats the compiler would reject. */
static size_t kvsnprintf_list(char *out, size_t size, const char *format, ...)
{
    va_list args;
    va_start(args, format);
    size_t n = kvsnprintf(out, size, format, args);
    va_end(args);
    return n;
}

static void test_format(void)
{
    for (int i = 0; i < 200000 && failures < 20; i++)
        format_one();
    test_format_paths();
    /* Width and precision are capped: a hostile "%*d" can't run away. */
    char out[16];
    size_t n = ksnprintf(out, sizeof out, "%*d", 1 << 30, 5);
    CHECK(n <= 4096 + 1);
    CHECK(strlen(out) == sizeof out - 1);
    /* An unknown conversion is printed as it is; a cut one too. */
    const char *odd = "%y %";           /* not a literal: the compiler would refuse it */
    char odd_out[16];
    kvsnprintf_list(odd_out, sizeof odd_out, odd);
    CHECK(strcmp(odd_out, "%y %") == 0);
    CHECK(ksnprintf(NULL, 0, "%d", 12345) == 5);
}

/* ---------------------------------------------------------------- time -- */

static void test_time(void)
{
    struct date_time dt;
    char text[TIME_STRING_SIZE];
    /* The ends, and beyond them. */
    time_from_unix(INT64_MIN, &dt);
    CHECK(dt.year == 0 && dt.month == 1 && dt.day == 1 && dt.hour == 0 && dt.second == 0);
    time_from_unix(-62167219201ll, &dt);
    CHECK(dt.year == 0 && dt.month == 1 && dt.day == 1);
    time_from_unix(INT64_MAX, &dt);
    CHECK(dt.year == 9999 && dt.month == 12 && dt.day == 31 && dt.hour == 23 &&
          dt.minute == 59 && dt.second == 59);
    time_format(&dt, text);
    CHECK(strlen(text) == 23);
    time_from_unix(253402300800ll, &dt);
    CHECK(dt.year == 9999 && dt.second == 59);
    time_from_unix(0, &dt);
    CHECK(dt.year == 1970 && dt.weekday == 4);

    /* Against the host over the whole range (glibc's gmtime_r is exact
     * for the proleptic Gregorian calendar there). */
    for (int i = 0; i < 300000; i++) {
        int64_t s = -62167219200ll + (int64_t)(rnd() % (253402300799ull + 62167219200ull + 1));
        time_t t = (time_t)s;
        struct tm tm;
        if (gmtime_r(&t, &tm) == NULL) {
            failures++;
            break;
        }
        time_from_unix(s, &dt);
        bool same = dt.year == tm.tm_year + 1900 && dt.month == tm.tm_mon + 1 &&
                    dt.day == tm.tm_mday && dt.hour == tm.tm_hour && dt.minute == tm.tm_min &&
                    dt.second == tm.tm_sec && dt.weekday == tm.tm_wday;
        if (!same) {
            failures++;
            printf("lib_test time: %lld: %d-%u-%u, the host %d-%d-%d\n", (long long)s,
                   (int)dt.year, dt.month, dt.day, tm.tm_year + 1900, tm.tm_mon + 1,
                   tm.tm_mday);
            break;
        }
        CHECK(time_is_valid(&dt));
        CHECK(time_to_unix(&dt) == s);
        time_format(&dt, text);
        CHECK(strlen(text) == 23);
    }
}

/* ----------------------------------------------------------------- dns -- */

/* An answer to "a.example" type A, one record with `ttl`. */
static size_t answer_with_ttl(uint8_t *m, uint32_t ttl)
{
    size_t n = dns_build_query(m, 512, 0x1234, "a.example", DNS_TYPE_A);
    m[2] = 0x81;                        /* QR, RD */
    m[3] = 0x80;                        /* RA, no error */
    m[7] = 1;                           /* one answer */
    const uint8_t record[] = { 0xC0, 12, 0, DNS_TYPE_A, 0, DNS_CLASS_IN,
                               (uint8_t)(ttl >> 24), (uint8_t)(ttl >> 16), (uint8_t)(ttl >> 8),
                               (uint8_t)ttl, 0, 4, 10, 0, 0, 7 };
    memcpy(m + n, record, sizeof record);
    return n + sizeof record;
}

static void test_dns(void)
{
    uint8_t m[512];
    struct dns_answer a;
    /* RFC 6761's localhost names (K655's follow-up): the name itself and
     * every name under it, any case, one final dot; nothing else. */
    static const char *const local[] = { "localhost", "localhost.", "LocalHost",
                                         "a.localhost", "my-app.dev.localhost.",
                                         "X.LOCALHOST" };
    static const char *const not_local[] = { "", ".", "localhost..", "notlocalhost",
                                             "localhost.com", "localhost.example",
                                             "a..localhost", ".localhost", "local host",
                                             "localhos", "xlocalhost." };
    for (size_t i = 0; i < sizeof local / sizeof local[0]; i++)
        CHECK(dns_is_localhost_name(local[i]));
    for (size_t i = 0; i < sizeof not_local / sizeof not_local[0]; i++)
        CHECK(!dns_is_localhost_name(not_local[i]));
    /* The longest valid name (253 characters, labels of 1-63) and one
     * character more. */
    char longest[300];
    for (size_t length = 253; length <= 254; length++) {
        size_t front = length - 10;                   /* before ".localhost" */
        for (size_t i = 0; i < front; i++)
            longest[i] = i % 60 == 59 ? '.' : 'a';
        if (longest[front - 1] == '.')
            longest[front - 1] = 'a';
        memcpy(longest + front, ".localhost", 11);
        CHECK(strlen(longest) == length);
        CHECK(dns_is_localhost_name(longest) == (length == 253));
    }
    static const struct { uint32_t ttl, want; } cases[] = {
        { 0, 0 }, { 300, 300 }, { 86400, 86400 }, { 86401, DNS_TTL_MAX },
        { 0x7FFFFFFFu, DNS_TTL_MAX }, { 0x80000000u, 0 }, { 0xFFFFFFFFu, 0 },
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        size_t n = answer_with_ttl(m, cases[i].ttl);
        dns_parse_answer(m, n, 0x1234, "a.example", DNS_TYPE_A, &a);
        CHECK(a.status == DNS_OK && a.count == 1 && a.addresses[0] == 0x0A000007);
        if (a.ttl != cases[i].want) {
            failures++;
            printf("lib_test dns: TTL %u became %u, wanted %u\n", cases[i].ttl, a.ttl,
                   cases[i].want);
        }
    }
    /* The cache: never longer than a day, whatever the answer says. */
    struct dns_cache *cache = malloc(sizeof *cache);
    dns_cache_clear(cache);
    struct dns_answer big = { .status = DNS_OK, .count = 1, .addresses = { 1 },
                              .ttl = 0xFFFFFFFFu };
    dns_cache_put(cache, "big.example", DNS_TYPE_A, &big, 1000);
    struct dns_answer got;
    CHECK(dns_cache_get(cache, "BIG.example.", DNS_TYPE_A, 1000, &got));
    CHECK(got.ttl == DNS_TTL_MAX);
    CHECK(!dns_cache_get(cache, "big.example", DNS_TYPE_A, 1000 + 86400ull * 1000, &got));
    free(cache);

    /* Random bytes as an answer, in exactly-sized blocks: never read past. */
    for (int i = 0; i < 200000; i++) {
        size_t n = answer_with_ttl(m, (uint32_t)rnd());
        size_t size = (size_t)(rnd() % (n + 8));
        uint8_t *copy = malloc(size + 1);
        for (size_t k = 0; k < size; k++)
            copy[k] = k < n && rnd() % 8 != 0 ? m[k] : (uint8_t)rnd();
        dns_parse_answer(copy, size, 0x1234, "a.example", DNS_TYPE_A, &a);
        CHECK(a.ttl <= DNS_TTL_MAX && a.count <= DNS_ADDRESSES_MAX);
        char name[DNS_NAME_MAX + 1];
        size_t next;
        if (size > 0)
            (void)dns_read_name(copy, size, (size_t)(rnd() % size), name, &next);
        free(copy);
    }
}

/* ----------------------------------------------------------- log_chain -- */

/* A log of `count` sealed lines in one buffer; its length. */
static size_t make_log(char *out, size_t capacity, struct log_chain *c, unsigned first,
                       unsigned count)
{
    char lines[8192];
    size_t used = 0;
    for (unsigned i = 0; i < count; i++)
        used += (size_t)snprintf(lines + used, sizeof lines - used,
                                 "2026-12-16 10:%02u:00 exec-refused uid=1000 pid=%u alice: "
                                 "/tmp/x%u\n", (first + i) % 60, first + i, first + i);
    return log_chain_seal(c, NULL, lines, used, out, capacity);
}

/* Feed text as one file's lines. */
static void feed(struct log_chain_verify *v, const char *file, const char *text, size_t size)
{
    uint64_t number = 0;
    size_t start = 0;
    for (size_t i = 0; i < size; i++)
        if (text[i] == '\n') {
            log_chain_verify_line(v, file, ++number, text + start, i - start, true);
            start = i + 1;
        }
    if (start < size)
        log_chain_verify_line(v, file, ++number, text + start, size - start, false);
}

static void verify_text(struct log_chain_verify *v, const char *text, size_t size)
{
    log_chain_verify_begin(v);
    feed(v, "log", text, size);
    log_chain_verify_end(v);
}

static void test_log_chain(void)
{
    static char log[16384], copy[16384];
    struct log_chain c = { .known = false };
    size_t n = make_log(log, sizeof log, &c, 0, 40);
    CHECK(n > 0 && c.known);
    struct log_chain_verify v;
    verify_text(&v, log, n);
    CHECK(v.linked == 40 && v.broken == 0 && v.restarts == 0 && v.cut == 0 &&
          !v.started_mid_chain);

    /* The end of the log gives the same chain as the writer kept. */
    struct log_chain_end end;
    log_chain_scan_tail(log, n, true, &end);
    CHECK(end.chain.known && !end.ends_cut && end.stray == 0 &&
          memcmp(end.chain.head, c.head, LOG_CHAIN_HASH) == 0);
    log_chain_scan_tail(log + n - 300, 300, false, &end);
    CHECK(end.chain.known && memcmp(end.chain.head, c.head, LOG_CHAIN_HASH) == 0);

    /* One byte of line 10 changed: broken there, nowhere before. */
    memcpy(copy, log, n);
    char *line10 = copy;
    for (int i = 0; i < 9; i++)
        line10 = strchr(line10, '\n') + 1;
    line10[25] ^= 1;
    verify_text(&v, copy, n);
    CHECK(v.broken >= 1 && v.first_broken.line == 10);
    /* Line 10 removed: broken at the next line (now line 10). */
    char *line11 = strchr(line10, '\n') + 1;
    memcpy(copy, log, n);
    size_t at10 = (size_t)(line10 - copy), at11 = (size_t)(line11 - copy);
    memmove(copy + at10, copy + at11, n - at11);
    verify_text(&v, copy, n - (at11 - at10));
    CHECK(v.broken == 1 && v.first_broken.line == 10);
    /* A line put in without a link: broken at it (no marker attests it). */
    memcpy(copy, log, at10);
    const char forged[] = "2026-12-16 10:09:30 login uid=0 pid=1 root: nothing happened\n";
    memcpy(copy + at10, forged, sizeof forged - 1);
    memcpy(copy + at10 + sizeof forged - 1, log + at10, n - at10);
    verify_text(&v, copy, n + sizeof forged - 1);
    CHECK(v.broken == 1 && v.first_broken.line == 10 && v.cut == 0);
    /* ...and with a made-up link: broken at it too. */
    const char forged2[] = "2026-12-16 10:09:30 login uid=0 pid=1 root: nothing happened chain="
                           "00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff\n";
    memcpy(copy + at10, forged2, sizeof forged2 - 1);
    memcpy(copy + at10 + sizeof forged2 - 1, log + at10, n - at10);
    verify_text(&v, copy, n + sizeof forged2 - 1);
    CHECK(v.broken >= 1 && v.first_broken.line == 10);

    /* The last line cut by a power cut: reported as cut, not broken. */
    verify_text(&v, log, n - 30);
    CHECK(v.broken == 0 && v.cut == 1 && v.cut_at_end);
    /* ...and the writer goes on after it: '\n', the marker attesting the
     * cut bytes, then its lines - all linked to line 39. */
    log_chain_scan_tail(log, n - 30, true, &end);
    CHECK(end.chain.known && end.ends_cut && end.attestable && end.stray > 0);
    memcpy(copy, log, n - 30);
    char lines[] = "2026-12-16 11:00:00 login uid=1000 pid=9 alice: ok\n";
    struct log_chain go_on = end.chain;
    size_t more = log_chain_seal(&go_on, &end, lines, sizeof lines - 1, copy + n - 30,
                                 sizeof copy - (n - 30));
    CHECK(more > 0 && copy[n - 30] == '\n');
    verify_text(&v, copy, n - 30 + more);
    CHECK(v.broken == 0 && v.cut == 1 && !v.cut_at_end && v.linked == 41);
    CHECK(v.first_cut.line == 40);
    /* A cut after a whole line's '\n' ("frag\n" left): attested too. */
    memcpy(copy, log, n - 30);
    copy[n - 30] = '\n';
    log_chain_scan_tail(copy, n - 29, true, &end);
    CHECK(end.attestable && !end.ends_cut);
    go_on = end.chain;
    more = log_chain_seal(&go_on, &end, lines, sizeof lines - 1, copy + n - 29,
                          sizeof copy - (n - 29));
    verify_text(&v, copy, n - 29 + more);
    CHECK(v.broken == 0 && v.cut == 1);
    /* Unchained lines added by hand at the end, more than a power cut
     * leaves: the writer does not attest them, and the chain breaks. */
    memcpy(copy, log, n);
    size_t m = n;
    for (int k = 0; k < LOG_CHAIN_STRAY_LINES + 1; k++)
        m += (size_t)snprintf(copy + m, sizeof copy - m, "made up line %d\n", k);
    log_chain_scan_tail(copy, m, true, &end);
    CHECK(end.chain.known && !end.attestable);
    go_on = end.chain;
    more = log_chain_seal(&go_on, &end, lines, sizeof lines - 1, copy + m, sizeof copy - m);
    verify_text(&v, copy, m + more);
    CHECK(v.broken == 1 && v.first_broken.line == 41);

    /* Rotation: two files, the second linked to the first's last line;
     * removing the first copy's middle breaks; removing the oldest copy
     * leaves a chain that starts mid-way (honestly said). */
    struct log_chain r = { .known = false };
    static char a[8192], b[8192];
    size_t na = make_log(a, sizeof a, &r, 0, 20), nb = make_log(b, sizeof b, &r, 20, 20);
    log_chain_verify_begin(&v);
    feed(&v, "x.log.old", a, na);
    feed(&v, "x.log", b, nb);
    log_chain_verify_end(&v);
    CHECK(v.linked == 40 && v.broken == 0);
    verify_text(&v, b, nb);
    CHECK(v.broken == 0 && v.started_mid_chain);

    /* A restart (the writer could not read the end): seen, with its place. */
    struct log_chain fresh = { .known = false };
    size_t nf = make_log(b, sizeof b, &fresh, 50, 3);
    memcpy(copy, log, n);
    memcpy(copy + n, b, nf);
    verify_text(&v, copy, n + nf);
    CHECK(v.restarts == 1 && v.first_restart.line == 41 && v.broken == 0);

    /* A cut line at the end of a rotated copy, attested by the new file's
     * first line (the writer keeps the cut line in the old copy). */
    struct log_chain_end rot;
    log_chain_scan_tail(log, n - 30, true, &rot);
    rot.ends_cut = false;
    struct log_chain rc = rot.chain;
    nf = log_chain_seal(&rc, &rot, lines, sizeof lines - 1, b, sizeof b);
    log_chain_verify_begin(&v);
    feed(&v, "y.log.old", log, n - 30);
    feed(&v, "y.log", b, nf);
    log_chain_verify_end(&v);
    CHECK(v.broken == 0 && v.cut == 1 && v.first_cut.line == 40 && v.linked == 41);

    /* Lines from before the chain (older format), then the chain. */
    const char old_lines[] = "2026-12-01 old line one\n2026-12-01 old line two\n";
    memcpy(copy, old_lines, sizeof old_lines - 1);
    memcpy(copy + sizeof old_lines - 1, log, n);
    verify_text(&v, copy, n + sizeof old_lines - 1);
    CHECK(v.before_chain == 2 && v.broken == 0 && v.linked == 40);

    /* Random damage: never a crash or a read outside the line (ASan). */
    for (int i = 0; i < 20000; i++) {
        size_t size = (size_t)(rnd() % (n + 1));
        char *damaged = malloc(size + 1);
        memcpy(damaged, log, size);
        for (int k = 0; k < 4 && size > 0; k++)
            damaged[rnd() % size] = (char)rnd();
        verify_text(&v, damaged, size);
        CHECK(v.lines >= v.linked);
        log_chain_scan_tail(damaged, size, rnd() % 2, &end);
        if (end.chain.known) {
            char sealed_out[1024];
            struct log_chain cc = end.chain;
            (void)log_chain_seal(&cc, &end, "x\n", 2, sealed_out, sizeof sealed_out);
        }
        free(damaged);
    }
}

/* --------------------------------------------------------------- errno -- */

static void test_errno(void)
{
    static const struct { const char *name; int code; } codes[] = {
#define X(code) { #code, code },
#include "errno_codes.h"
#undef X
    };
    CHECK(sizeof codes / sizeof codes[0] > 50);
    const char *unknown_name = error_name(100000), *unknown = error_explain(100000);
    for (size_t i = 0; i < sizeof codes / sizeof codes[0]; i++) {
        int code = codes[i].code;
        const char *name = error_name(-code), *why = error_explain(-code);
        if (strcmp(name, unknown_name) == 0 || strcmp(why, unknown) == 0 ||
            strcmp(error_explain(code), why) != 0 || strlen(why) < 10 ||
            why[strlen(why) - 1] != '.') {
            failures++;
            printf("lib_test errno: %s (%d) has no name or plain explanation\n", codes[i].name,
                   code);
        }
        /* Two codes, two numbers: no code defined twice by mistake. */
        for (size_t k = 0; k < i; k++)
            CHECK(codes[k].code != code);
    }
}

/* ------------------------------------------------------ entropy health -- */

/* Made-up event streams through lib/entropy_health.c: what a person, a
 * held key, a steady device and a flood each earn. The counter runs at
 * 3 GHz here; a "regular" gap is one under a microsecond. */
#define EH_HZ 3000000000ull
static const struct entropy_limits eh_limits = { EH_HZ / 1000000ull, EH_HZ, 4 };

/* Credit (eighths) for `n` events with gaps from `gap(i)` and values
 * from `value(i)`. */
static uint64_t eh_stream(struct entropy_source *s, unsigned n, uint64_t start,
                          uint64_t (*gap)(unsigned), uint64_t (*value)(unsigned))
{
    uint64_t t = start, credit = 0;
    for (unsigned i = 0; i < n; i++) {
        t += gap(i);
        credit += entropy_sample(s, &eh_limits, t, value(i), NULL);
    }
    return credit;
}
static uint64_t eh_person_gap(unsigned i) { (void)i; return EH_HZ / 20 + rnd() % (EH_HZ / 4); }
static uint64_t eh_fixed_gap(unsigned i) { (void)i; return EH_HZ / 30; }
static uint64_t eh_step_gap(unsigned i) { return EH_HZ / 30 + (uint64_t)i * 977; }
static uint64_t eh_tiny_jitter_gap(unsigned i) { (void)i; return EH_HZ / 125 + rnd() % 600; }
static uint64_t eh_flood_gap(unsigned i) { (void)i; return EH_HZ / 10000 + rnd() % 30000; }
static uint64_t eh_keys(unsigned i) { return (uint64_t)(i % 40) << 1 | (i & 1); }
static uint64_t eh_same(unsigned i) { (void)i; return 0x41u << 1 | 1; }
static uint64_t eh_counter(unsigned i) { return i; }

static void test_entropy_health(void)
{
    struct entropy_source s;

    /* A person typing (irregular gaps, 50-300 ms): almost every event
     * earns a quarter bit; nothing near the cap at that pace. */
    entropy_source_init(&s);
    uint64_t c = eh_stream(&s, 2000, 12345, eh_person_gap, eh_keys);
    CHECK(c >= 1900u * ENTROPY_EVENT_CREDIT && c <= 2000u * ENTROPY_EVENT_CREDIT);
    CHECK(!s.unhealthy && s.rct_failures == 0 && s.apt_failures == 0);
    CHECK(s.verdicts[ENTROPY_RATE_CAPPED] == 0);

    /* A held key (the same value, typematic rate): nothing, and no
     * health failure either - holding a key is not a fault. */
    entropy_source_init(&s);
    CHECK(eh_stream(&s, 5000, 1, eh_fixed_gap, eh_same) == 0);
    CHECK(s.verdicts[ENTROPY_SAME_VALUE] == 4999 && !s.unhealthy);

    /* A device sending distinct reports on a timer: nothing (stuck). */
    entropy_source_init(&s);
    CHECK(eh_stream(&s, 5000, 1, eh_fixed_gap, eh_counter) == 0);
    /* ... or on a timer that drifts at a constant rate: nothing. */
    entropy_source_init(&s);
    CHECK(eh_stream(&s, 5000, 1, eh_step_gap, eh_counter) == 0);
    /* ... or on a timer with sub-microsecond jitter: nothing (regular),
     * and its low bytes trip a health test sooner or later or not - the
     * credit is what matters. */
    entropy_source_init(&s);
    CHECK(eh_stream(&s, 5000, 1, eh_tiny_jitter_gap, eh_counter) == 0);

    /* A flood of irregular events (10 kHz): capped at 4 bits a second. */
    entropy_source_init(&s);
    uint64_t t = 7, credit = 0;
    for (unsigned i = 0; i < 200000; i++) {
        t += eh_flood_gap(i);
        credit += entropy_sample(&s, &eh_limits, t, i, NULL);
    }
    uint64_t seconds = (t - 7) / EH_HZ + 1;
    CHECK(credit <= seconds * 4 * 8 && credit > 0);
    CHECK(s.verdicts[ENTROPY_RATE_CAPPED] > 0);

    /* The health tests themselves. Repetition: the 21st same byte in a
     * row fails, once per run. */
    entropy_source_init(&s);
    bool ok = true;
    for (unsigned i = 0; i < ENTROPY_RCT_CUTOFF - 1; i++)
        ok &= entropy_health_feed(&s, 0x5A);
    CHECK(ok && !s.unhealthy);
    CHECK(!entropy_health_feed(&s, 0x5A) && s.unhealthy && s.rct_failures == 1);
    CHECK(!entropy_health_feed(&s, 0x5A) && s.rct_failures == 1);
    /* Recovery: only after a whole window with no failure. The window in
     * which the run happened is unclean; feed varied bytes to its end and
     * through one more window. */
    unsigned fed = s.apt_seen;
    for (unsigned i = fed; i < ENTROPY_APT_WINDOW; i++)
        entropy_health_feed(&s, (uint8_t)(i * 37 + 1));
    CHECK(s.unhealthy);                  /* that window had the failure */
    for (unsigned i = 0; i < ENTROPY_APT_WINDOW - 1; i++)
        entropy_health_feed(&s, (uint8_t)(i * 37 + 1));
    CHECK(s.unhealthy);
    entropy_health_feed(&s, 0x33);
    CHECK(!s.unhealthy);
    /* Proportion: the window's first byte 311 times in 512 fails, even
     * with no run of 21 (alternating with others). */
    entropy_source_init(&s);
    unsigned same = 0;
    for (unsigned i = 0; i < ENTROPY_APT_WINDOW && s.apt_failures == 0; i++) {
        bool first_byte = i % 5 != 4;           /* 4 of every 5 */
        entropy_health_feed(&s, first_byte ? 0x77 : (uint8_t)(0x80 | (i & 0x3f)));  /* never 0x77 */
        same += first_byte;
    }
    CHECK(s.apt_failures == 1 && same == ENTROPY_APT_CUTOFF && s.rct_failures == 0);
    /* Random bytes pass for a long time (2^-20 false alarms per test:
     * 100 windows here must all pass). */
    entropy_source_init(&s);
    for (unsigned i = 0; i < 100 * ENTROPY_APT_WINDOW; i++)
        entropy_health_feed(&s, (uint8_t)rnd());
    CHECK(s.rct_failures == 0 && s.apt_failures == 0 && !s.unhealthy);

    /* The smallest difference, at the edges. */
    CHECK(entropy_min_difference(10, 10, 10) == 0);
    CHECK(entropy_min_difference(100, 40, 10) == 30);      /* 100, 60, 30 */
    CHECK(entropy_min_difference(UINT64_MAX, 0, UINT64_MAX) == UINT64_MAX);
    CHECK(entropy_min_difference(0, UINT64_MAX, 0) == 0);
    /* A counter that goes back, or stands still: stuck. */
    entropy_source_init(&s);
    enum entropy_verdict why;
    entropy_sample(&s, &eh_limits, 1000, 1, NULL);
    entropy_sample(&s, &eh_limits, 1000, 2, &why);
    CHECK(why == ENTROPY_STUCK);
    entropy_sample(&s, &eh_limits, 500, 3, &why);
    CHECK(why == ENTROPY_STUCK);
    CHECK(entropy_verdict_name(ENTROPY_CREDITED)[0] == 'c');
    CHECK(entropy_verdict_name((enum entropy_verdict)99)[0] == '?');
}

/* ------------------------------------------------- the shutdown record -- */

static void test_shutdown_record(void)
{
    struct shutdown_record r, back;
    memset(&r, 0, sizeof r);
    r.state = SHUTDOWN_RECORD_DONE;
    r.action = 2;
    r.phase = 5;
    r.flags = SHUTDOWN_RECORD_FLAG_UNWRITTEN | SHUTDOWN_RECORD_FLAG_IN_USE;
    r.busy = 3;
    r.uptime_ms = 0x0102030405060708ull;
    r.save_ms = 1234;
    strcpy(r.asked_by, "initk");
    strcpy(r.waiting_for, "the disk manager's job");
    strcpy(r.unwritten, "usb0 sata1");
    uint8_t file[SHUTDOWN_RECORD_SIZE], copy[SHUTDOWN_RECORD_SIZE + 8];
    shutdown_record_encode(&r, file);
    CHECK(memcmp(file, "KVSHUTR", 8) == 0);
    CHECK(file[32] == 0x08 && file[39] == 0x01);           /* little-endian */
    CHECK(shutdown_record_parse(file, sizeof file, &back) == SHUTDOWN_RECORD_PARSED);
    CHECK(memcmp(&back, &r, sizeof r) == 0);
    for (size_t i = 0; i < sizeof file; i++) {
        for (int bit = 0; bit < 8; bit++) {
            memcpy(copy, file, sizeof file);
            copy[i] ^= (uint8_t)(1u << bit);
            CHECK(shutdown_record_parse(copy, sizeof file, &back) != SHUTDOWN_RECORD_PARSED);
        }
    }
    for (size_t n = 0; n <= sizeof copy; n++) {
        memset(copy, 0, sizeof copy);
        memcpy(copy, file, n < sizeof file ? n : sizeof file);
        enum shutdown_record_parse p = shutdown_record_parse(copy, n, &back);
        CHECK((p == SHUTDOWN_RECORD_PARSED) == (n == sizeof file));
    }
    CHECK(shutdown_record_parse(NULL, sizeof file, &back) == SHUTDOWN_RECORD_BAD_SIZE);
    /* Fields a writer never makes: refused even with a good check. */
    struct shutdown_record bad;
    uint32_t bad_states[] = { 0, 5, 0xFFFFFFFFu };
    for (size_t i = 0; i < sizeof bad_states / sizeof bad_states[0]; i++) {
        bad = r;
        bad.state = bad_states[i];
        shutdown_record_encode(&bad, copy);
        CHECK(shutdown_record_parse(copy, sizeof file, &back) == SHUTDOWN_RECORD_BAD_FIELD);
    }
    bad = r;
    bad.phase = SHUTDOWN_RECORD_PHASES;
    shutdown_record_encode(&bad, copy);
    CHECK(shutdown_record_parse(copy, sizeof file, &back) == SHUTDOWN_RECORD_BAD_FIELD);
    bad = r;
    bad.flags = 8;
    shutdown_record_encode(&bad, copy);
    CHECK(shutdown_record_parse(copy, sizeof file, &back) == SHUTDOWN_RECORD_BAD_FIELD);
    bad = r;
    bad.action = 0;                                        /* a shutdown has one */
    shutdown_record_encode(&bad, copy);
    CHECK(shutdown_record_parse(copy, sizeof file, &back) == SHUTDOWN_RECORD_BAD_FIELD);
    /* RUNNING is no shutdown: anything of one is refused. */
    struct shutdown_record run;
    memset(&run, 0, sizeof run);
    run.state = SHUTDOWN_RECORD_RUNNING;
    run.uptime_ms = 99;
    shutdown_record_encode(&run, copy);
    CHECK(shutdown_record_parse(copy, sizeof file, &back) == SHUTDOWN_RECORD_PARSED &&
          back.state == SHUTDOWN_RECORD_RUNNING && back.uptime_ms == 99);
    run.action = 1;
    shutdown_record_encode(&run, copy);
    CHECK(shutdown_record_parse(copy, sizeof file, &back) == SHUTDOWN_RECORD_BAD_FIELD);
    /* Texts: too long is cut (ending in a 0 byte), a control byte becomes
     * '?', and the result parses. A text with bytes after its end, or
     * none, is refused (made by hand, check fixed up). */
    struct shutdown_record odd = r;
    memset(odd.asked_by, 'A', sizeof odd.asked_by);        /* no 0 byte at all */
    odd.waiting_for[0] = '\n';
    shutdown_record_encode(&odd, copy);
    CHECK(shutdown_record_parse(copy, sizeof file, &back) == SHUTDOWN_RECORD_PARSED);
    CHECK(strlen(back.asked_by) == SHUTDOWN_RECORD_TEXT - 1 && back.waiting_for[0] == '?');
    memcpy(copy, file, sizeof file);
    copy[48 + 10] = 'x';                                   /* after "initk"'s 0 */
    uint32_t crc = crc32(0, copy, SHUTDOWN_RECORD_SIZE - 4);
    for (int i = 0; i < 4; i++)
        copy[SHUTDOWN_RECORD_SIZE - 4 + i] = (uint8_t)(crc >> (8 * i));
    CHECK(shutdown_record_parse(copy, sizeof file, &back) == SHUTDOWN_RECORD_BAD_FIELD);
    memcpy(copy, file, sizeof file);
    copy[50] = 0x7F;                                       /* not printable */
    crc = crc32(0, copy, SHUTDOWN_RECORD_SIZE - 4);
    for (int i = 0; i < 4; i++)
        copy[SHUTDOWN_RECORD_SIZE - 4 + i] = (uint8_t)(crc >> (8 * i));
    CHECK(shutdown_record_parse(copy, sizeof file, &back) == SHUTDOWN_RECORD_BAD_FIELD);
    CHECK(shutdown_record_parse_name(SHUTDOWN_RECORD_BAD_CHECK)[0] == 'd');
    CHECK(shutdown_record_parse_name((enum shutdown_record_parse)99)[0] == '?');
    /* Random records always round-trip; random bytes never parse to
     * anything a writer could not have made. */
    for (int round = 0; round < 2000; round++) {
        uint8_t junk[SHUTDOWN_RECORD_SIZE];
        for (size_t i = 0; i < sizeof junk; i++)
            junk[i] = (uint8_t)rnd();
        if (shutdown_record_parse(junk, sizeof junk, &back) == SHUTDOWN_RECORD_PARSED) {
            shutdown_record_encode(&back, copy);
            CHECK(memcmp(copy, junk, sizeof junk) == 0);
        }
    }
}

/* --------------------------------------------------- the saved seed -- */

/* lib/random_seed_file.h: a file round-trips; every single changed byte,
 * every shorter or longer size and every out-of-range field is refused;
 * the judge's rules in order (a replay before anything else). */
static void test_random_seed(void)
{
    struct random_seed_record r, back;
    memset(&r, 0, sizeof r);
    r.origin = RANDOM_SEED_ORIGIN_SHUTDOWN;
    r.flags = RANDOM_SEED_FLAG_READY;
    r.generation = 0x0102030405060708ull;
    for (size_t i = 0; i < RANDOM_SEED_MACHINE; i++)
        r.machine[i] = (uint8_t)(i * 7);
    for (size_t i = 0; i < RANDOM_SEED_NONCE; i++)
        r.nonce[i] = (uint8_t)(0xF0 + i);
    for (size_t i = 0; i < RANDOM_SEED_BYTES; i++)
        r.seed[i] = (uint8_t)rnd();
    uint8_t file[RANDOM_SEED_FILE_SIZE], copy[RANDOM_SEED_FILE_SIZE + 8];
    random_seed_encode(&r, file);
    CHECK(memcmp(file, "KVRSEED", 8) == 0);
    CHECK(file[24] == 0x08 && file[31] == 0x01);          /* little-endian */
    CHECK(random_seed_parse(file, sizeof file, &back) == RANDOM_SEED_PARSED);
    CHECK(memcmp(&back, &r, sizeof r) == 0);
    for (size_t i = 0; i < sizeof file; i++) {
        for (int bit = 0; bit < 8; bit += 3) {
            memcpy(copy, file, sizeof file);
            copy[i] ^= (uint8_t)(1u << bit);
            CHECK(random_seed_parse(copy, sizeof file, &back) != RANDOM_SEED_PARSED);
        }
    }
    for (size_t n = 0; n <= sizeof copy; n++) {
        memset(copy, 0, sizeof copy);
        memcpy(copy, file, n < sizeof file ? n : sizeof file);
        enum random_seed_parse p = random_seed_parse(copy, n, &back);
        CHECK((p == RANDOM_SEED_PARSED) == (n == sizeof file));
    }
    CHECK(random_seed_parse(NULL, sizeof file, &back) == RANDOM_SEED_BAD_SIZE);
    /* Fields a writer never makes: refused even with a good check. */
    struct random_seed_record bad = r;
    bad.origin = 0;
    random_seed_encode(&bad, copy);
    CHECK(random_seed_parse(copy, sizeof file, &back) == RANDOM_SEED_BAD_FIELD);
    bad = r;
    bad.origin = 4;
    random_seed_encode(&bad, copy);
    CHECK(random_seed_parse(copy, sizeof file, &back) == RANDOM_SEED_BAD_FIELD);
    bad = r;
    bad.flags = 2;
    random_seed_encode(&bad, copy);
    CHECK(random_seed_parse(copy, sizeof file, &back) == RANDOM_SEED_BAD_FIELD);
    bad = r;
    bad.generation = 0;
    random_seed_encode(&bad, copy);
    CHECK(random_seed_parse(copy, sizeof file, &back) == RANDOM_SEED_BAD_FIELD);

    /* The ledger. */
    struct random_seed_ledger l = { .consumed = 77 }, lb = { 0 };
    uint8_t lf[RANDOM_SEED_LEDGER_SIZE];
    random_seed_ledger_encode(&l, lf);
    CHECK(random_seed_ledger_parse(lf, sizeof lf, &lb) == RANDOM_SEED_PARSED && lb.consumed == 77);
    CHECK(random_seed_ledger_parse(lf, sizeof lf - 1, &lb) == RANDOM_SEED_BAD_SIZE);
    CHECK(random_seed_ledger_parse(file, sizeof lf, &lb) != RANDOM_SEED_PARSED);
    CHECK(random_seed_parse(lf, sizeof lf, &back) == RANDOM_SEED_BAD_SIZE);
    for (size_t i = 0; i < sizeof lf; i++) {
        uint8_t c[RANDOM_SEED_LEDGER_SIZE];
        memcpy(c, lf, sizeof lf);
        c[i] ^= 0x40;
        CHECK(random_seed_ledger_parse(c, sizeof c, &lb) != RANDOM_SEED_PARSED);
    }

    /* The judge. */
    struct random_seed_ledger older = { .consumed = r.generation - 1 };
    struct random_seed_ledger same = { .consumed = r.generation };
    uint8_t other[RANDOM_SEED_MACHINE];
    memcpy(other, r.machine, sizeof other);
    other[5] ^= 1;
    CHECK(random_seed_judge(&r, &older, r.machine) == RANDOM_SEED_COUNT);
    CHECK(random_seed_judge(&r, &same, r.machine) == RANDOM_SEED_SEEN_BEFORE);
    CHECK(random_seed_judge(&r, NULL, r.machine) == RANDOM_SEED_SEEN_BEFORE);
    CHECK(random_seed_judge(&r, &older, other) == RANDOM_SEED_OTHER_MACHINE);
    CHECK(random_seed_judge(&r, &same, other) == RANDOM_SEED_SEEN_BEFORE);
    bad = r;
    bad.origin = RANDOM_SEED_ORIGIN_BOOT;
    CHECK(random_seed_judge(&bad, &older, r.machine) == RANDOM_SEED_NOT_CLEAN);
    bad = r;
    bad.origin = RANDOM_SEED_ORIGIN_PERIODIC;
    CHECK(random_seed_judge(&bad, &older, r.machine) == RANDOM_SEED_COUNT);
    bad.flags = 0;
    CHECK(random_seed_judge(&bad, &older, r.machine) == RANDOM_SEED_NOT_CLEAN);
    for (int v = RANDOM_SEED_COUNT; v <= RANDOM_SEED_SEEN_BEFORE; v++)
        CHECK(strcmp(random_seed_verdict_name((enum random_seed_verdict)v), "?") != 0);
    for (int p = RANDOM_SEED_PARSED; p <= RANDOM_SEED_BAD_FIELD; p++)
        CHECK(strcmp(random_seed_parse_name((enum random_seed_parse)p), "?") != 0);
}

/* --------------------------------------------------------------- crc32 -- */

/* crc32_table.h's tables are written out as constants (K442). Rebuild
 * each entry from its polynomial; entry b shows through the API as the
 * one byte b (crc32 from ~0 leaves ~table[b], crc32c_raw from 0 leaves
 * the CRC-32C table's entry b). */
static void test_crc32(void)
{
    for (uint32_t b = 0; b < 256; b++) {
        uint32_t c = b, cc = b;
        for (int bit = 0; bit < 8; bit++) {
            c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            cc = (cc & 1) ? 0x82F63B78u ^ (cc >> 1) : cc >> 1;
        }
        uint8_t byte = (uint8_t)b;
        CHECK(~crc32(~0u, &byte, 1) == c);
        CHECK(crc32c_raw(0, &byte, 1) == cc);
    }
    CHECK(crc32(0, "123456789", 9) == 0xCBF43926u);
    CHECK(crc32(0, "", 0) == 0);
    CHECK(~crc32c_raw(~0u, "123456789", 9) == 0xE3069283u);
    /* In pieces, at every split, the same as at once. */
    static const char text[] = "The quick brown fox jumps over the lazy dog";
    size_t n = sizeof text - 1;
    CHECK(crc32(0, text, n) == 0x414FA339u);
    for (size_t split = 0; split <= n; split++) {
        CHECK(crc32(crc32(0, text, split), text + split, n - split) == 0x414FA339u);
        CHECK(crc32c_raw(crc32c_raw(~0u, text, split), text + split, n - split) ==
              crc32c_raw(~0u, text, n));
    }
}

/* ----------------------------------------------------------- safe_name -- */

/* audit 13: names from a disk printed on a terminal. Every control byte,
 * C1 control and invalid UTF-8 byte comes out as text; valid UTF-8 and
 * plain text as they are; an escape is never cut in half. */
static bool safe_is(const char *in, const char *want)
{
    char out[256];
    size_t n = safe_name(in, out, sizeof out);
    if (strcmp(out, want) != 0 || n != strlen(want)) {
        printf("  safe_name: got \"%s\", want \"%s\"\n", out, want);
        return false;
    }
    return true;
}

static void test_safe_name(void)
{
    CHECK(safe_is("notes.txt", "notes.txt"));
    CHECK(safe_is("", ""));
    CHECK(safe_is("\x1b]7;file://h/x\x07", "\\x1b]7;file://h/x\\x07"));
    CHECK(safe_is("a\fb\nc\rd\te\x7f", "a\\x0cb\\x0ac\\x0dd\\x09e\\x7f"));
    CHECK(safe_is("\xc2\x9b" "2J", "\\u009b2J"));               /* CSI as C1 */
    CHECK(safe_is("\xc2\x80", "\\u0080"));
    CHECK(safe_is("\x9b" "2J", "\\x9b2J"));                     /* 8-bit CSI */
    CHECK(safe_is("caf\xc3\xa9 \xe6\x97\xa5 \xf0\x9f\x98\x80", "caf\xc3\xa9 \xe6\x97\xa5 \xf0\x9f\x98\x80"));
    CHECK(safe_is("\xc2\xa0", "\xc2\xa0"));                     /* U+00A0: kept */
    CHECK(safe_is("a\\x1b", "a\\\\x1b"));                       /* can't fake one */
    CHECK(safe_is("\xc0\x9b", "\\xc0\\x9b"));                   /* overlong */
    CHECK(safe_is("\xe0\x82\x9b", "\\xe0\\x82\\x9b"));          /* overlong */
    CHECK(safe_is("\xed\xa0\x80", "\\xed\\xa0\\x80"));          /* surrogate */
    CHECK(safe_is("\xf4\x90\x80\x80", "\\xf4\\x90\\x80\\x80"));  /* past U+10FFFF */
    CHECK(safe_is("\xe6\x97", "\\xe6\\x97"));                   /* cut short */
    /* Never half an escape, always terminated; no write past `size`. */
    char small[6];
    memset(small, 'Z', sizeof small);
    CHECK(safe_name("ab\x1b", small, 5) == 2 && strcmp(small, "ab") == 0 && small[5] == 'Z');
    char one[1] = { 'Z' };
    CHECK(safe_name("x", one, 1) == 0 && one[0] == '\0');
    /* Every byte value alone: no control byte survives. */
    for (int b = 1; b < 256; b++) {
        char in[2] = { (char)b, 0 }, out[16];
        safe_name(in, out, sizeof out);
        for (const unsigned char *q = (const unsigned char *)out; *q; q++)
            CHECK(*q >= 0x20 && *q != 0x7f && *q < 0x80);
    }
    /* The worst case fits SAFE_NAME_SIZE. */
    char worst_in[64], worst_out[SAFE_NAME_SIZE(63)];
    memset(worst_in, 0x1b, 63);
    worst_in[63] = '\0';
    CHECK(safe_name(worst_in, worst_out, sizeof worst_out) == 63 * 4);
}

/* K1445 (audit 16, L3): a message with a name in it. The same escapes,
 * but its own line breaks, carriage returns and tabs stay, and a
 * backslash stays single. And safe_name_is_plain says when a name needs
 * none at all (kosh's completion offers only those). */
static bool safe_text_is(const char *in, const char *want)
{
    char out[256];
    size_t n = safe_text(in, out, sizeof out);
    if (strcmp(out, want) != 0 || n != strlen(want)) {
        printf("  safe_text: got \"%s\", want \"%s\"\n", out, want);
        return false;
    }
    return true;
}

static void test_safe_text(void)
{
    CHECK(safe_text_is("Deleted /tmp/a\n", "Deleted /tmp/a\n"));
    CHECK(safe_text_is("rm: can't delete /x\x1b[2J\x1b]0;evil\x07: gone\n",
                       "rm: can't delete /x\\x1b[2J\\x1b]0;evil\\x07: gone\n"));
    CHECK(safe_text_is("a\tb\rc\nd", "a\tb\rc\nd"));
    CHECK(safe_text_is("C:\\path", "C:\\path"));          /* one backslash stays one */
    CHECK(safe_text_is("\xc2\x9b" "2J \x9b \x7f \x08", "\\u009b2J \\x9b \\x7f \\x08"));
    CHECK(safe_text_is("caf\xc3\xa9 \xe2\x94\x80", "caf\xc3\xa9 \xe2\x94\x80"));
    /* No byte a terminal acts on survives, but the three kept. */
    for (int b = 1; b < 256; b++) {
        char in[2] = { (char)b, 0 }, out[16];
        safe_text(in, out, sizeof out);
        for (const unsigned char *q = (const unsigned char *)out; *q; q++)
            CHECK((*q >= 0x20 && *q != 0x7f && *q < 0x80) || *q == '\n' || *q == '\r' ||
                  *q == '\t');
    }
    char small[4];
    CHECK(safe_text("ab\x1b", small, sizeof small) == 2 && strcmp(small, "ab") == 0);

    CHECK(safe_name_is_plain("notes.txt"));
    CHECK(safe_name_is_plain("caf\xc3\xa9 a\\b"));
    CHECK(safe_name_is_plain(""));
    CHECK(!safe_name_is_plain("a\x1b"));
    CHECK(!safe_name_is_plain("a\tb"));
    CHECK(!safe_name_is_plain("\xc2\x9b"));
    CHECK(!safe_name_is_plain("\x9b"));
    CHECK(!safe_name_is_plain("\xe6\x97"));
}

/* Review of K1430, L1: a message formatted with its names made safe - the
 * format's own line breaks stay, a name's CR, LF and tab don't, so a file
 * named "x\rDeleted 0 files" can't overwrite its line or forge another. */
static bool safe_format_is(const char *want, const char *format, const char *name)
{
    char out[256];
    size_t n = safe_format(out, sizeof out, format, name);
    if (strcmp(out, want) != 0 || n != strlen(want)) {
        printf("  safe_format: got \"%s\", want \"%s\"\n", out, want);
        return false;
    }
    return true;
}

static void test_safe_format(void)
{
    CHECK(safe_format_is("Deleted x\\x0dDeleted 0 files\n", "Deleted %s\n",
                         "x\rDeleted 0 files"));
    CHECK(safe_format_is("can't open a\\x0afake line\n", "can't open %s\n", "a\nfake line"));
    CHECK(safe_format_is("\ta\\x09b\r\n", "\t%s\r\n", "a\tb"));          /* the format's kept */
    CHECK(safe_format_is("x\\x1b[2J C:\\p\n", "%s\n", "x\x1b[2J C:\\p"));  /* ESC; one '\\' */
    CHECK(safe_format_is("[  ab]", "[%4s]", "ab"));                          /* padding */
    CHECK(safe_format_is("[ab]", "[%.2s]", "abc"));                          /* precision */
    CHECK(safe_format_is("caf\xc3\xa9!", "%.5s!", "caf\xc3\xa9"));          /* a whole char */
    CHECK(safe_format_is("caf\\xc3!", "%.4s!", "caf\xc3\xa9"));             /* cut inside: escaped */
    char c_out[32];
    safe_format(c_out, sizeof c_out, "%c|%d|%s", '\r', -5, "ok");
    CHECK(strcmp(c_out, "\\x0d|-5|ok") == 0);
    /* A cut never leaves half an escape, nor a later piece after it. */
    char small[8];
    CHECK(safe_format(small, sizeof small, "ab%sZ", "\r\r") == 6 && strcmp(small, "ab\\x0d") == 0);
    char one[1];
    CHECK(safe_format(one, sizeof one, "%s", "x") == 0 && one[0] == '\0');
    /* Every byte of a name: nothing a terminal acts on, no line control. */
    for (int b = 1; b < 256; b++) {
        char in[2] = { (char)b, 0 }, out[16];
        safe_format(out, sizeof out, "%s", in);
        for (const unsigned char *q = (const unsigned char *)out; *q; q++)
            CHECK(*q >= 0x20 && *q != 0x7f && *q < 0x80);
    }
}

/* Review r3, finding 11: the security log's fields, cleaned in place by
 * the same rule (C1 in UTF-8 and stray 0x80-0x9F included). */
static bool safe_in_place_is(const char *in, const char *want)
{
    char text[64];
    strcpy(text, in);
    safe_text_in_place(text);
    if (strcmp(text, want) != 0) {
        printf("  safe_text_in_place: got \"%s\", want \"%s\"\n", text, want);
        return false;
    }
    return true;
}

static void test_safe_text_in_place(void)
{
    CHECK(safe_in_place_is("plain text", "plain text"));
    CHECK(safe_in_place_is("a\nb\x1b[2J\x7f", "a?b?[2J?"));
    CHECK(safe_in_place_is("\xc2\x9b" "2J", "??2J"));            /* CSI as C1 */
    CHECK(safe_in_place_is("\x9b" "2J", "?2J"));                  /* 8-bit CSI */
    CHECK(safe_in_place_is("\x85x\x90", "?x?"));
    CHECK(safe_in_place_is("caf\xc3\xa9 \xe2\x82\xac", "caf\xc3\xa9 \xe2\x82\xac")); /* kept */
    CHECK(safe_in_place_is("\xe6\x97", "??"));                   /* cut short */
    for (int b = 1; b < 256; b++) {
        char text[2] = { (char)b, 0 };
        safe_text_in_place(text);
        CHECK((unsigned char)text[0] >= 0x20 && (unsigned char)text[0] != 0x7f &&
              (unsigned char)text[0] < 0x80);
    }
}

/* ----------------------------------------------------------- json_text -- */

/* The whole text as JSON string contents (no quotes). */
static size_t json_all(const char *in, size_t length, char *out, size_t size)
{
    size_t n = 0;
    const unsigned char *p = (const unsigned char *)in;
    while (length > 0) {
        char piece[JSON_TEXT_PIECE_MAX];
        size_t used;
        size_t k = json_text_piece(p, length, piece, &used);
        if (k < 1 || k > JSON_TEXT_PIECE_MAX || used < 1 || used > length || n + k >= size)
            return (size_t)-1;
        memcpy(out + n, piece, k);
        n += k;
        p += used;
        length -= used;
    }
    out[n] = '\0';
    return n;
}

/* A strict UTF-8 check of its own (not json_utf8_length): no overlong
 * form, no surrogate, nothing past U+10FFFF. */
static int strict_utf8(const unsigned char *s, size_t n)
{
    for (size_t i = 0; i < n;) {
        unsigned c = s[i], len, cp;
        if (c < 0x80) { i++; continue; }
        if ((c & 0xE0) == 0xC0) { len = 2; cp = c & 0x1F; }
        else if ((c & 0xF0) == 0xE0) { len = 3; cp = c & 0x0F; }
        else if ((c & 0xF8) == 0xF0) { len = 4; cp = c & 0x07; }
        else return 0;
        if (i + len > n)
            return 0;
        for (unsigned k = 1; k < len; k++) {
            if ((s[i + k] & 0xC0) != 0x80)
                return 0;
            cp = cp << 6 | (s[i + k] & 0x3F);
        }
        static const unsigned least[5] = { 0, 0, 0x80, 0x800, 0x10000 };
        if (cp < least[len] || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF))
            return 0;
        i += len;
    }
    return 1;
}

static void test_json_text(void)
{
    char out[256];
    CHECK(json_all("plain", 5, out, sizeof out) == 5 && strcmp(out, "plain") == 0);
    CHECK(json_all("a\"b\\c\n\t\x01\x7f", 9, out, sizeof out) != (size_t)-1 &&
          strcmp(out, "a\\\"b\\\\c\\n\\t\\u0001\\u007f") == 0);
    /* Valid UTF-8 of every length stays as it is. */
    const char *good = "\xC3\xA9 \xE2\x82\xAC \xF0\x9F\x98\x80 \xF4\x8F\xBF\xBF \xED\x9F\xBF";
    CHECK(json_all(good, strlen(good), out, sizeof out) == strlen(good) &&
          strcmp(out, good) == 0);
    /* Each invalid form: one \ufffd per byte it couldn't use. */
    static const struct { const char *in; const char *want; } bad[] = {
        { "\x80", "\\ufffd" },                          /* a stray continuation */
        { "\xC0\x80", "\\ufffd\\ufffd" },               /* overlong NUL         */
        { "\xC1\xBF", "\\ufffd\\ufffd" },               /* overlong             */
        { "\xE0\x80\x80", "\\ufffd\\ufffd\\ufffd" },    /* overlong, 3 bytes    */
        { "\xF0\x80\x80\x80", "\\ufffd\\ufffd\\ufffd\\ufffd" },
        { "\xED\xA0\x80", "\\ufffd\\ufffd\\ufffd" },    /* a surrogate          */
        { "\xF4\x90\x80\x80", "\\ufffd\\ufffd\\ufffd\\ufffd" }, /* past U+10FFFF */
        { "\xF5\x80", "\\ufffd\\ufffd" },
        { "\xFF", "\\ufffd" },
        { "a\xE2\x82", "a\\ufffd\\ufffd" },             /* cut short at the end */
        { "\xE2\x82z", "\\ufffd\\ufffdz" },             /* cut short mid-text   */
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++)
        CHECK(json_all(bad[i].in, strlen(bad[i].in), out, sizeof out) != (size_t)-1 &&
              strcmp(out, bad[i].want) == 0);
    /* Random bytes: always valid UTF-8, never a raw control character. */
    for (int round = 0; round < 20000; round++) {
        unsigned char in[24];
        size_t n = 1 + rnd() % sizeof in;
        for (size_t i = 0; i < n; i++) {
            unsigned char b = (unsigned char)rnd();
            in[i] = b == 0 ? 0x80 : b;          /* a C string: no NUL inside */
        }
        static char big[24 * JSON_TEXT_PIECE_MAX + 1];
        size_t m = json_all((const char *)in, n, big, sizeof big);
        int raw_control = 0;
        for (size_t i = 0; m != (size_t)-1 && i < m; i++)
            raw_control |= (unsigned char)big[i] < 0x20 || big[i] == 0x7f;
        CHECK(m != (size_t)-1 && strict_utf8((const unsigned char *)big, m) && !raw_control);
    }
}

int main(void)
{
    test_unicode();
    test_format();
    test_time();
    test_dns();
    test_log_chain();
    test_errno();
    test_entropy_health();
    test_random_seed();
    test_shutdown_record();
    test_crc32();
    test_json_text();
    test_safe_name();
    test_safe_text();
    test_safe_format();
    test_safe_text_in_place();
    if (failures > 0) {
        printf("lib_test: %u failure(s)\n", failures);
        return 1;
    }
    printf("lib_test: unicode, format, time, dns, log_chain, errno, entropy health, the "
           "saved seed, shutdown record, crc32, json_text and safe_name passed\n");
    return 0;
}

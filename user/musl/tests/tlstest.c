/*
 * tlstest - kv_tls's checks on Kovalen (test ISO only; docs/TLS.md).
 *
 *   tlstest unit
 *       what needs no server: the clock rule at its edges, the words for
 *       every error, host names refused before the network, the random
 *       hook, and the shipped root list (every certificate in
 *       /res/certs/roots.pem parses with our build of Mbed TLS).
 *   tlstest expect HOST PORT RESULT
 *       connect, and check kv_tls's answer is RESULT: ok, untrusted, name,
 *       expired, not-yet, certificate, version, alert, handshake. For ok it
 *       also fetches /small over HTTP and needs TLS's proper close at the
 *       end. Prints kv_tls's reason either way.
 *   tlstest bench HOST PORT COUNT PATH
 *       COUNT full handshakes (no resumption), then one download of PATH:
 *       "TLSBENCH handshake-ms=AVG max-ms=MAX download-kb=K mbs=M.MM"
 *       (src/net/e2e_test.c prints it with the run).
 *
 * Exit code 0 when every check passed; 1 otherwise, with one line per
 * failed check; 2 for a wrong command line.
 */
#include "kovalen.h"
#include "kv_tls.h"
#include "kv_tls_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <mbedtls/entropy.h>
#include <mbedtls/x509_crt.h>

static int failures;

#define CHECK(cond)                                                                 \
    do {                                                                            \
        if (!(cond)) {                                                              \
            printf("tlstest: FAILED %s (line %d)\n", #cond, __LINE__);              \
            failures++;                                                             \
        }                                                                           \
    } while (0)

int mbedtls_hardware_poll(void *data, unsigned char *out, size_t size, size_t *produced);

/* ------------------------------------------------------------- unit -- */

static void unit_clock(void)
{
    char why[KV_TLS_WHY_MAX];
    CHECK(kv_tls_check_clock(0, false, why, sizeof why) == KV_TLS_E_CLOCK);
    CHECK(strstr(why, "isn't set") != NULL);
    CHECK(kv_tls_check_clock(0, true, why, sizeof why) == KV_TLS_E_CLOCK);
    CHECK(strstr(why, "1970-01-01") != NULL);       /* says what the clock says */
    CHECK(kv_tls_check_clock(KV_TLS_ROOTS_EPOCH - 1, true, why, sizeof why) == KV_TLS_E_CLOCK);
    CHECK(kv_tls_check_clock(KV_TLS_ROOTS_EPOCH, true, why, sizeof why) == 0);
    CHECK(kv_tls_check_clock(KV_TLS_ROOTS_EPOCH + 86400LL * 365 * 30, true, why,
                             sizeof why) == 0);
    /* A tiny buffer is cut, never overrun. */
    char tiny[8];
    memset(tiny, 'x', sizeof tiny);
    CHECK(kv_tls_check_clock(0, false, tiny, sizeof tiny) == KV_TLS_E_CLOCK);
    CHECK(tiny[sizeof tiny - 1] == '\0');
}

static void unit_words(void)
{
    /* Every error has its own words, and none is the "unknown" fallback. */
    const char *seen[32];
    int count = 0;
    for (int e = KV_TLS_E_ALERT; e <= KV_TLS_E_RANDOM; e++) {
        const char *text = kv_tls_error_text(e);
        CHECK(text != NULL && text[0] != '\0');
        for (int i = 0; i < count; i++)
            CHECK(strcmp(seen[i], text) != 0);
        if (count < 32)
            seen[count++] = text;
    }
    CHECK(count == KV_TLS_E_RANDOM - KV_TLS_E_ALERT + 1);
    CHECK(strcmp(kv_tls_error_text(-ECONNREFUSED), kv_tls_error_text(KV_TLS_E_HANDSHAKE)) != 0);
}

static void unit_names(void)
{
    struct kv_tls *t = (struct kv_tls *)1;
    char why[KV_TLS_WHY_MAX], longname[300];
    CHECK(kv_tls_connect(&t, "", 443, 1000, why, sizeof why) == KV_TLS_E_BAD_NAME);
    CHECK(t == NULL);
    CHECK(kv_tls_connect(&t, NULL, 443, 1000, why, sizeof why) == KV_TLS_E_BAD_NAME);
    CHECK(kv_tls_connect(&t, "a b.example", 443, 1000, why, sizeof why) == KV_TLS_E_BAD_NAME);
    memset(longname, 'a', sizeof longname - 1);
    longname[sizeof longname - 1] = '\0';
    CHECK(kv_tls_connect(&t, longname, 443, 1000, why, sizeof why) == KV_TLS_E_BAD_NAME);
    CHECK(kv_tls_read(NULL, why, sizeof why) < 0);
    CHECK(kv_tls_write_all(NULL, "x", 1) < 0);
    struct kv_tls_info info;
    CHECK(kv_tls_info(NULL, &info) < 0);
    kv_tls_close(NULL);                             /* allowed, does nothing */
}

static void unit_random(void)
{
    unsigned char a[64], b[64], zero[64] = { 0 };
    size_t na = 0, nb = 0;
    CHECK(mbedtls_hardware_poll(NULL, a, sizeof a, &na) == 0 && na == sizeof a);
    CHECK(mbedtls_hardware_poll(NULL, b, sizeof b, &nb) == 0 && nb == sizeof b);
    CHECK(memcmp(a, zero, sizeof a) != 0);
    CHECK(memcmp(a, b, sizeof a) != 0);
    CHECK(!kv_tls_random_failed());
}

/* The shipped list: every certificate parses, and kv_tls trusts them all
 * (plus the test authority on this image). */
static void unit_roots(void)
{
    FILE *f = fopen(KV_TLS_ROOTS_FILE, "r");
    CHECK(f != NULL);
    size_t begins = 0;
    char line[128];
    while (f && fgets(line, sizeof line, f))
        if (strncmp(line, "-----BEGIN CERTIFICATE-----", 27) == 0)
            begins++;
    if (f)
        fclose(f);
    mbedtls_x509_crt chain;
    mbedtls_x509_crt_init(&chain);
    int failed = mbedtls_x509_crt_parse_file(&chain, KV_TLS_ROOTS_FILE);
    size_t parsed = 0;
    for (const mbedtls_x509_crt *c = &chain; c && c->raw.len; c = c->next)
        parsed++;
    mbedtls_x509_crt_free(&chain);
    printf("tlstest: %s: %zu certificates, %zu parsed, %d refused\n", KV_TLS_ROOTS_FILE, begins,
           parsed, failed);
    CHECK(failed == 0);
    CHECK(begins >= 100 && parsed == begins);

    char why[KV_TLS_WHY_MAX];
    int err = kv_tls_prepare(why, sizeof why);
    if (err != 0)
        printf("tlstest: kv_tls_prepare: %s\n", why);
    CHECK(err == 0);
    size_t test_roots = access(KV_TLS_TEST_ROOTS_FILE, R_OK) == 0 ? 1 : 0;
    CHECK(test_roots == 1);                         /* this runs on the test image */
    CHECK(kv_tls_roots_loaded() == parsed + test_roots);
}

static int unit(void)
{
    unit_clock();
    unit_words();
    unit_names();
    unit_random();
    unit_roots();
    printf("tlstest unit: %s\n", failures ? "FAILED" : "all passed");
    return failures ? 1 : 0;
}

/* ----------------------------------------------------------- expect -- */

static const struct { const char *name; int code; } results[] = {
    { "ok", 0 },
    { "untrusted", KV_TLS_E_UNTRUSTED },   { "name", KV_TLS_E_NAME },
    { "expired", KV_TLS_E_EXPIRED },       { "not-yet", KV_TLS_E_NOT_YET },
    { "certificate", KV_TLS_E_CERTIFICATE }, { "version", KV_TLS_E_VERSION },
    { "alert", KV_TLS_E_ALERT },           { "handshake", KV_TLS_E_HANDSHAKE },
};

static bool parse_port(const char *text, uint16_t *out)
{
    char *end;
    long v = strtol(text, &end, 10);
    if (*text == '\0' || *end != '\0' || v < 1 || v > 65535)
        return false;
    *out = (uint16_t)v;
    return true;
}

/* GET path over t. The body ends at its Content-Length (servers often just
 * close after it, without TLS's close message - the length is what makes
 * that safe), or, without a length, at TLS's close. Returns the bytes of
 * the body, or -1. */
static long get(struct kv_tls *t, const char *host, const char *path)
{
    char request[256];
    int n = snprintf(request, sizeof request,
                     "GET %s HTTP/1.1\r\nHost: %s\r\nConnection: close\r\n\r\n", path, host);
    if (n < 0 || (size_t)n >= sizeof request || kv_tls_write_all(t, request, (size_t)n) != n)
        return -1;
    static char buffer[65536];
    long total = 0, header_end = -1, length = -1;
    char head[16] = "";
    for (;;) {
        if (length >= 0 && total >= header_end + length)
            break;                                  /* the whole body */
        long got = kv_tls_read(t, buffer, sizeof buffer);
        if (got == 0)
            break;                                  /* close_notify */
        if (got < 0) {
            printf("tlstest: reading: %s\n", kv_tls_error_text((int)got));
            return -1;
        }
        if (total == 0)
            memcpy(head, buffer, got < 15 ? (size_t)got : 15);
        if (header_end < 0) {
            char *e = memmem(buffer, (size_t)got, "\r\n\r\n", 4);
            if (e) {
                header_end = total + (e - buffer) + 4;
                /* The header is in this first piece (the helper's are short). */
                char *cl = memmem(buffer, (size_t)(e - buffer), "Content-Length: ", 16);
                if (cl)
                    length = strtol(cl + 16, NULL, 10);
            }
        }
        total += got;
    }
    if (strncmp(head, "HTTP/1.", 7) != 0 || strncmp(head + 9, "200", 3) != 0 || header_end < 0 ||
        (length >= 0 && total != header_end + length))
        return -1;
    return total - header_end;
}

static int expect(const char *host, const char *port_text, const char *want)
{
    uint16_t port;
    int wanted = 1;
    for (size_t i = 0; i < sizeof results / sizeof results[0]; i++)
        if (strcmp(want, results[i].name) == 0)
            wanted = results[i].code;
    if (!parse_port(port_text, &port) || wanted == 1) {
        printf("tlstest: expect HOST PORT ok|untrusted|name|expired|not-yet|certificate|"
               "version|alert|handshake\n");
        return 2;
    }
    char why[KV_TLS_WHY_MAX];
    struct kv_tls *t;
    int err = kv_tls_connect(&t, host, port, 15000, why, sizeof why);
    printf("tlstest: %s:%u -> %s%s%s\n", host, port, err == 0 ? "connected" :
           kv_tls_error_text(err), why[0] ? ": " : "", why);
    if (err != wanted) {
        printf("tlstest: FAILED: expected '%s'\n", want);
        if (err == 0)
            kv_tls_close(t);
        return 1;
    }
    if (err != 0)
        return 0;
    struct kv_tls_info info;
    if (kv_tls_info(t, &info) == 0)
        printf("tlstest: %s %s, %s (issued by %s, until %s)\n", info.version, info.cipher,
               info.subject, info.issuer, info.valid_until);
    long body = get(t, host, "/small");
    kv_tls_close(t);
    printf("tlstest: GET /small: %ld bytes\n", body);
    return body > 0 ? 0 : 1;
}

/* ------------------------------------------------------------ bench -- */

static int bench(const char *host, const char *port_text, const char *count_text,
                 const char *path)
{
    uint16_t port;
    int count = atoi(count_text);
    if (!parse_port(port_text, &port) || count < 1 || count > 1000)
        return 2;
    char why[KV_TLS_WHY_MAX];
    uint64_t total = 0, worst = 0;
    for (int i = 0; i < count; i++) {
        struct kv_tls *t;
        uint64_t start = uptime_ms();
        int err = kv_tls_connect(&t, host, port, 15000, why, sizeof why);
        uint64_t ms = uptime_ms() - start;
        if (err != 0) {
            printf("tlstest bench: %s\n", why);
            return 1;
        }
        kv_tls_close(t);
        total += ms;
        if (ms > worst)
            worst = ms;
    }
    struct kv_tls *t;
    if (kv_tls_connect(&t, host, port, 15000, why, sizeof why) != 0) {
        printf("tlstest bench: %s\n", why);
        return 1;
    }
    uint64_t start = uptime_ms();
    long body = get(t, host, path);
    uint64_t ms = uptime_ms() - start;
    kv_tls_close(t);
    if (body <= 0)
        return 1;
    uint64_t rate = ms ? (uint64_t)body * 1000 / ms : 0;         /* bytes per second */
    printf("TLSBENCH handshake-ms=%llu max-ms=%llu download-kb=%ld mbs=%llu.%02llu\n",
           (unsigned long long)(total / (uint64_t)count), (unsigned long long)worst, body / 1024,
           (unsigned long long)(rate / 1000000), (unsigned long long)(rate % 1000000 / 10000));
    return 0;
}

int main(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "unit") == 0)
        return unit();
    if (argc == 5 && strcmp(argv[1], "expect") == 0)
        return expect(argv[2], argv[3], argv[4]);
    if (argc == 6 && strcmp(argv[1], "bench") == 0)
        return bench(argv[2], argv[3], argv[4], argv[5]);
    printf("usage: tlstest unit | expect HOST PORT RESULT | bench HOST PORT COUNT PATH\n");
    return 2;
}

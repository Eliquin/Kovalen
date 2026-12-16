/*
 * kv_tls.c - TLS connections for Kovalen's programs, on Mbed TLS 3.6
 * (kv_tls.h says what it promises; docs/TLS.md says why).
 *
 * What is shared by every connection of a program, made once and only
 * read afterwards:
 *   - PSA (Mbed TLS's crypto core) and its random generator, seeded only
 *     from the kernel's READY generator (kv_tls_random.c);
 *   - the trusted roots, parsed from /res/certs/roots.pem;
 *   - one mbedtls_ssl_config: client, TLS 1.2 to 1.3, VERIFY_REQUIRED,
 *     the suites and groups below. Mbed TLS allows one config to serve
 *     many connections as long as it doesn't change.
 * If making them fails (most often: the generator isn't ready a moment
 * after boot), nothing is kept, and the next connection tries again.
 *
 * Each connection: a socket (sockets.h), an mbedtls_ssl_context reading
 * and writing it through send_cb/recv_cb, and the time-outs. During the
 * handshake one deadline covers it all (every socket wait is given what
 * is left of it); afterwards each read or write may wait the connection's
 * time-out, set once on the socket.
 *
 * Errors: Mbed TLS's are many and low-level; kv_tls turns each into one
 * KV_TLS_E_* and a sentence that names the rule that refused (kv_tls.h).
 */
#include "kovalen.h"
#include "sockets.h"
#include "dns.h"
#include "kv_tls.h"
#include "kv_tls_internal.h"

#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <mbedtls/ssl.h>
#include <mbedtls/x509_crt.h>
#include <mbedtls/error.h>
#include <mbedtls/platform_util.h>
#include <mbedtls/psa_util.h>
#include <mbedtls/net_sockets.h>      /* only its error codes: the sockets are ours */
#include <psa/crypto.h>

#define DEFAULT_TIMEOUT_MS   30000
#define CLOSE_TIMEOUT_MS     1000          /* the goodbye is best effort */
#define HOST_NAME_MAX_LEN    253           /* RFC 1035 */

/* The suites we offer, strongest first. TLS 1.3's three, then TLS 1.2's
 * ECDHE ones with AEAD ciphers: nothing without forward secrecy, nothing
 * in CBC mode. */
static const int suites[] = {
    MBEDTLS_TLS1_3_AES_128_GCM_SHA256,
    MBEDTLS_TLS1_3_AES_256_GCM_SHA384,
    MBEDTLS_TLS1_3_CHACHA20_POLY1305_SHA256,
    MBEDTLS_TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256,
    MBEDTLS_TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256,
    MBEDTLS_TLS_ECDHE_ECDSA_WITH_AES_256_GCM_SHA384,
    MBEDTLS_TLS_ECDHE_RSA_WITH_AES_256_GCM_SHA384,
    MBEDTLS_TLS_ECDHE_ECDSA_WITH_CHACHA20_POLY1305_SHA256,
    MBEDTLS_TLS_ECDHE_RSA_WITH_CHACHA20_POLY1305_SHA256,
    0
};

/* Key exchange groups, the most used first (X25519 then P-256). */
static const uint16_t groups[] = {
    MBEDTLS_SSL_IANA_TLS_GROUP_X25519,
    MBEDTLS_SSL_IANA_TLS_GROUP_SECP256R1,
    MBEDTLS_SSL_IANA_TLS_GROUP_SECP384R1,
    MBEDTLS_SSL_IANA_TLS_GROUP_SECP521R1,
    MBEDTLS_SSL_IANA_TLS_GROUP_NONE
};

/* What the certificate check accepts: Mbed TLS's default profile
 * (SHA-256 and up, RSA keys of 2048 bits and up, the curves above) - so
 * a chain signed with SHA-1 or MD5 is refused. */

static struct {
    pthread_mutex_t lock;
    bool ready;
    mbedtls_x509_crt roots;
    size_t roots_loaded;
    mbedtls_ssl_config conf;
} shared = { .lock = PTHREAD_MUTEX_INITIALIZER };

struct kv_tls {
    mbedtls_ssl_context ssl;
    int socket;
    uint64_t timeout_ms;            /* per read or write after the handshake */
    uint64_t deadline;              /* the handshake's, on uptime_ms(); 0: none */
    uint64_t socket_timeout;        /* what the socket's time-outs are set to */
    bool socket_timeout_set;        /* false until the first arm() */
    int socket_error;               /* the last socket error, -errno */
    int failed;                     /* a read or write failed: this, from then on */
    bool open;                      /* the handshake finished */
    bool peer_closed;               /* close_notify came */
};

/* now + ms, never wrapping (TIMEOUT_FOREVER is UINT64_MAX). */
static uint64_t deadline_after(uint64_t ms)
{
    uint64_t now = uptime_ms();
    return ms > UINT64_MAX - now ? UINT64_MAX : now + ms;
}

/* ------------------------------------------------------------- words -- */

static void say(char *why, size_t size, const char *format, ...)
{
    if (why == NULL || size == 0)
        return;
    va_list ap;
    va_start(ap, format);
    vsnprintf(why, size, format, ap);
    va_end(ap);
}

const char *kv_tls_error_text(int error)
{
    switch (error) {
    case KV_TLS_E_RANDOM:      return "the system's random generator isn't ready yet";
    case KV_TLS_E_CLOCK:       return "the clock is not set right";
    case KV_TLS_E_ROOTS:       return "there are no root certificates to trust";
    case KV_TLS_E_UNTRUSTED:   return "the server's certificate isn't from a trusted authority";
    case KV_TLS_E_NAME:        return "the server's certificate is for another name";
    case KV_TLS_E_EXPIRED:     return "the server's certificate has expired";
    case KV_TLS_E_NOT_YET:     return "the server's certificate isn't valid yet";
    case KV_TLS_E_CERTIFICATE: return "the server's certificate was refused";
    case KV_TLS_E_VERSION:     return "the server doesn't speak TLS 1.2 or 1.3";
    case KV_TLS_E_HANDSHAKE:   return "the TLS handshake failed";
    case KV_TLS_E_TRUNCATED:   return "the connection was cut off (no TLS close)";
    case KV_TLS_E_PROTOCOL:    return "the server sent a damaged or forged record";
    case KV_TLS_E_TIMEOUT:     return "the server didn't answer in time";
    case KV_TLS_E_BAD_NAME:    return "that is not a host name";
    case KV_TLS_E_MEMORY:      return "out of memory";
    case KV_TLS_E_ALERT:       return "the server refused the connection";
    default:
        return error < 0 ? dns_error_text(error) : "no error";
    }
}

/* "2026-12-03" from seconds since 1970 (UTC). */
static void format_date(int64_t seconds, char *out, size_t size)
{
    time_t t = (time_t)seconds;
    struct tm tm;
    if (gmtime_r(&t, &tm) == NULL || strftime(out, size, "%Y-%m-%d", &tm) == 0)
        snprintf(out, size, "?");
}

/* ------------------------------------------------------- shared state -- */

/* The wall clock must be known, and not before the root list was made:
 * every certificate date is checked against it, and a clock in 1970
 * would make each one "not yet valid" with no hint why. */
int kv_tls_check_clock(int64_t now, bool known, char *why, size_t why_size)
{
    char made[16];
    format_date(KV_TLS_ROOTS_EPOCH, made, sizeof made);
    if (!known) {
        say(why, why_size, "the date isn't known (the clock isn't set), so no certificate "
            "can be checked; set it with 'date set YYYY-MM-DD HH:MM'");
        return KV_TLS_E_CLOCK;
    }
    if (now < KV_TLS_ROOTS_EPOCH) {
        char says[16];
        format_date(now, says, sizeof says);
        say(why, why_size, "the clock says %s, before this system's root certificates were "
            "made (%s): the clock is wrong; set it with 'date set YYYY-MM-DD HH:MM'", says, made);
        return KV_TLS_E_CLOCK;
    }
    return 0;
}

static int check_clock(char *why, size_t why_size)
{
    struct timespec ts;
    bool known = clock_gettime(CLOCK_REALTIME, &ts) == 0;
    return kv_tls_check_clock(known ? (int64_t)ts.tv_sec : 0, known, why, why_size);
}

/* Make the shared state, under the lock. 0 or KV_TLS_E_*. */
static int prepare_locked(char *why, size_t why_size)
{
    if (shared.ready)
        return 0;
    kv_tls_random_reset();
    psa_status_t status = psa_crypto_init();
    if (status != PSA_SUCCESS) {
        if (kv_tls_random_failed()) {
            say(why, why_size, "the system's random generator isn't ready yet (it is still "
                "gathering randomness after start-up); try again in a moment");
            return KV_TLS_E_RANDOM;
        }
        say(why, why_size, "TLS couldn't start its cryptography (PSA error %d)", (int)status);
        return status == PSA_ERROR_INSUFFICIENT_MEMORY ? KV_TLS_E_MEMORY : KV_TLS_E_HANDSHAKE;
    }

    mbedtls_x509_crt_init(&shared.roots);
    int failed = mbedtls_x509_crt_parse_file(&shared.roots, KV_TLS_ROOTS_FILE);
    if (failed < 0) {
        mbedtls_x509_crt_free(&shared.roots);
        say(why, why_size, "the root certificates (%s) can't be read, so no server can be "
            "trusted (Mbed TLS error -0x%04x)", KV_TLS_ROOTS_FILE, (unsigned)-failed);
        return KV_TLS_E_ROOTS;
    }
    /* The test image's own authority, when it is there (kv_tls.h). */
    if (access(KV_TLS_TEST_ROOTS_FILE, R_OK) == 0 &&
        mbedtls_x509_crt_parse_file(&shared.roots, KV_TLS_TEST_ROOTS_FILE) < 0) {
        mbedtls_x509_crt_free(&shared.roots);
        say(why, why_size, "%s can't be read", KV_TLS_TEST_ROOTS_FILE);
        return KV_TLS_E_ROOTS;
    }
    size_t count = 0;
    for (const mbedtls_x509_crt *c = &shared.roots; c != NULL && c->raw.len > 0; c = c->next)
        count++;
    if (count == 0) {
        mbedtls_x509_crt_free(&shared.roots);
        say(why, why_size, "%s holds no root certificate, so no server can be trusted",
            KV_TLS_ROOTS_FILE);
        return KV_TLS_E_ROOTS;
    }
    shared.roots_loaded = count;

    mbedtls_ssl_config *c = &shared.conf;
    mbedtls_ssl_config_init(c);
    int err = mbedtls_ssl_config_defaults(c, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM,
                                          MBEDTLS_SSL_PRESET_DEFAULT);
    if (err != 0) {
        mbedtls_ssl_config_free(c);
        mbedtls_x509_crt_free(&shared.roots);
        say(why, why_size, "TLS couldn't be set up (Mbed TLS error -0x%04x)", (unsigned)-err);
        return err == MBEDTLS_ERR_SSL_ALLOC_FAILED ? KV_TLS_E_MEMORY : KV_TLS_E_HANDSHAKE;
    }
    mbedtls_ssl_conf_min_tls_version(c, MBEDTLS_SSL_VERSION_TLS1_2);
    mbedtls_ssl_conf_max_tls_version(c, MBEDTLS_SSL_VERSION_TLS1_3);
    /* The one rule no program can change: the chain and the name are
     * always checked (there is no kv_tls call to set this). */
    mbedtls_ssl_conf_authmode(c, MBEDTLS_SSL_VERIFY_REQUIRED);
    mbedtls_ssl_conf_ca_chain(c, &shared.roots, NULL);
    mbedtls_ssl_conf_rng(c, mbedtls_psa_get_random, MBEDTLS_PSA_RANDOM_STATE);
    mbedtls_ssl_conf_ciphersuites(c, suites);
    mbedtls_ssl_conf_groups(c, groups);
    /* Renegotiation is not even compiled in (no MBEDTLS_SSL_RENEGOTIATION). */
    shared.ready = true;
    return 0;
}

int kv_tls_prepare(char *why, size_t why_size)
{
    pthread_mutex_lock(&shared.lock);
    int err = prepare_locked(why, why_size);
    pthread_mutex_unlock(&shared.lock);
    return err;
}

/* -------------------------------------------------------- the socket -- */

/* Give the socket's waits `ms` (only when it changes: one system call). */
static int set_socket_timeout(struct kv_tls *t, uint64_t ms)
{
    if (t->socket_timeout_set && ms == t->socket_timeout)
        return 0;
    int err = socket_setopt(t->socket, SOCKET_OPT_RECV_TIMEOUT, ms);
    if (err == 0)
        err = socket_setopt(t->socket, SOCKET_OPT_SEND_TIMEOUT, ms);
    if (err < 0)
        return err;
    t->socket_timeout = ms;
    t->socket_timeout_set = true;
    return 0;
}

/* Before each socket call: how long it may wait. During the handshake,
 * what is left of its deadline; MBEDTLS_ERR_SSL_TIMEOUT when nothing is. */
static int arm(struct kv_tls *t)
{
    uint64_t ms = t->timeout_ms;
    if (t->deadline != 0) {
        uint64_t now = uptime_ms();
        if (now >= t->deadline)
            return MBEDTLS_ERR_SSL_TIMEOUT;
        ms = t->deadline - now;
    }
    int err = set_socket_timeout(t, ms);
    if (err < 0) {
        t->socket_error = err;
        return MBEDTLS_ERR_SSL_INTERNAL_ERROR;
    }
    return 0;
}

static int send_cb(void *context, const unsigned char *data, size_t size)
{
    struct kv_tls *t = context;
    int err = arm(t);
    if (err != 0)
        return err;
    long n = socket_send(t->socket, data, size);
    if (n == -EAGAIN)               /* the wait ran out; -ETIMEDOUT: the link broke */
        return MBEDTLS_ERR_SSL_TIMEOUT;
    if (n < 0) {
        t->socket_error = (int)n;
        return MBEDTLS_ERR_NET_SEND_FAILED;
    }
    return (int)n;      /* Mbed TLS never asks for more than a record: fits an int */
}

static int recv_cb(void *context, unsigned char *buffer, size_t size)
{
    struct kv_tls *t = context;
    int err = arm(t);
    if (err != 0)
        return err;
    long n = socket_recv(t->socket, buffer, size);
    if (n == -EAGAIN)               /* the wait ran out; -ETIMEDOUT: the link broke */
        return MBEDTLS_ERR_SSL_TIMEOUT;
    if (n < 0) {
        t->socket_error = (int)n;
        return MBEDTLS_ERR_NET_RECV_FAILED;
    }
    return (int)n;      /* 0: the end of the stream; Mbed TLS says CONN_EOF */
}

/* ----------------------------------------------------- the handshake -- */

/* What a failed certificate check means, in the order a person needs it:
 * an untrusted chain makes every other complaint moot. */
static int explain_verify(uint32_t flags, const char *host, char *why, size_t why_size)
{
    if (flags & MBEDTLS_X509_BADCERT_NOT_TRUSTED) {
        say(why, why_size, "%s's certificate isn't signed by any authority in %s (the rule: "
            "the chain must lead to a trusted root)", host, KV_TLS_ROOTS_FILE);
        return KV_TLS_E_UNTRUSTED;
    }
    if (flags & MBEDTLS_X509_BADCERT_EXPIRED) {
        char now[16];
        format_date(time(NULL), now, sizeof now);
        say(why, why_size, "%s's certificate (or one above it) expired before today, %s - if "
            "that date is wrong, set the clock with 'date set'", host, now);
        return KV_TLS_E_EXPIRED;
    }
    if (flags & MBEDTLS_X509_BADCERT_FUTURE) {
        char now[16];
        format_date(time(NULL), now, sizeof now);
        say(why, why_size, "%s's certificate (or one above it) isn't valid until after today, "
            "%s - if that date is wrong, set the clock with 'date set'", host, now);
        return KV_TLS_E_NOT_YET;
    }
    if (flags & MBEDTLS_X509_BADCERT_CN_MISMATCH) {
        say(why, why_size, "the certificate the server sent isn't for %s (the rule: it must "
            "name the host asked for)", host);
        return KV_TLS_E_NAME;
    }
    if (flags & (MBEDTLS_X509_BADCERT_BAD_MD | MBEDTLS_X509_BADCERT_BAD_PK |
                 MBEDTLS_X509_BADCERT_BAD_KEY)) {
        say(why, why_size, "%s's certificate uses a weak or unknown signature or key (the "
            "rule: SHA-256 or better, RSA of 2048 bits or more, or a strong curve)", host);
        return KV_TLS_E_CERTIFICATE;
    }
    char info[160];
    int n = mbedtls_x509_crt_verify_info(info, sizeof info, "", flags);
    if (n > 0 && info[n - 1] == '\n')
        info[n - 1] = '\0';
    say(why, why_size, "%s's certificate was refused: %s", host, n > 0 ? info : "unknown");
    return KV_TLS_E_CERTIFICATE;
}

/* An Mbed TLS error during the handshake, in our words. */
static int explain_handshake(struct kv_tls *t, int err, const char *host, char *why,
                             size_t why_size)
{
    switch (err) {
    case MBEDTLS_ERR_X509_CERT_VERIFY_FAILED:
        return explain_verify(mbedtls_ssl_get_verify_result(&t->ssl), host, why, why_size);
    case MBEDTLS_ERR_SSL_TIMEOUT:
        say(why, why_size, "%s didn't finish the TLS handshake in time", host);
        return KV_TLS_E_TIMEOUT;
    case MBEDTLS_ERR_SSL_BAD_PROTOCOL_VERSION:
        say(why, why_size, "%s offers only an old TLS version (the rule: TLS 1.2 or 1.3)", host);
        return KV_TLS_E_VERSION;
    case MBEDTLS_ERR_SSL_FATAL_ALERT_MESSAGE:
        say(why, why_size, "%s refused the connection (a TLS alert): it may allow only old TLS "
            "versions, or none of the ciphers Kovalen accepts", host);
        return KV_TLS_E_ALERT;
    case MBEDTLS_ERR_SSL_CONN_EOF:
        say(why, why_size, "%s closed the connection during the TLS handshake (it may not "
            "speak TLS on this port)", host);
        return KV_TLS_E_HANDSHAKE;
    case MBEDTLS_ERR_SSL_HANDSHAKE_FAILURE:
        say(why, why_size, "%s and Kovalen share no TLS cipher or key exchange (Kovalen allows "
            "only AES-GCM or ChaCha20-Poly1305 with ECDHE)", host);
        return KV_TLS_E_HANDSHAKE;
    case MBEDTLS_ERR_SSL_ALLOC_FAILED:
        say(why, why_size, "out of memory during the TLS handshake");
        return KV_TLS_E_MEMORY;
    case MBEDTLS_ERR_NET_SEND_FAILED:
    case MBEDTLS_ERR_NET_RECV_FAILED:
        say(why, why_size, "the connection to %s broke during the TLS handshake: %s", host,
            dns_error_text(t->socket_error));
        return t->socket_error < 0 ? t->socket_error : KV_TLS_E_HANDSHAKE;
    default:
        if (kv_tls_random_failed()) {
            say(why, why_size, "the system's random generator failed during the handshake");
            return KV_TLS_E_RANDOM;
        }
        char text[96];
        mbedtls_strerror(err, text, sizeof text);
        say(why, why_size, "the TLS handshake with %s failed: %s", host, text);
        return KV_TLS_E_HANDSHAKE;
    }
}

/* A host name we can check a certificate against: 1-253 characters of a
 * DNS name, or an IPv4 address (dns_name_valid allows both). */
static bool host_ok(const char *host)
{
    if (host == NULL)
        return false;
    size_t n = strnlen(host, HOST_NAME_MAX_LEN + 1);
    return n > 0 && n <= HOST_NAME_MAX_LEN && dns_name_valid(host);
}

int kv_tls_start(struct kv_tls **out, int socket, const char *host, uint64_t timeout_ms,
                 char *why, size_t why_size)
{
    *out = NULL;
    say(why, why_size, "%s", "");
    if (!host_ok(host)) {
        handle_close(socket);
        say(why, why_size, "'%s' is not a host name a certificate can be checked against",
            host ? host : "(none)");
        return KV_TLS_E_BAD_NAME;
    }
    int err = check_clock(why, why_size);
    if (err == 0)
        err = kv_tls_prepare(why, why_size);
    if (err < 0) {
        handle_close(socket);
        return err;
    }
    struct kv_tls *t = calloc(1, sizeof *t);
    if (t == NULL) {
        handle_close(socket);
        say(why, why_size, "out of memory");
        return KV_TLS_E_MEMORY;
    }
    t->socket = socket;
    t->timeout_ms = DEFAULT_TIMEOUT_MS;
    t->deadline = deadline_after(timeout_ms ? timeout_ms : DEFAULT_TIMEOUT_MS);
    mbedtls_ssl_init(&t->ssl);
    err = mbedtls_ssl_setup(&t->ssl, &shared.conf);
    if (err == 0)
        err = mbedtls_ssl_set_hostname(&t->ssl, host);  /* SNI and the name check */
    if (err != 0) {
        int result = explain_handshake(t, err, host, why, why_size);
        kv_tls_close(t);
        return result;
    }
    mbedtls_ssl_set_bio(&t->ssl, t, send_cb, recv_cb, NULL);
    kv_tls_random_reset();          /* a failure now is this handshake's */
    while ((err = mbedtls_ssl_handshake(&t->ssl)) != 0) {
        if (err == MBEDTLS_ERR_SSL_WANT_READ || err == MBEDTLS_ERR_SSL_WANT_WRITE)
            continue;
        int result = explain_handshake(t, err, host, why, why_size);
        kv_tls_close(t);
        return result;
    }
    t->deadline = 0;
    t->open = true;
    *out = t;
    return 0;
}

int kv_tls_connect(struct kv_tls **out, const char *host, uint16_t port, uint64_t timeout_ms,
                   char *why, size_t why_size)
{
    *out = NULL;
    say(why, why_size, "%s", "");
    if (!host_ok(host)) {
        say(why, why_size, "'%s' is not a host name", host ? host : "(none)");
        return KV_TLS_E_BAD_NAME;
    }
    /* The clock and the generator before the network: neither is the
     * server's fault, and the person should hear about them first. */
    int err = check_clock(why, why_size);
    if (err == 0)
        err = kv_tls_prepare(why, why_size);
    if (err < 0)
        return err;
    if (timeout_ms == 0)
        timeout_ms = DEFAULT_TIMEOUT_MS;
    uint64_t start = uptime_ms();
    int s = tcp_connect(host, port, timeout_ms);
    if (s < 0) {
        say(why, why_size, "can't connect to %s port %u: %s", host, port, dns_error_text(s));
        return s;
    }
    uint64_t spent = uptime_ms() - start;
    if (spent >= timeout_ms) {
        handle_close(s);
        say(why, why_size, "%s took too long to answer", host);
        return KV_TLS_E_TIMEOUT;
    }
    return kv_tls_start(out, s, host, timeout_ms - spent, why, why_size);
}

/* ------------------------------------------------------ reading, writing -- */

/* Remember the first failure: a connection that failed once is not read
 * or written again (its state can't be trusted). */
static long fail(struct kv_tls *t, long error)
{
    t->failed = (int)error;
    return error;
}

long kv_tls_read(struct kv_tls *t, void *buffer, size_t size)
{
    if (t == NULL || !t->open)
        return KV_TLS_E_HANDSHAKE;
    if (t->failed)
        return t->failed;
    if (size == 0)
        return -EINVAL;             /* 0 means only "closed properly" */
    if (t->peer_closed)
        return 0;
    if (size > INT32_MAX)
        size = INT32_MAX;
    for (;;) {
        int n = mbedtls_ssl_read(&t->ssl, buffer, size);
        if (n > 0)
            return n;
        switch (n) {
        case MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY:         /* the only proper end */
            t->peer_closed = true;
            return 0;
        case 0:
            /* mbedtls_ssl_read returns 0 when the TCP stream ended WITHOUT
             * close_notify (ssl_msg.c turns CONN_EOF into 0): an attacker
             * can do that, so it is a cut, never an end (kv_tls.h). */
        case MBEDTLS_ERR_SSL_CONN_EOF:
            return fail(t, KV_TLS_E_TRUNCATED);
        case MBEDTLS_ERR_SSL_WANT_READ:
        case MBEDTLS_ERR_SSL_WANT_WRITE:
        case MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET:   /* TLS 1.3: not kept */
            continue;
        case MBEDTLS_ERR_SSL_TIMEOUT:
            return KV_TLS_E_TIMEOUT;                    /* may be tried again */
        case MBEDTLS_ERR_NET_RECV_FAILED:
        case MBEDTLS_ERR_NET_SEND_FAILED:
            return fail(t, t->socket_error < 0 ? t->socket_error : KV_TLS_E_PROTOCOL);
        case MBEDTLS_ERR_SSL_ALLOC_FAILED:
            return fail(t, KV_TLS_E_MEMORY);
        default:
            return fail(t, KV_TLS_E_PROTOCOL);
        }
    }
}

long kv_tls_write_all(struct kv_tls *t, const void *data, size_t size)
{
    if (t == NULL || !t->open)
        return KV_TLS_E_HANDSHAKE;
    if (t->failed)
        return t->failed;
    const unsigned char *p = data;
    size_t done = 0;
    while (done < size) {
        size_t piece = size - done > INT32_MAX ? INT32_MAX : size - done;
        int n = mbedtls_ssl_write(&t->ssl, p + done, piece);
        if (n > 0) {
            done += (size_t)n;
            continue;
        }
        switch (n) {
        case MBEDTLS_ERR_SSL_WANT_READ:
        case MBEDTLS_ERR_SSL_WANT_WRITE:
        case MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET:
            continue;
        case MBEDTLS_ERR_SSL_TIMEOUT:
            /* Part may have gone: the stream can't be resumed safely. */
            return fail(t, KV_TLS_E_TIMEOUT);
        case MBEDTLS_ERR_NET_SEND_FAILED:
        case MBEDTLS_ERR_NET_RECV_FAILED:
            return fail(t, t->socket_error < 0 ? t->socket_error : KV_TLS_E_PROTOCOL);
        case MBEDTLS_ERR_SSL_ALLOC_FAILED:
            return fail(t, KV_TLS_E_MEMORY);
        default:
            return fail(t, KV_TLS_E_PROTOCOL);
        }
    }
    return (long)size;
}

void kv_tls_set_timeout(struct kv_tls *t, uint64_t ms)
{
    if (t != NULL && ms > 0)
        t->timeout_ms = ms;
}

/* ------------------------------------------------------------- info -- */

static void dn_text(char *out, size_t size, const mbedtls_x509_name *name)
{
    if (mbedtls_x509_dn_gets(out, size, name) < 0)
        snprintf(out, size, "?");
}

int kv_tls_info(const struct kv_tls *t, struct kv_tls_info *out)
{
    memset(out, 0, sizeof *out);
    if (t == NULL || !t->open)
        return KV_TLS_E_HANDSHAKE;
    snprintf(out->version, sizeof out->version, "%s", mbedtls_ssl_get_version(&t->ssl));
    snprintf(out->cipher, sizeof out->cipher, "%s", mbedtls_ssl_get_ciphersuite(&t->ssl));
    const mbedtls_x509_crt *peer = mbedtls_ssl_get_peer_cert(&t->ssl);
    if (peer != NULL) {
        dn_text(out->subject, sizeof out->subject, &peer->subject);
        dn_text(out->issuer, sizeof out->issuer, &peer->issuer);
        const mbedtls_x509_time *v = &peer->valid_to;
        snprintf(out->valid_until, sizeof out->valid_until, "%04d-%02d-%02d %02d:%02d:%02d",
                 v->year, v->mon, v->day, v->hour, v->min, v->sec);
    }
    return 0;
}

/* ------------------------------------------------------------ closing -- */

void kv_tls_close(struct kv_tls *t)
{
    if (t == NULL)
        return;
    if (t->open && !t->peer_closed && !t->failed) {
        /* Best effort and short: the server may be gone already. */
        t->timeout_ms = CLOSE_TIMEOUT_MS;
        int err;
        do {
            err = mbedtls_ssl_close_notify(&t->ssl);
        } while (err == MBEDTLS_ERR_SSL_WANT_WRITE);
    }
    handle_close(t->socket);
    mbedtls_ssl_free(&t->ssl);              /* wipes the keys */
    mbedtls_platform_zeroize(t, sizeof *t);
    free(t);
}

/* For tests and `fetch -v`: how many roots are trusted (0 before the
 * first connection). */
size_t kv_tls_roots_loaded(void)
{
    pthread_mutex_lock(&shared.lock);
    size_t n = shared.ready ? shared.roots_loaded : 0;
    pthread_mutex_unlock(&shared.lock);
    return n;
}

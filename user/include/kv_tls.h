/*
 * kv_tls.h - encrypted, authenticated connections (TLS 1.3 and 1.2) for
 * Kovalen's programs (PLAN.md G7c, docs/TLS.md).
 *
 *   char why[KV_TLS_WHY_MAX];
 *   struct kv_tls *t;
 *   int err = kv_tls_connect(&t, "example.org", 443, 10000, why, sizeof why);
 *   if (err < 0) { printf("%s\n", why); ... }        // says which rule refused
 *   kv_tls_write_all(t, request, length);
 *   long n = kv_tls_read(t, buffer, sizeof buffer);  // 0: the server closed
 *   kv_tls_close(t);
 *
 * What it promises, and what a program can't change:
 *   - The server's certificate chain must lead to a root in
 *     /res/certs/roots.pem (Mozilla's list, on the hash-checked boot image),
 *     and name the host asked for. There is no switch to skip either check.
 *   - TLS 1.2 or 1.3 only, every key exchange with forward secrecy,
 *     AES-GCM or ChaCha20-Poly1305.
 *   - Its randomness is the kernel's READY generator only: until it is
 *     ready, connecting fails with KV_TLS_E_RANDOM (and says so).
 *   - The certificate dates are checked against the wall clock; an unset
 *     clock, or one before the root list was made, is KV_TLS_E_CLOCK -
 *     "the clock is wrong", never a vague failure.
 *   - A connection cut without TLS's close message is an error
 *     (KV_TLS_E_TRUNCATED), not an end: an attacker can't shorten a
 *     download into looking complete.
 *
 * It is built with musl (the program links libkvtls.a, which holds Mbed
 * TLS; user/musl/mbedtls.mk) and speaks to the network through Kovalen's
 * sockets (sockets.h). Errors are negative: a KV_TLS_E_* below, or -errno
 * from the socket. kv_tls_error_text() gives words for either.
 *
 * Threads: one connection is used by one thread at a time; different
 * connections may be used by different threads at once.
 */
#ifndef USER_KV_TLS_H
#define USER_KV_TLS_H

#include <stddef.h>
#include <stdint.h>

/* The root certificates every connection is checked against. (Only the
 * host's fuzzer, tools/fuzz/tls, builds kv_tls with another path; a
 * program can't change it: it is compiled into libkvtls.a.) */
#ifndef KV_TLS_ROOTS_FILE
#define KV_TLS_ROOTS_FILE  "/res/certs/roots.pem"
#endif
/* Test images only: a second file, with the test servers' own authority
 * (tests/tls/). It is on no image but the test one; like every file under
 * /res it comes only from the hash-checked boot image. */
#ifndef KV_TLS_TEST_ROOTS_FILE
#define KV_TLS_TEST_ROOTS_FILE "/res/certs/test-roots.pem"
#endif

/* Room for a refusal in words: what was refused, and which rule decided. */
#define KV_TLS_WHY_MAX     256

/* Errors of kv_tls itself (the rest are -errno from the network). */
#define KV_TLS_E_BASE          (-0x4000)
#define KV_TLS_E_RANDOM        (KV_TLS_E_BASE - 1)  /* the generator isn't ready yet */
#define KV_TLS_E_CLOCK         (KV_TLS_E_BASE - 2)  /* the date is unknown or wrong */
#define KV_TLS_E_ROOTS         (KV_TLS_E_BASE - 3)  /* no root certificates to trust */
#define KV_TLS_E_UNTRUSTED     (KV_TLS_E_BASE - 4)  /* the chain leads to no trusted root */
#define KV_TLS_E_NAME          (KV_TLS_E_BASE - 5)  /* the certificate is for another name */
#define KV_TLS_E_EXPIRED       (KV_TLS_E_BASE - 6)  /* a certificate's time is over */
#define KV_TLS_E_NOT_YET       (KV_TLS_E_BASE - 7)  /* a certificate isn't valid yet */
#define KV_TLS_E_CERTIFICATE   (KV_TLS_E_BASE - 8)  /* refused for another reason (key, use...) */
#define KV_TLS_E_VERSION       (KV_TLS_E_BASE - 9)  /* the server offers no TLS 1.2 or 1.3 */
#define KV_TLS_E_HANDSHAKE     (KV_TLS_E_BASE - 10) /* the handshake failed otherwise */
#define KV_TLS_E_TRUNCATED     (KV_TLS_E_BASE - 11) /* cut off without TLS's close */
#define KV_TLS_E_PROTOCOL      (KV_TLS_E_BASE - 12) /* a damaged or forged record */
#define KV_TLS_E_TIMEOUT       (KV_TLS_E_BASE - 13) /* the server didn't answer in time */
#define KV_TLS_E_BAD_NAME      (KV_TLS_E_BASE - 14) /* the host name given is not one */
#define KV_TLS_E_MEMORY        (KV_TLS_E_BASE - 15) /* out of memory */
#define KV_TLS_E_ALERT         (KV_TLS_E_BASE - 16) /* the server refused us (an alert) */

/* What a connection is, for a program to show (kv_tls_info). */
struct kv_tls_info {
    char version[16];          /* "TLSv1.3" */
    char cipher[64];           /* "TLS1-3-AES-128-GCM-SHA256" */
    char subject[128];         /* the server's certificate: "CN=example.org" */
    char issuer[128];          /* who signed it */
    char valid_until[24];      /* "2027-03-01 12:00:00" (UTC) */
};

struct kv_tls;

/* Connect to `host` (a name, looked up with DNS) on `port` and finish the
 * handshake, checking the certificate, all within `timeout_ms`. 0 and
 * *out set, or a negative error with the reason in `why` (may be NULL). */
int kv_tls_connect(struct kv_tls **out, const char *host, uint16_t port,
                   uint64_t timeout_ms, char *why, size_t why_size);

/* The same over a TCP socket the program has already connected; `host` is
 * the name the certificate must carry. The socket belongs to the
 * connection from then on (kv_tls_close closes it), also on failure. */
int kv_tls_start(struct kv_tls **out, int socket, const char *host,
                 uint64_t timeout_ms, char *why, size_t why_size);

/* Up to `size` bytes (size > 0, else -EINVAL); 0 only when the server
 * closed properly, with TLS's close message; a negative error otherwise
 * (KV_TLS_E_TRUNCATED for a connection merely cut, KV_TLS_E_TIMEOUT after
 * the read time-out, 30 s unless set - a read may be tried again after a
 * time-out; after any other error the connection gives that error from
 * then on). */
long kv_tls_read(struct kv_tls *t, void *buffer, size_t size);

/* All of `data`, or a negative error. */
long kv_tls_write_all(struct kv_tls *t, const void *data, size_t size);

/* How long a read or write may wait for the server (0 < ms). */
void kv_tls_set_timeout(struct kv_tls *t, uint64_t ms);

/* Fill `out` for the connection. 0, or KV_TLS_E_* if it isn't open. */
int kv_tls_info(const struct kv_tls *t, struct kv_tls_info *out);

/* Say goodbye (TLS's close message, best effort), close the socket and
 * forget every key. NULL is allowed. */
void kv_tls_close(struct kv_tls *t);

/* Words for any error kv_tls returns. */
const char *kv_tls_error_text(int error);

#endif

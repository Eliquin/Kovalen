/*
 * kv_tls_internal.h - what kv_tls.c, kv_tls_random.c and their tests share,
 * but programs don't see (kv_tls.h is the interface).
 */
#ifndef KV_TLS_INTERNAL_H
#define KV_TLS_INTERNAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Seconds since 1970 of the day the root list was made (the DATE in
 * tools/fetch_cacerts.sh; user/musl/mbedtls.mk passes it). A clock before
 * it is wrong. */
#ifndef KV_TLS_ROOTS_EPOCH
#error "KV_TLS_ROOTS_EPOCH must be given by the build (user/musl/mbedtls.mk)"
#endif

/* The randomness hook's record (kv_tls_random.c): reset before a step,
 * asked after one that failed whether the kernel's generator was why. */
void kv_tls_random_reset(void);
bool kv_tls_random_failed(void);

/* The clock rule (kv_tls.c), apart so the tests can give it any date. */
int kv_tls_check_clock(int64_t now, bool known, char *why, size_t why_size);

/* Make the shared state now (it is otherwise made by the first
 * connection): PSA, the roots, the configuration. 0 or KV_TLS_E_*. */
int kv_tls_prepare(char *why, size_t why_size);

/* How many roots are trusted (0 before the first connection). */
size_t kv_tls_roots_loaded(void);

#endif

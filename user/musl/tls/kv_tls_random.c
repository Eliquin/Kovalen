/*
 * kv_tls_random.c - the one source of randomness Mbed TLS gets on Kovalen.
 *
 * The configuration (kovalen_mbedtls_config.h) switches off Mbed TLS's own
 * search for platform entropy and asks for mbedtls_hardware_poll instead.
 * Ours reads getrandom, which musl's Kovalen layer answers from the
 * kernel's READY generator (SOCKET_RANDOM, random_bytes_secure; PLAN.md
 * G4): it never hands out bytes the generator hasn't earned. Before the
 * generator is ready, getrandom waits up to a second and then fails with
 * EAGAIN; we report that as a failed source, Mbed TLS's entropy collector
 * then fails, PSA doesn't start, and kv_tls says "the random generator
 * isn't ready yet" - it fails closed, never with weaker numbers.
 *
 * Mbed TLS seeds its CTR_DRBG from this (and reseeds from it every 10,000
 * requests), so a program's keys come from the kernel's generator through
 * one well-reviewed deterministic generator.
 */
#include <errno.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <sys/random.h>

#include <mbedtls/entropy.h>
#include "kv_tls_internal.h"

static atomic_bool random_failed;

void kv_tls_random_reset(void)
{
    atomic_store(&random_failed, false);
}

bool kv_tls_random_failed(void)
{
    return atomic_load(&random_failed);
}

int mbedtls_hardware_poll(void *data, unsigned char *out, size_t size, size_t *produced)
{
    (void)data;
    size_t done = 0;
    while (done < size) {
        ssize_t n = getrandom(out + done, size - done, 0);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0) {
            atomic_store(&random_failed, true);
            *produced = 0;
            return MBEDTLS_ERR_ENTROPY_SOURCE_FAILED;
        }
        done += (size_t)n;
    }
    *produced = done;
    return 0;
}

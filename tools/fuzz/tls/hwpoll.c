/*
 * hwpoll.c - Mbed TLS's randomness hook for the host's TLS fuzzers: a
 * fixed sequence, so every input replays exactly (a crash file reproduces
 * it). Kovalen's own hook is user/musl/tls/kv_tls_random.c; this one is
 * never built into Kovalen.
 */
#include <stddef.h>
#include <stdint.h>

int mbedtls_hardware_poll(void *data, unsigned char *out, size_t size, size_t *produced);

static uint64_t state = 0x9E3779B97F4A7C15ull;

int mbedtls_hardware_poll(void *data, unsigned char *out, size_t size, size_t *produced)
{
    (void)data;
    for (size_t i = 0; i < size; i++) {
        state ^= state << 13;
        state ^= state >> 7;
        state ^= state << 17;
        out[i] = (unsigned char)state;
    }
    *produced = size;
    return 0;
}

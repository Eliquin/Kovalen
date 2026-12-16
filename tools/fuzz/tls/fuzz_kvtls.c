/*
 * fuzz_kvtls.c - kv_tls itself against a hostile server (host fuzzer,
 * tools/fuzz/tls/fuzz.mk).
 *
 * The input is everything "the server" sends. kv_tls.c is compiled
 * unchanged, with our real Mbed TLS configuration (the suites, groups,
 * VERIFY_REQUIRED and the test authority as its roots), over a fake
 * socket (shim/kovalen.h): reads come from the input in pieces whose
 * sizes the input's first byte chooses, writes are swallowed. The
 * handshake and, if it ever finishes, reads until an error or the end
 * exercise every path from bytes to kv_tls's answers - which must always
 * be one of its own errors with a reason, never a crash, a hang or a leak.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "kovalen.h"
#include "sockets.h"
#include "dns.h"
#include "kv_tls.h"
#include "kv_tls_internal.h"

const char *fuzz_target_name = "kvtls";

static const uint8_t *input;
static size_t input_size, input_at, piece;
static uint64_t clock_ms;

long socket_send(int s, const void *data, size_t size)
{
    (void)s;
    (void)data;
    return (long)size;
}

long socket_recv(int s, void *buffer, size_t size)
{
    (void)s;
    if (input_at >= input_size)
        return 0;                               /* the server closed */
    size_t n = input_size - input_at;
    if (n > size)
        n = size;
    if (n > piece)
        n = piece;
    memcpy(buffer, input + input_at, n);
    input_at += n;
    return (long)n;
}

int socket_setopt(int s, uint32_t option, uint64_t value)
{
    (void)s;
    (void)option;
    (void)value;
    return 0;
}

int handle_close(int h)
{
    (void)h;
    return 0;
}

uint64_t uptime_ms(void)
{
    return clock_ms++;                          /* time passes with each look */
}

int tcp_connect(const char *host, uint16_t port, uint64_t timeout_ms)
{
    (void)host;
    (void)port;
    (void)timeout_ms;
    return -ECONNREFUSED;
}

bool dns_name_valid(const char *name)
{
    if (name == NULL || name[0] == '\0')
        return false;
    for (const char *p = name; *p; p++)
        if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
              (*p >= '0' && *p <= '9') || *p == '.' || *p == '-'))
            return false;
    return true;
}

const char *dns_error_text(int error)
{
    (void)error;
    return "a network error";
}

void kv_tls_random_reset(void)
{
}

bool kv_tls_random_failed(void)
{
    return false;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (size < 1)
        return 0;
    piece = 1 + data[0] * 67u;                  /* 1 to 17,086 bytes a read */
    input = data + 1;
    input_size = size - 1;
    input_at = 0;
    clock_ms = 0;
    char why[KV_TLS_WHY_MAX];
    struct kv_tls *t;
    int err = kv_tls_start(&t, 3, "10.0.2.2", 5000, why, sizeof why);
    if (err == 0) {
        unsigned char buffer[4096];
        while (kv_tls_read(t, buffer, sizeof buffer) > 0)
            ;
        struct kv_tls_info info;
        kv_tls_info(t, &info);
        kv_tls_close(t);
    } else if (err > 0 || why[0] == '\0' || kv_tls_error_text(err)[0] == '\0') {
        abort();                                /* every refusal must say why */
    }
    return 0;
}

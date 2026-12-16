/*
 * shim/kovalen.h - the few Kovalen calls kv_tls.c makes, for the host's
 * TLS fuzzer (tools/fuzz/tls/fuzz_kvtls.c): the socket is the fuzzer's
 * input, the clock a counter. Nothing here is built into Kovalen.
 */
#ifndef FUZZ_TLS_SHIM_KOVALEN_H
#define FUZZ_TLS_SHIM_KOVALEN_H

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define SOCKET_OPT_RECV_TIMEOUT 4u
#define SOCKET_OPT_SEND_TIMEOUT 5u
#define TIMEOUT_FOREVER UINT64_MAX

long socket_send(int s, const void *data, size_t size);
long socket_recv(int s, void *buffer, size_t size);
int socket_setopt(int s, uint32_t option, uint64_t value);
int handle_close(int h);
uint64_t uptime_ms(void);

#endif

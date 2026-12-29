/*
 * seal.c - transferk's seal on its journals (K814). See seal.h for the
 * format and why.
 *
 * HMAC-SHA-256 written out step by step (RFC 2104) because a journal is
 * sealed piece by piece: the inner hash runs on as records are appended,
 * and each seal finishes a copy of it.
 */
#include "transfer/seal.h"
#ifdef TRANSFER_HOST
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#else
#include "kovalen.h"
#endif

#define BLOCK SHA256_BLOCK

static void pad_key(const uint8_t key[SHA256_SIZE], uint8_t with, uint8_t out[BLOCK])
{
    memset(out, with, BLOCK);
    for (size_t i = 0; i < SHA256_SIZE; i++)
        out[i] ^= key[i];
}

void ts_seal_init(struct ts_seal *s, const uint8_t program_key[TS_SEAL_KEY_SIZE], uint64_t id)
{
    /* The job's key: "Kovalen transferk journal 1" 0 and the number. */
    char message[64];
    static const char domain[] = "Kovalen transferk journal 1";
    memcpy(message, domain, sizeof domain);
    int n = snprintf(message + sizeof domain, sizeof message - sizeof domain, "%llu",
                     (unsigned long long)id);
    hmac_sha256(program_key, TS_SEAL_KEY_SIZE, message, sizeof domain + (size_t)n, s->key);
    uint8_t ipad[BLOCK];
    pad_key(s->key, 0x36, ipad);
    sha256_init(&s->inner);
    sha256_update(&s->inner, ipad, sizeof ipad);
    secure_zero(ipad, sizeof ipad);
}

void ts_seal_add(struct ts_seal *s, const void *data, size_t size)
{
    sha256_update(&s->inner, data, size);
}

static void tag_of(const struct ts_seal *s, uint8_t tag[SHA256_SIZE])
{
    struct sha256 inner = s->inner, outer;
    uint8_t digest[SHA256_SIZE], opad[BLOCK];
    sha256_final(&inner, digest);
    pad_key(s->key, 0x5c, opad);
    sha256_init(&outer);
    sha256_update(&outer, opad, sizeof opad);
    sha256_update(&outer, digest, sizeof digest);
    sha256_final(&outer, tag);
    secure_zero(&inner, sizeof inner);
    secure_zero(opad, sizeof opad);
}

void ts_seal_line(const struct ts_seal *s, char out[TS_SEAL_LINE_SIZE])
{
    static const char hex[] = "0123456789abcdef";
    uint8_t tag[SHA256_SIZE];
    tag_of(s, tag);
    size_t n = sizeof TS_SEAL_PREFIX - 1;
    memcpy(out, TS_SEAL_PREFIX, n);
    for (size_t i = 0; i < SHA256_SIZE; i++) {
        out[n++] = hex[tag[i] >> 4];
        out[n++] = hex[tag[i] & 15];
    }
    out[n] = '\n';
}

void ts_seal_wipe(struct ts_seal *s)
{
    secure_zero(s, sizeof *s);
}

int ts_seal_open(const uint8_t program_key[TS_SEAL_KEY_SIZE], uint64_t id, const char *data,
                 size_t size, char **records, size_t *records_size, size_t *sealed_size,
                 struct ts_seal *state)
{
    *records = NULL;
    *records_size = 0;
    *sealed_size = 0;
    char *out = malloc(size > 0 ? size : 1);
    if (out == NULL)
        return -ENOMEM;
    struct ts_seal s;
    ts_seal_init(&s, program_key, id);
    struct ts_seal good = s;            /* the seal at the last good line */
    size_t used = 0, good_used = 0, good_at = 0;
    bool sealed = false;
    const size_t prefix = sizeof TS_SEAL_PREFIX - 1;
    size_t at = 0;
    int err = 0;
    while (at < size) {
        const char *line = data + at;
        const char *nl = memchr(line, '\n', size - at);
        if (nl == NULL)
            break;                      /* a cut last line: after any seal */
        size_t length = (size_t)(nl - line) + 1;
        if (length >= prefix && memcmp(line, TS_SEAL_PREFIX, prefix) == 0) {
            char expect[TS_SEAL_LINE_SIZE];
            ts_seal_line(&s, expect);
            /* Every byte compared, whatever differs first; the length
             * isn't secret. */
            if (length != TS_SEAL_LINE_SIZE || !constant_time_equal(line, expect, length)) {
                err = -EPROTO;
                break;
            }
            sealed = true;
            good = s;
            good_used = used;
            good_at = at + length;
        } else {
            ts_seal_add(&s, line, length);
            memcpy(out + used, line, length);
            used += length;
        }
        at += length;
    }
    if (err == 0 && !sealed)
        err = -EPROTO;
    ts_seal_wipe(&s);
    if (err < 0) {
        ts_seal_wipe(&good);
        free(out);
        return err;
    }
    *records = out;
    *records_size = good_used;
    *sealed_size = good_at;
    if (state != NULL)
        *state = good;
    ts_seal_wipe(&good);
    return 0;
}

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

void ts_seal_init(struct ts_seal *s, const uint8_t program_key[TS_SEAL_KEY_SIZE],
                  const char *scope, uint64_t id)
{
    /* The job's key: HMAC(program key, "Kovalen transferk journal 2" 0
     * SCOPE 0 NUMBER), hashed piece by piece (the scope is a path). */
    static const char domain[] = "Kovalen transferk journal 2";
    char number[24];
    int n = snprintf(number, sizeof number, "%llu", (unsigned long long)id);
    size_t scope_size = strnlen(scope, TS_SCOPE_MAX - 1);
    static const char zero = 0;
    uint8_t pad[BLOCK], digest[SHA256_SIZE];
    struct sha256 h;
    pad_key(program_key, 0x36, pad);            /* (a 32-byte key: no hashing) */
    sha256_init(&h);
    sha256_update(&h, pad, sizeof pad);
    sha256_update(&h, domain, sizeof domain);
    sha256_update(&h, scope, scope_size);
    sha256_update(&h, &zero, 1);
    sha256_update(&h, number, (size_t)n);
    sha256_final(&h, digest);
    pad_key(program_key, 0x5c, pad);
    sha256_init(&h);
    sha256_update(&h, pad, sizeof pad);
    sha256_update(&h, digest, sizeof digest);
    sha256_final(&h, s->key);
    secure_zero(pad, sizeof pad);
    secure_zero(digest, sizeof digest);
    secure_zero(&h, sizeof h);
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

int ts_seal_open(const uint8_t program_key[TS_SEAL_KEY_SIZE], const char *scope, uint64_t id,
                 const char *data, size_t size, char **records, size_t *records_size,
                 size_t *sealed_size, struct ts_seal *state)
{
    *records = NULL;
    *records_size = 0;
    *sealed_size = 0;
    char *out = malloc(size > 0 ? size : 1);
    if (out == NULL)
        return -ENOMEM;
    struct ts_seal s;
    ts_seal_init(&s, program_key, scope, id);
    struct ts_seal good = s;            /* the seal at the last good line */
    size_t used = 0, good_used = 0, good_at = 0;
    bool sealed = false;
    const size_t prefix = sizeof TS_SEAL_PREFIX - 1;
    size_t at = 0;
    int err = 0;
    bool bad = false;                   /* a seal that failed, seen */
    while (at < size) {
        const char *line = data + at;
        const char *nl = memchr(line, '\n', size - at);
        if (nl == NULL)
            break;                      /* a cut last line: after any seal */
        size_t length = (size_t)(nl - line) + 1;
        bool seal_line = length >= prefix && memcmp(line, TS_SEAL_PREFIX, prefix) == 0;
        if (bad) {
            /* After a seal that failed: another seal line means the bad
             * one wasn't the last write - refused; else it was a torn last
             * write, dropped with what follows. */
            if (seal_line) {
                err = -EPROTO;
                break;
            }
        } else if (seal_line) {
            char expect[TS_SEAL_LINE_SIZE];
            ts_seal_line(&s, expect);
            /* Every byte compared, whatever differs first; the length
             * isn't secret. */
            if (length != TS_SEAL_LINE_SIZE || !constant_time_equal(line, expect, length)) {
                bad = true;
                at += length;
                continue;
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

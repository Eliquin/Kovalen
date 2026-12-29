/*
 * transfer_seal_test.c - transferk's seal on its journals (user/transfer/
 * seal.c, K814), with the sanitizers.
 *
 * A journal sealed piece by piece opens and gives back its records; the
 * seal matches a one-shot HMAC-SHA-256 (RFC 2104) of the records; a
 * planted journal (no seal, a seal made with another key, another job's
 * number), a changed byte, an inserted record and a malformed seal line
 * are refused; what follows the last seal (a power cut's leftover, lines
 * someone appended) is dropped and the state given back goes on sealing
 * so the next append opens again.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "transfer/seal.h"

static int failures, checks;

#define CHECK(c) do {                                                         \
        checks++;                                                             \
        if (!(c)) {                                                           \
            failures++;                                                       \
            printf("  FAILED %s:%d: %s\n", __FILE__, __LINE__, #c);           \
        }                                                                     \
    } while (0)

static const uint8_t key_a[TS_SEAL_KEY_SIZE] = { 1, 2, 3, 4, 5 };
static const uint8_t key_b[TS_SEAL_KEY_SIZE] = { 1, 2, 3, 4, 6 };

/* A journal as transferk writes it: each piece then its seal. */
struct text { char data[8192]; size_t size; };

static void piece(struct text *t, struct ts_seal *s, const char *records)
{
    size_t n = strlen(records);
    ts_seal_add(s, records, n);
    memcpy(t->data + t->size, records, n);
    t->size += n;
    ts_seal_line(s, t->data + t->size);
    t->size += TS_SEAL_LINE_SIZE;
}

static const char *const pieces[] = {
    "KTJ 1\njob 1 0 0 7 /home/me/out\nwho 1000 0\nsrc /home/me/a\n",
    "item 4294967295 0 1 5 100 a\nwalked\n",
    "done 0 1\nend 1\n",
};
static const char all_records[] =
    "KTJ 1\njob 1 0 0 7 /home/me/out\nwho 1000 0\nsrc /home/me/a\n"
    "item 4294967295 0 1 5 100 a\nwalked\n"
    "done 0 1\nend 1\n";

static void sealed(struct text *t, const uint8_t *key, uint64_t id)
{
    t->size = 0;
    struct ts_seal s;
    ts_seal_init(&s, key, id);
    for (size_t i = 0; i < 3; i++)
        piece(t, &s, pieces[i]);
    ts_seal_wipe(&s);
}

static int open_it(const struct text *t, const uint8_t *key, uint64_t id, char **records,
                   size_t *size, size_t *sealed_size, struct ts_seal *state)
{
    return ts_seal_open(key, id, t->data, t->size, records, size, sealed_size, state);
}

static void test_round_trip(void)
{
    struct text t;
    sealed(&t, key_a, 7);
    char *r;
    size_t n, upto;
    CHECK(open_it(&t, key_a, 7, &r, &n, &upto, NULL) == 0);
    CHECK(n == sizeof all_records - 1 && memcmp(r, all_records, n) == 0);
    CHECK(upto == t.size);
    free(r);

    /* The seal is HMAC-SHA-256 under the job's key of the records so far. */
    uint8_t job_key[SHA256_SIZE], tag[SHA256_SIZE];
    char message[64];
    static const char domain[] = "Kovalen transferk journal 1";
    memcpy(message, domain, sizeof domain);
    memcpy(message + sizeof domain, "7", 1);
    hmac_sha256(key_a, sizeof key_a, message, sizeof domain + 1, job_key);
    hmac_sha256(job_key, sizeof job_key, all_records, sizeof all_records - 1, tag);
    char hex[2 * SHA256_SIZE + 1];
    for (size_t i = 0; i < SHA256_SIZE; i++)
        snprintf(hex + 2 * i, 3, "%02x", tag[i]);
    CHECK(memcmp(t.data + t.size - TS_SEAL_LINE_SIZE, "seal ", 5) == 0);
    CHECK(memcmp(t.data + t.size - TS_SEAL_LINE_SIZE + 5, hex, 64) == 0);
}

static void test_planted(void)
{
    char *r;
    size_t n, upto;
    struct text t;
    /* No seal at all: what a planted journal (or one from before K814) is. */
    struct text plain = { .size = sizeof all_records - 1 };
    memcpy(plain.data, all_records, plain.size);
    CHECK(open_it(&plain, key_a, 7, &r, &n, &upto, NULL) == -EPROTO);
    struct text empty = { .size = 0 };
    CHECK(open_it(&empty, key_a, 7, &r, &n, &upto, NULL) == -EPROTO);
    /* Sealed with another key, or for another job. */
    sealed(&t, key_b, 7);
    CHECK(open_it(&t, key_a, 7, &r, &n, &upto, NULL) == -EPROTO);
    sealed(&t, key_a, 8);
    CHECK(open_it(&t, key_a, 7, &r, &n, &upto, NULL) == -EPROTO);
    /* One byte changed anywhere in the records: "who 1000 0" -> "who 1000 9". */
    sealed(&t, key_a, 7);
    char *who = strstr(t.data, "who 1000 0");
    who[9] = '9';
    CHECK(open_it(&t, key_a, 7, &r, &n, &upto, NULL) == -EPROTO);
    /* A record put in before a seal. */
    sealed(&t, key_a, 7);
    struct text in = { 0 };
    size_t cut = strlen(pieces[0]);
    memcpy(in.data, t.data, cut);
    static const char extra[] = "src /home/me/b\n";
    memcpy(in.data + cut, extra, sizeof extra - 1);
    memcpy(in.data + cut + sizeof extra - 1, t.data + cut, t.size - cut);
    in.size = t.size + sizeof extra - 1;
    CHECK(open_it(&in, key_a, 7, &r, &n, &upto, NULL) == -EPROTO);
    /* A seal line in upper case, or one digit short. */
    sealed(&t, key_a, 7);
    size_t last = t.size - TS_SEAL_LINE_SIZE;
    for (size_t i = last + 5; i < t.size - 1; i++)
        if (t.data[i] >= 'a' && t.data[i] <= 'f') {
            t.data[i] = (char)(t.data[i] - 'a' + 'A');
            break;
        }
    CHECK(open_it(&t, key_a, 7, &r, &n, &upto, NULL) == -EPROTO);
    sealed(&t, key_a, 7);
    memmove(t.data + t.size - 2, t.data + t.size - 1, 1);
    t.size--;
    CHECK(open_it(&t, key_a, 7, &r, &n, &upto, NULL) == -EPROTO);
}

static void test_tail(void)
{
    char *r;
    size_t n, upto;
    struct text t;
    sealed(&t, key_a, 7);
    size_t whole = t.size;
    /* Lines appended without a seal, and a cut line: dropped. */
    static const char added[] = "src /etc\nend 2\nitem 1 2";
    memcpy(t.data + t.size, added, sizeof added - 1);
    t.size += sizeof added - 1;
    struct ts_seal state;
    CHECK(open_it(&t, key_a, 7, &r, &n, &upto, &state) == 0);
    CHECK(n == sizeof all_records - 1 && memcmp(r, all_records, n) == 0);
    CHECK(upto == whole);
    free(r);
    /* The writer cuts the file at `upto` and goes on from `state`. */
    t.size = upto;
    piece(&t, &state, "undone 9\n");
    ts_seal_wipe(&state);
    CHECK(open_it(&t, key_a, 7, &r, &n, &upto, NULL) == 0);
    CHECK(n == sizeof all_records - 1 + 9 && memcmp(r + n - 9, "undone 9\n", 9) == 0);
    free(r);
    /* A power cut in the middle of the last piece: the piece is gone, the
     * two before it stay. */
    sealed(&t, key_a, 7);
    t.size -= 20;
    CHECK(open_it(&t, key_a, 7, &r, &n, &upto, NULL) == 0);
    CHECK(n == strlen(pieces[0]) + strlen(pieces[1]));
    free(r);
}

int main(void)
{
    test_round_trip();
    test_planted();
    test_tail();
    if (failures != 0) {
        printf("transfer journal seal: %d of %d checks FAILED\n", failures, checks);
        return 1;
    }
    printf("transfer journal seal: %d checks passed\n", checks);
    return 0;
}

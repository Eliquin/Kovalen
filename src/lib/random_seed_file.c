/*
 * random_seed_file.c - the saved random seed's files as bytes. See
 * random_seed_file.h for the layout and the rules.
 *
 * Every number is written and read byte by byte (little-endian), never
 * through a cast of the buffer: the reader gets bytes from a disk, of any
 * alignment and any content, and the fuzzer feeds it exactly that.
 */
#include "lib/random_seed_file.h"
#include "lib/blake2b.h"
#include "lib/string.h"

static const char seed_magic[8]   = { 'K', 'V', 'R', 'S', 'E', 'E', 'D', 0 };
static const char ledger_magic[8] = { 'K', 'V', 'R', 'S', 'U', 'S', 'E', 'D' };
static const char seed_domain[]   = "Kovalen random seed v1";
static const char ledger_domain[] = "Kovalen random seed ledger v1";

#define SEED_CHECKED    (RANDOM_SEED_FILE_SIZE - RANDOM_SEED_CHECK)     /* 144 */
#define LEDGER_CHECKED  (RANDOM_SEED_LEDGER_SIZE - RANDOM_SEED_CHECK)   /* 24  */

_Static_assert(SEED_CHECKED == 80 + RANDOM_SEED_BYTES, "the seed file's layout");
_Static_assert(LEDGER_CHECKED == 24, "the ledger's layout");

static void put32(uint8_t *p, uint32_t v)
{
    for (int i = 0; i < 4; i++)
        p[i] = (uint8_t)(v >> (8 * i));
}

static void put64(uint8_t *p, uint64_t v)
{
    for (int i = 0; i < 8; i++)
        p[i] = (uint8_t)(v >> (8 * i));
}

static uint32_t get32(const uint8_t *p)
{
    uint32_t v = 0;
    for (int i = 3; i >= 0; i--)
        v = v << 8 | p[i];
    return v;
}

static uint64_t get64(const uint8_t *p)
{
    uint64_t v = 0;
    for (int i = 7; i >= 0; i--)
        v = v << 8 | p[i];
    return v;
}

/* BLAKE2b-512 of `domain` (with its 0 byte) and data[0..size), cut. */
static void check_of(const char *domain, size_t domain_size, const uint8_t *data, size_t size,
                     uint8_t out[RANDOM_SEED_CHECK])
{
    struct blake2b h;
    uint8_t digest[BLAKE2B_SIZE];
    blake2b_init(&h);
    blake2b_update(&h, domain, domain_size);
    blake2b_update(&h, data, size);
    blake2b_final(&h, digest);
    memcpy(out, digest, RANDOM_SEED_CHECK);
}

/* Compare without an early exit (the check is no secret, but there is no
 * reason to leak where two hashes differ either). */
static bool same(const uint8_t *a, const uint8_t *b, size_t n)
{
    uint8_t d = 0;
    for (size_t i = 0; i < n; i++)
        d |= (uint8_t)(a[i] ^ b[i]);
    return d == 0;
}

void random_seed_encode(const struct random_seed_record *r, uint8_t out[RANDOM_SEED_FILE_SIZE])
{
    memcpy(out, seed_magic, sizeof seed_magic);
    put32(out + 8, RANDOM_SEED_VERSION);
    put32(out + 12, r->origin);
    put32(out + 16, r->flags);
    put32(out + 20, 0);
    put64(out + 24, r->generation);
    memcpy(out + 32, r->machine, RANDOM_SEED_MACHINE);
    memcpy(out + 64, r->nonce, RANDOM_SEED_NONCE);
    memcpy(out + 80, r->seed, RANDOM_SEED_BYTES);
    check_of(seed_domain, sizeof seed_domain, out, SEED_CHECKED, out + SEED_CHECKED);
}

enum random_seed_parse random_seed_parse(const void *data, size_t size,
                                         struct random_seed_record *out)
{
    const uint8_t *p = data;
    if (p == NULL || size != RANDOM_SEED_FILE_SIZE)
        return RANDOM_SEED_BAD_SIZE;
    if (memcmp(p, seed_magic, sizeof seed_magic) != 0)
        return RANDOM_SEED_BAD_MAGIC;
    if (get32(p + 8) != RANDOM_SEED_VERSION)
        return RANDOM_SEED_BAD_VERSION;
    uint8_t check[RANDOM_SEED_CHECK];
    check_of(seed_domain, sizeof seed_domain, p, SEED_CHECKED, check);
    if (!same(check, p + SEED_CHECKED, RANDOM_SEED_CHECK))
        return RANDOM_SEED_BAD_CHECK;
    /* Whole: now its fields. A writer of this version never makes these,
     * so a file with them is not one of ours, whatever its check says. */
    uint32_t origin = get32(p + 12), flags = get32(p + 16);
    uint64_t generation = get64(p + 24);
    if (origin < RANDOM_SEED_ORIGIN_BOOT || origin > RANDOM_SEED_ORIGIN_SHUTDOWN ||
        (flags & ~RANDOM_SEED_FLAGS) != 0 || get32(p + 20) != 0 || generation == 0)
        return RANDOM_SEED_BAD_FIELD;
    out->origin = origin;
    out->flags = flags;
    out->generation = generation;
    memcpy(out->machine, p + 32, RANDOM_SEED_MACHINE);
    memcpy(out->nonce, p + 64, RANDOM_SEED_NONCE);
    memcpy(out->seed, p + 80, RANDOM_SEED_BYTES);
    return RANDOM_SEED_PARSED;
}

void random_seed_ledger_encode(const struct random_seed_ledger *l,
                               uint8_t out[RANDOM_SEED_LEDGER_SIZE])
{
    memcpy(out, ledger_magic, sizeof ledger_magic);
    put32(out + 8, RANDOM_SEED_VERSION);
    put32(out + 12, 0);
    put64(out + 16, l->consumed);
    check_of(ledger_domain, sizeof ledger_domain, out, LEDGER_CHECKED, out + LEDGER_CHECKED);
}

enum random_seed_parse random_seed_ledger_parse(const void *data, size_t size,
                                                struct random_seed_ledger *out)
{
    const uint8_t *p = data;
    if (p == NULL || size != RANDOM_SEED_LEDGER_SIZE)
        return RANDOM_SEED_BAD_SIZE;
    if (memcmp(p, ledger_magic, sizeof ledger_magic) != 0)
        return RANDOM_SEED_BAD_MAGIC;
    if (get32(p + 8) != RANDOM_SEED_VERSION)
        return RANDOM_SEED_BAD_VERSION;
    uint8_t check[RANDOM_SEED_CHECK];
    check_of(ledger_domain, sizeof ledger_domain, p, LEDGER_CHECKED, check);
    if (!same(check, p + LEDGER_CHECKED, RANDOM_SEED_CHECK))
        return RANDOM_SEED_BAD_CHECK;
    if (get32(p + 12) != 0)
        return RANDOM_SEED_BAD_FIELD;
    out->consumed = get64(p + 16);
    return RANDOM_SEED_PARSED;
}

enum random_seed_verdict random_seed_judge(const struct random_seed_record *r,
                                           const struct random_seed_ledger *ledger,
                                           const uint8_t machine[RANDOM_SEED_MACHINE])
{
    /* Seen before first: a replayed file is the case that matters most
     * (its bytes may be known to whoever kept the copy). */
    if (ledger == NULL || r->generation <= ledger->consumed)
        return RANDOM_SEED_SEEN_BEFORE;
    if (!same(r->machine, machine, RANDOM_SEED_MACHINE))
        return RANDOM_SEED_OTHER_MACHINE;
    if (r->origin == RANDOM_SEED_ORIGIN_BOOT || !(r->flags & RANDOM_SEED_FLAG_READY))
        return RANDOM_SEED_NOT_CLEAN;
    return RANDOM_SEED_COUNT;
}

const char *random_seed_parse_name(enum random_seed_parse p)
{
    switch (p) {
    case RANDOM_SEED_PARSED:      return "whole";
    case RANDOM_SEED_BAD_SIZE:    return "the wrong size";
    case RANDOM_SEED_BAD_MAGIC:   return "not a seed file";
    case RANDOM_SEED_BAD_VERSION: return "an unknown version";
    case RANDOM_SEED_BAD_CHECK:   return "damaged (its check does not match)";
    case RANDOM_SEED_BAD_FIELD:   return "a field out of range";
    }
    return "?";
}

const char *random_seed_verdict_name(enum random_seed_verdict v)
{
    switch (v) {
    case RANDOM_SEED_COUNT:         return "fresh: counted";
    case RANDOM_SEED_NOT_CLEAN:     return "not from a clean shutdown or the periodic save";
    case RANDOM_SEED_OTHER_MACHINE: return "written on another computer";
    case RANDOM_SEED_SEEN_BEFORE:   return "read before (or its ledger is missing)";
    }
    return "?";
}

/*
 * random_seed_file.h - the saved random seed's two files, as bytes: how
 * they are written and how they are read back (security/random_seed.c
 * keeps them; lib/random.h mixes the seed in).
 *
 * WHY A SAVED SEED
 * A machine without a processor source Kovalen counts (no RDSEED/RDRAND,
 * or random.trust_cpu=off) starts with a generator that is not READY
 * until the person's input or the boot's timing jitter has earned 256
 * bits. A seed saved from the generator at the last shutdown, read at the
 * next start, makes it ready at once - IF it is known to be fresh. A seed
 * read twice (a copied stick, an old file put back, a boot that could not
 * replace it) is as good as public, so the rules below decide whether it
 * is COUNTED toward READY or only MIXED IN (more input never hurts).
 *
 * THE SEED FILE ("random-seed" in the security store), 176 bytes, all
 * numbers little-endian:
 *     0  magic       "KVRSEED" and a 0 byte
 *     8  version     1
 *    12  origin      RANDOM_SEED_ORIGIN_*: who wrote it
 *    16  flags       RANDOM_SEED_FLAG_*
 *    20  reserved    0
 *    24  generation  1, 2, 3 ... per volume: one more than any read or
 *                    written before on it
 *    32  machine     32 bytes: a hash of the machine's identity (SMBIOS
 *                    system and board serials, UUID, maker, product), so
 *                    a stick carried to another computer, or a disk image
 *                    copied to one, is mixed in there but not counted
 *    64  nonce       16 bytes, new for every file
 *    80  seed        64 bytes from the generator
 *   144  check       32 bytes: BLAKE2b-512 of "Kovalen random seed v1" and
 *                    bytes 0..143, cut to 32 - a torn or damaged file is
 *                    refused, never half used (it is not a signature:
 *                    someone who can write the disk can write anything)
 *
 * THE LEDGER ("random-seed.used"), 56 bytes:
 *     0  magic       "KVRSUSED" (no 0 byte)
 *     8  version     1
 *    12  reserved    0
 *    16  consumed    the highest generation read on this volume (0: none
 *                    yet - the ledger is written before the first seed)
 *    24  check       32 bytes, as above over bytes 0..23 (with "Kovalen
 *                    random seed ledger v1")
 *
 * WHEN A SEED COUNTS (random_seed_judge): its file is whole; it was
 * written by a clean shutdown or the periodic save, with the generator
 * READY; on this machine; with a generation above the ledger's (so a file
 * read before, put back, is refused) - and the boot replaced both files
 * before the seed was used (security/random_seed.c checks that part).
 *
 * Pure code: no kernel calls, no allocation; the host tests and the
 * fuzzer (tools/fuzz/boot, target "seed") run it as it is.
 */
#ifndef LIB_RANDOM_SEED_FILE_H
#define LIB_RANDOM_SEED_FILE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define RANDOM_SEED_FILE_NAME    "random-seed"
#define RANDOM_SEED_LEDGER_NAME  "random-seed.used"
#define RANDOM_SEED_FILE_SIZE    176u
#define RANDOM_SEED_LEDGER_SIZE  56u
#define RANDOM_SEED_VERSION      1u
#define RANDOM_SEED_BYTES        64u
#define RANDOM_SEED_MACHINE      32u
#define RANDOM_SEED_NONCE        16u
#define RANDOM_SEED_CHECK        32u

/* Who wrote the seed file. */
#define RANDOM_SEED_ORIGIN_BOOT      1u     /* the start's replacement     */
#define RANDOM_SEED_ORIGIN_PERIODIC  2u     /* the save every 30 minutes   */
#define RANDOM_SEED_ORIGIN_SHUTDOWN  3u     /* a clean shutdown or restart */

/* RANDOM_SEED_FLAG_*: the generator was READY when the seed was taken. */
#define RANDOM_SEED_FLAG_READY       (1u << 0)
#define RANDOM_SEED_FLAGS            RANDOM_SEED_FLAG_READY

struct random_seed_record {
    uint32_t origin;
    uint32_t flags;
    uint64_t generation;
    uint8_t  machine[RANDOM_SEED_MACHINE];
    uint8_t  nonce[RANDOM_SEED_NONCE];
    uint8_t  seed[RANDOM_SEED_BYTES];
};

struct random_seed_ledger {
    uint64_t consumed;
};

/* Why a file was refused (RANDOM_SEED_PARSED: it was not). */
enum random_seed_parse {
    RANDOM_SEED_PARSED = 0,
    RANDOM_SEED_BAD_SIZE,           /* not exactly the file's size       */
    RANDOM_SEED_BAD_MAGIC,
    RANDOM_SEED_BAD_VERSION,        /* a version this build doesn't know */
    RANDOM_SEED_BAD_CHECK,          /* damaged or torn                   */
    RANDOM_SEED_BAD_FIELD,          /* an origin, flag or reserved field
                                     * out of range; generation 0        */
};

/* The file's bytes for `r` (exactly RANDOM_SEED_FILE_SIZE). */
void random_seed_encode(const struct random_seed_record *r, uint8_t out[RANDOM_SEED_FILE_SIZE]);
/* Read `size` bytes of a seed file into *out (untouched on a refusal). */
enum random_seed_parse random_seed_parse(const void *data, size_t size,
                                         struct random_seed_record *out);

void random_seed_ledger_encode(const struct random_seed_ledger *l,
                               uint8_t out[RANDOM_SEED_LEDGER_SIZE]);
enum random_seed_parse random_seed_ledger_parse(const void *data, size_t size,
                                                struct random_seed_ledger *out);

/* The verdict on a seed that parsed (RANDOM_SEED_COUNT: count it). */
enum random_seed_verdict {
    RANDOM_SEED_COUNT = 0,
    RANDOM_SEED_NOT_CLEAN,          /* written at a start, or before READY:
                                     * the last start ended without a save */
    RANDOM_SEED_OTHER_MACHINE,      /* written on another computer        */
    RANDOM_SEED_SEEN_BEFORE,        /* not newer than the ledger, or no
                                     * ledger to say it is new            */
};
/* `ledger` NULL: none (missing or refused). `machine`: this machine's. */
enum random_seed_verdict random_seed_judge(const struct random_seed_record *r,
                                           const struct random_seed_ledger *ledger,
                                           const uint8_t machine[RANDOM_SEED_MACHINE]);

/* A few words for each, for the log and the `random` command. */
const char *random_seed_parse_name(enum random_seed_parse p);
const char *random_seed_verdict_name(enum random_seed_verdict v);

#endif

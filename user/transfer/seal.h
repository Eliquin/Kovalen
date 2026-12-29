/*
 * seal.h - transferk's seal on its journals (K814; docs/TRANSFERS.md
 * section 12, "Sealed journals").
 *
 * WHY. Journals live in the person's settings folder (/config/transfers),
 * which every program of the person - and an agent with a write grant
 * there - can write. A journal is an order: transferk resumes it with the
 * person's full rights. So transferk takes as its own only a journal it
 * sealed itself, with a key nobody else can have: its program key from
 * the kernel (PROCESS_PROGRAM_KEY: only /bin/transferk of this account,
 * never an agent's program). A planted or changed journal is refused.
 * The same program also runs for tests, on a folder of the test's own
 * (`--test-port --config DIR`, `--selftest`): so the key covers the
 * folder too, and whether it is the real one (the scope, below) - a
 * journal a test instance sealed, copied into /config/transfers, doesn't
 * open there.
 *
 * THE SEAL. Every write to a journal ends with one line
 *     seal HEX                64 lowercase hex digits
 * HEX is HMAC-SHA-256, under the job's key, of every byte of the journal
 * before it that is not itself a seal line (so the seal lines say nothing
 * but "all of it up to here"). The job's key is HMAC-SHA-256(program key,
 * "Kovalen transferk journal 2" 0 SCOPE 0 JOB-NUMBER-IN-DECIMAL), SCOPE
 * being "real:" or "test:" and the journal folder's clean absolute path:
 * a journal copied under another job's number, or from another folder,
 * doesn't open.
 *
 * READING ONE (ts_seal_open): the lines are read in order; a seal line
 * must be exactly the form above AND match. What comes after the last
 * matching seal - a write a power cut cut short, or lines someone added
 * - is dropped, as if never written: the engine's own rule for anything
 * not synced. That includes a last seal that doesn't match or is
 * malformed when no seal line follows it: a write torn by a power cut can
 * leave its seal line whole and the records before it wrong (a FAT or
 * exFAT volume writes blocks in any order), so the journal goes back to
 * its seal before - no worse than K900's roll back. A bad seal with
 * another seal line after it refuses the whole journal (-EPROTO), and so
 * does a journal with no good seal at all. What is handed on is the
 * records alone (no seal lines): tj_replay reads it as before.
 *
 * WHAT IT DOESN'T STOP (K900): whoever can write the folder can still
 * delete a journal, or put back an older one transferk itself sealed (a
 * roll back to an earlier point, as a power cut would leave it), or put
 * back a whole sealed journal of a job forgotten since, under its own
 * number if that number is free. Making a new job, or changing one, is
 * what the seal closes.
 *
 * Pure C: the host test (tests/host/transfer_seal_test.c) and the fuzzer
 * (tools/fuzz/transfer/fuzz_seal.c) build it as it is.
 */
#ifndef TRANSFER_SEAL_H
#define TRANSFER_SEAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "lib/sha256.h"

#define TS_SEAL_KEY_SIZE   32
#define TS_SEAL_PREFIX     "seal "
/* "seal " + 64 hex digits + '\n' */
#define TS_SEAL_LINE_SIZE  (sizeof TS_SEAL_PREFIX - 1 + 2 * SHA256_SIZE + 1)
/* A scope's longest text, with its 0 ("test:" and a path). */
#define TS_SCOPE_MAX       4200

/* The running seal of one journal: the job's key and the inner hash of
 * everything so far. */
struct ts_seal {
    uint8_t key[SHA256_SIZE];           /* the job's key (wiped by ts_seal_wipe) */
    struct sha256 inner;
};

/* A new seal for job `id` of journal folder `scope` (see above; at most
 * TS_SCOPE_MAX with its 0 - longer is cut, never read past), nothing
 * added yet. */
void ts_seal_init(struct ts_seal *s, const uint8_t program_key[TS_SEAL_KEY_SIZE],
                  const char *scope, uint64_t id);
/* Records written (never seal lines). */
void ts_seal_add(struct ts_seal *s, const void *data, size_t size);
/* The seal line for everything added so far (not '\0'-ended). */
void ts_seal_line(const struct ts_seal *s, char out[TS_SEAL_LINE_SIZE]);
void ts_seal_wipe(struct ts_seal *s);

/* Read a sealed journal (hostile bytes). 0: *records (malloc'd, the caller
 * frees; never NULL) holds the records up to the last good seal,
 * *sealed_size how many bytes of `data` that covers (the rest is dropped:
 * a writer appending again must cut the file there first), and `state`
 * (if not NULL) the seal as it stands there, to go on appending.
 * -EPROTO: a seal line that is malformed or doesn't match, or no seal at
 * all; -ENOMEM. */
int  ts_seal_open(const uint8_t program_key[TS_SEAL_KEY_SIZE], const char *scope, uint64_t id,
                  const char *data, size_t size, char **records, size_t *records_size,
                  size_t *sealed_size, struct ts_seal *state);

#endif

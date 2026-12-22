/*
 * random_seed.h - the random generator's saved seed, kept on the system
 * volume across restarts (lib/random_seed_file.h has the files' bytes and
 * the rules; lib/random.h mixes the seed in).
 *
 * WHERE: two small files in the security store (security.h: the folder
 * Kovalen/System on the system volume, which only the security service
 * and the kernel itself may change - not even root's programs; root and
 * securityk may read it): "random-seed" and its ledger "random-seed.used".
 * The kernel writes them itself (security_store_write_kernel: the whole
 * file to NAME.new, synced, then put in NAME's place in one step -
 * docs/SAFE_SAVING.md), so a power cut leaves the old file or the new one.
 *
 * WHEN
 *   the store attaches (homes.c: the system volume is there, at the start
 *     or when the encrypted homes open): the seed is read, BOTH files are
 *     replaced - the ledger saying this generation was read, then a new
 *     seed (origin "boot", never counted) - and only then is the old seed
 *     mixed in (hashed under its own name, never as it is). So no key is
 *     ever made from a seed still on the disk to be read again.
 *   every RANDOM_SEED_SAVE_MS (30 minutes) while the generator is READY,
 *     and at a clean shutdown or restart (storage_shutdown): a fresh seed
 *     from the generator (origin "periodic" / "shutdown").
 *
 * NEVER WRITTEN: a read-only system volume, and so never a disk the gates
 * keep read-only (nvme=rw, usbdisk=rw, sata=rw: such a disk is mounted
 * read-only, and the system volume is only ever a writable one -
 * homes.c's find_disk). Then there is simply no seed; that is logged once.
 * Nothing is read either: a seed that can't be replaced can't be trusted.
 *
 * COUNTED toward READY (256 bits) only by lib/random_seed_file.h's rules
 * AND only if both files were replaced before it was used; otherwise it
 * is mixed in (more input never hurts) and HWINFO_RANDOM says why not.
 * A damaged file is refused and replaced, never half used. One the
 * volume won't read (a disk error, too big) is kept aside as
 * NAME.damaged-N (security_store_set_aside, never written over) and a
 * fresh one written (K476); an error that may pass (no memory) leaves it
 * where it is, and there is no seed this start.
 *
 * Normal starts only (random_seed_start, as the log keeper): the test
 * kernel's disks come and go under the tests, which call the parts below
 * on a store of their own.
 */
#ifndef SECURITY_RANDOM_SEED_H
#define SECURITY_RANDOM_SEED_H

#include <stdbool.h>
#include <stdint.h>
#include "abi/hwinfo.h"

#define RANDOM_SEED_SAVE_MS (30ull * 60 * 1000)

/* kernel.c, normal starts: the keeper's thread (loads at the next attach,
 * or at once if the store is there already; saves every 30 minutes). */
void random_seed_start(void);
/* homes.c, right after security_store_attach: a system volume is there. */
void random_seed_store_attached(void);
/* storage_shutdown, before the volumes are written out: the last save. */
void random_seed_shutdown(void);

/* HWINFO_RANDOM's seed fields (seed_state, seed_saves, seed_saved_ms,
 * seed_error, and the SEED_* flags). */
void random_seed_report(struct hwinfo_random *out);

/* ---- the parts, for the keeper and the tests -------------------------- */

/* Read the attached store's seed, replace it, mix it in (the whole of
 * "when the store attaches", above), now, in this thread. Returns the
 * HWINFO_RANDOM_SEED_* state it came to. */
uint32_t random_seed_load_now(void);
/* Save a fresh seed to the attached store (RANDOM_SEED_ORIGIN_PERIODIC or
 * _SHUTDOWN). 0, or the error (-ENOENT: no store; -EROFS: read-only;
 * -ESRCH: this volume's seed was never loaded in this start - its
 * generation is not known, and the unread seed must not be lost). */
int random_seed_save_now(uint32_t origin);
/* This machine's identity hash (random_seed_file.h, "machine"). */
void random_seed_machine(uint8_t out[32]);
/* For the tests: forget what was loaded and saved (the next load reads
 * as at a new start), and make the machine's identity `machine` (NULL:
 * the real one again). */
void random_seed_test_reset(const uint8_t *machine);

#endif

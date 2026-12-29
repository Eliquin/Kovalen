/*
 * program_key.h - a secret key for each program of the boot image, per
 * account, that only that program can get (K814; abi/process.h,
 * PROCESS_PROGRAM_KEY).
 *
 * WHY. A service that runs as the person (transferk) keeps files in the
 * person's own folders, which every program of the person - and an agent
 * with a write grant there - can change. It can't keep them anywhere the
 * others can't write, so it seals them instead: a MAC with a key the
 * others can't have. This is that key. A program of the person may still
 * delete or roll back such a file, but it can't make one the service
 * would take as its own (docs/TRANSFERS.md section 12, "Journals").
 *
 * THE KEY of (account, program) is HMAC-SHA-256(master, "Kovalen program
 * key 1" 0 uid path 0) - so another account's copy of the same program,
 * or another program of the same account, gets another key. It is handed
 * only to a program loaded from /bin (the read-only boot image, so the
 * path is the program: nobody can put their code at /bin/transferk) and
 * never to an agent's program (an agent acts for the person with less
 * than the person's rights: it is exactly whom the seal keeps out). Root
 * could read the master from the store; root is above the person anyway.
 * No program can read another's memory (Kovalen has no debugger call),
 * so the key stays with the program it was given to.
 *
 * THE MASTER: 32 random bytes, kept in the security store as
 * PROGRAM_KEY_FILE (only the kernel and securityk write the store; the
 * person can't even read it, store.c). Read when first needed on each
 * store volume. With no store (homes in RAM, gone at shutdown with what
 * was sealed) or a read-only one, a master made for this boot is used.
 * When a store comes that has none (Keep files set up during a session,
 * K822), this boot's master is saved there, so what was sealed before it
 * still opens afterwards. A store file that is damaged is kept aside
 * (security_store_set_aside, never written over) and a new one written:
 * what was sealed with the old one is refused from then on - closed, not
 * open.
 */
#ifndef SECURITY_PROGRAM_KEY_H
#define SECURITY_PROGRAM_KEY_H

#include <stdbool.h>
#include <stdint.h>

#define PROGRAM_KEY_SIZE   32
#define PROGRAM_KEY_FILE   "program-key"         /* in the store folder */
/* The file: this line, the master as 64 lowercase hex digits and '\n'. */
#define PROGRAM_KEY_MAGIC  "kovalen-program-key 1\n"
#define PROGRAM_KEY_FILE_SIZE (sizeof PROGRAM_KEY_MAGIC - 1 + 2 * PROGRAM_KEY_SIZE + 1)

/* The key of `path` for account `uid`, if the program may have it: 0, or
 * -EACCES (an agent's program), -EPERM (not a program of the boot image),
 * -EAGAIN (the random generator isn't ready yet for a first master, or
 * the store can't be read just now: try again), -ENOMEM. */
int  program_key_for(uint32_t uid, uint32_t agent, bool system_program, const char *path,
                     uint8_t out[PROGRAM_KEY_SIZE]);

/* For tests: forget the loaded master (read again at the next call). With
 * `saved_boot` not NULL, this boot's own master is handed out there and
 * forgotten too, as at a new boot; program_key_test_restore_boot puts it
 * back (so a test never changes the keys of programs running meanwhile). */
void program_key_test_reset(uint8_t saved_boot[PROGRAM_KEY_SIZE], bool *had_boot);
void program_key_test_restore_boot(const uint8_t saved_boot[PROGRAM_KEY_SIZE], bool had_boot);

#endif

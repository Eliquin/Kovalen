/*
 * crypt.h - encrypted volumes: a partition whose sectors are AES-256-XTS
 * encrypted, opened with a password and shown as a disk of its own.
 *
 * WHAT IS ON THE PARTITION
 *     sector 0      the header, copy A  (4 KiB)
 *     sector 8      the header, copy B  (4 KiB)
 *     sector 2048   the encrypted data: sector n of the volume is
 *                   sector 2048 + n here, encrypted with the volume key
 *                   and XTS tweak n (lib/aes_xts.h)
 * The volume, once opened, is a block device ("crypt0") of its own: a
 * file system (ext4) is made and mounted on it like on any disk, and
 * never knows. Every sector goes through the disk under it with
 * block_write_direct (block.h: past that disk's cache - the volume's own
 * cache holds the plain text, and a second, encrypted copy would only
 * halve what the cache holds: K378), which keeps block_write's gates, so
 * that disk's rules hold for it too: a read-only USB stick (no
 * usbdisk=rw) or NVMe SSD (no nvme=rw) stays read-only, and the boot
 * stick's boot partitions can't be written.
 *
 * THE HEADER (little-endian, crypt.c has the exact layout)
 *   magic "KOVCRYPT", version 1, a sequence number, the cipher's name
 *   ("aes-256-xts-plain64"), sector size 512, where the data starts and
 *   how long it is, a random volume id, READY (set once the volume is
 *   fully set up), a check of the volume key (HMAC-SHA-256 of the volume
 *   id under the key) and 16 KEY SLOTS. Its last 32 bytes are a SHA-256
 *   of the rest: a torn or damaged copy is noticed and the other used.
 *   A header is read from a disk anyone may have written, so a copy is
 *   taken only if ALL of it is exactly what this code writes (G5): the
 *   data at sector 2048 and no further than the partition's end, whole
 *   4 KiB blocks of it, no flag but READY, every reserved byte zero,
 *   every slot either all zeros or a known kind with the known KDF and
 *   an iteration count within [CRYPT_MIN_ITERATIONS,
 *   CRYPT_MAX_ITERATIONS], and at most one recovery slot. Anything else
 *   is unknown metadata: refused (-ENOENT, "no volume here"), never
 *   guessed at. tools/fuzz/storage/fuzz_crypt.c fuzzes that reader.
 *
 * WHAT THE ENCRYPTION GIVES, AND WHAT IT DOESN'T
 *   AES-XTS gives CONFIDENTIALITY only. The data is not authenticated:
 *   someone who can write to the disk can change a ciphertext sector,
 *   and it decrypts to 512 bytes of garbage that nothing here notices
 *   (the file system may, or may not); they can also put back an older
 *   copy of a sector, and see which sectors changed between two looks
 *   at the disk (lib/aes_xts.h). The HEADER's checksum is a plain
 *   SHA-256, not keyed: it finds torn writes and damage, not tampering.
 *   What is keyed are each slot's check (HMAC under the password's key,
 *   binding the slot's every field to the volume id and slot number) and
 *   the volume key's check: an edited slot or header never yields a
 *   wrong key, it only fails to open. Disk encryption that also
 *   authenticates (dm-integrity's way, an AEAD and a tag per sector)
 *   costs space and a second write per sector; it is not done here.
 *
 * KEY SLOTS
 * The data is encrypted with a random 512-bit VOLUME KEY that is never
 * written anywhere in the clear. Each slot holds it wrapped by one
 * password:
 *     KEK      = PBKDF2-HMAC-SHA-256(password, salt, iterations)  32 bytes
 *     pad      = HMAC(KEK, "wrap 1") || HMAC(KEK, "wrap 2")       64 bytes
 *     wrapped  = volume key xor pad
 *     check    = HMAC(HMAC(KEK, "check"), volume id, slot number,
 *                     kind, iterations, tag, salt, wrapped)
 * A wrong password is found by the check, without touching the data;
 * the salt (32 random bytes) is new at every change, so no pad is ever
 * used twice. Each slot is an account's: its TAG is SHA-256(salt, name),
 * so the slot for a name is found without trying every one - and the
 * names are not written (someone with the disk can only confirm a guess
 * of a name). One slot may be the RECOVERY slot: a random key shown
 * once to the owner, with the same wrapping.
 * The iterations are recorded in each slot (CRYPT_ITERATIONS for new
 * ones: OWASP's 2023 figure for PBKDF2-HMAC-SHA-256), and bounded: a
 * slot asking for fewer than CRYPT_MIN_ITERATIONS would be a weak lock
 * someone put there, one asking for more than CRYPT_MAX_ITERATIONS a
 * way to make every login (and the same-time answer for a name with no
 * slot) hang for minutes. Both are refused, on the disk and when made.
 *
 * CHANGING THE HEADER SAFELY
 * Every change writes both copies, the older one first, each followed by
 * block_sync: a power cut while writing one leaves the other whole, so
 * the volume opens either as before the change or as after it, never
 * not at all. The copy with the higher sequence number wins; a header
 * whose number is at its end (2^64 - 1, only ever from a damaged or made
 * up disk) still opens but takes no change (-ERANGE): counting on would
 * wrap, and the new copy would lose to the old one.
 *
 * THE KEYS IN MEMORY
 * While a volume is open its key schedule lives in the kernel's heap and
 * nowhere else; crypt_close overwrites it (secure_zero), and so does
 * crypt_wipe_all at shutdown. Nothing here logs a key, a password or a
 * slot's secret parts. Reads run in parallel without a lock, so the
 * wipe can't simply take one: every read, write and flush ENTERS the
 * volume (a counter of I/O in flight, refused once the volume is marked
 * wiped) and LEAVES it after; the wipe marks the volume, waits until
 * nothing is in flight, and only then overwrites the keys. No sector is
 * ever encrypted or decrypted with a half-wiped key (crypt.c, "I/O in
 * flight").
 *
 * RANDOM NUMBERS
 * The volume key, the volume id, every slot's salt and the recovery key
 * come only from a seeded generator (random_bytes_secure): an unseeded
 * one makes crypt_create, crypt_slot_set and crypt_recovery_make fail
 * with -EAGAIN instead.
 */
#ifndef BLOCK_CRYPT_H
#define BLOCK_CRYPT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct block_device;
struct crypt_volume;

#define CRYPT_SLOTS             16
#define CRYPT_ITERATIONS        600000u     /* PBKDF2 rounds for new slots  */
/* The bounds on a slot's PBKDF2 rounds (see KEY SLOTS). The low one is
 * what the kernel's tests use (vault.c in test mode, crypt_test.c): 1000
 * is still NIST SP 800-132's floor. The high one is about 17 times the
 * default, so about 17 times its wait at every login (crypt_test.c's
 * crypt_pbkdf2_cost logs what the default costs on the machine): beyond
 * it a slot is an attack on the login, not a choice. */
#define CRYPT_MIN_ITERATIONS    1000u
#define CRYPT_MAX_ITERATIONS    10000000u
#define CRYPT_HEADER_SECTORS    16          /* both copies                  */
#define CRYPT_DATA_OFFSET       2048        /* sectors: 1 MiB               */
#define CRYPT_MIN_SECTORS       (CRYPT_DATA_OFFSET + 8192)   /* 4 MiB of data */
/* The name the recovery slot is found by (no account can have it). */
#define CRYPT_RECOVERY          "\x01recovery"

/* Does `dev` hold an encrypted volume's header? *ready: set up fully.
 * *volume_id (16 bytes, may be NULL): which volume. Reads the disk. */
bool crypt_probe(struct block_device *dev, bool *ready, uint8_t volume_id[16]);

/*
 * A new encrypted volume on `dev` (all of it; what was there is lost):
 * a random volume key, the header with one slot for `name` / `password`,
 * NOT ready (crypt_set_ready, once it is set up), and the data area
 * wiped of what was there before (its first and last MiB: old file
 * systems' signatures). Opened, as by crypt_open. `iterations`: 0 for
 * CRYPT_ITERATIONS. -EROFS, -EBUSY (in use), -ENOSPC (too small),
 * -EINVAL (`iterations` outside [CRYPT_MIN_ITERATIONS,
 * CRYPT_MAX_ITERATIONS]), -EAGAIN (the random generator is not seeded).
 */
int  crypt_create(struct block_device *dev, const char *name, const char *password,
                  uint32_t iterations, const char *device_name, struct crypt_volume **out);
/*
 * Open the volume on `dev` with `name`'s password (or the recovery key,
 * name CRYPT_RECOVERY), and register its block device as `device_name`
 * (it starts "ejected": nothing mounts it by itself). 0; -ENOENT (no
 * header), -EACCES (wrong password, or no slot for that name: the same
 * answer after the same time), -EBUSY (`dev` in use - also by another
 * open or create running at the same moment), -EIO.
 */
int  crypt_open(struct block_device *dev, const char *name, const char *password,
                const char *device_name, struct crypt_volume **out);
/* Check a password against the slot, without opening: 0 or -EACCES. */
int  crypt_check(struct block_device *dev, const char *name, const char *password);

/* The open volume's disk ("crypt0"), and the one under it. */
struct block_device *crypt_device(struct crypt_volume *v);
struct block_device *crypt_under(struct crypt_volume *v);

/* Mark the volume set up (its header's READY). */
int  crypt_set_ready(struct crypt_volume *v);
/* Add or replace `name`'s slot (CRYPT_RECOVERY: the recovery slot).
 * `iterations` 0: CRYPT_ITERATIONS. -ENOSPC when every slot is taken,
 * -EINVAL for a count outside the bounds, -EAGAIN (random generator not
 * seeded), -EIO once the volume's keys are wiped, -ERANGE when the
 * header's sequence number can't count further (CHANGING THE HEADER). */
int  crypt_slot_set(struct crypt_volume *v, const char *name, const char *password,
                    uint32_t iterations);
/* Remove it: 0, or -ENOENT if it has none. The last slot can't go
 * (-EBUSY): the volume would be lost. */
int  crypt_slot_remove(struct crypt_volume *v, const char *name);
/* The same on a volume that isn't open: 1 (a slot), 0 (none), or an
 * error. Reads the header. */
int  crypt_probe_slot(struct block_device *dev, const char *name);
/* Has `name` a slot? (Computes tags only: fast.) */
bool crypt_slot_has(struct crypt_volume *v, const char *name);

struct crypt_info {
    char     under[16];                 /* "sata1p2"                     */
    char     device[16];                /* "crypt0"                      */
    uint64_t data_bytes;
    uint32_t slots_used;
    bool     recovery;                  /* a recovery slot exists        */
    bool     ready;
    bool     hardware;                  /* AES-NI in use                 */
    uint32_t iterations;                /* of the newest slot            */
    uint8_t  volume_id[16];
};
void crypt_get_info(struct crypt_volume *v, struct crypt_info *out);

/* Close: synced, the disk unregistered, the keys wiped. -EBUSY while it
 * is mounted (in use); -EIO while the volume keeps writes the disk under
 * it refused (block.h, WHEN WRITES FAIL: retry or discard them first -
 * closing would throw them away). CRYPT_CLOSED_UNFLUSHED (positive: it IS
 * closed, the keys wiped) when the disk under it refused its cache flush
 * twice: the writes reached that disk but may still sit in its own cache;
 * the disk keeps its flush due and its flusher tries again (block.c,
 * sync_disks), which needs no key - so keeping the volume open would only
 * keep the keys in memory (outside review of src/block, BLOCK-01). */
#define CRYPT_CLOSED_UNFLUSHED 1
int  crypt_close(struct crypt_volume *v);
/* At power-off, after everything is unmounted and synced: wipe every
 * open volume's keys (they stay registered, unusable: reads fail with
 * -EIO). Waits for the I/O already in flight to finish first. */
void crypt_wipe_all(void);
/* The same for one volume (crypt_wipe_all's step; the tests use it, so
 * as not to touch volumes other code has open). */
void crypt_wipe(struct crypt_volume *v);

/* A recovery key for people: 32 random letters and digits in groups of
 * four ("K7QM-..."), `out` at least CRYPT_RECOVERY_TEXT bytes. Typed
 * back, case and dashes don't matter (crypt_recovery_normalize). */
#define CRYPT_RECOVERY_TEXT 48
/* 0, or -EAGAIN if the random generator is not seeded (lib/random.h). */
int crypt_recovery_make(char *out);
/* Upper case, no dashes or spaces. False if it can't be a recovery key. */
bool crypt_recovery_normalize(const char *typed, char *out, size_t size);

#endif

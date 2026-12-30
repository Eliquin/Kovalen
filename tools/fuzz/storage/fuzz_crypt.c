/*
 * fuzz_crypt.c - fuzz the encrypted volume header reader (block/crypt.c).
 *
 * An encrypted partition's first 16 sectors (two 4 KiB header copies)
 * are read by crypt_probe at every disk scan and by crypt_check and
 * crypt_open at every login - before anyone has proved to know a key, so
 * they are outside data like any file system's superblock. The header's
 * checksum is a plain SHA-256 anyone can recompute: so the harness can
 * re-seal a mutated copy (the control byte says which), and the fuzzer
 * reaches the field checks behind it instead of dying at the checksum.
 *
 * INPUT
 *   byte 0     bit 0: re-seal copy A, bit 1: re-seal copy B (the SHA-256
 *              over the first 4064 bytes, after the mutation);
 *              bits 2-3: the disk's size (the minimum, 8 sectors more,
 *              7 more, one too few); bit 5: try the password, bit 4:
 *              crypt_check too (below)
 *   then       copy A (4096 bytes) and copy B (4096), zeros if short
 *
 * WHAT IS DONE AND CHECKED
 *   crypt_probe and crypt_probe_slot on it (thousands of inputs a
 *   second: the field checks). Then, with control bit 5, and if no slot
 *   would make a password check slow (a slot may ask for up to 10 million PBKDF2
 *   rounds - valid, but seconds per input), crypt_open with the seeds'
 *   password (make_seeds.py) - and with control bit 4, crypt_check with
 *   it and with a recovery key first, which must agree with the open
 *   (each is a PBKDF2 run: most inputs do only the one). A
 *   volume that opens must lie inside its disk; its data is written and
 *   read back through it, a slot is added (the header written back and
 *   read again), and it is closed with no user or reference left over.
 *   AddressSanitizer and UBSan watch all of it.
 *
 * The AES here is a stand-in (XOR with the key): the cipher is tested
 * against its standards elsewhere (lib/aes_xts_test.c); this target is
 * about the header and the volume's bookkeeping.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "shim.h"
#include "block/crypt.h"
#include "lib/aes_xts.h"
#include "lib/errno.h"
#include "lib/sha256.h"
#include "lib/panic.h"
#include "lib/random.h"
#include "sync/semaphore.h"

#define HEADER      4096
#define CHECKSUM    4064
#define MAX_SECTORS ((size_t)CRYPT_MIN_SECTORS + 8)
#define PASSWORD    "fuzz"                      /* make_seeds.py's        */
#define RECOVERY    "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA"
/* Up to here a password check stays fast (milliseconds under ASan). */
#define CHEAP_ROUNDS 2000u

static uint8_t image[MAX_SECTORS * SECTOR_SIZE];
static struct fuzz_disk disk;

/* ------------------------------------------- the kernel around it -- */

static struct block_device *crypt_dev;          /* the one registered  */
static int refs;

struct block_device *block_get(const char *name)
{
    if (strcmp(name, disk.dev.name) == 0) {
        refs++;
        return &disk.dev;
    }
    return NULL;
}

void block_put(struct block_device *dev)
{
    if (dev != NULL && --refs < 0)
        panic("block_put without block_get");
}

int block_register(struct block_device *dev)
{
    if (crypt_dev != NULL)
        return -17;                             /* -EEXIST */
    crypt_dev = dev;
    return 0;
}

int block_unregister(struct block_device *dev)
{
    if (dev != crypt_dev)
        panic("unregistering a device that isn't registered");
    crypt_dev = NULL;
    return 0;
}

bool block_writable(struct block_device *dev)
{
    return !dev->read_only;
}

/* The disk is in use while the volume holds it; the volume never is. */
bool block_in_use(struct block_device *dev)
{
    return dev == &disk.dev && fuzz_block_users > 0;
}

/* One thread: a semaphore only counts. */
void semaphore_init(struct semaphore *s, uint64_t initial, const char *name)
{
    memset(s, 0, sizeof *s);
    s->count = initial;
    (void)name;
}
void semaphore_up(struct semaphore *s)   { s->count++; }
void semaphore_down(struct semaphore *s)
{
    if (s->count == 0)
        panic("semaphore_down would sleep forever (one thread)");
    s->count--;
}

/* Deterministic "random" bytes: a replayed input does the same. */
int random_bytes_secure(void *out, size_t size, uint64_t timeout_ms)
{
    (void)timeout_ms;
    random_bytes(out, size);
    return 0;
}

/* The stand-in cipher: the key schedule's first round keys are the key
 * halves (as in the real one: crypt.c's key_of reads them back). */
/* As the real one since K887: equal key halves are refused (-EINVAL). */
int aes_xts_init(struct aes_xts *x, const uint8_t key[AES_XTS_KEY])
{
    memset(x, 0, sizeof *x);
    if (memcmp(key, key + AES_XTS_KEY / 2, AES_XTS_KEY / 2) == 0)
        return -EINVAL;
    memcpy(x->data.enc[0], key, 16);
    memcpy(x->data.enc[1], key + 16, 16);
    memcpy(x->tweak.enc[0], key + 32, 16);
    memcpy(x->tweak.enc[1], key + 48, 16);
    return 0;
}

void aes_xts_wipe(struct aes_xts *x)
{
    secure_zero(x, sizeof *x);
}

static void xor_units(const struct aes_xts *x, uint64_t first, size_t unit, size_t count,
                      const uint8_t *in, uint8_t *out)
{
    for (size_t i = 0; i < unit * count; i++)
        out[i] = in[i] ^ x->data.enc[0][i % 16] ^ (uint8_t)(first + i / unit);
}

int aes_xts_encrypt(const struct aes_xts *x, uint64_t first, size_t unit_size, size_t count,
                    const uint8_t *in, uint8_t *out)
{
    xor_units(x, first, unit_size, count, in, out);
    return 0;
}

int aes_xts_decrypt(const struct aes_xts *x, uint64_t first, size_t unit_size, size_t count,
                    const uint8_t *in, uint8_t *out)
{
    xor_units(x, first, unit_size, count, in, out);
    return 0;
}

bool aes_hardware(void)
{
    return false;
}

/* ------------------------------------------------------- the harness -- */

static uint32_t get32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

/* Would a password check against these copies be slow? Looks at every
 * slot of both, valid or not (crypt.c decides which copy counts). */
static bool cheap(const uint8_t *copies)
{
    for (int c = 0; c < 2; c++)
        for (int i = 0; i < CRYPT_SLOTS; i++) {
            const uint8_t *slot = copies + c * HEADER + 128 + i * 192;
            if (get32(slot) != 0 && get32(slot + 4) > CHEAP_ROUNDS)
                return false;
        }
    return true;
}

static void use_volume(struct crypt_volume *v)
{
    struct block_device *dev = crypt_device(v);
    if (crypt_dev != dev)
        panic("an open volume that isn't registered");
    if (dev->sectors == 0 || dev->sectors % 8 != 0 ||
        dev->sectors > disk.dev.sectors - CRYPT_DATA_OFFSET)
        panic("a volume of %lu sectors on a disk of %lu", (unsigned long)dev->sectors,
              (unsigned long)disk.dev.sectors);
    struct crypt_info info;
    crypt_get_info(v, &info);
    if (info.slots_used == 0 || info.slots_used > CRYPT_SLOTS ||
        info.data_bytes != dev->sectors * SECTOR_SIZE ||
        info.iterations < CRYPT_MIN_ITERATIONS || info.iterations > CRYPT_MAX_ITERATIONS)
        panic("a volume's info doesn't add up");
    /* Its first and last sectors, out and back. */
    uint8_t out[SECTOR_SIZE], back[SECTOR_SIZE];
    for (size_t i = 0; i < sizeof out; i++)
        out[i] = (uint8_t)(i * 3);
    uint64_t ends[2] = { 0, dev->sectors - 1 };
    for (int e = 0; e < 2; e++) {
        if (dev->ops->write(dev, ends[e], 1, out) != 0 ||
            dev->ops->read(dev, ends[e], 1, back) != 0 || memcmp(out, back, sizeof out) != 0)
            panic("a volume's sector %lu doesn't read back", (unsigned long)ends[e]);
    }
    if (!crypt_slot_has(v, "root"))
        panic("opened with root's password, but no root slot");
    /* A header change: written, and the disk still holds the volume. */
    int err = crypt_slot_set(v, "bob", "bob's", CRYPT_MIN_ITERATIONS);
    if (err == 0 && (!crypt_probe(&disk.dev, NULL, NULL) ||
                     crypt_check(&disk.dev, "bob", "bob's") != 0))
        panic("a slot set on an open volume can't be found again");
    /* -ENOSPC: all 16 taken; -ERANGE: the header's sequence number is at
     * its end (a header may say so: it opens, but takes no change). */
    if (err != 0 && err != -28 && err != -34)
        panic("crypt_slot_set: %d", err);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (size < 1)
        return 0;
    uint8_t control = data[0];
    static const size_t sizes[4] = { CRYPT_MIN_SECTORS, CRYPT_MIN_SECTORS + 8,
                                     CRYPT_MIN_SECTORS + 7, CRYPT_MIN_SECTORS - 1 };
    size_t sectors = sizes[(control >> 2) & 3];
    /* The header area from the input; the rest of the disk as left by
     * the last run (only use_volume's two sectors ever change there). */
    memset(image, 0, 2 * HEADER);
    size_t n = size - 1 < 2 * HEADER ? size - 1 : 2 * HEADER;
    memcpy(image, data + 1, n);
    for (int c = 0; c < 2; c++)
        if (control & (1u << c))
            sha256(image + c * HEADER, CHECKSUM, image + c * HEADER + CHECKSUM);
    fuzz_disk_init(&disk, "fuzzc", image, sectors * SECTOR_SIZE, false);

    bool ready = false;
    uint8_t id[16];
    bool found = crypt_probe(&disk.dev, &ready, id);
    int slot = crypt_probe_slot(&disk.dev, "root");
    if (found != (slot >= 0))
        panic("probe says %d, the slot lookup %d", found, slot);
    if (found && sectors < CRYPT_MIN_SECTORS)
        panic("a volume on a disk too small for one");
    if (found && (control & 32) && cheap(image)) {
        int checked = 1;
        if (control & 16) {
            checked = crypt_check(&disk.dev, "root", PASSWORD);
            crypt_check(&disk.dev, CRYPT_RECOVERY, RECOVERY);
        }
        struct crypt_volume *v = NULL;
        int opened = crypt_open(&disk.dev, "root", PASSWORD, "fuzzcrypt", &v);
        if (checked != 1 && (checked == 0) != (opened == 0))
            panic("crypt_check says %d, crypt_open %d", checked, opened);
        if (opened == 0) {
            use_volume(v);
            if (crypt_close(v) != 0)
                panic("an unused volume doesn't close");
        }
    }
    if (crypt_dev != NULL || refs != 0 || fuzz_block_users != 0)
        panic("left over: device %p, %d references, %d users", (void *)crypt_dev, refs,
              fuzz_block_users);
    return 0;
}

/*
 * crypt.c - encrypted volumes: the header and its key slots, the open
 * volume's block device (AES-256-XTS on every sector), and the recovery
 * key. See crypt.h for the format and what it protects against.
 *
 * THE DATA AREA AND THE CACHE (G5, K378)
 * The volume is a disk with a cache of its own: its blocks hold the plain
 * text. Its reads and writes of the disk under it go PAST that disk's
 * cache (block_read_direct, block_write_direct): an encrypted copy kept
 * there too would only take the room of other data, and a read would
 * cost a copy more. The header, small and read at every open, goes
 * through the cache as before. Crash safety is unchanged: a write of the
 * volume reaches the disk under it before crypt_write returns, and the
 * volume's flush (block_sync of the disk under it) flushes that disk's
 * own write cache - the order block_sync promises.
 */
#include "block/crypt.h"
#include "block/block.h"
#include "lib/aes_xts.h"
#include "lib/sha256.h"
#include "lib/random.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/klog.h"
#include "mm/kheap.h"
#include "sync/mutex.h"
#include "sync/semaphore.h"

/* ------------------------------------------------------ the header -- */

#define MAGIC           "KOVCRYPT"
#define VERSION         1
#define HEADER_BYTES    4096
#define HEADER_SECTORS  (HEADER_BYTES / SECTOR_SIZE)
#define CIPHER_NAME     "aes-256-xts-plain64"
#define KDF_NAME        "pbkdf2-sha256"
#define FLAG_READY      1u
#define VOLUME_KEY      AES_XTS_KEY         /* 64 bytes */

enum { SLOT_EMPTY = 0, SLOT_ACCOUNT = 1, SLOT_RECOVERY = 2 };

struct slot {
    uint32_t kind;                      /* SLOT_*                         */
    uint32_t iterations;
    char     kdf[16];                   /* "pbkdf2-sha256"                */
    uint8_t  tag[16];                   /* SHA-256(salt, name), cut       */
    uint8_t  salt[32];
    uint8_t  wrapped[VOLUME_KEY];
    uint8_t  check[32];
    uint8_t  reserved[24];
} __attribute__((packed));              /* 192 bytes */

struct header {
    char     magic[8];
    uint32_t version;
    uint32_t header_bytes;
    uint64_t sequence;                  /* +1 at every change             */
    char     cipher[24];
    uint32_t sector_size;
    uint32_t flags;                     /* FLAG_READY                     */
    uint64_t data_offset;               /* sectors                        */
    uint64_t data_sectors;
    uint8_t  volume_id[16];
    uint8_t  key_check[32];             /* HMAC(volume key, "Kovalen volume key" id) */
    uint32_t slot_count;                /* CRYPT_SLOTS                    */
    uint32_t reserved0;
    struct slot slots[CRYPT_SLOTS];
    uint8_t  reserved[HEADER_BYTES - 128 - CRYPT_SLOTS * 192 - 32];
    uint8_t  checksum[32];              /* SHA-256 of everything above    */
} __attribute__((packed));

_Static_assert(sizeof(struct slot) == 192, "slot size");
_Static_assert(sizeof(struct header) == HEADER_BYTES, "header size");

static void seal(struct header *h)
{
    sha256(h, HEADER_BYTES - 32, h->checksum);
}

/*
 * The next sequence number for a change of `h`: 0, or -ERANGE when
 * the counter is at its end. A copy with the highest sequence wins
 * (read_header): wrapping to 0 would make the copy written FIRST lose to
 * the old one if the power went before the second, and a change could be
 * undone. No volume made here gets near 2^64 changes; a header from the
 * disk may say anything.
 */
static int next_sequence(struct header *h)
{
    if (h->sequence == UINT64_MAX)
        return -ERANGE;
    h->sequence++;
    return 0;
}

static bool all_zero(const void *p, size_t size)
{
    const uint8_t *b = p;
    uint8_t any = 0;
    for (size_t i = 0; i < size; i++)
        any |= b[i];
    return any == 0;
}

/* A text field holding exactly `text`, the rest of it NUL bytes. */
static bool field_is(const char *field, size_t size, const char *text)
{
    size_t n = strlen(text);
    return n < size && memcmp(field, text, n) == 0 && all_zero(field + n, size - n);
}

/* One slot as this code writes it: all zeros, or a known kind with the
 * known KDF, a bounded iteration count and its reserved bytes zero. */
static bool slot_valid(const struct slot *s)
{
    if (s->kind == SLOT_EMPTY)
        return all_zero(s, sizeof *s);
    return (s->kind == SLOT_ACCOUNT || s->kind == SLOT_RECOVERY) &&
           field_is(s->kdf, sizeof s->kdf, KDF_NAME) &&
           s->iterations >= CRYPT_MIN_ITERATIONS && s->iterations <= CRYPT_MAX_ITERATIONS &&
           all_zero(s->reserved, sizeof s->reserved);
}

/*
 * Is `h` a whole, undamaged header copy of a volume on a device of
 * `sectors` sectors - and nothing this code doesn't know? The disk is
 * outside data: every field is checked here, once, before anything (a
 * PBKDF2 run, a registration) is done with the header. Unknown flags,
 * non-zero reserved bytes or a slot of an unknown kind are refused, not
 * skipped: a later version that adds them adds its own version number.
 */
static bool header_valid(const struct header *h, uint64_t sectors)
{
    if (memcmp(h->magic, MAGIC, 8) != 0 || h->version != VERSION ||
        h->header_bytes != HEADER_BYTES || h->sector_size != SECTOR_SIZE ||
        h->slot_count != CRYPT_SLOTS || !field_is(h->cipher, sizeof h->cipher, CIPHER_NAME) ||
        (h->flags & ~FLAG_READY) != 0 || h->reserved0 != 0 ||
        !all_zero(h->reserved, sizeof h->reserved))
        return false;
    /* The data: where this code puts it, whole 4 KiB blocks (the cache's
     * unit), inside the partition. By subtraction: no sum to overflow. */
    if (h->data_offset != CRYPT_DATA_OFFSET || sectors < CRYPT_DATA_OFFSET ||
        h->data_sectors == 0 || h->data_sectors % 8 != 0 ||
        h->data_sectors > sectors - CRYPT_DATA_OFFSET)
        return false;
    /* At least one slot (this code never leaves a volume with none: it
     * would open for no one), at most one recovery slot. */
    int used = 0, recovery = 0;
    for (int i = 0; i < CRYPT_SLOTS; i++) {
        if (!slot_valid(&h->slots[i]))
            return false;
        used += h->slots[i].kind != SLOT_EMPTY;
        recovery += h->slots[i].kind == SLOT_RECOVERY;
    }
    if (used == 0 || recovery > 1)
        return false;
    /* Last, as it costs the most: the checksum over all of it. */
    uint8_t sum[32];
    sha256(h, HEADER_BYTES - 32, sum);
    return constant_time_equal(sum, h->checksum, 32);
}

/*
 * Read both copies; the valid one (header_valid: every field checked)
 * with the higher sequence goes to *out. Which copy that was (0 or 1) goes to *current, and whether the
 * other is valid and the same to *both_good. -ENOENT: neither is valid.
 */
static int read_header(struct block_device *dev, struct header *out, int *current,
                       bool *both_good)
{
    if (dev->sectors < CRYPT_MIN_SECTORS)
        return -ENOENT;
    struct header *h = kmalloc(2 * HEADER_BYTES);
    if (h == NULL)
        return -ENOMEM;
    int err = block_read(dev, 0, 2 * HEADER_SECTORS, h);
    if (err < 0) {
        kfree(h);
        return err;
    }
    bool ok0 = header_valid(&h[0], dev->sectors), ok1 = header_valid(&h[1], dev->sectors);
    int pick = -1;
    if (ok0 && ok1)
        pick = h[1].sequence > h[0].sequence ? 1 : 0;
    else if (ok0)
        pick = 0;
    else if (ok1)
        pick = 1;
    if (pick >= 0) {
        *out = h[pick];
        if (current != NULL)
            *current = pick;
        if (both_good != NULL)
            *both_good = ok0 && ok1 && memcmp(&h[0], &h[1], HEADER_BYTES) == 0;
    }
    secure_zero(h, 2 * HEADER_BYTES);
    kfree(h);
    return pick >= 0 ? 0 : -ENOENT;
}

/*
 * Write `h` (sequence already raised) to both places: first the copy that
 * isn't the current one, synced, then the other, synced. A cut while the
 * first is written leaves the current copy whole; one while the second
 * is written leaves the new first copy whole.
 */
static int write_header(struct block_device *dev, struct header *h, int current)
{
    seal(h);
    int first = current == 0 ? 1 : 0;
    int err = block_write(dev, (uint64_t)first * HEADER_SECTORS, HEADER_SECTORS, h);
    if (err == 0)
        err = block_sync(dev);
    if (err == 0)
        err = block_write(dev, (uint64_t)current * HEADER_SECTORS, HEADER_SECTORS, h);
    if (err == 0)
        err = block_sync(dev);
    return err;
}

/* --------------------------------------------------------- the slots -- */

static void name_tag(const struct slot *s, const char *name, uint8_t tag[16])
{
    struct sha256 c;
    uint8_t d[32];
    sha256_init(&c);
    sha256_update(&c, s->salt, sizeof s->salt);
    sha256_update(&c, name, strlen(name));
    sha256_final(&c, d);
    memcpy(tag, d, 16);
    secure_zero(d, sizeof d);
}

static uint32_t kind_for(const char *name)
{
    return strcmp(name, CRYPT_RECOVERY) == 0 ? SLOT_RECOVERY : SLOT_ACCOUNT;
}

/* The slot that is `name`'s, or -1. */
static int find_slot(const struct header *h, const char *name)
{
    uint32_t kind = kind_for(name);
    for (int i = 0; i < CRYPT_SLOTS; i++) {
        const struct slot *s = &h->slots[i];
        if (s->kind != kind)
            continue;
        uint8_t tag[16];
        name_tag(s, name, tag);
        /* (Constant time, as every compare with something derived from a
         * secret here; the name may be one a person keeps to themselves.) */
        bool same = constant_time_equal(tag, s->tag, 16);
        secure_zero(tag, sizeof tag);
        if (same)
            return i;
    }
    return -1;
}

struct slot_keys {
    uint8_t pad[VOLUME_KEY];
    uint8_t mac_key[32];
};

/* 0, or -EINVAL when PBKDF2 refuses (0 iterations: header_valid and
 * new_slot_iterations already keep the count in its bounds; K887). */
static int derive(const struct slot *s, const char *password, struct slot_keys *k)
{
    uint8_t kek[32];
    if (pbkdf2_sha256(password, strlen(password), s->salt, sizeof s->salt, s->iterations, kek,
                      sizeof kek) != 0) {
        secure_zero(k, sizeof *k);
        return -EINVAL;
    }
    hmac_sha256(kek, sizeof kek, "wrap 1", 6, k->pad);
    hmac_sha256(kek, sizeof kek, "wrap 2", 6, k->pad + 32);
    hmac_sha256(kek, sizeof kek, "check", 5, k->mac_key);
    secure_zero(kek, sizeof kek);
    return 0;
}

static void slot_check(const struct header *h, int index, const struct slot *s,
                       const uint8_t mac_key[32], uint8_t out[32])
{
    struct {
        uint8_t  volume_id[16];
        uint32_t index, kind, iterations;
        uint8_t  tag[16];
        uint8_t  salt[32];
        uint8_t  wrapped[VOLUME_KEY];
    } __attribute__((packed)) bound;
    memcpy(bound.volume_id, h->volume_id, 16);
    bound.index = (uint32_t)index;
    bound.kind = s->kind;
    bound.iterations = s->iterations;
    memcpy(bound.tag, s->tag, 16);
    memcpy(bound.salt, s->salt, 32);
    memcpy(bound.wrapped, s->wrapped, VOLUME_KEY);
    hmac_sha256(mac_key, 32, &bound, sizeof bound, out);
}

static void key_check_of(const uint8_t key[VOLUME_KEY], const uint8_t volume_id[16],
                         uint8_t out[32])
{
    uint8_t message[18 + 16];
    memcpy(message, "Kovalen volume key", 18);
    memcpy(message + 18, volume_id, 16);
    hmac_sha256(key, VOLUME_KEY, message, sizeof message, out);
}

/* How long making a key may wait for the random generator to be seeded
 * (lib/random.h) before it gives up with -EAGAIN. */
#define CRYPT_RANDOM_WAIT_MS 5000

/* The count a new slot gets: 0 means the default; outside the bounds,
 * 0 (refused: -EINVAL). */
static uint32_t new_slot_iterations(uint32_t iterations)
{
    if (iterations == 0)
        return CRYPT_ITERATIONS;
    if (iterations < CRYPT_MIN_ITERATIONS || iterations > CRYPT_MAX_ITERATIONS)
        return 0;
    return iterations;
}

/*
 * Fill slot `index` for name / password, wrapping `key`, with a new salt
 * from the seeded generator. 0, or -EAGAIN (not seeded) / -EINVAL (the
 * count): then the slot is left as it was. The pad and the MAC key live
 * on the stack for the moment it takes, and are wiped (as derive's KEK).
 */
static int fill_slot(struct header *h, int index, const char *name, const char *password,
                     uint32_t iterations, const uint8_t key[VOLUME_KEY])
{
    uint32_t rounds = new_slot_iterations(iterations);
    if (rounds == 0)
        return -EINVAL;
    struct slot s;
    memset(&s, 0, sizeof s);
    s.kind = kind_for(name);
    s.iterations = rounds;
    strlcpy(s.kdf, KDF_NAME, sizeof s.kdf);
    int err = random_bytes_secure(s.salt, sizeof s.salt, CRYPT_RANDOM_WAIT_MS);
    if (err < 0)
        return err;
    name_tag(&s, name, s.tag);
    struct slot_keys k;
    err = derive(&s, password, &k);
    if (err < 0) {
        secure_zero(&s, sizeof s);
        return err;
    }
    for (int i = 0; i < VOLUME_KEY; i++)
        s.wrapped[i] = key[i] ^ k.pad[i];
    slot_check(h, index, &s, k.mac_key, s.check);
    secure_zero(&k, sizeof k);
    h->slots[index] = s;
    secure_zero(&s, sizeof s);
    return 0;
}

/*
 * The volume key from `name`'s slot with `password`: 0, or -EACCES. With
 * no slot for the name, the same work is done on a slot of no one, so
 * the answer takes as long: at the iteration count of a used slot
 * (header_valid saw to it that there is one, and that its count is
 * within the bounds; the checks here only keep that true on their own).
 */
static int unwrap(const struct header *h, const char *name, const char *password,
                  uint8_t key[VOLUME_KEY])
{
    int index = find_slot(h, name);
    struct slot dummy;
    const struct slot *s = index >= 0 ? &h->slots[index] : &dummy;
    if (index < 0) {
        memset(&dummy, 0, sizeof dummy);
        dummy.iterations = CRYPT_ITERATIONS;
        for (int i = 0; i < CRYPT_SLOTS; i++) {
            uint32_t n = h->slots[i].iterations;
            if (h->slots[i].kind != SLOT_EMPTY && n >= CRYPT_MIN_ITERATIONS &&
                n <= CRYPT_MAX_ITERATIONS)
                dummy.iterations = n;
        }
    }
    struct slot_keys k;
    if (derive(s, password, &k) < 0) {
        secure_zero(key, VOLUME_KEY);
        return -EACCES;
    }
    uint8_t check[32];
    slot_check(h, index < 0 ? 0 : index, s, k.mac_key, check);
    bool right = index >= 0 && constant_time_equal(check, s->check, 32);
    for (int i = 0; i < VOLUME_KEY; i++)
        key[i] = s->wrapped[i] ^ k.pad[i];
    secure_zero(&k, sizeof k);
    if (right) {
        key_check_of(key, h->volume_id, check);
        right = constant_time_equal(check, h->key_check, 32);
    }
    secure_zero(check, sizeof check);
    if (!right) {
        secure_zero(key, VOLUME_KEY);
        return -EACCES;
    }
    return 0;
}

/* -------------------------------------------------- the open volume -- */

/* A write is encrypted into this many sectors at a time, then written:
 * 64 KiB, the most the cache hands a driver at once (a clustered
 * writeback), so one volume write is one command to the disk under it. */
#define BOUNCE_SECTORS 128

struct crypt_volume {
    struct block_device  dev;           /* "crypt0": what file systems see */
    struct block_device *under;         /* referenced, a "user"           */
    struct mutex         lock;          /* the header, the bounce buffer  */
    struct header        header;        /* as on the disk (the newest)    */
    int                  current;       /* which copy is the newest       */
    struct aes_xts       xts;           /* the key schedule               */
    uint8_t             *bounce;        /* BOUNCE_SECTORS sectors         */
    struct crypt_volume *next;          /* all open volumes               */
    /* I/O in flight (below): atomics, never under a lock. */
    uint32_t             active;        /* reads, writes, flushes inside  */
    bool                 wiped;         /* no more I/O: the keys go       */
    struct mutex         drain_lock;    /* one stop_io waiter at a time   */
    struct semaphore     drained;       /* up: `active` fell to 0, wiped  */
};

static struct mutex volumes_lock = MUTEX_INIT(volumes_lock, "crypt volumes");
static struct crypt_volume *volumes;

/*
 * I/O IN FLIGHT
 * Reads decrypt in parallel with no lock (a mutex across the decrypt
 * would make every reader wait for the others), yet the key schedule
 * must not be wiped while one of them uses it. So:
 *   io_enter   counts the I/O in (`active` + 1), THEN looks at `wiped`:
 *              set, it counts itself out again and the I/O fails -EIO;
 *   io_leave   counts it out; if that made `active` 0 and `wiped` is
 *              set, it wakes the waiter (semaphore_up);
 *   stop_io    sets `wiped`, THEN waits until `active` is 0.
 * All with sequentially consistent atomics: the increment and the store
 * of `wiped` are in one order every CPU agrees on. Either the I/O counted
 * itself in first - then stop_io sees it and waits - or `wiped` was set
 * first - then the I/O sees it and backs out. (The same "store, then
 * load the other's flag" handshake as Dekker's; on x86 the seq_cst store
 * is an xchg, the increment a locked add, both full barriers.)
 * No wake-up is lost: stop_io found `active` non-zero after setting
 * `wiped`, so the I/O that later brings it to 0 does so after that store
 * and sees it. Stray permits (two I/Os reaching 0 in turn) only make the
 * waiter look again. The cost on the fast path: two uncontended atomics
 * per request (block.crypt measures it).
 */
static bool io_enter(struct crypt_volume *v)
{
    __atomic_add_fetch(&v->active, 1, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&v->wiped, __ATOMIC_SEQ_CST)) {
        if (__atomic_sub_fetch(&v->active, 1, __ATOMIC_SEQ_CST) == 0)
            semaphore_up(&v->drained);
        return false;
    }
    return true;
}

static void io_leave(struct crypt_volume *v)
{
    if (__atomic_sub_fetch(&v->active, 1, __ATOMIC_SEQ_CST) == 0 &&
        __atomic_load_n(&v->wiped, __ATOMIC_SEQ_CST))
        semaphore_up(&v->drained);
}

/* No more I/O: mark the volume, and wait for what is already inside. */
static void stop_io(struct crypt_volume *v)
{
    __atomic_store_n(&v->wiped, true, __ATOMIC_SEQ_CST);
    mutex_lock(&v->drain_lock);
    while (__atomic_load_n(&v->active, __ATOMIC_SEQ_CST) != 0)
        semaphore_down(&v->drained);
    mutex_unlock(&v->drain_lock);
}

static bool io_stopped(struct crypt_volume *v)
{
    return __atomic_load_n(&v->wiped, __ATOMIC_SEQ_CST);
}

/* Is [lba, lba + count) inside the volume? The cache only asks for its
 * blocks, but the ops are callable directly (the tests do): the sum
 * CRYPT_DATA_OFFSET + lba below must stay inside the partition. */
static bool in_volume(const struct crypt_volume *v, uint64_t lba, size_t count)
{
    return count > 0 && lba < v->dev.sectors && count <= v->dev.sectors - lba;
}

static int crypt_read(struct block_device *dev, uint64_t lba, size_t count, void *buffer)
{
    struct crypt_volume *v = dev->driver_data;
    if (!in_volume(v, lba, count))
        return -EINVAL;
    if (!io_enter(v))
        return -EIO;
    /* CRYPT_DATA_OFFSET, not v->header's copy: header_valid allows no
     * other, and the header may be rewritten (under v->lock) meanwhile.
     * Past the disk's cache, straight into the caller's buffer (the
     * volume's cache block or staging buffer), decrypted in place: no
     * copy, and no encrypted block cached (K378). */
    int err = block_read_direct(v->under, CRYPT_DATA_OFFSET + lba, count, buffer);
    /* -EINVAL only for sizes no caller of ours can ask (aes_xts.h): then
     * nothing was decrypted, and the caller gets the error, not cipher
     * text taken for data. */
    if (err == 0)
        err = aes_xts_decrypt(&v->xts, lba, SECTOR_SIZE, count, buffer, buffer);
    io_leave(v);
    return err;
}

static int crypt_write(struct block_device *dev, uint64_t lba, size_t count, const void *buffer)
{
    struct crypt_volume *v = dev->driver_data;
    const uint8_t *in = buffer;
    if (!in_volume(v, lba, count))
        return -EINVAL;
    /* In before the lock: stop_io waits for us without holding it. */
    if (!io_enter(v))
        return -EIO;
    mutex_lock(&v->lock);
    int err = 0;
    while (err == 0 && count > 0) {
        size_t n = count < BOUNCE_SECTORS ? count : BOUNCE_SECTORS;
        err = aes_xts_encrypt(&v->xts, lba, SECTOR_SIZE, n, in, v->bounce);
        if (err < 0)
            break;                      /* nothing of this piece reached the disk */
        err = block_write_direct(v->under, CRYPT_DATA_OFFSET + lba, n, v->bounce);
        lba += n;
        in += n * SECTOR_SIZE;
        count -= n;
    }
    mutex_unlock(&v->lock);
    io_leave(v);
    return err;
}

/* Our cache's blocks went to the disk under us (past its cache): now make
 * that permanent - block_sync of that disk flushes its write cache (and
 * says if it holds unwritten data: WHEN WRITES FAIL, block.h). */
static int crypt_flush(struct block_device *dev)
{
    struct crypt_volume *v = dev->driver_data;
    if (!io_enter(v))
        return -EIO;
    int err = block_sync(v->under);
    io_leave(v);
    return err;
}

static const struct block_ops crypt_ops = {
    .read = crypt_read,
    .write = crypt_write,
    .flush = crypt_flush,
};

/*
 * Take `dev` for a volume being made or opened: 0 if nobody uses it, and
 * from then on the caller is its user (as a mount is) - or -EBUSY. Under
 * volumes_lock, so two crypt_create / crypt_open of one device can't both
 * pass the check: before G5's second round the check came first and the
 * user was taken only after the password's PBKDF2 (seconds), so two opens
 * at once could set up two volumes - two caches - on the same sectors,
 * and a create meanwhile could write a new header under an open volume.
 * The user is the volume's once open_with succeeds; on any failure
 * before, the caller gives it back (block_put_user).
 */
static int take_device(struct block_device *dev)
{
    mutex_lock(&volumes_lock);
    int err = block_in_use(dev) ? -EBUSY : 0;
    if (err == 0)
        block_get_user(dev);
    mutex_unlock(&volumes_lock);
    return err;
}

/* Set up the volume on `under` (taken: take_device) with `key` (wiped by
 * the caller) and the header `h`, registering its disk. */
static int open_with(struct block_device *under, const struct header *h, int current,
                     const uint8_t key[VOLUME_KEY], const char *device_name,
                     struct crypt_volume **out)
{
    struct crypt_volume *v = kzalloc(sizeof *v);
    uint8_t *bounce = kmalloc(BOUNCE_SECTORS * SECTOR_SIZE);
    if (v == NULL || bounce == NULL) {
        kfree(v);
        kfree(bounce);
        return -ENOMEM;
    }
    v->bounce = bounce;
    v->header = *h;
    v->current = current;
    mutex_init(&v->lock, "crypt volume");
    mutex_init(&v->drain_lock, "crypt volume drain");
    semaphore_init(&v->drained, 0, "crypt volume drained");
    if (aes_xts_init(&v->xts, key) != 0) {
        /* Equal halves (IEEE 1619): a volume key no volume of ours
         * makes (random_bytes_secure); refused, not used (K887). */
        kfree(bounce);
        kfree(v);
        return -EINVAL;
    }
    struct block_device *disk = under->parent != NULL ? under->parent : under;
    strlcpy(v->dev.name, device_name, sizeof v->dev.name);
    strlcpy(v->dev.model, "Encrypted volume", sizeof v->dev.model);
    v->dev.sectors = h->data_sectors;
    v->dev.read_only = !block_writable(under);
    if (v->dev.read_only)
        strlcpy(v->dev.read_only_reason,
                under->read_only_reason[0] ? under->read_only_reason : disk->read_only_reason,
                sizeof v->dev.read_only_reason);
    v->dev.bus = BLOCK_BUS_OTHER;
    v->dev.ops = &crypt_ops;
    v->dev.driver_data = v;
    v->dev.ejected = true;              /* mounted by whoever opened it */
    v->dev.stacked = true;              /* writes go through the cache to `under` */
    /* Our own reference, by name (the caller's may be gone first). */
    struct block_device *held = block_get(under->name);
    if (held != under) {
        block_put(held);
        aes_xts_wipe(&v->xts);
        kfree(bounce);
        kfree(v);
        return -ENODEV;
    }
    v->under = under;                   /* its user is ours now (take_device) */
    v->dev.below = under;               /* block_waiting looks through us */
    int err = block_register(&v->dev);
    if (err < 0) {
        block_put(under);
        aes_xts_wipe(&v->xts);
        kfree(bounce);
        kfree(v);
        return err;
    }
    mutex_lock(&volumes_lock);
    v->next = volumes;
    volumes = v;
    mutex_unlock(&volumes_lock);
    *out = v;
    return 0;
}

bool crypt_probe(struct block_device *dev, bool *ready, uint8_t volume_id[16])
{
    struct header *h = kmalloc(sizeof *h);
    if (h == NULL)
        return false;
    bool found = read_header(dev, h, NULL, NULL) == 0;
    if (found && ready != NULL)
        *ready = (h->flags & FLAG_READY) != 0;
    if (found && volume_id != NULL)
        memcpy(volume_id, h->volume_id, 16);
    secure_zero(h, sizeof *h);
    kfree(h);
    return found;
}

int crypt_create(struct block_device *dev, const char *name, const char *password,
                 uint32_t iterations, const char *device_name, struct crypt_volume **out)
{
    if (!block_writable(dev))           /* read-only, but for a stick's own space */
        return -EROFS;
    if (dev->sectors < CRYPT_MIN_SECTORS)
        return -ENOSPC;
    if (new_slot_iterations(iterations) == 0)
        return -EINVAL;
    /* Ours from here (nothing mounts, formats or opens it meanwhile);
     * given back below unless the volume is open at the end. */
    int taken = take_device(dev);
    if (taken < 0)
        return taken;
    struct header *h = kzalloc(sizeof *h);
    uint8_t *key = kmalloc(VOLUME_KEY);
    uint8_t *zeros = kzalloc(BOUNCE_SECTORS * SECTOR_SIZE);
    int err = h == NULL || key == NULL || zeros == NULL ? -ENOMEM : 0;
    if (err == 0) {
        memcpy(h->magic, MAGIC, 8);
        h->version = VERSION;
        h->header_bytes = HEADER_BYTES;
        h->sequence = 1;
        strlcpy(h->cipher, CIPHER_NAME, sizeof h->cipher);
        h->sector_size = SECTOR_SIZE;
        h->data_offset = CRYPT_DATA_OFFSET;
        /* Whole 4 KiB blocks: the cache's unit. */
        h->data_sectors = (dev->sectors - CRYPT_DATA_OFFSET) & ~7ull;
        h->slot_count = CRYPT_SLOTS;
        /* The key that guards everything: only from a seeded generator
         * (lib/random.h), as the slot's salt (fill_slot). */
        err = random_bytes_secure(h->volume_id, sizeof h->volume_id, CRYPT_RANDOM_WAIT_MS);
        if (err == 0)
            err = random_bytes_secure(key, VOLUME_KEY, CRYPT_RANDOM_WAIT_MS);
    }
    if (err == 0) {
        key_check_of(key, h->volume_id, h->key_check);
        /* A volume with no usable slot would open for no one: a failure
         * here (-EAGAIN) stops it before anything is written. */
        err = fill_slot(h, 0, name, password, iterations, key);
    }
    if (err == 0) {
        /* Whatever was in the header area and the first and last MiB of
         * the data (where file systems keep their signatures) goes - past
         * the cache (K378: 3 MiB of zeros would only push other data out
         * of it); write_header's syncs below make it permanent before the
         * header that says "volume" is written. */
        for (uint64_t s = 0; err == 0 && s < CRYPT_DATA_OFFSET + 2048; s += BOUNCE_SECTORS)
            err = block_write_direct(dev, s, BOUNCE_SECTORS, zeros);
        uint64_t end = dev->sectors;
        for (uint64_t s = end - 2048; err == 0 && s + BOUNCE_SECTORS <= end; s += BOUNCE_SECTORS)
            err = block_write_direct(dev, s, BOUNCE_SECTORS, zeros);
    }
    if (err == 0) {
        /* Both copies are new: write copy B first, as for any change. */
        err = write_header(dev, h, 0);
    }
    if (err == 0)
        err = open_with(dev, h, 0, key, device_name, out);
    if (err < 0)
        block_put_user(dev);            /* take_device's, not the volume's */
    if (err == 0)
        klog_info("Encrypted volume: made on %s (%lu MiB of data, AES-256-XTS%s)", dev->name,
                  (h->data_sectors * SECTOR_SIZE) >> 20,
                  aes_hardware() ? " with AES-NI" : "");
    if (key != NULL)
        secure_zero(key, VOLUME_KEY);
    if (h != NULL)
        secure_zero(h, sizeof *h);
    kfree(key);
    kfree(h);
    kfree(zeros);
    return err;
}

int crypt_open(struct block_device *dev, const char *name, const char *password,
               const char *device_name, struct crypt_volume **out)
{
    struct header *h = kmalloc(sizeof *h);
    uint8_t *key = kmalloc(VOLUME_KEY);
    int current = 0;
    bool both_good = false;
    /* Taken first, the header read after: no create can write another
     * between the read and the open. */
    int err = h == NULL || key == NULL ? -ENOMEM : take_device(dev);
    bool taken = err == 0;
    if (err == 0)
        err = read_header(dev, h, &current, &both_good);
    if (err == 0)
        err = unwrap(h, name, password, key);
    if (err == 0)
        err = open_with(dev, h, current, key, device_name, out);
    if (err < 0 && taken)
        block_put_user(dev);
    if (err == 0 && !both_good && !(*out)->dev.read_only) {
        /* One copy was torn or old: both the same again (the newest). On
         * the copy in memory only if it was written: a header that can't
         * count further (next_sequence) is left as it is - it opens. */
        mutex_lock(&(*out)->lock);
        struct header *fresh = kmalloc(sizeof *fresh);
        if (fresh != NULL) {
            *fresh = (*out)->header;
            if (next_sequence(fresh) == 0 && write_header(dev, fresh, current) == 0) {
                (*out)->header = *fresh;
                klog_info("Encrypted volume on %s: its second header copy was repaired",
                          dev->name);
            }
            secure_zero(fresh, sizeof *fresh);
            kfree(fresh);
        }
        mutex_unlock(&(*out)->lock);
    }
    if (key != NULL)
        secure_zero(key, VOLUME_KEY);
    if (h != NULL)
        secure_zero(h, sizeof *h);
    kfree(key);
    kfree(h);
    return err;
}

int crypt_check(struct block_device *dev, const char *name, const char *password)
{
    struct header *h = kmalloc(sizeof *h);
    uint8_t *key = kmalloc(VOLUME_KEY);
    int err = h == NULL || key == NULL ? -ENOMEM : read_header(dev, h, NULL, NULL);
    if (err == 0)
        err = unwrap(h, name, password, key);
    if (key != NULL)
        secure_zero(key, VOLUME_KEY);
    if (h != NULL)
        secure_zero(h, sizeof *h);
    kfree(key);
    kfree(h);
    return err;
}

struct block_device *crypt_device(struct crypt_volume *v) { return &v->dev; }
struct block_device *crypt_under(struct crypt_volume *v)  { return v->under; }

/* A change to the header, under the volume's lock: `change` edits a copy;
 * if it says 0, the copy is written (both places) and becomes ours. */
static int change_header(struct crypt_volume *v,
                         int (*change)(struct crypt_volume *v, struct header *h, void *arg),
                         void *arg)
{
    struct header *h = kmalloc(sizeof *h);
    if (h == NULL)
        return -ENOMEM;
    mutex_lock(&v->lock);
    *h = v->header;
    int err = io_stopped(v) ? -EIO : change(v, h, arg);
    if (err == 0)
        err = next_sequence(h);
    if (err == 0)
        err = write_header(v->under, h, v->current);
    if (err == 0) {
        v->header = *h;
        /* Both copies hold it now; the one written last is "current". */
    }
    mutex_unlock(&v->lock);
    secure_zero(h, sizeof *h);
    kfree(h);
    return err;
}

static int set_ready(struct crypt_volume *v, struct header *h, void *arg)
{
    (void)v;
    (void)arg;
    h->flags |= FLAG_READY;
    return 0;
}

int crypt_set_ready(struct crypt_volume *v)
{
    return change_header(v, set_ready, NULL);
}

struct slot_change {
    const char *name, *password;
    uint32_t    iterations;
};

/* The volume key, from the open volume's key schedule (below). */
static int key_of(struct crypt_volume *v, uint8_t key[VOLUME_KEY]);

static int set_slot(struct crypt_volume *v, struct header *h, void *arg)
{
    struct slot_change *c = arg;
    int index = find_slot(h, c->name);
    if (index < 0)
        for (int i = 0; i < CRYPT_SLOTS && index < 0; i++)
            if (h->slots[i].kind == SLOT_EMPTY)
                index = i;
    if (index < 0)
        return -ENOSPC;
    uint8_t *key = kmalloc(VOLUME_KEY);
    if (key == NULL)
        return -ENOMEM;
    int err = key_of(v, key);
    if (err == 0)
        err = fill_slot(h, index, c->name, c->password, c->iterations, key);
    secure_zero(key, VOLUME_KEY);
    kfree(key);
    return err;
}

int crypt_slot_set(struct crypt_volume *v, const char *name, const char *password,
                   uint32_t iterations)
{
    if (new_slot_iterations(iterations) == 0)
        return -EINVAL;
    struct slot_change c = { name, password, iterations };
    return change_header(v, set_slot, &c);
}

static int remove_slot(struct crypt_volume *v, struct header *h, void *arg)
{
    (void)v;
    int index = find_slot(h, arg);
    if (index < 0)
        return -ENOENT;
    int used = 0;
    for (int i = 0; i < CRYPT_SLOTS; i++)
        used += h->slots[i].kind != SLOT_EMPTY;
    if (used <= 1)
        return -EBUSY;
    secure_zero(&h->slots[index], sizeof h->slots[index]);
    return 0;
}

int crypt_slot_remove(struct crypt_volume *v, const char *name)
{
    return change_header(v, remove_slot, (void *)name);
}

int crypt_probe_slot(struct block_device *dev, const char *name)
{
    struct header *h = kmalloc(sizeof *h);
    int err = h == NULL ? -ENOMEM : read_header(dev, h, NULL, NULL);
    if (err == 0)
        err = find_slot(h, name) >= 0 ? 1 : 0;
    if (h != NULL)
        secure_zero(h, sizeof *h);
    kfree(h);
    return err;
}

bool crypt_slot_has(struct crypt_volume *v, const char *name)
{
    mutex_lock(&v->lock);
    bool has = find_slot(&v->header, name) >= 0;
    mutex_unlock(&v->lock);
    return has;
}

void crypt_get_info(struct crypt_volume *v, struct crypt_info *out)
{
    memset(out, 0, sizeof *out);
    mutex_lock(&v->lock);
    strlcpy(out->under, v->under->name, sizeof out->under);
    strlcpy(out->device, v->dev.name, sizeof out->device);
    out->data_bytes = v->header.data_sectors * SECTOR_SIZE;
    out->ready = (v->header.flags & FLAG_READY) != 0;
    out->hardware = aes_hardware();
    memcpy(out->volume_id, v->header.volume_id, 16);
    for (int i = 0; i < CRYPT_SLOTS; i++) {
        const struct slot *s = &v->header.slots[i];
        if (s->kind == SLOT_EMPTY)
            continue;
        out->slots_used++;
        out->recovery |= s->kind == SLOT_RECOVERY;
        if (s->iterations > out->iterations)
            out->iterations = s->iterations;
    }
    mutex_unlock(&v->lock);
}

int crypt_close(struct crypt_volume *v)
{
    if (block_in_use(&v->dev))
        return -EBUSY;
    /*
     * Writes the disk under the volume refused (three times: WHEN WRITES
     * FAIL, block.h) are kept in the VOLUME's cache - its writes go past
     * the disk's cache, so it is the volume's blocks that are kept - and
     * unregistering would throw them away. Kept, the volume stays open
     * (its keys with it) until a person retries or discards them, as for
     * a plain disk. A sync that fails for another reason (data already
     * lost, a flush refused) leaves nothing more to keep: closed - but
     * said, never hidden as a clean close (outside review of src/block,
     * BLOCK-01: the result was thrown away). A refused flush is asked once
     * more first (a USB disk away for a moment); refused again, the disk
     * under keeps it due (sync_disks sets `unflushed` back) and its own
     * flusher retries without any key, so the keys go as the person asked.
     */
    int synced = block_sync(&v->dev);
    if (__atomic_load_n(&v->dev.failed_blocks, __ATOMIC_RELAXED) > 0)
        return -EIO;
    /* A volume already wiped (crypt_wipe, at power-off) refuses its own
     * flush by design - its keys are gone and nothing of it can be
     * written: that is no disk's refusal, and it closes as before. */
    if (__atomic_load_n(&v->wiped, __ATOMIC_ACQUIRE))
        synced = 0;
    if (synced < 0) {
        synced = block_sync(&v->dev);
        if (__atomic_load_n(&v->dev.failed_blocks, __ATOMIC_RELAXED) > 0)
            return -EIO;
    }
    int err = block_unregister(&v->dev);
    if (err < 0)
        return err;
    mutex_lock(&volumes_lock);
    for (struct crypt_volume **p = &volumes; *p != NULL; p = &(*p)->next)
        if (*p == v) {
            *p = v->next;
            break;
        }
    mutex_unlock(&volumes_lock);
    /* Unregistered: no new user finds it; one that held a pointer from
     * before may still be inside a read. Let it finish, then wipe. */
    stop_io(v);
    block_put_user(v->under);
    block_put(v->under);
    aes_xts_wipe(&v->xts);
    secure_zero(&v->header, sizeof v->header);
    secure_zero(v->bounce, BOUNCE_SECTORS * SECTOR_SIZE);
    kfree(v->bounce);
    kfree(v);
    if (synced < 0) {
        klog_warn("Encrypted volume: closed, but the disk under it did not confirm its "
                  "last writes (flush refused: %d); it keeps trying", synced);
        return CRYPT_CLOSED_UNFLUSHED;
    }
    return 0;
}

void crypt_wipe(struct crypt_volume *v)
{
    /* First no I/O (and none in flight), then the keys - under the lock,
     * so a header change (change_header, key_of) that is under way ends
     * before; one that starts after sees `wiped` and fails -EIO. */
    stop_io(v);
    mutex_lock(&v->lock);
    aes_xts_wipe(&v->xts);
    mutex_unlock(&v->lock);
}

void crypt_wipe_all(void)
{
    mutex_lock(&volumes_lock);
    for (struct crypt_volume *v = volumes; v != NULL; v = v->next)
        crypt_wipe(v);
    mutex_unlock(&volumes_lock);
}

/* ---------------------------------------------------- the volume key -- */

/*
 * A new slot needs the volume key itself, and an open volume holds only
 * its key schedule. The first round key of each AES-256 schedule IS the
 * key's half (the schedule starts with the key's 32 bytes; FIPS 197
 * 5.2), so the key is taken from there, for the moment it takes to wrap
 * it.
 */
static int key_of(struct crypt_volume *v, uint8_t key[VOLUME_KEY])
{
    memcpy(key, v->xts.data.enc[0], 16);
    memcpy(key + 16, v->xts.data.enc[1], 16);
    memcpy(key + 32, v->xts.tweak.enc[0], 16);
    memcpy(key + 48, v->xts.tweak.enc[1], 16);
    uint8_t check[32];
    key_check_of(key, v->header.volume_id, check);
    bool right = constant_time_equal(check, v->header.key_check, 32);
    secure_zero(check, sizeof check);
    return right ? 0 : -EIO;
}

/* --------------------------------------------------- recovery keys -- */

/* Letters and digits people can't mix up: no 0/O, 1/I/L. */
static const char recovery_alphabet[] = "23456789ABCDEFGHJKMNPQRSTUVWXYZ";

int crypt_recovery_make(char *out)
{
    uint8_t random[32];
    int err = random_bytes_secure(random, sizeof random, CRYPT_RANDOM_WAIT_MS);
    if (err < 0) {
        out[0] = '\0';
        return err;
    }
    size_t n = 0;
    for (int i = 0; i < 32; i++) {
        if (i > 0 && i % 4 == 0)
            out[n++] = '-';
        /* 31 letters: a byte mod 31 is a little uneven (256 = 8*31 + 8);
         * 32 of them still give well over 150 bits. */
        out[n++] = recovery_alphabet[random[i] % 31];
    }
    out[n] = '\0';
    secure_zero(random, sizeof random);
    return 0;
}

/* A recovery key is a password: what was copied of one that is refused
 * is wiped from `out`, not left there half. */
bool crypt_recovery_normalize(const char *typed, char *out, size_t size)
{
    if (size == 0)
        return false;
    size_t n = 0;
    for (; *typed; typed++) {
        char c = *typed;
        if (c == '-' || c == ' ')
            continue;
        if (c >= 'a' && c <= 'z')
            c = (char)(c - 32);
        if (strchr(recovery_alphabet, c) == NULL || n + 1 >= size) {
            secure_zero(out, size);
            return false;
        }
        out[n++] = c;
    }
    out[n] = '\0';
    if (n != 32) {
        secure_zero(out, size);
        return false;
    }
    return true;
}

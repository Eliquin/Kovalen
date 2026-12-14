/*
 * crypt.c - encrypted volumes. See crypt.h.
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

static bool header_valid(const struct header *h)
{
    uint8_t sum[32];
    sha256(h, HEADER_BYTES - 32, sum);
    return memcmp(h->magic, MAGIC, 8) == 0 && h->version == VERSION &&
           h->header_bytes == HEADER_BYTES && h->sector_size == SECTOR_SIZE &&
           h->slot_count == CRYPT_SLOTS && constant_time_equal(sum, h->checksum, 32) &&
           memcmp(h->cipher, CIPHER_NAME, sizeof CIPHER_NAME) == 0 &&
           h->data_offset >= CRYPT_HEADER_SECTORS;
}

/*
 * Read both copies; the valid one with the higher sequence goes to
 * *out. Which copy that was (0 or 1) goes to *current, and whether the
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
    bool ok0 = header_valid(&h[0]), ok1 = header_valid(&h[1]);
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
    if (pick >= 0 && out->data_offset + out->data_sectors > dev->sectors)
        return -EIO;                    /* longer than its partition */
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
        if (memcmp(tag, s->tag, 16) == 0)
            return i;
    }
    return -1;
}

struct slot_keys {
    uint8_t pad[VOLUME_KEY];
    uint8_t mac_key[32];
};

static void derive(const struct slot *s, const char *password, struct slot_keys *k)
{
    uint8_t kek[32];
    pbkdf2_sha256(password, strlen(password), s->salt, sizeof s->salt, s->iterations, kek,
                  sizeof kek);
    hmac_sha256(kek, sizeof kek, "wrap 1", 6, k->pad);
    hmac_sha256(kek, sizeof kek, "wrap 2", 6, k->pad + 32);
    hmac_sha256(kek, sizeof kek, "check", 5, k->mac_key);
    secure_zero(kek, sizeof kek);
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

/* Fill slot `index` for name / password, wrapping `key`. */
/* How long making a key may wait for the random generator to be seeded
 * (lib/random.h) before it gives up with -EAGAIN. */
#define CRYPT_RANDOM_WAIT_MS 5000

static void fill_slot(struct header *h, int index, const char *name, const char *password,
                      uint32_t iterations, const uint8_t key[VOLUME_KEY])
{
    struct slot *s = &h->slots[index];
    memset(s, 0, sizeof *s);
    s->kind = kind_for(name);
    s->iterations = iterations != 0 ? iterations : CRYPT_ITERATIONS;
    strlcpy(s->kdf, KDF_NAME, sizeof s->kdf);
    random_bytes(s->salt, sizeof s->salt);
    name_tag(s, name, s->tag);
    struct slot_keys *k = kmalloc(sizeof *k);
    if (k == NULL) {
        /* (Can't happen with a heap at all; the slot stays unusable.) */
        memset(s, 0, sizeof *s);
        return;
    }
    derive(s, password, k);
    for (int i = 0; i < VOLUME_KEY; i++)
        s->wrapped[i] = key[i] ^ k->pad[i];
    slot_check(h, index, s, k->mac_key, s->check);
    secure_zero(k, sizeof *k);
    kfree(k);
}

/*
 * The volume key from `name`'s slot with `password`: 0, or -EACCES. With
 * no slot for the name, the same work is done on a slot of no one, so
 * the answer takes as long.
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
        for (int i = 0; i < CRYPT_SLOTS; i++)
            if (h->slots[i].kind != SLOT_EMPTY)
                dummy.iterations = h->slots[i].iterations;
    }
    struct slot_keys *k = kmalloc(sizeof *k);
    if (k == NULL)
        return -ENOMEM;
    derive(s, password, k);
    uint8_t check[32];
    slot_check(h, index < 0 ? 0 : index, s, k->mac_key, check);
    bool right = index >= 0 && constant_time_equal(check, s->check, 32);
    for (int i = 0; i < VOLUME_KEY; i++)
        key[i] = s->wrapped[i] ^ k->pad[i];
    secure_zero(k, sizeof *k);
    kfree(k);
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

#define BOUNCE_SECTORS 64

struct crypt_volume {
    struct block_device  dev;           /* "crypt0": what file systems see */
    struct block_device *under;         /* referenced, a "user"           */
    struct mutex         lock;          /* the header, the bounce buffer  */
    struct header        header;        /* as on the disk (the newest)    */
    int                  current;       /* which copy is the newest       */
    struct aes_xts       xts;           /* the key schedule               */
    bool                 wiped;         /* crypt_wipe_all: no more I/O    */
    uint8_t             *bounce;        /* BOUNCE_SECTORS sectors         */
    struct crypt_volume *next;          /* all open volumes               */
};

static struct mutex volumes_lock = MUTEX_INIT(volumes_lock, "crypt volumes");
static struct crypt_volume *volumes;

static int crypt_read(struct block_device *dev, uint64_t lba, size_t count, void *buffer)
{
    struct crypt_volume *v = dev->driver_data;
    if (v->wiped)
        return -EIO;
    int err = block_read(v->under, v->header.data_offset + lba, count, buffer);
    if (err < 0)
        return err;
    aes_xts_decrypt(&v->xts, lba, SECTOR_SIZE, count, buffer, buffer);
    return 0;
}

static int crypt_write(struct block_device *dev, uint64_t lba, size_t count, const void *buffer)
{
    struct crypt_volume *v = dev->driver_data;
    const uint8_t *in = buffer;
    mutex_lock(&v->lock);
    int err = v->wiped ? -EIO : 0;
    while (err == 0 && count > 0) {
        size_t n = count < BOUNCE_SECTORS ? count : BOUNCE_SECTORS;
        aes_xts_encrypt(&v->xts, lba, SECTOR_SIZE, n, in, v->bounce);
        err = block_write(v->under, v->header.data_offset + lba, n, v->bounce);
        lba += n;
        in += n * SECTOR_SIZE;
        count -= n;
    }
    mutex_unlock(&v->lock);
    return err;
}

/* Our cache's blocks went to the disk under us (into ITS cache): now
 * make that permanent too. */
static int crypt_flush(struct block_device *dev)
{
    struct crypt_volume *v = dev->driver_data;
    return v->wiped ? -EIO : block_sync(v->under);
}

static const struct block_ops crypt_ops = {
    .read = crypt_read,
    .write = crypt_write,
    .flush = crypt_flush,
};

/* Set up the volume on `under` with `key` (wiped by the caller) and the
 * header `h`, registering its disk. */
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
    aes_xts_init(&v->xts, key);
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
    v->under = under;
    block_get_user(under);              /* nothing else mounts or formats it */
    int err = block_register(&v->dev);
    if (err < 0) {
        block_put_user(under);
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
    kfree(h);
    return found;
}

int crypt_create(struct block_device *dev, const char *name, const char *password,
                 uint32_t iterations, const char *device_name, struct crypt_volume **out)
{
    if (!block_writable(dev))           /* read-only, but for a stick's own space */
        return -EROFS;
    if (block_in_use(dev))
        return -EBUSY;
    if (dev->sectors < CRYPT_MIN_SECTORS)
        return -ENOSPC;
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
         * (lib/random.h); the slot's salt below then is too. */
        err = random_bytes_secure(h->volume_id, sizeof h->volume_id, CRYPT_RANDOM_WAIT_MS);
        if (err == 0)
            err = random_bytes_secure(key, VOLUME_KEY, CRYPT_RANDOM_WAIT_MS);
    }
    if (err == 0) {
        key_check_of(key, h->volume_id, h->key_check);
        fill_slot(h, 0, name, password, iterations, key);
        /* Whatever was in the header area and the first and last MiB of
         * the data (where file systems keep their signatures) goes. */
        for (uint64_t s = 0; err == 0 && s < CRYPT_DATA_OFFSET + 2048; s += BOUNCE_SECTORS)
            err = block_write(dev, s, BOUNCE_SECTORS, zeros);
        uint64_t end = dev->sectors;
        for (uint64_t s = end - 2048; err == 0 && s + BOUNCE_SECTORS <= end; s += BOUNCE_SECTORS)
            err = block_write(dev, s, BOUNCE_SECTORS, zeros);
    }
    if (err == 0) {
        /* Both copies are new: write copy B first, as for any change. */
        err = write_header(dev, h, 0);
    }
    if (err == 0)
        err = open_with(dev, h, 0, key, device_name, out);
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
    int err = h == NULL || key == NULL ? -ENOMEM : read_header(dev, h, &current, &both_good);
    if (err == 0 && block_in_use(dev))
        err = -EBUSY;
    if (err == 0)
        err = unwrap(h, name, password, key);
    if (err == 0)
        err = open_with(dev, h, current, key, device_name, out);
    if (err == 0 && !both_good && !(*out)->dev.read_only) {
        /* One copy was torn or old: both the same again (the newest). */
        mutex_lock(&(*out)->lock);
        struct header *fresh = &(*out)->header;
        fresh->sequence++;
        if (write_header(dev, fresh, current) == 0)
            klog_info("Encrypted volume on %s: its second header copy was repaired",
                      dev->name);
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
    int err = v->wiped ? -EIO : change(v, h, arg);
    if (err == 0) {
        h->sequence++;
        err = write_header(v->under, h, v->current);
    }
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
    /* The new slot's salt (fill_slot): only from a seeded generator. */
    if (err == 0)
        err = random_bytes_secure(NULL, 0, CRYPT_RANDOM_WAIT_MS);
    if (err == 0)
        fill_slot(h, index, c->name, c->password, c->iterations, key);
    if (err == 0 && h->slots[index].kind == SLOT_EMPTY)
        err = -ENOMEM;
    secure_zero(key, VOLUME_KEY);
    kfree(key);
    return err;
}

int crypt_slot_set(struct crypt_volume *v, const char *name, const char *password,
                   uint32_t iterations)
{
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
    block_sync(&v->dev);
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
    block_put_user(v->under);
    block_put(v->under);
    aes_xts_wipe(&v->xts);
    secure_zero(&v->header, sizeof v->header);
    secure_zero(v->bounce, BOUNCE_SECTORS * SECTOR_SIZE);
    kfree(v->bounce);
    kfree(v);
    return 0;
}

void crypt_wipe_all(void)
{
    mutex_lock(&volumes_lock);
    for (struct crypt_volume *v = volumes; v != NULL; v = v->next) {
        mutex_lock(&v->lock);
        v->wiped = true;
        aes_xts_wipe(&v->xts);
        mutex_unlock(&v->lock);
    }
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

bool crypt_recovery_normalize(const char *typed, char *out, size_t size)
{
    size_t n = 0;
    for (; *typed; typed++) {
        char c = *typed;
        if (c == '-' || c == ' ')
            continue;
        if (c >= 'a' && c <= 'z')
            c = (char)(c - 32);
        if (strchr(recovery_alphabet, c) == NULL || n + 1 >= size)
            return false;
        out[n++] = c;
    }
    out[n] = '\0';
    return n == 32;
}

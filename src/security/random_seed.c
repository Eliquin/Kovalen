/*
 * random_seed.c - the random generator's saved seed. See random_seed.h for
 * when it is read and written, and lib/random_seed_file.h for the bytes
 * and the rules.
 *
 * Written from how systemd's random-seed and FreeBSD's save-entropy treat
 * a seed (read, not copied): replace it before it is used, credit it only
 * when it can't have been read before, and tie it to the machine so an
 * image copied to another one doesn't hand them all the same keys.
 *
 * The keeper is one kernel thread ("random seed"): it loads when the
 * store attaches (homes.c tells it) and saves every RANDOM_SEED_SAVE_MS.
 * The shutdown's save runs in the thread that shuts down. One mutex
 * (seed_mutex) keeps a load and a save from running at once; it is taken
 * before the store's own writer mutex, never inside it.
 */
#include "security/random_seed.h"
#include "security/security.h"
#include "lib/random.h"
#include "lib/random_seed_file.h"
#include "lib/blake2b.h"
#include "lib/sha256.h"                 /* secure_zero */
#include "lib/string.h"
#include "lib/klog.h"
#include "lib/errno.h"
#include "drivers/sensors/sensors.h"
#include "drivers/net/netdev.h"
#include "lib/format.h"
#include "drivers/timer.h"
#include "mm/kheap.h"
#include "proc/cred.h"
#include "sched/thread.h"
#include "sync/mutex.h"
#include "sync/semaphore.h"
#include "sync/spinlock.h"

static struct mutex     seed_mutex = MUTEX_INIT(seed_mutex, "random seed");
static struct semaphore wake = SEMAPHORE_INIT(wake, 0, "random seed");
static bool started;                    /* atomic                           */
static bool attach_pending;             /* atomic: homes.c said so          */

/* Under seed_mutex. */
static const void *loaded_volume;       /* the store's volume we loaded     */
static uint64_t next_generation;        /* for the next file written there  */
static bool machine_known;
static uint8_t machine_id[RANDOM_SEED_MACHINE];
static bool told_read_only;

/* For HWINFO_RANDOM (under report_lock: read from any thread). */
static struct spinlock report_lock = SPINLOCK_INIT("random seed report");
static uint32_t state;                  /* HWINFO_RANDOM_SEED_*             */
static bool mixed, counted;
static uint32_t saves;
static uint64_t saved_ms;
static int32_t save_error;

static void set_state(uint32_t s, bool was_mixed, bool was_counted)
{
    uint64_t flags = spin_lock_irqsave(&report_lock);
    state = s;
    mixed = mixed || was_mixed;
    counted = counted || was_counted;
    spin_unlock_irqrestore(&report_lock, flags);
}

void random_seed_report(struct hwinfo_random *out)
{
    uint64_t flags = spin_lock_irqsave(&report_lock);
    out->seed_state = state;
    out->seed_saves = saves;
    out->seed_saved_ms = saved_ms;
    out->seed_error = save_error;
    if (mixed)
        out->flags |= HWINFO_RANDOM_SEED_USED;
    if (counted)
        out->flags |= HWINFO_RANDOM_SEED_TRUSTED;
    spin_unlock_irqrestore(&report_lock, flags);
}

/* ------------------------------------------------------- the machine -- */

/*
 * The disks' own serial numbers (K472): the NVMe and SATA drivers note
 * each disk's here when they identify it at boot (they read it anyway -
 * nothing more is asked of the hardware), before the system volume is
 * mounted and so before the machine's hash is first taken. USB disks are
 * never noted: a stick goes from machine to machine (the system stick
 * itself). At most MACHINE_DISKS; a serial seen twice once.
 */
#define MACHINE_DISKS     16
#define MACHINE_SERIAL    24
static struct spinlock disks_lock = SPINLOCK_INIT("random seed disks");
static char disk_serials[MACHINE_DISKS][MACHINE_SERIAL];        /* "n:..." / "s:..." */
static size_t disk_count;

/* A string that names nothing: empty, one character over and over
 * ("00000000", "XXXX"), or a placeholder firmware makers leave in. */
static bool placeholder(const char *text)
{
    static const char *const fillers[] = {
        "to be filled by o.e.m.", "default string", "system serial number",
        "base board serial number", "chassis serial number", "not specified",
        "not applicable", "n/a", "none", "oem", "0123456789", "123456789",
        "serial", "unknown", "empty",
    };
    size_t n = strlen(text);
    if (n == 0)
        return true;
    bool same = true;
    for (size_t i = 1; i < n && same; i++)
        same = text[i] == text[0];
    if (same)
        return true;
    for (size_t k = 0; k < sizeof fillers / sizeof fillers[0]; k++) {
        const char *f = fillers[k];
        size_t i = 0;
        for (; f[i] != '\0' && text[i] != '\0'; i++) {
            char c = text[i] >= 'A' && text[i] <= 'Z' ? (char)(text[i] + 32) : text[i];
            if (c != f[i])
                break;
        }
        if (f[i] == '\0' && text[i] == '\0')
            return true;
    }
    return false;
}

void random_seed_note_disk(char bus, const char *serial)
{
    if (serial == NULL || placeholder(serial))
        return;
    char entry[MACHINE_SERIAL] = { 0 };    /* hashed whole: no stale bytes */
    ksnprintf(entry, sizeof entry, "%c:%s", bus, serial);
    uint64_t flags = spin_lock_irqsave(&disks_lock);
    bool have = false;
    for (size_t i = 0; i < disk_count && !have; i++)
        have = strcmp(disk_serials[i], entry) == 0;
    if (!have && disk_count < MACHINE_DISKS)
        memcpy(disk_serials[disk_count++], entry, MACHINE_SERIAL);
    spin_unlock_irqrestore(&disks_lock, flags);
}

/* Does the firmware name this computer (a UUID or a serial that is not
 * a placeholder)? */
static bool firmware_names_machine(const struct hwinfo_smbios *sm)
{
    /* All 0, all FF, and the UUID many boards leave in from their maker's
     * template (03000200-0400-0500-0006-000700080009). */
    static const uint8_t template_uuid[16] = { 0x03, 0x00, 0x02, 0x00, 0x04, 0x00, 0x05, 0x00,
                                               0x00, 0x06, 0x00, 0x07, 0x00, 0x08, 0x00, 0x09 };
    bool zero = true, ones = true;
    for (size_t i = 0; i < sizeof sm->system_uuid; i++) {
        zero = zero && sm->system_uuid[i] == 0;
        ones = ones && sm->system_uuid[i] == 0xFF;
    }
    bool uuid = !zero && !ones && memcmp(sm->system_uuid, template_uuid, 16) != 0;
    return uuid || !placeholder(sm->system_serial) || !placeholder(sm->board_serial);
}

/* Sort `count` entries of `size` bytes (a handful: insertion sort), so
 * that the order the drivers found them in doesn't change the hash. */
static void sort_entries(uint8_t *base, size_t count, size_t size)
{
    uint8_t tmp[MACHINE_SERIAL];
    for (size_t i = 1; i < count; i++) {
        memcpy(tmp, base + i * size, size);
        size_t j = i;
        for (; j > 0 && memcmp(base + (j - 1) * size, tmp, size) > 0; j--)
            memcpy(base + j * size, base + (j - 1) * size, size);
        memcpy(base + j * size, tmp, size);
    }
}

/* K472: what else names a machine whose firmware doesn't - its wired
 * adapters' MAC addresses and its fixed disks' serial numbers, each list
 * sorted. Unicast MACs only, locally administered ones included (QEMU's
 * cards have them; a wired card's address is what its EEPROM says, never
 * made up by Kovalen). Not Wi-Fi: its address is
 * read from the card's NVM when its firmware starts, which may be after
 * the hash is taken, so it would come and go between starts. */
static void hash_devices(struct blake2b *h)
{
    static const char tag[] = "devices v1";
    blake2b_update(h, tag, sizeof tag);
    uint8_t macs[NET_ADAPTERS_MAX][ETH_ALEN];
    size_t nmac = 0;
    for (size_t i = 0; i < netdev_count() && nmac < NET_ADAPTERS_MAX; i++) {
        const struct netdev *dev = netdev_at(i);
        if (dev == NULL || dev->wireless || (dev->mac[0] & 0x01) != 0)
            continue;                   /* (a multicast address names no card) */
        bool zero = true;
        for (size_t k = 0; k < ETH_ALEN; k++)
            zero = zero && dev->mac[k] == 0;
        if (!zero)
            memcpy(macs[nmac++], dev->mac, ETH_ALEN);
    }
    sort_entries(&macs[0][0], nmac, ETH_ALEN);
    for (size_t i = 0; i < nmac; i++) {
        blake2b_update(h, "m", 1);
        blake2b_update(h, macs[i], ETH_ALEN);
    }
    static char serials[MACHINE_DISKS][MACHINE_SERIAL];    /* (seed_mutex held) */
    memset(serials, 0, sizeof serials);
    uint64_t flags = spin_lock_irqsave(&disks_lock);
    size_t nserial = disk_count;
    memcpy(serials, disk_serials, nserial * MACHINE_SERIAL);
    spin_unlock_irqrestore(&disks_lock, flags);
    sort_entries((uint8_t *)&serials[0][0], nserial, MACHINE_SERIAL);
    for (size_t i = 0; i < nserial; i++) {
        blake2b_update(h, "d", 1);
        blake2b_update(h, serials[i], MACHINE_SERIAL);
    }
}

/* The fields that name THIS computer and don't change with a firmware
 * update (so not the BIOS version): its UUID and serials, maker and
 * product. Where the firmware gives no UUID and no serial but
 * placeholders (QEMU, some boards), every such machine would hash the
 * same; then (K472) its wired adapters' MACs and its fixed disks' serials
 * are hashed too (hash_devices). A machine whose firmware does name it
 * hashes exactly as before K472, so its saved seed still counts.
 * seed_mutex held (hash_devices' buffer). `sm` NULL: the domain alone. */
static void machine_hash(const struct hwinfo_smbios *sm, uint8_t digest[BLAKE2B_SIZE])
{
    static const char domain[] = "Kovalen random seed machine v1";
    struct blake2b h;
    blake2b_init(&h);
    blake2b_update(&h, domain, sizeof domain);
    if (sm != NULL) {
        blake2b_update(&h, sm->system_uuid, sizeof sm->system_uuid);
        blake2b_update(&h, sm->system_serial, sizeof sm->system_serial);
        blake2b_update(&h, sm->board_serial, sizeof sm->board_serial);
        blake2b_update(&h, sm->system_manufacturer, sizeof sm->system_manufacturer);
        blake2b_update(&h, sm->system_product, sizeof sm->system_product);
        blake2b_update(&h, sm->board_product, sizeof sm->board_product);
        if (!firmware_names_machine(sm))
            hash_devices(&h);
    }
    blake2b_final(&h, digest);
}

static void machine_locked(uint8_t out[RANDOM_SEED_MACHINE])
{
    if (!machine_known) {
        struct hwinfo_smbios *sm = kmalloc(sizeof *sm);
        uint8_t digest[BLAKE2B_SIZE];
        if (sm != NULL) {
            memset(sm, 0, sizeof *sm);
            smbios_read(sm);
        }
        machine_hash(sm, digest);
        kfree(sm);
        /* Without the inventory (no memory now) the hash is of the
         * domain alone: weaker, never wrong - try again next time. */
        memcpy(machine_id, digest, sizeof machine_id);
        machine_known = sm != NULL;
        memcpy(out, digest, RANDOM_SEED_MACHINE);
        return;
    }
    memcpy(out, machine_id, RANDOM_SEED_MACHINE);
}

void random_seed_test_machine_hash(const struct hwinfo_smbios *sm, uint8_t out[32])
{
    uint8_t digest[BLAKE2B_SIZE];
    mutex_lock(&seed_mutex);
    machine_hash(sm, digest);
    mutex_unlock(&seed_mutex);
    memcpy(out, digest, 32);
}

bool random_seed_test_names_machine(const struct hwinfo_smbios *sm)
{
    return firmware_names_machine(sm);
}

void random_seed_test_disks(const char *const *serials, size_t count)
{
    uint64_t flags = spin_lock_irqsave(&disks_lock);
    disk_count = 0;
    memset(disk_serials, 0, sizeof disk_serials);
    for (size_t i = 0; i < count && disk_count < MACHINE_DISKS; i++)
        strlcpy(disk_serials[disk_count++], serials[i], MACHINE_SERIAL);
    spin_unlock_irqrestore(&disks_lock, flags);
}

size_t random_seed_test_get_disks(char (*out)[24], size_t max)
{
    uint64_t flags = spin_lock_irqsave(&disks_lock);
    size_t n = disk_count < max ? disk_count : max;
    memcpy(out, disk_serials, n * MACHINE_SERIAL);
    spin_unlock_irqrestore(&disks_lock, flags);
    return n;
}

void random_seed_machine(uint8_t out[32])
{
    mutex_lock(&seed_mutex);
    machine_locked(out);
    mutex_unlock(&seed_mutex);
}

/* ---------------------------------------------------------- writing -- */

static int write_ledger(uint64_t consumed)
{
    struct random_seed_ledger l = { .consumed = consumed };
    uint8_t bytes[RANDOM_SEED_LEDGER_SIZE];
    random_seed_ledger_encode(&l, bytes);
    return security_store_write_kernel(SECURITY_REQUEST_REPLACE, RANDOM_SEED_LEDGER_NAME,
                                       bytes, sizeof bytes);
}

/* A seed file of `origin` and `generation`; its seed is `seed` if not
 * NULL, else fresh from the generator. */
static int write_seed(uint32_t origin, uint64_t generation, const uint8_t *seed)
{
    struct random_seed_record r;
    memset(&r, 0, sizeof r);
    r.origin = origin;
    r.flags = random_ready() ? RANDOM_SEED_FLAG_READY : 0;
    r.generation = generation;
    machine_locked(r.machine);
    random_bytes_for_seed(r.nonce, sizeof r.nonce);
    if (seed != NULL)
        memcpy(r.seed, seed, sizeof r.seed);
    else
        random_bytes_for_seed(r.seed, sizeof r.seed);
    uint8_t bytes[RANDOM_SEED_FILE_SIZE];
    random_seed_encode(&r, bytes);
    int err = security_store_write_kernel(SECURITY_REQUEST_REPLACE, RANDOM_SEED_FILE_NAME,
                                          bytes, sizeof bytes);
    secure_zero(&r, sizeof r);
    secure_zero(bytes, sizeof bytes);
    return err;
}

/* `domain` and seed, hashed: what is mixed in, and what the next seed is
 * made from - two different hashes of it, so the next file says nothing
 * about what went into this start's keys. */
static void derive(const char *domain, size_t domain_size, const uint8_t *seed,
                   const uint8_t *more, size_t more_size, uint8_t out[BLAKE2B_SIZE])
{
    struct blake2b h;
    blake2b_init(&h);
    blake2b_update(&h, domain, domain_size);
    blake2b_update(&h, seed, RANDOM_SEED_BYTES);
    if (more != NULL)
        blake2b_update(&h, more, more_size);
    blake2b_final(&h, out);
    secure_zero(&h, sizeof h);
}

/* ---------------------------------------------------------- loading -- */

/* Errors that may pass if the read is tried again a moment later
 * (accountk's rule for the accounts file, user/programs/accountk/
 * accounts.c "passes"): tried READ_TRIES times, a pause apart that
 * doubles. Any other error is the file's or the volume's. */
#define READ_TRIES              4
#define READ_FIRST_PAUSE_MS     100

static bool may_pass(int err)
{
    return err == -EAGAIN || err == -EBUSY || err == -ETIMEDOUT || err == -EINTR ||
           err == -ENOMEM;
}

/* Read store file `name` of exactly `size` bytes into *data (kmalloc'd):
 * 0, -ENOENT, or another error; a file of another size is read (and then
 * refused by its parser) up to a little more than `size` (a bigger one
 * is -EFBIG: one the volume "won't read" for us, kept aside below). */
static int read_file(const char *name, size_t size, void **data, size_t *got)
{
    uint64_t pause = READ_FIRST_PAUSE_MS;
    int err = 0;
    for (int i = 0; i < READ_TRIES; i++, pause *= 2) {
        if (i > 0)
            thread_sleep_ms(pause);
        *data = NULL;
        *got = 0;
        err = security_store_read(name, size + 1, data, got);
        if (!may_pass(err))
            break;
    }
    return err;
}

/*
 * A file that is there but can't be read (K476): before, it stayed where
 * it was and every start went without a seed, for good. Now it is KEPT
 * ASIDE as NAME.damaged-N (security_store_set_aside, the accounts' rule:
 * renamed, never written over, never deleted; its owner and mode are
 * kept) and a fresh file is written in its place. An error that may pass
 * (no memory now) is not the file's fault: it stays, read again at the
 * next start. Its bytes are never read here, so never logged. True if
 * the place is free for a new file.
 */
static bool keep_aside(const char *name, const char *what, int err)
{
    if (may_pass(err)) {
        klog_warn("Random: the saved %s can't be read now (%s): no seed this start",
                  what, error_name(err));
        return false;
    }
    unsigned number = 0;
    int aside = security_store_set_aside(name, &number);
    if (aside == 0) {
        klog_warn("Random: the saved %s can't be read (%s): kept aside as %s.damaged-%u; "
                  "a fresh one is written", what, error_name(err), name, number);
        return true;
    }
    if (aside == -ENOENT)
        return true;                    /* (gone meanwhile: out of the way) */
    klog_warn("Random: the saved %s can't be read (%s) nor kept aside (%s): it stays; "
              "no seed this start", what, error_name(err), error_name(aside));
    return false;
}

static uint32_t state_of(enum random_seed_verdict v)
{
    switch (v) {
    case RANDOM_SEED_COUNT:         return HWINFO_RANDOM_SEED_COUNTED;
    case RANDOM_SEED_NOT_CLEAN:     return HWINFO_RANDOM_SEED_NOT_CLEAN;
    case RANDOM_SEED_OTHER_MACHINE: return HWINFO_RANDOM_SEED_OTHER_MACHINE;
    case RANDOM_SEED_SEEN_BEFORE:   return HWINFO_RANDOM_SEED_SEEN_BEFORE;
    }
    return HWINFO_RANDOM_SEED_NOT_CLEAN;
}

/* seed_mutex held. */
static uint32_t load_locked(void)
{
    const void *volume = NULL;
    if (!security_store_writable(&volume)) {
        if (volume == NULL)
            return HWINFO_RANDOM_SEED_NOT_YET;  /* (detached meanwhile) */
        /* A read-only system volume: no seed is kept, and none read -
         * one that can't be replaced can't be trusted. */
        if (!told_read_only)
            klog_info("Random: no saved seed: the system volume takes no writes");
        told_read_only = true;
        loaded_volume = NULL;
        set_state(HWINFO_RANDOM_SEED_READ_ONLY, false, false);
        return HWINFO_RANDOM_SEED_READ_ONLY;
    }

    /* The ledger: what has been read on this volume before. */
    struct random_seed_ledger ledger = { 0 };
    bool have_ledger = false, ledger_damaged = false;
    void *data;
    size_t size;
    int err = read_file(RANDOM_SEED_LEDGER_NAME, RANDOM_SEED_LEDGER_SIZE, &data, &size);
    if (err == 0) {
        have_ledger = random_seed_ledger_parse(data, size, &ledger) == RANDOM_SEED_PARSED;
        ledger_damaged = !have_ledger;
        kfree(data);
    } else if (err != -ENOENT) {
        /* Kept aside: as good as none - the seed is mixed in, not counted. */
        if (!keep_aside(RANDOM_SEED_LEDGER_NAME, "seed's ledger", err)) {
            set_state(HWINFO_RANDOM_SEED_UNREADABLE, false, false);
            return HWINFO_RANDOM_SEED_UNREADABLE;
        }
    }

    /* The seed. */
    struct random_seed_record old;
    bool have_seed = false, unreadable = false;
    enum random_seed_parse parsed = RANDOM_SEED_BAD_SIZE;
    err = read_file(RANDOM_SEED_FILE_NAME, RANDOM_SEED_FILE_SIZE, &data, &size);
    if (err == 0) {
        parsed = random_seed_parse(data, size, &old);
        have_seed = parsed == RANDOM_SEED_PARSED;
        secure_zero(data, size);
        kfree(data);
    } else if (err != -ENOENT) {
        /* Kept aside: none this start, and a fresh one for the next. */
        if (!keep_aside(RANDOM_SEED_FILE_NAME, "seed", err)) {
            set_state(HWINFO_RANDOM_SEED_UNREADABLE, false, false);
            return HWINFO_RANDOM_SEED_UNREADABLE;
        }
        unreadable = true;
    }
    bool damaged = err == 0 && !have_seed;

    uint8_t machine[RANDOM_SEED_MACHINE];
    machine_locked(machine);
    enum random_seed_verdict verdict = RANDOM_SEED_SEEN_BEFORE;
    uint64_t consumed = have_ledger ? ledger.consumed : 0;
    if (have_seed) {
        verdict = random_seed_judge(&old, have_ledger ? &ledger : NULL, machine);
        if (old.generation > consumed)
            consumed = old.generation;
    }
    if (consumed >= UINT64_MAX - 2)
        consumed = 0;                   /* (a hostile number: start over)  */

    /* Replace both before anything is made from it: the ledger first (a
     * cut after it leaves the old seed marked as read: mixed in only at
     * the next start, never counted twice), then a new seed. */
    int replaced = 0;
    if (!have_ledger || consumed != ledger.consumed)
        replaced = write_ledger(consumed);
    uint8_t material[BLAKE2B_SIZE];
    if (replaced == 0) {
        uint8_t next[BLAKE2B_SIZE], fresh[RANDOM_SEED_BYTES];
        random_bytes_for_seed(fresh, sizeof fresh);
        if (have_seed) {
            static const char next_domain[] = "Kovalen saved seed: the next one";
            derive(next_domain, sizeof next_domain, old.seed, fresh, sizeof fresh, next);
        } else {
            memcpy(next, fresh, sizeof fresh);
        }
        replaced = write_seed(RANDOM_SEED_ORIGIN_BOOT, consumed + 1, next);
        secure_zero(next, sizeof next);
        secure_zero(fresh, sizeof fresh);
    }
    if (replaced == 0) {
        loaded_volume = volume;
        next_generation = consumed + 2;
    } else {
        loaded_volume = NULL;           /* not known: no saves to it */
    }

    uint32_t result;
    bool count = false;
    if (have_seed) {
        static const char mix_domain[] = "Kovalen saved seed: mixed in";
        derive(mix_domain, sizeof mix_domain, old.seed, NULL, 0, material);
        count = replaced == 0 && verdict == RANDOM_SEED_COUNT;
        result = replaced != 0 ? HWINFO_RANDOM_SEED_NOT_REPLACED : state_of(verdict);
        random_add_seed(material, RANDOM_SEED_BYTES, count);
        secure_zero(material, sizeof material);
        secure_zero(&old, sizeof old);
    } else {
        result = unreadable ? HWINFO_RANDOM_SEED_UNREADABLE
               : damaged    ? HWINFO_RANDOM_SEED_DAMAGED
                            : HWINFO_RANDOM_SEED_NONE;
    }
    set_state(result, have_seed, count);

    if (ledger_damaged)
        klog_warn("Random: the saved seed's ledger was damaged; made again (the seed is not "
                  "counted this start)");
    if (damaged)
        klog_warn("Random: the saved seed was refused (%s) and replaced",
                  random_seed_parse_name(parsed));
    if (replaced != 0)
        klog_warn("Random: can't replace the saved seed (%s)%s", error_name(replaced),
                  have_seed ? ": it is mixed in, not counted" : "");
    else if (have_seed)
        klog_ok("Random: the saved seed was mixed in%s%s",
                count ? " and counted" : ", not counted: ",
                count ? "" : random_seed_verdict_name(verdict));
    else if (!damaged && !unreadable)
        klog_info("Random: no saved seed yet on this volume; one is kept from now on");
    return result;
}

uint32_t random_seed_load_now(void)
{
    mutex_lock(&seed_mutex);
    uint32_t r = load_locked();
    mutex_unlock(&seed_mutex);
    return r;
}

/* ----------------------------------------------------------- saving -- */

static int save_locked(uint32_t origin)
{
    const void *volume = NULL;
    if (!security_store_writable(&volume))
        return volume == NULL ? -ENOENT : -EROFS;
    if (volume != loaded_volume || next_generation == 0)
        return -ESRCH;
    int err = write_seed(origin, next_generation, NULL);
    if (err == 0)
        next_generation++;
    uint64_t flags = spin_lock_irqsave(&report_lock);
    if (err == 0) {
        saves++;
        saved_ms = timer_uptime_ms();
    }
    save_error = err;
    spin_unlock_irqrestore(&report_lock, flags);
    return err;
}

int random_seed_save_now(uint32_t origin)
{
    if (origin != RANDOM_SEED_ORIGIN_PERIODIC && origin != RANDOM_SEED_ORIGIN_SHUTDOWN)
        return -EINVAL;
    mutex_lock(&seed_mutex);
    int err = save_locked(origin);
    mutex_unlock(&seed_mutex);
    return err;
}

/* ----------------------------------------------------------- keeper -- */

static int keeper_thread(void *unused)
{
    (void)unused;
    cred_set_current(CRED_ROOT);        /* the store is the system's */
    uint64_t next_save = timer_uptime_ms() + RANDOM_SEED_SAVE_MS;
    for (;;) {
        uint64_t now = timer_uptime_ms();
        semaphore_down_timeout(&wake, next_save > now ? next_save - now : 1);
        if (__atomic_exchange_n(&attach_pending, false, __ATOMIC_ACQ_REL)) {
            mutex_lock(&seed_mutex);
            const void *volume = NULL;
            security_store_writable(&volume);
            /* The same volume again (the encrypted homes, locked at a
             * logout, open again): loaded already this start. */
            if (volume == NULL || volume != loaded_volume)
                load_locked();
            mutex_unlock(&seed_mutex);
        }
        if (timer_uptime_ms() >= next_save) {
            next_save = timer_uptime_ms() + RANDOM_SEED_SAVE_MS;
            if (random_ready()) {
                int err = random_seed_save_now(RANDOM_SEED_ORIGIN_PERIODIC);
                if (err < 0 && err != -ENOENT && err != -EROFS && err != -ESRCH)
                    klog_warn("Random: can't save the seed (%s)", error_name(err));
            }
        }
    }
    return 0;
}

void random_seed_start(void)
{
    if (__atomic_exchange_n(&started, true, __ATOMIC_ACQ_REL))
        return;
    struct thread *t = thread_create("random seed", keeper_thread, NULL);
    if (t == NULL) {
        klog_warn("Random: no thread to keep the saved seed: none this start");
        __atomic_store_n(&started, false, __ATOMIC_RELEASE);
        return;
    }
    thread_detach(t);
    /* The store may be there already (mounted before this ran). */
    const void *volume = NULL;
    security_store_writable(&volume);
    if (volume != NULL) {
        __atomic_store_n(&attach_pending, true, __ATOMIC_RELEASE);
        semaphore_up(&wake);
    }
}

void random_seed_store_attached(void)
{
    if (!__atomic_load_n(&started, __ATOMIC_ACQUIRE))
        return;
    __atomic_store_n(&attach_pending, true, __ATOMIC_RELEASE);
    semaphore_up(&wake);
}

void random_seed_shutdown(void)
{
    if (!__atomic_load_n(&started, __ATOMIC_ACQUIRE))
        return;
    int err = random_seed_save_now(RANDOM_SEED_ORIGIN_SHUTDOWN);
    if (err == 0)
        klog_info("Random: the seed was saved for the next start");
    else if (err != -ENOENT && err != -EROFS && err != -ESRCH)
        klog_warn("Random: can't save the seed at shutdown (%s)", error_name(err));
}

void random_seed_test_reset(const uint8_t *machine)
{
    mutex_lock(&seed_mutex);
    loaded_volume = NULL;
    next_generation = 0;
    told_read_only = false;
    if (machine != NULL) {
        memcpy(machine_id, machine, sizeof machine_id);
        machine_known = true;
    } else {
        machine_known = false;
    }
    mutex_unlock(&seed_mutex);
    uint64_t flags = spin_lock_irqsave(&report_lock);
    state = HWINFO_RANDOM_SEED_NOT_YET;
    mixed = counted = false;
    saves = 0;
    saved_ms = 0;
    save_error = 0;
    spin_unlock_irqrestore(&report_lock, flags);
}

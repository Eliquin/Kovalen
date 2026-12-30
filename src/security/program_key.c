/*
 * program_key.c - the boot image's programs' keys (K814). See
 * program_key.h for what the key is, who gets it and why.
 *
 * One mutex (key_mutex) covers the master: a load and a first save never
 * run at once, and two callers never make two different masters. It is
 * taken before the store's own writer mutex, never inside it (the random
 * seed's order, random_seed.c).
 */
#include "security/program_key.h"
#include "security/security.h"
#include "lib/random.h"
#include "lib/sha256.h"
#include "lib/string.h"
#include "lib/klog.h"
#include "lib/errno.h"
#include "mm/kheap.h"
#include "sync/mutex.h"

static struct mutex key_mutex = MUTEX_INIT(key_mutex, "program key");

/* Under key_mutex. */
static bool    boot_made;                       /* boot_master holds one   */
static uint8_t boot_master[PROGRAM_KEY_SIZE];   /* this boot's own         */
static bool    loaded;                          /* loaded_master is the store's */
static uint64_t loaded_generation;              /* ... of this attach      */
static uint8_t loaded_master[PROGRAM_KEY_SIZE];
static bool    told_unsaved;
static int     told_read_error;                 /* the last one logged     */

/* How long a first master waits for the random generator (a key made
 * before it is ready would be guessable): then -EAGAIN. */
#define READY_WAIT_MS 2000

static const char hex_digits[] = "0123456789abcdef";

static void encode(const uint8_t master[PROGRAM_KEY_SIZE], char out[PROGRAM_KEY_FILE_SIZE])
{
    size_t n = sizeof PROGRAM_KEY_MAGIC - 1;
    memcpy(out, PROGRAM_KEY_MAGIC, n);
    for (size_t i = 0; i < PROGRAM_KEY_SIZE; i++) {
        out[n++] = hex_digits[master[i] >> 4];
        out[n++] = hex_digits[master[i] & 15];
    }
    out[n] = '\n';
}

static int hex_value(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    return -1;                          /* upper case too: one spelling only */
}

/* Strictly the file encode() writes, and nothing else. */
static bool parse(const char *data, size_t size, uint8_t master[PROGRAM_KEY_SIZE])
{
    size_t n = sizeof PROGRAM_KEY_MAGIC - 1;
    if (size != PROGRAM_KEY_FILE_SIZE || memcmp(data, PROGRAM_KEY_MAGIC, n) != 0 ||
        data[size - 1] != '\n')
        return false;
    for (size_t i = 0; i < PROGRAM_KEY_SIZE; i++) {
        int hi = hex_value(data[n + 2 * i]), lo = hex_value(data[n + 2 * i + 1]);
        if (hi < 0 || lo < 0)
            return false;
        master[i] = (uint8_t)(hi << 4 | lo);
    }
    return true;
}

/* An error that may pass if asked again a moment later (the random
 * seed's rule): not the file's fault. */
static bool may_pass(int err)
{
    return err == -EAGAIN || err == -EBUSY || err == -ETIMEDOUT || err == -EINTR ||
           err == -ENOMEM;
}

/* key_mutex held. This boot's own master, made once. */
static int boot_master_locked(void)
{
    if (boot_made)
        return 0;
    int err = random_bytes_secure(boot_master, sizeof boot_master, READY_WAIT_MS);
    if (err < 0)
        return err == -EAGAIN ? -EAGAIN : err;
    boot_made = true;
    return 0;
}

/* key_mutex held. The master to use now, into `out`. */
static int master_locked(uint8_t out[PROGRAM_KEY_SIZE])
{
    /* The generation first: an attach after it makes it differ, so a
     * master read before an attach is never taken for the new store's. */
    uint64_t generation = security_store_generation();
    const void *volume = NULL;
    bool writable = security_store_writable(&volume);
    if (volume != NULL && loaded && generation == loaded_generation) {
        memcpy(out, loaded_master, PROGRAM_KEY_SIZE);
        return 0;
    }
    int err = boot_master_locked();
    if (err < 0)
        return err;
    if (volume == NULL) {               /* no store: homes in RAM */
        memcpy(out, boot_master, PROGRAM_KEY_SIZE);
        return 0;
    }

    void *data = NULL;
    size_t size = 0;
    err = security_store_read(PROGRAM_KEY_FILE, PROGRAM_KEY_FILE_SIZE + 1, &data, &size);
    if (err == 0) {
        uint8_t master[PROGRAM_KEY_SIZE];
        bool whole = parse(data, size, master);
        secure_zero(data, size);
        kfree(data);
        /* A first save cut before its rename was read as NAME.new: it
         * becomes the file if whole, else it is kept aside (1). */
        unsigned number = 0;
        int settled = security_store_settle(PROGRAM_KEY_FILE, whole, &number);
        if (whole) {
            memcpy(loaded_master, master, PROGRAM_KEY_SIZE);
            secure_zero(master, sizeof master);
            loaded = true;
            loaded_generation = generation;
            memcpy(out, loaded_master, PROGRAM_KEY_SIZE);
            return 0;
        }
        if (settled != 1) {
            /* The file itself is damaged: kept aside, never written over
             * (what was sealed with it is refused from now on). */
            int aside = security_store_set_aside(PROGRAM_KEY_FILE, &number);
            if (aside < 0 && aside != -ENOENT) {
                klog_warn("Program keys: the saved master is damaged and can't be kept "
                          "aside (%s): this boot's own is used, not saved",
                          error_name(aside));
                memcpy(out, boot_master, PROGRAM_KEY_SIZE);
                return 0;
            }
            klog_warn("Program keys: the saved master was damaged: kept aside as %s.damaged-%u;"
                      " what was sealed with it is refused", PROGRAM_KEY_FILE, number);
        }
    } else if (may_pass(err)) {
        return -EAGAIN;                 /* asked again: never a new master */
    } else if (err != -ENOENT && err != -EFBIG && err != -EISDIR) {
        /* Not read (-EIO, ...): perhaps a moment's trouble, perhaps not -
         * the file itself isn't known to be wrong, so it is never set
         * aside or replaced for it (the review of K814): refused, and
         * read again at the next call. */
        if (err != told_read_error)
            klog_warn("Program keys: the saved master can't be read (%s): no key until it "
                      "can", error_name(err));
        told_read_error = err;
        return err;
    } else if (err != -ENOENT) {
        /* Too big for one, or a folder in its place: not a master. */
        unsigned number = 0;
        int aside = security_store_set_aside(PROGRAM_KEY_FILE, &number);
        if (aside < 0 && aside != -ENOENT) {
            klog_warn("Program keys: the saved master isn't one (%s) and can't be kept aside (%s): "
                      "this boot's own is used, not saved", error_name(err), error_name(aside));
            memcpy(out, boot_master, PROGRAM_KEY_SIZE);
            return 0;
        }
        klog_warn("Program keys: the saved master isn't one (%s): kept aside as "
                  "%s.damaged-%u", error_name(err), PROGRAM_KEY_FILE, number);
    }

    /* None on this store (now): this boot's own is kept there, so what
     * was sealed with it so far still opens. */
    if (!writable) {
        if (!told_unsaved)
            klog_info("Program keys: the system volume takes no writes: this boot's master "
                      "is used and not kept");
        told_unsaved = true;
        memcpy(out, boot_master, PROGRAM_KEY_SIZE);
        return 0;
    }
    char text[PROGRAM_KEY_FILE_SIZE];
    encode(boot_master, text);
    err = security_store_write_kernel(SECURITY_REQUEST_REPLACE, PROGRAM_KEY_FILE, text,
                                      sizeof text);
    secure_zero(text, sizeof text);
    if (err < 0) {
        /* Not loaded: the next call tries the save again, with the same
         * master (boot_master never changes). */
        klog_warn("Program keys: can't keep the master (%s): what is sealed now is refused "
                  "after a restart", error_name(err));
        memcpy(out, boot_master, PROGRAM_KEY_SIZE);
        return 0;
    }
    memcpy(loaded_master, boot_master, PROGRAM_KEY_SIZE);
    loaded = true;
    loaded_generation = generation;
    memcpy(out, loaded_master, PROGRAM_KEY_SIZE);
    return 0;
}

int program_key_for(uint32_t uid, uint32_t agent, bool system_program, const char *path,
                    uint8_t out[PROGRAM_KEY_SIZE])
{
    if (agent != 0)
        return -EACCES;                 /* the seal keeps agents out */
    if (!system_program || path == NULL || strncmp(path, "/bin/", 5) != 0)
        return -EPERM;                  /* only a path that IS the program */
    size_t path_size = strlen(path) + 1;
    static const char domain[] = "Kovalen program key 1";      /* with its 0 */
    size_t size = sizeof domain + sizeof uid + path_size;
    uint8_t *message = kmalloc(size);
    if (message == NULL)
        return -ENOMEM;
    memcpy(message, domain, sizeof domain);
    for (size_t i = 0; i < sizeof uid; i++)
        message[sizeof domain + i] = (uint8_t)(uid >> (8 * i));     /* little-endian */
    memcpy(message + sizeof domain + sizeof uid, path, path_size);

    uint8_t master[PROGRAM_KEY_SIZE];
    mutex_lock(&key_mutex);
    int err = master_locked(master);
    mutex_unlock(&key_mutex);
    if (err == 0)
        hmac_sha256(master, sizeof master, message, size, out);
    secure_zero(master, sizeof master);
    kfree(message);
    return err;
}

void program_key_test_reset(uint8_t saved_boot[PROGRAM_KEY_SIZE], bool *had_boot)
{
    mutex_lock(&key_mutex);
    if (saved_boot != NULL) {
        memcpy(saved_boot, boot_master, PROGRAM_KEY_SIZE);
        *had_boot = boot_made;
        boot_made = false;
        secure_zero(boot_master, sizeof boot_master);
    }
    loaded = false;
    secure_zero(loaded_master, sizeof loaded_master);
    told_unsaved = false;
    told_read_error = 0;
    mutex_unlock(&key_mutex);
}

void program_key_test_restore_boot(const uint8_t saved_boot[PROGRAM_KEY_SIZE], bool had_boot)
{
    mutex_lock(&key_mutex);
    memcpy(boot_master, saved_boot, PROGRAM_KEY_SIZE);
    boot_made = had_boot;
    loaded = false;
    mutex_unlock(&key_mutex);
}

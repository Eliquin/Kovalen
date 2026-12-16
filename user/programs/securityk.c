/*
 * securityk - the protected security service (S4; src/security/).
 *
 * initk starts it from the boot image at boot (res/services/securityk.conf),
 * as its own service account `securityk` (uid 102, K142) - the store
 * folder Kovalen/System is that account's, so it needs nothing of root's -
 * and the kernel marks it PROTECTED: no program - root's included - can end it,
 * and it is the only program the kernel lets change the security store
 * (Kovalen/System on the system disk: the accounts, the execution policy,
 * the security log). If it crashes, the session's keeper starts it again;
 * if it keeps crashing, the kernel does its work itself and says so.
 *
 * Its job is small on purpose - a service that is hard to get wrong:
 * it asks the kernel for work (SECURITY_SERVICE_WAIT) and does it.
 *   REPLACE  write a whole file atomically: NAME.new, synced to the disk,
 *            then put in NAME's place in one step (file_replace), so a
 *            crash leaves the old file or the new one, never half of one.
 *            A NAME.new a crash leaves is dealt with by the kernel at the
 *            next attach of the store (security/store.c, G8).
 *   APPEND   add lines to one of the store's logs (security.log,
 *            reports.log, an agent's agent-UID-NAME.log); at
 *            SECURITY_LOG_ROTATE bytes the log is rotated first, keeping
 *            SECURITY_LOG_KEEP old copies (.old, .old.2, ...).
 * Every request is answered (SECURITY_SERVICE_DONE) with 0 or the error.
 *
 * Started by hand (`run securityk`) it is not the protected service: the
 * kernel refuses it every request, and it says so and stops.
 *
 * TEST MODES (debt K58). The kernel's tests must see what happens when the
 * service misbehaves, so it can be told to on its command line:
 *   --test-stall  take the first request and never answer it (the
 *                 kernel's 5 s deadline, stopping the service, writing
 *                 the file itself, starting the service again);
 *   --test-crash  crash at once (restarting after a crash, and giving up
 *                 after three in a minute).
 * Only the kernel chooses the protected copy's command line, and only its
 * tests (security_test.c, through security_service_test_keep) pass
 * these; a copy started by hand in a test mode harms nobody but itself.
 */
#include "kovalen.h"
#include "security.h"

static struct security_request request;

/* Write all of `size` bytes, or the error. */
static int write_all(int handle, const void *data, size_t size)
{
    const uint8_t *p = data;
    while (size > 0) {
        long n = file_write(handle, p, size);
        if (n < 0)
            return (int)n;
        if (n == 0)
            return -ENOSPC;
        p += n;
        size -= (size_t)n;
    }
    return 0;
}

/* NAME's new content: NAME.new written and synced, then in NAME's place
 * in one step (file_replace): a power cut leaves the whole old store file
 * or the whole new one, never none and never a short one. (The kernel
 * still reads NAME.new when NAME is missing: what builds before
 * file_replace could leave, deleting NAME before the rename.) */
static int replace(const char *path, const void *data, size_t size)
{
    char temporary[FILE_PATH_MAX];
    if ((size_t)snprintf(temporary, sizeof temporary, "%s.new", path) >= sizeof temporary)
        return -ENAMETOOLONG;
    int h = file_open(temporary, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
    if (h < 0)
        return h;
    int err = write_all(h, data, size);
    /* On the disk before the name is its: else the replace can reach the
     * disk before the data, and a power cut leaves a short file. */
    if (err == 0)
        err = file_sync(h);
    int closed = handle_close(h);
    if (err == 0)
        err = closed;
    /* Saved only once on the disk (file_replace returns then): a disk
     * that lost the writes fails the change instead of letting it vanish
     * at the next boot. */
    if (err == 0)
        err = file_replace(temporary, path);
    if (err < 0)
        file_delete(temporary);
    return err;
}

/* `securityk --selftest save PATH N`: store content made from N (the same
 * N, the same bytes) saved to PATH with replace() above, as a store file
 * is - for the kernel's power-cut test (src/proc/safe_save_test.c). */
static int save_only(const char *path, const char *number)
{
    static uint8_t data[24 * 1024];
    uint32_t x = 2166136261u;
    for (const char *c = number; *c; c++)
        x = (x ^ (uint8_t)*c) * 16777619u;
    size_t size = 9000 + x % 12000;
    for (size_t i = 0; i < size; i++) {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        data[i] = (uint8_t)x;
    }
    int err = replace(path, data, size);
    if (err < 0)
        printf("securityk: saving %s: %s\n", path, error_name(err));
    return err < 0 ? 1 : 0;
}

/* The name of old copy `n` of `path`: 1 is PATH.old, n > 1 PATH.old.N
 * (abi/security.h, APPEND). False if it doesn't fit. */
static bool old_copy(const char *path, unsigned n, char *out)
{
    size_t len = n == 1 ? (size_t)snprintf(out, FILE_PATH_MAX, "%s.old", path)
                        : (size_t)snprintf(out, FILE_PATH_MAX, "%s.old.%u", path, n);
    return len < FILE_PATH_MAX;
}

/* PATH grown past SECURITY_LOG_ROTATE: each old copy one older (the
 * oldest goes), PATH the newest old copy. Each step one rename, so a
 * power cut in between loses no line (at worst a copy's name is free).
 * Errors are not fatal: the append goes on, into PATH as it is. */
static void rotate(const char *path)
{
    char from[FILE_PATH_MAX], to[FILE_PATH_MAX];
    if (!old_copy(path, SECURITY_LOG_KEEP, to))
        return;
    file_delete(to);
    for (unsigned n = SECURITY_LOG_KEEP; n > 1; n--) {
        if (!old_copy(path, n - 1, from) || !old_copy(path, n, to))
            return;
        file_rename(from, to);          /* -ENOENT: not that many yet */
    }
    if (old_copy(path, 1, to))
        file_rename(path, to);
}

static int append(const char *path, const void *data, size_t size)
{
    struct file_info info;
    if (file_stat(path, &info) == 0 && info.size >= SECURITY_LOG_ROTATE)
        rotate(path);
    int h = file_open(path, FILE_WRITE | FILE_CREATE | FILE_APPEND);
    if (h < 0)
        return h;
    int err = write_all(h, data, size);
    handle_close(h);
    int synced = fs_sync_path(path);
    return err < 0 ? err : synced;
}

int main(int argc, char **argv)
{
    if (argc == 5 && strcmp(argv[1], "--selftest") == 0 && strcmp(argv[2], "save") == 0)
        return save_only(argv[3], argv[4]);
    bool stall = argc > 1 && strcmp(argv[1], "--test-stall") == 0;
    if (argc > 1 && strcmp(argv[1], "--test-crash") == 0)
        __builtin_trap();               /* an invalid instruction: a crash */
    for (;;) {
        long r = security_service_wait(&request, 60000);
        if (r == -EPERM) {
            printf("securityk: only the session starts the security service; "
                   "this copy is not it\n");
            return 1;
        }
        if (r == -EINTR)
            return 0;                   /* the kernel is stopping us */
        if (r == 0)
            continue;                   /* timed out: ask again */
        if (r < 0) {
            sleep_ms(100);              /* out of memory, say: don't spin */
            continue;
        }
        if (stall) {
            /* Never answer: wait until the kernel stops us. */
            for (;;)
                sleep_ms(1000);
        }
        if (request.size > sizeof request.data) {
            security_service_done(request.id, -EINVAL);
            continue;
        }
        request.path[sizeof request.path - 1] = '\0';
        int result;
        switch (request.kind) {
        case SECURITY_REQUEST_REPLACE:
            result = replace(request.path, request.data, request.size);
            break;
        case SECURITY_REQUEST_APPEND:
            result = append(request.path, request.data, request.size);
            break;
        default:
            result = -EINVAL;
            break;
        }
        security_service_done(request.id, result);
    }
}

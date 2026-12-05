/*
 * securityd - the protected security service (S4; src/security/).
 *
 * The session starts it from the boot image at boot, as root, and the
 * kernel marks it PROTECTED: no program - root's included - can end it,
 * and it is the only program the kernel lets change the security store
 * (LearnOS/System on the system disk: the accounts, the execution policy,
 * the security log). If it crashes, the session's keeper starts it again;
 * if it keeps crashing, the kernel does its work itself and says so.
 *
 * Its job is small on purpose - a service that is hard to get wrong:
 * it asks the kernel for work (SECURITY_SERVICE_WAIT) and does it.
 *   REPLACE  write a whole file atomically: NAME.new, then rename over
 *            NAME, so a crash leaves the old file or the new one, never
 *            half of one. (FAT can't rename over a file: NAME goes first;
 *            a crash right then leaves NAME.new, which the kernel reads.)
 *   APPEND   add lines to the security log; at SECURITY_LOG_ROTATE
 *            bytes the log becomes security.log.old first.
 * Every request is answered (SECURITY_SERVICE_DONE) with 0 or the error.
 *
 * Started by hand (`run securityd`) it is not the protected service: the
 * kernel refuses it every request, and it says so and stops.
 */
#include "learnos.h"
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

static int replace(const char *path, const void *data, size_t size)
{
    char temporary[FILE_PATH_MAX];
    if ((size_t)snprintf(temporary, sizeof temporary, "%s.new", path) >= sizeof temporary)
        return -ENAMETOOLONG;
    int h = file_open(temporary, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
    if (h < 0)
        return h;
    int err = write_all(h, data, size);
    handle_close(h);
    if (err == 0) {
        int gone = file_delete(path);
        if (gone < 0 && gone != -ENOENT)
            err = gone;
    }
    if (err == 0)
        err = file_rename(temporary, path);
    if (err < 0)
        file_delete(temporary);
    fs_sync();
    return err;
}

static int append(const char *path, const void *data, size_t size)
{
    struct file_info info;
    if (file_stat(path, &info) == 0 && info.size >= SECURITY_LOG_ROTATE) {
        char old[FILE_PATH_MAX];
        if ((size_t)snprintf(old, sizeof old, "%s.old", path) < sizeof old) {
            file_delete(old);
            file_rename(path, old);
        }
    }
    int h = file_open(path, FILE_WRITE | FILE_CREATE | FILE_APPEND);
    if (h < 0)
        return h;
    int err = write_all(h, data, size);
    handle_close(h);
    fs_sync();
    return err;
}

int main(int argc, char **argv)
{
    (void)argc; (void)argv;
    for (;;) {
        long r = security_service_wait(&request, 60000);
        if (r == -EPERM) {
            printf("securityd: only the session starts the security service; "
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

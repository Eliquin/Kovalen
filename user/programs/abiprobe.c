/*
 * abiprobe - the app interface's version 1, as a program built for it
 * sees it (G4; docs/APPS-SDK.md section 1). The kernel test
 * `abi_v1_programs_still_work` runs it on every test run.
 *
 * WHY: v1.lock freezes the numbers and the layouts, but not what the
 * calls DO. This program checks the basic behaviour of the calls every
 * app relies on - results, errors, what a structure comes back with - so
 * a kernel change that keeps the numbers but changes the contract fails
 * here. RULE: checks are only ever ADDED to this file (a new one for a
 * contract that was always promised, or for an addition); an existing
 * check changes only with a new interface version.
 *
 * Exit code: the number of failed checks (0: all passed).
 */
#include "kovalen.h"

static int failures;

#define CHECK(cond)                                                             \
    do {                                                                        \
        if (!(cond)) {                                                          \
            printf("abiprobe: FAILED line %d: %s\n", __LINE__, #cond);          \
            failures++;                                                         \
        }                                                                       \
    } while (0)

#define PROBE_FILE "/tmp/abiprobe.txt"

static volatile uint32_t futex_word;

static int thread_body(void *arg)
{
    __atomic_store_n(&futex_word, 1, __ATOMIC_RELEASE);
    futex_wake(&futex_word, 1);
    return (int)(intptr_t)arg + 1;
}

int main(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    /* Processes and time. */
    CHECK(getpid() > 0);
    uint64_t t0 = uptime_ns();
    CHECK(sleep_ms(2) == 0);
    CHECK(uptime_ns() - t0 >= 2000000);

    /* Files: create, write, read back, stat, errors. */
    int h = file_open(PROBE_FILE, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
    CHECK(h >= 0);
    CHECK(file_write(h, "abiprobe", 8) == 8);
    CHECK(handle_close(h) == 0);
    CHECK(handle_close(h) == -EBADF);                    /* closed is gone */
    h = file_open(PROBE_FILE, FILE_READ);
    char buf[16];
    CHECK(h >= 0 && file_read(h, buf, sizeof buf) == 8 && memcmp(buf, "abiprobe", 8) == 0);
    CHECK(file_read(h, buf, sizeof buf) == 0);           /* the end */
    CHECK(file_seek(h, 3, 0) == 3);
    CHECK(file_write(h, "x", 1) == -EPERM);              /* opened for reading */
    handle_close(h);
    struct file_info info;
    CHECK(file_stat(PROBE_FILE, &info) == 0 && info.type == FILE_TYPE_FILE && info.size == 8);
    CHECK(file_delete(PROBE_FILE) == 0);
    CHECK(file_stat(PROBE_FILE, &info) == -ENOENT);
    CHECK(file_open("/no/such/thing", FILE_READ) == -ENOENT);
    CHECK(file_read(9999, buf, 1) == -EBADF);

    /* Memory: map, use, protect, unmap; bad arguments. */
    int err = 0;
    uint8_t *m = memory_map(8192, &err);
    CHECK(m != NULL && err == 0);
    if (m != NULL) {
        m[0] = 1;
        m[8191] = 2;
        CHECK(m[0] == 1 && m[8191] == 2);
        CHECK(memory_protect(m, 4096, MEMORY_READ) == 0);
        CHECK(memory_unmap(m) == 0);
    }
    CHECK(memory_protect((void *)0x1001, 4096, MEMORY_READ) == -EINVAL);   /* unaligned */

    /* Pipes. */
    int ends[2];
    CHECK(pipe_create(ends, 0) == 0);
    CHECK(file_write(ends[1], "pq", 2) == 2);
    CHECK(file_read(ends[0], buf, 2) == 2 && buf[0] == 'p' && buf[1] == 'q');
    handle_close(ends[1]);
    CHECK(file_read(ends[0], buf, 1) == 0);              /* writer gone: the end */
    handle_close(ends[0]);

    /* Threads and futexes. */
    thread_t t;
    CHECK(thread_create(&t, thread_body, (void *)(intptr_t)41) == 0);
    while (__atomic_load_n(&futex_word, __ATOMIC_ACQUIRE) == 0)
        futex_wait(&futex_word, 0, 1000);
    int code = 0;
    CHECK(thread_join(t, &code) == 0 && code == 42);

    /* Children: spawn, wait, exit codes. */
    const char *hello[] = { "hello" };
    int64_t pid = spawn("hello", hello, 1);
    CHECK(pid > 0);
    code = -1;
    CHECK(wait_child(pid, &code) == pid && code == 0);
    CHECK(spawn("no-such-program", hello, 1) == -ENOENT);
    CHECK(wait_child(pid, &code) == -ECHILD);            /* collected once */

    /* Random bytes: some, and the limit. */
    uint8_t r1[32], r2[32];
    CHECK(socket_random(r1, sizeof r1) == 0 && socket_random(r2, sizeof r2) == 0);
    CHECK(memcmp(r1, r2, sizeof r1) != 0);
    CHECK(socket_random(r1, SOCKET_RANDOM_MAX + 1) == -EINVAL);

    /* Version 1 of HWINFO_SYSTEM: the size it knew, answered as such. */
    static uint8_t sys[HWINFO_SYSTEM_V1_SIZE];
    CHECK(hwinfo(HWINFO_SYSTEM, sys, sizeof sys, 0) >= 0);
    CHECK(((struct hwinfo_header *)sys)->version == 1);

    if (failures == 0)
        printf("abiprobe: version 1 behaves as promised\n");
    return failures;
}

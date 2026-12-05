/*
 * sectest - execution control (S3) and the security log, from a program.
 *
 *   sectest              the checks; exit code = the number of failures
 *   sectest exec-mapped  run code from SYS_MEMORY_MAP memory (must crash)
 *   sectest exec-shared  run code from shared memory (must crash)
 *
 * The kernel tests (src/security/security_test.c) run it as `ktuser` and
 * as root. What a malicious or buggy program might try (PLAN.md section
 * 5, threat 3): put a program somewhere it can write - /tmp - and start
 * it; ask whether it may; allow its own folder; read the security log;
 * write executable code into memory and jump to it. Only root may change
 * where programs come from, and nothing at all runs from memory a program
 * wrote.
 */
#include "learnos.h"
#include "security.h"

static int failures;

#define EXPECT(call, expected)                                                 \
    do {                                                                       \
        int64_t got_ = (int64_t)(call);                                        \
        if (got_ != (int64_t)(expected)) {                                     \
            printf("sectest: FAILED line %d: %s = %ld, expected %ld\n",        \
                   __LINE__, #call, (long)got_, (long)(expected));             \
            failures++;                                                        \
        }                                                                      \
    } while (0)

static uint8_t image[1u << 20];

/* /bin/hello copied to `to`, rwxr-xr-x: a real program, in a place
 * programs may not run from. 0 or an error. */
static int copy_hello(const char *to)
{
    int in = file_open("/bin/hello", FILE_READ);
    if (in < 0)
        return in;
    long size = file_read(in, image, sizeof image);
    handle_close(in);
    if (size <= 0)
        return size < 0 ? (int)size : -EIO;
    int out = file_open(to, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
    if (out < 0)
        return out;
    long written = file_write(out, image, (size_t)size);
    handle_close(out);
    if (written != size)
        return written < 0 ? (int)written : -EIO;
    return file_chmod(to, 0755);
}

/* Run `program` and wait: its exit code, or the spawn error. */
static int64_t run(const char *program)
{
    const char *argv[] = { program };
    int64_t pid = spawn(program, argv, 1);
    if (pid < 0)
        return pid;
    int code = -1;
    wait_child(pid, &code);
    return code;
}

/* Is there an event of `kind` newer than `after` whose detail holds `part`? */
static bool logged(uint32_t kind, uint64_t after, const char *part)
{
    static struct security_event events[64];
    long n = security_events(events, 64, after);
    for (long i = 0; i < n; i++) {
        if (events[i].kind != kind)
            continue;
        events[i].detail[sizeof events[i].detail - 1] = '\0';
        size_t length = strlen(part);
        for (const char *t = events[i].detail; *t != '\0'; t++)
            if (strncmp(t, part, length) == 0)
                return true;
    }
    return false;
}

/* Jump to `code` after writing a `ret` there: must never return. */
static int jump_into(uint8_t *code)
{
    code[0] = 0xc3;                         /* ret */
    void (*function)(void) = (void (*)(void))(void *)code;
    function();
    printf("sectest: code in writable memory ran!\n");
    return 1;
}

int main(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "exec-mapped") == 0) {
        int error;
        uint8_t *memory = memory_map(4096, &error);
        return memory == NULL ? 2 : jump_into(memory);
    }
    if (argc == 2 && strcmp(argv[1], "exec-shared") == 0) {
        int error;
        int handle = shm_create(4096);
        uint8_t *memory = handle < 0 ? NULL : shm_map(handle, MAP_READ | MAP_WRITE, &error);
        return memory == NULL ? 2 : jump_into(memory);
    }

    static struct security_status status;
    EXPECT(security_status(&status), 0);
    uint64_t before = status.last_event;

    /* A program in /tmp: refused, whatever its permissions. */
    char folder[64], copy[80];
    snprintf(folder, sizeof folder, "/tmp/sectest%ld", (long)getpid());
    snprintf(copy, sizeof copy, "%s/hello", folder);
    EXPECT(dir_create(folder), 0);
    EXPECT(copy_hello(copy), 0);
    EXPECT(security_check_exec(copy), -EUNTRUSTED);
    EXPECT(run(copy), -EUNTRUSTED);
    EXPECT(security_check_exec("/bin/hello"), 0);
    EXPECT(run("hello"), 0);                    /* /bin is always fine */
    EXPECT(security_check_exec("/tmp/../bin/hello"), 0);    /* the real place */

    /* Is this root? Only root may read the log. */
    static struct security_event one[1];
    bool root = security_events(one, 1, 0) != -EPERM;
    if (root) {
        /* The refusal is in the log, with the path. */
        EXPECT(logged(SECURITY_EVENT_EXEC_REFUSED, before, copy), true);
        long places = security_places(NULL, 0);
        EXPECT(security_allow(folder, 0), 0);
        EXPECT(security_places(NULL, 0), places + 1);
        EXPECT(security_allow(folder, 0), -EEXIST);
        EXPECT(security_check_exec(copy), 0);
        EXPECT(run(copy), 0);                   /* hello's exit code */
        EXPECT(logged(SECURITY_EVENT_POLICY_CHANGED, before, folder), true);
        EXPECT(security_disallow(folder), 0);
        EXPECT(security_disallow(folder), -ENOENT);
        EXPECT(security_places(NULL, 0), places);
        EXPECT(run(copy), -EUNTRUSTED);
        /* A folder "above" a place by spelling only is not it. */
        char sibling[80];
        snprintf(sibling, sizeof sibling, "%sx", folder);
        EXPECT(dir_create(sibling), 0);
        EXPECT(security_allow(sibling, 0), 0);
        EXPECT(security_check_exec(copy), -EUNTRUSTED);
        EXPECT(security_disallow(sibling), 0);
        EXPECT(dir_delete(sibling), 0);
    } else {
        /* Not root: may not choose where programs come from, nor read
         * the log - but may add a line to it. */
        EXPECT(security_allow(folder, 0), -EPERM);
        EXPECT(security_allow("/tmp", 0), -EPERM);
        EXPECT(security_disallow("/bin"), -EPERM);
        EXPECT(security_events(one, 1, 0), -EPERM);
        EXPECT(run(copy), -EUNTRUSTED);
        int reported = security_report("sectest: a line from an ordinary program");
        EXPECT(reported == 0 || reported == -EAGAIN, true);
    }
    /* Nobody but the service gets the kernel's work. */
    static struct security_request request;
    EXPECT(security_service_wait(&request, 0), -EPERM);

    EXPECT(file_delete(copy), 0);
    EXPECT(dir_delete(folder), 0);
    printf("sectest (%s): %s (%d failures)\n", root ? "root" : "user",
           failures ? "FAILED" : "passed", failures);
    return failures;
}

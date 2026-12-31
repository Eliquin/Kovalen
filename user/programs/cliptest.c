/*
 * cliptest - checks the system clipboard from programs: the system calls
 * with bad arguments, the library (clipboard.h), and copying in one
 * program and pasting in another.
 *
 *     run cliptest                  all the checks (exit code = failures)
 *     run cliptest copy TEXT        (used by the checks) copy TEXT, exit
 *     run cliptest hammer N         (used by the checks) copy "hammer N"
 *                                   200 times, checking each read
 *
 * It leaves the clipboard empty when it is done.
 */
#include "kovalen.h"
#include "clipboard.h"

static int failures;

#define EXPECT(call, expected)                                                 \
    do {                                                                       \
        int64_t got_ = (int64_t)(call);                                        \
        if (got_ != (int64_t)(expected)) {                                     \
            printf("cliptest: FAILED line %d: %s = %ld, expected %ld\n",       \
                   __LINE__, #call, (long)got_, (long)(expected));             \
            failures++;                                                        \
        }                                                                      \
    } while (0)

#define CHECK(condition) EXPECT(!!(condition), 1)

#define KERNEL_ADDRESS  0xffffffff80000000ull
#define UNMAPPED        0x0000000000001000ull
#define HAMMERS         3
#define HAMMER_ROUNDS   200

static bool text_is(const char *expected)
{
    size_t length;
    char *text = clipboard_get_text(&length, NULL);
    bool same = text != NULL && length == strlen(expected) && strcmp(text, expected) == 0;
    free(text);
    return same;
}

/* ---------------------------------------------------- the system calls -- */

static void test_raw(void)
{
    struct clipboard_item item = { CLIPBOARD_TEXT, 0, (uint64_t)(uintptr_t)"abc", 3 };
    long s = clipboard_set_raw(&item, 1, 0);
    EXPECT(s > 0, 1);

    struct clipboard_info info;
    EXPECT(clipboard_info(&info), 0);
    EXPECT(info.sequence, s);
    EXPECT(info.owner_pid, getpid());
    EXPECT(info.size[CLIPBOARD_TEXT], 3);

    /* Bad pointers, everywhere one can be passed. */
    EXPECT(clipboard_set_raw((void *)KERNEL_ADDRESS, 1, 0), -EFAULT);
    EXPECT(clipboard_set_raw((void *)UNMAPPED, 1, 0), -EFAULT);
    item.data = KERNEL_ADDRESS;
    EXPECT(clipboard_set_raw(&item, 1, 0), -EFAULT);
    item.data = UNMAPPED;
    EXPECT(clipboard_set_raw(&item, 1, 0), -EFAULT);
    item.data = (uint64_t)(uintptr_t)"abc";
    item.size = 1ull << 62;
    EXPECT(clipboard_set_raw(&item, 1, 0), -EFBIG);
    item.size = 3;
    item.reserved = 1;
    EXPECT(clipboard_set_raw(&item, 1, 0), -EINVAL);
    item.reserved = 0;
    EXPECT(clipboard_set_raw(&item, 3, 0), -EINVAL);
    EXPECT(clipboard_set_raw(&item, 1, 1u << 31), -EINVAL);
    EXPECT(syscall3(SYS_CLIPBOARD_SET, &item, 1, 1ull << 40), -EINVAL);

    char buffer[8];
    EXPECT(clipboard_get_raw(CLIPBOARD_TEXT, (void *)KERNEL_ADDRESS, 8, NULL), -EFAULT);
    EXPECT(clipboard_get_raw(CLIPBOARD_TEXT, (void *)UNMAPPED, 8, NULL), -EFAULT);
    EXPECT(clipboard_get_raw(CLIPBOARD_TEXT, buffer, 8, (void *)KERNEL_ADDRESS), -EFAULT);
    EXPECT(clipboard_get_raw(CLIPBOARD_TEXT, NULL, 0, NULL), 3);    /* just the size */
    EXPECT(clipboard_get_raw(0, buffer, 8, NULL), -EINVAL);
    EXPECT(syscall4(SYS_CLIPBOARD_GET, 1ull << 32 | CLIPBOARD_TEXT, buffer, 8, 0), -EINVAL);
    EXPECT(clipboard_info((void *)KERNEL_ADDRESS), -EFAULT);
    EXPECT(clipboard_info((void *)UNMAPPED), -EFAULT);

    /* After all that: still "abc", the same clip. */
    uint64_t seq = 0;
    EXPECT(clipboard_get_raw(CLIPBOARD_TEXT, buffer, sizeof buffer, &seq), 3);
    EXPECT(memcmp(buffer, "abc", 3), 0);
    EXPECT(seq, s);
}

/* ---------------------------------------------------------- the library -- */

static void test_library(void)
{
    EXPECT(clipboard_put_text("Hello, clipboard", 16), 0);
    EXPECT(text_is("Hello, clipboard"), 1);
    EXPECT(clipboard_has(CLIPBOARD_TEXT), 1);
    EXPECT(clipboard_has(CLIPBOARD_FILES), 0);
    EXPECT(clipboard_has(0), 0);
    EXPECT(clipboard_has(77), 0);
    EXPECT(clipboard_put_text("a\0b", 3), -EINVAL);
    EXPECT(text_is("Hello, clipboard"), 1);              /* untouched */

    /* UTF-8 and line ends come back byte for byte. */
    const char *mixed = "caf\xc3\xa9\r\nline 2\n\t\xe2\x82\xac";
    EXPECT(clipboard_put_text(mixed, strlen(mixed)), 0);
    EXPECT(text_is(mixed), 1);

    /* Files: as files AND as text. */
    const char *paths[] = { "/disk/notes.txt", "/tmp/pictures" };
    uint64_t seq = 0;
    EXPECT(clipboard_put_files(paths, 2, true, &seq), 0);
    EXPECT(seq == clipboard_sequence(), 1);
    struct clipboard_files f;
    EXPECT(clipboard_get_files(&f), 0);
    EXPECT(f.count, 2);
    if (f.count == 2) {
        EXPECT(strcmp(f.paths[0], "/disk/notes.txt"), 0);
        EXPECT(strcmp(f.paths[1], "/tmp/pictures"), 0);
    }
    EXPECT(f.cut, 1);
    EXPECT(f.sequence, seq);
    clipboard_files_free(&f);
    EXPECT(text_is("/disk/notes.txt\n/tmp/pictures"), 1);
    const char *bad[] = { "relative" };
    EXPECT(clipboard_put_files(bad, 1, false, NULL), -EINVAL);
    const char *newline[] = { "/a\nb" };
    EXPECT(clipboard_put_files(newline, 1, false, NULL), -EINVAL);
    EXPECT(clipboard_put_files(paths, 0, false, NULL), -EINVAL);
    /* A FILES clip some other program puts raw (audit 14 L19): the
     * kernel refuses one that isn't a list of absolute paths
     * (src/proc/clipboard.c files_ok) - empty, relative, an empty line, a
     * NUL inside, too long - so clipboard_get_files never sees one; its
     * own check of the same rules is a second guard for a kernel that
     * let one through. */
    static char too_long[FILE_PATH_MAX + 2];
    too_long[0] = '/';
    memset(too_long + 1, 'x', FILE_PATH_MAX);
    static const struct { const char *bytes; size_t size; } raws[] = {
        { "relative", 8 }, { "/ok\n", 4 }, { "/a\0b", 4 }, { "/ok\n\n/x", 7 },
        { "/ok\nrel", 7 }, { too_long, FILE_PATH_MAX + 1 },
    };
    for (size_t i = 0; i < sizeof raws / sizeof raws[0]; i++) {
        struct clipboard_item item = { CLIPBOARD_FILES, 0, (uint64_t)(uintptr_t)raws[i].bytes,
                                       raws[i].size };
        long put = clipboard_set_raw(&item, 1, 0);
        if (put >= 0)
            printf("cliptest: raw FILES clip %zu was taken (%ld)\n", i, put);
        EXPECT(put < 0, 1);
    }
    EXPECT(clipboard_put_files(paths, 2, true, &seq), 0);

    /* Clearing: only the clip we expect. */
    EXPECT(clipboard_clear(seq + 1), -EAGAIN);
    EXPECT(clipboard_has(CLIPBOARD_FILES), 1);
    EXPECT(clipboard_clear(seq), 0);
    EXPECT(clipboard_has(CLIPBOARD_FILES), 0);
    int err = 0;
    EXPECT(clipboard_get_text(NULL, &err) == NULL, 1);
    EXPECT(err, -ENOENT);
    EXPECT(clipboard_get_files(&f), -ENOENT);

    /* A big clip (1 MiB), read through the library's growing buffer. */
    size_t big = 1u << 20;
    char *text = malloc(big);
    EXPECT(text != NULL, 1);
    if (text != NULL) {
        for (size_t i = 0; i < big; i++)
            text[i] = (char)('a' + i % 26);
        EXPECT(clipboard_put_text(text, big), 0);
        size_t length = 0;
        char *back = clipboard_get_text(&length, NULL);
        EXPECT(back != NULL && length == big && memcmp(back, text, big) == 0, 1);
        free(back);
        free(text);
    }
}

/* -------------------------------------------------- between programs -- */

static void test_between_programs(void)
{
    /* Copied by a program that then exits: still there. */
    const char *argv[] = { "cliptest", "copy", "from the child" };
    int64_t child = spawn("cliptest", argv, 3);
    int code = -1;
    EXPECT(child > 0, 1);
    if (child > 0)
        EXPECT(wait_child(child, &code), child);
    EXPECT(code, 0);
    EXPECT(text_is("from the child"), 1);
    struct clipboard_info info;
    EXPECT(clipboard_info(&info), 0);
    EXPECT(info.owner_pid, child);

    /* Several programs copying and pasting at once: every read is one
     * whole clip, never a mix. */
    int64_t pids[HAMMERS];
    for (int i = 0; i < HAMMERS; i++) {
        char number[4] = { (char)('0' + i), '\0' };
        const char *hammer_argv[] = { "cliptest", "hammer", number };
        pids[i] = spawn("cliptest", hammer_argv, 3);
        EXPECT(pids[i] > 0, 1);
    }
    for (int i = 0; i < HAMMERS; i++) {
        if (pids[i] <= 0)
            continue;
        code = -1;
        EXPECT(wait_child(pids[i], &code), pids[i]);
        EXPECT(code, 0);
    }
}

/* cliptest hammer N: copy "hammer N <round>" and read back, many times.
 * Whatever comes back must be SOME hammer's whole text. */
static int hammer(const char *n)
{
    int bad = 0;
    for (int round = 0; round < HAMMER_ROUNDS; round++) {
        char text[48];
        int length = snprintf(text, sizeof text, "hammer %s round %d", n, round);
        if (clipboard_put_text(text, (size_t)length) < 0)
            bad++;
        size_t got_length;
        char *got = clipboard_get_text(&got_length, NULL);
        if (got == NULL || strncmp(got, "hammer ", 7) != 0 || strstr(got, " round ") == NULL ||
            strlen(got) != got_length)
            bad++;
        free(got);
        if (round % 16 == 0)
            yield();
    }
    if (bad > 0)
        printf("cliptest hammer %s: %d bad round(s)\n", n, bad);
    return bad;
}

/* The history through its system call: bad arguments, then a round
 * trip (on, copy, list, paste again, pin, clear, off). */
static void test_history(void)
{
    struct clipboard_history_config was, on = { 1, 2, 1, 0 }, off = { 0, 25, 1, 0 };
    EXPECT(clipboard_history_config(&was), 0);
    EXPECT(clipboard_history_raw(CLIPBOARD_HISTORY_OP_COUNT, 0, 0), -EINVAL);
    EXPECT(clipboard_history_raw(CLIPBOARD_HISTORY_CONFIG_GET, 0, 0), -EFAULT);
    EXPECT(clipboard_history_raw(CLIPBOARD_HISTORY_CONFIG_GET, (uintptr_t)&was, 1), -EINVAL);
    EXPECT(clipboard_history_raw(CLIPBOARD_HISTORY_CONFIG_SET, UNMAPPED, 0), -EFAULT);
    EXPECT(clipboard_history_raw(CLIPBOARD_HISTORY_LIST, KERNEL_ADDRESS, 5), -EFAULT);
    EXPECT(clipboard_history_raw(CLIPBOARD_HISTORY_PIN, 1, 2), -EINVAL);
    EXPECT(clipboard_history_raw(CLIPBOARD_HISTORY_CLEAR, 2, 0), -EINVAL);
    EXPECT(syscall5(SYS_CLIPBOARD_HISTORY, CLIPBOARD_HISTORY_LIST, 0, 0, 1, 0), -EINVAL);
    EXPECT(clipboard_history_configure(&on), 0);
    EXPECT(clipboard_put_text("first", 5), 0);
    EXPECT(clipboard_put_text("second", 6), 0);
    EXPECT(clipboard_put_text_private("hidden", 6), 0);
    struct clipboard_history_entry list[4];
    EXPECT(clipboard_history_list(list, 4), 2);
    CHECK(strcmp(list[0].preview, "second") == 0 && strcmp(list[1].preview, "first") == 0);
    struct clipboard_info info;
    EXPECT(clipboard_info(&info), 0);
    CHECK(info.flags == CLIPBOARD_PRIVATE);
    int64_t s = clipboard_history_restore(list[1].id);
    CHECK(s > 0);
    size_t length = 0;
    char *text = clipboard_get_text(&length, NULL);
    CHECK(text != NULL && length == 5 && memcmp(text, "first", 5) == 0);
    free(text);
    EXPECT(clipboard_history_pin((uint64_t)s, true), 0);
    EXPECT(clipboard_history_clear(false), 1);
    EXPECT(clipboard_history_list(list, 4), 1);
    EXPECT(clipboard_history_clear(true), 1);
    EXPECT(clipboard_history_configure(&off), 0);
    (void)was;
}

int main(int argc, char **argv)
{
    if (argc == 3 && strcmp(argv[1], "copy") == 0)
        return clipboard_put_text(argv[2], strlen(argv[2])) == 0 ? 0 : 1;
    if (argc == 3 && strcmp(argv[1], "hammer") == 0)
        return hammer(argv[2]);
    if (argc == 2 && strcmp(argv[1], "refused") == 0) {
        /* Not the logged-in account: every clipboard call says so. */
        struct clipboard_info info;
        char buffer[16];
        struct clipboard_item item = { CLIPBOARD_TEXT, 0, (uintptr_t)"x", 1 };
        EXPECT(clipboard_info(&info), -EPERM);
        EXPECT(clipboard_get_raw(CLIPBOARD_TEXT, buffer, sizeof buffer, NULL), -EPERM);
        EXPECT(clipboard_set_raw(&item, 1, 0), -EPERM);
        EXPECT(clipboard_clear_raw(0), -EPERM);
        struct clipboard_history_config hc;
        EXPECT(clipboard_history_config(&hc), -EPERM);
        EXPECT(clipboard_history_list(NULL, 0), -EPERM);
        EXPECT(clipboard_history_clear(true), -EPERM);
        return failures;
    }

    test_raw();
    test_library();
    test_between_programs();
    test_history();
    clipboard_clear(0);
    if (failures == 0)
        printf("cliptest: all passed\n");
    return failures;
}

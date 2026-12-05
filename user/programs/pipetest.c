/*
 * pipetest - pipes (SYS_PIPE, abi/pipe.h; debt K2) and printf from many
 * threads at once (debt K43), the way programs use them.
 *
 *   - bytes come out in order; the end of the stream once every write
 *     end is closed
 *   - writing with no reader: -EPIPE and SIGPIPE (which, unhandled, ends
 *     the program)
 *   - writes of up to PIPE_ATOMIC_MAX bytes from several threads never
 *     mix; a write larger than the whole buffer goes through whole
 *   - non-blocking ends: -EAGAIN instead of waiting
 *   - SYS_HANDLE_WAIT says when an end is readable / writable / hung up
 *   - SYS_FILE_SEEK refuses a pipe; the wrong end refuses the operation
 *   - two programs started with spawn_with, one's output piped into the
 *     other's input
 *   - four threads printing long lines into a pipe (each with one
 *     printf, or many calls inside stdio_lock): every line arrives whole
 *
 * With no argument it runs all of these; exit code = failed checks. The
 * modes are its helpers:
 *   produce N   print "line 0" ... "line N-1", one per line
 *   consume N   read standard input to its end; exit 0 if it was exactly
 *               produce N's output
 *   threads     four threads print 200 long lines each
 *   sigpipe     write to a pipe nobody reads (SIGPIPE ends it)
 */
#include "kovalen.h"

static int failures;

#define CHECK(cond, ...) do {                                           \
        if (!(cond)) {                                                  \
            failures++;                                                 \
            printf("pipetest FAILED (line %d): ", __LINE__);            \
            printf(__VA_ARGS__);                                        \
            printf("\n");                                               \
        }                                                               \
    } while (0)

/* ---- basics ------------------------------------------------------------ */

static void test_order_and_end(void)
{
    int ends[2];
    CHECK(pipe_create(ends, 0) == 0, "pipe_create");
    CHECK(file_write(ends[1], "hello ", 6) == 6, "write 1");
    CHECK(file_write(ends[1], "world", 5) == 5, "write 2");
    CHECK(pipe_available(ends[0]) == 11, "available %ld", pipe_available(ends[0]));
    char buffer[32] = { 0 };
    CHECK(file_read(ends[0], buffer, 3) == 3 && memcmp(buffer, "hel", 3) == 0, "read 3");
    CHECK(file_read(ends[0], buffer, sizeof buffer) == 8 && memcmp(buffer, "lo world", 8) == 0,
          "read the rest");
    /* The wrong end, seeking. */
    CHECK(file_read(ends[1], buffer, 1) == -EBADF, "reading the write end");
    CHECK(file_write(ends[0], "x", 1) == -EBADF, "writing the read end");
    CHECK(file_seek(ends[0], 0, 0) == -ESPIPE, "seek");
    /* Closing the write end: what is left, then the end of the stream. */
    CHECK(file_write(ends[1], "bye", 3) == 3, "write 3");
    CHECK(handle_close(ends[1]) == 0, "close the write end");
    CHECK(file_read(ends[0], buffer, sizeof buffer) == 3, "the last bytes");
    CHECK(file_read(ends[0], buffer, sizeof buffer) == 0, "the end of the stream");
    CHECK(file_read(ends[0], buffer, sizeof buffer) == 0, "still the end");
    handle_close(ends[0]);
}

static volatile int pipe_signals;

static void sigpipe_handler(int sig, struct signal_info *info, struct signal_context *context)
{
    (void)info; (void)context;
    if (sig == SIGPIPE)
        pipe_signals++;
}

static void test_no_reader(void)
{
    int ends[2];
    CHECK(pipe_create(ends, 0) == 0, "pipe_create");
    CHECK(signal_handle(SIGPIPE, sigpipe_handler, 0) == 0, "signal_handle");
    pipe_signals = 0;
    handle_close(ends[0]);
    CHECK(file_write(ends[1], "x", 1) == -EPIPE, "write with no reader");
    CHECK(pipe_signals == 1, "SIGPIPE ran %d times", pipe_signals);
    /* Ignored: just -EPIPE. */
    CHECK(signal_ignore(SIGPIPE) == 0, "signal_ignore");
    CHECK(file_write(ends[1], "x", 1) == -EPIPE, "write with no reader, ignored");
    CHECK(pipe_signals == 1, "an ignored SIGPIPE ran the handler");
    handle_close(ends[1]);
    CHECK(signal_default(SIGPIPE) == 0, "signal_default");

    /* Unhandled, it ends the program. */
    const char *argv[] = { "pipetest", "sigpipe" };
    int64_t pid = spawn("pipetest", argv, 2);
    int code = 0;
    CHECK(pid > 0 && wait_child(pid, &code) >= 0, "spawn sigpipe");
    CHECK(code == EXIT_SIGNALED(SIGPIPE), "sigpipe ended with %d", code);
}

static void test_nonblocking(void)
{
    int ends[2];
    CHECK(pipe_create(ends, PIPE_NONBLOCK) == 0, "pipe_create");
    CHECK(pipe_get_flags(ends[0]) == PIPE_NONBLOCK, "flags");
    char c;
    CHECK(file_read(ends[0], &c, 1) == -EAGAIN, "read an empty pipe");
    /* Fill it: then -EAGAIN; a small write never goes in half. */
    static char block[PIPE_ATOMIC_MAX];
    memset(block, 'b', sizeof block);
    long total = 0;
    for (int i = 0; i < 64; i++) {
        long n = file_write(ends[1], block, sizeof block);
        if (n < 0) {
            CHECK(n == -EAGAIN, "a full pipe gave %ld", n);
            break;
        }
        CHECK(n == (long)sizeof block, "a small write went in part: %ld", n);
        total += n;
    }
    CHECK(total == PIPE_BUFFER_SIZE, "the pipe held %ld bytes", total);
    CHECK(file_write(ends[1], "x", 1) == -EAGAIN, "a full pipe took a byte");
    /* Back to blocking, then a read makes room. */
    CHECK(pipe_set_flags(ends[1], 0) == 0, "set flags");
    CHECK(pipe_get_flags(ends[1]) == 0, "flags now");
    CHECK(file_read(ends[0], block, 100) == 100, "read some");
    CHECK(file_write(ends[1], block, 100) == 100, "write into the room");
    CHECK(pipe_set_flags(ends[1], 99) == -EINVAL, "unknown flags");
    handle_close(ends[0]);
    handle_close(ends[1]);
}

static void test_handle_wait(void)
{
    int ends[2];
    CHECK(pipe_create(ends, 0) == 0, "pipe_create");
    struct handle_wait items[2] = {
        { .handle = ends[0], .wanted = HANDLE_READABLE },
        { .handle = ends[1], .wanted = HANDLE_WRITABLE },
    };
    /* Empty: only the write end is ready. */
    CHECK(handle_wait(items, 2, 0) == 1, "ready ends of an empty pipe");
    CHECK(items[0].ready == 0 && (items[1].ready & HANDLE_WRITABLE), "empty: %x %x",
          items[0].ready, items[1].ready);
    /* A byte in it: readable. */
    file_write(ends[1], "z", 1);
    CHECK(handle_wait(items, 1, 1000) == 1 && (items[0].ready & HANDLE_READABLE),
          "not readable with a byte in it");
    char c;
    file_read(ends[0], &c, 1);
    CHECK(handle_wait(items, 1, 50) == 0, "readable after it was emptied");
    /* The write end closed: readable (the end of the stream) and hung up. */
    handle_close(ends[1]);
    CHECK(handle_wait(items, 1, 1000) == 1, "nothing after the write end closed");
    CHECK((items[0].ready & HANDLE_READABLE) && (items[0].ready & HANDLE_HUNG_UP),
          "after the write end closed: %x", items[0].ready);
    handle_close(ends[0]);

    /* A full pipe is not writable until a reader takes some. */
    CHECK(pipe_create(ends, PIPE_NONBLOCK) == 0, "pipe_create");
    static char block[PIPE_ATOMIC_MAX];
    while (file_write(ends[1], block, sizeof block) > 0)
        ;
    items[1].handle = ends[1];
    CHECK(handle_wait(&items[1], 1, 50) == 0, "a full pipe is writable");
    file_read(ends[0], block, sizeof block);
    CHECK(handle_wait(&items[1], 1, 1000) == 1 && (items[1].ready & HANDLE_WRITABLE),
          "not writable after a read");
    /* The read end closed: writable (it won't wait) and hung up. */
    handle_close(ends[0]);
    CHECK(handle_wait(&items[1], 1, 1000) == 1 && (items[1].ready & HANDLE_HUNG_UP),
          "the write end not hung up");
    handle_close(ends[1]);
}

/* ---- atomic writes from many threads ----------------------------------- */

#define WRITERS 4
#define RECORDS 100

static int write_end_for_threads;

static int record_writer(void *argument)
{
    uint8_t id = (uint8_t)(uintptr_t)argument;
    static char records[WRITERS][PIPE_ATOMIC_MAX];
    char *record = records[id];
    memset(record, 'A' + id, PIPE_ATOMIC_MAX);
    for (int i = 0; i < RECORDS; i++)
        if (file_write(write_end_for_threads, record, PIPE_ATOMIC_MAX) != PIPE_ATOMIC_MAX)
            return 1;
    return 0;
}

static char big[3 * PIPE_BUFFER_SIZE + 123];

static int big_write(void *argument)
{
    (void)argument;
    return file_write(write_end_for_threads, big, sizeof big) == (long)sizeof big ? 0 : 1;
}

static void test_atomic_writes(void)
{
    int ends[2];
    CHECK(pipe_create(ends, 0) == 0, "pipe_create");
    write_end_for_threads = ends[1];
    thread_t writers[WRITERS];
    for (int i = 0; i < WRITERS; i++)
        CHECK(thread_create(&writers[i], record_writer, (void *)(uintptr_t)i) == 0,
              "thread_create");

    /* Read in odd-sized pieces; the stream must be whole records. */
    static char record[PIPE_ATOMIC_MAX];
    size_t filled = 0;
    int records = 0, mixed = 0, counts[WRITERS] = { 0 };
    size_t piece = 1000;
    while (records < WRITERS * RECORDS) {
        static char buffer[3000];
        long n = file_read(ends[0], buffer, piece);
        if (n <= 0) {
            CHECK(false, "read gave %ld after %d records", n, records);
            break;
        }
        piece = piece % 2900 + 77;
        for (long i = 0; i < n; i++) {
            record[filled++] = buffer[i];
            if (filled == PIPE_ATOMIC_MAX) {
                char id = record[0];
                for (size_t j = 1; j < PIPE_ATOMIC_MAX; j++)
                    if (record[j] != id) {
                        mixed++;
                        break;
                    }
                if (id >= 'A' && id < 'A' + WRITERS)
                    counts[id - 'A']++;
                records++;
                filled = 0;
            }
        }
    }
    for (int i = 0; i < WRITERS; i++) {
        int code = -1;
        thread_join(writers[i], &code);
        CHECK(code == 0, "writer %d gave %d", i, code);
        CHECK(counts[i] == RECORDS, "writer %d: %d records", i, counts[i]);
    }
    CHECK(mixed == 0, "%d records were mixed", mixed);

    /* A write bigger than the buffer goes through whole while it's read. */
    for (size_t i = 0; i < sizeof big; i++)
        big[i] = (char)(i * 31 + 7);
    thread_t big_writer;
    CHECK(thread_create(&big_writer, big_write, NULL) == 0, "thread_create");
    size_t got = 0;
    bool same = true;
    while (got < sizeof big) {
        static char buffer[5000];
        long n = file_read(ends[0], buffer, sizeof buffer);
        if (n <= 0)
            break;
        for (long i = 0; i < n; i++)
            if (buffer[i] != big[got + (size_t)i])
                same = false;
        got += (size_t)n;
    }
    int code = -1;
    thread_join(big_writer, &code);
    CHECK(code == 0 && got == sizeof big && same, "a big write: code %d, %lu bytes, same %d",
          code, (unsigned long)got, same);
    handle_close(ends[0]);
    handle_close(ends[1]);
}

/* ---- programs connected by a pipe -------------------------------------- */

static void test_spawned_pair(void)
{
    int ends[2];
    CHECK(pipe_create(ends, 0) == 0, "pipe_create");
    const char *produce[] = { "pipetest", "produce", "2000" };
    const char *consume[] = { "pipetest", "consume", "2000" };
    int64_t producer = spawn_with("pipetest", produce, 3, PIPE_SPAWN_INHERIT, ends[1],
                                  PIPE_SPAWN_INHERIT);
    int64_t consumer = spawn_with("pipetest", consume, 3, ends[0], PIPE_SPAWN_INHERIT,
                                  PIPE_SPAWN_INHERIT);
    CHECK(producer > 0 && consumer > 0, "spawn_with: %ld %ld", (long)producer, (long)consumer);
    /* Only the children hold the ends now: the consumer sees the end of
     * the stream when the producer exits. */
    handle_close(ends[0]);
    handle_close(ends[1]);
    int code = -1;
    if (producer > 0) {
        wait_child(producer, &code);
        CHECK(code == 0, "the producer ended with %d", code);
    }
    if (consumer > 0) {
        wait_child(consumer, &code);
        CHECK(code == 0, "the consumer ended with %d", code);
    }

    /* Bad standard handles. */
    CHECK(pipe_create(ends, 0) == 0, "pipe_create");
    CHECK(spawn_with("pipetest", produce, 3, ends[1], -1, -1) == -EBADF,
          "a write end as input");
    CHECK(spawn_with("pipetest", produce, 3, -1, ends[0], -1) == -EBADF,
          "a read end as output");
    CHECK(spawn_with("pipetest", produce, 3, -1, 100, -1) == -EBADF, "no such handle");
    handle_close(ends[0]);
    handle_close(ends[1]);
}

/* ---- printf from threads ------------------------------------------------ */

#define PRINTERS 4
#define LINES 200
#define LINE_TEXT 120

static int printer(void *argument)
{
    int id = (int)(uintptr_t)argument;
    char text[LINE_TEXT + 1];
    memset(text, 'a' + id, LINE_TEXT);
    text[LINE_TEXT] = '\0';
    for (int i = 0; i < LINES; i++) {
        if (i % 2 == 0) {
            printf("T%d %s %d\n", id, text, i);    /* one call: one piece */
        } else {
            stdio_lock();                           /* several calls, one piece */
            printf("T%d ", id);
            for (int j = 0; j < LINE_TEXT; j++)
                putchar(text[j]);
            printf(" %d\n", i);
            stdio_unlock();
        }
    }
    return 0;
}

static void test_threads_printing(void)
{
    int ends[2];
    CHECK(pipe_create(ends, 0) == 0, "pipe_create");
    const char *argv[] = { "pipetest", "threads" };
    int64_t pid = spawn_with("pipetest", argv, 2, PIPE_SPAWN_INHERIT, ends[1],
                             PIPE_SPAWN_INHERIT);
    CHECK(pid > 0, "spawn_with %ld", (long)pid);
    handle_close(ends[1]);

    static char line[512];
    size_t length = 0;
    int lines = 0, bad = 0;
    for (;;) {
        static char buffer[1024];
        long n = file_read(ends[0], buffer, sizeof buffer);
        if (n <= 0)
            break;
        for (long i = 0; i < n; i++) {
            char c = buffer[i];
            if (c != '\n') {
                if (length < sizeof line - 1)
                    line[length++] = c;
                continue;
            }
            line[length] = '\0';
            /* "T<id> <120 letters> <number>" */
            bool ok = length > LINE_TEXT + 4 && line[0] == 'T' && line[2] == ' ';
            char letter = ok ? (char)('a' + (line[1] - '0')) : 0;
            for (int j = 0; ok && j < LINE_TEXT; j++)
                if (line[3 + j] != letter)
                    ok = false;
            if (ok && line[3 + LINE_TEXT] != ' ')
                ok = false;
            if (!ok && bad++ < 3)
                printf("pipetest: a mixed line: \"%s\"\n", line);
            lines++;
            length = 0;
        }
    }
    int code = -1;
    if (pid > 0)
        wait_child(pid, &code);
    handle_close(ends[0]);
    CHECK(code == 0, "the printing program ended with %d", code);
    CHECK(lines == PRINTERS * LINES, "%d lines arrived", lines);
    CHECK(bad == 0, "%d lines were mixed", bad);
}

/* ---- helper modes ------------------------------------------------------ */

static int helper(int argc, char **argv)
{
    const char *mode = argv[1];
    int64_t count = 0;
    if (argc > 2)
        parse_int(argv[2], &count);
    if (strcmp(mode, "produce") == 0) {
        for (int64_t i = 0; i < count; i++)
            printf("line %ld\n", (long)i);
        return 0;
    }
    if (strcmp(mode, "consume") == 0) {
        /* Check each line against what produce prints. */
        char expected[32], line[64];
        size_t length = 0;
        int64_t next = 0;
        for (;;) {
            char buffer[700];
            long n = file_read(STD_INPUT, buffer, sizeof buffer);
            if (n < 0)
                return 3;
            if (n == 0)
                break;
            for (long i = 0; i < n; i++) {
                if (buffer[i] != '\n') {
                    if (length < sizeof line - 1)
                        line[length++] = buffer[i];
                    continue;
                }
                line[length] = '\0';
                length = 0;
                snprintf(expected, sizeof expected, "line %ld", (long)next);
                if (strcmp(line, expected) != 0)
                    return 4;
                next++;
            }
        }
        return next == count && length == 0 ? 0 : 5;
    }
    if (strcmp(mode, "threads") == 0) {
        thread_t threads[PRINTERS];
        for (int i = 0; i < PRINTERS; i++)
            if (thread_create(&threads[i], printer, (void *)(uintptr_t)i) != 0)
                return 1;
        for (int i = 0; i < PRINTERS; i++)
            thread_join(threads[i], NULL);
        return 0;
    }
    if (strcmp(mode, "sigpipe") == 0) {
        int ends[2];
        if (pipe_create(ends, 0) != 0)
            return 1;
        handle_close(ends[0]);
        file_write(ends[1], "x", 1);
        return 2;                       /* not reached: SIGPIPE */
    }
    printf("pipetest: unknown mode '%s'\n", mode);
    return 2;
}

int main(int argc, char **argv)
{
    if (argc > 1)
        return helper(argc, argv);

    test_order_and_end();
    test_no_reader();
    test_nonblocking();
    test_handle_wait();
    test_atomic_writes();
    test_spawned_pair();
    test_threads_printing();

    if (failures == 0)
        printf("pipetest: all passed\n");
    return failures;
}

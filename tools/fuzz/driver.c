/*
 * driver.c - a small, self-contained mutation fuzzer for host builds of
 * kernel parsers.
 *
 * WHY OUR OWN
 * libFuzzer is the usual tool, but its runtime is not installed on every
 * build machine (linking with -fsanitize=fuzzer fails here). This file
 * does the same job in a few hundred lines, and uses the same entry point
 * a libFuzzer target has:
 *
 *     int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);
 *
 * so a target written for this driver also builds with libFuzzer
 * (-fsanitize=fuzzer instead of linking driver.c) once that is available.
 *
 * WHAT IT DOES
 *  1. Reads a SEED CORPUS: files in the directories given with -corpus
 *     (made by the target's seed generator at build time - nothing binary
 *     is kept in git).
 *  2. Loops until the time or run limit: picks an input from the corpus,
 *     changes it a little (flips bits, writes "interesting" numbers such
 *     as 0, -1, 0x7F, 0x80000000 into fields, inserts, deletes, copies or
 *     splices bytes from another input), and runs the target on it.
 *  3. COVERAGE: when the target is compiled with clang's
 *     -fsanitize-coverage=trace-pc-guard (or gcc's trace-pc), every edge
 *     of its control flow calls __sanitizer_cov_trace_pc_guard (or
 *     __sanitizer_cov_trace_pc, both defined below). An input that
 *     reaches an edge never seen before is kept in the corpus, so the
 *     fuzzer works its way deeper into the parser instead of only
 *     poking at the seeds. Without coverage it is a plain mutation fuzzer.
 *  4. A crash is found by the sanitizers (AddressSanitizer: out of bounds,
 *     use after free, leaks; UndefinedBehaviorSanitizer: overflows, bad
 *     shifts, misaligned access). Before the process dies, the input that
 *     caused it is written to the crash directory (-crashes), and can be
 *     replayed by giving that file as an argument. An input that runs
 *     longer than -timeout seconds counts as a crash too: in the kernel it
 *     would be a hang.
 *
 * USAGE
 *   target [-corpus DIR]... [-time SECONDS] [-runs N] [-seed N]
 *          [-max_len BYTES] [-timeout SECONDS] [-crashes DIR] [-save DIR] [-quiet]
 *   target FILE...          run each file once (reproduce a crash)
 *
 * -seed makes a run repeatable: the same seed, corpus and target binary
 * give exactly the same sequence of inputs. With -runs that is the same
 * set of inputs; with -time a slower machine just stops earlier in the
 * same sequence. The short run in `make test` uses a fixed seed, so it
 * does not wander into new inputs from one run to the next.
 * -save DIR writes every input that found new coverage into DIR.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <time.h>
#include <dirent.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/time.h>

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);
/* Optional, as in libFuzzer: called once before the first input. */
int LLVMFuzzerInitialize(int *argc, char ***argv) __attribute__((weak));
/* From the sanitizer runtime (if linked): run a function just before an
 * error report ends the process. */
void __sanitizer_set_death_callback(void (*callback)(void)) __attribute__((weak));

/* The sanitizers' defaults (the runtimes call these if they exist): end
 * an error report with abort(), so our SIGABRT handler saves the input -
 * not every runtime calls the death callback (gcc's UBSan doesn't). The
 * environment (ASAN_OPTIONS, UBSAN_OPTIONS) can still override them. */
const char *__asan_default_options(void)
{
    return "abort_on_error=1:detect_leaks=1";
}

const char *__ubsan_default_options(void)
{
    return "abort_on_error=1:print_stacktrace=1";
}

/* ------------------------------------------------------------- coverage -- */

/* One byte per instrumented edge: has it been hit (in this run / ever)?
 * The edges hit in this run are also listed in `touched`, so the check
 * after a run looks only at them, not at the whole map. */
#define MAX_EDGES (1u << 20)
static uint8_t edges_now[MAX_EDGES];
static uint8_t edges_ever[MAX_EDGES];
static uint32_t touched[MAX_EDGES];
static uint32_t touched_count;
static uint32_t edge_count;
static uint64_t edges_seen;

static inline void hit(uint32_t edge)
{
    if (!edges_now[edge]) {
        edges_now[edge] = 1;
        touched[touched_count++] = edge;
    }
}

/* clang (-fsanitize-coverage=trace-pc-guard): a numbered guard per edge. */
void __sanitizer_cov_trace_pc_guard_init(uint32_t *start, uint32_t *stop)
{
    /* Each guard gets a number (once per module); 0 means "not counted". */
    if (start == stop || *start != 0)
        return;
    for (uint32_t *g = start; g < stop; g++) {
        if (edge_count + 1 < MAX_EDGES)
            *g = ++edge_count;
    }
}

void __sanitizer_cov_trace_pc_guard(uint32_t *guard)
{
    if (*guard)
        hit(*guard);
}

/* gcc (-fsanitize-coverage=trace-pc): a call per basic block, with no
 * number - the caller's address, hashed into the map, stands in for one.
 * Two blocks may share a slot now and then; for guidance that is fine. */
void __sanitizer_cov_trace_pc(void)
{
    uint64_t pc = (uint64_t)(uintptr_t)__builtin_return_address(0);
    pc ^= pc >> 17;
    pc *= 0xed5ad4bbu;
    pc ^= pc >> 11;
    hit(1 + (uint32_t)(pc % (MAX_EDGES - 1)));
    edge_count = MAX_EDGES - 1;         /* every slot may be hit */
}

/* After a run: did it reach anything new? Clears the per-run map. */
static bool new_coverage(void)
{
    bool found = false;
    for (uint32_t i = 0; i < touched_count; i++) {
        uint32_t e = touched[i];
        edges_now[e] = 0;
        if (!edges_ever[e]) {
            edges_ever[e] = 1;
            edges_seen++;
            found = true;
        }
    }
    touched_count = 0;
    return found;
}

/* -------------------------------------------------------------- random -- */

static uint64_t rng_state = 0x9E3779B97F4A7C15ull;

static uint64_t rnd(void)
{
    /* xorshift64*: fast, good enough, and identical everywhere. */
    rng_state ^= rng_state >> 12;
    rng_state ^= rng_state << 25;
    rng_state ^= rng_state >> 27;
    return rng_state * 0x2545F4914F6CDD1Dull;
}

static size_t below(size_t n)
{
    return n == 0 ? 0 : (size_t)(rnd() % n);
}

/* --------------------------------------------------------------- corpus -- */

struct input {
    uint8_t *data;
    size_t   size;
};

static struct input *corpus;
static size_t corpus_count, corpus_capacity;
static size_t max_len = 1u << 20;

static void corpus_add(const uint8_t *data, size_t size)
{
    if (corpus_count == corpus_capacity) {
        size_t capacity = corpus_capacity ? corpus_capacity * 2 : 64;
        struct input *bigger = realloc(corpus, capacity * sizeof *bigger);
        if (bigger == NULL)
            return;                     /* keep fuzzing with what we have */
        corpus = bigger;
        corpus_capacity = capacity;
    }
    uint8_t *copy = malloc(size ? size : 1);
    if (copy == NULL)
        return;
    memcpy(copy, data, size);
    corpus[corpus_count++] = (struct input){ copy, size };
}

static bool read_file(const char *path, uint8_t **data, size_t *size)
{
    FILE *f = fopen(path, "rb");
    if (f == NULL)
        return false;
    size_t capacity = 4096, used = 0;
    uint8_t *buffer = malloc(capacity);
    while (buffer != NULL) {
        if (used == capacity) {
            uint8_t *bigger = realloc(buffer, capacity * 2);
            if (bigger == NULL) {
                free(buffer);
                buffer = NULL;
                break;
            }
            buffer = bigger;
            capacity *= 2;
        }
        size_t got = fread(buffer + used, 1, capacity - used, f);
        used += got;
        if (got == 0)
            break;
    }
    fclose(f);
    if (buffer == NULL)
        return false;
    *data = buffer;
    *size = used;
    return true;
}

static void load_corpus(const char *directory)
{
    DIR *d = opendir(directory);
    if (d == NULL) {
        fprintf(stderr, "fuzz: can't open corpus directory %s\n", directory);
        return;
    }
    /* Sorted, so the order (and with -seed, the whole run) is repeatable. */
    char **names = NULL;
    size_t count = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.')
            continue;
        char **bigger = realloc(names, (count + 1) * sizeof *names);
        if (bigger == NULL)
            break;
        names = bigger;
        names[count++] = strdup(e->d_name);
    }
    closedir(d);
    for (size_t i = 1; i < count; i++)
        for (size_t j = i; j > 0 && strcmp(names[j - 1], names[j]) > 0; j--) {
            char *t = names[j]; names[j] = names[j - 1]; names[j - 1] = t;
        }
    for (size_t i = 0; i < count; i++) {
        char path[4096];
        snprintf(path, sizeof path, "%s/%s", directory, names[i]);
        uint8_t *data;
        size_t size;
        if (names[i] != NULL && read_file(path, &data, &size)) {
            corpus_add(data, size > max_len ? max_len : size);
            free(data);
        }
        free(names[i]);
    }
    free(names);
}

/* ------------------------------------------------------------ mutation -- */

static const int64_t interesting[] = {
    0, 1, 2, 3, 4, 7, 8, 9, 15, 16, 17, 31, 32, 33, 63, 64, 100, 127, 128, 255, 256,
    511, 512, 513, 1000, 1023, 1024, 4095, 4096, 4097, 32767, 32768, 65535, 65536,
    0x7FFFFFFF, 0x80000000ll, 0xFFFFFFFFll, 0x100000000ll, -1, -2, -128, -129,
    0x7FFFFFFFFFFFFFFFll, (int64_t)0x8000000000000000ull,
};
#define INTERESTING_COUNT (sizeof interesting / sizeof interesting[0])

/* Change `buf` (holding *size bytes, room for `capacity`) in place. */
static void mutate(uint8_t *buf, size_t *size, size_t capacity)
{
    size_t n = *size;
    int steps = 1 + (int)below(6);
    for (int step = 0; step < steps; step++) {
        switch (below(11)) {
        case 0:                                 /* flip a bit */
            if (n)
                buf[below(n)] ^= (uint8_t)(1u << below(8));
            break;
        case 1:                                 /* a random byte */
            if (n)
                buf[below(n)] = (uint8_t)rnd();
            break;
        case 2: case 3: {                       /* an interesting number, 1-8 bytes */
            static const size_t widths[] = { 1, 2, 4, 8 };
            size_t w = widths[below(4)];
            if (n < w)
                break;
            uint64_t v = (uint64_t)interesting[below(INTERESTING_COUNT)];
            if (below(4) == 0)
                v += (uint64_t)below(5) - 2;    /* off by a little (wraps) */
            size_t at = below(n - w + 1);
            bool big_endian = below(4) == 0;    /* SCSI replies are big-endian */
            for (size_t i = 0; i < w; i++)
                buf[at + i] = (uint8_t)((uint64_t)v >> (8 * (big_endian ? w - 1 - i : i)));
            break;
        }
        case 4:                                 /* add or subtract a little */
            if (n) {
                size_t at = below(n);
                buf[at] = (uint8_t)(buf[at] + (int)below(33) - 16);
            }
            break;
        case 5: {                               /* delete a range */
            if (n < 2)
                break;
            size_t len = 1 + below(n / 4 + 1), at = below(n - len + 1);
            memmove(buf + at, buf + at + len, n - at - len);
            n -= len;
            break;
        }
        case 6: {                               /* insert random bytes */
            size_t len = 1 + below(16);
            if (n + len > capacity)
                break;
            size_t at = below(n + 1);
            memmove(buf + at + len, buf + at, n - at);
            for (size_t i = 0; i < len; i++)
                buf[at + i] = (uint8_t)rnd();
            n += len;
            break;
        }
        case 7: {                               /* copy a range inside the input */
            if (n < 2)
                break;
            size_t len = 1 + below(n / 2), from = below(n - len + 1), to = below(n - len + 1);
            memmove(buf + to, buf + from, len);
            break;
        }
        case 8: {                               /* splice: a piece of another input */
            if (corpus_count == 0 || n == 0)
                break;
            const struct input *other = &corpus[below(corpus_count)];
            if (other->size == 0)
                break;
            size_t len = 1 + below(other->size < 512 ? other->size : 512);
            if (len > other->size)
                len = other->size;
            size_t from = below(other->size - len + 1);
            size_t to = below(n);
            if (to + len > n)
                len = n - to;
            memcpy(buf + to, other->data + from, len);
            break;
        }
        case 9:                                 /* fill a range with one value */
            if (n) {
                size_t len = 1 + below(32), at = below(n);
                if (at + len > n)
                    len = n - at;
                memset(buf + at, below(2) ? 0xFF : 0x00, len);
            }
            break;
        case 10:                                /* truncate */
            if (n > 1 && below(8) == 0)
                n = 1 + below(n);
            break;
        }
    }
    *size = n;
}

/* ------------------------------------------------------------- crashes -- */

static const char *crash_dir;
static const uint8_t *current_data;
static size_t current_size;
static unsigned timeout_seconds = 10;

static void save_current(const char *why)
{
    if (current_data == NULL || crash_dir == NULL)     /* replaying: nothing to save */
        return;
    char path[4096];
    snprintf(path, sizeof path, "%s/%s-%d", crash_dir, why, (int)getpid());
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) {
        size_t done = 0;
        while (done < current_size) {
            ssize_t w = write(fd, current_data + done, current_size - done);
            if (w <= 0)
                break;
            done += (size_t)w;
        }
        close(fd);
        /* Only async-signal-safe calls here (we may be in a handler). */
        static const char text[] = "fuzz: the input was saved as ";
        (void)!write(2, text, sizeof text - 1);
        (void)!write(2, path, strlen(path));
        (void)!write(2, "\n", 1);
    }
}

static void on_death(void)
{
    save_current("crash");
}

static void on_signal(int signal_number)
{
    save_current(signal_number == SIGALRM ? "timeout" : "crash");
    if (signal_number == SIGALRM) {
        static const char text[] = "fuzz: an input ran too long (a hang in the kernel)\n";
        (void)!write(2, text, sizeof text - 1);
    }
    signal(signal_number, SIG_DFL);
    signal(SIGABRT, SIG_DFL);           /* saved once: not again when aborting */
    raise(signal_number == SIGALRM ? SIGABRT : signal_number);
}

static void run_one(const uint8_t *data, size_t size)
{
    current_data = data;
    current_size = size;
    struct itimerval limit = { { 0, 0 }, { (time_t)timeout_seconds, 0 } };
    setitimer(ITIMER_REAL, &limit, NULL);
    LLVMFuzzerTestOneInput(data, size);
    struct itimerval off = { { 0, 0 }, { 0, 0 } };
    setitimer(ITIMER_REAL, &off, NULL);
    current_data = NULL;
}

/* -save: keep each input that found new coverage as a file, so the next
 * long run starts where this one stopped. Named by a hash of the bytes:
 * the same input found twice is one file. */
static const char *save_dir;

static void save_input(const char *directory, const uint8_t *data, size_t size)
{
    if (directory == NULL)
        return;
    uint64_t h = 0xcbf29ce484222325ull;             /* FNV-1a */
    for (size_t i = 0; i < size; i++)
        h = (h ^ data[i]) * 0x100000001b3ull;
    char path[4096];
    snprintf(path, sizeof path, "%s/input-%016llx", directory, (unsigned long long)h);
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0644);
    if (fd < 0)
        return;                         /* already there, or no room: not fatal */
    if (write(fd, data, size) != (ssize_t)size)
        unlink(path);
    close(fd);
}

static double now_seconds(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

/* ---------------------------------------------------------------- main -- */

int main(int argc, char **argv)
{
    double seconds = 0;
    uint64_t runs = 0, seed = 0;
    bool seeded = false, quiet = false;
    const char *dirs[16];
    size_t dir_count = 0;
    const char *files[256];
    size_t file_count = 0;

    if (LLVMFuzzerInitialize != NULL)
        LLVMFuzzerInitialize(&argc, &argv);
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        bool has_value = i + 1 < argc;
        if (strcmp(a, "-corpus") == 0 && has_value && dir_count < 16)
            dirs[dir_count++] = argv[++i];
        else if (strcmp(a, "-time") == 0 && has_value)
            seconds = atof(argv[++i]);
        else if (strcmp(a, "-runs") == 0 && has_value)
            runs = strtoull(argv[++i], NULL, 0);
        else if (strcmp(a, "-seed") == 0 && has_value) {
            seed = strtoull(argv[++i], NULL, 0);
            seeded = true;
        } else if (strcmp(a, "-max_len") == 0 && has_value)
            max_len = strtoull(argv[++i], NULL, 0);
        else if (strcmp(a, "-timeout") == 0 && has_value)
            timeout_seconds = (unsigned)strtoul(argv[++i], NULL, 0);
        else if (strcmp(a, "-crashes") == 0 && has_value)
            crash_dir = argv[++i];
        else if (strcmp(a, "-save") == 0 && has_value)
            save_dir = argv[++i];
        else if (strcmp(a, "-quiet") == 0)
            quiet = true;
        else if (a[0] != '-' && file_count < 256)
            files[file_count++] = a;
        else {
            fprintf(stderr, "usage: %s [-corpus DIR]... [-time S] [-runs N] [-seed N] "
                    "[-max_len N] [-timeout S] [-crashes DIR] [-save DIR] [-quiet] | FILE...\n", argv[0]);
            return 2;
        }
    }

    if (__sanitizer_set_death_callback != NULL)
        __sanitizer_set_death_callback(on_death);
    signal(SIGALRM, on_signal);
    signal(SIGSEGV, on_signal);
    signal(SIGBUS, on_signal);
    signal(SIGFPE, on_signal);
    signal(SIGABRT, on_signal);         /* panic() in shim.c, assert() */

    /* Reproduce mode: run the given files once each. */
    if (file_count > 0 && dir_count == 0) {
        for (size_t i = 0; i < file_count; i++) {
            uint8_t *data;
            size_t size;
            if (!read_file(files[i], &data, &size)) {
                fprintf(stderr, "fuzz: can't read %s\n", files[i]);
                return 2;
            }
            run_one(data, size);
            free(data);
            printf("fuzz: %s: ran without a problem\n", files[i]);
        }
        return 0;
    }

    rng_state ^= seeded ? seed * 0x9E3779B97F4A7C15ull + 1
                        : (uint64_t)time(NULL) ^ ((uint64_t)getpid() << 32);
    if (rng_state == 0)
        rng_state = 1;
    for (size_t i = 0; i < dir_count; i++)
        load_corpus(dirs[i]);
    if (corpus_count == 0) {
        static const uint8_t nothing[1] = { 0 };
        corpus_add(nothing, sizeof nothing);
    }
    size_t seeds = corpus_count;

    /* The seeds themselves first: each must run cleanly. */
    for (size_t i = 0; i < seeds; i++) {
        run_one(corpus[i].data, corpus[i].size);
        new_coverage();
    }

    size_t capacity = max_len;
    for (size_t i = 0; i < corpus_count; i++)
        if (corpus[i].size > capacity)
            capacity = corpus[i].size;
    uint8_t *buffer = malloc(capacity + 64);
    if (buffer == NULL)
        return 2;

    double start = now_seconds(), last_report = start;
    uint64_t done = 0;
    for (;;) {
        if (runs != 0 && done >= runs)
            break;
        double t = now_seconds();
        if (seconds > 0 && t - start >= seconds)
            break;
        if (runs == 0 && seconds <= 0 && done >= 100000)
            break;                      /* no limit given: a short default */
        const struct input *parent = &corpus[below(corpus_count)];
        size_t size = parent->size;
        memcpy(buffer, parent->data, size);
        mutate(buffer, &size, capacity);
        run_one(buffer, size);
        if (new_coverage()) {
            corpus_add(buffer, size);
            save_input(save_dir, buffer, size);
        }
        done++;
        if (!quiet && t - last_report >= 10) {
            printf("fuzz: %lu runs, %.0f/s, corpus %zu (%zu seeds), %lu edges reached\n",
                   (unsigned long)done, done / (t - start), corpus_count, seeds,
                   (unsigned long)edges_seen);
            fflush(stdout);
            last_report = t;
        }
    }
    double elapsed = now_seconds() - start;
    printf("fuzz: done, %lu runs in %.1f s, corpus %zu (%zu seeds), %lu edges reached\n",
           (unsigned long)done, elapsed, corpus_count, seeds, (unsigned long)edges_seen);
    free(buffer);
    return 0;
}

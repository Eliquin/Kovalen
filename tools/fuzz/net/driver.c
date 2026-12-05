/*
 * driver.c - a small mutation fuzzer for the network stack's harnesses
 * (tools/fuzz/net). The build machine has the sanitizers (gcc's runtime)
 * but no libFuzzer, so this file plays libFuzzer's part: it calls the
 * harness's LLVMFuzzerTestOneInput() with input after input, and the
 * sanitizers (ASan, UBSan) turn any memory error or undefined behaviour
 * into a crash.
 *
 *   netfuzz-TARGET [options] [SEED-FILE-OR-FOLDER ...]
 *     -seed=N            fixed random seed (default 1: runs repeat exactly)
 *     -runs=N            stop after N inputs
 *     -max_total_time=S  stop after S seconds
 *     -max_len=N         inputs are at most N bytes (default 4096)
 *     -crash=FILE        where the input that crashed is written
 *                        (default crash-TARGET.bin)
 *     FILE               run just that input (to reproduce a crash), when
 *                        it is a file and no -runs/-max_total_time is given
 *
 * HOW IT SEARCHES. It keeps a corpus: the seeds, plus every input that
 * reached code no earlier input reached. "Reached" is measured with
 * -fsanitize-coverage=trace-pc: the callback below marks each edge (a
 * jump from one place in the code to another) the first time it runs. Each new input is a
 * corpus entry changed a few times by one of: flipping bits, setting
 * bytes to random or "interesting" values (0, 0xFF, 0x7F, 0x80 ...),
 * inserting, deleting or duplicating a run of bytes, or splicing in a
 * piece of another entry.
 *
 * When the harness crashes, ASan's death callback writes the input to the
 * crash file first, so it can be replayed: netfuzz-TARGET crash-TARGET.bin.
 * An input that runs for more than 10 seconds counts as a crash too (a
 * hang: the kernel would spin forever on it).
 */
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <dirent.h>
#include <sys/stat.h>
#include <signal.h>
#include <unistd.h>
/* From <sanitizer/common_interface_defs.h>, which not every compiler
 * install ships: run `callback` just before a sanitizer ends the program. */
void __sanitizer_set_death_callback(void (*callback)(void));

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);
extern const char *fuzz_target_name;   /* each harness names itself */

/* ------------------------------------------------------------ coverage -- */

/* With -fsanitize-coverage=trace-pc (gcc and clang both have it), every
 * branch of the instrumented code calls __sanitizer_cov_trace_pc(). The
 * pair (where we were, where we are) names an edge; it is hashed into a
 * bitmap of EDGE_MAP bits, as AFL does. Two edges can share a bit - the
 * search gets a little blinder, nothing worse. */
#define EDGE_MAP (1u << 20)
static uint8_t edges[EDGE_MAP / 8];
static uintptr_t previous_pc;
static size_t edges_seen;
static bool new_edge;

void __sanitizer_cov_trace_pc(void)
{
    uintptr_t pc = (uintptr_t)__builtin_return_address(0);
    uint64_t h = (uint64_t)(pc ^ (previous_pc >> 1)) * 0x9E3779B97F4A7C15ull;
    uint32_t bit = (uint32_t)(h >> 44) & (EDGE_MAP - 1);
    previous_pc = pc;
    uint8_t mask = (uint8_t)(1u << (bit & 7));
    if (!(edges[bit >> 3] & mask)) {
        edges[bit >> 3] |= mask;
        edges_seen++;
        new_edge = true;
    }
}

/* -------------------------------------------------------------- random -- */

static uint64_t rng_state = 1;

static uint64_t rnd(void)
{
    uint64_t x = rng_state;             /* xorshift64*: small and fast */
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    rng_state = x;
    return x * 0x2545F4914F6CDD1Dull;
}

static size_t below(size_t n)
{
    return n == 0 ? 0 : (size_t)(rnd() % n);
}

/* -------------------------------------------------------------- corpus -- */

struct entry {
    uint8_t *data;
    size_t size;
};
static struct entry *corpus;
static size_t corpus_count, corpus_capacity;

static void corpus_add(const uint8_t *data, size_t size)
{
    if (corpus_count == corpus_capacity) {
        corpus_capacity = corpus_capacity ? corpus_capacity * 2 : 64;
        corpus = realloc(corpus, corpus_capacity * sizeof *corpus);
        if (corpus == NULL)
            abort();
    }
    uint8_t *copy = malloc(size ? size : 1);
    if (copy == NULL)
        abort();
    memcpy(copy, data, size);
    corpus[corpus_count++] = (struct entry){ copy, size };
}

static bool read_file(const char *path, uint8_t **out, size_t *size, size_t max)
{
    FILE *f = fopen(path, "rb");
    if (f == NULL)
        return false;
    uint8_t *buffer = malloc(max ? max : 1);
    size_t n = buffer ? fread(buffer, 1, max, f) : 0;
    fclose(f);
    if (buffer == NULL)
        return false;
    *out = buffer;
    *size = n;
    return true;
}

static void load_seeds(const char *path, size_t max_len)
{
    struct stat st;
    if (stat(path, &st) != 0) {
        fprintf(stderr, "%s: no such seed file or folder\n", path);
        return;
    }
    if (S_ISDIR(st.st_mode)) {
        DIR *d = opendir(path);
        struct dirent *e;
        while (d != NULL && (e = readdir(d)) != NULL) {
            if (e->d_name[0] == '.')
                continue;
            char full[4096];
            snprintf(full, sizeof full, "%s/%s", path, e->d_name);
            load_seeds(full, max_len);
        }
        if (d != NULL)
            closedir(d);
        return;
    }
    uint8_t *data;
    size_t size;
    if (read_file(path, &data, &size, max_len)) {
        corpus_add(data, size);
        free(data);
    }
}

/* ------------------------------------------------------------ mutating -- */

static const uint8_t interesting[] = { 0x00, 0x01, 0x02, 0x7F, 0x80, 0xFF, 0xFE, 0x40,
                                       0x10, 0x20, 0x08, 0x04, 0x05, 0x06, 0x11, 0x45 };

/* Change `buf` (size *size, room for max) once. */
static void mutate_once(uint8_t *buf, size_t *size, size_t max)
{
    size_t n = *size;
    switch (below(8)) {
    case 0:                                     /* flip a bit */
        if (n)
            buf[below(n)] ^= (uint8_t)(1u << below(8));
        break;
    case 1:                                     /* a random byte */
        if (n)
            buf[below(n)] = (uint8_t)rnd();
        break;
    case 2:                                     /* an interesting byte */
        if (n)
            buf[below(n)] = interesting[below(sizeof interesting)];
        break;
    case 3: {                                   /* insert random bytes */
        size_t k = 1 + below(16);
        if (n + k > max)
            break;
        size_t at = below(n + 1);
        memmove(buf + at + k, buf + at, n - at);
        for (size_t i = 0; i < k; i++)
            buf[at + i] = (uint8_t)rnd();
        *size = n + k;
        break;
    }
    case 4: {                                   /* delete a run */
        if (n == 0)
            break;
        size_t at = below(n), k = 1 + below(n - at < 32 ? n - at : 32);
        memmove(buf + at, buf + at + k, n - at - k);
        *size = n - k;
        break;
    }
    case 5: {                                   /* duplicate a run */
        if (n == 0)
            break;
        size_t at = below(n), k = 1 + below(n - at < 64 ? n - at : 64);
        if (n + k > max)
            break;
        size_t to = below(n + 1);
        uint8_t tmp[64];
        memcpy(tmp, buf + at, k);
        memmove(buf + to + k, buf + to, n - to);
        memcpy(buf + to, tmp, k);
        *size = n + k;
        break;
    }
    case 6: {                                   /* splice in another entry */
        if (corpus_count == 0)
            break;
        const struct entry *e = &corpus[below(corpus_count)];
        if (e->size == 0)
            break;
        size_t from = below(e->size), k = 1 + below(e->size - from);
        size_t at = below(n + 1);
        if (at + k > max)
            k = max - at;
        memcpy(buf + at, e->data + from, k);
        if (at + k > n)
            *size = at + k;
        break;
    }
    default: {                                  /* a 16-bit number, big-endian */
        if (n < 2)
            break;
        size_t at = below(n - 1);
        uint16_t v = below(2) ? (uint16_t)rnd() : (uint16_t)(below(3) ? 0xFFFF : 0x0000);
        buf[at] = (uint8_t)(v >> 8);
        buf[at + 1] = (uint8_t)v;
        break;
    }
    }
}

/* ------------------------------------------------------------- crashes -- */

static const uint8_t *current;
static size_t current_size;
static char crash_path[4096];

static void write_crash(void)
{
    /* ASan's death callback runs first, then its abort() raises SIGABRT:
     * write once. */
    static bool written;
    if (written)
        return;
    written = true;
    FILE *f = fopen(crash_path, "wb");
    if (f != NULL) {
        fwrite(current, 1, current_size, f);
        fclose(f);
        fprintf(stderr, "fuzz: the input that crashed is in %s (%zu bytes)\n", crash_path,
                current_size);
    }
}

static void on_signal(int sig)
{
    write_crash();
    signal(sig, SIG_DFL);
    raise(sig);
}

/* No input may take this long: the kernel code would be stuck in a loop
 * (on the real machine, a CPU spinning for good). */
#define INPUT_SECONDS 10

static void on_alarm(int sig)
{
    (void)sig;
    static const char text[] = "fuzz: an input ran for more than 10 s: a hang\n";
    if (write(2, text, sizeof text - 1) < 0) {
        /* nothing more to be done about it */
    }
    write_crash();
    abort();
}

static void run(const uint8_t *data, size_t size)
{
    current = data;
    current_size = size;
    previous_pc = 0;                    /* edges are the same each run */
    alarm(INPUT_SECONDS);
    LLVMFuzzerTestOneInput(data, size);
    alarm(0);
}

/* ----------------------------------------------------------------- main -- */

int main(int argc, char **argv)
{
    uint64_t seed = 1, runs = 0, seconds = 0;
    size_t max_len = 4096;
    bool limited = false;
    snprintf(crash_path, sizeof crash_path, "crash-%s.bin", fuzz_target_name);
    const char *paths[64];
    int path_count = 0;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (strncmp(a, "-seed=", 6) == 0)
            seed = strtoull(a + 6, NULL, 0);
        else if (strncmp(a, "-runs=", 6) == 0)
            runs = strtoull(a + 6, NULL, 0), limited = true;
        else if (strncmp(a, "-max_total_time=", 16) == 0)
            seconds = strtoull(a + 16, NULL, 0), limited = true;
        else if (strncmp(a, "-max_len=", 9) == 0)
            max_len = (size_t)strtoull(a + 9, NULL, 0);
        else if (strncmp(a, "-crash=", 7) == 0)
            snprintf(crash_path, sizeof crash_path, "%s", a + 7);
        else if (a[0] == '-') {
            fprintf(stderr, "unknown option %s\n", a);
            return 2;
        } else if (path_count < 64)
            paths[path_count++] = a;
    }
    if (max_len < 16)
        max_len = 16;
    rng_state = seed ? seed : 1;
    __sanitizer_set_death_callback(write_crash);
    signal(SIGSEGV, on_signal);
    signal(SIGABRT, on_signal);
    signal(SIGFPE, on_signal);
    signal(SIGALRM, on_alarm);

    /* One file and no limits: reproduce it, once. */
    struct stat st;
    if (!limited && path_count == 1 && stat(paths[0], &st) == 0 && S_ISREG(st.st_mode)) {
        uint8_t *data;
        size_t size;
        if (!read_file(paths[0], &data, &size, 1 << 20))
            return 2;
        run(data, size);
        printf("%s: %s ran without a crash\n", fuzz_target_name, paths[0]);
        free(data);
        return 0;
    }
    for (int i = 0; i < path_count; i++)
        load_seeds(paths[i], max_len);
    if (corpus_count == 0)
        corpus_add((const uint8_t *)"", 0);
    /* The seeds first, each as it is. */
    size_t seeds = corpus_count;
    for (size_t i = 0; i < seeds; i++)
        run(corpus[i].data, corpus[i].size);

    uint8_t *buf = malloc(max_len);
    if (buf == NULL)
        return 2;
    time_t start = time(NULL), last_report = start;
    uint64_t done = 0;
    while ((runs == 0 || done < runs) && (seconds == 0 || (uint64_t)(time(NULL) - start) < seconds)) {
        if (!limited && done >= 100000)
            break;                              /* no limit given: a short run */
        const struct entry *e = &corpus[below(corpus_count)];
        size_t size = e->size < max_len ? e->size : max_len;
        memcpy(buf, e->data, size);
        int changes = 1 + (int)below(6);
        for (int c = 0; c < changes; c++)
            mutate_once(buf, &size, max_len);
        new_edge = false;
        run(buf, size);
        if (new_edge)
            corpus_add(buf, size);
        done++;
        if (time(NULL) - last_report >= 10) {
            last_report = time(NULL);
            fprintf(stderr, "%s: %lu inputs, %zu edges, corpus %zu\n", fuzz_target_name,
                    (unsigned long)done, edges_seen, corpus_count);
        }
    }
    printf("%s: %lu inputs in %lus without a crash (%zu edges reached, corpus %zu)\n",
           fuzz_target_name, (unsigned long)done, (unsigned long)(time(NULL) - start),
           edges_seen, corpus_count);
    free(buf);
    return 0;
}

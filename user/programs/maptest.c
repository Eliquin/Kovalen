/*
 * maptest - tests memory on demand and SYS_MEMORY (abi/memory.h) the way a
 * program uses them: first-touch zero pages, partial unmapping, changing
 * protection, file mappings (private copy-on-write, shared with
 * write-back), the page cache shared with read() and write(), giving
 * pages back, and futexes shared between two programs.
 *
 *   maptest                   every single-program check; exit code =
 *                             number of failures
 *   maptest write-readonly    writes to a page it made read-only (must be
 *                             ended by the kernel: a crash)
 *   maptest past-end          touches a file mapping past the file's end
 *                             (must crash)
 *   maptest oom MIB GO        maps MIB MiB, waits until the file GO exists,
 *                             then touches every page (the kernel test
 *                             takes the RAM away first: must be ended with
 *                             EXIT_OUT_OF_MEMORY)
 *   maptest hold MIB          maps MIB MiB, touches every page, then sleeps
 *                             (the big program out-of-memory should end)
 *   maptest hot FILE PAGES HOT READY
 *   maptest cold PAGES READY GO   (K851: memory to compress, checked after;
 *                                  exit 0 all intact, 3 a page differs)
 *   maptest churn PAGES READY GO [SHARE [HOT]]
 *                                 (K851 review: keeps touching, checking
 *                                  and changing random pages while the
 *                                  kernel compresses the rest - PAGES /
 *                                  SHARE a round, SHARE 8 if not given;
 *                                  HOT 1: 9 touches in 10 go to the first
 *                                  tenth, as a program's working set;
 *                                  exit 0, or 3 when a page lost a write)
 *                             maps PAGES pages of FILE shared, reads each
 *                             once, makes READY, then keeps reading the
 *                             first HOT pages (K845) until it is ended
 *   maptest write-shared FILE PAGES GO
 *                             maps PAGES pages of FILE shared and writable,
 *                             writes 0x5A at the start of each page, makes
 *                             the file GO, then sleeps (the page cache sees
 *                             the writes only in the page tables)
 *   maptest on-touch MIB      maps MIB MiB promised on touch
 *                             (MEMORY_ON_TOUCH, K586) and writes every page;
 *                             exit 0 if all were promised (the kernel test
 *                             runs it in a resource group too small: it
 *                             must be ended with EXIT_OUT_OF_MEMORY)
 *   maptest on-touch-read MIB the same, but the pages are first touched by
 *                             the kernel: file reads into them (the copy
 *                             fails, the program ends on its way back)
 *   maptest on-touch-bystander MIB MS
 *                             MIB MiB promised on touch, written, checked
 *                             and given back over and over for MS ms;
 *                             exit 0 (runs beside a program being ended
 *                             for a refused touch: it must not be hurt)
 *   maptest on-touch-exit-race MIB
 *                             four threads keep touching and giving back
 *                             MIB MiB promised on touch while the main
 *                             thread ends the program (exit 0)
 *   maptest unmap-under-toucher [FILE]
 *                             (K1711) a second thread keeps reading 16
 *                             pages (anonymous, or FILE mapped shared)
 *                             while the main thread unmaps them: the
 *                             reader must be ended by its next touch
 *                             (a crash); exit 12 if it read the pages
 *                             after the unmap, 13 if it lived on
 *   maptest read-while-truncated FILE PAGES READY
 *                             (K1711) maps PAGES pages of FILE shared,
 *                             makes READY after reading them all, then
 *                             keeps reading until the kernel test's
 *                             truncation of FILE ends it (a crash); exit
 *                             5 if a page read back wrong
 *   maptest sync-fails-exit FILE PAGES GO BROKEN
 *   maptest sync-fails-unmap FILE PAGES GO BROKEN UNMAPPED HEALED
 *                             (K1711) maps PAGES pages of FILE shared and
 *                             writable, fills page n with 0xC0 + n, makes
 *                             GO and waits for BROKEN (the kernel test's
 *                             disk then refuses writes): MEMORY_SYNC must
 *                             say -EIO. -exit then ends at once (the
 *                             changes must be kept). -unmap unmaps the
 *                             first half (it must happen), makes UNMAPPED,
 *                             waits for HEALED (the disk works again and
 *                             the flusher has run): a MEMORY_SYNC of the
 *                             second half must report the unmap's failed
 *                             write, -EIO, once - the next one says 0
 *   maptest futex-wait FILE   maps FILE shared, sleeps on a futex in it
 *   maptest futex-wake FILE   wakes that futex from another program
 *   maptest futex-timeout FILE  sleeps on it with a 100 ms timeout
 *   maptest futex-shm         the same through shared memory: starts a
 *                             child (futex-shm-child) that sends it a
 *                             shared memory handle and wakes it
 *   maptest touch-futex       FUTEX_WAIT on a page never touched (the
 *                             kernel reads it under a spinlock: the fault
 *                             is refused, retried without the lock)
 *   maptest futex-gone-a PORT GO, futex-gone-b PORT GO
 *                             a shared object destroyed while both
 *                             programs' threads sleep on futexes in it
 *                             (the kernel test drives it: memory_test.c)
 * The kernel tests that run it are in src/proc/memory_test.c.
 */
#include "kovalen.h"

static int failures;

#define CHECK(condition)                                                       \
    do {                                                                       \
        if (!(condition)) {                                                    \
            printf("maptest: FAILED line %d: %s\n", __LINE__, #condition);     \
            failures++;                                                        \
        }                                                                      \
    } while (0)

#define PAGE 4096u
#define TEST_FILE "/tmp/maptest-file"

static void *map_anonymous(size_t length, uint32_t prot)
{
    int err;
    void *p = memory_map_ex(NULL, length, prot, MEMORY_PRIVATE | MEMORY_ANONYMOUS, -1, 0, &err);
    if (p == NULL)
        printf("maptest: anonymous map of %lu bytes: %s\n", (unsigned long)length,
               error_name(err));
    return p;
}

/* A byte of the test file's pattern. */
static uint8_t pattern(size_t i)
{
    return (uint8_t)(i * 7 + i / PAGE);
}

/* /tmp/maptest-file: `size` bytes of pattern(). A handle open read+write. */
static int make_file(size_t size)
{
    int h = file_open(TEST_FILE, FILE_READ | FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
    if (h < 0)
        return h;
    static uint8_t chunk[PAGE];
    for (size_t done = 0; done < size;) {
        size_t n = size - done < PAGE ? size - done : PAGE;
        for (size_t i = 0; i < n; i++)
            chunk[i] = pattern(done + i);
        if (file_write(h, chunk, n) != (long)n) {
            handle_close(h);
            return -EIO;
        }
        done += n;
    }
    return h;
}

static uint8_t read_byte_at(int handle, size_t at)
{
    uint8_t byte = 0xEE;
    file_seek(handle, (int64_t)at, SEEK_SET);
    file_read(handle, &byte, 1);
    return byte;
}

/* 1. Anonymous memory is given on first touch, zeroed. */
static void test_first_touch(void)
{
    const size_t length = 64u << 20;            /* 64 MiB: mostly never touched */
    uint8_t *p = map_anonymous(length, MEMORY_READ | MEMORY_WRITE);
    CHECK(p != NULL);
    if (p == NULL)
        return;
    bool zero = true;
    for (size_t at = 0; at < length; at += 4u << 20)
        zero &= p[at] == 0 && p[at + 4095] == 0;
    CHECK(zero);
    p[12345] = 0x5A;
    p[length - 1] = 0xA5;
    CHECK(p[12345] == 0x5A && p[length - 1] == 0xA5);
    CHECK(memory_unmap_range(p, length) == 0);

    /* The old call: still a whole read/write mapping, zeroed. */
    uint8_t *old = memory_map(3 * PAGE, NULL);
    CHECK(old != NULL);
    if (old) {
        CHECK(old[0] == 0 && old[3 * PAGE - 1] == 0);
        old[PAGE] = 1;
        CHECK(memory_unmap(old) == 0);
    }
}

/* 2. Unmapping part of a mapping, re-mapping the hole, and the old call
 *    still removing every piece. */
static void test_partial_unmap(void)
{
    uint8_t *p = map_anonymous(8 * PAGE, MEMORY_READ | MEMORY_WRITE);
    CHECK(p != NULL);
    if (p == NULL)
        return;
    for (int i = 0; i < 8; i++)
        p[i * PAGE] = (uint8_t)(i + 1);
    CHECK(memory_unmap_range(p + 2 * PAGE, 2 * PAGE) == 0);
    CHECK(p[0] == 1 && p[PAGE] == 2 && p[4 * PAGE] == 5 && p[7 * PAGE] == 8);
    /* The hole is free: FIXED_NOREPLACE may map there, not over page 1. */
    int err;
    uint8_t *hole = memory_map_ex(p + 2 * PAGE, 2 * PAGE, MEMORY_READ | MEMORY_WRITE,
                                  MEMORY_PRIVATE | MEMORY_ANONYMOUS | MEMORY_FIXED_NOREPLACE,
                                  -1, 0, &err);
    CHECK(hole == p + 2 * PAGE);
    if (hole)
        CHECK(hole[0] == 0);                    /* new memory: zero again */
    CHECK(memory_map_ex(p + PAGE, PAGE, MEMORY_READ, MEMORY_PRIVATE | MEMORY_ANONYMOUS |
                        MEMORY_FIXED_NOREPLACE, -1, 0, &err) == NULL && err == -EEXIST);
    /* MEMORY_FIXED replaces: page 4 becomes fresh zeroes. */
    uint8_t *fixed = memory_map_ex(p + 4 * PAGE, PAGE, MEMORY_READ | MEMORY_WRITE,
                                   MEMORY_PRIVATE | MEMORY_ANONYMOUS | MEMORY_FIXED, -1, 0,
                                   &err);
    CHECK(fixed == p + 4 * PAGE && p[4 * PAGE] == 0 && p[5 * PAGE] == 6);
    /* Unmapping a range with holes in it is fine. */
    CHECK(memory_unmap_range(p, 8 * PAGE) == 0);
    CHECK(memory_unmap_range(p, 8 * PAGE) == 0);

    /* SYS_MEMORY_UNMAP of a mapping split by MEMORY_PROTECT: all pieces. */
    uint8_t *q = memory_map(4 * PAGE, NULL);
    CHECK(q != NULL);
    if (q) {
        CHECK(memory_protect(q + PAGE, PAGE, MEMORY_READ) == 0);
        CHECK(memory_unmap(q) == 0);
        CHECK(memory_protect(q + 2 * PAGE, PAGE, MEMORY_READ) == -ENOMEM);  /* gone */
    }
    /* The program's own code and stack can't be unmapped or replaced. */
    uintptr_t code = (uintptr_t)&test_partial_unmap & ~(uintptr_t)(PAGE - 1);
    CHECK(memory_unmap_range((void *)code, PAGE) == -EINVAL);
    CHECK(memory_map_ex((void *)code, PAGE, MEMORY_READ, MEMORY_PRIVATE | MEMORY_ANONYMOUS |
                        MEMORY_FIXED, -1, 0, &err) == NULL && err == -EINVAL);
}

/* 3. Protection changes (writing to a read-only page: "write-readonly"). */
static void test_protect(void)
{
    uint8_t *p = map_anonymous(4 * PAGE, MEMORY_READ | MEMORY_WRITE);
    CHECK(p != NULL);
    if (p == NULL)
        return;
    p[PAGE] = 42;
    CHECK(memory_protect(p, 4 * PAGE, MEMORY_READ) == 0);
    CHECK(p[PAGE] == 42 && p[3 * PAGE] == 0);       /* readable, contents kept */
    CHECK(memory_protect(p, 4 * PAGE, MEMORY_READ | MEMORY_WRITE) == 0);
    p[PAGE] = 43;
    CHECK(p[PAGE] == 43);
    CHECK(memory_protect(p, 4 * PAGE, MEMORY_NONE) == 0);
    /* K93: the kernel refuses "no access" memory too - a system call
     * handed it fails as the program's own access would. */
    int ends[2];
    CHECK(pipe_create(ends, PIPE_NONBLOCK) == 0);
    CHECK(file_write(ends[1], p + PAGE, 1) == -EFAULT);    /* reading it */
    CHECK(file_write(ends[1], "x", 1) == 1);
    CHECK(file_read(ends[0], p + PAGE, 1) == -EFAULT);     /* writing it */
    /* ...and a name in it ("+", 43, then zeros): not even looked up. */
    CHECK(file_open((const char *)p + PAGE, FILE_READ) == -EFAULT);
    handle_close(ends[0]);
    handle_close(ends[1]);
    CHECK(memory_protect(p + PAGE, PAGE, MEMORY_READ) == 0);
    CHECK(p[PAGE] == 43);                           /* kept through "no access" */
    CHECK(memory_protect(p, PAGE, MEMORY_READ | MEMORY_EXEC) == -EPERM);
    CHECK(memory_protect(p, 5 * PAGE, MEMORY_READ) == -ENOMEM);   /* past the end */
    CHECK(memory_unmap_range(p, 4 * PAGE) == 0);
    /* Many alternating changes merge back: no region limit is reached. */
    uint8_t *q = map_anonymous(64 * PAGE, MEMORY_READ | MEMORY_WRITE);
    CHECK(q != NULL);
    if (q) {
        for (int round = 0; round < 50; round++) {
            for (int i = 0; i < 64; i += 2)
                CHECK(memory_protect(q + i * PAGE, PAGE, MEMORY_READ) == 0);
            CHECK(memory_protect(q, 64 * PAGE, MEMORY_READ | MEMORY_WRITE) == 0);
        }
        q[63 * PAGE] = 1;
        CHECK(memory_unmap_range(q, 64 * PAGE) == 0);
    }
}

/* 4. A private file mapping: the file's bytes, and writes stay private. */
static void test_file_private(void)
{
    const size_t size = 3 * PAGE + 100;
    int h = make_file(size);
    CHECK(h >= 0);
    if (h < 0)
        return;
    int err;
    uint8_t *p = memory_map_ex(NULL, 4 * PAGE, MEMORY_READ | MEMORY_WRITE, MEMORY_PRIVATE,
                               h, 0, &err);
    CHECK(p != NULL);
    if (p) {
        bool same = true;
        for (size_t i = 0; i < size; i++)
            same &= p[i] == pattern(i);
        CHECK(same);
        CHECK(p[size] == 0 && p[4 * PAGE - 1] == 0);   /* the last page's tail */
        p[PAGE + 5] = (uint8_t)~pattern(PAGE + 5);     /* copy-on-write */
        CHECK(p[PAGE + 5] == (uint8_t)~pattern(PAGE + 5));
        CHECK(read_byte_at(h, PAGE + 5) == pattern(PAGE + 5));   /* file unchanged */
        /* A write to the file shows in pages not copied yet... */
        uint8_t b = 0x77;
        file_seek(h, 2 * PAGE, SEEK_SET);
        CHECK(file_write(h, &b, 1) == 1);
        CHECK(p[2 * PAGE] == 0x77);
        /* ...but not in our own copy. */
        file_seek(h, PAGE + 5, SEEK_SET);
        CHECK(file_write(h, &b, 1) == 1);
        CHECK(p[PAGE + 5] == (uint8_t)~pattern(PAGE + 5));
        /* MEMORY_ADVICE_DONT_NEED drops our copy: the file again. */
        CHECK(memory_advise(p + PAGE, PAGE, MEMORY_ADVICE_DONT_NEED) == 0);
        CHECK(p[PAGE + 5] == 0x77);
        CHECK(memory_unmap_range(p, 4 * PAGE) == 0);
    }
    /* Offsets: page-aligned only; a mapping may start inside the file. */
    CHECK(memory_map_ex(NULL, PAGE, MEMORY_READ, MEMORY_PRIVATE, h, 100, &err) == NULL &&
          err == -EINVAL);
    uint8_t *second = memory_map_ex(NULL, PAGE, MEMORY_READ, MEMORY_PRIVATE, h, 2 * PAGE, &err);
    CHECK(second != NULL && second[1] == pattern(2 * PAGE + 1));
    if (second)
        memory_unmap_range(second, PAGE);
    handle_close(h);
    /* A read-only handle: private mappings may still be written (own copy). */
    int ro = file_open(TEST_FILE, FILE_READ);
    CHECK(ro >= 0);
    uint8_t *q = memory_map_ex(NULL, PAGE, MEMORY_READ | MEMORY_WRITE, MEMORY_PRIVATE, ro, 0,
                               &err);
    CHECK(q != NULL);
    if (q) {
        q[0] = 9;
        CHECK(q[0] == 9);
        memory_unmap_range(q, PAGE);
    }
    /* But not shared writable ones. */
    CHECK(memory_map_ex(NULL, PAGE, MEMORY_READ | MEMORY_WRITE, MEMORY_SHARED, ro, 0,
                        &err) == NULL && err == -EACCES);
    uint8_t *r = memory_map_ex(NULL, PAGE, MEMORY_READ, MEMORY_SHARED, ro, 0, &err);
    CHECK(r != NULL);
    if (r) {
        CHECK(memory_protect(r, PAGE, MEMORY_READ | MEMORY_WRITE) == -EACCES);
        memory_unmap_range(r, PAGE);
    }
    handle_close(ro);
    CHECK(file_delete(TEST_FILE) == 0);         /* nothing holds it open now */
}

/* 5. A shared file mapping: one page cache for mappings and read/write,
 *    written back on sync and unmap. */
static void test_file_shared(void)
{
    const size_t size = 2 * PAGE;
    int h = make_file(size);
    CHECK(h >= 0);
    if (h < 0)
        return;
    int err;
    uint8_t *a = memory_map_ex(NULL, size, MEMORY_READ | MEMORY_WRITE, MEMORY_SHARED, h, 0,
                               &err);
    uint8_t *b = memory_map_ex(NULL, size, MEMORY_READ, MEMORY_SHARED, h, 0, &err);
    CHECK(a != NULL && b != NULL);
    if (a == NULL || b == NULL)
        return;
    int other = file_open(TEST_FILE, FILE_READ);   /* a separate open */
    CHECK(other >= 0);
    a[10] = 0xAB;
    CHECK(b[10] == 0xAB);                          /* the same page */
    CHECK(read_byte_at(other, 10) == 0xAB);        /* and read() sees it */
    /* write() shows in the mappings at once. */
    uint8_t byte = 0xCD;
    file_seek(h, PAGE + 1, SEEK_SET);
    CHECK(file_write(h, &byte, 1) == 1);
    CHECK(a[PAGE + 1] == 0xCD && b[PAGE + 1] == 0xCD);
    CHECK(memory_sync(a, size, MEMORY_SYNC_NOW) == 0);
    CHECK(memory_sync(a, size, 1u << 7) == -EINVAL);
    a[PAGE + 2] = 0xEF;
    CHECK(memory_unmap_range(a, size) == 0);       /* writes back */
    CHECK(memory_unmap_range(b, size) == 0);
    handle_close(other);
    handle_close(h);
    /* No mapping, no cache now: what read() finds is in the file itself. */
    int again = file_open(TEST_FILE, FILE_READ);
    CHECK(again >= 0);
    CHECK(read_byte_at(again, 10) == 0xAB);
    CHECK(read_byte_at(again, PAGE + 1) == 0xCD);
    CHECK(read_byte_at(again, PAGE + 2) == 0xEF);
    CHECK(read_byte_at(again, 11) == pattern(11));
    handle_close(again);
    CHECK(file_delete(TEST_FILE) == 0);
}

/* 6. Giving pages back. */
static void test_dont_need(void)
{
    uint8_t *p = map_anonymous(4 * PAGE, MEMORY_READ | MEMORY_WRITE);
    CHECK(p != NULL);
    if (p == NULL)
        return;
    p[0] = 1;
    p[3 * PAGE] = 2;
    CHECK(memory_advise(p, 4 * PAGE, MEMORY_ADVICE_DONT_NEED) == 0);
    CHECK(p[0] == 0 && p[3 * PAGE] == 0);
    CHECK(memory_advise(p, 4 * PAGE, MEMORY_ADVICE_SEQUENTIAL) == 0);
    CHECK(memory_advise(p, 4 * PAGE, 99) == -EINVAL);
    CHECK(memory_advise(p, 5 * PAGE, MEMORY_ADVICE_NORMAL) == -ENOMEM);
    CHECK(memory_unmap_range(p, 4 * PAGE) == 0);
    /* Shared memory keeps its contents. */
    int shm = shm_create(PAGE);
    CHECK(shm >= 0);
    int err;
    uint8_t *s = shm_map(shm, MAP_READ | MAP_WRITE, &err);
    CHECK(s != NULL);
    if (s) {
        s[5] = 55;
        CHECK(memory_advise(s, PAGE, MEMORY_ADVICE_DONT_NEED) == 0);
        CHECK(s[5] == 55);
        CHECK(memory_unmap(s) == 0);
    }
    handle_close(shm);
    /* Shared anonymous memory works like any memory here. */
    uint8_t *sa = memory_map_ex(NULL, 2 * PAGE, MEMORY_READ | MEMORY_WRITE,
                                MEMORY_SHARED | MEMORY_ANONYMOUS, -1, 0, &err);
    CHECK(sa != NULL);
    if (sa) {
        CHECK(sa[PAGE] == 0);
        sa[PAGE] = 3;
        CHECK(sa[PAGE] == 3);
        CHECK(memory_unmap_range(sa, 2 * PAGE) == 0);
    }
}

/* 7. A heap that grows and shrinks (malloc gives back its spare arena's
 *    pages): what it holds stays right. */
static void test_heap(void)
{
    enum { COUNT = 64 };
    uint8_t *blocks[COUNT];
    for (int round = 0; round < 3; round++) {
        for (int i = 0; i < COUNT; i++) {
            blocks[i] = malloc(20000 + (size_t)i * 1000);
            CHECK(blocks[i] != NULL);
            if (blocks[i])
                memset(blocks[i], i, 20000);
        }
        bool ok = true;
        for (int i = 0; i < COUNT; i++)
            ok &= blocks[i] == NULL || (blocks[i][0] == i && blocks[i][19999] == i);
        CHECK(ok);
        for (int i = 0; i < COUNT; i++)
            free(blocks[i]);
    }
    uint8_t *z = calloc(1, 300000);
    CHECK(z != NULL && z[299999] == 0);
    free(z);
}

static int run_all(void)
{
    test_first_touch();
    test_partial_unmap();
    test_protect();
    test_file_private();
    test_file_shared();
    test_dont_need();
    test_heap();
    if (failures == 0)
        printf("maptest: all passed\n");
    return failures;
}

/* --------------------------------------------- modes the kernel test uses -- */

static int write_readonly(void)
{
    volatile uint8_t *p = map_anonymous(PAGE, MEMORY_READ | MEMORY_WRITE);
    if (p == NULL || memory_protect((void *)p, PAGE, MEMORY_READ) < 0)
        return 2;
    p[0] = 1;                                   /* the kernel ends us here */
    return 1;
}

static int past_end(void)
{
    int h = make_file(100);
    if (h < 0)
        return 2;
    int err;
    volatile uint8_t *p = memory_map_ex(NULL, 2 * PAGE, MEMORY_READ, MEMORY_SHARED, h, 0, &err);
    if (p == NULL || p[99] != pattern(99) || p[100] != 0)
        return 3;
    return p[PAGE];                             /* wholly past the end: crash */
}

static uint64_t number(const char *text)
{
    uint64_t value = 0;
    for (; *text >= '0' && *text <= '9'; text++)
        value = value * 10 + (uint64_t)(*text - '0');
    return value;
}

static int out_of_memory(const char *mib_text, const char *go)
{
    size_t length = (size_t)number(mib_text) << 20;
    volatile uint8_t *p = map_anonymous(length, MEMORY_READ | MEMORY_WRITE);
    if (p == NULL)
        return 2;
    struct file_info info;
    uint64_t deadline = uptime_ms() + 30000;
    while (file_stat(go, &info) < 0) {
        if (uptime_ms() > deadline)
            return 3;
        sleep_ms(10);
    }
    for (size_t at = 0; at < length; at += PAGE)
        p[at] = 1;                              /* ends us when RAM runs out */
    return 0;
}

static int hold(const char *mib_text)
{
    size_t length = (size_t)number(mib_text) << 20;
    volatile uint8_t *p = map_anonymous(length, MEMORY_READ | MEMORY_WRITE);
    if (p == NULL)
        return 2;
    for (size_t at = 0; at < length; at += PAGE)
        p[at] = 1;
    for (;;)
        sleep_ms(1000);                         /* until it is ended */
}

static int write_shared(const char *path, const char *pages_text, const char *go)
{
    size_t length = (size_t)number(pages_text) * PAGE;
    int h = file_open(path, FILE_READ | FILE_WRITE);
    if (h < 0)
        return 2;
    int err;
    volatile uint8_t *p = memory_map_ex(NULL, length, MEMORY_READ | MEMORY_WRITE,
                                        MEMORY_SHARED, h, 0, &err);
    handle_close(h);                            /* the mapping keeps it open */
    if (p == NULL)
        return 3;
    for (size_t at = 0; at < length; at += PAGE)
        p[at] = 0x5A;
    int g = file_open(go, FILE_WRITE | FILE_CREATE);
    if (g < 0)
        return 4;
    handle_close(g);
    for (;;)
        sleep_ms(1000);                         /* until it is ended */
}

/* K851: what page i of the cold mode holds - a quarter each all-zero,
 * text-like, a repeating word pattern, and noise that doesn't compress. */
static void cold_fill(uint8_t *page, size_t i)
{
    switch (i % 4) {
    case 0:
        memset(page, 0, PAGE);
        break;
    case 1:
        for (size_t b = 0; b < PAGE; b++)
            page[b] = (uint8_t)("compressed memory keeps cold pages "[(b + i) % 35]);
        break;
    case 2:
        for (size_t b = 0; b < PAGE; b += 8) {
            uint64_t w = (uint64_t)i * 0x9e3779b97f4a7c15ull + (b / 64);
            memcpy(page + b, &w, 8);
        }
        break;
    default: {
        uint64_t s = (uint64_t)i * 0x2545f4914f6cdd1dull + 1;
        for (size_t b = 0; b < PAGE; b += 8) {
            s ^= s << 13;
            s ^= s >> 7;
            s ^= s << 17;
            memcpy(page + b, &s, 8);
        }
        break;
    }
    }
}

/*
 * K851: fill PAGES pages of private memory (cold_fill), write their
 * address (16 hex digits) to READY, touch nothing until GO exists, then
 * give back the second half (its pages may be compressed: the unmap frees
 * them), delete READY and wait until GO is gone (the kernel test counts
 * what is still compressed), and check the first half page by page.
 */
static int cold_pages(const char *pages_text, const char *ready, const char *go)
{
    size_t pages = (size_t)number(pages_text);
    if (pages < 2)
        return 2;
    int err;
    uint8_t *buf = memory_map(pages * PAGE, &err);
    if (buf == NULL)
        return 4;
    for (size_t i = 0; i < pages; i++)
        cold_fill(buf + i * PAGE, i);
    char text[17];
    uintptr_t a = (uintptr_t)buf;
    for (int d = 15; d >= 0; d--, a >>= 4)
        text[d] = "0123456789abcdef"[a & 15];
    text[16] = 0;
    int g = file_open(ready, FILE_WRITE | FILE_CREATE);
    if (g < 0)
        return 5;
    bool written = file_write(g, text, 16) == 16;
    handle_close(g);
    if (!written)
        return 5;
    for (;;) {
        int h = file_open(go, FILE_READ);
        if (h >= 0) {
            handle_close(h);
            break;
        }
        sleep_ms(10);
    }
    if (memory_unmap_range(buf + (pages / 2) * PAGE, (pages - pages / 2) * PAGE) != 0)
        return 6;
    if (file_delete(ready) != 0)
        return 5;
    for (;;) {
        int h = file_open(go, FILE_READ);
        if (h < 0)
            break;
        handle_close(h);
        sleep_ms(10);
    }
    static uint8_t expect[PAGE];
    for (size_t i = 0; i < pages / 2; i++) {
        cold_fill(expect, i);
        if (memcmp(buf + i * PAGE, expect, PAGE) != 0) {
            printf("maptest cold: page %zu differs\n", i);
            return 3;
        }
    }
    return 0;
}

/*
 * K851 review: PAGES pages, each holding its own pattern and a counter
 * in its first 8 bytes. Until GO exists, pick pages at random: check the
 * page (its pattern, and the counter we last wrote), then count it up.
 * An eighth of the pages per round, so most stay cold long enough to be
 * compressed while others are touched mid-way - the kernel test
 * compresses again and again meanwhile. A write lost or a page mixed up
 * shows as a wrong counter or pattern. Then every page is checked once
 * more. READY is made once the pages are filled.
 */
static int churn_pages(const char *pages_text, const char *ready, const char *go,
                       const char *share_text, const char *hot_text)
{
    bool hot = hot_text != NULL && number(hot_text) == 1;
    size_t pages = (size_t)number(pages_text);
    size_t share = share_text != NULL ? (size_t)number(share_text) : 8;
    if (pages < 8 || pages > 65536 || share < 1 || share > pages)
        return 2;
    int err;
    uint8_t *buf = memory_map(pages * PAGE, &err);
    uint64_t *count = memory_map(pages * sizeof(uint64_t), &err);
    if (buf == NULL || count == NULL)
        return 4;
    for (size_t i = 0; i < pages; i++) {
        cold_fill(buf + i * PAGE, i);
        memset(buf + i * PAGE, 0, 8);
        count[i] = 0;
    }
    int g = file_open(ready, FILE_WRITE | FILE_CREATE);
    if (g < 0)
        return 5;
    handle_close(g);
    static uint8_t expect[PAGE];
    uint64_t seed = 0x9e3779b97f4a7c15ull;
    for (uint64_t round = 0;; round++) {
        if ((round & 63) == 0) {
            int h = file_open(go, FILE_READ);
            if (h >= 0) {
                handle_close(h);
                break;
            }
        }
        for (size_t k = 0; k < pages / share; k++) {
            seed ^= seed << 13;
            seed ^= seed >> 7;
            seed ^= seed << 17;
            size_t i = hot && seed % 10 != 0 ? (size_t)((seed >> 8) % (pages / 10))
                                             : (size_t)(seed % pages);
            uint8_t *page = buf + i * PAGE;
            uint64_t seen;
            memcpy(&seen, page, 8);
            cold_fill(expect, i);
            if (seen != count[i] || memcmp(page + 8, expect + 8, PAGE - 8) != 0) {
                printf("maptest churn: page %zu: counter %llu, expected %llu\n", i,
                       (unsigned long long)seen, (unsigned long long)count[i]);
                return 3;
            }
            count[i]++;
            memcpy(page, &count[i], 8);
        }
        sleep_ms(1);
    }
    for (size_t i = 0; i < pages; i++) {
        uint64_t seen;
        memcpy(&seen, buf + i * PAGE, 8);
        cold_fill(expect, i);
        if (seen != count[i] || memcmp(buf + i * PAGE + 8, expect + 8, PAGE - 8) != 0) {
            printf("maptest churn: page %zu differs at the end\n", i);
            return 3;
        }
    }
    return 0;
}

/*
 * K845: map PAGES pages of a file (shared, read), read every page once,
 * say so in READY, then keep reading the first HOT pages - a running
 * program's code and data, which the page cache's reclaim must keep while
 * it takes the pages nobody uses. Until it is ended.
 */
static int hot_pages(const char *path, const char *pages_text, const char *hot_text,
                     const char *ready)
{
    size_t pages = (size_t)number(pages_text), hot = (size_t)number(hot_text);
    if (pages == 0 || hot > pages)
        return 2;
    int h = file_open(path, FILE_READ);
    if (h < 0)
        return 3;
    int err;
    volatile const uint8_t *p = memory_map_ex(NULL, pages * PAGE, MEMORY_READ, MEMORY_SHARED,
                                              h, 0, &err);
    handle_close(h);                            /* the mapping keeps it open */
    if (p == NULL)
        return 4;
    unsigned sum = 0;
    for (size_t i = 0; i < pages; i++)
        sum += p[i * PAGE];
    int g = file_open(ready, FILE_WRITE | FILE_CREATE);
    if (g < 0)
        return 5;
    handle_close(g);
    for (;;) {
        for (size_t i = 0; i < hot; i++)
            sum += p[i * PAGE];
        sleep_ms(1);                            /* (a one-CPU machine too) */
    }
    return (int)(sum & 0);
}

/* MIB MiB promised on touch, written by the program itself or (`by_read`)
 * by the kernel, reading a 64 KiB file into it piece by piece. */
static int on_touch(const char *mib_text, bool by_read)
{
    size_t length = (size_t)number(mib_text) << 20;
    int err;
    volatile uint8_t *p = memory_map_ex(NULL, length, MEMORY_READ | MEMORY_WRITE,
                                        MEMORY_PRIVATE | MEMORY_ANONYMOUS | MEMORY_ON_TOUCH,
                                        -1, 0, &err);
    if (p == NULL) {
        printf("maptest: on-touch map of %lu bytes: %s\n", (unsigned long)length,
               error_name(err));
        return 2;
    }
    if (!by_read) {
        for (size_t at = 0; at < length; at += PAGE)
            p[at] = 1;                          /* ends us if a promise is refused */
        return 0;
    }
    static uint8_t piece[64 * 1024];
    const char *path = "/tmp/maptest-on-touch";
    int h = file_open(path, FILE_READ | FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
    if (h < 0)
        return 3;
    memset(piece, 0x5a, sizeof piece);
    if (file_write(h, piece, sizeof piece) != (long)sizeof piece)
        return 4;
    for (size_t at = 0; at + sizeof piece <= length; at += sizeof piece) {
        if (file_seek(h, 0, SEEK_SET) != 0)
            return 5;
        long got = file_read(h, (void *)(p + at), sizeof piece);
        if (got != (long)sizeof piece) {
            /* Refused at a page: we are ended on the way back, before
             * this line could run. */
            printf("maptest: on-touch-read: read returned %ld and the program went on\n", got);
            return 6;
        }
    }
    handle_close(h);
    file_delete(path);
    return 0;
}

/* MIB MiB promised on touch, written with a pattern, checked and given
 * back (DONT_NEED: the promises go too) until MS ms have passed. */
static int on_touch_bystander(const char *mib_text, const char *ms_text)
{
    size_t length = (size_t)number(mib_text) << 20;
    uint64_t until = uptime_ms() + number(ms_text);
    int err;
    volatile uint8_t *p = memory_map_ex(NULL, length, MEMORY_READ | MEMORY_WRITE,
                                        MEMORY_PRIVATE | MEMORY_ANONYMOUS | MEMORY_ON_TOUCH,
                                        -1, 0, &err);
    if (p == NULL)
        return 2;
    for (uint8_t round = 1; uptime_ms() < until; round++) {
        for (size_t at = 0; at < length; at += PAGE)
            p[at + (at / PAGE) % 64] = round;
        for (size_t at = 0; at < length; at += PAGE)
            if (p[at + (at / PAGE) % 64] != round)
                return 3;
        if (memory_advise((void *)p, length, MEMORY_ADVICE_DONT_NEED) != 0)
            return 4;
        if (p[length / 2] != 0)                 /* given back: zero again */
            return 5;
    }
    return memory_unmap_range((void *)p, length) == 0 ? 0 : 6;
}

/* on-touch-exit-race: the threads never stop on their own; the program
 * ends under them (main returns) while their faults are in flight. */
static volatile uint8_t *race_area;
static size_t race_length;

static int race_toucher(void *argument)
{
    size_t start = (size_t)(uintptr_t)argument * PAGE;
    for (;;) {
        for (size_t at = start; at < race_length; at += 4 * PAGE)
            race_area[at] = 1;
        memory_advise((void *)race_area, race_length, MEMORY_ADVICE_DONT_NEED);
    }
    return 0;
}

static int on_touch_exit_race(const char *mib_text)
{
    race_length = (size_t)number(mib_text) << 20;
    int err;
    race_area = memory_map_ex(NULL, race_length, MEMORY_READ | MEMORY_WRITE,
                              MEMORY_PRIVATE | MEMORY_ANONYMOUS | MEMORY_ON_TOUCH, -1, 0, &err);
    if (race_area == NULL)
        return 2;
    thread_t t[4];
    for (int i = 0; i < 4; i++)
        if (thread_create(&t[i], race_toucher, (void *)(uintptr_t)i) != 0)
            return 3;
    sleep_ms(100);
    return 0;                                   /* ends every thread mid-touch */
}

/* ---------------------------------------------- K1711: the failure contracts -- */

/* Wait (at most 30 s) until `path` exists: true if it does. */
static bool await_signal_file(const char *path)
{
    struct file_info info;
    uint64_t deadline = uptime_ms() + 30000;
    while (file_stat(path, &info) < 0) {
        if (uptime_ms() > deadline)
            return false;
        sleep_ms(2);
    }
    return true;
}

static bool make_signal_file(const char *path)
{
    int h = file_open(path, FILE_WRITE | FILE_CREATE);
    if (h < 0)
        return false;
    handle_close(h);
    return true;
}

#define TOUCHER_PAGES 16

static volatile uint8_t *toucher_area;
static volatile uint64_t toucher_rounds;       /* full rounds read */

static int toucher(void *argument)
{
    (void)argument;
    for (;;) {
        for (size_t at = 0; at < TOUCHER_PAGES * PAGE; at += PAGE)
            (void)toucher_area[at];             /* (volatile: each is a load) */
        __atomic_add_fetch(&toucher_rounds, 1, __ATOMIC_RELEASE);
    }
    return 0;
}

/*
 * unmap-under-toucher: memory.h's MEMORY_UNMAP "removes every mapping",
 * and touching a page that is not mapped ends the program - also when
 * the touch comes from another thread, on another CPU, that had the page
 * in its TLB a moment before. A round that was under way when the unmap
 * returned may finish; a second full round means a thread read pages
 * that were given back (a stale translation: the frame may already be
 * someone else's).
 */
static int unmap_under_toucher(const char *path)
{
    int err = 0;
    if (path != NULL) {
        int h = file_open(path, FILE_READ | FILE_WRITE);
        if (h < 0)
            return 2;
        toucher_area = memory_map_ex(NULL, TOUCHER_PAGES * PAGE, MEMORY_READ | MEMORY_WRITE,
                                     MEMORY_SHARED, h, 0, &err);
        handle_close(h);
    } else {
        toucher_area = map_anonymous(TOUCHER_PAGES * PAGE, MEMORY_READ | MEMORY_WRITE);
    }
    if (toucher_area == NULL)
        return 3;
    for (size_t at = 0; at < TOUCHER_PAGES * PAGE; at += PAGE)
        toucher_area[at] = (uint8_t)(at / PAGE + 1);
    thread_t t;
    if (thread_create(&t, toucher, NULL) != 0)
        return 4;
    uint64_t deadline = uptime_ms() + 10000;
    while (__atomic_load_n(&toucher_rounds, __ATOMIC_ACQUIRE) < 100) {
        if (uptime_ms() > deadline)
            return 10;
        sleep_ms(1);
    }
    if (memory_unmap_range((void *)toucher_area, TOUCHER_PAGES * PAGE) != 0)
        return 11;
    uint64_t at_unmap = __atomic_load_n(&toucher_rounds, __ATOMIC_ACQUIRE);
    deadline = uptime_ms() + 3000;
    while (uptime_ms() < deadline) {
        if (__atomic_load_n(&toucher_rounds, __ATOMIC_ACQUIRE) > at_unmap + 1)
            return 12;
        sleep_ms(1);
    }
    return 13;
}

/* read-while-truncated: page n of FILE holds byte n + 1 at its start (the
 * kernel test writes it so); any other value read is wrong. */
static int read_while_truncated(const char *path, const char *pages_text, const char *ready)
{
    size_t length = (size_t)number(pages_text) * PAGE;
    int h = file_open(path, FILE_READ);
    if (h < 0)
        return 2;
    int err;
    volatile uint8_t *p = memory_map_ex(NULL, length, MEMORY_READ, MEMORY_SHARED, h, 0, &err);
    handle_close(h);
    if (p == NULL)
        return 3;
    for (bool told = false;; told = true) {
        for (size_t at = 0; at < length; at += PAGE)
            if (p[at] != (uint8_t)(at / PAGE + 1))
                return 5;
        if (!told && !make_signal_file(ready))
            return 4;
    }
}

static int sync_fails(const char *path, const char *pages_text, const char *go,
                      const char *broken, const char *unmapped, const char *healed)
{
    size_t pages = (size_t)number(pages_text);
    size_t length = pages * PAGE;
    if (pages < 2)
        return 2;
    int h = file_open(path, FILE_READ | FILE_WRITE);
    if (h < 0)
        return 2;
    int err;
    volatile uint8_t *p = memory_map_ex(NULL, length, MEMORY_READ | MEMORY_WRITE,
                                        MEMORY_SHARED, h, 0, &err);
    handle_close(h);                            /* the mapping keeps it open */
    if (p == NULL)
        return 3;
    for (size_t at = 0; at < length; at++)
        p[at] = (uint8_t)(0xC0 + at / PAGE);
    if (!make_signal_file(go) || !await_signal_file(broken))
        return 4;
    int synced = memory_sync((void *)p, length, MEMORY_SYNC_NOW);
    if (synced != -EIO) {
        printf("maptest: sync-fails: MEMORY_SYNC on a failing disk said %d\n", synced);
        return 5;
    }
    if (unmapped == NULL)
        return 0;                               /* -exit: the changes must be kept */
    size_t half = (pages / 2) * PAGE;
    if (memory_unmap_range((void *)p, half) != 0)
        return 6;                               /* the unmap always happens */
    if (!make_signal_file(unmapped) || !await_signal_file(healed))
        return 4;
    int first = memory_sync((void *)(p + half), length - half, MEMORY_SYNC_NOW);
    int second = memory_sync((void *)(p + half), length - half, MEMORY_SYNC_NOW);
    if (first != -EIO || second != 0) {
        printf("maptest: sync-fails: after the failed unmap the syncs said %d, %d "
               "(-EIO once, then 0)\n", first, second);
        return 7;
    }
    return 0;
}

/* Map FILE (one page, made if needed) shared read/write. */
static volatile uint32_t *map_futex_file(const char *path)
{
    int h = -1;
    uint64_t deadline = uptime_ms() + 10000;
    while ((h = file_open(path, FILE_READ | FILE_WRITE | FILE_CREATE)) < 0 &&
           uptime_ms() < deadline)
        sleep_ms(5);
    if (h < 0)
        return NULL;
    struct file_info info;
    if (file_fstat(h, &info) == 0 && info.size < PAGE)
        file_truncate(h, PAGE);
    int err;
    volatile uint32_t *word = memory_map_ex(NULL, PAGE, MEMORY_READ | MEMORY_WRITE,
                                            MEMORY_SHARED, h, 0, &err);
    handle_close(h);                            /* the mapping keeps it open */
    return word;
}

/* The waiter: announce it is about to sleep (1), then sleep on the word. */
static int waiter(volatile uint32_t *word)
{
    __atomic_store_n(word, 1, __ATOMIC_SEQ_CST);
    int r = futex_wait(word, 1, 20000);
    if (r != 0) {
        printf("maptest: futex wait returned %s\n", error_name(r));
        return 10;
    }
    return 0;
}

/* The waker: wait for the announcement, then wake until it woke someone
 * (the waiter may not be asleep yet the first time). */
static int waker(volatile uint32_t *word)
{
    uint64_t deadline = uptime_ms() + 20000;
    while (__atomic_load_n(word, __ATOMIC_SEQ_CST) != 1) {
        if (uptime_ms() > deadline)
            return 11;
        sleep_ms(2);
    }
    while (uptime_ms() < deadline) {
        int woken = futex_wake(word, 1);
        if (woken == 1)
            return 0;
        if (woken < 0)
            return 12;
        sleep_ms(5);
    }
    printf("maptest: nobody to wake on the shared futex\n");
    return 13;
}

static int futex_timeout(volatile uint32_t *word)
{
    uint32_t now = __atomic_load_n(word, __ATOMIC_SEQ_CST);
    uint64_t start = uptime_ms();
    int r = futex_wait(word, now, 100);
    uint64_t took = uptime_ms() - start;
    if (r != -ETIMEDOUT || took < 90) {
        printf("maptest: futex timeout gave %s after %lu ms\n", error_name(r),
               (unsigned long)took);
        return 14;
    }
    return 0;
}

static int futex_shm_child(const char *port_name)
{
    int server = port_lookup(port_name);
    if (server < 0)
        return 20;
    int shm = shm_create(PAGE);
    if (shm < 0)
        return 21;
    int err;
    volatile uint32_t *word = shm_map(shm, MAP_READ | MAP_WRITE, &err);
    if (word == NULL)
        return 22;
    /* Map it at another address than the parent will (an extra mapping
     * first), so only keying by the object can make them meet. */
    if (port_send(server, "m", 1, shm, RIGHT_READ | RIGHT_WRITE) < 0)
        return 23;
    return waker(word);
}

static int futex_shm_parent(void)
{
    int port = port_create();
    char name[32];
    snprintf(name, sizeof name, "maptest-%ld", (long)getpid());
    if (port < 0 || port_publish(port, name) < 0)
        return 30;
    void *padding = map_anonymous(5 * PAGE, MEMORY_READ);   /* shift our addresses */
    const char *argv[] = { "maptest", "futex-shm-child", name };
    int64_t child = spawn("maptest", argv, 3);
    if (child < 0)
        return 31;
    char byte;
    struct port_message_info info;
    long got = port_receive(port, &byte, 1, &info, 20000);
    int code = 0;
    if (got != 1 || info.handle < 0) {
        code = 32;
    } else {
        int err;
        volatile uint32_t *word = shm_map(info.handle, MAP_READ | MAP_WRITE, &err);
        code = word != NULL ? waiter(word) : 33;
    }
    int child_code = -1;
    wait_child(child, &child_code);
    if (padding)
        memory_unmap_range(padding, 5 * PAGE);
    if (code == 0 && child_code != 0) {
        printf("maptest: futex-shm-child ended with %d\n", child_code);
        code = 34;
    }
    return code;
}

/*
 * A shared memory object that goes away while threads in two programs
 * sleep on futexes in it (G2c). futex-gone-b makes the object and sends it
 * to futex-gone-a; each starts GONE_SLEEPERS threads sleeping on two words
 * of it, then waits for the kernel test's file GO (made once every sleeper
 * is asleep), unmaps the object, closes its handle and says so with the
 * file GO-a or GO-b. Then only the sleepers' futexes keep the object. A's
 * sleepers end by their time-out (GONE_TIMEOUT_MS from when they began:
 * -ETIMEDOUT, and a must not touch the unmapped word after); B is killed
 * by the test while its own sleep. Nothing may be left behind.
 */
#define GONE_SLEEPERS   2
#define GONE_TIMEOUT_MS 6000

static volatile uint32_t *gone_word;
static uint64_t gone_timeout_ms;

static int gone_sleeper(void *argument)
{
    volatile uint32_t *word = gone_word + (uintptr_t)argument * 16;   /* 64 bytes apart */
    return futex_wait(word, 0, gone_timeout_ms);
}

/* Wait for the file `path` (made by the kernel test), at most 60 s. */
static bool wait_for_file(const char *path)
{
    uint64_t deadline = uptime_ms() + 60000;
    struct file_info info;
    while (file_stat(path, &info) != 0) {
        if (uptime_ms() > deadline)
            return false;
        sleep_ms(5);
    }
    return true;
}

static int futex_gone(int shm, const char *go, const char *side, uint64_t timeout_ms)
{
    int err;
    gone_word = shm_map(shm, MAP_READ | MAP_WRITE, &err);
    if (gone_word == NULL)
        return 50;
    gone_timeout_ms = timeout_ms;
    thread_t t[GONE_SLEEPERS];
    int made = 0;
    for (; made < GONE_SLEEPERS; made++)
        if (thread_create(&t[made], gone_sleeper, (void *)(uintptr_t)(made % 2)) != 0)
            break;
    if (made != GONE_SLEEPERS)
        return 51;
    if (!wait_for_file(go))
        return 52;
    /* The object goes: our mapping, then our handle. */
    if (memory_unmap_range((void *)gone_word, PAGE) != 0 || handle_close(shm) != 0)
        return 53;
    gone_word = NULL;
    char done[96];
    snprintf(done, sizeof done, "%s-%s", go, side);
    int h = file_open(done, FILE_WRITE | FILE_CREATE);
    if (h < 0)
        return 54;
    handle_close(h);
    int code = 0;
    for (int i = 0; i < made; i++) {
        int result = 0;
        if (thread_join(t[i], &result) != 0 || result != -ETIMEDOUT)
            code = 55;
    }
    return code;
}

static int futex_gone_a(const char *port_name, const char *go)
{
    int port = port_create();
    if (port < 0 || port_publish(port, port_name) < 0)
        return 60;
    char byte;
    struct port_message_info info;
    long got = port_receive(port, &byte, 1, &info, 30000);
    if (got != 1 || info.handle < 0)
        return 61;
    handle_close(port);
    return futex_gone(info.handle, go, "a", GONE_TIMEOUT_MS);
}

static int futex_gone_b(const char *port_name, const char *go)
{
    int server = -1;
    uint64_t deadline = uptime_ms() + 30000;
    while ((server = port_lookup(port_name)) < 0 && uptime_ms() < deadline)
        sleep_ms(5);
    if (server < 0)
        return 70;
    int shm = shm_create(PAGE);
    if (shm < 0)
        return 71;
    if (port_send(server, "m", 1, shm, RIGHT_READ | RIGHT_WRITE) < 0)
        return 72;
    handle_close(server);
    /* B's sleepers wait until the test kills it. */
    return futex_gone(shm, go, "b", TIMEOUT_FOREVER);
}

/* FUTEX_WAIT on a page never touched: the kernel's read under the futex
 * spinlock can't fault it in, retries without the lock, and gets it. */
static int touch_futex(void)
{
    uint32_t *p = map_anonymous(4 * PAGE, MEMORY_READ | MEMORY_WRITE);
    if (p == NULL)
        return 40;
    int r = futex_wait(p + PAGE / 4, 1, 50);    /* holds 0, not 1 */
    memory_unmap_range(p, 4 * PAGE);
    return r == -EAGAIN ? 0 : 41;
}

int main(int argc, char **argv)
{
    if (argc < 2)
        return run_all();
    const char *mode = argv[1];
    if (strcmp(mode, "write-readonly") == 0)
        return write_readonly();
    if (strcmp(mode, "past-end") == 0)
        return past_end();
    if (strcmp(mode, "oom") == 0 && argc > 3)
        return out_of_memory(argv[2], argv[3]);
    if (strcmp(mode, "hold") == 0 && argc > 2)
        return hold(argv[2]);
    if (strcmp(mode, "cold") == 0 && argc > 4)
        return cold_pages(argv[2], argv[3], argv[4]);
    if (strcmp(mode, "churn") == 0 && argc > 4)
        return churn_pages(argv[2], argv[3], argv[4], argc > 5 ? argv[5] : NULL,
                           argc > 6 ? argv[6] : NULL);
    if (strcmp(mode, "hot") == 0 && argc > 5)
        return hot_pages(argv[2], argv[3], argv[4], argv[5]);
    if (strcmp(mode, "write-shared") == 0 && argc > 4)
        return write_shared(argv[2], argv[3], argv[4]);
    if (strcmp(mode, "on-touch") == 0 && argc > 2)
        return on_touch(argv[2], false);
    if (strcmp(mode, "on-touch-read") == 0 && argc > 2)
        return on_touch(argv[2], true);
    if (strcmp(mode, "on-touch-bystander") == 0 && argc > 3)
        return on_touch_bystander(argv[2], argv[3]);
    if (strcmp(mode, "on-touch-exit-race") == 0 && argc > 2)
        return on_touch_exit_race(argv[2]);
    if (strcmp(mode, "unmap-under-toucher") == 0)
        return unmap_under_toucher(argc > 2 ? argv[2] : NULL);
    if (strcmp(mode, "read-while-truncated") == 0 && argc > 4)
        return read_while_truncated(argv[2], argv[3], argv[4]);
    if (strcmp(mode, "sync-fails-exit") == 0 && argc > 5)
        return sync_fails(argv[2], argv[3], argv[4], argv[5], NULL, NULL);
    if (strcmp(mode, "sync-fails-unmap") == 0 && argc > 7)
        return sync_fails(argv[2], argv[3], argv[4], argv[5], argv[6], argv[7]);
    if (strcmp(mode, "futex-shm") == 0)
        return futex_shm_parent();
    if (strcmp(mode, "futex-shm-child") == 0 && argc > 2)
        return futex_shm_child(argv[2]);
    if (strcmp(mode, "touch-futex") == 0)
        return touch_futex();
    if (strcmp(mode, "futex-gone-a") == 0 && argc > 3)
        return futex_gone_a(argv[2], argv[3]);
    if (strcmp(mode, "futex-gone-b") == 0 && argc > 3)
        return futex_gone_b(argv[2], argv[3]);
    if (argc > 2 && strncmp(mode, "futex-", 6) == 0) {
        volatile uint32_t *word = map_futex_file(argv[2]);
        if (word == NULL)
            return 50;
        if (strcmp(mode, "futex-wait") == 0)
            return waiter(word);
        if (strcmp(mode, "futex-wake") == 0)
            return waker(word);
        if (strcmp(mode, "futex-timeout") == 0)
            return futex_timeout(word);
    }
    printf("usage: maptest [write-readonly | past-end | oom MIB GO | hold MIB | futex-wait FILE |\n"
           "               futex-wake FILE | futex-timeout FILE | futex-shm | touch-futex |\n"
           "               futex-gone-a PORT GO | futex-gone-b PORT GO |\n"
           "               unmap-under-toucher [FILE] | read-while-truncated FILE PAGES READY |\n"
           "               sync-fails-exit FILE PAGES GO BROKEN |\n"
           "               sync-fails-unmap FILE PAGES GO BROKEN UNMAPPED HEALED]\n");
    return 99;
}

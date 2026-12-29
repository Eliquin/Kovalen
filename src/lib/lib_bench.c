/*
 * lib_bench.c - benchmarks of the kernel's library (src/lib): step one of
 * G8c in the gardening pass (PLAN.md, docs/BENCHMARKS.md), the "before"
 * of every change to src/lib.
 *
 *   lib    memcpy, memmove and memset small (8-64 bytes), medium (256
 *          bytes-4 KiB) and large (64 KiB-1 MiB), aligned and not;
 *          memmove of overlapping areas both ways; ksnprintf of a
 *          typical log line; one klog line recorded (format, history,
 *          serial render, stream; into a log book of the benchmark's own,
 *          no console: K887) and its screen rendering alone; SHA-256 of
 *          4 KiB; AES-256-XTS of one 4 KiB unit in software (AES-NI turned
 *          off for the benchmark's own thread only, K887) and with AES-NI
 *          when the processor has it
 *          (value `aes_ni`: QEMU's default processor has none); one AES-128
 *          block in software (Wi-Fi's CCMP without AES-NI); a kernel
 *          address turned into a function name (crash reports, the
 *          profiler, the watchdog).
 *
 * Sizes and offsets reach the copy functions through a structure, not as
 * constants: with a constant size the compiler expands small copies
 * inline (lib/string.h), and the library's own functions would not be
 * measured at all. An empty asm with a "memory" clobber after each call
 * keeps the compiler from dropping a copy whose result nobody reads.
 */
#include "test/kbench.h"
#include "lib/string.h"
#include "lib/format.h"
#include "lib/klog.h"
#include "lib/sha256.h"
#include "lib/aes.h"
#include "lib/aes_xts.h"
#include "lib/elf_symbols.h"
#include "mm/kheap.h"
#include "mm/vmm.h"
#include "mm/memory.h"

#define LARGE   (1024u * 1024u)
/* The two areas: a megabyte each, plus room for an offset. */
#define AREA    (LARGE + 4096u)

static uint8_t *area_a, *area_b;

struct copy_case {
    size_t size;
    size_t src_offset, dst_offset;
};

static inline void keep(const void *p)
{
    __asm__ volatile("" : : "r"(p) : "memory");
}

static void bench_memcpy(void *arg, uint64_t n)
{
    const struct copy_case *c = arg;
    uint8_t *d = area_b + c->dst_offset;
    const uint8_t *s = area_a + c->src_offset;
    for (uint64_t i = 0; i < n; i++) {
        memcpy(d, s, c->size);
        keep(d);
    }
}

static void bench_memset(void *arg, uint64_t n)
{
    const struct copy_case *c = arg;
    uint8_t *d = area_b + c->dst_offset;
    for (uint64_t i = 0; i < n; i++) {
        memset(d, (int)i, c->size);
        keep(d);
    }
}

/* memmove within one area: dst_offset > src_offset copies backwards
 * (the destination overlaps the source's end), < copies forwards. */
static void bench_memmove(void *arg, uint64_t n)
{
    const struct copy_case *c = arg;
    uint8_t *d = area_a + c->dst_offset;
    const uint8_t *s = area_a + c->src_offset;
    for (uint64_t i = 0; i < n; i++) {
        memmove(d, s, c->size);
        keep(d);
    }
}

static void bench_snprintf(void *arg, uint64_t n)
{
    (void)arg;
    char line[160];
    for (uint64_t i = 0; i < n; i++) {
        ksnprintf(line, sizeof line, "%s: %lu bytes from %s at %p (%d%%), status %x",
                  "nvme0", (uint64_t)4096 + i, "/disk/home/alice/notes.txt",
                  (void *)line, (int)(i % 100), 0x1fu);
        keep(line);
    }
}

/* One line recorded as klog records it (format, history, serial render,
 * stream) - into a book of the benchmark's own: the kernel's log is left
 * as it was, and the console (the screen, the serial port), which used to
 * be most of what this measured, is not in it (K887). */
static void bench_klog(void *arg, uint64_t n)
{
    struct klog_book *book = arg;
    for (uint64_t i = 0; i < n; i++)
        klog_bench_line(book, KLOG_INFO, "Bench: one log line, number %lu", i);
}

static void bench_klog_render(void *arg, uint64_t n)
{
    (void)arg;
    char out[400];
    for (uint64_t i = 0; i < n; i++) {
        klog_render(KLOG_WARN, "Wi-Fi: the access point did not answer the "
                    "association request in time; trying again", 79, true, out, sizeof out);
        keep(out);
    }
}

static void bench_sha256(void *arg, uint64_t n)
{
    (void)arg;
    uint8_t digest[SHA256_SIZE];
    for (uint64_t i = 0; i < n; i++) {
        sha256(area_a, 4096, digest);
        keep(digest);
    }
}

static struct aes_xts xts_keys;
static bool xts_failed;              /* a call refused: the numbers mean nothing */
static struct aes128 aes128_key;

static void bench_xts_encrypt(void *arg, uint64_t n)
{
    (void)arg;
    for (uint64_t i = 0; i < n; i++) {
        if (aes_xts_encrypt(&xts_keys, i, 4096, 1, area_a, area_b) != 0)
            xts_failed = true;
        keep(area_b);
    }
}

static void bench_xts_decrypt(void *arg, uint64_t n)
{
    (void)arg;
    for (uint64_t i = 0; i < n; i++) {
        if (aes_xts_decrypt(&xts_keys, i, 4096, 1, area_a, area_b) != 0)
            xts_failed = true;
        keep(area_b);
    }
}

static void bench_aes128(void *arg, uint64_t n)
{
    (void)arg;
    uint8_t block[AES_BLOCK] = { 1 };
    for (uint64_t i = 0; i < n; i++) {
        aes128_encrypt(&aes128_key, block, block);
        keep(block);
    }
}

static void bench_symbol(void *arg, uint64_t n)
{
    uint64_t address = (uint64_t)(uintptr_t)arg;
    struct elf_symbol sym;
    for (uint64_t i = 0; i < n; i++) {
        bool found = kernel_symbol_lookup(address, &sym);
        keep(&sym);
        (void)found;
    }
}

static void copy_cases(struct kbench_context *kb)
{
    static const struct {
        const char *label;
        bool set;
        struct copy_case c;
    } cases[] = {
        { "memcpy_8",               false, { 8, 0, 0 } },
        { "memcpy_16",              false, { 16, 0, 0 } },
        { "memcpy_32",              false, { 32, 0, 0 } },
        { "memcpy_64",              false, { 64, 0, 0 } },
        { "memcpy_64_unaligned",    false, { 64, 1, 3 } },
        { "memcpy_256",             false, { 256, 0, 0 } },
        { "memcpy_1k",              false, { 1024, 0, 0 } },
        { "memcpy_4k",              false, { 4096, 0, 0 } },
        { "memcpy_4k_unaligned",    false, { 4096, 1, 3 } },
        { "memcpy_64k",             false, { 65536, 0, 0 } },
        { "memcpy_1m",              false, { LARGE, 0, 0 } },
        { "memcpy_1m_unaligned",    false, { LARGE, 1, 3 } },
        { "memset_8",               true,  { 8, 0, 0 } },
        { "memset_64",              true,  { 64, 0, 0 } },
        { "memset_4k",              true,  { 4096, 0, 0 } },
        { "memset_4k_unaligned",    true,  { 4096, 0, 3 } },
        { "memset_1m",              true,  { LARGE, 0, 0 } },
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++)
        kbench_time(kb, cases[i].label, cases[i].set ? bench_memset : bench_memcpy,
                    (void *)&cases[i].c);

    static const struct {
        const char *label;
        struct copy_case c;
    } moves[] = {
        { "memmove_64_forward",       { 64, 32, 0 } },
        { "memmove_64_backward",      { 64, 0, 32 } },
        { "memmove_4k_forward",       { 4096, 64, 0 } },
        { "memmove_4k_backward",      { 4096, 0, 64 } },
        { "memmove_4k_back_unaligned", { 4096, 1, 66 } },
        { "memmove_64k_backward",     { 65536, 0, 4096 } },
    };
    for (size_t i = 0; i < sizeof moves / sizeof moves[0]; i++)
        kbench_time(kb, moves[i].label, bench_memmove, (void *)&moves[i].c);
}

KBENCH(lib)
{
    area_a = vmm_alloc(AREA / PAGE_SIZE, VMM_WRITE);
    area_b = vmm_alloc(AREA / PAGE_SIZE, VMM_WRITE);
    if (area_a == NULL || area_b == NULL) {
        if (area_a != NULL)
            vmm_free(area_a, AREA / PAGE_SIZE);
        if (area_b != NULL)
            vmm_free(area_b, AREA / PAGE_SIZE);
        kbench_fail(kb, "no memory for two areas of %u KiB", AREA / 1024);
        return;
    }
    for (size_t i = 0; i < AREA; i++) {
        area_a[i] = (uint8_t)(i * 31 + 7);
        area_b[i] = (uint8_t)i;
    }

    copy_cases(kb);
    kbench_time(kb, "ksnprintf_log_line", bench_snprintf, NULL);
    struct klog_book *book = klog_bench_book_new();
    if (book != NULL) {
        kbench_time(kb, "klog_line_record", bench_klog, book);
        klog_bench_book_free(book);
    } else {
        kbench_fail(kb, "no memory for a log book of the benchmark's own");
    }
    kbench_time(kb, "klog_render", bench_klog_render, NULL);
    kbench_time(kb, "sha256_4k", bench_sha256, NULL);

    uint8_t key[AES_XTS_KEY];
    for (size_t i = 0; i < sizeof key; i++)
        key[i] = (uint8_t)(i * 13 + 1);
    bool had = aes_hardware_test_use(false);
    if (aes_xts_init(&xts_keys, key) != 0)
        xts_failed = true;
    aes128_init(&aes128_key, key);
    kbench_time(kb, "aes_xts_4k_encrypt_software", bench_xts_encrypt, NULL);
    kbench_time(kb, "aes_xts_4k_decrypt_software", bench_xts_decrypt, NULL);
    kbench_time(kb, "aes128_block_software", bench_aes128, NULL);
    aes_hardware_test_use(true);
    bool hardware = aes_hardware();
    kbench_value(kb, "aes_ni", "present", hardware ? 1 : 0);
    if (hardware) {
        if (aes_xts_init(&xts_keys, key) != 0)
            xts_failed = true;
        kbench_time(kb, "aes_xts_4k_encrypt_aesni", bench_xts_encrypt, NULL);
        kbench_time(kb, "aes_xts_4k_decrypt_aesni", bench_xts_decrypt, NULL);
    }
    aes_hardware_test_use(had);
    aes_xts_wipe(&xts_keys);
    if (xts_failed)
        kbench_fail(kb, "aes_xts refused its key or a 4 KiB unit");
    secure_zero(&aes128_key, sizeof aes128_key);
    secure_zero(key, sizeof key);

    /* An address inside a function in the middle of the kernel: a
     * binary search over the sorted table (G8c), so the cost grows with
     * the log of the count, the value below. One hot address, repeated:
     * the warm-cache cost, not a cold lookup's. */
    kbench_value(kb, "kernel_symbols", "functions", kernel_symbol_count());
    kbench_time(kb, "symbol_lookup", bench_symbol,
                (void *)((uintptr_t)(void *)bench_memmove + 4));

    vmm_free(area_a, AREA / PAGE_SIZE);
    vmm_free(area_b, AREA / PAGE_SIZE);
    area_a = area_b = NULL;
}

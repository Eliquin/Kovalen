/*
 * fuzz_boot.c - the boot folder's readers of outside input under the
 * fuzzer (tools/fuzz/boot/fuzz.mk), built once per target with FUZZ_KIND:
 *
 *   0 list   the input is a list of hashes (/boot/limine/hashes.b2) as a
 *            changed stick could carry: read (boot_list_read), bound to a
 *            release kernel's fingerprint (boot_list_bind), every entry
 *            looked up, and a boot judged against it (boot_policy_judge)
 *            under both policies with files named by the list itself.
 *            The input also serves as a command line for the policy's
 *            option filters.
 *   1 path   the input is a bootloader's answer: four 64-bit numbers
 *            (a file's address and size, the direct map's offset, a
 *            region's base) and then a file's path: boot_module_add and
 *            its checks, boot_module_location, boot_memory_region_fix,
 *            boot_efi_region_problem, boot_efi_map_problem, the command
 *            line copy.
 *   2 seed   the input is the saved random seed's file, or its ledger, as
 *            a damaged or hostile system volume could hold them (lib/
 *            random_seed_file.h; not a boot file, but the same kind of
 *            small pure reader of a disk's bytes, so it lives here): both
 *            parsers, then the judge on what parsed. A file that parses
 *            must be exactly what the encoder makes of what was read - no
 *            two byte strings mean the same seed.
 *   3 shutrec  the input is the record of the last shutdown (lib/
 *            shutdown_record.h, K1105), read at every start from the
 *            system disk: the parser, then the same promise (what parses
 *            is exactly what the encoder makes of it), every field in its
 *            range and every text printable and ended in its field.
 *
 * Besides the sanitizers (any read past the input, any overflow the
 * compiler can see), each target checks the functions' promises and traps
 * when one is broken: a kept path has no "..", "." or empty part; a kept
 * region ends at or below the limit in force (2^32..2^52, K467); a list that reads as valid finds every
 * one of its own paths.
 */
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include "boot/boot_info.h"
#include "boot/boot_policy.h"
#include "lib/random_seed_file.h"
#include "lib/shutdown_record.h"

#ifndef FUZZ_KIND
#define FUZZ_KIND 0
#endif

/* A copy that ends exactly where the input does, so AddressSanitizer
 * catches a read one byte past it. */
static char *exact_copy(const uint8_t *data, size_t size)
{
    char *copy = malloc(size > 0 ? size : 1);
    if (copy == NULL)
        abort();
    memcpy(copy, data, size);
    return copy;
}

/* The same, ended by a '\0' (for the functions that take strings). */
static char *string_copy(const uint8_t *data, size_t size)
{
    char *copy = malloc(size + 1);
    if (copy == NULL)
        abort();
    memcpy(copy, data, size);
    copy[size] = '\0';
    return copy;
}

#define TABLE 1024

static void fuzz_list(const uint8_t *data, size_t size)
{
    static struct boot_list_entry table[TABLE];
    char *text = exact_copy(data, size);
    struct boot_list list;
    boot_list_read(&list, text, size, table, TABLE);
    if (list.state == BOOT_LIST_VALID) {
        if (list.count == 0 || list.count > TABLE)
            __builtin_trap();
        /* Every path of a valid list is found in it, and canonical. */
        static struct boot_file files[TABLE];
        static char paths[TABLE][BOOT_PATH_MAX + 1];
        size_t n = 0;
        for (size_t k = 0; k < list.count; k++) {
            const struct boot_list_entry *e = &list.entries[k];
            if (e->path_length == 0 || e->path_length > BOOT_PATH_MAX)
                __builtin_trap();
            memcpy(paths[n], text + e->line + 2 * BLAKE2B_SIZE + 2, e->path_length);
            paths[n][e->path_length] = '\0';
            if (boot_module_path_problem(paths[n]) != NULL)
                __builtin_trap();       /* the list's rules are stricter */
            uint8_t hash[BLAKE2B_SIZE] = { 0 };
            if (boot_list_check(&list, paths[n], e->path_length, hash) == BOOT_LIST_UNLISTED)
                __builtin_trap();
            files[n] = (struct boot_file){ .path = paths[n], .data = paths[n],
                                           .size = e->path_length };
            n++;
        }
        /* Judged: one file missing, the rest given (their contents are
         * their paths: every hash mismatches, as on a changed stick). */
        struct boot_policy_result r;
        size_t given = n > 0 ? n - 1 : 0;
        boot_policy_judge(BOOT_POLICY_DEVELOPMENT, &list, files, given, &r);
        if (r.checked > given || r.changed > r.checked)
            __builtin_trap();
        boot_policy_judge(BOOT_POLICY_RELEASE, &list, files, given, &r);
        if (r.verdict != BOOT_VERDICT_RESCUE && r.fails_closed)
            __builtin_trap();
        /* Bound to a fingerprint it can't have: foreign, listing nothing. */
        static const char other[2 * BLAKE2B_SIZE + 1] =
            "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"
            "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
        boot_list_bind(&list, other);
        if (list.state != BOOT_LIST_FOREIGN || list.count != 0)
            __builtin_trap();
    } else if (list.count != 0) {
        __builtin_trap();               /* a list that isn't valid lists nothing */
    }
    free(text);

    /* The same bytes as a command line. */
    char *line = string_copy(data, size < 4096 ? size : 4096);
    char out[BOOT_CMDLINE_MAX];
    for (int built = BOOT_POLICY_DEVELOPMENT; built <= BOOT_POLICY_RELEASE; built++) {
        size_t length = boot_policy_options_in_effect((enum boot_policy)built, line, out,
                                                      sizeof out);
        if (length >= sizeof out || strlen(out) != length)
            __builtin_trap();
        bool ignored;
        (void)boot_policy_choose((enum boot_policy)built, line, &ignored);
        for (size_t i = 0; boot_policy_weakening[i] != NULL; i++) {
            bool taken = boot_policy_takes_weakening((enum boot_policy)built, line,
                                                     boot_policy_weakening[i], &ignored);
            if (built == BOOT_POLICY_RELEASE && taken)
                __builtin_trap();       /* a release build never takes one */
            if (built == BOOT_POLICY_RELEASE && boot_cmdline_contains(out,
                                                                      boot_policy_weakening[i]))
                __builtin_trap();       /* ... nor shows it as in effect */
        }
    }
    (void)boot_policy_class(line);
    free(line);
}

static uint64_t take_u64(const uint8_t *data)
{
    uint64_t v;
    memcpy(&v, data, sizeof v);
    return v;
}

/* Does `path` (as boot_module_add would split it) have a bad part? */
static bool has_bad_part(const char *s)
{
    const char *part = s;
    for (;;) {
        const char *end = strchr(part, '/');
        size_t length = end != NULL ? (size_t)(end - part) : strlen(part);
        if (length == 0 || (length == 1 && part[0] == '.') ||
            (length == 2 && part[0] == '.' && part[1] == '.'))
            return true;
        if (end == NULL)
            return false;
        part = end + 1;
    }
}

static void fuzz_path(const uint8_t *data, size_t size)
{
    if (size < 32)
        return;
    uint64_t address = take_u64(data), file_size = take_u64(data + 8);
    uint64_t hhdm = take_u64(data + 16), base = take_u64(data + 24);
    data += 32;
    size -= 32;

    /* The processor's limit (K467), from the direct map's low six bits as
     * a CPUID answer: every width 0-63, the impossible ones included,
     * which must fall back to 52 bits. */
    uint64_t cpu_limit = boot_physical_limit_of((uint32_t)(hhdm & 63));
    if (cpu_limit < (1ull << 32) || cpu_limit > BOOT_PHYSICAL_LIMIT ||
        (cpu_limit & (cpu_limit - 1)) != 0)
        __builtin_trap();

    uint64_t physical;
    const char *why = boot_module_location(address, file_size, hhdm, cpu_limit, &physical);
    if (why == NULL && (physical >= cpu_limit || file_size > cpu_limit - physical ||
                        physical != address - hhdm))
        __builtin_trap();

    uint64_t length = file_size;
    enum boot_region_fix fix = boot_memory_region_fix(base, &length, cpu_limit);
    if (fix != BOOT_REGION_DROPPED &&
        (length == 0 || base >= cpu_limit || length > cpu_limit - base ||
         (fix == BOOT_REGION_KEPT && length != file_size)))
        __builtin_trap();
    if (boot_efi_region_problem(base, file_size, cpu_limit) == NULL &&
        (file_size == 0 || base % 4096 != 0 || file_size > (cpu_limit - base) / 4096))
        __builtin_trap();
    /* The EFI map's own place (G3c), against a limit made of `hhdm`: a
     * map passed is non-empty and ends at or below the limit in force. */
    uint64_t limit = hhdm == 0 || hhdm > BOOT_PHYSICAL_LIMIT ? BOOT_PHYSICAL_LIMIT : hhdm;
    if (boot_efi_map_problem(base, file_size, hhdm) == NULL &&
        (file_size == 0 || base >= limit || file_size > limit - base))
        __builtin_trap();

    /* The path: as given (a C string ends at its first '\0'). */
    char *path = string_copy(data, size);
    static struct boot_module modules[2];
    size_t count = 0;
    uint64_t dropped = 0;
    const char *reason = NULL;
    bool kept = boot_module_add(modules, &count, &dropped, path, physical, file_size, &reason);
    if (kept != (count == 1) || kept != (dropped == 0) || kept != (reason == NULL))
        __builtin_trap();
    if (kept) {
        const struct boot_module *m = &modules[0];
        if (strlen(m->name) >= BOOT_MODULE_NAME_MAX ||
            strlen(m->folder) >= BOOT_MODULE_FOLDER_MAX || m->name[0] == '\0')
            __builtin_trap();
        for (const char *c = path; *c; c++)
            if ((unsigned char)*c < 0x20 || *c == 0x7F)
                __builtin_trap();
        if (has_bad_part(m->name) || (m->folder[0] != '\0' && has_bad_part(m->folder)))
            __builtin_trap();
        /* The path verified_boot.c rebuilds fits its buffer whole. */
        if (6 + strlen(m->folder) + 1 + strlen(m->name) > BOOT_PATH_MAX)
            __builtin_trap();
    }
    /* The full list refuses, whatever the path. */
    count = BOOT_MAX_MODULES;
    if (boot_module_add(modules, &count, &dropped, path, 0, 0, NULL))
        __builtin_trap();

    /* The command line copy never cuts a word in half. Every control
     * character becomes a space in the copy (boot_input.c: initk splits
     * words on tabs and line breaks too), so the copy is compared with the
     * path read the same way, and a control character ends a word as a
     * space does. */
    char out[32];
    size_t copied = boot_cmdline_copy(out, sizeof out, path);
    size_t path_len = strlen(path);
    if (copied >= sizeof out || strlen(out) != copied || copied > path_len)
        __builtin_trap();
    for (size_t i = 0; i < copied; i++) {
        unsigned char c = (unsigned char)path[i];
        char want = c < 0x20 || c == 0x7F ? ' ' : (char)c;
        if (out[i] != want)
            __builtin_trap();
    }
    if (copied < path_len && copied > 0 && out[copied - 1] != ' ') {
        unsigned char next = (unsigned char)path[copied];
        if (next != ' ' && next >= 0x20 && next != 0x7F)
            __builtin_trap();
    }
    free(path);
}

static void fuzz_seed(const uint8_t *data, size_t size)
{
    struct random_seed_record r;
    memset(&r, 0xEE, sizeof r);
    enum random_seed_parse p = random_seed_parse(data, size, &r);
    if (p > RANDOM_SEED_BAD_FIELD)
        __builtin_trap();
    if (p == RANDOM_SEED_PARSED) {
        uint8_t again[RANDOM_SEED_FILE_SIZE];
        random_seed_encode(&r, again);
        if (size != sizeof again || memcmp(again, data, size) != 0)
            __builtin_trap();
        if (r.origin < RANDOM_SEED_ORIGIN_BOOT || r.origin > RANDOM_SEED_ORIGIN_SHUTDOWN ||
            (r.flags & ~RANDOM_SEED_FLAGS) != 0 || r.generation == 0)
            __builtin_trap();
        /* The judge, with a ledger or without one (none: never new). */
        bool with = (r.nonce[0] & 1) != 0;
        struct random_seed_ledger l = { .consumed = r.nonce[1] };
        enum random_seed_verdict v = random_seed_judge(&r, with ? &l : NULL, r.machine);
        if (v > RANDOM_SEED_SEEN_BEFORE || (!with && v != RANDOM_SEED_SEEN_BEFORE) ||
            (with && r.generation <= l.consumed && v != RANDOM_SEED_SEEN_BEFORE))
            __builtin_trap();
    }
    struct random_seed_ledger l;
    p = random_seed_ledger_parse(data, size, &l);
    if (p > RANDOM_SEED_BAD_FIELD)
        __builtin_trap();
    if (p == RANDOM_SEED_PARSED) {
        uint8_t again[RANDOM_SEED_LEDGER_SIZE];
        random_seed_ledger_encode(&l, again);
        if (size != sizeof again || memcmp(again, data, size) != 0)
            __builtin_trap();
    }
}

static bool text_ok(const char *text, size_t size)
{
    size_t n = strnlen(text, size);
    if (n == size)
        return false;
    for (size_t i = 0; i < n; i++)
        if ((unsigned char)text[i] < 0x20 || (unsigned char)text[i] >= 0x7F)
            return false;
    return true;
}

static void fuzz_shutrec(const uint8_t *data, size_t size)
{
    char *copy = exact_copy(data, size);
    struct shutdown_record r;
    memset(&r, 0xEE, sizeof r);
    enum shutdown_record_parse p = shutdown_record_parse(copy, size, &r);
    if (p > SHUTDOWN_RECORD_BAD_FIELD)
        __builtin_trap();
    if (p == SHUTDOWN_RECORD_PARSED) {
        uint8_t again[SHUTDOWN_RECORD_SIZE];
        shutdown_record_encode(&r, again);
        if (size != sizeof again || memcmp(again, data, size) != 0)
            __builtin_trap();
        if (r.state < SHUTDOWN_RECORD_RUNNING || r.state > SHUTDOWN_RECORD_DONE ||
            r.phase >= SHUTDOWN_RECORD_PHASES || (r.flags & ~SHUTDOWN_RECORD_FLAGS) != 0 ||
            (r.state == SHUTDOWN_RECORD_RUNNING ? r.action != 0 : r.action < 1 || r.action > 2))
            __builtin_trap();
        if (!text_ok(r.asked_by, sizeof r.asked_by) ||
            !text_ok(r.waiting_for, sizeof r.waiting_for) ||
            !text_ok(r.unwritten, sizeof r.unwritten))
            __builtin_trap();
    } else if (shutdown_record_parse_name(p)[0] == '?') {
        __builtin_trap();
    }
    free(copy);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
#if FUZZ_KIND == 0
    fuzz_list(data, size);
#elif FUZZ_KIND == 1
    fuzz_path(data, size);
#elif FUZZ_KIND == 2
    fuzz_seed(data, size);
#else
    fuzz_shutrec(data, size);
#endif
    return 0;
}

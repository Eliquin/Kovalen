/*
 * boot_input.c - the checks of what the bootloader tells the kernel
 * (boot_info.h), as pure functions.
 *
 * WHY A FILE OF ITS OWN
 * Limine's answers - the memory map, the files it loaded, the UEFI memory
 * map, the command line - are input like any other: a bootloader bug, a
 * firmware bug or a changed limine.conf can hand the kernel a path with
 * "..", a region whose end wraps past 2^64, a descriptor that isn't page
 * aligned. Everything that reads them once (boot_info.c) trusts what
 * these functions let through. Kept apart from boot_info.c, which owns
 * Limine's requests and the kernel's memory, they need nothing of the
 * kernel: the kernel tests call them with made-up answers, and the host
 * fuzzer (tools/fuzz/boot) runs them under AddressSanitizer.
 *
 * Nothing here allocates, logs or keeps state; each function says what
 * it refused and why, and its caller counts and logs it.
 */
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "boot/boot_info.h"
#include "lib/string.h"

/* "/boot/" + the longest folder + "/" + the longest name: the path
 * verified_boot.c rebuilds for each module must fit its BOOT_PATH_MAX
 * (boot_policy.h, 128) buffers, or a file would be checked under a path
 * cut short. 6 + 47 + 1 + 63 = 117. boot_policy.h isn't included here
 * (it is the list's header); verified_boot.c asserts the same against it. */
_Static_assert(6 + (BOOT_MODULE_FOLDER_MAX - 1) + 1 + (BOOT_MODULE_NAME_MAX - 1) <= 128,
               "a module's full path would not fit BOOT_PATH_MAX");

/* ---------------------------------------------- the physical limit -- */

uint64_t boot_physical_limit_of(uint32_t bits)
{
    /* Below 32 bits no x86-64 processor exists (the first had 36); above
     * 52 the architecture has no room (SDM vol. 3, 4.1.4). Either is a
     * broken CPUID (or a hypervisor's), so the architectural ceiling. */
    return bits >= 32 && bits <= 52 ? 1ull << bits : BOOT_PHYSICAL_LIMIT;
}

/* The `limit` every check takes, made safe: 0 (not given) or above the
 * architecture's ceiling counts as the ceiling, so a caller's mistake
 * can only widen a check to what x86-64 allows, never open it past. */
static uint64_t limit_in_force(uint64_t limit)
{
    return limit == 0 || limit > BOOT_PHYSICAL_LIMIT ? BOOT_PHYSICAL_LIMIT : limit;
}

/* ------------------------------------------------------------ modules -- */

const char *boot_module_path_problem(const char *path)
{
    if (path == NULL)
        return "no path";
    if (path[0] == '\0')
        return "an empty path";
    for (const char *c = path; *c; c++)
        if ((unsigned char)*c < 0x20 || *c == 0x7F)
            return "a control character in the path";
    /* Every part between slashes (after one leading slash): not empty -
     * "a//b", or a trailing slash - and not "." or "..". bootfs shows the
     * folders as directories: a ".." part would name a folder outside
     * /boot, an empty one a nameless directory, and either could make two
     * different paths the same file (and the hash list's lookup, which
     * compares bytes, miss it). */
    const char *part = path[0] == '/' ? path + 1 : path;
    for (;;) {
        const char *end = part;
        while (*end != '\0' && *end != '/')
            end++;
        size_t length = (size_t)(end - part);
        if (length == 0)
            return *end == '\0' ? "the path names a folder (it ends in '/')"
                                : "an empty part in the path ('//')";
        if ((length == 1 && part[0] == '.') || (length == 2 && part[0] == '.' && part[1] == '.'))
            return "a '.' or '..' part in the path";
        if (*end == '\0')
            return NULL;
        part = end + 1;
    }
}

bool boot_module_add(struct boot_module *modules, size_t *count, uint64_t *dropped,
                     const char *path, uint64_t physical, uint64_t size, const char **why)
{
    const char *problem = NULL;
    if (*count >= BOOT_MAX_MODULES)
        problem = "more files than the kernel keeps (BOOT_MAX_MODULES)";
    else
        problem = boot_module_path_problem(path);
    if (problem != NULL) {
        (*dropped)++;
        if (why != NULL)
            *why = problem;
        return false;
    }
    /* Split "/boot/res/defaults/desktop.conf" into the name
     * "desktop.conf" and the folder below /boot, "res/defaults"
     * (bootfs shows deeper folders as subdirectories). A path
     * outside /boot keeps everything before the name. */
    if (strncmp(path, "/boot/", 6) == 0)
        path += 6;
    else if (path[0] == '/')
        path++;
    const char *name = path;
    for (const char *c = path; *c; c++)
        if (*c == '/')
            name = c + 1;
    struct boot_module *m = &modules[*count];
    size_t folder_length = name > path ? (size_t)(name - 1 - path) : 0;
    if (folder_length >= sizeof m->folder || strlen(name) >= sizeof m->name) {
        (*dropped)++;                   /* never cut a name short */
        if (why != NULL)
            *why = folder_length >= sizeof m->folder ? "the folder's name is too long"
                                                     : "the file's name is too long";
        return false;
    }
    (*count)++;
    strlcpy(m->name, name, sizeof m->name);
    memcpy(m->folder, path, folder_length);
    m->folder[folder_length] = '\0';
    m->physical = physical;
    m->size = size;
    return true;
}

const char *boot_module_location(uint64_t address, uint64_t size, uint64_t hhdm_offset,
                                 uint64_t limit, uint64_t *physical)
{
    *physical = 0;
    limit = limit_in_force(limit);
    /* Limine gives a file's address in the direct map: below it, the
     * subtraction would wrap to a huge "physical" address. */
    if (address < hhdm_offset)
        return "its address is outside the direct map";
    uint64_t p = address - hhdm_offset;
    if (p >= limit || size > limit - p)
        return "it lies (partly) beyond the processor's physical addresses";
    *physical = p;
    return NULL;
}

/* -------------------------------------------------------- memory map -- */

enum boot_region_fix boot_memory_region_fix(uint64_t base, uint64_t *length, uint64_t limit)
{
    limit = limit_in_force(limit);
    if (*length == 0 || base >= limit)
        return BOOT_REGION_DROPPED;
    /* Ends past the processor's physical space (or past 2^64, wrapping):
     * kept up to the limit, so every later base + length is a real
     * address and never overflows (reserve_range, pmm_setup, the log).
     * What is cut off is memory this processor can't address anyway. */
    if (*length > limit - base) {
        *length = limit - base;
        return BOOT_REGION_CLAMPED;
    }
    return BOOT_REGION_KEPT;
}

/* ---------------------------------------------------------- EFI map -- */

const char *boot_framebuffer_problem(uint64_t address, uint64_t width, uint64_t height,
                                     uint64_t pitch, uint64_t hhdm_offset, uint64_t limit)
{
    limit = limit_in_force(limit);
    if (width == 0 || height == 0)
        return "a graphics mode with no size";
    if (width > UINT64_MAX / 4 || pitch < width * 4)
        return "a graphics mode whose rows are shorter than their pixels";
    if (address < hhdm_offset)
        return "a graphics mode outside the direct map";
    uint64_t physical = address - hhdm_offset;
    /* pitch * height fits below the limit, and so does the frame's end. */
    if (pitch > limit / height || physical >= limit || pitch * height > limit - physical)
        return "a graphics mode reaching past physical memory";
    return NULL;
}

const char *boot_efi_region_problem(uint64_t physical, uint64_t pages, uint64_t limit)
{
    limit = limit_in_force(limit);
    if (pages == 0)
        return "a runtime region of no pages";
    if (physical % BOOT_EFI_PAGE != 0)
        return "a runtime region not page aligned";
    /* Both checks by division and subtraction: pages * 4096 and
     * physical + length are never computed before they are known to fit. */
    if (physical >= limit || pages > (limit - physical) / BOOT_EFI_PAGE)
        return "a runtime region beyond physical memory";
    return NULL;
}

const char *boot_efi_map_problem(uint64_t physical, uint64_t size, uint64_t limit)
{
    limit = limit_in_force(limit);
    if (size == 0)
        return "an empty map";
    if (physical >= limit)
        return "a map beyond the processor's physical addresses";
    if (size > limit - physical)            /* never physical + size: it may wrap */
        return "a map reaching past the processor's physical addresses";
    return NULL;
}

/* How firmly an entry's memory is someone's: free RAM is given out now,
 * the bootloader's after the boot, every other type never. */
static int map_rank(enum boot_memory_type type)
{
    if (type == BOOT_MEMORY_USABLE)
        return 0;
    if (type == BOOT_MEMORY_BOOTLOADER_RECLAIMABLE)
        return 1;
    return 2;
}

size_t boot_memory_map_trim(struct boot_memory_region *map, size_t *count, size_t max,
                            uint64_t *lost)
{
    size_t trimmed = 0;
    *lost = 0;
    /* `n` grows when a cut leaves two pieces: the new piece is looked at
     * too (it may overlap another stricter entry). */
    for (size_t i = 0; i < *count; i++) {
        struct boot_memory_region *r = &map[i];
        if (map_rank(r->type) == 2)
            continue;
        for (size_t j = 0; j < *count && r->length > 0; j++) {
            const struct boot_memory_region *s = &map[j];
            if (j == i || map_rank(s->type) <= map_rank(r->type))
                continue;
            uint64_t r_end = r->base + r->length, s_end = s->base + s->length;
            if (s_end <= r->base || s->base >= r_end)
                continue;
            trimmed++;
            uint64_t before = s->base > r->base ? s->base - r->base : 0;
            uint64_t after = s_end < r_end ? r_end - s_end : 0;
            if (before > 0 && after > 0) {
                /* The stricter entry sits inside: two pieces. */
                if (*count < max) {
                    map[*count] = (struct boot_memory_region){ s_end, after, r->type };
                    (*count)++;
                    r = &map[i];        /* (map[] itself never moves) */
                } else {
                    *lost += after;     /* no room: the part after is not used */
                }
                r->length = before;
            } else if (before > 0) {
                r->length = before;
            } else if (after > 0) {
                r->base = s_end;
                r->length = after;
            } else {
                r->length = 0;          /* wholly inside the stricter one */
            }
        }
    }
    /* Drop what was cut to nothing; keep the map sorted by address. */
    size_t kept = 0;
    for (size_t i = 0; i < *count; i++)
        if (map[i].length > 0)
            map[kept++] = map[i];
    *count = kept;
    for (size_t i = 1; i < kept; i++) {
        struct boot_memory_region x = map[i];
        size_t k = i;
        while (k > 0 && map[k - 1].base > x.base) {
            map[k] = map[k - 1];
            k--;
        }
        map[k] = x;
    }
    return trimmed;
}

const char *boot_range_map_problem(const struct boot_memory_region *map, size_t count,
                                   uint64_t physical, uint64_t size, uint64_t limit)
{
    limit = limit_in_force(limit);
    if (size == 0)
        size = 1;                       /* an address alone: its first byte */
    if (physical >= limit || size > limit - physical)
        return "beyond the processor's physical addresses";
    uint64_t end = physical + size;     /* fits: checked just above */
    for (size_t i = 0; i < count; i++) {
        const struct boot_memory_region *r = &map[i];
        /* Every kept entry ends at or below the limit (boot_memory_region_fix). */
        bool overlaps = physical < r->base + r->length && r->base < end;
        if (!overlaps)
            continue;
        if (r->type == BOOT_MEMORY_USABLE)
            return "in memory the memory map calls free (the kernel would hand it out)";
        if (r->type == BOOT_MEMORY_BAD)
            return "in memory the memory map calls bad";
    }
    return NULL;
}

/* ------------------------------------------------------ command line -- */

/*
 * Options switch protections OFF ("nvme=rw" lets the kernel write to the
 * SSD), so a command line too long for our copy must not be cut in the
 * middle of a word: "nvme=rwx" cut after seven characters would read as
 * "nvme=rw". The cut word is dropped instead - an option lost is the safe
 * direction.
 */
size_t boot_cmdline_copy(char *out, size_t size, const char *in)
{
    if (size == 0)
        return 0;
    /* Every control character becomes a space (the outside audit of
     * src/boot): words are split on spaces here, in the boot policy's
     * filter and in initk, which also splits on tabs and line breaks - so
     * "quiet<TAB>service.securityk=off" was one harmless word to the
     * kernel and two to initk, past the release filter. And none reaches
     * the console when the line is logged. The source is read only as far
     * as fits (plus one byte to tell a cut word). */
    size_t length = 0;
    while (length < size - 1 && in[length] != '\0') {
        unsigned char c = (unsigned char)in[length];
        out[length] = c < 0x20 || c == 0x7F ? ' ' : (char)c;
        length++;
    }
    out[length] = '\0';
    if (in[length] == '\0')
        return length;                      /* it all fitted */
    size_t kept = length;
    unsigned char next = (unsigned char)in[kept];
    if (next != ' ' && next >= 0x20 && next != 0x7F) {   /* the cut is inside a word */
        while (kept > 0 && out[kept - 1] != ' ')
            kept--;
    }
    out[kept] = '\0';
    return kept;
}

bool boot_cmdline_contains(const char *cmdline, const char *word)
{
    const char *p = cmdline;
    size_t word_len = strlen(word);

    while (*p) {
        while (*p == ' ')
            p++;
        const char *start = p;
        while (*p && *p != ' ')
            p++;
        if ((size_t)(p - start) == word_len && word_len > 0 &&
            strncmp(start, word, word_len) == 0)
            return true;
    }
    return false;
}

bool boot_cmdline_value(const char *cmdline, const char *key, char *out, size_t size)
{
    if (cmdline == NULL || key == NULL || out == NULL || size == 0)
        return false;
    size_t key_len = strlen(key);
    for (const char *p = cmdline; *p != '\0';) {
        while (*p == ' ')
            p++;
        const char *word = p;
        while (*p != '\0' && *p != ' ')
            p++;
        size_t len = (size_t)(p - word);
        if (key_len > 0 && len > key_len && strncmp(word, key, key_len) == 0 &&
            word[key_len] == '=') {
            size_t n = len - key_len - 1;
            if (n >= size)
                n = size - 1;               /* cut: see boot_info.h */
            memcpy(out, word + key_len + 1, n);
            out[n] = '\0';
            return true;
        }
    }
    return false;
}

/*
 * store.c - the saved index's file format (search.h; persist.c reads
 * and writes the file). Pure: memory in, memory out, no system calls, so
 * the host fuzzer (tools/fuzz/net/fuzz_searchidx.c) runs it as it is.
 *
 *   offset  size                  what
 *   0       80                    struct store_header: "KOVSRCH\x1a", the
 *                                 version (1), the header's size, whose
 *                                 index (uid), the options' hash, when it
 *                                 was built, the counts, CRC-32
 *   80      count * 24            the entries, struct entry as in memory
 *           by_name_count * 4     the name order (entry numbers)
 *           names_size            the names, each ending with NUL
 *
 * Each section after the header is padded with zeros to 8 bytes, so the
 * entries and the numbers are aligned where they lie: a loaded index
 * points into the file's bytes (ix->block) instead of copying them. All
 * numbers are little-endian (Kovalen runs on x86-64 only).
 *
 * The CRC-32 covers everything after the header. A file is used only if
 * every check below passes; otherwise it is as if there were none (the
 * index is built again, and the next save replaces the file):
 *   - the magic, the version and the header size;
 *   - the size: exactly what the counts say (truncated or too long);
 *   - the checksum;
 *   - the content, as if the checksum proved nothing: every name offset
 *     inside the names, the names ending with NUL, every parent an
 *     earlier folder (so there are no loops and a path is never deeper
 *     than SEARCH_MAX_DEPTH), the first entry a root, flags known, the
 *     name order a permutation of the non-roots in name order, padding
 *     zero. So nothing in a hostile file can make Search read outside
 *     it, loop, or show a path that isn't made of its names.
 */
#include "search.h"
#include "lib/crc32.h"

static const uint8_t zeros[8];

static size_t pad8(size_t n)
{
    return (8 - (n & 7)) & 7;
}

const char *store_error_text(int error)
{
    switch (error) {
    case STORE_OK:           return "fine";
    case STORE_TOO_SMALL:    return "too short to be an index";
    case STORE_BAD_MAGIC:    return "not an index file";
    case STORE_BAD_VERSION:  return "made by another version of Search";
    case STORE_BAD_SIZE:     return "cut short or too long (truncated)";
    case STORE_BAD_CHECKSUM: return "damaged (the checksum doesn't match)";
    case STORE_BAD_DATA:     return "damaged (its contents don't hold together)";
    case STORE_NO_MEMORY:    return "too big for the memory there is";
    default:                 return "unreadable";
    }
}

size_t store_size(const struct index *ix)
{
    size_t by = ix->by_name_count * sizeof(uint32_t);
    return sizeof(struct store_header) + ix->count * sizeof(struct entry) + by + pad8(by) +
           ix->names_used + pad8(ix->names_used);
}

size_t store_parts(const struct index *ix, const struct store_header *h, struct store_part *out)
{
    size_t n = 0;
    size_t by = ix->by_name_count * sizeof(uint32_t);
    out[n++] = (struct store_part){ h, sizeof *h };
    out[n++] = (struct store_part){ ix->entries, ix->count * sizeof(struct entry) };
    out[n++] = (struct store_part){ ix->by_name, by };
    out[n++] = (struct store_part){ zeros, pad8(by) };
    out[n++] = (struct store_part){ ix->names, ix->names_used };
    out[n++] = (struct store_part){ zeros, pad8(ix->names_used) };
    return n;
}

void store_header_make(const struct index *ix, const struct store_meta *meta,
                       struct store_header *out)
{
    memset(out, 0, sizeof *out);
    memcpy(out->magic, STORE_MAGIC, 8);
    out->version = STORE_VERSION;
    out->header_size = sizeof *out;
    out->uid = meta->uid;
    out->options_hash = meta->options_hash;
    out->built_at = ix->built_at;
    out->count = ix->count;
    out->by_name_count = ix->by_name_count;
    out->names_size = ix->names_used;
    out->walk_ms = ix->walk_ms > 0xFFFFFFFFu ? 0xFFFFFFFFu : (uint32_t)ix->walk_ms;
    out->unreadable = ix->unreadable;
    struct store_part parts[8];
    size_t n = store_parts(ix, out, parts);
    uint32_t crc = 0;
    for (size_t i = 1; i < n; i++)
        if (parts[i].size > 0)
            crc = crc32(crc, parts[i].data, parts[i].size);
    out->checksum = crc;
}

int store_encode(const struct index *ix, const struct store_meta *meta, void **out, size_t *size)
{
    struct store_header h;
    store_header_make(ix, meta, &h);
    size_t total = store_size(ix);
    uint8_t *buffer = malloc(total ? total : 1);
    if (buffer == NULL)
        return STORE_NO_MEMORY;
    struct store_part parts[8];
    size_t n = store_parts(ix, &h, parts), at = 0;
    for (size_t i = 0; i < n; i++) {
        if (parts[i].size > 0)
            memcpy(buffer + at, parts[i].data, parts[i].size);
        at += parts[i].size;
    }
    *out = buffer;
    *size = total;
    return STORE_OK;
}

static bool all_zero(const uint8_t *p, size_t n)
{
    for (size_t i = 0; i < n; i++)
        if (p[i] != 0)
            return false;
    return true;
}

/* The content checks (see the top). */
static int check(const uint8_t *base, const struct store_header *h, size_t names_at,
                 size_t by_at)
{
    size_t count = (size_t)h->count, by_count = (size_t)h->by_name_count;
    size_t names_size = (size_t)h->names_size;
    const struct entry *entries = (const struct entry *)(base + sizeof *h);
    const uint32_t *by_name = (const uint32_t *)(base + by_at);
    const char *names = (const char *)(base + names_at);
    if (count == 0 || names_size == 0 || names[names_size - 1] != '\0')
        return STORE_BAD_DATA;
    if (!all_zero(base + by_at + by_count * 4, pad8(by_count * 4)) ||
        !all_zero(base + names_at + names_size, pad8(names_size)))
        return STORE_BAD_DATA;
    if (entries[0].parent != SEARCH_NO_PARENT || !entry_is_dir(&entries[0]))
        return STORE_BAD_DATA;
    uint8_t *depth = malloc(count);
    uint8_t *seen = calloc(count, 1);
    if (depth == NULL || seen == NULL) {
        free(depth);
        free(seen);
        return STORE_NO_MEMORY;
    }
    int result = STORE_OK;
    size_t non_roots = 0;
    for (size_t i = 0; i < count && result == STORE_OK; i++) {
        const struct entry *e = &entries[i];
        if ((e->flags & ~ENTRY_DIR) != 0 || e->reserved[0] || e->reserved[1] || e->reserved[2] ||
            e->name >= names_size) {
            result = STORE_BAD_DATA;
        } else if (e->parent == SEARCH_NO_PARENT) {
            if (!entry_is_dir(e))
                result = STORE_BAD_DATA;            /* a root is a folder */
            depth[i] = 0;
        } else if (e->parent >= i || !entry_is_dir(&entries[e->parent]) ||
                   depth[e->parent] >= SEARCH_MAX_DEPTH) {
            result = STORE_BAD_DATA;                /* loops, files as folders, too deep */
        } else {
            depth[i] = (uint8_t)(depth[e->parent] + 1);
            non_roots++;
        }
    }
    if (result == STORE_OK && non_roots != by_count)
        result = STORE_BAD_DATA;
    for (size_t k = 0; k < by_count && result == STORE_OK; k++) {
        uint32_t i = by_name[k];
        if (i >= count || seen[i] || entries[i].parent == SEARCH_NO_PARENT) {
            result = STORE_BAD_DATA;
            break;
        }
        seen[i] = 1;
        if (k > 0 && search_name_compare(names + entries[by_name[k - 1]].name, names + entries[i].name) > 0)
            result = STORE_BAD_DATA;                /* not in name order */
    }
    free(depth);
    free(seen);
    return result;
}

int store_decode(void *buffer, size_t size, struct index *ix, struct store_meta *meta)
{
    const uint8_t *base = buffer;
    struct store_header h;
    if (size < sizeof h)
        return STORE_TOO_SMALL;
    memcpy(&h, base, sizeof h);
    if (memcmp(h.magic, STORE_MAGIC, 8) != 0)
        return STORE_BAD_MAGIC;
    if (h.version != STORE_VERSION || h.header_size != sizeof h || h.reserved[0] != 0 ||
        h.reserved[1] != 0 || h.reserved[2] != 0)
        return STORE_BAD_VERSION;
    if (h.count > 0x7FFFFFF0u || h.by_name_count > h.count || h.names_size > 0xFFFFFFF0u)
        return STORE_BAD_SIZE;
    size_t count = (size_t)h.count, by_count = (size_t)h.by_name_count;
    size_t names_size = (size_t)h.names_size;
    size_t by_at = sizeof h + count * sizeof(struct entry);
    size_t names_at = by_at + by_count * 4 + pad8(by_count * 4);
    size_t total = names_at + names_size + pad8(names_size);
    if (total != size)
        return STORE_BAD_SIZE;
    if (crc32(0, base + sizeof h, size - sizeof h) != h.checksum)
        return STORE_BAD_CHECKSUM;
    int err = check(base, &h, names_at, by_at);
    if (err != STORE_OK)
        return err;

    index_init(ix);
    ix->block = buffer;
    ix->entries = (struct entry *)(base + sizeof h);
    ix->count = ix->capacity = count;
    ix->by_name = (uint32_t *)(base + by_at);
    ix->by_name_count = by_count;
    ix->names = (char *)(base + names_at);
    ix->names_used = ix->names_capacity = names_size;
    for (size_t i = 0; i < count; i++)
        if (ix->entries[i].parent != SEARCH_NO_PARENT) {
            if (entry_is_dir(&ix->entries[i]))
                ix->folders++;
            else
                ix->files++;
        }
    ix->ordered = true;
    ix->built_at = h.built_at;
    ix->walk_ms = h.walk_ms;
    ix->unreadable = h.unreadable;
    ix->version = 1;
    if (meta != NULL) {
        meta->uid = h.uid;
        meta->options_hash = h.options_hash;
    }
    return STORE_OK;
}

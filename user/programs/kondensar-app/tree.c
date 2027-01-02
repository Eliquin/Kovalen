/*
 * tree.c - the archive's entries as a tree (tree.h) for Kondensar's
 * window: folders found or made up part by part, sizes added up, children
 * sorted, and the rows shown. The names come from the archive, so every
 * size here is bounded by what was counted first, and no loop depends on
 * the input being well formed (audit 18 H1: a crafted archive with more
 * folders than index slots once made the index's probe spin forever).
 * Built into the window and, on the build machine, into the archive
 * fuzzer.
 */
#ifdef KZ_HOST
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#else
#include "kovalen.h"
#endif
#include "tree.h"

static char lower(char c)
{
    return c >= 'A' && c <= 'Z' ? (char)(c + 32) : c;
}


/* Case-insensitive name order; ties by bytes, so no two names are equal. */
static int name_order(const char *a, size_t an, const char *b, size_t bn)
{
    size_t n = an < bn ? an : bn;
    for (size_t i = 0; i < n; i++) {
        char x = lower(a[i]), y = lower(b[i]);
        if (x != y)
            return (unsigned char)x < (unsigned char)y ? -1 : 1;
    }
    if (an != bn)
        return an < bn ? -1 : 1;
    int c = memcmp(a, b, n);
    return c;
}

static int node_order(const struct tree_node *a, const struct tree_node *b)
{
    if (a->folder != b->folder)
        return a->folder ? -1 : 1;
    return name_order(a->name, a->name_length, b->name, b->name_length);
}

/* The (parent, name) -> folder index: building is then O(n), whatever the
 * shape (100 000 entries in one folder would be O(n^2) by scanning). */
struct folder_index {
    int32_t *slots;
    size_t   mask;
};

static uint64_t hash_part(int32_t parent, const char *name, size_t n)
{
    uint64_t h = 1469598103934665603ull ^ (uint64_t)(uint32_t)parent;
    for (size_t i = 0; i < n; i++)
        h = (h ^ (uint8_t)name[i]) * 1099511628211ull;
    return h;
}

/* The folder (parent, name), or -1 with *slot the empty slot to put it
 * in, or -2 when every slot was looked at and none was empty. tree_build
 * sizes the table at twice the most folders it can hold, so -2 means a
 * broken count; it is still a clean "damaged archive", never a spin. */
static int32_t index_find(const struct folder_index *ix, const struct tree *t, int32_t parent,
                          const char *name, size_t n, size_t *slot)
{
    size_t i = (size_t)hash_part(parent, name, n) & ix->mask;
    for (size_t probes = 0; probes <= ix->mask; probes++, i = (i + 1) & ix->mask) {
        int32_t k = ix->slots[i];
        if (k < 0) {
            *slot = i;
            return -1;
        }
        const struct tree_node *node = &t->nodes[k];
        if (node->parent == parent && node->name_length == n && memcmp(node->name, name, n) == 0)
            return k;
    }
    return -2;
}

static int32_t add_node(struct tree *t, int32_t parent, const char *name, size_t n, bool folder)
{
    if (t->count == t->capacity) {
        size_t capacity = t->capacity ? t->capacity * 2 : 64;
        struct tree_node *nodes = realloc(t->nodes, capacity * sizeof *nodes);
        if (nodes == NULL)
            return -1;
        t->nodes = nodes;
        t->capacity = capacity;
    }
    int32_t k = (int32_t)t->count++;
    struct tree_node *node = &t->nodes[k];
    memset(node, 0, sizeof *node);
    node->name = name;
    node->name_length = (uint32_t)n;
    node->parent = parent;
    node->first_child = node->next_sibling = -1;
    node->entry = -1;
    node->folder = folder;
    node->type = folder ? KZ_ENTRY_FOLDER : KZ_ENTRY_FILE;
    if (parent >= 0) {
        uint32_t d = t->nodes[parent].parent < 0 ? 0 : t->nodes[parent].depth + 1u;
        node->depth = (uint8_t)(d > 255 ? 255 : d);
        node->next_sibling = t->nodes[parent].first_child;
        t->nodes[parent].first_child = k;
    }
    return k;
}

/* Sort every folder's children (shell sort of an index array, relinked). */
static int sort_children(struct tree *t)
{
    int32_t *buffer = malloc((t->count ? t->count : 1) * sizeof *buffer);
    if (buffer == NULL)
        return -ENOMEM;
    for (size_t p = 0; p < t->count; p++) {
        size_t n = 0;
        for (int32_t c = t->nodes[p].first_child; c >= 0; c = t->nodes[c].next_sibling)
            buffer[n++] = c;
        if (n < 2)
            continue;
        for (size_t gap = n / 2; gap > 0; gap /= 2)
            for (size_t i = gap; i < n; i++) {
                int32_t v = buffer[i];
                size_t j = i;
                for (; j >= gap && node_order(&t->nodes[buffer[j - gap]], &t->nodes[v]) > 0;
                     j -= gap)
                    buffer[j] = buffer[j - gap];
                buffer[j] = v;
            }
        t->nodes[p].first_child = buffer[0];
        for (size_t i = 0; i + 1 < n; i++)
            t->nodes[buffer[i]].next_sibling = buffer[i + 1];
        t->nodes[buffer[n - 1]].next_sibling = -1;
    }
    free(buffer);
    return 0;
}

int tree_build(struct tree *t, const struct kz_entry *const *entries, size_t count)
{
    memset(t, 0, sizeof *t);
    struct folder_index ix = { NULL, 0 };
    /* The most folders the names can make: one per part of a name (the
     * last part of a file's name is the file, but counting it too keeps
     * this simple and safe). Sized from parts, not entries: one entry
     * "a/a/.../f" makes hundreds of folders (audit 18 H1, K1870). */
    size_t parts = 0;
    for (size_t e = 0; e < count; e++) {
        const char *p = entries[e]->name;
        bool in_part = false;
        for (; *p != '\0'; p++) {
            if (*p != '/' && !in_part)
                parts++;
            in_part = *p != '/';
        }
        /* Nodes are int32_t indexes, and the index below must fit: an
         * archive that can't fit is damaged (the library's limits keep
         * real ones far below). */
        if (parts > (size_t)INT32_MAX / 4)
            return -EINVAL;
    }
    size_t slots = 64;
    while (slots < parts * 2 + 64)          /* at most half full */
        slots *= 2;
    ix.slots = malloc(slots * sizeof *ix.slots);
    ix.mask = slots - 1;
    if (ix.slots == NULL || add_node(t, -1, "", 0, true) < 0)
        goto no_memory;
    for (size_t i = 0; i < slots; i++)
        ix.slots[i] = -1;
    t->nodes[0].expanded = true;

    for (size_t e = 0; e < count; e++) {
        const struct kz_entry *entry = entries[e];
        const char *p = entry->name;
        bool is_folder = entry->type == KZ_ENTRY_FOLDER;
        int32_t parent = 0;
        int32_t node = -1;
        /* Each part: folders are found or made; the last part is the
         * entry itself. */
        while (*p != '\0') {
            while (*p == '/')
                p++;
            const char *start = p;
            while (*p != '\0' && *p != '/')
                p++;
            size_t n = (size_t)(p - start);
            while (*p == '/')
                p++;
            if (n == 0 || (n == 1 && start[0] == '.'))
                continue;
            bool last = *p == '\0';
            if (!last || is_folder) {
                size_t slot = 0;
                int32_t k = index_find(&ix, t, parent, start, n, &slot);
                if (k == -2)
                    goto damaged;
                if (k < 0) {
                    /* Only folders go into the index, so what it finds
                     * is always a folder. */
                    k = add_node(t, parent, start, n, true);
                    if (k < 0)
                        goto no_memory;
                    ix.slots[slot] = k;
                }
                parent = k;
                node = k;
            } else {
                node = add_node(t, parent, start, n, false);
                if (node < 0)
                    goto no_memory;
            }
        }
        if (node < 0) {
            /* "./" or "" on its own: the top itself (a folder), or a file
             * with no name - shown as it is. */
            if (is_folder)
                continue;
            node = add_node(t, 0, entry->name, strlen(entry->name), false);
            if (node < 0)
                goto no_memory;
        }
        struct tree_node *nd = &t->nodes[node];
        nd->entry = (int32_t)e;
        nd->type = entry->type;
        nd->flags = entry->flags;
        nd->modified = entry->modified;
        if (!nd->folder) {
            nd->size = entry->size;
            nd->packed = entry->compressed;
            nd->files = entry->type == KZ_ENTRY_FILE;
        }
    }
    free(ix.slots);
    ix.slots = NULL;

    /* Sizes, counts and flags up the tree: a child always comes after
     * its parent, so one pass from the end adds everything up. */
    for (size_t k = t->count; k-- > 1;) {
        struct tree_node *nd = &t->nodes[k];
        struct tree_node *up = &t->nodes[nd->parent];
        up->size += nd->size;
        up->packed += nd->packed;
        up->files += nd->files;
        up->flags |= nd->flags & (KZ_ENTRY_UNSAFE | KZ_ENTRY_ENCRYPTED | KZ_ENTRY_UNSUPPORTED);
        if (nd->folder)
            t->folders++;
    }
    t->files = t->nodes[0].files;
    t->size = t->nodes[0].size;
    t->packed = t->nodes[0].packed;
    if (sort_children(t) < 0)
        goto no_memory;
    /* A few folders at the top: show what is in them straight away. */
    if (tree_top_count(t) <= 3)
        for (int32_t c = t->nodes[0].first_child; c >= 0; c = t->nodes[c].next_sibling)
            t->nodes[c].expanded = t->nodes[c].folder;
    if (tree_flatten(t) < 0)
        goto no_memory;
    return 0;

no_memory:
    free(ix.slots);
    tree_free(t);
    return -ENOMEM;

damaged:
    free(ix.slots);
    tree_free(t);
    return -EINVAL;
}

void tree_free(struct tree *t)
{
    free(t->nodes);
    free(t->rows);
    memset(t, 0, sizeof *t);
}

int tree_flatten(struct tree *t)
{
    free(t->rows);
    t->rows = NULL;
    t->row_count = 0;
    if (t->count <= 1)
        return 0;
    t->rows = malloc((t->count - 1) * sizeof *t->rows);
    if (t->rows == NULL)
        return -ENOMEM;
    /* Depth first, without recursion: go down into an expanded folder,
     * else on to the next sibling, else back up. */
    int32_t k = t->nodes[0].first_child;
    while (k >= 0) {
        t->rows[t->row_count++] = k;
        const struct tree_node *nd = &t->nodes[k];
        if (nd->folder && nd->expanded && nd->first_child >= 0) {
            k = nd->first_child;
            continue;
        }
        while (k > 0 && t->nodes[k].next_sibling < 0)
            k = t->nodes[k].parent;
        k = k > 0 ? t->nodes[k].next_sibling : -1;
    }
    return 0;
}

size_t tree_top_count(const struct tree *t)
{
    size_t n = 0;
    if (t->count == 0)
        return 0;
    for (int32_t c = t->nodes[0].first_child; c >= 0; c = t->nodes[c].next_sibling)
        n++;
    return n;
}

size_t tree_selected_count(const struct tree *t)
{
    size_t n = 0;
    for (size_t k = 1; k < t->count; k++)
        n += t->nodes[k].selected;
    return n;
}

int tree_selected_entries(const struct tree *t, size_t entry_count, size_t **out, size_t *count)
{
    *out = NULL;
    *count = 0;
    if (tree_selected_count(t) == 0)
        return 0;
    bool *take = calloc(entry_count ? entry_count : 1, 1);
    if (take == NULL)
        return -ENOMEM;
    /* A node is taken when it or a folder above it is selected. A parent
     * always comes before its children in the node array, so one pass
     * carries "inside a selection" down: O(n), where walking up from
     * every node was O(n x depth) - seconds for one hostile entry
     * thousands of folders deep. */
    bool *inside = calloc(t->count, 1);
    if (inside == NULL) {
        free(take);
        return -ENOMEM;
    }
    for (size_t k = 1; k < t->count; k++) {
        const struct tree_node *nd = &t->nodes[k];
        inside[k] = nd->selected || (nd->parent > 0 && inside[nd->parent]);
        if (nd->entry < 0 || (size_t)nd->entry >= entry_count)
            continue;
        take[nd->entry] |= inside[k];
    }
    free(inside);
    size_t n = 0;
    for (size_t e = 0; e < entry_count; e++)
        n += take[e];
    size_t *list = malloc((n ? n : 1) * sizeof *list);
    if (list == NULL) {
        free(take);
        return -ENOMEM;
    }
    n = 0;
    for (size_t e = 0; e < entry_count; e++)
        if (take[e])
            list[n++] = e;
    free(take);
    if (n == 0) {
        /* Only made-up folders, holding nothing: an empty selection
         * still means "this", never "everything". */
        free(list);
        return -ENOENT;
    }
    *out = list;
    *count = n;
    return 0;
}


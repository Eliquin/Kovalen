/*
 * tree.h - the archive's entries as a tree of folders and files, for
 * Kondensar's window (tree.c). Kept apart from kzapp.h, with nothing but
 * kondensar.h under it, so that the archive fuzzer (tools/fuzz/archive)
 * can build hostile names into a tree on the build machine: the names
 * come from the archive, so this code reads untrusted input.
 */
#ifndef KZ_TREE_H
#define KZ_TREE_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "kondensar.h"


/*
 * The archive's entries as a tree. Names are split at '/'; a leading
 * "./" and empty parts vanish; folders the archive doesn't list itself
 * ("a/b.txt" without "a/") are made up. Node 0 is the (hidden) root.
 * Children are sorted: folders first, then by name (ignoring case). A
 * folder's size and packed size are those of everything in it. Names
 * are not copied: they point into the entries, which must outlive the
 * tree (kz_close after tree_free).
 */
struct tree_node {
    const char *name;               /* this part of the entry's name      */
    uint32_t name_length;
    int32_t  parent, first_child, next_sibling;     /* -1: none            */
    int32_t  entry;                 /* the archive's index, -1: made up    */
    bool     folder, expanded, selected;
    uint8_t  depth;                 /* 0 at the top (capped at 255)        */
    uint32_t flags;                 /* KZ_ENTRY_* of the entry; a folder:
                                     * those of anything in it            */
    enum kz_entry_type type;
    uint64_t files;                 /* a folder: the files inside          */
    uint64_t size, packed;
    int64_t  modified;
};

struct tree {
    struct tree_node *nodes;
    size_t count, capacity;
    /* The rows shown: nodes in order, folders' children only when they
     * are expanded (tree_flatten). */
    int32_t *rows;
    size_t row_count;
    uint64_t files, folders, size, packed;      /* the whole archive       */
};

/* Build from `count` entries (the archive's, in order: entries[i] is
 * index i). 0, -ENOMEM, or -EINVAL when the names can't make a tree (a
 * damaged archive: more parts than a tree can hold); the tree is then
 * empty. Top-level folders start expanded when there are few of them.
 * The folder index is sized from the number of name parts, not of
 * entries: one entry "a/b/.../z" makes one folder per part (audit 18 H1,
 * K1870). */
int  tree_build(struct tree *t, const struct kz_entry *const *entries, size_t count);
void tree_free(struct tree *t);
/* Recompute the rows after expanding or collapsing. 0 or -ENOMEM. */
int  tree_flatten(struct tree *t);
/* How many things are at the top. */
size_t tree_top_count(const struct tree *t);
/* The entries the selection stands for, a folder bringing everything in
 * it (made-up folders too), in archive order, into a new array (free it).
 * 0 with *count 0 when nothing is selected (all); -ENOMEM. */
int  tree_selected_entries(const struct tree *t, size_t entry_count, size_t **out,
                           size_t *count);
/* Selected nodes. */
size_t tree_selected_count(const struct tree *t);

#endif

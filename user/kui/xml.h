/*
 * xml.h - the strict XML reader under Kovalen UI's layout files (xml.c
 * says what it accepts and why). Internal to the toolkit.
 */
#ifndef KUI_XML_H
#define KUI_XML_H

#include "kui/kui.h"

struct kui__xml_attr {
    uint32_t name, value;               /* offsets of NUL-ended strings in pool */
    uint32_t at;                        /* byte offset in the file            */
};

struct kui__xml_node {
    uint32_t name;                      /* in pool                            */
    uint32_t parent;                    /* index, UINT32_MAX for the root     */
    uint32_t depth;                     /* the root is 0                      */
    uint32_t attr_first, attr_count;    /* in attrs                           */
    uint32_t children;                  /* child elements                     */
    uint32_t text, text_length;         /* its text (only without children);
                                           text UINT32_MAX: none             */
    uint32_t at;                        /* byte offset of its '<'            */
    bool     closed;                    /* written <x/>                       */
};

/* A parsed file: the elements in document order (a parent before its
 * children), their attributes, and one pool of decoded strings. */
struct kui__xml {
    const char *src;                    /* the file (for kui__xml_where)      */
    size_t      src_length;
    char       *pool;
    size_t      pool_length;
    struct kui__xml_node *nodes;
    uint32_t    node_count, node_capacity;
    struct kui__xml_attr *attrs;
    uint32_t    attr_count, attr_capacity;
};

/* 0, or -EINVAL / -E2BIG / -ENOMEM with *err (may be NULL) filled. Free
 * with kui__xml_free either way. */
int  kui__xml_parse(const char *src, size_t length, struct kui__xml *x,
                    struct kui_layout_error *err);
void kui__xml_free(struct kui__xml *x);
/* The line and column (1-based) of byte offset `at`. */
void kui__xml_where(const struct kui__xml *x, uint32_t at, uint32_t *line, uint32_t *column);

#endif

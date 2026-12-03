/*
 * list.h - an "intrusive" doubly linked list (the same idea Linux uses).
 *
 * THE IDEA
 * A normal linked list allocates a node for every element, and the node
 * points at the element. That needs memory (kmalloc) every time something
 * joins a list - and allocating can fail, or isn't allowed (e.g. in an
 * interrupt handler).
 *
 * An intrusive list puts the links INSIDE the element instead:
 *
 *     struct thread {
 *         ...
 *         struct list_node run_node;    <- links for the run queue
 *     };
 *
 * Adding a thread to a list never allocates and never fails. To get from
 * a node back to the thread that contains it, list_entry() subtracts the
 * offset of the field (that is the classic "container_of" trick).
 *
 * THE SHAPE
 * Every list has a "head" node that is not an element. The list is a
 * circle: head <-> a <-> b <-> c <-> head. An empty list is a head that
 * points to itself. Because there is no NULL anywhere, insert and remove
 * have no special cases - fewer branches, fewer bugs.
 *
 * A node that is not in any list points to itself too (list_node_init), so
 * list_node_linked() can tell whether it is in a list. Removing a node
 * re-initialises it, so removing twice is harmless and detectable.
 */
#ifndef LIB_LIST_H
#define LIB_LIST_H

#include <stddef.h>
#include <stdbool.h>

struct list_node {
    struct list_node *next;
    struct list_node *prev;
};

/* For a list head (or node) that is a global/static variable. */
#define LIST_INIT(name) { .next = &(name), .prev = &(name) }

static inline void list_init(struct list_node *head)
{
    head->next = head;
    head->prev = head;
}

/* Same thing, but named for clarity when used on an element's node. */
static inline void list_node_init(struct list_node *node)
{
    list_init(node);
}

static inline bool list_empty(const struct list_node *head)
{
    return head->next == head;
}

/* Is this element's node currently in some list? */
static inline bool list_node_linked(const struct list_node *node)
{
    return node->next != node;
}

/* Insert `node` between two neighbours that are next to each other. */
static inline void list_insert_between(struct list_node *node,
                                       struct list_node *before,
                                       struct list_node *after)
{
    node->prev = before;
    node->next = after;
    before->next = node;
    after->prev = node;
}

/* Add at the end (a queue: first in, first out). */
static inline void list_push_back(struct list_node *head, struct list_node *node)
{
    list_insert_between(node, head->prev, head);
}

/* Add at the front. */
static inline void list_push_front(struct list_node *head, struct list_node *node)
{
    list_insert_between(node, head, head->next);
}

/* Insert `node` just before `position` (which may be the head = at the end). */
static inline void list_insert_before(struct list_node *position, struct list_node *node)
{
    list_insert_between(node, position->prev, position);
}

/* Take a node out of whatever list it is in. Safe on an unlinked node. */
static inline void list_remove(struct list_node *node)
{
    node->prev->next = node->next;
    node->next->prev = node->prev;
    list_node_init(node);
}

/* Remove and return the first node, or NULL if the list is empty. */
static inline struct list_node *list_pop_front(struct list_node *head)
{
    if (list_empty(head))
        return NULL;
    struct list_node *node = head->next;
    list_remove(node);
    return node;
}

/* From a pointer to the node, get the structure it is embedded in. */
#define list_entry(node_pointer, type, member) \
    ((type *)((char *)(node_pointer) - offsetof(type, member)))

/* Visit every node. Do NOT remove `pos` inside this loop... */
#define list_for_each(pos, head) \
    for (struct list_node *pos = (head)->next; pos != (head); pos = pos->next)

/* ...use this one instead: it remembers the next node before the body runs. */
#define list_for_each_safe(pos, head)                                        \
    for (struct list_node *pos = (head)->next, *pos##_next = pos->next;      \
         pos != (head); pos = pos##_next, pos##_next = pos->next)

#endif

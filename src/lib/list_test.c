/*
 * list_test.c - tests for lib/list.h.
 */
#include "lib/list.h"
#include "test/ktest.h"

struct item {
    int value;
    struct list_node node;
};

KTEST(list_push_pop_is_first_in_first_out)
{
    struct list_node head = LIST_INIT(head);
    struct item a = { .value = 1 }, b = { .value = 2 }, c = { .value = 3 };
    list_node_init(&a.node);
    list_node_init(&b.node);
    list_node_init(&c.node);

    KCHECK(list_empty(&head));
    KCHECK(list_pop_front(&head) == NULL);

    list_push_back(&head, &a.node);
    list_push_back(&head, &b.node);
    list_push_front(&head, &c.node);      /* c, a, b */
    KCHECK(!list_empty(&head));
    KCHECK(list_node_linked(&a.node));

    int order[3], n = 0;
    list_for_each(pos, &head)
        order[n++] = list_entry(pos, struct item, node)->value;
    KCHECK_EQ(n, 3);
    KCHECK_EQ(order[0], 3);
    KCHECK_EQ(order[1], 1);
    KCHECK_EQ(order[2], 2);

    KCHECK(list_pop_front(&head) == &c.node);
    KCHECK(!list_node_linked(&c.node));   /* removed nodes are reset */
    KCHECK(list_pop_front(&head) == &a.node);
    KCHECK(list_pop_front(&head) == &b.node);
    KCHECK(list_empty(&head));
}

KTEST(list_remove_in_the_middle_and_twice)
{
    struct list_node head = LIST_INIT(head);
    struct item items[5];
    for (int i = 0; i < 5; i++) {
        items[i].value = i;
        list_node_init(&items[i].node);
        list_push_back(&head, &items[i].node);
    }
    /* Remove the odd ones while walking: needs the _safe variant. */
    list_for_each_safe(pos, &head) {
        if (list_entry(pos, struct item, node)->value % 2)
            list_remove(pos);
    }
    list_remove(&items[1].node);          /* already removed: harmless */

    int expected = 0;
    list_for_each(pos, &head) {
        KCHECK_EQ(list_entry(pos, struct item, node)->value, expected);
        expected += 2;
    }
    KCHECK_EQ(expected, 6);

    /* Insert before a given position (used for sorted lists). */
    list_insert_before(&items[2].node, &items[1].node);   /* 0, 1, 2, 4 */
    int values[4], n = 0;
    list_for_each(pos, &head)
        values[n++] = list_entry(pos, struct item, node)->value;
    KCHECK_EQ(n, 4);
    KCHECK_EQ(values[1], 1);
    KCHECK_EQ(values[2], 2);
}

/*
 * handle_table_test.c - the handle table's undo of an install
 * (handle_install_tagged / handle_close_installed, proc/object.h).
 *
 * PORT_RECEIVE installs an attached handle and only then tells the
 * program its number; when that copy fails the install is undone. The
 * number is the lowest free one, so another thread of the program may use
 * it meanwhile (take a POSIX lock through it): the undo must run the
 * normal close callbacks. And the thread may close it and get the same
 * object back in the same slot (the ABA case): that handle is the
 * program's own, and the undo must leave it (review of K889).
 */
#include "test/ktest.h"
#include "proc/object.h"
#include "lib/errno.h"

static int closed_calls, closed_by_calls, destroyed;
static int64_t closed_by_pid;

static void counting_destroy(struct kobject *object)
{
    (void)object;
    destroyed++;
}

static void counting_closed(struct kobject *object, uint32_t rights)
{
    (void)object;
    (void)rights;
    closed_calls++;
}

static void counting_closed_by(struct kobject *object, int64_t pid)
{
    (void)object;
    closed_by_calls++;
    closed_by_pid = pid;
}

static const struct kobject_ops counting_ops = {
    .destroy = counting_destroy,
    .handle_closed = counting_closed,
    .handle_closed_by = counting_closed_by,
};

KTEST(an_undone_install_closes_like_a_close_and_spares_a_refilled_slot)
{
    static struct handle_table table;
    handle_table_init(&table);
    table.owner_pid = 4242;
    struct kobject object;
    kobject_init(&object, KOBJECT_FILE, &counting_ops);
    closed_calls = closed_by_calls = destroyed = 0;
    closed_by_pid = 0;

    /* The undo of an untouched install: the close callbacks run (a file's
     * handle_closed_by drops the program's POSIX locks on it). */
    uint32_t generation = 0;
    int h = handle_install_tagged(&table, &object, 7, &generation);
    KCHECK(h >= 0);
    KCHECK_EQ(handle_close_installed(&table, h, &object, generation), 0);
    KCHECK_EQ(closed_calls, 1);
    KCHECK_EQ(closed_by_calls, 1);
    KCHECK_EQ(closed_by_pid, 4242);
    KCHECK_EQ(object.references, 1u);   /* the table's reference dropped */

    /* ABA: closed by the program and filled again with the same object,
     * in the same slot - the program's handle now, left alone. */
    uint32_t first = 0, second = 0;
    h = handle_install_tagged(&table, &object, 7, &first);
    KCHECK(h >= 0);
    KCHECK_EQ(handle_close(&table, h), 0);
    int again = handle_install_tagged(&table, &object, 7, &second);
    KCHECK_EQ(again, h);
    KCHECK(second != first);
    closed_calls = closed_by_calls = 0;
    KCHECK_EQ(handle_close_installed(&table, h, &object, first), -EBADF);
    KCHECK_EQ(closed_calls, 0);
    struct kobject *got = NULL;
    KCHECK_EQ(handle_get(&table, h, KOBJECT_FILE, 0, &got, NULL), 0);
    if (got != NULL)
        kobject_put(got);
    /* Another object in the slot: refused too. */
    struct kobject other;
    kobject_init(&other, KOBJECT_FILE, &counting_ops);
    KCHECK_EQ(handle_close_installed(&table, h, &other, second), -EBADF);
    KCHECK_EQ(handle_close(&table, h), 0);
    KCHECK_EQ(object.references, 1u);
    KCHECK_EQ(destroyed, 0);
}

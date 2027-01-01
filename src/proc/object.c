/*
 * object.c - reference counting and handle tables. See object.h.
 */
#include "arch/x86_64/spec.h"
#include "proc/object.h"
#include "sched/rgroup.h"
#include "lib/errno.h"
#include "lib/panic.h"

void kobject_init(struct kobject *object, enum kobject_type type,
                  const struct kobject_ops *ops)
{
    KASSERT(ops != NULL && ops->destroy != NULL);
    object->type = type;
    object->references = 1;
    object->ops = ops;
}

void kobject_get(struct kobject *object)
{
    uint32_t old = __atomic_fetch_add(&object->references, 1, __ATOMIC_RELAXED);
    /* Taking a reference to an object that is already being destroyed
     * means someone used a stale pointer: a use-after-free bug. */
    KASSERT(old > 0 && old < UINT32_MAX);
}

bool kobject_try_get(struct kobject *object)
{
    uint32_t old = __atomic_load_n(&object->references, __ATOMIC_RELAXED);
    do {
        if (old == 0)
            return false;               /* its destroy runs, or is about to */
        KASSERT(old < UINT32_MAX);
    } while (!__atomic_compare_exchange_n(&object->references, &old, old + 1, true,
                                          __ATOMIC_ACQUIRE, __ATOMIC_RELAXED));
    return true;
}

void kobject_put(struct kobject *object)
{
    uint32_t old = __atomic_fetch_sub(&object->references, 1, __ATOMIC_ACQ_REL);
    KASSERT(old > 0);
    if (old == 1)
        object->ops->destroy(object);
}

void handle_table_init(struct handle_table *table)
{
    table->lock = (struct spinlock)SPINLOCK_INIT("handle table");
    table->owner_pid = 0;
    for (int i = 0; i < HANDLE_TABLE_SIZE; i++) {
        table->slots[i].object = NULL;
        table->slots[i].rights = 0;
        table->slots[i].generation = 0;
    }
    table->usable = HANDLE_TABLE_SIZE;
    table->group = NULL;
}

/* A refusal at the resource group's handle limit (not at the table's own
 * end): noted in the group (K1430). Atomics only, so the lock may be held. */
static void note_limit(const struct handle_table *table)
{
    if (table->group != NULL && table->usable < HANDLE_TABLE_SIZE)
        rgroup_note_passed(table->group, RGROUP_PASSED_HANDLES);
}

/* The one install loop. `counted`: a refusal at the group's handle limit
 * is noted in the group (and may end it, END ON LIMIT). Only an install the
 * process asked for itself counts; one another program caused - a handle
 * attached to a message it receives - does not (review of K1430, M1: else
 * anyone who can send to a limited service could end it). */
static int install(struct handle_table *table, struct kobject *object, uint32_t rights,
                   uint32_t *generation, bool counted)
{
    kobject_get(object);
    uint64_t flags = spin_lock_irqsave(&table->lock);
    for (int i = 0; i < (int)table->usable; i++) {
        if (table->slots[i].object == NULL) {
            table->slots[i].object = object;
            table->slots[i].rights = rights;
            table->slots[i].generation++;
            if (generation != NULL)
                *generation = table->slots[i].generation;
            spin_unlock_irqrestore(&table->lock, flags);
            return i;
        }
    }
    if (counted)
        note_limit(table);
    spin_unlock_irqrestore(&table->lock, flags);
    kobject_put(object);
    return -EMFILE;
}

int handle_install(struct handle_table *table, struct kobject *object, uint32_t rights)
{
    return install(table, object, rights, NULL, true);
}

int handle_install_tagged(struct handle_table *table, struct kobject *object,
                          uint32_t rights, uint32_t *generation)
{
    return install(table, object, rights, generation, true);
}

int handle_install_received(struct handle_table *table, struct kobject *object,
                            uint32_t rights, uint32_t *generation)
{
    return install(table, object, rights, generation, false);
}

int handle_install_at(struct handle_table *table, int h, struct kobject *object,
                      uint32_t rights)
{
    if (h < 0 || h >= HANDLE_TABLE_SIZE)
        return -EBADF;
    if ((uint32_t)h >= table->usable) {
        note_limit(table);
        return -EMFILE;                 /* past its group's handle limit */
    }
    kobject_get(object);
    uint64_t flags = spin_lock_irqsave(&table->lock);
    bool free = table->slots[h].object == NULL;
    if (free) {
        table->slots[h].object = object;
        table->slots[h].rights = rights;
        table->slots[h].generation++;
    }
    spin_unlock_irqrestore(&table->lock, flags);
    if (!free) {
        kobject_put(object);
        return -EBUSY;
    }
    return h;
}

int handle_get(struct handle_table *table, int h, enum kobject_type type,
               uint32_t needed, struct kobject **object_out, uint32_t *rights_out)
{
    if (h < 0 || h >= HANDLE_TABLE_SIZE)
        return -EBADF;
    /* The program's number, made safe from a guessed bounds check before
     * it indexes the table (Spectre v1; arch/x86_64/spec.h). */
    h = (int)spec_index((uint64_t)h, HANDLE_TABLE_SIZE);
    uint64_t flags = spin_lock_irqsave(&table->lock);
    struct handle_slot slot = table->slots[h];
    int result = 0;
    if (slot.object == NULL || (type != KOBJECT_ANY && slot.object->type != type))
        result = -EBADF;
    else if ((slot.rights & needed) != needed)
        result = -EPERM;
    else
        kobject_get(slot.object);       /* while the lock still protects the slot */
    spin_unlock_irqrestore(&table->lock, flags);

    if (result == 0) {
        *object_out = slot.object;
        if (rights_out)
            *rights_out = slot.rights;
    }
    return result;
}

static int close_checked(struct handle_table *table, int h, const struct kobject *expected,
                         bool check_generation, uint32_t generation);

int handle_close(struct handle_table *table, int h)
{
    return handle_close_if(table, h, NULL);
}

int handle_close_if(struct handle_table *table, int h, const struct kobject *expected)
{
    return close_checked(table, h, expected, false, 0);
}

int handle_close_installed(struct handle_table *table, int h, const struct kobject *expected,
                           uint32_t generation)
{
    if (expected == NULL)
        return -EBADF;
    return close_checked(table, h, expected, true, generation);
}

/* Close handle `h`; with `expected`, only while it holds that object, and
 * with `check_generation`, only while the slot is still that install. */
static int close_checked(struct handle_table *table, int h, const struct kobject *expected,
                         bool check_generation, uint32_t generation)
{
    if (h < 0 || h >= HANDLE_TABLE_SIZE)
        return -EBADF;
    h = (int)spec_index((uint64_t)h, HANDLE_TABLE_SIZE);   /* as in handle_get */
    uint64_t flags = spin_lock_irqsave(&table->lock);
    if ((expected != NULL && table->slots[h].object != expected) ||
        (check_generation && table->slots[h].generation != generation)) {
        spin_unlock_irqrestore(&table->lock, flags);
        return -EBADF;                  /* closed (and maybe reused) meanwhile */
    }
    struct handle_slot slot = table->slots[h];
    table->slots[h].object = NULL;
    table->slots[h].rights = 0;
    spin_unlock_irqrestore(&table->lock, flags);

    if (slot.object == NULL)
        return -EBADF;
    /* Callbacks run without the table lock: they may take other locks. */
    if (slot.object->ops->handle_closed)
        slot.object->ops->handle_closed(slot.object, slot.rights);
    if (slot.object->ops->handle_closed_by && table->owner_pid != 0)
        slot.object->ops->handle_closed_by(slot.object, table->owner_pid);
    kobject_put(slot.object);
    return 0;
}

void handle_table_close_all(struct handle_table *table)
{
    for (int i = 0; i < HANDLE_TABLE_SIZE; i++)
        handle_close(table, i);
}

int handle_count(struct handle_table *table)
{
    int count = 0;
    uint64_t flags = spin_lock_irqsave(&table->lock);
    for (int i = 0; i < HANDLE_TABLE_SIZE; i++)
        if (table->slots[i].object != NULL)
            count++;
    spin_unlock_irqrestore(&table->lock, flags);
    return count;
}

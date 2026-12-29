/*
 * port.c - message ports. See port.h.
 */
#include "proc/port.h"
#include "proc/cred.h"
#include "sched/poll.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/panic.h"

/* The published names. Short list, rarely used: a simple list is fine. */
static struct list_node registry = LIST_INIT(registry);
static struct spinlock registry_lock = SPINLOCK_INIT("port registry");

static void unpublish(struct port *port)
{
    uint64_t flags = spin_lock_irqsave(&registry_lock);
    bool was_published = list_node_linked(&port->registry_node);
    list_remove(&port->registry_node);
    spin_unlock_irqrestore(&registry_lock, flags);
    if (was_published)
        kobject_put(&port->object);      /* the registry's reference */
}

void port_message_free(struct port_message *message)
{
    if (message->attached != NULL)
        kobject_put(message->attached);
    kfree(message);
}

/* Throw away every queued message. Called once the port is dead. */
static void drain(struct port *port)
{
    struct list_node doomed = LIST_INIT(doomed);
    uint64_t flags = spin_lock_irqsave(&port->lock);
    while (!list_empty(&port->queue))
        list_push_back(&doomed, list_pop_front(&port->queue));
    port->queued = 0;
    spin_unlock_irqrestore(&port->lock, flags);

    /* Free outside the lock: dropping an attached object may destroy it,
     * and destroying a port takes other locks. */
    struct list_node *node;
    while ((node = list_pop_front(&doomed)) != NULL)
        port_message_free(list_entry(node, struct port_message, node));
}

void port_shut_down(struct port *port)
{
    uint64_t flags = spin_lock_irqsave(&port->lock);
    bool already = port->dead;
    port->dead = true;
    wait_queue_wake_all(&port->receivers);
    spin_unlock_irqrestore(&port->lock, flags);
    if (already)
        return;
    poll_notify(&port->object);         /* senders polling see the hang-up */
    unpublish(port);
    drain(port);
}

static void port_destroy(struct kobject *object)
{
    struct port *port = port_from_object(object);
    /* Nobody references it any more, so it can't be in the registry
     * (which holds a reference) - but it may still hold messages if its
     * receive handle was never closed normally. */
    KASSERT(!list_node_linked(&port->registry_node));
    port->dead = true;
    drain(port);
    kfree(port);
}

static void port_handle_closed(struct kobject *object, uint32_t rights)
{
    /* Only the creator has RECEIVE, and it can't be copied or sent: when
     * that one handle closes, nobody can ever receive again. */
    if (rights & RIGHT_RECEIVE)
        port_shut_down(port_from_object(object));
}

/* SYS_HANDLE_WAIT: the receiver asks "is there a message?", a sender
 * "is the receiver still there?". */
static uint32_t port_poll(struct kobject *object, uint32_t rights)
{
    struct port *port = port_from_object(object);
    uint64_t flags = spin_lock_irqsave(&port->lock);
    uint32_t ready = 0;
    if ((rights & RIGHT_RECEIVE) && port->queued > 0)
        ready |= HANDLE_READABLE;
    if (port->dead && !(rights & RIGHT_RECEIVE))
        ready |= HANDLE_HUNG_UP;
    spin_unlock_irqrestore(&port->lock, flags);
    return ready;
}

static const struct kobject_ops port_ops = {
    .destroy = port_destroy,
    .handle_closed = port_handle_closed,
    .poll = port_poll,
};

struct port *port_create(void)
{
    struct port *port = kzalloc(sizeof *port);
    if (port == NULL)
        return NULL;
    kobject_init(&port->object, KOBJECT_PORT, &port_ops);
    port->lock = (struct spinlock)SPINLOCK_INIT("port");
    list_init(&port->queue);
    wait_queue_init(&port->receivers, "port receive");
    list_node_init(&port->registry_node);
    return port;
}

/* Messages of one sender waiting, port->lock held (at most
 * PORT_QUEUE_MAX + PORT_KERNEL_EXTRA to count, and only once the queue is
 * half full). */
static uint32_t queued_from(struct port *port, int64_t sender_pid)
{
    uint32_t count = 0;
    list_for_each(node, &port->queue)
        if (list_entry(node, struct port_message, node)->sender_pid == sender_pid)
            count++;
    return count;
}

int port_send(struct port *port, const void *data, size_t size, int64_t sender_pid,
              struct kobject *attached, uint32_t attached_rights)
{
    return port_send_as(port, data, size, sender_pid,
                        sender_pid == 0 ? UID_ROOT : PORT_UID_UNKNOWN, 0, attached,
                        attached_rights);
}

int port_send_as(struct port *port, const void *data, size_t size, int64_t sender_pid,
                 uint32_t sender_uid, uint32_t sender_agent, struct kobject *attached,
                 uint32_t attached_rights)
{
    if (size > PORT_MESSAGE_MAX)
        return -EMSGSIZE;

    /* Allocate and fill the message before taking the lock. */
    struct port_message *message = kmalloc(sizeof *message + size);
    if (message == NULL)
        return -ENOMEM;
    list_node_init(&message->node);
    message->sender_pid = sender_pid;
    message->sender_uid = sender_uid;
    message->sender_agent = sender_agent;
    message->attached = NULL;
    message->attached_rights = attached_rights;
    message->size = (uint32_t)size;
    memcpy(message->data, data, size);

    uint64_t flags = spin_lock_irqsave(&port->lock);
    int result = 0;
    /* The kernel's own messages (sender 0: the console's power request)
     * get a few places more, so a full queue can't keep them out. */
    uint32_t limit = sender_pid > 0 ? PORT_QUEUE_MAX : PORT_QUEUE_MAX + PORT_KERNEL_EXTRA;
    if (port->dead)
        result = -EPIPE;
    else if (port->queued >= limit)
        result = -EAGAIN;       /* a slow receiver must not eat all memory */
    else if (port->shared && sender_pid > 0 && port->queued >= PORT_SENDER_SHARE &&
             queued_from(port, sender_pid) >= PORT_SENDER_SHARE)
        result = -EAGAIN;       /* one sender may fill half, never all */
    if (result == 0) {
        message->attached = attached;          /* the port owns it now */
        list_push_back(&port->queue, &message->node);
        port->queued++;
        wait_queue_wake_one(&port->receivers);
    }
    spin_unlock_irqrestore(&port->lock, flags);

    if (result != 0)
        kfree(message);         /* attached stays with the caller */
    else
        poll_notify(&port->object);     /* a receiver may be in SYS_HANDLE_WAIT */
    return result;
}

int port_receive(struct port *port, struct port_message **message_out, uint64_t deadline)
{
    uint64_t flags = spin_lock_irqsave(&port->lock);
    int result = 0;
    while (list_empty(&port->queue)) {
        if (port->dead) {
            result = -EPIPE;
            break;
        }
        result = wait_queue_wait_interruptible(&port->receivers, &port->lock, deadline);
        if (result != 0 && list_empty(&port->queue))
            break;              /* -ETIMEDOUT or -EINTR, nothing arrived */
        result = 0;
    }
    if (result == 0) {
        struct list_node *node = list_pop_front(&port->queue);
        port->queued--;
        *message_out = list_entry(node, struct port_message, node);
    }
    spin_unlock_irqrestore(&port->lock, flags);
    return result;
}

void port_message_return(struct port *port, struct port_message *message)
{
    uint64_t flags = spin_lock_irqsave(&port->lock);
    bool dead = port->dead;
    if (!dead) {
        list_push_front(&port->queue, &message->node);
        port->queued++;
        /* The send's one wake went to the receiver that gives it back; a
         * second receiving thread would sleep on to its time-out (review
         * of K889). */
        wait_queue_wake_one(&port->receivers);
    }
    spin_unlock_irqrestore(&port->lock, flags);
    if (dead)
        port_message_free(message);
    else
        poll_notify(&port->object);     /* and one in SYS_HANDLE_WAIT */
}

bool port_name_reserved(const char *name)
{
    static const char *const reserved[] = {
        "desktop",                      /* the window manager (WM_PORT_NAME) */
        PORT_NAME_INIT,                 /* process 1 (and only it: SYS_PORT_PUBLISH) */
    };
    for (size_t i = 0; i < sizeof reserved / sizeof reserved[0]; i++)
        if (strcmp(name, reserved[i]) == 0)
            return true;
    return false;
}

int port_publish(struct port *port, const char *name)
{
    size_t length = strnlen(name, PORT_NAME_MAX);
    if (length == 0 || length >= PORT_NAME_MAX)
        return -EINVAL;

    kobject_get(&port->object);         /* for the registry */
    uint64_t flags = spin_lock_irqsave(&registry_lock);
    int result = 0;
    if (port->dead)
        result = -EPIPE;
    else if (list_node_linked(&port->registry_node))
        result = -EBUSY;
    else {
        list_for_each(node, &registry) {
            struct port *other = list_entry(node, struct port, registry_node);
            if (strcmp(other->name, name) == 0) {
                result = -EEXIST;
                break;
            }
        }
    }
    if (result == 0) {
        strlcpy(port->name, name, sizeof port->name);
        list_push_back(&registry, &port->registry_node);
    }
    spin_unlock_irqrestore(&registry_lock, flags);
    if (result != 0)
        kobject_put(&port->object);
    return result;
}

struct port *port_lookup(const char *name)
{
    struct port *found = NULL;
    uint64_t flags = spin_lock_irqsave(&registry_lock);
    list_for_each(node, &registry) {
        struct port *port = list_entry(node, struct port, registry_node);
        if (strcmp(port->name, name) == 0) {
            found = port;
            kobject_get(&found->object);
            break;
        }
    }
    spin_unlock_irqrestore(&registry_lock, flags);
    return found;
}

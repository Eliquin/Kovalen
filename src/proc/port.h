/*
 * port.h - message ports: how processes talk to each other.
 *
 * A port is a mailbox. Its creator holds the only handle with the RECEIVE
 * right; anyone holding a SEND handle can drop messages into it. Messages
 * are small (up to PORT_MESSAGE_MAX bytes) and are COPIED into the kernel
 * on send and out again on receive, so sender and receiver never share
 * memory by accident.
 *
 * A message can carry ONE handle. The kernel moves the object into the
 * receiver's handle table, possibly with fewer rights. That's how an
 * application will give the window manager access to its window buffer
 * (a shared memory handle), or give a server a port to reply to.
 *
 * FINDING A PORT: a server publishes its port under a name ("wm"); clients
 * look the name up and get a SEND handle.
 *
 * WHEN THE RECEIVER DIES (or closes its handle) the port is "dead":
 * waiting messages are thrown away, the name is unpublished, and senders
 * get -EPIPE. A restarted server simply publishes a new port under the
 * same name, and clients reconnect - the basis for restarting a crashed
 * window manager without losing the whole system.
 */
#ifndef PROC_PORT_H
#define PROC_PORT_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "proc/object.h"
#include "sched/wait.h"
#include "lib/list.h"
#include "abi/syscall.h"

struct port_message {
    struct list_node node;
    int64_t          sender_pid;
    uint32_t         sender_uid;        /* as the sender ran when it sent */
    uint32_t         sender_agent;
    struct kobject  *attached;          /* NULL, or a reference we own   */
    uint32_t         attached_rights;
    uint32_t         size;
    bool             charged;           /* counted against sender_uid and
                                         * sender_agent (port.c, K971)   */
    struct port_charge *program;        /* and its sender's count, or NULL */
    uint8_t          data[];            /* `size` bytes                  */
};

/* Audit 7, K971: messages waiting in queues are kernel memory, so a
 * person's account may have at most this many queued at once, all its
 * programs and ports together (an agent: the smaller number, within its
 * person's); root, the services and the kernel are not counted. About
 * 300 bytes each: under 2.5 MiB per account. The per-port limit
 * (PORT_QUEUE_MAX) still holds first. */
#define PORT_QUEUED_PER_ACCOUNT 8192u
#define PORT_QUEUED_PER_AGENT   2048u
/* And per sending program (fresh review of audit 7): one program may have
 * at most PORT_QUEUED_PER_PROCESS queued, so it alone can't fill its
 * account's share; and a program with fewer than PORT_QUEUED_RESERVE
 * queued may send even when the account's share is full, so a stuck or
 * hostile app of the person can't silence the desktop's, transferk's or
 * Settings' requests. Worst case per account: the share plus
 * PORT_QUEUED_RESERVE for each of its programs (128 x 64), under 5 MiB. */
#define PORT_QUEUED_PER_PROCESS 1024u
#define PORT_QUEUED_RESERVE       64u

struct port;

/* A sending program's count of queued messages. The program holds one
 * reference and each of its queued messages another, so a message that
 * outlives its sender still finds it (port.c). */
struct port_charge {
    uint32_t queued;
    uint32_t refs;
};
/* The program's own reference, when its descriptor is freed (process.c;
 * safe with interrupts off). */
void port_charge_release(struct port_charge **holder);
/* port_send_as with an explicit holder of the sending program's count
 * (tests; port_send_as uses the current program's own). */
int port_send_held(struct port *port, const void *data, size_t size, int64_t sender_pid,
                   uint32_t sender_uid, uint32_t sender_agent, struct port_charge **holder);
/* How many messages account `uid` (agent: `agent` if non-zero) has
 * waiting in queues now (tests and the stats). */
uint32_t port_queued_by(uint32_t uid, uint32_t agent);

struct port {
    struct kobject    object;           /* must be first */
    struct spinlock   lock;             /* protects everything below     */
    struct list_node  queue;            /* waiting messages, oldest first */
    uint32_t          queued;
    bool              dead;
    bool              shared;           /* one sender may fill only
                                         * PORT_SENDER_SHARE of it (the
                                         * init port; see port_send) */
    struct wait_queue receivers;
    char              name[PORT_NAME_MAX];
    struct list_node  registry_node;    /* in the name registry if published */
};

/* A new port with one reference. NULL if out of memory. */
struct port *port_create(void);

static inline struct port *port_from_object(struct kobject *object)
{
    return (struct port *)object;
}

/*
 * Queue a message (data is copied). If `attached` is not NULL, the port
 * takes over the caller's reference to it on success.
 * Returns 0, -EMSGSIZE, -EAGAIN (queue full, or the sender's account or
 * agent has PORT_QUEUED_PER_* waiting already), -EPIPE (port dead),
 * -ENOMEM.
 */
int port_send_as(struct port *port, const void *data, size_t size, int64_t sender_pid,
                 uint32_t sender_uid, uint32_t sender_agent, struct kobject *attached,
                 uint32_t attached_rights);

/* The kernel's own messages (sender_pid 0: root, no agent). A non-zero
 * sender_pid here (tests of the queue) is marked PORT_UID_UNKNOWN, so
 * nothing can mistake it for root. */
#define PORT_UID_UNKNOWN 0xFFFFFFFFu
int port_send(struct port *port, const void *data, size_t size, int64_t sender_pid,
              struct kobject *attached, uint32_t attached_rights);

/*
 * Take the oldest message, waiting until the tick `deadline` if there is
 * none (the wait is interruptible). The caller owns the message: free it
 * with port_message_free(), or give it back with port_message_return().
 * Returns 0, -ETIMEDOUT, -EINTR or -EPIPE (dead and empty).
 */
int port_receive(struct port *port, struct port_message **message_out, uint64_t deadline);

/* Put a received message back at the FRONT of the queue (e.g. because
 * copying it to the program failed). */
void port_message_return(struct port *port, struct port_message *message);

/* Tests only (proc/syscall.c, K889): make the next PORT_RECEIVE by a
 * program named "abiprobe" fail to tell it the handle it installed. */
void port_test_fail_attached_info_copy(bool fail);
/* The same for a program of another name (audit 7: an agent's). */
void port_test_fail_attached_info_copy_for(const char *program, bool fail);
/* Whether that failure is still to come (not yet used up). */
bool port_test_fail_attached_info_copy_pending(void);

/* Free a message, dropping its attached reference if it still has one. */
void port_message_free(struct port_message *message);

/* Mark the port dead (its receiver is gone). */
void port_shut_down(struct port *port);

/*
 * Names that belong to system services: only a program from the boot
 * image (/bin, read-only) may publish them. Otherwise any program could
 * start before the desktop, claim "desktop", and receive every window's
 * input and pixels - or simply keep the real desktop from starting.
 */
bool port_name_reserved(const char *name);
/* Process 1's port (docs/SERVICES.md section 6): reserved, and only
 * process 1 may publish it. */
#define PORT_NAME_INIT "init"

/*
 * The name registry. port_publish: 0, -EINVAL (empty name), -EEXIST (the
 * name is taken by a live port), -EBUSY (this port already has a name),
 * -EPIPE (port dead). port_lookup returns a new reference, or NULL.
 */
int port_publish(struct port *port, const char *name);
struct port *port_lookup(const char *name);

/* Tests only (security/agents_test.c; proc/syscall.c has it): called in
 * an agent's PORT_RECEIVE after the attached handle's check, before its
 * install, with agent_map_lock held; NULL to stop. */
void port_test_agent_receive_hook(void (*hook)(void));
/* Off again, for the test runner (src/test/ktest_knobs.c); true if it was on. */
bool port_test_agent_receive_hook_disarm(void);

#endif

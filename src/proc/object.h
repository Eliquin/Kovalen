/*
 * object.h - kernel objects and handles.
 *
 * KERNEL OBJECTS
 * Things a program can own: a piece of shared memory, a message port (and
 * in Stage 5, open files). Each is a C struct that STARTS with a
 * `struct kobject`, so generic code (the handle table) can work with any
 * of them. A kobject is reference-counted: every handle, every mapping and
 * every message carrying it holds one reference; the object is destroyed
 * when the last reference goes.
 *
 * HANDLES
 * A program never sees kernel pointers. It gets small integers - handles -
 * that index ITS OWN handle table. Handle 3 in one process has nothing to
 * do with handle 3 in another. A program can only use objects it has a
 * handle for, and only in the ways its RIGHTS allow (abi/syscall.h). This
 * is called a "capability" design: having the handle IS the permission.
 */
#ifndef PROC_OBJECT_H
#define PROC_OBJECT_H

#include <stdint.h>
#include <stdbool.h>
#include "sync/spinlock.h"

enum kobject_type {
    KOBJECT_SHM  = 1,
    KOBJECT_PORT = 2,
    KOBJECT_FILE = 3,       /* an open file or directory (fs/vfs.h)   */
    KOBJECT_INPUT = 4,      /* the grabbed keyboard and mouse          */
    KOBJECT_DISPLAY = 5,    /* the screen, owned by a graphical program */
    KOBJECT_TERMINAL = 6,   /* a terminal window's shell (proc/terminal.h) */
    KOBJECT_SOCKET = 7,     /* a TCP or UDP socket (net/inet.h)        */
    KOBJECT_THREAD = 8,     /* a thread of the program (proc/syscall_thread.c) */
    KOBJECT_PIPE = 9,       /* one end of a pipe (proc/pipe.h)          */
    KOBJECT_AUDIO_STREAM = 10, /* a sound stream (drivers/audio/audio.c) */
    KOBJECT_PROCESS = 11,   /* a process handle (proc/syscall_process.c) */
    KOBJECT_RGROUP = 12,    /* a resource group (proc/syscall_process.c) */
    KOBJECT_AUDIO_CAPTURE = 13, /* a microphone stream (drivers/audio/capture.c) */
    KOBJECT_CAMERA = 14,    /* a camera stream (drivers/camera/camera.c) */
    KOBJECT_CONSOLE_WATCH = 15, /* a console's Ctrl+C watch (proc/console_mode.c) */
    KOBJECT_ANY  = 0,       /* handle_get only: "whatever type it is" */
};

struct kobject;

struct kobject_ops {
    /* The last reference is gone: free the object. */
    void (*destroy)(struct kobject *object);
    /* A handle to it was closed (optional). Ports use this to notice that
     * their receiver went away. */
    void (*handle_closed)(struct kobject *object, uint32_t rights);
    /* A handle to it in program `pid`'s table was closed (optional; after
     * handle_closed; not for a kernel table, pid 0). Files drop that
     * program's POSIX locks on the file here (fs/lock.c, K237). */
    void (*handle_closed_by)(struct kobject *object, int64_t pid);
    /* What is true right now, for SYS_HANDLE_WAIT (optional; without it
     * the object is never ready): HANDLE_READABLE and/or HANDLE_HUNG_UP.
     * `rights` are the handle's - a port is readable only for its
     * receiver. Must not sleep. Whoever changes the answer must call
     * poll_notify(key) (sched/poll.h) afterwards, or waiters won't notice;
     * `key` is what poll_key returns. */
    uint32_t (*poll)(struct kobject *object, uint32_t rights);
    /* The key its state changes are announced under (optional; default:
     * the object itself). For objects whose state lives in another
     * structure that does the notifying - an input handle's client. */
    const void *(*poll_key)(struct kobject *object);
};

struct kobject {
    enum kobject_type         type;
    uint32_t                  references;
    const struct kobject_ops *ops;
};

/* Start with one reference (owned by the creator). */
void kobject_init(struct kobject *object, enum kobject_type type,
                  const struct kobject_ops *ops);
void kobject_get(struct kobject *object);
void kobject_put(struct kobject *object);
/* A reference, unless the last one is already gone (the object is being
 * destroyed): for a registry that lists an object without holding a
 * reference to it and drops it from its destroy (camera.c's current
 * stream). The memory must still be valid: the caller holds the lock
 * the destroy takes before freeing. false: leave the object alone. */
bool kobject_try_get(struct kobject *object);

/* Per process. The desktop needs a few per window (a port to each
 * program, the window's shared memory), so this is generous. */
#define HANDLE_TABLE_SIZE 128

struct handle_slot {
    struct kobject *object;     /* NULL = free slot */
    uint32_t        rights;
    uint32_t        generation; /* raised by every install into the slot:
                                   tells "still the handle I installed"
                                   from "closed and filled again with the
                                   same object" (handle_close_installed) */
};

struct rgroup;
struct handle_table {
    struct spinlock    lock;
    struct handle_slot slots[HANDLE_TABLE_SIZE];
    /* Only the first `usable` slots are handed out (HANDLE_TABLE_SIZE, or
     * its resource group's handle limit, K1430: set when the process is
     * made, before it runs); a refusal at that limit is noted in `group`
     * (the process's, which it holds a reference to), which may end the
     * group (sched/rgroup.h, END ON LIMIT). */
    uint32_t           usable;
    struct rgroup     *group;
    int64_t            owner_pid;   /* the program it is for; 0: none yet
                                       or the kernel (handle_closed_by)  */
};

void handle_table_init(struct handle_table *table);

/* Put `object` in a free slot (taking a new reference). Returns the
 * handle, or -EMFILE if the table is full. */
int  handle_install(struct handle_table *table, struct kobject *object, uint32_t rights);

/* The same at exactly handle `h` (a program's standard handles 0-2,
 * abi/pipe.h). Returns h, -EBADF (no such slot) or -EBUSY (taken). */
int  handle_install_at(struct handle_table *table, int h, struct kobject *object,
                       uint32_t rights);

/*
 * Look up handle `h`: it must be of `type` (or anything, for KOBJECT_ANY)
 * and have at least `needed`
 * rights. On success returns 0 with a NEW reference in *object_out (the
 * caller must kobject_put it) and the handle's rights in *rights_out.
 * Errors: -EBADF (no such handle, wrong type), -EPERM (missing rights).
 */
int  handle_get(struct handle_table *table, int h, enum kobject_type type,
                uint32_t needed, struct kobject **object_out, uint32_t *rights_out);

/* 0 or -EBADF. */
int  handle_close(struct handle_table *table, int h);
/* The same, but only if handle `h` still holds `expected`: an undo of a
 * handle_install after the table lock was dropped - another thread of the
 * process may have closed it and got the number again for something else,
 * which mustn't be closed under it (audit 2). The caller keeps its own
 * reference to `expected` until then, so its address can't be reused. */
int  handle_close_if(struct handle_table *table, int h, const struct kobject *expected);
/* handle_install, also giving the slot's new generation (for
 * handle_close_installed). */
int  handle_install_tagged(struct handle_table *table, struct kobject *object,
                           uint32_t rights, uint32_t *generation);
/* handle_install_tagged for a handle another program attached to a message
 * this table's process receives: a refusal at its group's handle limit is
 * NOT noted in the group (the receiver didn't cause it, so it can't end a
 * group with END ON LIMIT; review of K1430, M1). -EMFILE all the same: the
 * caller drops the object and the receiver sees NO_HANDLE. */
int  handle_install_received(struct handle_table *table, struct kobject *object,
                             uint32_t rights, uint32_t *generation);
/* Undo a handle_install_tagged the program can't be told about (K889: the
 * PORT_RECEIVE info copy failed): close handle `h` through the normal
 * close path - handle_closed and handle_closed_by run, so a POSIX lock
 * another thread of the program took through the number meanwhile is
 * released - but only if the slot still holds `expected` AND the same
 * generation. A slot closed and filled again (even with the same object,
 * the ABA case) is the program's own handle now and is left alone.
 * 0 or -EBADF. */
int  handle_close_installed(struct handle_table *table, int h, const struct kobject *expected,
                            uint32_t generation);

/* A handle number as a system call passed it (64 bits). Anything above
 * INT32_MAX becomes -1 - an invalid handle - instead of being cut down to
 * its low 32 bits, which would quietly name a different, real handle
 * (0x100000003 is not handle 3). */
static inline int handle_from_user(uint64_t value)
{
    return value <= 0x7fffffffu ? (int)value : -1;
}

/* Close every handle (when a process ends). */
void handle_table_close_all(struct handle_table *table);

/* Number of handles in use (for tests and statistics). */
int  handle_count(struct handle_table *table);

#endif

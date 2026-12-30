/*
 * pipe.c - pipes (K2): the object, reading and writing, SYS_PIPE, and
 * starting a program with chosen standard handles (PIPE_SPAWN). Read
 * abi/pipe.h (what programs see) and proc/pipe.h (the design) first.
 */
#include "proc/pipe.h"
#include "proc/cred.h"
#include "proc/object.h"
#include "proc/process.h"
#include "security/agents.h"
#include "proc/signal.h"
#include "proc/uaccess.h"
#include "proc/syscall_spawn.h"
#include "sched/wait.h"
#include "sched/poll.h"
#include "sched/thread.h"
#include "mm/kheap.h"
#include "lib/errno.h"
#include "lib/panic.h"
#include "lib/string.h"
#include "lib/sha256.h"

struct pipe;

struct pipe_end {
    struct kobject object;          /* first: handles point here            */
    struct pipe   *pipe;
    bool           write;           /* the write end?                       */
    uint32_t       flags;           /* PIPE_NONBLOCK; under the pipe's lock */
};

struct pipe {
    struct spinlock   lock;
    uint8_t          *buffer;       /* PIPE_BUFFER_SIZE bytes: a ring       */
    size_t            head;         /* where the next read starts           */
    size_t            count;        /* bytes in the ring                    */
    bool              reader_open;  /* the read end object still exists     */
    bool              writer_open;
    bool              reading;      /* a reader is copying out (its turn)   */
    bool              writing;      /* a writer is copying in               */
    struct wait_queue readers;      /* waiting for data or for their turn   */
    struct wait_queue writers;      /* waiting for room or for their turn   */
    struct pipe_end   read_end;
    struct pipe_end   write_end;
    uint32_t          owner;        /* the account it is counted against    */
};

static uint32_t pipes_live;         /* atomic: at most PIPE_MAX_TOTAL       */

/*
 * K99: how many open pipes each account has made, so one account's
 * programs can't take all PIPE_MAX_TOTAL (-ENFILE for everyone else).
 * Root is not counted here, only in the total. A short table: when more
 * accounts than it holds have pipes open at once, the next is refused.
 */
#define PIPE_USERS 32
static struct { uint32_t uid; uint32_t count; } pipe_users[PIPE_USERS];
static struct spinlock pipe_users_lock = SPINLOCK_INIT("pipe users");

static bool user_take(uint32_t uid)
{
    if (uid == UID_ROOT)
        return true;
    bool ok = false;
    uint64_t flags = spin_lock_irqsave(&pipe_users_lock);
    int free_slot = -1;
    for (int i = 0; i < PIPE_USERS; i++) {
        if (pipe_users[i].count > 0 && pipe_users[i].uid == uid) {
            ok = pipe_users[i].count < PIPE_MAX_PER_USER;
            if (ok)
                pipe_users[i].count++;
            free_slot = -2;
            break;
        }
        if (pipe_users[i].count == 0 && free_slot == -1)
            free_slot = i;
    }
    if (free_slot >= 0) {
        pipe_users[free_slot].uid = uid;
        pipe_users[free_slot].count = 1;
        ok = true;
    }
    spin_unlock_irqrestore(&pipe_users_lock, flags);
    return ok;
}

static void user_give(uint32_t uid)
{
    if (uid == UID_ROOT)
        return;
    uint64_t flags = spin_lock_irqsave(&pipe_users_lock);
    for (int i = 0; i < PIPE_USERS; i++)
        if (pipe_users[i].count > 0 && pipe_users[i].uid == uid) {
            pipe_users[i].count--;
            break;
        }
    spin_unlock_irqrestore(&pipe_users_lock, flags);
}

static struct pipe_end *end_of(struct kobject *object)
{
    KASSERT(object->type == KOBJECT_PIPE);
    return (struct pipe_end *)object;
}

bool pipe_is_end(const struct kobject *object)
{
    return object->type == KOBJECT_PIPE;
}

bool pipe_is_write_end(const struct kobject *object)
{
    return object->type == KOBJECT_PIPE && ((const struct pipe_end *)object)->write;
}

uint32_t pipe_count(void)
{
    return __atomic_load_n(&pipes_live, __ATOMIC_RELAXED);
}

/* ---------------------------------------------------------- the object -- */

static void pipe_free(struct pipe *pipe)
{
    user_give(pipe->owner);
    /* What went through may have been a secret (a password line to
     * `settings --create-account`, sudo's): not left in freed memory. */
    if (pipe->buffer != NULL)
        secure_zero(pipe->buffer, PIPE_BUFFER_SIZE);
    kfree(pipe->buffer);
    kfree(pipe);
    __atomic_sub_fetch(&pipes_live, 1, __ATOMIC_RELAXED);
}

/* The last reference to one end is gone. */
static void end_destroy(struct kobject *object)
{
    struct pipe_end *end = end_of(object);
    struct pipe *pipe = end->pipe;
    uint64_t flags = spin_lock_irqsave(&pipe->lock);
    if (end->write)
        pipe->writer_open = false;      /* readers: the end of the stream */
    else
        pipe->reader_open = false;      /* writers: -EPIPE                */
    bool last = !pipe->reader_open && !pipe->writer_open;
    wait_queue_wake_all(&pipe->readers);
    wait_queue_wake_all(&pipe->writers);
    spin_unlock_irqrestore(&pipe->lock, flags);
    /* Only the addresses are used (poll.h hashes them), so it doesn't
     * matter if the other end frees the pipe meanwhile. */
    poll_notify(&pipe->read_end.object);
    poll_notify(&pipe->write_end.object);
    if (last)
        pipe_free(pipe);
}

static uint32_t end_poll(struct kobject *object, uint32_t rights)
{
    (void)rights;
    struct pipe_end *end = end_of(object);
    struct pipe *pipe = end->pipe;
    uint32_t ready = 0;
    uint64_t flags = spin_lock_irqsave(&pipe->lock);
    if (!end->write) {
        if (pipe->count > 0 || !pipe->writer_open)
            ready |= HANDLE_READABLE;
        if (!pipe->writer_open)
            ready |= HANDLE_HUNG_UP;
    } else {
        if (!pipe->reader_open)
            ready |= HANDLE_WRITABLE | HANDLE_HUNG_UP;  /* a write won't wait */
        else if (PIPE_BUFFER_SIZE - pipe->count >= PIPE_ATOMIC_MAX)
            ready |= HANDLE_WRITABLE;
    }
    spin_unlock_irqrestore(&pipe->lock, flags);
    return ready;
}

static const struct kobject_ops end_ops = {
    .destroy = end_destroy,
    .poll = end_poll,
};

int pipe_create(uint32_t flags, struct kobject **read_end, struct kobject **write_end)
{
    return pipe_create_as(cred_current().uid, flags, read_end, write_end);
}

int pipe_create_as(uint32_t uid, uint32_t flags, struct kobject **read_end,
                   struct kobject **write_end)
{
    if (flags & ~PIPE_FLAGS)
        return -EINVAL;
    if (__atomic_add_fetch(&pipes_live, 1, __ATOMIC_RELAXED) > PIPE_MAX_TOTAL) {
        __atomic_sub_fetch(&pipes_live, 1, __ATOMIC_RELAXED);
        return -ENFILE;
    }
    if (!user_take(uid)) {
        __atomic_sub_fetch(&pipes_live, 1, __ATOMIC_RELAXED);
        return -ENFILE;
    }
    struct pipe *pipe = kzalloc(sizeof *pipe);
    uint8_t *buffer = kmalloc(PIPE_BUFFER_SIZE);
    if (pipe == NULL || buffer == NULL) {
        kfree(pipe);
        kfree(buffer);
        user_give(uid);
        __atomic_sub_fetch(&pipes_live, 1, __ATOMIC_RELAXED);
        return -ENOMEM;
    }
    pipe->owner = uid;
    pipe->lock = (struct spinlock)SPINLOCK_INIT("pipe");
    pipe->buffer = buffer;
    pipe->reader_open = true;
    pipe->writer_open = true;
    wait_queue_init(&pipe->readers, "pipe read");
    wait_queue_init(&pipe->writers, "pipe write");
    kobject_init(&pipe->read_end.object, KOBJECT_PIPE, &end_ops);
    kobject_init(&pipe->write_end.object, KOBJECT_PIPE, &end_ops);
    pipe->read_end.pipe = pipe;
    pipe->write_end.pipe = pipe;
    pipe->write_end.write = true;
    pipe->read_end.flags = flags;
    pipe->write_end.flags = flags;
    *read_end = &pipe->read_end.object;
    *write_end = &pipe->write_end.object;
    return 0;
}

/* --------------------------------------------------- moving the bytes -- */

/* Copy between the ring at `at` (wrapping) and `outside`. */
static int ring_copy(struct pipe *pipe, size_t at, void *outside, size_t n, bool into_ring,
                     bool user)
{
    size_t first = PIPE_BUFFER_SIZE - at < n ? PIPE_BUFFER_SIZE - at : n;
    size_t pieces[2][2] = { { at, first }, { 0, n - first } };
    uint8_t *other = outside;
    for (int i = 0; i < 2; i++) {
        size_t length = pieces[i][1];
        if (length == 0)
            continue;
        uint8_t *ring = pipe->buffer + pieces[i][0];
        int err = 0;
        if (!user)
            memcpy(into_ring ? ring : other, into_ring ? other : ring, length);
        else if (into_ring)
            err = copy_from_user(ring, other, length);
        else
            err = copy_to_user(other, ring, length);
        if (err < 0)
            return -EFAULT;
        other += length;
    }
    return 0;
}

long pipe_read(struct kobject *object, void *buffer, size_t size, bool user, uint64_t deadline)
{
    struct pipe_end *end = end_of(object);
    if (end->write)
        return -EBADF;
    struct pipe *pipe = end->pipe;
    if (size == 0)
        return 0;
    uint64_t flags = spin_lock_irqsave(&pipe->lock);
    for (;;) {
        if (!pipe->reading && pipe->count > 0)
            break;
        if (!pipe->reading && !pipe->writer_open) {
            spin_unlock_irqrestore(&pipe->lock, flags);
            return 0;                   /* the end of the stream */
        }
        if (end->flags & PIPE_NONBLOCK) {
            spin_unlock_irqrestore(&pipe->lock, flags);
            return -EAGAIN;
        }
        int waited = wait_queue_wait_interruptible(&pipe->readers, &pipe->lock, deadline);
        if (waited < 0) {
            spin_unlock_irqrestore(&pipe->lock, flags);
            return waited;              /* -EINTR or -ETIMEDOUT */
        }
    }
    pipe->reading = true;
    size_t n = size < pipe->count ? size : pipe->count;
    size_t at = pipe->head;
    spin_unlock_irqrestore(&pipe->lock, flags);

    int err = ring_copy(pipe, at, buffer, n, false, user);

    flags = spin_lock_irqsave(&pipe->lock);
    pipe->reading = false;
    if (err == 0) {
        pipe->head = (pipe->head + n) % PIPE_BUFFER_SIZE;
        pipe->count -= n;
    }
    wait_queue_wake_all(&pipe->readers);    /* the next reader's turn */
    wait_queue_wake_all(&pipe->writers);    /* room */
    spin_unlock_irqrestore(&pipe->lock, flags);
    poll_notify(&pipe->write_end.object);
    poll_notify(&pipe->read_end.object);
    return err < 0 ? err : (long)n;
}

long pipe_write(struct kobject *object, const void *buffer, size_t size, bool user)
{
    struct pipe_end *end = end_of(object);
    if (!end->write)
        return -EBADF;
    struct pipe *pipe = end->pipe;
    if (size == 0)
        return 0;
    size_t done = 0;
    long error = 0;
    uint64_t flags = spin_lock_irqsave(&pipe->lock);
    while (done < size) {
        if (!pipe->reader_open) {
            error = -EPIPE;
            break;
        }
        size_t remaining = size - done;
        size_t room = PIPE_BUFFER_SIZE - pipe->count;
        /* Small writes go in whole (atomic); large ones in what fits. */
        size_t need = remaining <= PIPE_ATOMIC_MAX ? remaining : 1;
        if (pipe->writing || room < need) {
            if (end->flags & PIPE_NONBLOCK) {
                error = -EAGAIN;
                break;
            }
            int waited = wait_queue_wait_interruptible(&pipe->writers, &pipe->lock, WAIT_FOREVER);
            if (waited < 0) {
                error = waited;         /* -EINTR */
                break;
            }
            continue;
        }
        pipe->writing = true;
        size_t n = remaining < room ? remaining : room;
        size_t at = (pipe->head + pipe->count) % PIPE_BUFFER_SIZE;
        spin_unlock_irqrestore(&pipe->lock, flags);

        int err = ring_copy(pipe, at, (uint8_t *)buffer + done, n, true, user);

        flags = spin_lock_irqsave(&pipe->lock);
        pipe->writing = false;
        if (err == 0) {
            pipe->count += n;
            done += n;
        }
        wait_queue_wake_all(&pipe->readers);
        wait_queue_wake_all(&pipe->writers);    /* the next writer's turn */
        if (err < 0) {
            error = -EFAULT;
            break;
        }
        /* Readers may run now: announce each piece, not only the end. */
        spin_unlock_irqrestore(&pipe->lock, flags);
        poll_notify(&pipe->read_end.object);
        flags = spin_lock_irqsave(&pipe->lock);
    }
    spin_unlock_irqrestore(&pipe->lock, flags);
    poll_notify(&pipe->read_end.object);
    poll_notify(&pipe->write_end.object);
    if (done > 0)
        return (long)done;              /* what was written counts (next time: -EPIPE) */
    if (error == -EPIPE && thread_current()->process != NULL)
        signal_send_current_thread(SIGPIPE);
    return error;
}

/* ------------------------------------------------------ system calls -- */

/* The pipe end behind `handle` (new reference), or -EBADF if it is none. */
static int get_end(uint64_t handle, uint32_t *rights, struct kobject **out)
{
    return handle_get(&process_current()->handles, handle_from_user(handle), KOBJECT_PIPE, 0,
                      out, rights);
}

bool pipe_handle_io(uint64_t handle, uint64_t buffer, size_t size, bool write, int64_t *result)
{
    struct kobject *object;
    uint32_t rights;
    if (get_end(handle, &rights, &object) < 0)
        return false;                   /* not a pipe end: the file code's */
    if (pipe_is_write_end(object) != write)
        *result = -EBADF;               /* reading the write end, or v.v.  */
    else if (!(rights & (write ? RIGHT_WRITE : RIGHT_READ)))
        *result = -EPERM;
    else if (size > 0 && !user_range_ok(buffer, size))
        *result = -EFAULT;
    else if (write)
        *result = pipe_write(object, (const void *)buffer, size, true);
    else
        *result = pipe_read(object, (void *)buffer, size, true, WAIT_FOREVER);
    kobject_put(object);
    return true;
}

bool pipe_console_read(uint64_t buffer, size_t size, uint64_t deadline, int64_t *result)
{
    struct kobject *object;
    uint32_t rights;
    if (get_end(0, &rights, &object) < 0)
        return false;
    if (pipe_is_write_end(object))
        *result = -EBADF;
    else if (!(rights & RIGHT_READ))
        *result = -EPERM;
    else if (size > 0 && !user_range_ok(buffer, size))
        *result = -EFAULT;
    else {
        long n = pipe_read(object, (void *)buffer, size, true, deadline);
        *result = n == -ETIMEDOUT ? 0 : n;
    }
    kobject_put(object);
    return true;
}

static int64_t pipe_create_call(uint64_t ends_user, uint64_t flags)
{
    if (flags & ~(uint64_t)PIPE_FLAGS)
        return -EINVAL;
    if (!user_range_ok(ends_user, 2 * sizeof(int32_t)))
        return -EFAULT;
    struct kobject *read_end, *write_end;
    int err = pipe_create((uint32_t)flags, &read_end, &write_end);
    if (err < 0)
        return err;
    struct handle_table *handles = &process_current()->handles;
    int32_t ends[2] = { -1, -1 };
    ends[0] = handle_install(handles, read_end, RIGHT_READ | RIGHT_TRANSFER);
    if (ends[0] >= 0)
        ends[1] = handle_install(handles, write_end, RIGHT_WRITE | RIGHT_TRANSFER);
    /* Our references are kept until the undos below are past: the
     * handles hold their own. */
    int64_t result = 0;
    if (ends[1] < 0) {
        if (ends[0] >= 0)
            handle_close_if(handles, ends[0], read_end);
        result = ends[0] < 0 ? ends[0] : ends[1];   /* -EMFILE */
    } else if (copy_to_user((void *)ends_user, ends, sizeof ends) < 0) {
        /* The range was checked, but the memory may have gone meanwhile
         * (another thread unmapped it): undo, so nothing leaks. */
        handle_close_if(handles, ends[0], read_end);
        handle_close_if(handles, ends[1], write_end);
        result = -EFAULT;
    }
    kobject_put(read_end);
    kobject_put(write_end);
    return result;
}

static int64_t pipe_flags_call(uint64_t handle, uint64_t flags, bool set)
{
    if (set && (flags & ~(uint64_t)PIPE_FLAGS))
        return -EINVAL;
    struct kobject *object;
    uint32_t rights;
    int err = get_end(handle, &rights, &object);
    if (err < 0)
        return err;
    struct pipe_end *end = end_of(object);
    uint64_t lock_flags = spin_lock_irqsave(&end->pipe->lock);
    int64_t result = end->flags;
    if (set) {
        end->flags = (uint32_t)flags;
        result = 0;
    }
    spin_unlock_irqrestore(&end->pipe->lock, lock_flags);
    kobject_put(object);
    return result;
}

static int64_t pipe_available_call(uint64_t handle)
{
    struct kobject *object;
    uint32_t rights;
    int err = get_end(handle, &rights, &object);
    if (err < 0)
        return err;
    struct pipe *pipe = end_of(object)->pipe;
    uint64_t flags = spin_lock_irqsave(&pipe->lock);
    int64_t count = (int64_t)pipe->count;
    spin_unlock_irqrestore(&pipe->lock, flags);
    kobject_put(object);
    return count;
}

/*
 * PIPE_SPAWN's standard handles (and PROCESS_SPAWN's): check each - a
 * pipe end or a file, with the right that use needs.
 */
int pipe_spawn_std_get(const int32_t request_std[3], struct spawn_std *out)
{
    struct process *me = process_current();
    struct spawn_std std;
    memset(&std, 0, sizeof std);
    /* Before any handle is taken (K990): install_std_handles compares. */
    std.agent = process_cred(me).agent;
    std.revocations = std.agent != 0 ? agent_revocations(std.agent) : 0;
    std.counted = true;
    int result = 0;
    for (int i = 0; i < 3 && result == 0; i++) {
        if (request_std[i] == PIPE_SPAWN_INHERIT)
            continue;
        uint32_t rights;
        int err = handle_get(&me->handles, request_std[i], KOBJECT_ANY, 0, &std.object[i],
                             &rights);
        if (err < 0) {
            result = err;
            break;
        }
        bool input = i == STD_INPUT;
        enum kobject_type type = std.object[i]->type;
        if (type != KOBJECT_PIPE && type != KOBJECT_FILE)
            result = -EBADF;
        else if (type == KOBJECT_PIPE && pipe_is_write_end(std.object[i]) == input)
            result = -EBADF;                /* input from a write end, or v.v. */
        else if (!(rights & (input ? RIGHT_READ : RIGHT_WRITE)))
            result = -EPERM;
        /* Only what may leave this process (process_std_inheritable):
         * transferable, or what it was itself given as this std handle. */
        else if (!process_std_inheritable(me, i, std.object[i], rights, &std.rights[i]))
            result = -EPERM;
    }
    /* With PIPE_SPAWN_INHERIT for some, those get what SYS_SPAWN would
     * give: the caller's own redirection of that handle, if any. */
    for (int i = 0; i < 3 && result == 0; i++) {
        if (std.object[i] != NULL || !(me->std_redirected & (1u << i)))
            continue;
        uint32_t had = 0;
        if (handle_get(&me->handles, i, KOBJECT_ANY, 0, &std.object[i], &had) < 0) {
            std.object[i] = NULL;
        } else if (!process_std_inheritable(me, i, std.object[i], had, &std.rights[i])) {
            kobject_put(std.object[i]);         /* something else in that slot now */
            std.object[i] = NULL;
        }
    }
    if (result < 0) {
        pipe_spawn_std_put(&std);
        return result;
    }
    *out = std;
    return 0;
}

void pipe_spawn_std_put(struct spawn_std *std)
{
    for (int i = 0; i < 3; i++) {
        if (std->object[i] != NULL)
            kobject_put(std->object[i]);
        std->object[i] = NULL;
    }
}

/* PIPE_SPAWN: the standard handles, then spawn as SYS_SPAWN does. */
static int64_t pipe_spawn_call(uint64_t request_user)
{
    struct pipe_spawn request;
    if (copy_from_user(&request, (const void *)request_user, sizeof request) < 0)
        return -EFAULT;
    if (request.flags != 0)
        return -EINVAL;
    struct spawn_std std;
    int64_t result = pipe_spawn_std_get(request.std, &std);
    if (result < 0)
        return result;
    result = spawn_from_user(request.program, request.argv, request.argc, &std);
    pipe_spawn_std_put(&std);
    return result;
}

int64_t sys_pipe(uint64_t op, uint64_t a, uint64_t b, uint64_t c, uint64_t d)
{
    (void)c; (void)d;
    switch (op) {
    case PIPE_CREATE:    return pipe_create_call(a, b);
    case PIPE_SET_FLAGS: return pipe_flags_call(a, b, true);
    case PIPE_GET_FLAGS: return pipe_flags_call(a, 0, false);
    case PIPE_AVAILABLE: return pipe_available_call(a);
    case PIPE_SPAWN:     return pipe_spawn_call(a);
    default:             return -EINVAL;
    }
}

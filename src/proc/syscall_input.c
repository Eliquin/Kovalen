/*
 * syscall_input.c - keyboard and mouse events for programs.
 *
 * A program that wants raw input - a game, and in Stage 8 the window
 * manager - opens it with SYS_INPUT_OPEN. The handle is a kernel object
 * wrapping an input client (input/input.h) that has GRABBED the input:
 * from then on every key press and release and every mouse movement goes
 * to this program alone, the console gets nothing.
 *
 * WHO MAY
 * Only the foreground program, the one the user is looking at: a program
 * running in the background must not be able to steal - or spy on - the
 * keyboard. And only one at a time (-EBUSY).
 *
 * GIVING IT BACK
 * The grab ends when the handle is closed, which also happens when the
 * program exits or crashes. If a program hangs while holding it, the user
 * presses Ctrl+Alt+Backspace; the program's reads then fail with -EPIPE.
 *
 * THE POINTER'S CONFIGURATION (SYS_INPUT_CONFIG)
 * Speed, left-handed buttons and scroll direction belong to the person at
 * the computer, like the volume: root and the logged-in account's
 * programs may change them (input_may_configure), anyone may read them.
 * The values are checked by the hub (input_config_valid).
 */
#include "proc/syscall_input.h"
#include "proc/process.h"
#include "proc/object.h"
#include "proc/uaccess.h"
#include "session/session.h"
#include "session/secure.h"
#include "abi/syscall.h"
#include "input/input.h"
#include "drivers/timer.h"
#include "sched/wait.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/errno.h"

/* Events moved per system call, through a buffer on the kernel stack. */
#define READ_CHUNK 16

struct input_handle {
    struct kobject      object;         /* first: see proc/object.h */
    struct input_client client;
    char                name[PROGRAM_NAME_MAX];
};

static void input_handle_destroy(struct kobject *object)
{
    struct input_handle *handle = (struct input_handle *)object;
    input_release(&handle->client);     /* in case it still holds it */
    kfree(handle);
}

/* The program closed its handle (or exited): give the input back now,
 * not only when the last reference goes - a thread blocked in a read
 * holds one, and must be woken up. */
static void input_handle_closed(struct kobject *object, uint32_t rights)
{
    (void)rights;
    input_release(&((struct input_handle *)object)->client);
}

static uint32_t input_handle_poll(struct kobject *object, uint32_t rights)
{
    (void)rights;
    return input_poll(&((struct input_handle *)object)->client);
}

/* input.c announces changes under the client, which it knows; not under
 * this wrapper, which it doesn't. */
static const void *input_handle_poll_key(struct kobject *object)
{
    return &((struct input_handle *)object)->client;
}

static const struct kobject_ops input_handle_ops = {
    .destroy = input_handle_destroy,
    .handle_closed = input_handle_closed,
    .poll = input_handle_poll,
    .poll_key = input_handle_poll_key,
};

INPUT_SYSCALL(sys_input_open)
{
    (void)a2; (void)a3; (void)a4; (void)a5;
    if ((a1 & ~(uint64_t)INPUT_OPEN_SECURE) != 0)
        return -EINVAL;
    bool on_top = (a1 & INPUT_OPEN_SECURE) != 0;
    struct process *self = process_current();
    /* The secure screen is not in the foreground (the desktop is, under
     * it): it is let in because the kernel started it as that. */
    if (on_top ? !session_is_secure_screen(process_pid(self)) : !process_in_foreground(self))
        return -EPERM;

    struct input_handle *handle = kzalloc(sizeof *handle);
    if (handle == NULL)
        return -ENOMEM;
    kobject_init(&handle->object, KOBJECT_INPUT, &input_handle_ops);
    strlcpy(handle->name, self->name, sizeof handle->name);
    input_client_init(&handle->client, handle->name);
    handle->client.owner_pid = process_pid(self);

    int err = on_top ? input_grab_secure(&handle->client) : input_grab(&handle->client);
    int result = err;
    if (err == 0) {
        result = handle_install(&self->handles, &handle->object, RIGHT_READ);
        if (result < 0)
            input_release(&handle->client);
    }
    kobject_put(&handle->object);       /* the handle has its own reference */
    return result;
}

INPUT_SYSCALL(sys_input_read)
{
    (void)a5;
    size_t max = (size_t)a3;
    if (max == 0)
        return 0;
    if (a3 > (1u << 20) || !user_range_ok(a2, max * sizeof(struct input_event)))
        return -EFAULT;
    if (max > READ_CHUNK)
        max = READ_CHUNK;

    struct kobject *object;
    int err = handle_get(&process_current()->handles, handle_from_user(a1), KOBJECT_INPUT,
                         RIGHT_READ, &object, NULL);
    if (err < 0)
        return err;
    struct input_handle *handle = (struct input_handle *)object;

    uint64_t deadline = a4 == 0 ? 0
                      : a4 == TIMEOUT_FOREVER ? WAIT_FOREVER
                      : timer_deadline_ms(a4);
    struct input_event events[READ_CHUNK];
    long count = input_read(&handle->client, events, max, deadline, true);
    if (count > 0 &&
        copy_to_user((void *)a2, events, (size_t)count * sizeof events[0]) < 0)
        count = -EFAULT;
    kobject_put(object);
    return count;
}

INPUT_SYSCALL(sys_input_state)
{
    (void)a2; (void)a3; (void)a4; (void)a5;
    struct input_state state;
    struct cred me = cred_current();
    input_get_state_for(&state, process_pid(process_current()), cred_is_root(&me));
    return copy_to_user((void *)a1, &state, sizeof state);
}

bool input_may_configure(const struct cred *who)
{
    if (cred_is_root(who))
        return true;
    struct cred session;
    if (!session_user(NULL, 0, &session))
        return true;                    /* nobody is logged in */
    return session.uid == who->uid;
}

INPUT_SYSCALL(sys_input_config)
{
    if (a3 != 0 || a4 != 0 || a5 != 0)
        return -EINVAL;
    struct input_config config;
    switch (a1) {
    case INPUT_CONFIG_GET:
        input_get_config(&config);
        return copy_to_user((void *)a2, &config, sizeof config) < 0 ? -EFAULT : 0;
    case INPUT_CONFIG_SET: {
        if (copy_from_user(&config, (const void *)a2, sizeof config) < 0)
            return -EFAULT;
        if (!input_config_valid(&config))
            return -EINVAL;
        struct cred me = process_cred(process_current());
        if (!input_may_configure(&me))
            return -EPERM;
        return input_set_config(&config);
    }
    case INPUT_CONFIG_SET_LAYOUT: {
        char name[INPUT_LAYOUT_NAME_MAX];
        long n = copy_string_from_user(name, (const char *)a2, sizeof name);
        if (n == -ENAMETOOLONG)
            return -EINVAL;
        if (n < 0)
            return n;
        struct cred me = process_cred(process_current());
        if (!input_may_configure(&me))
            return -EPERM;
        return input_set_layout(name);
    }
    default:
        return -EINVAL;
    }
}

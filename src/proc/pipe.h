/*
 * pipe.h - pipes inside the kernel (K2). abi/pipe.h is what programs see
 * and explains what a pipe is; this is how the kernel keeps one.
 *
 * THE OBJECT
 * One allocation holds the pipe and both of its ends. Each end is a
 * kernel object of its own (type KOBJECT_PIPE) with its own reference
 * count: handles, messages carrying it, a child's standard handles all
 * hold references to an END. When the last reference to the write end
 * goes, readers see the end of the stream; when the last reference to
 * the read end goes, writers get -EPIPE. The pipe is freed when both
 * ends are gone.
 *
 * THE BUFFER
 * A ring of PIPE_BUFFER_SIZE bytes: `head` is where the next read starts,
 * `count` how many bytes are in it. Bytes are copied between the ring and
 * the program WITHOUT holding the pipe's spinlock (a copy from or to a
 * program may fault, and with memory on demand even sleep). That is safe
 * because only one reader and one writer copy at a time (the `reading`
 * and `writing` turns): a reader copies only bytes already counted, a
 * writer only into room not counted yet, and each publishes its work by
 * changing head/count under the lock afterwards. A writer of at most
 * PIPE_ATOMIC_MAX bytes waits until all of it fits, then copies it in one
 * turn - which is what makes such writes atomic.
 *
 * Waiting (for data, room or a turn) is interruptible: a kill or a signal
 * ends it with -EINTR (or with the bytes already moved).
 */
#ifndef PROC_PIPE_H
#define PROC_PIPE_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "abi/pipe.h"

struct kobject;

/* Make a pipe: two new objects with one reference each (the caller's).
 * 0, -EINVAL (flags), -ENFILE (PIPE_MAX_TOTAL, or the caller's account
 * has PIPE_MAX_PER_USER), -ENOMEM. pipe_create_as counts the pipe
 * against `uid` (pipe_create: the current thread's, cred_current()). */
int  pipe_create(uint32_t flags, struct kobject **read_end, struct kobject **write_end);
int  pipe_create_as(uint32_t uid, uint32_t flags, struct kobject **read_end,
                    struct kobject **write_end);

/*
 * Read up to `size` bytes from read end `end` into `buffer` (a program's
 * address if `user`). Waits for data unless non-blocking, until tick
 * `deadline` (WAIT_FOREVER: no limit). Bytes read, 0 at the end of the
 * stream, -EAGAIN (non-blocking, nothing there), -ETIMEDOUT, -EINTR,
 * -EFAULT, -EBADF (the write end).
 */
long pipe_read(struct kobject *end, void *buffer, size_t size, bool user, uint64_t deadline);
/* Write to write end `end`: bytes written, -EPIPE (no reader; the calling
 * program's thread also gets SIGPIPE), -EAGAIN, -EINTR, -EFAULT, -EBADF. */
long pipe_write(struct kobject *end, const void *buffer, size_t size, bool user);

/* Is it a pipe end; is it the write end? */
bool pipe_is_end(const struct kobject *object);
bool pipe_is_write_end(const struct kobject *object);
/* Pipes that exist now (for leak tests). */
uint32_t pipe_count(void);

/*
 * SYS_FILE_READ / SYS_FILE_WRITE on a handle (proc/syscall_file.c): if
 * `handle` is a pipe end, do the transfer and return true with the
 * result in *result; false if it is not a pipe end (the file code then
 * handles it, or says -EBADF).
 */
bool pipe_handle_io(uint64_t handle, uint64_t buffer, size_t size, bool write, int64_t *result);
/* SYS_CONSOLE_READ of a program whose input is redirected to a pipe:
 * like SYS_FILE_READ on handle 0, with a deadline (0 = timed out or the
 * end of the stream). False if handle 0 is not a pipe end. */
bool pipe_console_read(uint64_t buffer, size_t size, uint64_t deadline, int64_t *result);

/* SYS_PIPE (abi/pipe.h). */
/* PIPE_SPAWN's standard handles (abi/pipe.h: a handle of the caller or
 * PIPE_SPAWN_INHERIT each), checked, as references in *out; drop them
 * with pipe_spawn_std_put. 0, -EBADF or -EPERM. PROCESS_SPAWN uses it. */
struct spawn_std;
int  pipe_spawn_std_get(const int32_t handles[3], struct spawn_std *out);
void pipe_spawn_std_put(struct spawn_std *std);

int64_t sys_pipe(uint64_t op, uint64_t a, uint64_t b, uint64_t c, uint64_t d);

#endif

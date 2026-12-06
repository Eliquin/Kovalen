/*
 * abi/pipe.h - pipes, as programs see them: the operations of SYS_PIPE
 * (75), and starting a program with chosen standard input, output and
 * error. Shared by the kernel (proc/pipe.c) and the user library.
 *
 * WHAT A PIPE IS
 * A one-way stream of bytes between programs: what one writes into the
 * WRITE END, another reads from the READ END, in order, through a buffer
 * of PIPE_BUFFER_SIZE bytes in the kernel. It is how a shell runs
 * `a | b`: a's output becomes b's input.
 *
 *   - Reading waits until there is something to read, then returns what
 *     is there (up to the size asked for). When every write end is
 *     closed and the buffer is empty, reading returns 0: end of file.
 *   - Writing waits while the buffer is full. A write of at most
 *     PIPE_ATOMIC_MAX bytes goes in whole, never mixed with another
 *     writer's bytes; a larger one may be split (and interleaved).
 *   - Writing when every read end is closed fails with -EPIPE, and the
 *     writing thread also gets SIGPIPE (abi/signal.h), which ends the
 *     program unless it ignores or handles it - so `producer | head`
 *     stops the producer once head has had enough.
 *   - In non-blocking mode (PIPE_NONBLOCK) nothing waits: a read with
 *     nothing to read and a write with no room give -EAGAIN (a large
 *     write takes what fits).
 *
 * A pipe end is a handle (kernel object type 9). Each end is read and
 * written with the ordinary file calls, SYS_FILE_READ and SYS_FILE_WRITE
 * (abi/syscall.h), closed with SYS_HANDLE_CLOSE, may be sent in a message
 * (RIGHT_TRANSFER), and watched with SYS_HANDLE_WAIT:
 *
 *   read end    READABLE  = data to read, or the end of the stream
 *               HUNG_UP   = every write end is closed (read the rest)
 *   write end   WRITABLE  = room for PIPE_ATOMIC_MAX bytes, or nobody
 *                           reads (a write will not wait - it fails)
 *               HUNG_UP   = every read end is closed
 *
 * STANDARD INPUT, OUTPUT AND ERROR
 * A program writes its text with SYS_CONSOLE_WRITE (printf) and reads
 * keys with SYS_CONSOLE_READ. PIPE_SPAWN starts a program with any of
 * these three REDIRECTED to a handle of the caller: the handle is given
 * to the child as its handle 0 (input), 1 (output) or 2 (errors - for
 * now only a program's own explicit writes to handle 2 go there; printf
 * is output). Then the child's console calls use that handle instead:
 * console_write writes into handle 1, console_read reads handle 0 (0 =
 * end of file). Handles that may be redirected: pipe ends and open files
 * (with the right they need: reading for input, writing for output).
 * A redirected program passes its redirections on to the programs it
 * starts with SYS_SPAWN, as a Unix program passes on its file descriptors
 * 0-2, so `sh -c "a; b" | c` sends both a's and b's output to c.
 *
 * OPERATIONS (SYS_PIPE, a1 = op)
 *   PIPE_CREATE (int32_t ends[2], flags) -> 0
 *       Make a pipe: ends[0] = the read end (RIGHT_READ | RIGHT_TRANSFER),
 *       ends[1] = the write end (RIGHT_WRITE | RIGHT_TRANSFER). flags:
 *       PIPE_NONBLOCK for both ends. -EFAULT (ends not writable; nothing
 *       made), -EINVAL (unknown flags), -EMFILE (no two free handles),
 *       -ENFILE (PIPE_MAX_TOTAL pipes exist, or this account already made
 *       PIPE_MAX_PER_USER that are still open), -ENOMEM.
 *   PIPE_SET_FLAGS (handle, flags) -> 0
 *       Set the flags of that end (shared by every holder of it).
 *   PIPE_GET_FLAGS (handle) -> flags
 *   PIPE_AVAILABLE (handle) -> bytes waiting in the pipe now (either end)
 *   PIPE_SPAWN (const struct pipe_spawn *request) -> child pid
 *       SYS_SPAWN with standard handles (above). Errors as SYS_SPAWN, and
 *       -EBADF / -EPERM for a standard handle that isn't a handle, isn't
 *       a pipe end or a file, or lacks the right it needs.
 *   Errors of all: -EINVAL (unknown op), -EBADF (not a pipe end).
 */
#ifndef ABI_PIPE_H
#define ABI_PIPE_H

#include <stdint.h>

#define PIPE_BUFFER_SIZE  (64u * 1024)  /* bytes a pipe holds                 */
#define PIPE_ATOMIC_MAX   4096u         /* writes up to this size go in whole */
#define PIPE_MAX_TOTAL    256           /* pipes in the whole system          */
#define PIPE_MAX_PER_USER 64            /* made by one account (root: no own
                                           limit, only the total)             */

/* SYS_PIPE operations. */
#define PIPE_CREATE       0u
#define PIPE_SET_FLAGS    1u
#define PIPE_GET_FLAGS    2u
#define PIPE_AVAILABLE    3u
#define PIPE_SPAWN        4u

/* Flags. */
#define PIPE_NONBLOCK     (1u << 0)
#define PIPE_FLAGS        PIPE_NONBLOCK

/* Standard handles: indexes into pipe_spawn.std. */
#define STD_INPUT         0
#define STD_OUTPUT        1
#define STD_ERROR         2
#define PIPE_SPAWN_INHERIT (-1)         /* std[i]: what SYS_SPAWN would do    */

struct pipe_spawn {
    uint64_t program;       /* const char *: as SYS_SPAWN                    */
    uint64_t argv;          /* const char *const *                           */
    uint64_t argc;
    int32_t  std[3];        /* a handle of the caller, or PIPE_SPAWN_INHERIT */
    uint32_t flags;         /* 0                                             */
};
_Static_assert(sizeof(struct pipe_spawn) == 40, "struct pipe_spawn is ABI");

#endif

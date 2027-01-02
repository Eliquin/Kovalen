/*
 * abi/syscall.h - the system call interface: how programs ask the kernel
 * for things. Shared by the kernel and the user C library.
 *
 * HOW A SYSTEM CALL WORKS
 * A user program runs in ring 3 and can't touch hardware or kernel memory.
 * To get anything done (print, sleep, allocate memory, start a program) it
 * executes the `syscall` instruction. The CPU then jumps - in ring 0 - to
 * the ONE entry point the kernel registered (user_entry.asm). The kernel looks
 * at the call number, does the work (after checking EVERY argument: the
 * program may be buggy or malicious), and returns to the program.
 *
 * REGISTERS (the same convention as Linux)
 *   rax                       the call number (enum below)
 *   rdi, rsi, rdx, r10, r8    arguments 1-5 (r10 instead of rcx, because
 *                             the CPU overwrites rcx during `syscall`)
 *   rax on return             the result; negative = -error (abi/errno.h)
 *   rcx, r11                  destroyed; every other register is kept
 *
 * HANDLES
 * Kernel objects (shared memory, message ports) are referred to by small
 * numbers, "handles", private to each process - like file descriptors.
 * Each handle carries RIGHTS: what its holder may do with the object. A
 * handle can be sent to another process inside a message, optionally with
 * fewer rights (e.g. give the window manager READ access to your window's
 * pixels, but not WRITE).
 */
#ifndef ABI_SYSCALL_H
#define ABI_SYSCALL_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "abi/clipboard.h"
#include "abi/audio.h"
#include "abi/camera.h"

enum syscall_number {
    SYS_EXIT          = 0,  /* (int code)                                  never returns */
    SYS_CONSOLE_WRITE = 1,  /* (const char *text, size_t length[, CONSOLE_WRITE_SCREEN_ONLY]) -> bytes written */
    SYS_CONSOLE_READ  = 2,  /* (char *buffer, size_t capacity[, CONSOLE_READ_TIMEOUT, ms]) -> bytes read (waits for >= 1; 0 = timed out) */
    SYS_SLEEP         = 3,  /* (uint64_t milliseconds)                     -> 0 */
    SYS_UPTIME        = 4,  /* ()                                          -> milliseconds since boot */
    SYS_TIME          = 5,  /* (int64_t *unix_seconds)                     -> 0 */
    SYS_GETPID        = 6,  /* ()                                          -> process id */
    SYS_SPAWN         = 7,  /* (const char *program, const char *const *argv, size_t argc) -> child pid */
    SYS_WAIT          = 8,  /* (int64_t pid, int *exit_code, unsigned flags) -> pid (waits for the child to exit; pid -1: any child, -ECHILD if there is none; WAIT_NO_HANG: -EAGAIN if it hasn't) */
    SYS_KILL          = 9,  /* (int64_t pid)                               -> 0 (own children only; SIGKILL at once; SYS_PROCESS_END ends others) */
    SYS_YIELD         = 10, /* ()                                          -> 0 */
    SYS_MEMORY_MAP    = 11, /* (size_t bytes)                              -> address of new zeroed read/write memory */
    SYS_MEMORY_UNMAP  = 12, /* (void *address)                             -> 0 (a whole mapping, anonymous or shared) */
    SYS_HANDLE_CLOSE  = 13, /* (int handle)                                -> 0 */
    SYS_SHM_CREATE    = 14, /* (size_t bytes)                              -> handle (READ|WRITE|TRANSFER) */
    SYS_SHM_MAP       = 15, /* (int handle, unsigned map_flags)            -> address */
    SYS_PORT_CREATE   = 16, /* ()                                          -> handle (SEND|RECEIVE|TRANSFER) */
    SYS_PORT_PUBLISH  = 17, /* (int handle, const char *name)              -> 0 (needs RECEIVE) */
    SYS_PORT_LOOKUP   = 18, /* (const char *name)                          -> handle (SEND|TRANSFER) */
    SYS_PORT_SEND     = 19, /* (int port, const void *data, size_t size, int attach, unsigned attach_rights) -> 0 */
    SYS_PORT_RECEIVE  = 20, /* (int port, void *buffer, size_t capacity, struct port_message_info *info, uint64_t timeout_ms) -> size */
    /* Files and directories (abi/file.h). Paths may be relative to the
     * process's working directory. File handles have RIGHT_READ and/or
     * RIGHT_WRITE as opened, and RIGHT_TRANSFER. */
    SYS_FILE_OPEN     = 21, /* (const char *path, unsigned flags)          -> handle */
    SYS_FILE_READ     = 22, /* (int handle, void *buffer, size_t size)     -> bytes read (0 = end) */
    SYS_FILE_WRITE    = 23, /* (int handle, const void *data, size_t size) -> bytes written */
    SYS_FILE_SEEK     = 24, /* (int handle, int64_t offset, int whence)    -> new position */
    SYS_FILE_TRUNCATE = 25, /* (int handle, uint64_t size)                 -> 0 */
    SYS_FILE_FSTAT    = 26, /* (int handle, struct file_info *out)         -> 0 */
    SYS_DIR_READ      = 27, /* (int handle, struct file_entry *out)        -> 1, or 0 at the end */
    SYS_FILE_STAT     = 28, /* (const char *path, struct file_info *out)   -> 0 */
    SYS_DIR_CREATE    = 29, /* (const char *path, unsigned flags)          -> 0
                             * flags: 0, or FILE_PRIVATE: made 0700 from the
                             * first moment (K1459) */
    SYS_FILE_DELETE   = 30, /* (const char *path)                          -> 0 (files) */
    SYS_DIR_DELETE    = 31, /* (const char *path)                          -> 0 (empty directories) */
    SYS_RENAME        = 32, /* (const char *from, const char *to)          -> 0 (same filesystem) */
    SYS_FS_SYNC       = 33, /* (path or 0) -> 0 / -errno. 0: write all cached data to every disk.
                             * A path: only the filesystem it is on, -EIO when its data did not
                             * all reach the disk (fs_sync_path; K889: was not said here) */
    SYS_FS_INFO       = 34, /* (const char *path, struct fs_info *out)     -> 0 */
    SYS_CHDIR         = 35, /* (const char *path)                          -> 0 */
    SYS_GETCWD        = 36, /* (char *buffer, size_t capacity)             -> length */
    /* Keyboard and mouse (abi/input.h). Only the foreground program may
     * open the input; it then gets ALL events (the console gets none)
     * until it closes the handle or exits - or the user presses
     * Ctrl+Alt+Backspace, after which reads fail with -EPIPE. */
    /* INPUT_OPEN: -EBUSY if taken; -EPERM if not the foreground program,
     * or barred: the person took the input back from it (or a program it
     * descends from) with Ctrl+Alt+Backspace, until they hand the
     * foreground over (INPUT_CONFIG_GET_OWNER's barred_pid says which;
     * INPUT_CONFIG_EXPLAIN says which rule refused, in words). */
    SYS_INPUT_OPEN    = 37, /* (unsigned flags = 0)                        -> handle (READ); -EBUSY if taken */
    SYS_INPUT_READ    = 38, /* (int handle, struct input_event *out, size_t max, uint64_t timeout_ms) -> count (0 = timeout);
                             * max 0 -> 0 at once; -EFAULT when max is over 1048576 or `out`
                             * cannot hold max events (checked before the handle) */
    SYS_INPUT_STATE   = 39, /* (struct input_state *out)                   -> 0 */
    /* The screen, for graphical programs (abi/display.h). Only the
     * foreground program may open it, one at a time; the console steps
     * aside until the handle is closed - or the user presses
     * Ctrl+Alt+Backspace, after which presents fail with -EPIPE. */
    SYS_DISPLAY_OPEN    = 40, /* (unsigned flags = 0, struct display_info *out) -> handle (WRITE); -EBUSY if taken */
    SYS_DISPLAY_INFO    = 41, /* (struct display_info *out)                -> 0; -ENODEV without a screen */
    SYS_DISPLAY_PRESENT = 42, /* (int handle, const struct display_frame *frame, const struct display_rect *rects, size_t count) -> 0 (count 0 = all) */
    /* Wait for the FIRST of several things: a message on a port, an input
     * event, the other end of a port going away... (struct handle_wait
     * below). A server like the desktop uses it to listen to the keyboard
     * and to all its programs at once. */
    SYS_HANDLE_WAIT     = 43, /* (struct handle_wait *items, size_t count, uint64_t timeout_ms,
                               *  struct handle_wait_signals *signals or 0) -> ready items (0 = timeout) */
    /* Switch the computer off or restart it, after stopping every program
     * and writing all data to the disks. Only the foreground program. */
    SYS_POWER           = 44, /* (unsigned action = POWER_*)               -> 0 (then everything stops) */
    /* How the machine is doing: memory, uptime, programs, log problems
     * (struct system_info below) - for the desktop's About box. */
    SYS_SYSTEM_INFO     = 45, /* (struct system_info *out)                 -> 0 */
    /* For a task manager (struct process_entry, struct cpu_stats below).
     * Anyone may look; ending a program that is not your own child needs
     * the foreground (the rules are at SYS_PROCESS_END's handler in
     * proc/syscall.c and at process_end() in proc/process.h). */
    SYS_PROCESS_LIST    = 46, /* (struct process_entry *out, size_t max)   -> entries written (<= PROCESS_LIST_MAX) */
    SYS_CPU_STATS       = 47, /* (struct cpu_stats *out, size_t max)       -> CPUs written */
    SYS_PROCESS_END     = 48, /* (int64_t pid)                             -> 0 (any program but yourself; a polite stop: SIGTERM, a kill 5 s later; see process_end) */

    /* Permissions (abi/file.h explains them; proc/cred.h the accounts).
     * chmod: the owner or root; chown: root only. */
    SYS_CHMOD           = 49, /* (const char *path, uint32_t mode)         -> 0 (-EPERM: not the owner) */
    SYS_CHOWN           = 50, /* (const char *path, uint32_t uid, uint32_t gid) -> 0 (-EPERM: not root) */
    SYS_IDENTITY        = 51, /* (struct account_entry *out)               -> 0 (who this program runs as) */
    SYS_ACCOUNT_LIST    = 52, /* (struct account_entry *out, size_t max)   -> entries written */
    /* The system clipboard (abi/clipboard.h, proc/clipboard.h). */
    SYS_CLIPBOARD_SET   = 53, /* (const struct clipboard_item *items, size_t count,
                               *  uint32_t flags)                         -> sequence */
    SYS_CLIPBOARD_GET   = 54, /* (uint32_t format, void *buffer, size_t capacity,
                               *  uint64_t *sequence)                     -> full size */
    SYS_CLIPBOARD_INFO  = 55, /* (struct clipboard_info *out)              -> 0 */
    SYS_CLIPBOARD_CLEAR = 56, /* (uint64_t expected_sequence; 0 = any)     -> 0 / -EAGAIN */
    /* Terminals (proc/terminal.h): a shell for a terminal window. OPEN
     * starts /bin/kosh as the caller's child (audit 13: every rule on the
     * caller is on the shell and its programs), running as the caller, in
     * folder `cwd` (NULL or "": the caller's working directory; one the
     * caller can't enter: the caller's, else "/"); the handle (READ|WRITE) is readable for
     * SYS_HANDLE_WAIT when there is output, hung up when the shell has
     * ended. READ takes output without waiting (0: none now; -EPIPE: the
     * shell ended and everything was read). WRITE gives the shell and its
     * programs input: TERMINAL_INPUT_KEYS (struct input_event[]: keys,
     * translated as the console does, by the terminal's mode
     * (SYS_CONSOLE_MODE): Ctrl+C stops the running program, or is byte 3
     * without CONSOLE_SIGNALS) or TERMINAL_INPUT_TEXT (UTF-8, e.g.
     * pasted; '\n' is '\r' under CONSOLE_ENTER_CR). Returns how much was
     * taken (events or bytes; less when the input is full). Closing the
     * handle ends the session and stops its programs. -EAGAIN: 16
     * terminals are open, or 8 of this account's (root: none of its own;
     * the others leave root one; K153, proc/account_limits.h), or the
     * account's programs are at their limit. -EPERM: an agent (never a
     * terminal), or a program under the root dialog's rules (no shell).
     * The shell is never the caller's to wait for: the kernel collects it. */
    SYS_TERMINAL_OPEN   = 57, /* (const char *cwd)                         -> handle */
    SYS_TERMINAL_READ   = 58, /* (int handle, char *buffer, size_t capacity) -> bytes (0 = none now) */
    SYS_TERMINAL_WRITE  = 59, /* (int handle, const void *data, size_t size, unsigned kind) -> taken */
    /* Logging in (session/session.h). LOGIN_INFO: anyone (fills `info`).
     * LOGIN_TRY: only the login screen the session started; 0 = right
     * (the program should exit now: the session takes over), -EACCES =
     * wrong name or password (after a delay), -EPERM = not the login
     * screen. LOGIN_LOGOUT: end the session of whoever is logged in -
     * root, the secure screen, or the person's own program while it is
     * in the foreground (G8d: not from a window in the background). LOGIN_UNLOCK: is `password` the logged-in
     * user's? Only the kernel's secure screen may ask (docs/SERVICES.md
     * section 14); a right one unlocks the session: 0 = yes, -EACCES =
     * no, -EPERM = not the secure screen, -ENOENT = nobody logged in.
     * Wrong passwords (S10): after one, that account waits 1, 2, 4, 8,
     * 16, then 30 seconds before the next try is even looked at; a try
     * during the wait gets -EAGAIN at once (LOGIN_WAIT says how long).
     * LOGIN_TRY answers LOGIN_CHANGE_REQUIRED (1) for root with its
     * built-in password: no login until LOGIN_CHANGE(name, old, new) has
     * set a new one (the rule of src/lib/password_rule.h: at least 8
     * characters, not a most common one; not the built-in one; K1435);
     * LOGIN_CHANGE logs in like a right LOGIN_TRY. LOGIN_WAIT(name):
     * milliseconds left to wait for that name (login screen and desktop
     * only). */
    SYS_LOGIN           = 60, /* (uint32_t op, const char *name, const char *password,
                               *  struct login_info *info)                -> 0 */
    /* Sound (abi/audio.h): info, volume, mute, play. -ENODEV: no sound
     * device. The volume: root and the logged-in person's programs. */
    SYS_AUDIO           = 61, /* (uint32_t op, uint64_t a, uint64_t b, uint64_t c, uint64_t d) -> see abi/audio.h */
    /* Networking (abi/net.h): adapters, link, addresses, ping. [net] */
    SYS_NET             = 62, /* (uint32_t op = NET_*, a, b, c, d)       -> see abi/net.h */
    /* Drives (abi/volume.h): list them, eject one, mount it again. */
    SYS_VOLUME          = 63, /* (uint32_t op, uint64_t a, uint64_t b)    -> see abi/volume.h */
    /* Disks (abi/disk.h): describe them (anyone); partition and format
     * them in the background (root only). */
    SYS_DISK            = 64, /* (uint32_t op, uint64_t a, uint64_t b)    -> see abi/disk.h */
    /* The pointer's speed, left-handed buttons, scroll direction
     * (abi/input.h): anyone reads, root and the logged-in person set. */
    SYS_INPUT_CONFIG    = 65, /* (uint32_t op = INPUT_CONFIG_*, struct input_config *) -> 0 */
    /* For a task manager (abi/stats.h): where the memory is, scheduler
     * counters, one program in detail. Anyone may look. */
    SYS_STATS           = 66, /* (uint32_t op, uint64_t a, uint64_t b)    -> see abi/stats.h */
    /* Sockets (abi/socket.h): TCP and UDP over IPv4, as handles. (67-69
     * are taken by other work; the numbers are what programs rely on.) */
    SYS_SOCKET          = 70, /* (uint32_t op = SOCKET_*, a, b, c, d)    -> see abi/socket.h */
    /* More threads in one program, and the futexes their locks sleep on
     * (abi/thread.h). */
    SYS_THREAD          = 71, /* (uint32_t op = THREAD_*, a, b, c, d)    -> see abi/thread.h */
    SYS_FUTEX           = 72, /* (uint32_t op = FUTEX_*, uint32_t *address, a, b, c) -> see abi/thread.h */
    /* Execution control, the security log and the protected security
     * service (abi/security.h, src/security/). */
    SYS_SECURITY        = 73, /* (uint32_t op = SECURITY_* or AGENT_*, a, b, c, d) -> abi/security.h, abi/agent.h */
    /* Priorities, suspend and resume (abi/thread.h): owner or root;
     * only root raises a program above normal. */
    SYS_SCHED           = 74, /* (uint32_t op = SCHED_*, int64_t pid, a)  -> see abi/thread.h */
    /* Pipes (abi/pipe.h): a pair of handles, read and write ends, read and
     * written with SYS_FILE_READ / SYS_FILE_WRITE; starting a program with
     * chosen standard input and output. */
    SYS_PIPE            = 75, /* (uint32_t op = PIPE_*, a, b)            -> see abi/pipe.h */
    /* Signals (abi/signal.h): handlers, masks, sending, polite stops. */
    SYS_SIGNAL          = 76, /* (uint32_t op = SIGNAL_*, a, b, c)       -> see abi/signal.h */
    /* Clocks in nanoseconds, CPU-time clocks, precise sleeps (abi/clock.h). */
    SYS_CLOCK           = 77, /* (uint32_t op = CLOCK_OP_*, a, b, c, d)  -> see abi/clock.h */
    /* File mappings, protection, sync and advice on memory (abi/memory.h). */
    SYS_MEMORY          = 78, /* (uint32_t op = MEMORY_*, a, b, c)       -> see abi/memory.h */
    /* Hardware inventory and sensors, read-only, for the System Monitor
     * (abi/hwinfo.h). Anyone reads; serials and the kernel log: root. */
    SYS_HWINFO          = 81, /* (uint32_t op = HWINFO_*, void *out, size_t size, uint64_t index) -> see abi/hwinfo.h */
    /* Process handles, service groups, spawning for services; and the
     * calls only process 1 (initk) may make (abi/process.h,
     * docs/SERVICES.md). */
    SYS_PROCESS         = 82, /* (uint32_t op = PROCESS_*, a, b, c)      -> see abi/process.h */
    SYS_INIT            = 83, /* (uint32_t op = INIT_*, a, b, c)         -> see abi/process.h */
    /* What the session manager (sessionk) asks the kernel (abi/session.h). */
    SYS_SESSION         = 84, /* (uint32_t op = SESSION_*, a, b)         -> see abi/session.h */
    /* Symbolic and hard links (abi/file.h, LINKS). */
    SYS_LINK            = 85, /* (uint32_t op = LINK_*, a, b, c)         -> see below */
    /* Advisory file locks, held by an open file (abi/file.h, FILE LOCKS). */
    SYS_LOCK            = 86, /* (uint32_t op = FILE_LOCK_*, handle, struct file_lock *, timeout_ms) */
    /* Any program's lines in the kernel log, tagged and rate-limited by
     * the kernel; the last ones with who wrote them, for initk (abi/log.h). */
    SYS_LOG             = 87, /* (uint32_t op = LOG_*, a, b, c)          -> see abi/log.h */
    /* The person at the computer answers the kernel's power policy: the
     * lid's setting, the power button's question (POWER_POLICY_* below;
     * the state is read with SYS_HWINFO's HWINFO_POWER). */
    SYS_POWER_POLICY    = 88, /* (uint32_t op = POWER_POLICY_*, a)       -> 0 */
    /* What the program's console is: its size in characters and how it
     * reads (struct console_info below) - a C library's isatty, TIOCGWINSZ
     * and termios. */
    SYS_CONSOLE_INFO    = 89, /* (struct console_info *out)               -> 0 */
    /* How the program's console reads keys: line by line or byte by byte,
     * with or without echo, Ctrl+C as an interrupt or as a byte (struct
     * console_mode and CONSOLE_MODE_* below; proc/console_mode.h). */
    SYS_CONSOLE_MODE    = 90, /* (uint32_t op = CONSOLE_MODE_*, struct console_mode *, int handle) -> 0 */
    /* fsync: what is cached of one open file or folder - its data, its
     * size and what describes it on the volume - written to the disk
     * before it returns (fs/vfs.h, vfs_file_sync), without the whole
     * volume's sync (SYS_FS_SYNC). Any handle to the file (read or write
     * open); a pipe or another kind of handle: -EBADF. -EIO when it did
     * not all reach the disk. A read-only volume: 0. */
    SYS_FILE_SYNC       = 91, /* (int handle)                             -> 0 */
    /* The FILE `from` takes the place of the FILE `to` in one step that a
     * power cut cannot leave half done: afterwards `to` names the whole
     * old file or the whole new one, never nothing (fs/vfs.h, vfs_replace;
     * docs/SAFE_SAVING.md). Returns once the new name is on the disk.
     * `to` not there: a rename. A link as `to` is followed. Folders:
     * -EISDIR; another volume: -EXDEV; either file open where the file
     * system refuses that (FAT, exFAT): -EBUSY; a read-only `to` on FAT or
     * exFAT: -EACCES. What a saver calls after file_sync of the new file
     * (file_save_atomic in the C library does it all). */
    SYS_FILE_REPLACE    = 92, /* (const char *from, const char *to, uint32_t flags,
                               *  const struct file_replace_expect *expect) -> 0
                               * flags (K2, docs/TRANSFERS.md section 11), 0 for
                               * the plain call above (programs built before
                               * pass 0):
                               *   FILE_REPLACE_NOFOLLOW  a link as `to` is not
                               *     followed: -ELOOP, nothing changes;
                               *   FILE_REPLACE_EXPECT    `to` must still be the
                               *     file *expect describes (size, modified),
                               *     checked under the volume's lock with the
                               *     replace: else -ESTALE (also when `to` has
                               *     gone), nothing changes.
                               * Other bits, or `expect` without EXPECT (or
                               * EXPECT without it): -EINVAL. */
    /* pread / pwrite: a file read or written at `offset`, its position
     * untouched, so two threads sharing a handle don't disturb each other
     * (fs/vfs.h, vfs_pread / vfs_pwrite). A file opened with FILE_APPEND
     * is still written at its end, as Linux does. Files only: a pipe or a
     * socket's handle is -EBADF. Offsets over INT64_MAX: -EINVAL. */
    SYS_FILE_PREAD      = 93, /* (int handle, void *buffer, size_t size, uint64_t offset) -> bytes read */
    SYS_FILE_PWRITE     = 94, /* (int handle, const void *data, size_t size, uint64_t offset) -> bytes written */
    /* Accounts, made and changed by root (G8d stage 4: the kernel shell's
     * `users` and `passwd NAME`; struct account_request below). */
    SYS_ACCOUNT         = 95, /* (uint32_t op = ACCOUNT_*, const struct account_request *,
                               *  void *out, size_t out_size)            -> see ACCOUNT_* */
    /* A file's times: read all four, set the access and modification
     * times (K236; abi/file.h, FILE TIMES, has the rules). */
    SYS_FILE_TIMES      = 96, /* (uint32_t op = FILE_TIMES_*, uint64_t a, uint64_t b,
                               *  uint32_t flags)                         -> 0 */
    /* The camera: who may use it, its pictures in shared memory, the
     * switch, the indicator's list (abi/camera.h). */
    SYS_CAMERA          = 97, /* (uint32_t op, uint64_t a, uint64_t b, uint64_t c) -> see abi/camera.h
                               * (the 5th register must be 0: -EINVAL) */
    /* SYS_PORT_RECEIVE, and also WHO sent it: the account and the agent
     * the sender ran as when it sent (struct port_message_who). A service
     * decides by these, never by a pid, which can be reused (K1,
     * docs/TRANSFERS.md section 11). */
    SYS_PORT_RECEIVE_WHO = 98, /* (int port, void *buffer, size_t capacity,
                                *  struct port_message_who *info, uint64_t timeout_ms) -> size */
    /* Confined lookups (K3, abi/file.h "BENEATH"): `path` below the open
     * folder `base` and never out of it - no absolute path, no ".." above
     * it, no link leading out, no mount crossed (-EXDEV); the folder
     * renamed since it was opened: -ESTALE. The usual permission checks
     * and an agent's grants apply. */
    SYS_FILE_BENEATH    = 99, /* (uint32_t op = FILE_BENEATH_*, int base, const char *path,
                               *  uint64_t a, uint64_t b)                 -> see abi/file.h */
    /* The clipboard's history (Settings > Clipboard; abi/clipboard.h "THE
     * HISTORY"): the person's own only, never an agent's. */
    SYS_CLIPBOARD_HISTORY = 100, /* (uint32_t op = CLIPBOARD_HISTORY_*, uint64_t a,
                                  *  uint64_t b)            -> see abi/clipboard.h */
    SYS_COUNT
};

/* SYS_LINK operations. Paths are absolute or relative to the working
 * folder; arguments a call does not use must be 0 (-EINVAL). */
#define LINK_SYMLINK  0u    /* (target, path): make a symbolic link at path
                             * holding the text `target` (not checked: it
                             * may name nothing yet) -> 0                 */
#define LINK_READ     1u    /* (path, char *buffer, size_t capacity): the
                             * target text of the link at path, with a '\0'
                             * -> its length; -EINVAL if path is not a
                             * link or capacity is 0, -ERANGE if capacity
                             * is too small for the text and its '\0'
                             * (K889: capacity 0 was said to be -ERANGE;
                             * version 1 programs see -EINVAL, kept)      */
#define LINK_HARD     2u    /* (existing, path): a second name for a file
                             * (existing is followed if it is a link) -> 0 */
#define LINK_LSTAT    3u    /* (path, struct file_info *out): like
                             * SYS_FILE_STAT, but a link is described
                             * itself, not followed                       */
#define LINK_OP_COUNT 4u

/* SYS_LOGIN. */
#define LOGIN_INFO    0u
#define LOGIN_TRY     1u
#define LOGIN_LOGOUT  2u
#define LOGIN_UNLOCK  3u
#define LOGIN_CHANGE  4u                /* (name, old password, new password via info) */
#define LOGIN_WAIT    5u                /* (name) -> ms to wait before trying it */
#define LOGIN_READY   6u                /* the session's desktop: "my first frame is
                                         * on the screen and I read input" (-EPERM
                                         * from anyone else). Returns
                                         * LOGIN_READY_FIRST for the first desktop
                                         * of this login to say so, 0 for a later
                                         * one (restarted after a crash): only the
                                         * first starts the person's startup apps */
#define LOGIN_LOCK    7u                /* lock the session: the kernel's secure
                                         * screen asks for the password (the
                                         * session's desktop, the secure screen;
                                         * root or the person logged in from a
                                         * program in the foreground, G8d) */
#define LOGIN_SECURE_INFO 8u            /* (info) the secure screen only: why it
                                         * was started (LOGIN_SECURE_*); info's
                                         * last_name is who is logged in */
#define LOGIN_ROOT_RUN 9u              /* (struct login_root_ask *, NULL,
                                         * struct login_root_run *) the
                                         * system's root dialog only
                                         * (/bin/portalk from the boot image,
                                         * started by the session's desktop
                                         * and named by it, LOGIN_ROOT_DIALOG;
                                         * not an agent): once the person has
                                         * typed root's password on the
                                         * kernel's secure screen (K1400,
                                         * "ROOT'S PASSWORD ON THE SECURE
                                         * SCREEN" below), start one program
                                         * of the kernel's short list as root
                                         * (session/rootrun.c). -> its pid,
                                         * which the caller waits for;
                                         * -EINPROGRESS while the secure
                                         * screen asks (call again),
                                         * -ECANCELED refused, -ETIMEDOUT,
                                         * -ENOKEY root must first choose a
                                         * password of its own, -EPERM not
                                         * on the list, not the dialog, or a
                                         * password in the request        */
#define LOGIN_PASSWORD 10u              /* (NULL, old password, new password
                                         * via info) the caller's OWN
                                         * password, logged in, not an
                                         * agent. -EACCES wrong old one,
                                         * -EAGAIN wait, -EINVAL the new one
                                         * is not acceptable (fewer than 8
                                         * characters, a most common one,
                                         * or the built-in one; K1435:
                                         * lib/password_rule.h)           */
#define LOGIN_ROOT_DIALOG 11u           /* (NULL, NULL, pid) the session's
                                         * desktop only (K488): the
                                         * /bin/portalk it just started for
                                         * a root dialog is the one
                                         * LOGIN_ROOT_RUN takes, until a
                                         * job starts or another is named
                                         * (0: none). -EPERM not the
                                         * desktop, -ESRCH no such process,
                                         * -EINVAL not its portalk as the
                                         * person                          */
#define LOGIN_SECURE_ROOT_INFO 12u      /* (NULL, NULL, struct login_secure_root *)
                                         * the secure screen only, while it was
                                         * started for a root request
                                         * (LOGIN_SECURE_ROOT): who asks and for
                                         * what, as the kernel read them, and
                                         * the request's number (`request`):
                                         * a screen is bound to the one request
                                         * it was started for, never another.
                                         * -EPERM not the secure screen, -ENOENT
                                         * no request on the screen any more */
#define LOGIN_SECURE_ROOT_ANSWER 13u    /* (new, password or NULL, request)
                                         * the secure screen only, for the
                                         * request it shows - `request` the
                                         * number INFO gave (another: -ENOENT):
                                         * root's password -> 0 granted (the
                                         * dialog's LOGIN_ROOT_RUN then starts
                                         * the job), -EACCES wrong, -EAGAIN wait
                                         * (LOGIN_WAIT "root"), -ENOKEY root has
                                         * only its built-in password (the
                                         * request ends refused), -EHOSTDOWN /
                                         * -ETIMEDOUT the accounts service; NULL:
                                         * the person refused (Cancel, Esc) -> 0.
                                         * `new`: a struct
                                         * login_root_new_password for a
                                         * request that creates an account
                                         * (LOGIN_SECURE_ROOT_NEW_ACCOUNT;
                                         * else NULL): its password, twice,
                                         * typed on this screen (owner, 31
                                         * December 2026, K1401). Checked
                                         * before root's password: -EINVAL
                                         * missing or not the same twice,
                                         * -ERANGE fewer than 8 characters
                                         * or a most common one (K1435),
                                         * a control byte or
                                         * root's built-in one (nothing
                                         * counted against root). Kept by
                                         * the kernel and handed to the job
                                         * on its input; never to a program.
                                         * -ENOTREADY a password before the
                                         * person pressed Ctrl+Alt+Del on this
                                         * screen (LOGIN_SECURE_ROOT_ATTENDED;
                                         * not checked, not counted).
                                         * -ENOENT no request any more, or not
                                         * that one                            */
#define LOGIN_LOCK_LOOK 14u             /* (NULL, NULL, const struct login_lock_look *)
                                         * the session's desktop only (not an
                                         * agent): the logged-in person's
                                         * choices the lock screen's curtain
                                         * follows - week start, date format,
                                         * 12- or 24-hour clock, high contrast
                                         * (owner, 31 December 2026; K580).
                                         * Only looks: nothing about the
                                         * person is shown that the curtain
                                         * did not show before. Kept until
                                         * the next call or the logout. 0;
                                         * -EINVAL a value out of range, a
                                         * flag or reserved byte not 0, the
                                         * wrong version; -EPERM not the
                                         * desktop; -ENOENT nobody logged in;
                                         * -EFAULT                          */
#define LOGIN_SECURE_LOOK 15u           /* (NULL, NULL, struct login_lock_look *)
                                         * the secure screen only: what the
                                         * desktop last gave with
                                         * LOGIN_LOCK_LOOK for this session,
                                         * else LOGIN_LOCK_LOOK_DEFAULT's
                                         * values (Monday, dmy, 24-hour, no
                                         * high contrast). -EPERM not the
                                         * secure screen, -ENOENT nobody
                                         * logged in, -EFAULT               */
#define LOGIN_SECURE_ATTENTION 1        /* Ctrl+Alt+Del: Lock, Sign out, Cancel */
#define LOGIN_SECURE_LOCKED    2        /* locked: only the password ends it */
#define LOGIN_SECURE_ROOT      3        /* a root request (audit 15 r3 F1, K1400):
                                         * who asks, for what, root's password */
#define LOGIN_READY_FIRST 1
#define LOGIN_CHANGE_REQUIRED 1         /* LOGIN_TRY: right, but choose a new one first */
#define LOGIN_NEW_PASSWORD_MIN 4        /* FROZEN at 4 (v1.lock: the app interface
                                         * may not change a value). The rule for
                                         * new passwords is stricter since K1435:
                                         * PASSWORD_MIN_CHARACTERS (8) and not a
                                         * most common one (src/lib/
                                         * password_rule.h); a shorter one is
                                         * refused with -EINVAL. Don't use this
                                         * to judge a new password.          */
#define LOGIN_FLAG_DEFAULT_ROOT 1u      /* root's password is still "toor" (told
                                           only to root, the login screen and
                                           the person logged in, K889) */
#define LOGIN_FLAG_IN_MEMORY    2u      /* no disk: accounts and homes are
                                         * forgotten at shutdown              */
#define LOGIN_FLAG_MUST_CHANGE  4u      /* root/toor must choose a new password
                                         * at its first login (S10); told
                                         * only as DEFAULT_ROOT is (K889)    */
#define LOGIN_FLAG_RECOVERY_KEY 8u      /* root's password is still the
                                         * encrypted homes' recovery key (a
                                         * login used it): change it      */
#define LOGIN_FLAG_NO_SETTINGS  16u     /* this session's /config is not the
                                         * person's Settings (they could not
                                         * be made or shown): read-only, so
                                         * settings are not kept - say so */
#define LOGIN_FLAG_ACCOUNTS_DAMAGED 32u /* the accounts file is damaged (kept
                                         * aside): nobody can log in; root
                                         * gets back in with the recovery key
                                         * or at the rescue console (G8)    */
#define LOGIN_FLAG_ACCOUNTS_UNREADABLE 64u /* the accounts file can't be read:
                                         * the same, until it can be       */
/* With LOGIN_FLAG_IN_MEMORY only: why no disk was taken for the system
 * (K1412; the kernel's system disk rule, fs/storage.c). Several may be
 * set; the login screen says the first in this order. None: no writable
 * FAT32 volume was offered at all. */
#define LOGIN_FLAG_DISK_TWINS   128u    /* two disks carry the id of the one
                                         * Kovalen started from: neither   */
#define LOGIN_FLAG_DISK_SWAPPED 256u    /* a disk put in for the one this
                                         * boot took (or it can't be read) */
#define LOGIN_FLAG_DISK_UNKNOWN 512u    /* Kovalen can't tell which disk it
                                         * started from (the network, or the
                                         * boot loader didn't say)         */
#define LOGIN_FLAG_DISK_ELSEWHERE 1024u /* the FAT32 volumes seen are not on
                                         * the disk Kovalen started from   */
#define LOGIN_FLAG_DISK_OUTSIDE 2048u   /* started from a CD/DVD: the volumes
                                         * seen are not on a disk inside the
                                         * computer                        */
struct login_info {
    uint32_t flags;
    uint32_t accounts;                  /* how many there are                  */
    char     last_name[32];             /* who logged in last ("" at first)    */
    char     reserved[24];
};

/* LOGIN_LOCK_LOOK and LOGIN_SECURE_LOOK: the person's choices for the
 * lock screen's curtain (user/programs/login/face.c draws the day, the
 * clock and the calendar with them). The values are system_prefs.h's:
 * week_start an ISO weekday (1 Monday, 6 Saturday, 7 Sunday: Settings >
 * Region offers only these), date_format 0 dmy, 1 mdy, 2 ymd. Anything
 * else is refused (-EINVAL), never guessed at. */
#define LOGIN_LOCK_LOOK_VERSION        1u
#define LOGIN_LOCK_LOOK_24H            1u       /* 14:05, not 2:05 PM            */
#define LOGIN_LOCK_LOOK_HIGH_CONTRAST  2u       /* High contrast black (TK9)     */
#define LOGIN_LOCK_LOOK_ALL            3u
struct login_lock_look {
    uint32_t version;                   /* LOGIN_LOCK_LOOK_VERSION           */
    uint32_t flags;                     /* LOGIN_LOCK_LOOK_*                 */
    uint8_t  week_start;                /* 1, 6 or 7                         */
    uint8_t  date_format;               /* 0, 1 or 2                         */
    uint16_t reserved;                  /* 0                                 */
};

/* LOGIN_ROOT_RUN's request. `program` and `args[0..argc)` must be one
 * of the kernel's list (docs/TOOLKIT.md section 9; session/rootrun.c):
 *   settings --install-app FILE --expect=NAME --sha256=HEX
 *                                      (an absolute path to a .kapp; NAME
 *                                      the app and HEX the SHA-256 of the
 *                                      bytes the dialog read and showed,
 *                                      64 lowercase hex digits: K487)
 *   settings --uninstall-app NAME [--delete-data]
 *   settings --create-account NAME     (the new password typed on the
 *                                      secure screen, given on its input
 *                                      by the kernel: K1401; std[0] must
 *                                      be PIPE_SPAWN_INHERIT)
 *   settings --delete-account NAME [--delete-home]
 * std[] are the new program's standard handles (PIPE_SPAWN_INHERIT: the
 * caller's), as PROCESS_SPAWN takes them. Every string ends with '\0'
 * inside its field; version is LOGIN_ROOT_RUN_VERSION; reserved is 0.
 * `password` must be empty (K1400: root's password is typed on the secure
 * screen only; see "ROOT'S PASSWORD ON THE SECURE SCREEN" below). */
/*
 * ROOT'S PASSWORD ON THE SECURE SCREEN (audit 15 r3 F1, owner 31 December
 * 2026, K1400). Root's password is never typed into the desktop any more:
 * a full-screen program could draw a perfect copy of a desktop dialog. A
 * request's `password` must be EMPTY (a non-empty one is refused, -EPERM,
 * and logged: that old way is gone), and the dialog passes a struct
 * login_root_ask as LOGIN_ROOT_RUN's first argument:
 *
 *   LOGIN_ROOT_RUN(ask, NULL, request)
 *
 * The first call checks the request as before (who calls, the list, the
 * rules), then the kernel starts its secure screen over the desktop - as
 * Ctrl+Alt+Del does: every program's frames hidden, all input to it - which
 * shows who asks (the kernel's own name for `asker`: a system program's
 * name, any other's full path, an agent's program marked; the title it
 * gave in brackets), what for (the request as the kernel read it) and
 * root's password field. The call returns -EINPROGRESS; the dialog calls
 * again with the same ask and the SAME request bytes (about every 100 ms)
 * until the answer:
 *   the new pid (as before)   root's password was right: the job started
 *   -ECANCELED                the person refused (Cancel, Esc), the
 *                             secure screen ended, the asking program
 *                             ended, or the session was locked (or the
 *                             rescue console took over) before or
 *                             meanwhile - even after the right password,
 *                             if that happened before the job started
 *   -ETIMEDOUT                no answer within LOGIN_ROOT_ASK_WAIT_MS
 *   -ENOKEY                   root has only its built-in password
 *   -EPIPE                    the desktop that named the dialog is gone
 *   -EBUSY                    another root request is on the screen
 *   -EINVAL                   the request changed between two calls (it
 *                             ends refused), or the ask is malformed
 *   -ESRCH                    `asker` is not a live program of the person
 *   -E2BIG                    the job, or the asking program's name, is
 *                             too long to show whole on the secure screen
 *                             (more than LOGIN_SECURE_ROOT_WHAT_ROWS rows
 *                             of LOGIN_SECURE_ROOT_ROW_BYTES): never cut
 * Root's password is taken only after the person presses Ctrl+Alt+Del on
 * that screen (owner, 31 December 2026): the key no program ever
 * receives, so a program's copy of the screen can't take a password -
 * the person's Ctrl+Alt+Del brings up the real secure screen instead.
 * A press before the request was shown and armed doesn't count; each
 * request needs its own.
 * Wrong passwords are said on the secure screen and the person tries
 * again there, with the usual waits; the dialog never sees them. Only the
 * person's keys reach the secure screen: no program or agent can answer.
 * The look follows the person's settings as the dialog read them (only
 * looks: nothing the kernel decides depends on them).
 */
#define LOGIN_ROOT_ASK_VERSION         1u
#define LOGIN_ROOT_ASK_WAIT_MS         120000u  /* the request runs out       */
#define LOGIN_ROOT_LOOK_LIGHT          1u       /* the light theme (not dark) */
#define LOGIN_ROOT_LOOK_HIGH_CONTRAST  2u       /* High contrast black        */
#define LOGIN_ROOT_LOOK_ALL            3u
#define LOGIN_ROOT_TITLE_MAX           64u      /* = WM_TITLE_MAX             */
struct login_root_ask {
    uint32_t version;                   /* LOGIN_ROOT_ASK_VERSION            */
    uint32_t look;                      /* LOGIN_ROOT_LOOK_*                 */
    int64_t  asker;                     /* pid of the program that asked     */
    uint32_t text_size;                 /* 100, 125 or 150 per cent          */
    uint32_t reserved;                  /* 0                                 */
    char     title[LOGIN_ROOT_TITLE_MAX]; /* its window's title ("" none):
                                         * shown in brackets, as its words  */
};

/* LOGIN_SECURE_ROOT_INFO's answer. Strings end with '\0'. */
#define LOGIN_SECURE_ROOT_SYSTEM  1u    /* `program` is a system program's
                                         * name (the boot image's /bin)    */
#define LOGIN_SECURE_ROOT_AGENT   2u    /* the asking program is an agent's */
#define LOGIN_SECURE_ROOT_ATTENDED 4u   /* Ctrl+Alt+Del was pressed on this
                                         * screen, after it showed the request
                                         * and was armed: root's password may
                                         * be typed (owner, 31 December 2026,
                                         * K1400 review F1). Seen by the
                                         * kernel's own keyboard path only. */
#define LOGIN_SECURE_ROOT_NEW_ACCOUNT 8u /* the request creates an account:
                                         * the screen takes its new password
                                         * too, twice (K1401)               */
#define LOGIN_SECURE_ROOT_ARM_MS  700u  /* a Ctrl+Alt+Del (and any key) counts
                                         * this long after the screen's
                                         * first frame with the request is
                                         * on the display, not before      */
#define LOGIN_SECURE_ROOT_WHAT_MAX 2560u
/* How much job the secure screen shows whole: its lines, each counted as
 * one row per LOGIN_SECURE_ROOT_ROW_BYTES bytes (rounded up), at most
 * LOGIN_SECURE_ROOT_WHAT_ROWS rows (the root dialog's own rule, 12). */
#define LOGIN_SECURE_ROOT_WHAT_ROWS 12u
#define LOGIN_SECURE_ROOT_ROW_BYTES 56u
struct login_secure_root {
    uint32_t flags;                     /* LOGIN_SECURE_ROOT_*               */
    uint32_t look;                      /* LOGIN_ROOT_LOOK_*                 */
    uint32_t text_size;                 /* 100, 125 or 150                   */
    uint32_t seconds_left;              /* until the request runs out        */
    int64_t  asker;                     /* its pid                           */
    uint64_t request;                   /* this request's number: passed back
                                         * with LOGIN_SECURE_ROOT_ANSWER     */
    char     program[256];              /* name, or full path; a byte the
                                         * shown-text rule refuses written as
                                         * \xNN, a backslash as \\         */
    char     title[LOGIN_ROOT_TITLE_MAX]; /* "" when none or not showable    */
    char     agent[32];                 /* the agent's name (AGENT_NAME_MAX) */
    char     person[32];                /* who is logged in                  */
    char     action[16];                /* the button: "Install", "Run" ... */
    char     what[LOGIN_SECURE_ROOT_WHAT_MAX];  /* the job: lines, '\n'      */
};

/* LOGIN_SECURE_ROOT_ANSWER's new account password (K1401): each ends
 * with '\0' inside its field (at most LOGIN_ROOT_NEW_PASSWORD_MAX bytes,
 * what `settings --create-account` takes). */
#define LOGIN_ROOT_NEW_PASSWORD_MAX 71u
struct login_root_new_password {
    char password[LOGIN_ROOT_NEW_PASSWORD_MAX + 1];
    char again[LOGIN_ROOT_NEW_PASSWORD_MAX + 1];
};

#define LOGIN_ROOT_RUN_VERSION 1u
#define LOGIN_ROOT_ARGS_MAX    4u
struct login_root_run {
    uint32_t version;
    uint32_t argc;
    int32_t  std[3];
    uint32_t reserved;
    char     password[129];             /* EMPTY (K1400); kept for the layout */
    char     program[16];
    char     args[LOGIN_ROOT_ARGS_MAX][256];  /* FILE_PATH_MAX each */
};

/*
 * LOGIN_ROOT_RUN, version 2 (K539): the request starts with the same
 * `version` word, so the kernel reads that first and then the struct of
 * that version (version 1 above keeps working, unchanged). A version-2
 * request names its job:
 *
 *   LOGIN_ROOT_JOB_LIST     one of version 1's list, by the same rules
 *                           (program "settings", args[0..argc) at most 4;
 *                           std[] as there; the caller waits for it)
 *   LOGIN_ROOT_JOB_PROGRAM  "Create this task with administrative
 *                           privileges" (Task Manager's Run new task):
 *                           `program` is "/bin/NAME", a program of the
 *                           boot image itself (NAME: letters, digits, '-',
 *                           '_' and '.', not starting with '.'; none of
 *                           the session's or the services' own programs,
 *                           login_root_program_ok), args[0..argc) its
 *                           arguments (argv[1..]). The kernel opens the
 *                           file and starts it only if the file it really
 *                           opened (links resolved) is on the read-only
 *                           boot image, directly in /bin (SPAWN_BOOT_IMAGE)
 *                           - no installed app, nothing on a disk. It runs
 *                           as root, DETACHED (in a group of its own, not
 *                           the caller's child: the dialog doesn't wait),
 *                           in "/", with root's default environment (never
 *                           the caller's) and no standard handles: std[]
 *                           must all be PIPE_SPAWN_INHERIT, which here
 *                           means none.
 *   LOGIN_ROOT_JOB_REFUSED  (K539 final review) the dialog refused a
 *                           program request up front, before any password:
 *                           the request as read (program and args, or an
 *                           empty program and the whole line in args[0]
 *                           when it couldn't be read), password EMPTY, std
 *                           PIPE_SPAWN_INHERIT. The kernel logs it whole
 *                           with its own rule (or the dialog's) and returns
 *                           -EPERM; it starts nothing, checks no password
 *                           and counts no try.
 *
 * Returns the new pid; the errors are version 1's, and -EPERM names a
 * refused rule in the security log. Every string ends inside its field;
 * unused args are empty; reserved is 0.
 */
#define LOGIN_ROOT_RUN_VERSION2   2u
#define LOGIN_ROOT_JOB_LIST       1u
#define LOGIN_ROOT_JOB_PROGRAM    2u
#define LOGIN_ROOT_JOB_REFUSED    3u
#define LOGIN_ROOT2_ARGS_MAX      8u
#define LOGIN_ROOT2_PROGRAM_MAX   64u
struct login_root_run2 {
    uint32_t version;                   /* LOGIN_ROOT_RUN_VERSION2: first    */
    uint32_t job;                       /* LOGIN_ROOT_JOB_*                  */
    uint32_t argc;                      /* args used                         */
    int32_t  std[3];
    uint32_t reserved;
    char     password[129];             /* EMPTY (K1400); kept for the layout */
    char     program[LOGIN_ROOT2_PROGRAM_MAX];
    char     args[LOGIN_ROOT2_ARGS_MAX][256];
};

/* Is `name` one of `list` (a NULL-ended table)? No libc here: the kernel
 * and user space both include this. */
static inline bool login_root_name_in(const char *name, const char *const *list)
{
    for (unsigned i = 0; list[i] != 0; i++) {
        const char *a = list[i], *b = name;
        while (*a != '\0' && *a == *b) {
            a++;
            b++;
        }
        if (*a == '\0' && *b == '\0')
            return true;
    }
    return false;
}

/* Which programs of the boot image a root job may start (K539), each
 * refusal with the words of the rule that decided (the kernel logs them,
 * the dialog says them). The same rules hold for everything a root task
 * starts (SPAWN_ROOT_TASK, proc/process.c root_task_spawn_check):
 *   - the session's and the services' own never (the kernel and initk
 *     start them with rights of their own);
 *   - otherwise only the short allow-list (owner, 25 December 2026):
 *     Task Manager, Settings, Files, Disks, System Monitor and the
 *     service and power tools. No interpreter, shell, su/sudo or file
 *     tool is on it: a script or a file the person can't read in the
 *     dialog can't run or be written as root this way.
 * NULL: allowed (the arguments are checked by login_root_arguments_rule). */
#define LOGIN_ROOT_RULE_SERVICE "the session's and the services' own programs never start as a " \
                                "root task"
#define LOGIN_ROOT_RULE_ALLOWED "only Task Manager, Settings, Files, Disks, System Monitor and " \
                                "the service and power tools can be run as administrator; use " \
                                "sudo in a terminal for others"
static inline const char *login_root_program_rule(const char *name)
{
    static const char *const services[] = {
        "initk", "securityk", "sessionk", "accountk", "netk", "diskk", "desktop", "login",
        "portalk", 0,
    };
    static const char *const allowed[] = {
        "taskmgr", "settings", "files", "disks", "sysmon", "service", "power", "reboot",
        "shutdown", 0,
    };
    if (login_root_name_in(name, services))
        return LOGIN_ROOT_RULE_SERVICE;
    if (!login_root_name_in(name, allowed))
        return LOGIN_ROOT_RULE_ALLOWED;
    return 0;
}

static inline bool login_root_program_refused(const char *name)
{
    return login_root_program_rule(name) != 0;
}

/* Does `arg` start with `prefix`? */
static inline bool login_root_starts(const char *arg, const char *prefix)
{
    while (*prefix != '\0' && *prefix == *arg) {
        prefix++;
        arg++;
    }
    return *prefix == '\0';
}

/* Is `a` exactly `b`? */
static inline bool login_root_same(const char *a, const char *b)
{
    while (*a != '\0' && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

/* The arguments an allowed program may not be given as root (K539
 * review), each with its rule; NULL if they may all be:
 *   - any program: the test switches (--selftest..., --golden-out...),
 *     which run test code and write where they are told;
 *   - settings: its app and account switches - those are the root
 *     dialog's own jobs (version 1's list), with their own checks;
 *   - sysmon --report FILE and `power report [SECONDS] FILE`: they write
 *     the file their argument names.
 *   - commands that only print (--json, --print, --help, --preview,
 *     `service list`/status/log, `power` alone or `power report`): a root
 *     task has no output, so they would print into nothing.
 * (Files' FOLDER only opens a window there and --properties shows one;
 * taskmgr's --service and service's words name services, which initk
 * checks.) */
#define LOGIN_ROOT_RULE_TEST   "test switches (--selftest, --golden-out) can't be used as " \
                               "administrator"
#define LOGIN_ROOT_RULE_JOBS   "Settings' app and account switches are root dialog jobs of " \
                               "their own, not a program to run as administrator"
#define LOGIN_ROOT_RULE_WRITES "switches that write a file their argument names can't be used " \
                               "as administrator"
#define LOGIN_ROOT_RULE_PRINTS "commands that only print can't be run as administrator here: " \
                               "their output isn't shown; use sudo in a terminal"
static inline const char *login_root_arguments_rule(const char *name, const char *const *args,
                                                    unsigned count)
{
    static const char *const settings_jobs[] = {
        "--install-app", "--uninstall-app", "--create-account", "--delete-account",
        "--no-window", "--delete-data", "--delete-home", "--expect", "--sha256", 0,
    };
    bool settings = login_root_same(name, "settings");
    bool sysmon = login_root_same(name, "sysmon");
    bool power = login_root_same(name, "power");
    for (unsigned i = 0; i < count; i++) {
        if (login_root_starts(args[i], "--selftest") || login_root_starts(args[i], "--golden-out"))
            return LOGIN_ROOT_RULE_TEST;
        for (unsigned k = 0; settings && settings_jobs[k] != 0; k++)
            if (login_root_starts(args[i], settings_jobs[k]))
                return LOGIN_ROOT_RULE_JOBS;
        if (sysmon && login_root_starts(args[i], "--report"))
            return LOGIN_ROOT_RULE_WRITES;
    }
    /* power report [SECONDS] [FILE]: anything after "report" that isn't
     * a number of seconds is a file to write. */
    if (power && count > 0 && login_root_same(args[0], "report"))
        for (unsigned i = 1; i < count; i++) {
            const char *a = args[i];
            bool digits = a[0] != '\0';
            for (; *a != '\0'; a++)
                digits = digits && *a >= '0' && *a <= '9';
            if (!digits)
                return LOGIN_ROOT_RULE_WRITES;
        }
    /* A root task starts with no standard handles (detached), so a
     * command that only prints would print into nothing: refused, said
     * why. The switches that print, whichever program; the service tool
     * without a change (list, status, log, help); power without one (its
     * state, a report). */
    static const char *const printing[] = {
        "--json", "--print", "--help", "-h", "--preview", "--kernel-threads", "--services", 0,
    };
    for (unsigned i = 0; i < count; i++)
        if (login_root_name_in(args[i], printing))
            return LOGIN_ROOT_RULE_PRINTS;
    if (login_root_same(name, "service") &&
        (count == 0 || !login_root_name_in(args[0], (const char *const[]){
                           "start", "stop", "restart", "enable", "disable", 0 })))
        return LOGIN_ROOT_RULE_PRINTS;
    if (power && (count == 0 || login_root_same(args[0], "report")))
        return LOGIN_ROOT_RULE_PRINTS;
    return 0;
}

/* The command-line tools of the allow-list: started detached, their
 * output goes nowhere a person sees - the dialog and Task Manager say so
 * when one is started. */
static inline bool login_root_program_is_tool(const char *name)
{
    return login_root_name_in(name, (const char *const[]){
        "service", "power", "reboot", "shutdown", 0 });
}
#define LOGIN_ROOT_TOOL_NOTE "Its output isn't shown here; to see it, use sudo in a terminal."


/* Is `path` a program LOGIN_ROOT_JOB_PROGRAM may name: "/bin/NAME",
 * NAME 1-63 of letters, digits, '-', '_' and '.', not starting with '.'
 * (so neither "." nor ".." nor a hidden file), no further '/', and not
 * login_root_program_refused? The text only: the kernel also checks the
 * file it opens (SPAWN_BOOT_IMAGE). Shared by the kernel and the dialog,
 * so both say the same. */
static inline bool login_root_program_ok(const char *path)
{
    const char prefix[] = "/bin/";
    for (unsigned i = 0; i < sizeof prefix - 1; i++)
        if (path[i] != prefix[i])
            return false;
    const char *name = path + sizeof prefix - 1;
    unsigned n = 0;
    for (; name[n] != '\0'; n++) {
        char c = name[n];
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                  c == '-' || c == '_' || (c == '.' && n > 0);
        if (!ok || n >= 63)
            return false;
    }
    return n > 0 && !login_root_program_refused(name);
}

/* K539 review: may this argument be shown to the person exactly as it
 * is? Valid UTF-8 (no overlong forms, no surrogates, nothing past
 * U+10FFFF), no control characters (C0, DEL, C1), and nothing invisible
 * or that turns text around: U+2000-200F (odd and zero-width spaces, the
 * direction marks), U+2028-202F (separators, embeddings), U+205F-206F
 * (isolates, invisible operators), U+061C and U+FEFF - the rule the
 * kernel's root dialog uses for paths too. Shared by the kernel and the
 * dialog, so the dialog's refusal names the kernel's rule. */
static inline bool login_root_text_shown_ok(const char *s)
{
    const unsigned char *p = (const unsigned char *)s;
    while (*p != 0) {
        uint32_t c = *p, need, min;
        if (c < 0x80) {
            need = 0;
            min = 0;
        } else if ((c & 0xE0) == 0xC0) {
            c &= 0x1F;
            need = 1;
            min = 0x80;
        } else if ((c & 0xF0) == 0xE0) {
            c &= 0x0F;
            need = 2;
            min = 0x800;
        } else if ((c & 0xF8) == 0xF0) {
            c &= 0x07;
            need = 3;
            min = 0x10000;
        } else {
            return false;               /* a continuation byte, or 0xF8 and up */
        }
        p++;
        for (uint32_t i = 0; i < need; i++, p++) {
            if ((*p & 0xC0) != 0x80)
                return false;           /* cut short (the NUL included) */
            c = (c << 6) | (*p & 0x3F);
        }
        if (c < min || c > 0x10FFFF || (c >= 0xD800 && c <= 0xDFFF))
            return false;
        if (c < 0x20 || (c >= 0x7F && c < 0xA0) || (c >= 0x2000 && c <= 0x200F) ||
            (c >= 0x2028 && c <= 0x202F) || (c >= 0x205F && c <= 0x206F) || c == 0x061C ||
            c == 0xFEFF)
            return false;
    }
    return true;
}

/* Handle rights. */
#define RIGHT_READ      (1u << 0)   /* shm: map it readable; file: read it    */
#define RIGHT_WRITE     (1u << 1)   /* shm: map it writable; file: write it   */
#define RIGHT_SEND      (1u << 2)   /* port: send messages to it              */
#define RIGHT_RECEIVE   (1u << 3)   /* port: receive (only its creator)       */
#define RIGHT_TRANSFER  (1u << 4)   /* may be sent to another process         */
#define RIGHTS_KNOWN    (RIGHT_READ | RIGHT_WRITE | RIGHT_SEND | RIGHT_RECEIVE | RIGHT_TRANSFER)

/* SYS_CONSOLE_WRITE flags (the 3rd argument; 0 before review r3, and
 * every wrapper passes 0). CONSOLE_WRITE_SCREEN_ONLY: the text goes to
 * the screen's console but NOT to its copy on the serial port, which
 * gets one line saying something was left out - for a secret shown to
 * the person once (the encrypted homes' recovery key, /bin/homes). Only
 * the console's foreground program may (-EPERM otherwise: a program in
 * the background must not draw on the screen what the serial log won't
 * show). In a terminal window the flag changes nothing (a window's text
 * never goes to the serial port); with standard output redirected (a
 * pipe, a file) the write goes there as without the flag: the program
 * decides whether a secret may go to a pipe. Other bits: -EINVAL. */
#define CONSOLE_WRITE_SCREEN_ONLY (1u << 0)
#define CONSOLE_WRITE_FLAGS       CONSOLE_WRITE_SCREEN_ONLY

/* SYS_CONSOLE_READ flags: CONSOLE_READ_TIMEOUT - wait at most the 4th
 * argument's milliseconds (0: just look), then return 0. A program that
 * also watches a socket (nc) reads the keyboard this way. With the flag,
 * the console's VMIN and VTIME (struct console_mode) don't apply: the
 * call waits for the first byte - in line mode, for a whole line - at
 * most that long. */
#define CONSOLE_READ_TIMEOUT    (1u << 0)

/* SYS_CONSOLE_INFO. The console is the screen's text window, or a
 * terminal window's (proc/terminal.h). `modes` is how it reads now
 * (CONSOLE_LINE_MODE etc. below; SYS_CONSOLE_MODE). A terminal window
 * does not tell the kernel its size yet: its columns and rows are
 * CONSOLE_DEFAULT_COLUMNS x _ROWS and CONSOLE_INFO_SIZE_GUESSED says so. */
#define CONSOLE_INFO_WINDOW         (1u << 0)   /* a terminal window's      */
#define CONSOLE_INFO_SIZE_GUESSED   (1u << 1)   /* columns/rows: the default */
#define CONSOLE_INFO_INPUT_REDIRECTED  (1u << 2) /* handle 0 is a pipe or file */
#define CONSOLE_INFO_OUTPUT_REDIRECTED (1u << 3) /* handle 1 is a pipe or file */
#define CONSOLE_DEFAULT_COLUMNS     80u
#define CONSOLE_DEFAULT_ROWS        25u
struct console_info {
    uint32_t columns;       /* characters per line (> 0)                    */
    uint32_t rows;          /* lines (> 0)                                  */
    uint32_t flags;         /* CONSOLE_INFO_*                               */
    uint32_t modes;         /* CONSOLE_LINE_MODE, CONSOLE_ECHO, ... (now)   */
};
_Static_assert(sizeof(struct console_info) == 16, "struct console_info is ABI");

/*
 * SYS_CONSOLE_MODE: how the console hands typed keys to the program that
 * reads it (SYS_CONSOLE_READ). A mode belongs to the console - the
 * screen's, or a terminal window's - not to a program: a program that
 * sets one changes it for the programs it starts too, as on Unix.
 *
 *   flags 0 + CONSOLE_SIGNALS   KEYS AS TYPED: each key's bytes at once,
 *                               nothing echoed (the default: Kovalen's own
 *                               programs edit and echo lines themselves,
 *                               user/lib's readline)
 *   CONSOLE_LINE_MODE           the console edits a line (Backspace erases
 *                               a character, Ctrl+U the line, Ctrl+W a
 *                               word; arrows and other escape sequences are
 *                               left out) and hands it over at Enter;
 *                               Ctrl+D on an empty line is the end of input
 *                               (a read returns 0), on a non-empty one hands
 *                               it over without a newline
 *   CONSOLE_ECHO                the console shows what is typed as the
 *                               program reads it (off: password prompts)
 *   CONSOLE_SIGNALS             Ctrl+C interrupts (the shell stops the
 *                               program, or SIGINT); off: it is byte 3
 *   CONSOLE_ENTER_CR            Enter (and a pasted line end) is '\r', as a
 *                               Unix terminal without ICRNL gives it; else '\n'
 *
 * Without CONSOLE_LINE_MODE, `min` and `time` work as termios's VMIN and
 * VTIME (time in tenths of a second): min > 0, time 0 - wait for min bytes
 * (or as many as asked for, if fewer); min 0, time 0 - just look (0 if
 * nothing was typed); min 0, time > 0 - wait at most `time` for one;
 * min > 0, time > 0 - wait for the first, then at most `time` between two.
 * Arrows and function keys always come as escape sequences (input/tty.c).
 *
 * Ops (handle is 0 unless said):
 *   CONSOLE_MODE_GET            the caller's console's mode; `depth` says
 *                               how many running programs have set one
 *                               (0: nobody - the default)
 *   CONSOLE_MODE_SET            set it. Only the foreground program may (as
 *                               only it may read): others wait until they
 *                               are brought forward (-EINTR if killed). The
 *                               mode before is kept and comes back when the
 *                               program ends, however it ends; the shell
 *                               also goes back to the default before each
 *                               prompt. -EBUSY: CONSOLE_MODE_DEPTH programs
 *                               one inside the other have set modes
 *   CONSOLE_MODE_SET_FLUSH      the same, and forget what was typed but not
 *                               read yet (TCSAFLUSH)
 *   CONSOLE_MODE_GET_TERMINAL   the mode of the terminal window `handle`
 *                               (RIGHT_READ; the Terminal app asks)
 *   CONSOLE_MODE_GIVE_BACK      the caller's mode goes, as when it ends:
 *                               the one before it comes back (and those of
 *                               programs it started go with it). A shell
 *                               gives its prompt's mode back before a
 *                               program starts, so the program finds the
 *                               terminal as nobody set it (musl's line
 *                               mode; audit 13: every terminal runs kosh
 *                               now). The foreground program only (others
 *                               wait, as for SET); 0 also when it had set
 *                               none
 * -EINVAL: unknown flags, or reserved bytes not 0 (`depth` is ignored).
 *
 * JOB CONTROL (G8d: what a shell in user space - kosh - needs; a2 is
 * not an address for these, handle must be 0):
 *   CONSOLE_FOREGROUND_SET      a2 = pid: give the keyboard (reading, the
 *                               mode) of the caller's console to `pid`.
 *                               The caller must be in the foreground now
 *                               (it or an ancestor), and `pid` the caller
 *                               itself or a program it started (directly
 *                               or not) on the same console: a program can
 *                               only pass the keyboard down its own tree,
 *                               never take it from another. When `pid`
 *                               ends, the keyboard goes back to the caller
 *                               by itself, before the caller can see the
 *                               end (SYS_WAIT, SYS_HANDLE_WAIT). -EPERM
 *                               (not in the foreground - checked first, so
 *                               a background program learns nothing; not
 *                               its program; another console), -ESRCH (pid
 *                               0, or no such program, or it has ended)
 *   CONSOLE_INTERRUPTS          Ctrl+C presses on the caller's console so
 *                               far (a counter: compare two readings);
 *                               -EPIPE once its terminal window is gone
 *   CONSOLE_FOREGROUND_SIGNAL   a2 = SIGINT, SIGTERM or SIGHUP: to the
 *                               program the caller handed the keyboard to
 *                               and everything it started (the job Ctrl+C
 *                               reaches); SIGKILL ends that program. Only
 *                               the program that handed it over (-EPERM),
 *                               -ESRCH if it has ended, -EINVAL for any
 *                               other signal
 *   CONSOLE_INTERRUPT_WATCH     a2 = a count CONSOLE_INTERRUPTS gave: a new
 *                               handle (RIGHT_READ) that SYS_HANDLE_WAIT
 *                               reports HANDLE_READABLE once the caller's
 *                               console's count is no longer a2, and
 *                               HANDLE_HUNG_UP once its terminal window is
 *                               gone - so a shell waiting for its programs
 *                               sleeps until one ends or Ctrl+C is pressed,
 *                               instead of asking 20 times a second (K1081).
 *                               It stays readable until closed: take the
 *                               new count and make a new one. A count above
 *                               INT64_MAX: -EINVAL; -EMFILE: no free handle.
 *                               An app interface addition (v1.8).
 * An agent may make none of these (docs/AGENTS.md: the console is the
 * person's; a shell run by an agent reads a pipe, not the keyboard).
 */
#define CONSOLE_LINE_MODE           (1u << 0)
#define CONSOLE_ECHO                (1u << 1)
#define CONSOLE_SIGNALS             (1u << 2)
#define CONSOLE_ENTER_CR            (1u << 3)
#define CONSOLE_MODE_FLAGS          0xfu
#define CONSOLE_MODE_DEFAULT        CONSOLE_SIGNALS
#define CONSOLE_MODE_GET            0u
#define CONSOLE_MODE_SET            1u
#define CONSOLE_MODE_SET_FLUSH      2u
#define CONSOLE_MODE_GET_TERMINAL   3u
#define CONSOLE_FOREGROUND_SET      4u
#define CONSOLE_INTERRUPTS          5u
#define CONSOLE_FOREGROUND_SIGNAL   6u
#define CONSOLE_MODE_GIVE_BACK      7u
#define CONSOLE_INTERRUPT_WATCH     9u
#define CONSOLE_MODE_DEPTH          8u
#define CONSOLE_LINE_MAX            1024u   /* longest line in line mode */
struct console_mode {
    uint32_t flags;         /* CONSOLE_LINE_MODE | CONSOLE_ECHO | ...       */
    uint8_t  min;           /* VMIN  (raw reads; 1 by default)              */
    uint8_t  time;          /* VTIME, tenths of a second (0 by default)     */
    uint8_t  depth;         /* GET: programs that set a mode, still running */
    uint8_t  reserved;      /* 0                                            */
};
_Static_assert(sizeof(struct console_mode) == 8, "struct console_mode is ABI");

/* SYS_TERMINAL_WRITE kinds. */
#define TERMINAL_INPUT_KEYS   1     /* data: struct input_event[], size in bytes */
#define TERMINAL_INPUT_TEXT   2     /* data: UTF-8 text                         */

/* SYS_SHM_MAP flags. */
#define MAP_READ        (1u << 0)
#define MAP_WRITE       (1u << 1)

/* Messages. */
#define PORT_MESSAGE_MAX   256      /* bytes of data per message              */
#define PORT_QUEUE_MAX     64       /* messages waiting before send says EAGAIN */
#define PORT_SENDER_SHARE  32       /* ...and from one process: it may fill
                                     * half, so one that keeps sending can't
                                     * keep everyone else out             */
#define PORT_KERNEL_EXTRA  8        /* places only the kernel's own messages
                                     * may take beyond PORT_QUEUE_MAX     */
#define PORT_NAME_MAX      32       /* including the terminating '\0'         */
#define NO_HANDLE          (-1)     /* "no handle attached"                   */
/* SYS_PORT_SEND: `attach` is a handle with RIGHT_TRANSFER, or NO_HANDLE
 * (then attach_rights is not looked at). attach_rights holds only
 * RIGHTS_KNOWN bits, else -EINVAL; the receiver gets those of them the
 * sender has, never RIGHT_RECEIVE. A handle number above 32 bits is
 * -EBADF. */
#define TIMEOUT_FOREVER    UINT64_MAX

/* Filled in by SYS_PORT_RECEIVE. */
struct port_message_info {
    int64_t  sender_pid;    /* who sent it                                    */
    int32_t  handle;        /* attached handle, now in YOUR table, or NO_HANDLE */
    uint32_t size;          /* bytes of data                                  */
};

/* Filled in by SYS_PORT_RECEIVE_WHO: the same, then the sender's account
 * and agent, taken by the kernel when the message was sent (a process
 * can't choose them, and they stay right after the sender has exited).
 * The kernel's own messages (sender_pid 0) say root and no agent. A
 * separate call and struct, so programs built against the 16-byte
 * port_message_info keep working. */
struct port_message_who {
    int64_t  sender_pid;
    int32_t  handle;
    uint32_t size;
    uint32_t sender_uid;
    uint32_t sender_agent;  /* 0: not an agent (security/agents.h)        */
};

/*
 * SYS_HANDLE_WAIT: one entry per handle to watch. Fill in `handle` and
 * `wanted`; the kernel fills in `ready` (which of the wanted things are
 * true now). HANDLE_HUNG_UP and HANDLE_INVALID are always reported, even
 * when not asked for: they mean waiting on that handle is pointless.
 *
 *   port, receive handle   READABLE = a message is waiting
 *                          HUNG_UP  = (never: you are the receiver)
 *   port, send handle      HUNG_UP  = its receiver is gone (closed/exited)
 *   input                  READABLE = events are waiting
 *                          HUNG_UP  = taken back (Ctrl+Alt+Backspace)
 *   display                HUNG_UP  = taken back (Ctrl+Alt+Backspace)
 *   terminal               READABLE = the shell printed something
 *                          HUNG_UP  = the shell has ended
 *   thread (abi/thread.h)  READABLE = the thread has ended
 *   pipe (abi/pipe.h)      read end: READABLE = data or end of stream,
 *                          HUNG_UP = no writer left; write end: WRITABLE =
 *                          room for PIPE_ATOMIC_MAX bytes, HUNG_UP = no reader
 *   socket (abi/socket.h)  READABLE = data, a connection to accept, or
 *                                     the end of the stream / an error
 *                          WRITABLE = room to send; a connect finished
 *                          HUNG_UP  = the connection is over
 *   sound stream           WRITABLE = a quarter of its buffer is free
 *     (abi/audio.h)
 *   Ctrl+C watch           READABLE = the console's Ctrl+C count is no
 *     (CONSOLE_INTERRUPT_WATCH)       longer the one it was made for
 *                          HUNG_UP  = its terminal window is gone (K1081)
 *   anything else          never ready (only INVALID if not a handle)
 */
struct handle_wait {
    int32_t  handle;
    uint32_t wanted;        /* HANDLE_READABLE and/or HANDLE_WRITABLE, or 0
                             * just to watch for hang-ups */
    uint32_t ready;         /* out */
    uint32_t reserved;      /* must be 0 */
};
#define HANDLE_READABLE     (1u << 0)
#define HANDLE_HUNG_UP      (1u << 1)
#define HANDLE_INVALID      (1u << 2)   /* not an open handle */
#define HANDLE_WRITABLE     (1u << 3)   /* sockets, pipes: writing won't wait */
#define HANDLE_WAIT_MAX     128         /* entries per call */

/*
 * SYS_HANDLE_WAIT's 4th argument (K239, K245): 0, or signals for the
 * wait - what a C library's ppoll, pselect, epoll_pwait and signalfd
 * need. (Before, the 4th argument was not looked at; every wrapper of
 * the call passes 0 there.)
 *
 *   HANDLE_WAIT_SET_MASK in `flags`: the thread's signal mask is `mask`
 *       for the wait, set in the same step as the wait begins, so a
 *       signal it unblocks can't slip in between (ppoll's atomic swap;
 *       SIGKILL is never blocked). When the call returns, the old mask is
 *       back - except on -EINTR: the signal that ended the wait is
 *       delivered under `mask`, and the old mask is back once its
 *       handler returns (as SIGNAL_SUSPEND).
 *   `watch`: signals whose arrival ends the wait even while they are
 *       blocked - a signal of the set pending for the thread or its
 *       program counts as something ready. It is not taken (SIGNAL_WAIT
 *       or a later unblock does that). On return, `pending` says which
 *       watched signals are pending (it is written on every return but
 *       an error); the call then returns the ready entries, possibly 0.
 *
 * With signals given, `count` may be 0 (`items` then unused): a wait for
 * a watched signal, a delivered one or the timeout. -EINVAL: unknown
 * flags or reserved not 0; -EFAULT: the struct can't be read or written.
 */
struct handle_wait_signals {
    uint64_t mask;          /* the mask during the wait (HANDLE_WAIT_SET_MASK) */
    uint64_t watch;         /* signals that end the wait, even blocked         */
    uint64_t pending;       /* out: of `watch`, those pending at the return    */
    uint32_t flags;         /* HANDLE_WAIT_SET_MASK                            */
    uint32_t reserved;      /* must be 0                                       */
};
_Static_assert(sizeof(struct handle_wait_signals) == 32, "struct handle_wait_signals is ABI");
#define HANDLE_WAIT_SET_MASK (1u << 0)

/* SYS_POWER actions. */
#define POWER_OFF           1
#define POWER_RESTART       2

/*
 * SYS_POWER_POLICY operations (src/drivers/acpi/battery.h). Who may:
 * root, and the programs of the person logged in (with nobody logged in,
 * only the session's login screen: K976); others get -EPERM. -ENODEV:
 * the power service doesn't run (no AML interpreter); -EINVAL: an unknown
 * op or value.
 *
 *   POWER_POLICY_LID (a = HWINFO_LID_SHUT_DOWN or HWINFO_LID_NOTHING)
 *       What closing the lid does. It holds for the login in force when it
 *       is set (by that person, or by root): when they log out (or someone
 *       else logs in) it goes back to shutting down, so the login screen always shuts down. The
 *       desktop sets it from [power] lid in the person's desktop.conf
 *       (Settings > Power).
 *   POWER_POLICY_BUTTON_SHOWN
 *       The power button's question is on the screen. Without this within
 *       3 s of a press (no desktop: the console, the login screen), the
 *       kernel shuts down at once, as before the question existed.
 *   POWER_POLICY_BUTTON_CANCEL
 *       The person answered "Cancel": nothing happens. (-EALREADY: there
 *       was no question.) "Shut down" and "Restart" go through initk, as
 *       any shutdown does (power() in the library).
 *   POWER_POLICY_CPU_PROFILE (a = HWINFO_PROFILE_SAVER, _BALANCED or
 *       _PERFORMANCE)
 *       The processor's power profile (src/arch/x86_64/cpu_power.h): the
 *       Speed Shift range and energy preference every processor gets. It
 *       stays until it is set again (the desktop sets it from [power]
 *       profile at every login). Works without the AML interpreter (no
 *       -ENODEV); a processor without HWP keeps its firmware's clock.
 *   POWER_POLICY_SAVER_ON_BATTERY (a = 0 or 1)
 *       1 (the default): Power saver is in force while the computer runs
 *       on its battery, whatever the profile; the chosen one comes back
 *       when the charger is plugged in. [power] saver_on_battery.
 *   POWER_POLICY_BACKLIGHT (a = 0-100, per cent)
 *       The screen's real brightness (src/drivers/backlight.h): the Intel
 *       GPU's backlight PWM when the firmware left it safely running, else
 *       the display's ACPI _BCM. Never below 5 %. -ENODEV: there is no way
 *       on this computer - the desktop then dims the picture in software.
 *       Works without the AML interpreter (the Intel way needs none).
 * Only a profile number or a per cent goes in: no program can name a
 * register.
 */
#define POWER_POLICY_LID            0u
#define POWER_POLICY_BUTTON_SHOWN   1u
#define POWER_POLICY_BUTTON_CANCEL  2u
#define POWER_POLICY_CPU_PROFILE    3u
#define POWER_POLICY_SAVER_ON_BATTERY 4u
#define POWER_POLICY_BACKLIGHT      5u

/* Filled in by SYS_SYSTEM_INFO. All sizes in bytes. */
struct system_info {
    uint64_t uptime_ms;
    /* RAM, kept apart by meaning (see src/mm/mem_stats.h): */
    uint64_t ram_reported;      /* described as RAM by the firmware's map  */
    uint64_t ram_managed;       /* handed out by the kernel's page allocator */
    uint64_t ram_available;     /* managed and free right now              */
    uint64_t ram_peak_used;     /* the most managed RAM in use at once     */
    uint64_t ram_reserved;      /* RAM never managed: kernel, firmware, broken */
    uint64_t kernel_heap;       /* the kernel's own allocations           */
    uint64_t kernel_heap_peak;
    uint64_t own_memory;        /* the calling program's private memory   */
    uint32_t processes;         /* programs running                       */
    uint32_t log_warnings;      /* kernel log problems since boot         */
    uint32_t log_failures;
    uint32_t reserved;          /* 0                                      */
};

/*
 * Filled in by SYS_PROCESS_LIST: one entry per program, running or
 * finished-but-not-yet-collected ("zombie"), in increasing pid order.
 * Every field has a fixed size, so the layout is the same for every
 * compiler (checked below): the kernel and programs must agree on it
 * byte for byte.
 */
struct process_entry {
    int64_t  pid;
    int64_t  parent_pid;            /* 0 = started by the kernel, or its parent ended */
    char     name[64];              /* PROGRAM_NAME_MAX, '\0'-terminated  */
    uint32_t state;                 /* PROCESS_ENTRY_RUNNING / _FINISHED   */
    int32_t  exit_code;             /* FINISHED only (EXIT_KILLED, ...)    */
    uint64_t memory_bytes;          /* private memory: image, stack, heap  */
    uint32_t handles;               /* open handles                        */
    uint32_t threads;               /* its threads now (SYS_THREAD); 0 when finished */
    uint64_t cpu_time_ms;           /* CPU time used, all its life         */
    uint64_t start_ms;              /* uptime (SYS_UPTIME) when it started */
    uint32_t flags;                 /* PROCESS_ENTRY_* below               */
    uint32_t uid;                   /* the user it runs as (proc/cred.h)   */
};
#define PROCESS_ENTRY_RUNNING    0u
#define PROCESS_ENTRY_FINISHED   1u
#define PROCESS_ENTRY_SYSTEM     (1u << 0)  /* flags: loaded from /bin (the boot image) */
#define PROCESS_ENTRY_FOREGROUND (1u << 1)  /* flags: owns the keyboard (or its ancestor does) */
#define PROCESS_ENTRY_SUSPENDED  (1u << 2)  /* flags: stopped by SCHED_SUSPEND */
#define PROCESS_ENTRY_SERVICE    (1u << 3)  /* flags: a system service: started by process 1,
                                             * or by a service that is not the session
                                             * manager (docs/SERVICES.md section 3) */
#define PROCESS_ENTRY_INIT       (1u << 4)  /* flags: it is process 1 (initk)    */
/* flags bits 8-9: its priority (PRIORITY_* in abi/thread.h). */
#define PROCESS_ENTRY_PRIORITY_SHIFT 8
#define PROCESS_ENTRY_PRIORITY(flags) (((flags) >> PROCESS_ENTRY_PRIORITY_SHIFT) & 3u)
/* There are never more programs than this (finished ones included), so a
 * buffer of PROCESS_LIST_MAX entries always receives the whole list. */
#define PROCESS_LIST_MAX         256
_Static_assert(sizeof(struct process_entry) == 128, "struct process_entry is ABI");

/* A user account (SYS_IDENTITY, SYS_ACCOUNT_LIST). */
#define ACCOUNT_NAME_MAX 32
struct account_entry {
    uint32_t uid;
    uint32_t gid;                   /* its group                            */
    char     name[ACCOUNT_NAME_MAX];        /* "root", "user"               */
    char     group[ACCOUNT_NAME_MAX];       /* "root", "users"              */
    char     description[64];       /* "The administrator", ...             */
};
#define ACCOUNT_LIST_MAX 16
_Static_assert(sizeof(struct account_entry) == 136, "struct account_entry is ABI");

/*
 * SYS_ACCOUNT (G8d stage 4): what the kernel shell's `users` and
 * `passwd NAME` did, for the programs `users` and `passwd` and for
 * Settings. Root only (-EPERM), never an agent (-EACCES; an agent is
 * never root either). Each change is in the security log (accountk
 * writes it). The request is copied once; its password is wiped in the
 * kernel's copy as soon as it was used.
 *
 *   ACCOUNT_CREATE        name, password -> the new uid. Its home,
 *                         /home/NAME, is made too (if that fails the
 *                         account stays, and the home is made at its first
 *                         login: ACCOUNT_STATUS_HOME_LATER in `out`, a
 *                         uint32_t, when out_size >= 4). -EINVAL: not a
 *                         name (abi rules: 1-31 of a-z 0-9 _ -, starting
 *                         with a letter or _, not a reserved one) or not a
 *                         password (1-128 bytes, no control characters);
 *                         -EEXIST; -ENOSPC (ACCOUNT_LIST_MAX accounts);
 *                         -EROFS (the store can't be written)
 *   ACCOUNT_DELETE        name; flags ACCOUNT_DELETE_HOME deletes its home
 *                         too, else root keeps its files as /home/NAME.old.
 *                         0 once the account is gone; `out` (NULL, or a
 *                         struct account_deleted) then says what became of
 *                         its home - an error there does not bring the
 *                         account back. -EPERM for root itself; -EBUSY
 *                         while NAME is logged in; -ENOENT; -EINVAL for an
 *                         `out` smaller than the struct
 *   ACCOUNT_SET_PASSWORD  name, password -> 0. -ENOENT; -EINVAL. (Root
 *                         sets anyone's without the old one; a person
 *                         changes their own with SYS_LOGIN's LOGIN_PASSWORD.)
 *   ACCOUNT_STATUS        request NULL; `out` a struct account_status.
 *                         Anyone may ask (not root only); the built-in
 *                         password flag is given to root alone.
 */
#define ACCOUNT_CREATE        1u
#define ACCOUNT_DELETE        2u
#define ACCOUNT_SET_PASSWORD  3u
#define ACCOUNT_STATUS        4u
#define ACCOUNT_DELETE_HOME   (1u << 0)     /* account_request.flags */
#define ACCOUNT_STATUS_HOME_LATER (1u << 0) /* ACCOUNT_CREATE's out  */
#define ACCOUNT_REQUEST_PASSWORD_MAX 129    /* with its '\0'         */
struct account_request {
    char     name[ACCOUNT_NAME_MAX];                /* '\0'-terminated  */
    char     password[ACCOUNT_REQUEST_PASSWORD_MAX]; /* '\0'-terminated */
    uint8_t  reserved[3];                           /* 0                */
    uint32_t flags;                                 /* ACCOUNT_DELETE_* */
};
_Static_assert(sizeof(struct account_request) == 168, "struct account_request is ABI");

struct account_deleted {
    int32_t  home_error;            /* 0, or why the home could not be
                                     * deleted or kept (-errno)             */
    uint32_t reserved;
    char     kept[256];             /* where root keeps its files, or ""    */
};
_Static_assert(sizeof(struct account_deleted) == 264, "struct account_deleted is ABI");

#define ACCOUNT_STATUS_PERSISTENT       (1u << 0)   /* on a system disk         */
#define ACCOUNT_STATUS_HOMES_KEPT       (1u << 1)   /* homes on a disk          */
#define ACCOUNT_STATUS_ROOT_DEFAULT     (1u << 2)   /* root has "toor" (root asks) */
struct account_status {
    uint32_t flags;                 /* ACCOUNT_STATUS_*                     */
    uint32_t reserved;
    char     homes[256];            /* where the homes are kept, or ""      */
};
_Static_assert(sizeof(struct account_status) == 264, "struct account_status is ABI");

/*
 * Filled in by SYS_CPU_STATS: one entry per processor that schedules
 * threads. The counters only ever grow; utilisation over an interval is
 *
 *     busy % = 100 * (1 - (idle2 - idle1) / (total2 - total1))
 *
 * from two samples - which is how a task manager shows "now" rather than
 * an average since boot. Both counters count the SAME timer interrupts of
 * that processor (each one is charged to whatever ran when it came), so
 * idle_ticks <= total_ticks always holds in one sample.
 */
struct cpu_stats {
    uint32_t index;                 /* 0 = the boot processor, then 1, 2, ... */
    uint32_t apic_id;               /* its interrupt controller's id          */
    uint64_t total_ticks;           /* timer ticks since it began scheduling  */
    uint64_t idle_ticks;            /* of those, ticks with nothing to run    */
    uint64_t online_ms;             /* uptime when it began scheduling        */
    uint32_t ticks_per_second;      /* nominal rate of those ticks            */
    uint32_t reserved;              /* 0                                      */
};
#define CPU_STATS_MAX            64     /* = the kernel's MAX_CPUS            */
_Static_assert(sizeof(struct cpu_stats) == 40, "struct cpu_stats is ABI");

/* SYS_WAIT flags. */
#define WAIT_NO_HANG        (1u << 0)   /* don't wait: -EAGAIN if still running */

/* Limits. */
#define SPAWN_MAX_ARGS        32
#define SPAWN_MAX_ARG_BYTES   4096  /* all argument strings together          */
#define SPAWN_MAX_ENV         256   /* environment strings (abi/process.h)     */
#define SPAWN_MAX_ENV_BYTES   16384 /* all environment strings together        */
#define PROGRAM_NAME_MAX      64
_Static_assert(sizeof(((struct process_entry *)0)->name) == PROGRAM_NAME_MAX,
               "process_entry.name holds a whole program name");

/*
 * Exit codes chosen by the KERNEL, for processes that didn't exit by
 * themselves. Normal programs use 0..255.
 */
#define EXIT_KILLED            (-1000)                  /* SYS_KILL / `kill`  */
#define EXIT_CRASHED(vector)   (-1100 - (int)(vector))  /* CPU exception      */
#define EXIT_IS_CRASH(code)    ((code) <= -1100 && (code) > -1132)
#define EXIT_CRASH_VECTOR(code) (-(code) - 1100)
/* EXIT_SIGNALED(n) = -1200 - n (-1201..-1264): ended by signal n's default
 * action (abi/signal.h, which also says when EXIT_KILLED is used instead). */

#endif

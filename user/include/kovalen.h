/*
 * kovalen.h - the Kovalen user library: everything a program can use.
 *
 * A user program can't call kernel functions: it runs in ring 3, in its own
 * address space, and the kernel's code isn't even mapped for it. All it can
 * do is execute the `syscall` instruction (see abi/syscall.h). This library
 * wraps those calls in ordinary C functions, and adds the comforts every C
 * program expects: printf, malloc, string functions.
 *
 * Programs include only this file. It pulls in:
 *   abi/syscall.h    call numbers, rights, limits (shared with the kernel)
 *   abi/file.h       file open flags, file_info, file_entry, fs_info
 *   abi/errno.h      error numbers, and error_name() to describe one
 *   abi/exceptions.h CPU exception names (why a child crashed)
 *   abi/display.h    the screen, for graphical programs
 *   abi/log.h        the kernel log: program_log() below
 *   lib/string.h     memcpy, strlen, ... (the kernel's own implementation,
 *                    compiled a second time for user mode)
 *
 * ERRORS
 * Like the kernel (and Linux's raw system calls), every function that can
 * fail returns a NEGATIVE error code: -ENOMEM, -EFAULT, ... There is no
 * global errno. error_name(-result) turns one into text.
 *
 * BUILT WITH MUSL (docs/MUSL.md, "Windows, drawing and sound")
 * A program built with Kovalen's musl (tools/kovalen-musl-gcc) may include
 * this file too, to open windows (wm/wm.h), draw (gfx/, look/) and play
 * sound: the libraries are compiled a second time against musl, into
 * build/musl/lib/libkovalen-musl.a. Then KOVALEN_MUSL is defined (by the
 * build, or here when musl's <stdint.h> is recognised) and this file
 * changes in one way: the C library's own part - exit, getpid, kill,
 * chdir, getcwd, printf and the rest of stdio, malloc, assert - is musl's
 * (<stdio.h>, <stdlib.h>, <string.h>, <unistd.h>, <assert.h> are included
 * instead), and what only user/lib's own start-up can do is left out:
 * user/lib's threads, mutexes and condition variables (use pthreads), its
 * signal handlers and masks (use sigaction and sigprocmask), readline and
 * the malloc statistics. Every system call wrapper stays as it is: a
 * handle, a port, shared memory or a sound stream works exactly as in a
 * native program (musl's descriptors are a table of its own beside the
 * handles, docs/MUSL.md section 5.2). Functions in parts of user/lib that
 * the bridge doesn't carry (power, the sockets helpers, ...) are declared
 * but missing at link time.
 */
#ifndef KOVALEN_H
#define KOVALEN_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdarg.h>
/* musl's <stdint.h> defines __DEFINED_int8_t (bits/alltypes.h); the
 * compiler's own, which user/lib programs get, does not. */
#if !defined(KOVALEN_MUSL) && defined(__DEFINED_int8_t)
#define KOVALEN_MUSL 1
#endif
#ifdef KOVALEN_MUSL
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <assert.h>
#endif
#include "abi/syscall.h"
#include "abi/file.h"
#include "abi/input.h"
#include "abi/display.h"
#include "abi/net.h"
#include "abi/thread.h"
#include "abi/clock.h"
#include "abi/signal.h"
#include "abi/pipe.h"
#include "abi/memory.h"
#include "abi/socket.h"
#include "abi/volume.h"
#include "abi/disk.h"
#include "abi/stats.h"
#include "abi/hwinfo.h"
#include "abi/process.h"
#include "abi/log.h"
#include "abi/session.h"
#include "abi/errno.h"
#include "abi/exceptions.h"
#include "lib/errno.h"         /* error_name() */
#include "lib/string.h"

/* ---------------------------------------------------------------------------
 * The raw system call. The `syscall` instruction overwrites rcx (with the
 * return address) and r11 (with the flags), so they are listed as
 * clobbered; "memory" tells the compiler the kernel may read and write any
 * memory we passed pointers to, so it must not cache values in registers
 * across the call.
 * ------------------------------------------------------------------------- */
static inline int64_t syscall5(uint64_t number, uint64_t a1, uint64_t a2, uint64_t a3,
                               uint64_t a4, uint64_t a5)
{
    int64_t result;
    register uint64_t r10 __asm__("r10") = a4;
    register uint64_t r8 __asm__("r8") = a5;
    __asm__ volatile ("syscall"
                      : "=a"(result)
                      : "a"(number), "D"(a1), "S"(a2), "d"(a3), "r"(r10), "r"(r8)
                      : "rcx", "r11", "memory");
    return result;
}
#define syscall0(n)                 syscall5((n), 0, 0, 0, 0, 0)
#define syscall1(n, a)              syscall5((n), (uint64_t)(a), 0, 0, 0, 0)
#define syscall2(n, a, b)           syscall5((n), (uint64_t)(a), (uint64_t)(b), 0, 0, 0)
#define syscall3(n, a, b, c)        syscall5((n), (uint64_t)(a), (uint64_t)(b), (uint64_t)(c), 0, 0)
#define syscall4(n, a, b, c, d)     syscall5((n), (uint64_t)(a), (uint64_t)(b), (uint64_t)(c), (uint64_t)(d), 0)

/* ---------------------------------------------------------------------------
 * Typed wrappers, one per system call. The comments in abi/syscall.h say
 * what each one does and returns.
 * ------------------------------------------------------------------------- */
#ifndef KOVALEN_MUSL
__attribute__((noreturn)) void exit(int code);
#endif

static inline long console_write(const char *text, size_t length)
{ return syscall2(SYS_CONSOLE_WRITE, text, length); }
static inline long console_read(char *buffer, size_t capacity)
{ return syscall2(SYS_CONSOLE_READ, buffer, capacity); }
/* The same, waiting at most `timeout_ms` (0: just look); 0 if nothing
 * was typed in time. */
static inline long console_read_timeout(char *buffer, size_t capacity, uint64_t timeout_ms)
{ return syscall4(SYS_CONSOLE_READ, buffer, capacity, CONSOLE_READ_TIMEOUT, timeout_ms); }
/* How the console reads keys (abi/syscall.h, SYS_CONSOLE_MODE): get it,
 * or set it (CONSOLE_MODE_SET / _SET_FLUSH; the kernel puts the one
 * before back when this program ends). */
static inline int console_mode(unsigned op, struct console_mode *mode)
{ return (int)syscall3(SYS_CONSOLE_MODE, op, mode, 0); }
/* The mode of the terminal window `handle` (SYS_TERMINAL_OPEN). */
static inline int terminal_mode(int handle, struct console_mode *mode)
{ return (int)syscall3(SYS_CONSOLE_MODE, CONSOLE_MODE_GET_TERMINAL, mode, handle); }
static inline int sleep_ms(uint64_t milliseconds)
{ return (int)syscall1(SYS_SLEEP, milliseconds); }
/* SYS_CLOCK (abi/clock.h): clocks in ns and precise sleeps. clock is a
 * CLOCK_ID_*; 0 or a negative error. clock_sleep_ns: flags 0 = sleep for
 * `ns`, CLOCK_SLEEP_ABSOLUTE = until that moment on the clock; on -EINTR a
 * relative sleep leaves the rest in *remaining (if not NULL). */
static inline int clock_get_ns(uint32_t clock, uint64_t *now)
{ return (int)syscall3(SYS_CLOCK, CLOCK_OP_GET, clock, now); }
static inline int clock_resolution_ns(uint32_t clock, uint64_t *resolution)
{ return (int)syscall3(SYS_CLOCK, CLOCK_OP_RESOLUTION, clock, resolution); }
static inline int clock_sleep_ns(uint32_t clock, uint32_t flags, uint64_t ns, uint64_t *remaining)
{ return (int)syscall5(SYS_CLOCK, CLOCK_OP_SLEEP, clock, flags, ns, (uint64_t)remaining); }
/* The monotonic clock in ns (0 cannot happen after boot). */
static inline uint64_t uptime_ns(void)
{ uint64_t now = 0; clock_get_ns(CLOCK_ID_MONOTONIC, &now); return now; }
/* Root: set the wall clock and the clock chip (Unix seconds, local time). */
static inline int clock_set_seconds(int64_t seconds)
{ return (int)syscall3(SYS_CLOCK, CLOCK_OP_SET, CLOCK_ID_REALTIME, (uint64_t)seconds); }
static inline int clock_zone(struct clock_zone *out)
{ return (int)syscall2(SYS_CLOCK, CLOCK_OP_ZONE, out); }
/* Root: choose the time zone (the clock moves by the difference). */
static inline int clock_set_zone(const struct clock_zone *zone)
{ return (int)syscall2(SYS_CLOCK, CLOCK_OP_SET_ZONE, zone); }
static inline uint64_t uptime_ms(void)
{ return (uint64_t)syscall0(SYS_UPTIME); }
static inline int unix_time(int64_t *seconds)
{ return (int)syscall1(SYS_TIME, seconds); }
#ifndef KOVALEN_MUSL                    /* musl's: <unistd.h>, <signal.h> */
static inline int64_t getpid(void)
{ return syscall0(SYS_GETPID); }
#endif
static inline int64_t spawn(const char *program, const char *const *argv, size_t argc)
{ return syscall3(SYS_SPAWN, program, argv, argc); }
static inline int64_t wait_child(int64_t pid, int *exit_code)
{ return syscall2(SYS_WAIT, pid, exit_code); }
/* The same, but don't wait: -EAGAIN if the child is still running. */
static inline int64_t wait_child_no_hang(int64_t pid, int *exit_code)
{ return syscall3(SYS_WAIT, pid, exit_code, WAIT_NO_HANG); }
#ifndef KOVALEN_MUSL
static inline int kill(int64_t pid)
{ return (int)syscall1(SYS_KILL, pid); }
#endif
static inline void yield(void)
{ syscall0(SYS_YIELD); }
static inline void *memory_map(size_t bytes, int *error)
{
    int64_t r = syscall1(SYS_MEMORY_MAP, bytes);
    if (error)
        *error = r < 0 ? (int)r : 0;
    return r < 0 ? NULL : (void *)r;
}
static inline int memory_unmap(void *address)
{ return (int)syscall1(SYS_MEMORY_UNMAP, address); }
/* SYS_MEMORY (abi/memory.h): what mmap, munmap, mprotect, msync and
 * madvise are built on. memory_map_ex returns the address, or NULL with
 * *error set; `handle` and `offset` are for file mappings. */
static inline void *memory_map_ex(void *hint, size_t length, uint32_t protection,
                                  uint32_t flags, int handle, uint64_t offset, int *error)
{
    struct memory_map_request request = {
        .address = (uint64_t)(uintptr_t)hint, .length = length, .protection = protection,
        .flags = flags, .handle = handle, .offset = offset,
    };
    int64_t r = syscall2(SYS_MEMORY, MEMORY_MAP, &request);
    if (error)
        *error = r < 0 ? (int)r : 0;
    return r < 0 ? NULL : (void *)r;
}
static inline int memory_unmap_range(void *address, size_t length)
{ return (int)syscall3(SYS_MEMORY, MEMORY_UNMAP, address, length); }
static inline int memory_protect(void *address, size_t length, uint32_t protection)
{ return (int)syscall4(SYS_MEMORY, MEMORY_PROTECT, address, length, protection); }
static inline int memory_sync(void *address, size_t length, uint32_t flags)
{ return (int)syscall4(SYS_MEMORY, MEMORY_SYNC, address, length, flags); }
static inline int memory_advise(void *address, size_t length, uint32_t advice)
{ return (int)syscall4(SYS_MEMORY, MEMORY_ADVISE, address, length, advice); }
static inline int handle_close(int handle)
{ return (int)syscall1(SYS_HANDLE_CLOSE, handle); }
static inline int shm_create(size_t bytes)
{ return (int)syscall1(SYS_SHM_CREATE, bytes); }
/* How many bytes shared memory `handle` holds (whole pages: what shm_map
 * maps), or -EBADF if it is not shared memory (abi/memory.h). */
static inline long shm_size(int handle)
{ return (long)syscall2(SYS_MEMORY, MEMORY_SHM_SIZE, handle); }
/* Map shared memory. Returns the address, or NULL with *error set. */
static inline void *shm_map(int handle, unsigned map_flags, int *error)
{
    int64_t r = syscall2(SYS_SHM_MAP, handle, map_flags);
    if (error)
        *error = r < 0 ? (int)r : 0;
    return r < 0 ? NULL : (void *)r;
}
static inline int port_create(void)
{ return (int)syscall0(SYS_PORT_CREATE); }
static inline int port_publish(int port, const char *name)
{ return (int)syscall2(SYS_PORT_PUBLISH, port, name); }
static inline int port_lookup(const char *name)
{ return (int)syscall1(SYS_PORT_LOOKUP, name); }
/* Send `size` bytes; optionally attach a handle (NO_HANDLE for none),
 * passing on at most `attach_rights`. */
static inline int port_send(int port, const void *data, size_t size, int attach,
                            unsigned attach_rights)
{ return (int)syscall5(SYS_PORT_SEND, (uint64_t)port, (uint64_t)data, size, (uint64_t)(int64_t)attach,
                       attach_rights); }
/* Wait for a message (timeout 0: don't wait; TIMEOUT_FOREVER: no limit).
 * Returns its size; *info says who sent it and which handle came with it. */
static inline long port_receive(int port, void *buffer, size_t capacity,
                                struct port_message_info *info, uint64_t timeout_ms)
{ return syscall5(SYS_PORT_RECEIVE, (uint64_t)port, (uint64_t)buffer, capacity,
                  (uint64_t)info, timeout_ms); }
/* The same, and *info also says which account and agent sent it (taken by
 * the kernel; decide by these, not by the pid). */
static inline long port_receive_who(int port, void *buffer, size_t capacity,
                                    struct port_message_who *info, uint64_t timeout_ms)
{ return syscall5(SYS_PORT_RECEIVE_WHO, (uint64_t)port, (uint64_t)buffer, capacity,
                  (uint64_t)info, timeout_ms); }

/* ---------------------------------------------------------------------------
 * Files and directories. Paths can be absolute ("/disk/notes.txt") or
 * relative to the working directory ("notes.txt", "../x"). An open file is
 * a handle: close it with handle_close().
 * ------------------------------------------------------------------------- */
/* Open with FILE_READ and/or FILE_WRITE, plus FILE_CREATE, FILE_TRUNCATE,
 * FILE_APPEND, FILE_EXCLUSIVE, FILE_DIRECTORY. Returns a handle. */
static inline int file_open(const char *path, unsigned flags)
{ return (int)syscall2(SYS_FILE_OPEN, path, flags); }
static inline long file_read(int handle, void *buffer, size_t size)
{ return syscall3(SYS_FILE_READ, (uint64_t)handle, buffer, size); }
static inline long file_write(int handle, const void *data, size_t size)
{ return syscall3(SYS_FILE_WRITE, (uint64_t)handle, data, size); }
/* whence: SEEK_SET, SEEK_CUR or SEEK_END. Returns the new position. */
static inline int64_t file_seek(int handle, int64_t offset, int whence)
{ return syscall3(SYS_FILE_SEEK, (uint64_t)handle, (uint64_t)offset, (uint64_t)whence); }
static inline int file_truncate(int handle, uint64_t size)
{ return (int)syscall2(SYS_FILE_TRUNCATE, (uint64_t)handle, size); }
static inline int file_fstat(int handle, struct file_info *out)
{ return (int)syscall2(SYS_FILE_FSTAT, (uint64_t)handle, out); }
/* fsync: this one file's (or folder's) data and what describes it on
 * the disk before it returns - not the whole volume's (fs_sync_path).
 * -EIO when it did not all reach the disk. What a saver calls before it
 * renames a new file over an old one. */
static inline int file_sync(int handle)
{ return (int)syscall1(SYS_FILE_SYNC, (uint64_t)handle); }
/* The next entry of a directory opened with FILE_READ | FILE_DIRECTORY:
 * 1 (filled in), 0 at the end, or an error. */
static inline int dir_read(int handle, struct file_entry *out)
{ return (int)syscall2(SYS_DIR_READ, (uint64_t)handle, out); }
static inline int file_stat(const char *path, struct file_info *out)
{ return (int)syscall2(SYS_FILE_STAT, path, out); }
static inline int dir_create(const char *path)
{ return (int)syscall1(SYS_DIR_CREATE, path); }
/* A folder that is 0700 from the first moment (FILE_PRIVATE, K1459): no
 * one else can list it before its owner widens it. A volume that keeps
 * no modes (FAT, exFAT) makes it as dir_create does. */
static inline int dir_create_private(const char *path)
{ return (int)syscall2(SYS_DIR_CREATE, path, FILE_PRIVATE); }
static inline int file_delete(const char *path)
{ return (int)syscall1(SYS_FILE_DELETE, path); }
static inline int dir_delete(const char *path)
{ return (int)syscall1(SYS_DIR_DELETE, path); }
static inline int file_rename(const char *from, const char *to)
{ return (int)syscall2(SYS_RENAME, from, to); }
/* The file `from` takes the place of the file `to` in one step a power
 * cut can't leave half done (SYS_FILE_REPLACE): afterwards `to` names the
 * whole old file or the whole new one. `to` not there: a rename. Sync
 * `from` first (file_sync) - or let file_save_atomic do it all. */
static inline int file_replace(const char *from, const char *to)
{ return (int)syscall2(SYS_FILE_REPLACE, from, to); }
/* The same with FILE_REPLACE_* flags: NOFOLLOW refuses a link as `to`
 * (-ELOOP); EXPECT (with `expect`) replaces only while `to` still has
 * that size and time (-ESTALE otherwise). Nothing changes on a refusal. */
/* Confined lookups (K3, abi/file.h BENEATH): `path` below the open folder
 * `base` (opened FILE_READ) and never out of it (-EXDEV). */
#define KV_BENEATH(op, base, path, a, b) \
    ((int)syscall5(SYS_FILE_BENEATH, (op), (uint64_t)(int64_t)(base), \
                   (uint64_t)(uintptr_t)(path), (uint64_t)(a), (uint64_t)(b)))
static inline int file_open_beneath(int base, const char *path, unsigned flags)
{ return KV_BENEATH(FILE_BENEATH_OPEN, base, path, flags, 0); }
/* The same, but the file reached must be the one `same_as` is open on
 * (-ESTALE otherwise; K811). */
static inline int file_open_beneath_same(int base, const char *path, unsigned flags, int same_as)
{ return KV_BENEATH(FILE_BENEATH_OPEN, base, path, flags | FILE_SAME_AS, (unsigned)same_as); }
static inline int file_stat_beneath(int base, const char *path, bool follow,
                                    struct file_info *out)
{ return KV_BENEATH(FILE_BENEATH_STAT, base, path, (uintptr_t)out, follow ? 1 : 0); }
static inline int file_details_beneath(int base, const char *path, bool follow,
                                       struct file_details *out)
{ return KV_BENEATH(FILE_BENEATH_DETAILS, base, path, (uintptr_t)out, follow ? 1 : 0); }
static inline int dir_create_beneath(int base, const char *path)
{ return KV_BENEATH(FILE_BENEATH_MKDIR, base, path, 0, 0); }
static inline int dir_create_beneath_private(int base, const char *path)
{ return KV_BENEATH(FILE_BENEATH_MKDIR, base, path, FILE_PRIVATE, 0); }
static inline int file_delete_beneath(int base, const char *path)
{ return KV_BENEATH(FILE_BENEATH_UNLINK, base, path, 0, 0); }
static inline int dir_delete_beneath(int base, const char *path)
{ return KV_BENEATH(FILE_BENEATH_RMDIR, base, path, 0, 0); }
static inline int file_rename_beneath(int base, const char *from, const char *to)
{ return KV_BENEATH(FILE_BENEATH_RENAME, base, from, (uintptr_t)to, 0); }
/* K820: delete or rename `path` only while it is still the file `expect`
 * describes, judged by the kernel with the change (-ESTALE: it changed). */
static inline int file_delete_beneath_known(int base, const char *path,
                                            const struct file_replace_expect *expect)
{ return KV_BENEATH(FILE_BENEATH_UNLINK, base, path, 0, (uintptr_t)expect); }
/* K1453: remove `path` only while it is still a link whose target is
 * expect->size bytes long (-ESTALE for anything else, or gone). */
static inline int file_delete_beneath_link(int base, const char *path,
                                           const struct file_replace_expect *expect)
{ return KV_BENEATH(FILE_BENEATH_UNLINK, base, path, FILE_UNLINK_LINK, (uintptr_t)expect); }
static inline int file_rename_beneath_known(int base, const char *from, const char *to,
                                            const struct file_replace_expect *expect)
{ return KV_BENEATH(FILE_BENEATH_RENAME, base, from, (uintptr_t)to, (uintptr_t)expect); }
static inline int file_replace_beneath(int base, const char *from, const char *to,
                                       const struct file_replace_expect *expect)
{ return KV_BENEATH(FILE_BENEATH_REPLACE, base, from, (uintptr_t)to, (uintptr_t)expect); }
static inline int file_symlink_beneath(int base, const char *path, const char *target)
{ return KV_BENEATH(FILE_BENEATH_SYMLINK, base, path, (uintptr_t)target, 0); }
static inline long file_readlink_beneath(int base, const char *path, char *out, size_t size)
{ return KV_BENEATH(FILE_BENEATH_READLINK, base, path, (uintptr_t)out, size); }
static inline int file_chmod_beneath(int base, const char *path, uint32_t mode)
{ return KV_BENEATH(FILE_BENEATH_CHMOD, base, path, mode, 0); }
/* Root: give `path` (not a link: -ELOOP) to uid and gid (audit 14). */
static inline int file_chown_beneath(int base, const char *path, uint32_t uid, uint32_t gid)
{ return KV_BENEATH(FILE_BENEATH_CHOWN, base, path, uid, gid); }
/* The owner (root only) and mode of `path`, only if it is the very file
 * `held` is open on (else -ESTALE; a link: -ELOOP): a saver settles its
 * still-open temporary with it (FILE_BENEATH_RIGHTS; FILE_RIGHTS_KEEP in
 * a field leaves that part). */
static inline int file_rights_beneath(int base, const char *path, int held,
                                      const struct file_rights *rights)
{ return KV_BENEATH(FILE_BENEATH_RIGHTS, base, path, (uintptr_t)rights, (uint64_t)held); }
static inline int file_replace_ex(const char *from, const char *to, unsigned flags,
                                  const struct file_replace_expect *expect)
{ return (int)syscall4(SYS_FILE_REPLACE, from, to, flags, expect); }
/* Links (abi/file.h, LINKS). A symbolic link at `path` holding the text
 * `target` (absolute, or relative to the link's folder); -EPERM on a file
 * system without links (FAT, exFAT). */
static inline int file_symlink(const char *target, const char *path)
{ return (int)syscall3(SYS_LINK, LINK_SYMLINK, target, path); }
/* The target of the link at `path`, with a '\0'; returns its length.
 * -EINVAL: not a link; -ERANGE: `capacity` too small (FILE_PATH_MAX is
 * always enough). */
static inline long file_readlink(const char *path, char *buffer, size_t capacity)
{ return syscall4(SYS_LINK, LINK_READ, path, buffer, capacity); }
/* A second name `path` for the file `existing` (a hard link): files only,
 * on the same file system (-EXDEV), one you own or may read and write. */
static inline int file_link(const char *existing, const char *path)
{ return (int)syscall3(SYS_LINK, LINK_HARD, existing, path); }
/* Like file_stat, but a link is described itself (FILE_TYPE_LINK). */
static inline int file_lstat(const char *path, struct file_info *out)
{ return (int)syscall3(SYS_LINK, LINK_LSTAT, path, out); }
/* Write everything still cached to the disks. */
static inline int fs_sync(void)
{ return (int)syscall1(SYS_FS_SYNC, 0); }
/* Only the filesystem `path` is on; -EIO when its data did not all reach
 * the disk - what a program that must know its file is safe checks. */
static inline int fs_sync_path(const char *path)
{ return (int)syscall1(SYS_FS_SYNC, path); }
static inline int fs_info(const char *path, struct fs_info *out)
{ return (int)syscall2(SYS_FS_INFO, path, out); }
#ifndef KOVALEN_MUSL                    /* musl's: <unistd.h> */
static inline int chdir(const char *path)
{ return (int)syscall1(SYS_CHDIR, path); }
/* Copy the working directory; returns its length. */
static inline long getcwd(char *buffer, size_t capacity)
{ return syscall2(SYS_GETCWD, buffer, capacity); }
#endif

/* ---------------------------------------------------------------------------
 * Saving a file safely (user/lib/safesave.c; docs/SAFE_SAVING.md). The
 * new content goes into a new file next to the old one (PATH.kvsave-N),
 * private (0600) while it is written, is synced (file_sync), gets the old
 * file's permissions (and, saved by root, its owner and group) and then
 * takes the old one's place with file_replace. A failure at any step leaves the
 * old file as it was; a power cut at any moment leaves PATH holding the
 * whole old file or the whole new one - on FAT32, exFAT and ext4 alike.
 * ------------------------------------------------------------------------- */
struct file_save {
    int  handle;                        /* write the new content here    */
    bool replacing;                     /* PATH was there                */
    uint32_t mode;                      /* ... with these permissions
                                         * (0 before commit: keep the
                                         * mode set on `temp`)           */
    uint32_t uid, gid;                  /* ... this owner and group      */
    char path[FILE_PATH_MAX];
    char temp[FILE_PATH_MAX];
};
/* Start saving `path`: the new file is made (-EISDIR if path is a folder;
 * -EACCES if it is a read-only file). Then write to s->handle (or with
 * file_save_write) and end with file_save_commit or file_save_abort. */
int  file_save_begin(struct file_save *s, const char *path);
/* All `size` bytes, however many writes it takes. */
int  file_save_write(struct file_save *s, const void *data, size_t size);
/* Sync, close, replace. 0: saved and on the disk. An error: the old file
 * is untouched and the new one gone. Either way `s` is finished. */
int  file_save_commit(struct file_save *s);
/* Give up: the new file goes, the old one stays. */
void file_save_abort(struct file_save *s);
/* file_save_commit in two halves, for a caller that must do something
 * between "the new file is whole on the disk" and "it has the name" (mv
 * across volumes deletes the original there: audit 16, H1). seal: sync,
 * rights, close - an error deletes the new file (`s` finished). Then
 * put_in_place: the new file takes PATH's place (0, `s` finished), or an
 * error with the whole new file still at s->temp - kept, for the caller
 * to name or file_save_abort. */
int  file_save_seal(struct file_save *s);
int  file_save_put_in_place(struct file_save *s);
/* The whole job for content in memory. */
int  file_save_atomic(const char *path, const void *data, size_t size);
/* Self-tests: make the next commit fail at a step (FILE_SAVE_FAIL_SYNC,
 * FILE_SAVE_FAIL_REPLACE, FILE_SAVE_FAIL_RIGHTS: setting the mode or
 * owner) with -EIO, as a disk would; reset after use. */
#define FILE_SAVE_FAIL_SYNC    1
#define FILE_SAVE_FAIL_REPLACE 2
#define FILE_SAVE_FAIL_RIGHTS  3
extern int file_save_fail_step;

/* File locks (abi/file.h, FILE LOCKS): advisory, held by the OPEN (this
 * handle and its copies) until unlocked or closed. type FILE_LOCK_SHARED
 * (needs FILE_READ) or FILE_LOCK_EXCLUSIVE (needs FILE_WRITE); bytes
 * [start, start + length), length 0 = to the end and beyond, so (0, 0) is
 * the whole file, as flock() locks it. */
static inline int file_lock_call(uint32_t op, int handle, struct file_lock *lock,
                                 uint64_t timeout_ms)
{ return (int)syscall4(SYS_LOCK, op, (uint64_t)handle, lock, timeout_ms); }
/* At once, or -EAGAIN if another open holds a lock in the way. */
static inline int file_lock_try(int handle, uint32_t type, uint64_t start, uint64_t length)
{
    struct file_lock lock = { type, 0, start, length, 0 };
    return file_lock_call(FILE_LOCK_TRY, handle, &lock, 0);
}
/* Wait for it, at most timeout_ms (0: as long as it takes): -ETIMEDOUT,
 * -EINTR (a signal, Ctrl+C), -EDEADLK. */
static inline int file_lock_wait(int handle, uint32_t type, uint64_t start, uint64_t length,
                                 uint64_t timeout_ms)
{
    struct file_lock lock = { type, 0, start, length, 0 };
    return file_lock_call(FILE_LOCK_WAIT, handle, &lock, timeout_ms);
}
static inline int file_unlock(int handle, uint64_t start, uint64_t length)
{
    struct file_lock lock = { FILE_LOCK_UNLOCK, 0, start, length, 0 };
    return file_lock_call(FILE_LOCK_TRY, handle, &lock, 0);
}
/* Who would stop *lock (type, start, length set)? Fills in that lock and
 * its holder's pid, or sets type to FILE_LOCK_UNLOCK. */
static inline int file_lock_query(int handle, struct file_lock *lock)
{ return file_lock_call(FILE_LOCK_QUERY, handle, lock, 0); }

/* ---------------------------------------------------------------------------
 * Permissions and accounts (abi/file.h has the mode bits)
 * Every file has an owner (uid), a group (gid) and a mode: rwx for the
 * owner, the group and everyone else - file_stat() shows them. Programs
 * run as the account that started them: usually `user` (1000).
 * ------------------------------------------------------------------------- */
/* Change a file's mode (FILE_MODE_* bits, e.g. 0644). Only its owner or
 * root may: -EPERM otherwise. On a FAT disk only the w bits count (none:
 * read-only); -ENOSYS for what the file system can't store. */
static inline int file_chmod(const char *path, uint32_t mode)
{ return (int)syscall2(SYS_CHMOD, path, mode); }
/* Give a file to another owner and group. Only root may (-EPERM);
 * -EINVAL for an account that doesn't exist; -ENOSYS on a FAT disk. */
static inline int file_chown(const char *path, uint32_t uid, uint32_t gid)
{ return (int)syscall3(SYS_CHOWN, path, uid, gid); }
/* Which account this program runs as (struct account_entry). */
static inline int identity(struct account_entry *out)
{ return (int)syscall1(SYS_IDENTITY, out); }
/* ---- the system clipboard, raw (clipboard.h has the easy functions) ---- */
/* Replace the clip with `count` formats (struct clipboard_item); flags
 * CLIPBOARD_CUT. Returns the new sequence number, or an error. */
static inline long clipboard_set_raw(const struct clipboard_item *items, size_t count,
                                     uint32_t flags)
{ return syscall3(SYS_CLIPBOARD_SET, items, count, flags); }
/* Copy up to `capacity` bytes of `format`; returns its FULL size (more
 * than capacity: only the start was copied), -ENOENT if not there.
 * *sequence (may be NULL) gets the clip's sequence number. */
static inline long clipboard_get_raw(uint32_t format, void *buffer, size_t capacity,
                                     uint64_t *sequence)
{ return syscall4(SYS_CLIPBOARD_GET, format, buffer, capacity, sequence); }
static inline int clipboard_info(struct clipboard_info *out)
{ return (int)syscall1(SYS_CLIPBOARD_INFO, out); }
static inline int clipboard_clear_raw(uint64_t expected_sequence)
{ return (int)syscall1(SYS_CLIPBOARD_CLEAR, expected_sequence); }
/* The clipboard's history (abi/clipboard.h "THE HISTORY"; clipboard.h has
 * the easy functions). */
static inline long clipboard_history_raw(uint32_t op, uint64_t a, uint64_t b)
{ return syscall3(SYS_CLIPBOARD_HISTORY, op, a, b); }

/* The computer's accounts, up to `max` (ACCOUNT_LIST_MAX gets them all).
 * Returns how many were written. */
static inline long account_list(struct account_entry *out, size_t max)
{ return syscall2(SYS_ACCOUNT_LIST, out, max); }
/* SYS_ACCOUNT (abi/syscall.h), root only: a new account and its home
 * (its uid; *flags_out gets ACCOUNT_STATUS_HOME_LATER when the home must
 * wait for the first login), an account deleted (*out, may be NULL: what
 * became of its home - kept for root, or deleted with
 * ACCOUNT_DELETE_HOME), anyone's password set. The request is wiped before returning. */
static inline int64_t account_make(const char *name, const char *password,
                                   uint32_t *flags_out)
{
    struct account_request r;
    memset(&r, 0, sizeof r);
    int64_t result = -EINVAL;
    if (strlen(name) < sizeof r.name && strlen(password) < sizeof r.password) {
        strlcpy(r.name, name, sizeof r.name);
        strlcpy(r.password, password, sizeof r.password);
        uint32_t flags = 0;
        result = syscall4(SYS_ACCOUNT, ACCOUNT_CREATE, &r, &flags, sizeof flags);
        if (flags_out != NULL)
            *flags_out = flags;
    }
    volatile char *v = (volatile char *)&r;
    for (size_t i = 0; i < sizeof r; i++)
        v[i] = 0;
    return result;
}
static inline int account_remove(const char *name, uint32_t flags,
                                 struct account_deleted *out)
{
    struct account_request r;
    memset(&r, 0, sizeof r);
    if (strlen(name) >= sizeof r.name)
        return -ENOENT;
    strlcpy(r.name, name, sizeof r.name);
    r.flags = flags;
    return (int)syscall4(SYS_ACCOUNT, ACCOUNT_DELETE, &r, out, out != NULL ? sizeof *out : 0);
}
static inline int account_password_set(const char *name, const char *password)
{
    struct account_request r;
    memset(&r, 0, sizeof r);
    int result = -EINVAL;
    if (strlen(name) >= sizeof r.name)
        result = -ENOENT;
    else if (strlen(password) < sizeof r.password) {
        strlcpy(r.name, name, sizeof r.name);
        strlcpy(r.password, password, sizeof r.password);
        result = (int)syscall4(SYS_ACCOUNT, ACCOUNT_SET_PASSWORD, &r, 0, 0);
    }
    volatile char *v = (volatile char *)&r;
    for (size_t i = 0; i < sizeof r; i++)
        v[i] = 0;
    return result;
}
/* Where accounts and homes are kept (anyone), and (root) whether root
 * still has the built-in password. */
static inline int account_status_get(struct account_status *out)
{ return (int)syscall4(SYS_ACCOUNT, ACCOUNT_STATUS, 0, out, sizeof *out); }

/* ---------------------------------------------------------------------------
 * Keyboard and mouse events (abi/input.h)
 * ------------------------------------------------------------------------- */
/* Take ALL keyboard and mouse input (only the foreground program may).
 * Returns a handle, or -EPERM / -EBUSY. Close it to give the input back. */
/* A terminal: kosh as a child of ours, for a terminal window (abi/syscall.h). */
static inline int terminal_open(const char *cwd)
{ return (int)syscall1(SYS_TERMINAL_OPEN, cwd); }
static inline long terminal_read(int handle, char *buffer, size_t capacity)
{ return syscall3(SYS_TERMINAL_READ, handle, buffer, capacity); }
static inline long terminal_write(int handle, const void *data, size_t size, unsigned kind)
{ return syscall4(SYS_TERMINAL_WRITE, handle, data, size, kind); }

/* Logging in (only the login screen may LOGIN_TRY), and logging off. */
static inline int login_info(struct login_info *info)
{ return (int)syscall4(SYS_LOGIN, LOGIN_INFO, 0, 0, info); }
/* The secure screen (login --secure) only: unlock with the logged-in
 * person's password. 0, -EACCES, -EAGAIN (wait), -EPERM for others. */
static inline int login_unlock(const char *password)
{ return (int)syscall4(SYS_LOGIN, LOGIN_UNLOCK, 0, password, 0); }
/* Lock the session (the desktop, or the secure screen): the kernel covers
 * the desktop with the secure screen until the password is given. */
static inline int login_lock(void)
{ return (int)syscall4(SYS_LOGIN, LOGIN_LOCK, 0, 0, 0); }
/* The secure screen only: LOGIN_SECURE_ATTENTION or LOGIN_SECURE_LOCKED,
 * and who is logged in (info->last_name). */
static inline int login_secure_info(struct login_info *info)
{ return (int)syscall4(SYS_LOGIN, LOGIN_SECURE_INFO, 0, 0, info); }
/* The session's desktop: the person's choices the lock screen's curtain
 * follows (week start, date format, 12/24-hour clock, high contrast).
 * The secure screen only: read them (the defaults until given). */
static inline int login_lock_look(const struct login_lock_look *look)
{ return (int)syscall4(SYS_LOGIN, LOGIN_LOCK_LOOK, 0, 0, look); }
static inline int login_secure_look(struct login_lock_look *out)
{ return (int)syscall4(SYS_LOGIN, LOGIN_SECURE_LOOK, 0, 0, out); }
static inline int login_try(const char *name, const char *password)
{ return (int)syscall4(SYS_LOGIN, LOGIN_TRY, name, password, 0); }
static inline int logout(void)
{ return (int)syscall4(SYS_LOGIN, LOGIN_LOGOUT, 0, 0, 0); }
/* The desktop: tell the session it is ready (its first frame is shown and
 * it reads input). Before this, a crash is "failed while starting". */
static inline int login_ready(void)
{ return (int)syscall4(SYS_LOGIN, LOGIN_READY, 0, 0, 0); }

/* Drives (abi/volume.h): list them, eject one safely, mount it again. */
static inline long volume_list(struct volume_device *out, size_t max)
{ return syscall3(SYS_VOLUME, VOLUME_LIST, out, max); }
static inline int volume_eject(const char *path)
{ return (int)syscall3(SYS_VOLUME, VOLUME_EJECT, path, 0); }
static inline int volume_mount(const char *device, char *path_out)
{ return (int)syscall3(SYS_VOLUME, VOLUME_MOUNT, device, path_out); }
/* What is mounted where (df): how many there are, up to `max` filled. */
static inline long volume_mounts(struct volume_mount *out, size_t max)
{ return syscall3(SYS_VOLUME, VOLUME_MOUNTS, out, max); }
/* Root: mount `device` at `path`; unmount whatever is at `path`. */
static inline int volume_mount_at(const char *device, const char *path)
{ return (int)syscall3(SYS_VOLUME, VOLUME_MOUNT_AT, device, path); }
static inline int volume_unmount(const char *path)
{ return (int)syscall3(SYS_VOLUME, VOLUME_UNMOUNT, path, 0); }
/* The disk service's own calls (abi/volume.h, DISK_SVC_*): -EPERM for
 * every other program. */
static inline int disk_service_attach(void)
{ return (int)syscall3(SYS_VOLUME, DISK_SVC_ATTACH, 0, 0); }
static inline int disk_service_wait(uint64_t timeout_ms)
{ return (int)syscall3(SYS_VOLUME, DISK_SVC_WAIT, timeout_ms, 0); }
static inline int disk_service_mount(const struct disk_svc_mount *in, char *path_out)
{ return (int)syscall3(SYS_VOLUME, DISK_SVC_MOUNT, in, path_out); }
static inline long disk_service_rules(char *out, size_t max)
{ return syscall3(SYS_VOLUME, DISK_SVC_RULES, out, max); }
/* Who a volume's disk is (K1436): fill io->device and io->plug first. */
static inline int disk_service_identity(struct disk_svc_identity *io)
{ return (int)syscall3(SYS_VOLUME, DISK_SVC_IDENTITY, io, 0); }

/* Disks (abi/disk.h): the description (anyone), jobs (root). */
static inline int disk_status(struct disk_status *out)
{ return (int)syscall3(SYS_DISK, DISK_STATUS, out, 0); }
static inline long disk_list(struct disk_info *out, size_t max)
{ return syscall3(SYS_DISK, DISK_LIST, out, max); }
static inline int disk_layout(const char *disk, struct disk_layout *out)
{ return (int)syscall3(SYS_DISK, DISK_LAYOUT, disk, out); }
/* > 0: the job's id; < 0: refused, req->reply says why. */
static inline long disk_start(struct disk_request *req)
{ return syscall3(SYS_DISK, DISK_START, req, 0); }
/* The disk's plug number (> 0; abi/disk.h, THAT VERY DISK), -ENODEV. */
static inline long disk_plug(const char *disk)
{ return syscall3(SYS_DISK, DISK_PLUG, disk, 0); }
/* disk_start for the disk with plug number `plug` only: -ESTALE when
 * another disk has its name (now, or by the time the job runs). */
static inline long disk_start_on(struct disk_request *req, uint64_t plug)
{ return syscall3(SYS_DISK, DISK_START, req, plug); }
static inline int disk_job(uint64_t id, struct disk_job *out)
{ return (int)syscall3(SYS_DISK, DISK_JOB, id, out); }
static inline int disk_cancel(uint64_t id)
{ return (int)syscall3(SYS_DISK, DISK_CANCEL, id, 0); }
static inline int disk_refresh(void)
{ return (int)syscall3(SYS_DISK, DISK_REFRESH, 0, 0); }
/* Every whole disk's read / written / failed counters (max 0: count).
 * Returns how many disks there are. */
static inline long disk_io(struct disk_io *out, size_t max)
{ return syscall3(SYS_DISK, DISK_IO, out, max); }
/* Keeping files on the boot stick (abi/disk.h, DISK_KEEP_*). */
static inline int disk_keep_info(struct disk_keep_info *out, bool at_login)
{ return (int)syscall3(SYS_DISK, DISK_KEEP_INFO, out, at_login ? 1 : 0); }
static inline int disk_keep_choose(uint32_t choice)
{ return (int)syscall3(SYS_DISK, DISK_KEEP_CHOOSE, choice, 0); }
static inline int disk_keep_start(struct disk_keep_request *req)
{ return (int)syscall3(SYS_DISK, DISK_KEEP_START, req, 0); }
static inline int disk_keep_status(struct disk_keep_status *out)
{ return (int)syscall3(SYS_DISK, DISK_KEEP_STATUS, out, 0); }
/* Where the homes are (abi/disk.h, DISK_HOMES_*): root's, never an agent's.
 * A setup runs in the background: follow it with disk_keep_status. */
static inline int disk_homes_status(struct disk_homes_status *out)
{ return (int)syscall3(SYS_DISK, DISK_HOMES_STATUS, out, 0); }
static inline int disk_homes_setup(struct disk_homes_request *req)
{ return (int)syscall3(SYS_DISK, DISK_HOMES_SETUP, req, 0); }
static inline int disk_homes_recovery(struct disk_homes_request *req, struct disk_homes_key *out)
{ return (int)syscall3(SYS_DISK, DISK_HOMES_RECOVERY, req, out); }
static inline int disk_homes_release(struct disk_homes_busy *out)
{ return (int)syscall3(SYS_DISK, DISK_HOMES_RELEASE, out, 0); }
static inline int disk_homes_attach(struct disk_homes_request *req)
{ return (int)syscall3(SYS_DISK, DISK_HOMES_ATTACH, req, 0); }

/* ---------------------------------------------------------------------------
 * Statistics for a task manager (abi/stats.h): where the memory is, the
 * scheduler's counters, one program in detail. 0 or a negative error.
 * ------------------------------------------------------------------------- */
static inline int stats_memory(struct memory_stats *out)
{ return (int)syscall3(SYS_STATS, STATS_MEMORY, out, 0); }
static inline int stats_sched(struct sched_summary *out)
{ return (int)syscall3(SYS_STATS, STATS_SCHED, out, 0); }
/* Compressed memory, the machine and each program (K851). */
static inline int stats_compressed(struct stats_compressed *out)
{ return (int)syscall3(SYS_STATS, STATS_COMPRESSED, out, 0); }
/* Strict memory promises (abi/memory.h MEMORY_POLICY): 1, 0 or an error;
 * setting it is root's (Settings > System > Memory). */
static inline int memory_strict(void)
{ return (int)syscall3(SYS_MEMORY, MEMORY_POLICY, MEMORY_POLICY_STRICT_GET, 0); }
static inline int memory_set_strict(int strict)
{ return (int)syscall3(SYS_MEMORY, MEMORY_POLICY, MEMORY_POLICY_STRICT_SET, strict ? 1 : 0); }
/* -ESRCH: no such program (any more). */
static inline int process_details(int64_t pid, struct process_details *out)
{ return (int)syscall3(SYS_STATS, STATS_PROCESS, pid, out); }
/* Who program `pid` is, as the kernel checked it: "app:NAME", "bin:NAME"
 * or "path:/..." (abi/stats.h STATS_SUBJECT). 0, -ESRCH, -ENAMETOOLONG,
 * or -EPERM for another account's "path:" (its path is hidden; K965). */
static inline int process_subject(int64_t pid, char out[STATS_SUBJECT_MAX])
{ return (int)syscall3(SYS_STATS, STATS_SUBJECT, pid, out); }
/* K539: was this program run as administrator by the root dialog, or
 * started by one that was (a "root task")? Such a program may start only
 * the dialog's allow-list (the kernel refuses the rest), so its apps hide
 * what would start anything else. 1 yes, 0 no; a program that can't ask
 * is taken as one (fails closed). */
#define ROOT_TASK_NOT_HERE "not available in a program run as administrator; use sudo in " \
                           "a terminal"
static inline int process_is_root_task(void)
{
    struct process_details me;
    int64_t pid = syscall0(SYS_GETPID);
    if (pid <= 0 || process_details(pid, &me) < 0)
        return 1;
    return (me.flags & PROCESS_DETAIL_ROOT_TASK) != 0;
}
/* The kernel's own threads (K145): up to `max` into out; returns how
 * many there are (may be more than max), or a negative error. */
static inline long kernel_threads(struct kernel_thread_entry *out, size_t max)
{ return syscall3(SYS_STATS, STATS_THREADS, out, max); }
/* Root: sample for `seconds` (1-60) where the processors spend their time,
 * waiting that long (abi/stats.h STATS_PROFILE). 0 or a negative error. */
static inline int stats_profile(uint64_t seconds, struct stats_profile *out)
{ return (int)syscall3(SYS_STATS, STATS_PROFILE, seconds, out); }
/* Root's diagnostics (abi/stats.h): `mem map`, `mem check`, `memtest`,
 * `cpus tlb` and `cpus locks`. */
static inline int stats_memory_map(struct stats_memory_map *out)
{ return (int)syscall3(SYS_STATS, STATS_MEMORY_MAP, out, 0); }
static inline int stats_memory_check(struct stats_memory_check *out)
{ return (int)syscall3(SYS_STATS, STATS_MEMORY_CHECK, out, 0); }
static inline int stats_memtest(struct stats_memtest *io)
{ return (int)syscall3(SYS_STATS, STATS_MEMTEST, io, 0); }
static inline long stats_report(uint32_t which, char *out)
{ return syscall3(SYS_STATS, STATS_REPORT, which, out); }
static inline long stats_acpi_report(const struct stats_acpi_request *request, char *out)
{ return syscall3(SYS_STATS, STATS_ACPI_REPORT, request, out); }

/* Hardware inventory and sensors (abi/hwinfo.h), read-only: answer `op`
 * into out[size] (index: the NVMe disk, else 0). Bytes written, or a
 * negative error (-ENODEV past the last NVMe disk, -EPERM HWINFO_LOG
 * for anyone but root). */
static inline long hwinfo(uint32_t op, void *out, size_t size, uint64_t index)
{ return syscall4(SYS_HWINFO, op, out, size, index); }
/* The batteries, the charger, the lid and the kernel's power policy
 * (HWINFO_POWER, abi/hwinfo.h "power"): 0, or a negative error (an old
 * kernel: -EINVAL). Cheap: ask once a second and compare `generation`. */
static inline int power_status(struct hwinfo_power *out)
{
    long n = hwinfo(HWINFO_POWER, out, sizeof *out, 0);
    return n < 0 ? (int)n : 0;
}
/* Answer the power policy (SYS_POWER_POLICY, abi/syscall.h): the lid's
 * setting, the power button's question. */
static inline int power_policy(uint32_t op, uint64_t a)
{ return (int)syscall2(SYS_POWER_POLICY, op, a); }

/* ---------------------------------------------------------------------------
 * Networking (abi/net.h explains the structures and every error).
 * ------------------------------------------------------------------------- */
/* The overall state, for an icon: NET_STATE_NO_ADAPTER, _UNPLUGGED,
 * _LINK_UP (cable in, no address yet), _ONLINE. 0 or -EFAULT. */
static inline int net_status(struct net_status *out)
{ return (int)syscall2(SYS_NET, NET_STATUS, out); }
/* Up to `max` adapters into `out`; returns how many there are (0: none). */
static inline int net_info(struct net_adapter_info *out, size_t max)
{ return (int)syscall3(SYS_NET, NET_INFO, out, max); }
/* One ping to `address` (NET_IPV4(10, 0, 2, 2)), waiting up to `timeout_ms`.
 * 0 with *out filled in, or -ETIMEDOUT, -EHOSTUNREACH, -ENETDOWN, ... */
static inline int net_ping(uint32_t address, uint64_t timeout_ms, struct net_ping_result *out)
{ return (int)syscall4(SYS_NET, NET_PING, address, timeout_ms, out); }
/* The DNS servers and domain name DHCP gave us (count 0: none). */
static inline int net_dns(struct net_dns_info *out)
{ return (int)syscall2(SYS_NET, NET_DNS, out); }
/* Everything about the network in one record (struct net_report). 0. */
static inline int net_report(struct net_report *out)
{ return (int)syscall3(SYS_NET, NET_REPORT, out, sizeof *out); }
/* The network-off switch (root): true off, false on again. 0, -EPERM. */
static inline int net_set_off(bool off)
{ return (int)syscall2(SYS_NET, NET_OFF, off ? 1 : 0); }
/* The connection log: up to `max` records; how many there are to see. */
static inline int net_conn_log(struct net_conn_record *out, size_t max)
{ return (int)syscall3(SYS_NET, NET_CONN_LOG, out, max); }
/* K409: version 2, one record per peer of an unconnected UDP socket. */
static inline int net_conn_log2(struct net_conn_record_v2 *out, size_t max)
{ return (int)syscall3(SYS_NET, NET_CONN_LOG2, out, max); }
/* G7b, the firewall's guard: the sources blocked now (newest first; up to
 * `max`; how many there are), its counters, and lifting a block (root;
 * address 0: all). */
static inline int net_guard_list(struct net_guard_entry *out, size_t max)
{ return (int)syscall3(SYS_NET, NET_GUARD_LIST, out, max); }
static inline int net_guard_status(struct net_guard_status *out)
{ return (int)syscall3(SYS_NET, NET_GUARD_STATUS, out, sizeof *out); }
static inline int net_guard_unblock(uint32_t address)
{ return (int)syscall2(SYS_NET, NET_GUARD_UNBLOCK, address); }
/* K413, root: switch the guard on or off, or change its allow-list
 * (abi/net.h NET_GUARD_SET); kept in firewall.conf. */
static inline int net_guard_set(const struct net_guard_change *change)
{ return (int)syscall2(SYS_NET, NET_GUARD_SET, change); }
/* G7b, each app's network use (root and the person logged in), and root's
 * cap on an app in bytes per hour (0: none; NET_APP_SYSTEM_NAME for the
 * system's programs). Over its cap an app's sends fail with -EDQUOT. */
static inline int net_app_usage(struct net_app_usage *out, size_t max)
{ return (int)syscall3(SYS_NET, NET_APP_USAGE, out, max); }
static inline int net_app_cap(const char *app, uint64_t bytes_per_hour)
{ return (int)syscall4(SYS_NET, NET_APP_CAP, app, strlen(app), bytes_per_hour); }

/* ---------------------------------------------------------------------------
 * Sockets (abi/socket.h explains every operation and error). Each returns
 * a negative error code on failure. A socket is a handle: handle_close()
 * it, or wait for it with handle_wait(). For the easy way - connect to
 * "example.org" port 80 - see sockets.h; for names, dns.h.
 * ------------------------------------------------------------------------- */
/* SOCKET_STREAM (TCP) or SOCKET_DATAGRAM (UDP); flags SOCKET_NONBLOCK. */
static inline int socket_create(unsigned type, unsigned flags)
{ return (int)syscall3(SYS_SOCKET, SOCKET_CREATE, type, flags); }
static inline int socket_bind(int s, uint32_t address, uint16_t port)
{
    struct socket_address a = { address, port, 0 };
    return (int)syscall3(SYS_SOCKET, SOCKET_BIND, s, &a);
}
static inline int socket_listen(int s, unsigned backlog)
{ return (int)syscall3(SYS_SOCKET, SOCKET_LISTEN, s, backlog); }
/* A new handle for the next connection; `peer` (may be NULL) says who. */
static inline int socket_accept(int s, struct socket_address *peer)
{ return (int)syscall3(SYS_SOCKET, SOCKET_ACCEPT, s, peer); }
static inline int socket_connect(int s, uint32_t address, uint16_t port)
{
    struct socket_address a = { address, port, 0 };
    return (int)syscall3(SYS_SOCKET, SOCKET_CONNECT, s, &a);
}
static inline long socket_send(int s, const void *data, size_t size)
{ return syscall4(SYS_SOCKET, SOCKET_SEND, s, data, size); }
/* 0 means the other end closed the connection (TCP). */
static inline long socket_recv(int s, void *buffer, size_t size)
{ return syscall4(SYS_SOCKET, SOCKET_RECV, s, buffer, size); }
static inline long socket_sendto(int s, const void *data, size_t size,
                                 uint32_t address, uint16_t port)
{
    struct socket_address a = { address, port, 0 };
    return syscall5(SYS_SOCKET, SOCKET_SENDTO, (uint64_t)s, (uint64_t)data, size, (uint64_t)&a);
}
static inline long socket_recvfrom(int s, void *buffer, size_t size, struct socket_address *from)
{ return syscall5(SYS_SOCKET, SOCKET_RECVFROM, (uint64_t)s, (uint64_t)buffer, size, (uint64_t)from); }
/* UDP: one datagram, and in *info who sent it, its whole length and
 * SOCKET_DATAGRAM_TRUNCATED if `size` was too small for it. */
static inline long socket_recv_datagram(int s, void *buffer, size_t size,
                                        struct socket_datagram *info)
{ return syscall5(SYS_SOCKET, SOCKET_RECV_DATAGRAM, (uint64_t)s, (uint64_t)buffer, size,
                  (uint64_t)info); }
/* SOCKET_SHUT_READ, _WRITE (sends the end of the stream) or _BOTH. */
static inline int socket_shutdown(int s, unsigned how)
{ return (int)syscall3(SYS_SOCKET, SOCKET_SHUTDOWN, s, how); }
/* Our own end (peer false) or the other end (peer true). */
static inline int socket_name(int s, bool peer, struct socket_address *out)
{ return (int)syscall4(SYS_SOCKET, SOCKET_NAME, s, out, peer ? 1 : 0); }
static inline int socket_setopt(int s, unsigned option, uint64_t value)
{ return (int)syscall4(SYS_SOCKET, SOCKET_SETOPT, s, option, value); }
static inline int64_t socket_getopt(int s, unsigned option)
{ return syscall3(SYS_SOCKET, SOCKET_GETOPT, s, option); }
/* HANDLE_READABLE / _WRITABLE / _HUNG_UP, right now. */
static inline int socket_poll(int s)
{ return (int)syscall2(SYS_SOCKET, SOCKET_POLL, s); }
/* Every socket in the system (for netstat); returns how many exist. */
static inline long socket_list(struct socket_info *out, size_t max)
{ return syscall3(SYS_SOCKET, SOCKET_LIST, out, max); }
/* Unpredictable bytes (at most SOCKET_RANDOM_MAX), e.g. for DNS IDs. */
static inline int socket_random(void *out, size_t size)
{ return (int)syscall3(SYS_SOCKET, SOCKET_RANDOM, out, size); }

/* Wi-Fi (abi/net.h, "WI-FI"). Status works without an adapter. */
static inline int wifi_status(struct net_wifi_status *out)
{ return (int)syscall2(SYS_NET, NET_WIFI_STATUS, out); }
/* Start a scan (results come in over a few seconds). */
static inline int wifi_scan(void)
{ return (int)syscall1(SYS_NET, NET_WIFI_SCAN); }
/* Up to `max` networks, strongest first; returns how many there are. */
static inline int wifi_results(struct net_wifi_bss *out, size_t max)
{ return (int)syscall3(SYS_NET, NET_WIFI_RESULTS, out, max); }
/* Connect (returns at once; watch wifi_status). Root or the person logged in. */
static inline int wifi_connect(const struct net_wifi_connect *request)
{ return (int)syscall2(SYS_NET, NET_WIFI_CONNECT, request); }
static inline int wifi_disconnect(void)
{ return (int)syscall1(SYS_NET, NET_WIFI_DISCONNECT); }
static inline int wifi_forget(const char *ssid, size_t length)
{ return (int)syscall3(SYS_NET, NET_WIFI_FORGET, ssid, length); }
static inline int wifi_known(struct net_wifi_known *out, size_t max)
{ return (int)syscall3(SYS_NET, NET_WIFI_KNOWN, out, max); }
/* A saved network's auto-join and priority (flags as NET_WIFI_KNOWN_*). */
static inline int wifi_known_set(const struct net_wifi_known *in)
{ return (int)syscall2(SYS_NET, NET_WIFI_KNOWN_SET, in); }
static inline int wifi_enable(int on)
{ return (int)syscall2(SYS_NET, NET_WIFI_ENABLE, on ? 1 : 0); }
/* Power saving while connected, on or off (kept across restarts). */
static inline int wifi_power_save(int on)
{ return (int)syscall2(SYS_NET, NET_WIFI_POWER_SAVE, on ? 1 : 0); }
/* The driver's log as text; returns its length. */
static inline long wifi_log(char *buffer, size_t size)
{ return syscall3(SYS_NET, NET_WIFI_LOG, buffer, size); }
/* The same followed by the kernel log (for `wifi log save`). */
static inline long wifi_log_with_kernel(char *buffer, size_t size)
{ return syscall4(SYS_NET, NET_WIFI_LOG, buffer, size, NET_WIFI_LOG_WITH_KERNEL); }

static inline int input_open(void)
{ return (int)syscall1(SYS_INPUT_OPEN, 0); }
/* INPUT_OPEN_SECURE: the secure screen only (it covers the desktop). */
static inline int input_open_flags(uint32_t flags)
{ return (int)syscall1(SYS_INPUT_OPEN, flags); }
/* Up to `max` events; waits up to `timeout_ms` (TIMEOUT_FOREVER, or 0 to
 * just look). Returns the count, 0 on timeout, -EPIPE if the user took
 * the input back (Ctrl+Alt+Backspace). */
static inline long input_read(int handle, struct input_event *out, size_t max,
                              uint64_t timeout_ms)
{ return syscall4(SYS_INPUT_READ, handle, out, max, timeout_ms); }
/* The pointer position, buttons, modifiers, keys held down, devices. */
static inline int input_state(struct input_state *out)
{ return (int)syscall1(SYS_INPUT_STATE, out); }
/* The pointer's speed, left-handed buttons, scroll direction (abi/input.h).
 * Setting it: root and the logged-in person's foreground program (-EPERM),
 * not under the secure screen or a lock (-EBUSY), the key repeat not too
 * often (-EAGAIN), -EINVAL if invalid. */
static inline int input_config_get(struct input_config *out)
{ return (int)syscall2(SYS_INPUT_CONFIG, INPUT_CONFIG_GET, out); }
static inline int input_config_set(const struct input_config *config)
{ return (int)syscall2(SYS_INPUT_CONFIG, INPUT_CONFIG_SET, config); }
/* Who has the keyboard (abi/input.h, struct input_owner): the program's
 * pid, its agent, the secure screen or a lock, a program barred by
 * Ctrl+Alt+Backspace. Anyone may ask. */
static inline int input_owner_get(struct input_owner *out)
{ return (int)syscall2(SYS_INPUT_CONFIG, INPUT_CONFIG_GET_OWNER, out); }
/* Which rule refuses THIS program an input call now (K436, abi/input.h):
 * `question` INPUT_EXPLAIN_OPEN, _OPEN_SECURE or _CONFIGURE; fills in
 * out->result (0 or the call's -EPERM / -EBUSY), out->reason
 * (INPUT_REASON_*) and out->text (in words). Ask it after a refusal. */
static inline int input_explain(uint32_t question, struct input_explain *out)
{
    memset(out, 0, sizeof *out);
    out->question = question;
    return (int)syscall2(SYS_INPUT_CONFIG, INPUT_CONFIG_EXPLAIN, out);
}
/* The words for a refusal `err` of the call `question` asks about: the
 * kernel's reason when it still refuses for that error, else NULL (the
 * error number is then the whole story: a bad value, or the rule changed
 * in between). `out` holds the text. */
static inline const char *input_refusal(uint32_t question, int err, struct input_explain *out)
{
    if (input_explain(question, out) < 0 || out->result != err || out->result == 0)
        return NULL;
    out->text[sizeof out->text - 1] = '\0';
    return out->text;
}
/* Switch the keyboard layout ("us", "de"...), as `keymap` does: -ENOENT
 * for an unknown one; root and the logged-in person's foreground program
 * (-EPERM), not under the secure screen or a lock (-EBUSY). */
static inline int input_set_layout(const char *name)
{ return (int)syscall2(SYS_INPUT_CONFIG, INPUT_CONFIG_SET_LAYOUT, name); }

/* ---------------------------------------------------------------------------
 * The screen, for graphical programs (abi/display.h). Draw with the gfx
 * library (user/gfx/gfx.h); gfx/system.h has the helpers that tie the two
 * together (gfx_display_open, gfx_surface_alloc, gfx_image_load).
 * ------------------------------------------------------------------------- */
/* Own the screen (only the foreground program may; one at a time). Fills
 * in `info` (may be NULL). Returns a handle, or -EPERM / -EBUSY / -ENODEV.
 * Close it to give the screen back to the console. */
static inline int display_open(struct display_info *info)
{ return (int)syscall2(SYS_DISPLAY_OPEN, 0, info); }
/* DISPLAY_OPEN_SECURE: the secure screen only - drawn over the desktop. */
static inline int display_open_flags(uint32_t flags, struct display_info *info)
{ return (int)syscall2(SYS_DISPLAY_OPEN, flags, info); }
/* The screen's size and pixel format (anyone may ask). */
static inline int display_info(struct display_info *info)
{ return (int)syscall1(SYS_DISPLAY_INFO, info); }
/* Copy `count` rectangles of `frame` to the screen (0 = all of it).
 * -EPIPE if the user took the screen back (Ctrl+Alt+Backspace). */
static inline int display_present(int handle, const struct display_frame *frame,
                                  const struct display_rect *rects, size_t count)
{ return (int)syscall4(SYS_DISPLAY_PRESENT, handle, frame, rects, count); }

/* ---------------------------------------------------------------------------
 * Waiting for several things at once, and power
 * ------------------------------------------------------------------------- */
/* Wait until at least one of `items` is ready (struct handle_wait in
 * abi/syscall.h), or `timeout_ms` passes (0: just look; TIMEOUT_FOREVER).
 * Returns how many entries have a non-zero `ready`, 0 on timeout. */
static inline long handle_wait(struct handle_wait *items, size_t count, uint64_t timeout_ms)
{ return syscall3(SYS_HANDLE_WAIT, items, count, timeout_ms); }
/* The same with signals for the wait (struct handle_wait_signals in
 * abi/syscall.h; K239): a mask set atomically with the wait and/or
 * blocked signals whose arrival ends it. `count` may be 0. */
static inline long handle_wait_signals(struct handle_wait *items, size_t count,
                                       uint64_t timeout_ms, struct handle_wait_signals *signals)
{ return syscall4(SYS_HANDLE_WAIT, items, count, timeout_ms, signals); }
/* Stop every service and program, save all data and switch off
 * (POWER_OFF) or restart (POWER_RESTART). The request goes to initk,
 * process 1, which decides (root, or the program in the foreground: the
 * person at the machine) and stops the services in order
 * (docs/SERVICES.md section 2, rule 5). Only when initk is not running at
 * all (a rescue boot) is the kernel asked directly. -EINVAL for any other
 * action, without asking anyone. On success this program is stopped too,
 * a moment later. In init_client.c. */
int power(unsigned action);
/* The system call itself: the kernel refuses it to everyone but process
 * 1 while initk runs. Programs use power(). */
static inline int power_syscall(unsigned action)
{ return (int)syscall1(SYS_POWER, action); }
/* Memory, uptime, programs and log problems (struct system_info). */
static inline int system_info(struct system_info *out)
{ return (int)syscall1(SYS_SYSTEM_INFO, out); }
/* Every program, running or finished-but-uncollected, in pid order: up
 * to `max` entries (a PROCESS_LIST_MAX array always gets them all).
 * Returns how many were written. */
static inline long process_list(struct process_entry *out, size_t max)
{ return syscall2(SYS_PROCESS_LIST, out, max); }
/* Each processor's cumulative tick counters (struct cpu_stats); returns
 * how many processors were written. Busy % comes from two samples. */
static inline long cpu_stats(struct cpu_stats *out, size_t max)
{ return syscall2(SYS_CPU_STATS, out, max); }
/* End any program but yourself (a task manager's "End task"): your own
 * children always; others only while you are in the foreground. 0, or
 * -ESRCH (no such program, or it already ended), -EINVAL (yourself),
 * -EPERM, -EAGAIN (still starting). It finishes a moment later. */
static inline int process_end(int64_t pid)
{ return (int)syscall1(SYS_PROCESS_END, pid); }

/* ---------------------------------------------------------------------------
 * Sound (abi/audio.h): 48 kHz, 16-bit, stereo. Every call returns -ENODEV
 * when the computer has no sound device - audio_info() is how to find out.
 * ------------------------------------------------------------------------- */
/* The device, its volume and mute, what is playing. 0 or -ENODEV. */
static inline int audio_info(struct audio_info *out)
{ return (int)syscall3(SYS_AUDIO, AUDIO_INFO, out, 0); }
/* Volume 0..100 / mute on or off: root and the logged-in user's programs
 * (-EPERM for others). */
static inline int audio_set_volume(unsigned volume)
{ return (int)syscall3(SYS_AUDIO, AUDIO_SET_VOLUME, volume, 0); }
static inline int audio_set_mute(bool muted)
{ return (int)syscall3(SYS_AUDIO, AUDIO_SET_MUTE, muted ? 1 : 0, 0); }
/* Queue samples (left, right, left, ...; `bytes` a multiple of 4). Never
 * waits: returns how many bytes were taken (0 = the buffer is full, try
 * again a little later). audio_play_all() below waits until all are in. */
static inline long audio_play(const void *samples, size_t bytes)
{ return syscall3(SYS_AUDIO, AUDIO_PLAY, samples, bytes); }
/* Throw away what is still waiting to be played. */
static inline int audio_stop(void)
{ return (int)syscall3(SYS_AUDIO, AUDIO_STOP, 0, 0); }
/* The gentle stop: fade the next `ms` (0..1000) of what is queued out and
 * throw the rest away; returns the bytes thrown away (for a player to
 * give again to continue exactly there). */
static inline long audio_fade_out(unsigned ms)
{ return syscall3(SYS_AUDIO, AUDIO_FADE_OUT, ms, 0); }
/* Queue all of `bytes`, sleeping while the buffer is full; then, if
 * `wait_until_played`, until the last sample has been played. 0 or an
 * error (audio.c); -ETIMEDOUT when the device stops taking or playing
 * samples (nothing taken for longer than the queue takes to play, and a
 * second more). */
int audio_play_all(const void *samples, size_t bytes, bool wait_until_played);
/* The same with the two calls given (the tests pass a stalled device). */
int audio_play_all_with(long (*play)(const void *, size_t), int (*info_of)(struct audio_info *),
                        const void *samples, size_t bytes, bool wait_until_played);
/* Write a pleasant two-note chime ("ding-dong", E5 then C5, like a door
 * bell) into `out`: up to `max_frames` stereo frames (AUDIO_CHIME_FRAMES
 * is all of it, one second). Returns the frames written (audio.c). */
#define AUDIO_CHIME_FRAMES  48000u
size_t audio_make_chime(int16_t *out, size_t max_frames);
/* A plain sine tone: `frequency` Hz, `amplitude` 0..32767, with 5 ms
 * fades at both ends (no click). Returns the frames written. */
size_t audio_make_tone(int16_t *out, size_t frames, unsigned frequency, unsigned amplitude);

/* Streams (abi/audio.h, STREAMS): mixed with every other program's, any
 * rate 8000-48000, 16-bit or float, mono or stereo, a volume of their
 * own and a playback clock. They work without a sound device too (into
 * nothing, the clock still runs). Close one with handle_close(). */
/* A handle, or -EINVAL (configuration), -EMFILE, -ENFILE, -ENOMEM. */
static inline int audio_stream_open(const struct audio_stream_config *config)
{ return (int)syscall3(SYS_AUDIO, AUDIO_STREAM_OPEN, config, 0); }
/* The usual one: 16-bit, `channels` 1 or 2, `rate`, the default buffer,
 * volume 100. */
int audio_stream_open_simple(unsigned channels, unsigned rate);
/* Whole frames; returns the bytes taken (0: full). AUDIO_WRITE_WAIT in
 * `flags`: wait until all are in. */
static inline long audio_stream_write(int stream, const void *data, size_t bytes, unsigned flags)
{ return syscall5(SYS_AUDIO, AUDIO_STREAM_WRITE, (uint64_t)stream, (uint64_t)(uintptr_t)data, bytes, flags); }
static inline int audio_stream_pause(int stream, bool pause)
{ return (int)syscall3(SYS_AUDIO, AUDIO_STREAM_PAUSE, stream, pause ? 1 : 0); }
/* Fade out over `fade_ms` (0: just enough not to click), drop the rest:
 * returns the bytes dropped. */
static inline long audio_stream_flush(int stream, unsigned fade_ms)
{ return syscall3(SYS_AUDIO, AUDIO_STREAM_FLUSH, stream, fade_ms); }
/* Wait (at most timeout_ms) until all that was written has been heard:
 * 0, -ETIMEDOUT, -EINTR. */
static inline int audio_stream_drain(int stream, unsigned timeout_ms)
{ return (int)syscall3(SYS_AUDIO, AUDIO_STREAM_DRAIN, stream, timeout_ms); }
static inline int audio_stream_volume(int stream, unsigned volume, bool muted)
{ return (int)syscall4(SYS_AUDIO, AUDIO_STREAM_VOLUME, stream, volume, muted ? 1 : 0); }
/* The playback clock and the buffer's state. */
static inline int audio_stream_status(int stream, struct audio_stream_status *out)
{ return (int)syscall3(SYS_AUDIO, AUDIO_STREAM_STATUS, stream, out); }
/* THE STREAM'S POSITION, for keeping pictures in step with the sound
 * (abi/audio.h, "A/V SYNC"): how many of the stream's frames are behind
 * the speaker at the moment *now_ns (CLOCK_ID_MONOTONIC, filled in) -
 * heard, or thrown away by FLUSH - carried forward from the DMA reading
 * to now at the stream's rate while it plays, never past what was
 * written. It holds still while paused or run dry. A player that flushed
 * at a seek remembers written_frames then (W): the new sound's position
 * is position - W (below 0 while the old sound fades out: not yet).
 * 0 or a negative error; *status (may be NULL) gets the reading. In
 * audio.c. */
int audio_stream_position(int stream, uint64_t *frames, uint64_t *now_ns,
                          struct audio_stream_status *status);
/* The programs that have sound streams: fills up to `max`, returns how
 * many there are. */
static inline long audio_programs(struct audio_program *out, size_t max)
{ return syscall3(SYS_AUDIO, AUDIO_PROGRAMS, out, max); }
/* One program's volume and mute (the master volume's rule: -EPERM). */
static inline int audio_program_volume(int64_t pid, unsigned volume, bool muted)
{ return (int)syscall4(SYS_AUDIO, AUDIO_PROGRAM_VOLUME, pid, volume, muted ? 1 : 0); }

/* The microphone (abi/audio.h, THE MICROPHONE). Recording needs the
 * person's permission for this program: audio_mic_info() says whether it
 * has it (and the rule that decided), audio_mic_ask() puts the question
 * on the screen. 48 kHz, 16-bit, mono or stereo. Close with
 * handle_close(). */
/* A handle, or -EACCES (not allowed: see audio_mic_info), -ENODEV (no
 * microphone), -EIO (it failed), -EMFILE, -ENFILE, -EINVAL, -ENOMEM. */
static inline int audio_capture_open(const struct audio_capture_config *config)
{ return (int)syscall3(SYS_AUDIO, AUDIO_CAPTURE_OPEN, config, 0); }
/* Whole frames into `buffer`: the bytes read, 0 (nothing yet, without
 * AUDIO_READ_WAIT), -ECANCELED (the person stopped it, all read), -EIO
 * (the microphone failed, all read), -EINTR. */
static inline long audio_capture_read(int stream, void *buffer, size_t bytes, unsigned flags)
{ return syscall5(SYS_AUDIO, AUDIO_CAPTURE_READ, (uint64_t)stream, (uint64_t)(uintptr_t)buffer, bytes, flags); }
static inline int audio_capture_status(int stream, struct audio_capture_status *out)
{ return (int)syscall3(SYS_AUDIO, AUDIO_CAPTURE_STATUS, stream, out); }
/* Who records now (the panel's indicator), then who stopped within
 * AUDIO_CAPTURE_RECENT_MS (streams 0): fills up to `max`, returns how many. */
static inline long audio_capture_list(struct audio_capture_entry *out, size_t max)
{ return syscall3(SYS_AUDIO, AUDIO_CAPTURE_LIST, out, max); }
/* End every recording of program `pid` (the volume rule: -EPERM). */
static inline int audio_capture_stop(int64_t pid)
{ return (int)syscall3(SYS_AUDIO, AUDIO_CAPTURE_STOP, pid, 0); }
static inline int audio_mic_info(struct audio_mic_info *out)
{ return (int)syscall3(SYS_AUDIO, AUDIO_MIC_INFO, out, 0); }
/* The one switch for every recording: anyone may mute; un-muting is the
 * person's only (Settings, portalk: -EPERM for the rest). */
static inline int audio_mic_mute(bool muted)
{ return (int)syscall3(SYS_AUDIO, AUDIO_MIC_MUTE, muted ? 1 : 0, 0); }
/* Ask the person: 0 (asked), -EALREADY (already allowed), -EAGAIN (asked
 * a moment ago, or quiet after "Don't allow"), -EBUSY (too many
 * questions), -EPERM (denied, or a program that may not record). */
static inline int audio_mic_ask(void)
{ return (int)syscall3(SYS_AUDIO, AUDIO_MIC_ASK, 0, 0); }
static inline long audio_mic_questions(struct audio_mic_question *out, size_t max)
{ return syscall3(SYS_AUDIO, AUDIO_MIC_QUESTIONS, out, max); }
/* The question window only (portalk mic): AUDIO_MIC_ALLOW, _DENY or
 * _NOT_NOW (closed: nothing remembered, asked again after a quiet time). */
static inline int audio_mic_answer(uint32_t id, unsigned answer)
{ return (int)syscall3(SYS_AUDIO, AUDIO_MIC_ANSWER, id, answer); }
static inline long audio_mic_apps(struct audio_mic_app *out, size_t max)
{ return syscall3(SYS_AUDIO, AUDIO_MIC_APPS, out, max); }
/* Forget (deny false) or deny `subject` for account `uid`: the person's
 * only (Settings), except a program denying itself (-EPERM). */
static inline int audio_mic_set(const char *subject, bool deny, uint32_t uid)
{ return (int)syscall4(SYS_AUDIO, AUDIO_MIC_SET, subject, deny ? 1 : 0, uid); }
/* The desktop only: question `id` is shown in its portalk `pid`. */
static inline int audio_mic_show(uint32_t id, int64_t pid)
{ return (int)syscall3(SYS_AUDIO, AUDIO_MIC_SHOW, id, pid); }
/* The microphone report (root): the length, or -ERANGE if cut to `size`. */
static inline long audio_report(char *out, size_t size)
{ return syscall3(SYS_AUDIO, AUDIO_REPORT, out, size); }

/* The camera (abi/camera.h). Seeing a picture needs the person's
 * permission for this program, as recording does: camera_info() says
 * whether it has it, camera_ask() puts the question on the screen. The
 * pictures come in shared memory: camera_buffer() gives its handle (map
 * it with MAP_READ), camera_frame() the newest picture's slot. Close the
 * stream with handle_close(): the camera (and its light) goes off. */
static inline int camera_info(struct camera_info *out)
{ return (int)syscall3(SYS_CAMERA, CAMERA_INFO, out, 0); }
/* A handle, or -EACCES (not allowed, or the camera switch is off: see
 * camera_info), -ENODEV (no camera), -EBUSY (another program has it),
 * -ENOSYS (none of its formats can be shown), -EIO, -EINVAL, -ENOMEM. */
static inline int camera_open(const struct camera_config *config)
{ return (int)syscall3(SYS_CAMERA, CAMERA_OPEN, config, 0); }
/* The shared memory's handle (RIGHT_READ: map it with MAP_READ). */
static inline int camera_buffer(int stream)
{ return (int)syscall3(SYS_CAMERA, CAMERA_BUFFER, stream, 0); }
/* The newest whole picture: 0, -EAGAIN (none yet, timeout 0),
 * -ETIMEDOUT, -ECANCELED (the person stopped it), -EIO (failed or
 * unplugged), -EINTR. */
static inline int camera_frame(int stream, struct camera_frame *out, uint32_t timeout_ms)
{ return (int)syscall4(SYS_CAMERA, CAMERA_FRAME, stream, out, timeout_ms); }
static inline int camera_status(int stream, struct camera_status *out)
{ return (int)syscall3(SYS_CAMERA, CAMERA_STATUS, stream, out); }
/* Who uses the camera now (the indicator), then who stopped within
 * CAMERA_RECENT_MS (streams 0): fills up to `max`, returns how many. */
static inline long camera_list(struct camera_entry *out, size_t max)
{ return syscall3(SYS_CAMERA, CAMERA_LIST, out, max); }
/* End program `pid`'s picture (the volume rule: -EPERM; -ESRCH). */
static inline int camera_stop(int64_t pid)
{ return (int)syscall3(SYS_CAMERA, CAMERA_STOP, pid, 0); }
/* The camera switch: anyone may turn it off; on is the person's only
 * (Settings, portalk: -EPERM for the rest). */
static inline int camera_switch(bool off)
{ return (int)syscall3(SYS_CAMERA, CAMERA_SWITCH, off ? 1 : 0, 0); }
/* Ask the person: as audio_mic_ask (-ENODEV: no camera). */
static inline int camera_ask(void)
{ return (int)syscall3(SYS_CAMERA, CAMERA_ASK, 0, 0); }
static inline long camera_questions(struct camera_question *out, size_t max)
{ return syscall3(SYS_CAMERA, CAMERA_QUESTIONS, out, max); }
/* The question window only (portalk camera): CAMERA_ALLOW, _DENY, _NOT_NOW. */
static inline int camera_answer(uint32_t id, unsigned answer)
{ return (int)syscall3(SYS_CAMERA, CAMERA_ANSWER, id, answer); }
static inline long camera_apps(struct camera_app *out, size_t max)
{ return syscall3(SYS_CAMERA, CAMERA_APPS, out, max); }
/* Forget (deny false) or deny `subject` for account `uid`: the person's
 * only (Settings), except a program denying itself (-EPERM). */
static inline int camera_set(const char *subject, bool deny, uint32_t uid)
{ return (int)syscall4(SYS_CAMERA, CAMERA_SET, subject, deny ? 1 : 0, uid); }
/* The desktop only: question `id` is shown in its portalk `pid`. */
static inline int camera_show(uint32_t id, int64_t pid)
{ return (int)syscall3(SYS_CAMERA, CAMERA_SHOW, id, pid); }
/* The camera report (root): the length, or -ERANGE if cut to `size`. */
static inline long camera_report(char *out, size_t size)
{ return syscall3(SYS_CAMERA, CAMERA_REPORT, out, size); }

/* ---------------------------------------------------------------------------
 * Output and input (stdio.c)
 * ------------------------------------------------------------------------- */
#define PRINTF_FORMAT(f, a) __attribute__((format(printf, f, a)))

#ifndef KOVALEN_MUSL                    /* musl's: <stdio.h>, <stdlib.h> */

int    printf(const char *format, ...) PRINTF_FORMAT(1, 2);
int    vprintf(const char *format, va_list args);
size_t snprintf(char *buffer, size_t size, const char *format, ...) PRINTF_FORMAT(3, 4);
size_t vsnprintf(char *buffer, size_t size, const char *format, va_list args);
/* Each printf, puts or putchar is written in one piece, never mixed with
 * another thread's output. To make one piece of several calls (a line
 * built bit by bit), hold the output lock around them; it may be taken
 * again by the same thread (recursive). Like C's flockfile. */
void   stdio_lock(void);
void   stdio_unlock(void);
int    puts(const char *text);              /* text + newline */
int    putchar(int c);
/* Wait for one key; returns the character, or a negative error. */
int    getchar(void);
/* Read a line, with editing: arrows, Home/End, Backspace/Delete, and
 * Up/Down for earlier lines (lib/line_edit.c). No newline is stored.
 * Returns the length, -EPIPE for Ctrl+D on an empty line ("end of
 * input"), or another negative error (-EINTR if the process is killed). */
long   readline(char *buffer, size_t capacity);

/* ---------------------------------------------------------------------------
 * Memory (malloc.c). Checked: freeing a bad pointer, freeing twice, or
 * writing past the end of a block (detected at free) stops the program
 * with a clear message instead of corrupting memory silently.
 * ------------------------------------------------------------------------- */
void  *malloc(size_t size);
void  *calloc(size_t count, size_t size);
void  *realloc(void *pointer, size_t size);
void   free(void *pointer);

struct malloc_stats {
    size_t arenas;              /* 1 MiB pieces of memory from the kernel */
    size_t large_blocks;        /* blocks big enough to get their own mapping */
    size_t bytes_in_use;
    size_t blocks_in_use;
};
void   malloc_get_stats(struct malloc_stats *out);
/* Walk every block and verify all the checks; stops the program if the
 * heap is damaged. Returns the number of blocks checked. */
size_t malloc_check(void);
/* Give the RAM of free memory back to the kernel: the whole pages inside
 * every free block (they come back, zeroed, when used again). Returns the
 * bytes given back. What a program does when RAM is short (SIGMEMORY,
 * abi/signal.h) - but not from the signal handler: malloc, free and this
 * take a lock the interrupted code may hold. A handler calls
 * malloc_release_soon() instead (async-signal-safe: it only sets a flag),
 * and the next malloc, free or realloc does the release. */
size_t malloc_release(void);
void   malloc_release_soon(void);

/* ---------------------------------------------------------------------------
 * Threads and locks (thread.c; the system calls are in abi/thread.h).
 *
 * A thread runs function(argument) with its own stack and its own copy of
 * every `__thread` variable, and shares everything else with the rest of
 * the program. Its return value (or thread_exit's argument) is its exit
 * code, for thread_join. Every thread must be joined or detached, or its
 * handle stays open until the program ends (it has 128 handles).
 * malloc and free may be used from any thread; so may printf, and one
 * printf's text is never mixed with another thread's (stdio.c, K43;
 * stdio_lock makes one piece of several calls).
 *
 * A crash in any thread, or exit() from any thread, ends the whole
 * program. Returning from main does too.
 * ------------------------------------------------------------------------- */
typedef int thread_t;                   /* a thread handle */
#define THREAD_STACK_DEFAULT  (64u * 1024)
#define THREAD_STACK_MIN      (16u * 1024)
#define THREAD_STACK_MAX      (16u * 1024 * 1024)

/* 0 and *out, or a negative error (-EAGAIN: too many threads). */
int     thread_create(thread_t *out, int (*function)(void *), void *argument);
int     thread_create_sized(thread_t *out, int (*function)(void *), void *argument,
                            size_t stack_bytes);
/* Wait for the thread to end; its exit code in *exit_code (may be NULL).
 * The handle is closed. A signal handler running meanwhile doesn't end
 * the wait (thread_join_timeout returns -EINTR then). */
int     thread_join(thread_t thread, int *exit_code);
/* The same, giving up after timeout_ms: -ETIMEDOUT (the handle stays). */
int     thread_join_timeout(thread_t thread, int *exit_code, uint64_t timeout_ms);
/* Nobody will join it: it cleans up after itself when it ends. */
int     thread_detach(thread_t thread);
/* The calling thread's id: unique system-wide, > 0. */
int64_t thread_self(void);
/* Name thread `id` of this program (0: the calling one) - shown in crash
 * reports and the kernel's thread lists; "" gives it the program's name
 * back. At most THREAD_NAME_LENGTH_MAX bytes (-ENAMETOOLONG), -ESRCH for a
 * thread that isn't this program's. thread_get_name: its name into `out`
 * (-ERANGE: `size` too small); the length. (abi/thread.h, K587) */
int     thread_set_name(int64_t id, const char *name);
long    thread_get_name(int64_t id, char *out, size_t size);
/* End the calling thread (the program, if it is the last thread). */
__attribute__((noreturn)) void thread_exit(int code);
/* Called by crt0 before main: the main thread's thread-local storage. */
void    tls_init(void);

/* The raw futex calls, for building other kinds of lock. */
int futex_wait(volatile uint32_t *address, uint32_t expected, uint64_t timeout_ms);
int futex_wake(volatile uint32_t *address, uint32_t count);

/* A mutex. MUTEX_INIT, or all zero, is an unlocked one. Not recursive:
 * locking it twice from the same thread waits forever. */
typedef struct { volatile uint32_t state; } mutex_t;
#define MUTEX_INIT { 0 }
void mutex_lock(mutex_t *m);
bool mutex_try_lock(mutex_t *m);
void mutex_unlock(mutex_t *m);

/* A condition variable, used with a mutex the caller holds. Wake-ups may
 * be spurious: wait in a loop that checks the condition. */
typedef struct { volatile uint32_t sequence; } cond_t;
#define COND_INIT { 0 }
void cond_wait(cond_t *c, mutex_t *m);
/* 0, or -ETIMEDOUT; the mutex is held again either way. */
int  cond_wait_timeout(cond_t *c, mutex_t *m, uint64_t timeout_ms);
void cond_signal(cond_t *c);
void cond_broadcast(cond_t *c);

/* Run function() exactly once, however many threads call this at the
 * same time; all of them return only after it has finished. */
typedef struct { volatile uint32_t state; } once_t;
#define ONCE_INIT { 0 }
void once(once_t *o, void (*function)(void));

#endif /* !KOVALEN_MUSL */

/* Priorities and suspending (SYS_SCHED, abi/thread.h). pid 0 = this program. */
static inline int sched_get_priority(int64_t pid)
{ return (int)syscall2(SYS_SCHED, SCHED_GET_PRIORITY, pid); }
static inline int sched_set_priority(int64_t pid, unsigned priority)
{ return (int)syscall3(SYS_SCHED, SCHED_SET_PRIORITY, pid, priority); }
static inline int process_suspend(int64_t pid)
{ return (int)syscall2(SYS_SCHED, SCHED_SUSPEND, pid); }
static inline int process_resume(int64_t pid)
{ return (int)syscall2(SYS_SCHED, SCHED_RESUME, pid); }

/* ---------------------------------------------------------------------------
 * Signals (abi/signal.h explains them; signal.c). 0 or a negative error.
 *
 * A handler runs on the thread's own stack (or its alternate stack:
 * signal_altstack) between two instructions of the program (or as a
 * system call returns), so it may only call what is safe there: printf,
 * puts and putchar never deadlock in a handler (stdio.c); malloc, free,
 * the mutexes, getchar and readline are NOT safe. Set a flag (volatile
 * sig_atomic-style: an int written once) and act on it in the main code
 * when in doubt.
 * ------------------------------------------------------------------------- */
#ifndef KOVALEN_MUSL                    /* musl's: sigaction, sigprocmask */
typedef void (*signal_handler_t)(int signal, struct signal_info *info,
                                 struct signal_context *context);
/* Where handlers return to (signal.c): it makes SIGNAL_RETURN. */
void signal_restorer(void);
static inline int signal_action(int signal, const struct signal_action *new_action,
                                struct signal_action *old_action)
{ return (int)syscall4(SYS_SIGNAL, SIGNAL_ACTION, signal, new_action, old_action); }
/* Run `handler` for `signal` (flags: SIGNAL_RESTART, SIGNAL_NODEFER,
 * SIGNAL_RESETHAND, SIGNAL_ONSTACK); signal_ignore / signal_default set
 * the other two. */
int signal_handle(int signal, signal_handler_t handler, uint32_t flags);
int signal_ignore(int signal);
int signal_default(int signal);
/* The calling thread's mask (SIGNAL_BLOCK / _UNBLOCK / _SETMASK); *old
 * may be NULL. */
static inline int signal_mask(unsigned how, uint64_t set, uint64_t *old)
{ return (int)syscall4(SYS_SIGNAL, SIGNAL_MASK, how, &set, old); }
#endif
static inline int signal_send(int64_t pid, int signal)
{ return (int)syscall3(SYS_SIGNAL, SIGNAL_SEND, pid, signal); }
static inline int signal_send_thread(int64_t thread_id, int signal)
{ return (int)syscall3(SYS_SIGNAL, SIGNAL_SEND_THREAD, thread_id, signal); }
static inline int signal_pending(uint64_t *out)
{ return (int)syscall2(SYS_SIGNAL, SIGNAL_PENDING, out); }
#ifndef KOVALEN_MUSL
/* Sleep with `mask` until a handler has run: -EINTR. */
static inline int signal_suspend(uint64_t mask)
{ return (int)syscall2(SYS_SIGNAL, SIGNAL_SUSPEND, &mask); }
/* The calling thread's alternate signal stack (K96): set (new_stack) and/or
 * read (old) it; either may be NULL. Handlers installed with SIGNAL_ONSTACK
 * run on it - how a program catches running out of stack. */
static inline int signal_altstack(const struct signal_stack *new_stack,
                                  struct signal_stack *old)
{ return (int)syscall3(SYS_SIGNAL, SIGNAL_ALTSTACK, new_stack, old); }

#endif

/* ---------------------------------------------------------------------------
 * Pipes (abi/pipe.h). Read and write the ends with file_read and
 * file_write; close them with handle_close.
 * ------------------------------------------------------------------------- */
/* ends[0] = read end, ends[1] = write end (both -1 on failure).
 * flags: PIPE_NONBLOCK. */
static inline int pipe_create(int ends[2], uint32_t flags)
{
    int32_t raw[2] = { -1, -1 };
    int r = (int)syscall3(SYS_PIPE, PIPE_CREATE, raw, flags);
    ends[0] = r == 0 ? raw[0] : -1;     /* -1 on failure: no handle */
    ends[1] = r == 0 ? raw[1] : -1;
    return r;
}
static inline int pipe_set_flags(int handle, uint32_t flags)
{ return (int)syscall3(SYS_PIPE, PIPE_SET_FLAGS, handle, flags); }
static inline int pipe_get_flags(int handle)
{ return (int)syscall2(SYS_PIPE, PIPE_GET_FLAGS, handle); }
/* Bytes waiting in the pipe now. */
static inline long pipe_available(int handle)
{ return syscall2(SYS_PIPE, PIPE_AVAILABLE, handle); }
/* spawn() with standard input, output and error given as handles (or
 * PIPE_SPAWN_INHERIT: as spawn would). The child's pid, or an error. */
static inline int64_t spawn_with(const char *program, const char *const *argv, size_t argc,
                                 int input, int output, int error)
{
    struct pipe_spawn request = {
        .program = (uint64_t)(uintptr_t)program, .argv = (uint64_t)(uintptr_t)argv,
        .argc = argc, .std = { input, output, error }, .flags = 0,
    };
    return syscall2(SYS_PIPE, PIPE_SPAWN, &request);
}

/* ---------------------------------------------------------------------------
 * Process handles, service groups, process 1 (abi/process.h)
 * ------------------------------------------------------------------------- */
/* A handle to process `pid` (root, or an ancestor of it): readable in
 * handle_wait once it has ended. */
static inline int process_open(int64_t pid)
{ return (int)syscall2(SYS_PROCESS, PROCESS_OPEN, pid); }
/* What a process handle's process is doing, or how it ended. */
static inline int process_status(int handle, struct process_status *out)
{ return (int)syscall3(SYS_PROCESS, PROCESS_STATUS, handle, out); }
/* Start a program as abi/process.h's PROCESS_SPAWN says; fills *out (its
 * pid, group and a process handle). The child's pid, or an error. */
static inline int64_t process_spawn(const struct process_spawn *request,
                                    struct process_spawned *out)
{ return syscall3(SYS_PROCESS, PROCESS_SPAWN, request, out); }
/* PROCESS_SPAWN_AS (abi/process.h): start a program as another account,
 * after its password (su, sudo). The child's pid, or an error. With
 * request NULL nothing is started: -EFAULT says this program may ask
 * (no agent, in the foreground), before anyone types a password. */
static inline int64_t process_spawn_as(const struct process_spawn_as *request,
                                       struct process_spawned *out)
{ return syscall3(SYS_PROCESS, PROCESS_SPAWN_AS, request, out); }
/* `signal` to every running process of `group` (root): how many. */
static inline long process_group_signal(int64_t group, int signal)
{ return syscall3(SYS_PROCESS, PROCESS_GROUP_SIGNAL, group, signal); }
/* Running processes of `group` (root). */
static inline long process_group_count(int64_t group)
{ return syscall2(SYS_PROCESS, PROCESS_GROUP_COUNT, group); }
/* Resource groups (abi/process.h): a handle, its limits and numbers, a
 * program started in it, and every process in it killed at once. */
static inline int rgroup_create(const struct process_rgroup_limits *limits)
{ return (int)syscall2(SYS_PROCESS, PROCESS_RGROUP_CREATE, limits); }
static inline int rgroup_set_limits(int group, const struct process_rgroup_limits *limits)
{ return (int)syscall3(SYS_PROCESS, PROCESS_RGROUP_LIMITS, group, limits); }
static inline int rgroup_stats(int group, struct process_rgroup_stats *out)
{ return (int)syscall3(SYS_PROCESS, PROCESS_RGROUP_STATS, group, out); }
static inline int64_t rgroup_spawn(const struct process_spawn_env *request, int group,
                                   struct process_spawned *out)
{ return syscall4(SYS_PROCESS, PROCESS_RGROUP_SPAWN, request, group, out); }
static inline long rgroup_kill(int group)
{ return syscall2(SYS_PROCESS, PROCESS_RGROUP_KILL, group); }
/* K1430: the process and handle limits (and END ON LIMIT, root's), and
 * which limits refused a member (PROCESS_RGROUP_PASSED_* bits). */
static inline int rgroup_set_more_limits(int group, const struct process_rgroup_more_limits *l)
{ return (int)syscall3(SYS_PROCESS, PROCESS_RGROUP_MORE_LIMITS, group, l); }
static inline long rgroup_passed(int group)
{ return syscall2(SYS_PROCESS, PROCESS_RGROUP_PASSED, group); }
/* K835 (abi/process.h, MEMORY BANDS): move program `pid` (0: the
 * caller) to MEMORY_BAND_APPS or MEMORY_BAND_BACKGROUND - which programs
 * are ended last when RAM runs out. 0, or -EPERM (another account's, or
 * a service), -EACCES (an agent asking for APPS), -EINVAL (another
 * band), -ESRCH (not running). Its band now is in STATS_PROCESS's flags
 * (PROCESS_DETAIL_BAND_MASK, abi/stats.h). */
static inline int64_t process_memory_band(int64_t pid, unsigned band)
{ return syscall3(SYS_PROCESS, PROCESS_MEMORY_BAND, pid, band); }
/* K814 (abi/process.h PROCESS_PROGRAM_KEY): this boot program's own
 * secret key for its account, for sealing what it keeps in the person's
 * folders. 0, -EPERM (not from /bin), -EACCES (an agent), -EAGAIN (ask
 * again a moment later). */
static inline int program_key(uint8_t out[PROGRAM_KEY_BYTES])
{ return (int)syscall2(SYS_PROCESS, PROCESS_PROGRAM_KEY, out); }
/* Collect any ended child (pid -1): its pid and *code, -ECHILD (none),
 * -EAGAIN (WAIT_NO_HANG: none ended yet). */
static inline int64_t wait_any(int *code, unsigned flags)
{ return syscall3(SYS_WAIT, -1, code, flags); }

/* The session manager only (abi/session.h): SYS_SESSION. */
static inline long session_call(unsigned op, uint64_t a, uint64_t b)
{ return syscall3(SYS_SESSION, op, a, b); }

/* Process 1 only (-EPERM for everyone else). */
static inline int init_log(unsigned level, const char *line)
{ return (int)syscall4(SYS_INIT, INIT_LOG, level, line, strlen(line)); }
static inline int init_power(unsigned action)
{ return (int)syscall2(SYS_INIT, INIT_POWER, action); }
static inline long init_boot_options(char *out, size_t capacity)
{ return syscall3(SYS_INIT, INIT_BOOT_OPTIONS, out, capacity); }
static inline int init_rescue(const char *reason)
{ return (int)syscall3(SYS_INIT, INIT_RESCUE, reason, strlen(reason)); }

/* ---------------------------------------------------------------------------
 * The kernel log, for every program (abi/log.h, K144). The kernel puts
 * the program's name, pid and account in front; at most LOG_BURST lines
 * at once, then 4 a second (more are dropped, counted and said).
 *
 *   program_log(LOG_PROBLEM, "can't read %s: %s", path, error_name(err));
 *
 * level LOG_INFO, LOG_WARNING or LOG_PROBLEM (the last two are in `log
 * problems` and the System Monitor's counts). Returns the bytes kept, or
 * -EAGAIN (over the limit), -EINVAL, -EFAULT. Formats into a buffer on
 * the stack and makes one system call: safe in a signal handler.
 * ------------------------------------------------------------------------- */
static inline long log_write(unsigned level, const char *text, size_t length)
{ return syscall4(SYS_LOG, LOG_WRITE, level, text, length); }
/* Root: the newest program lines from *cursor on (abi/log.h, LOG_READ). */
static inline long log_read(uint64_t *cursor, struct log_record *out, size_t max)
{ return syscall4(SYS_LOG, LOG_READ, cursor, out, max); }
/* Root: where the boot before's kernel log is kept (LOG_PREVIOUS_PATH):
 * 0, -ENOENT (no system disk), -EPERM. */
static inline int log_previous_path(char *out, size_t size)
{ return (int)syscall4(SYS_LOG, LOG_PREVIOUS_PATH, out, size, 0); }
long program_log(unsigned level, const char *format, ...) PRINTF_FORMAT(2, 3);

/* ---------------------------------------------------------------------------
 * Small helpers (util.c)
 * ------------------------------------------------------------------------- */
/* "Something is badly wrong": print the message and exit with code 134. */
__attribute__((noreturn)) void abort_with(const char *message);
/* Parse a decimal number (optional leading '-'); false if it isn't one. */
bool        parse_int(const char *text, int64_t *out);
/* Describe an exit code: "0", "killed", "crashed: page fault", ... */
void        describe_exit_code(int code, char *buffer, size_t size);

#define ABORT_EXIT_CODE 134

#ifndef KOVALEN_MUSL                    /* musl's: <assert.h> */
#define assert(condition)                                                    \
    do {                                                                     \
        if (!(condition))                                                    \
            abort_with("assertion failed: " #condition " (" __FILE__ ")");   \
    } while (0)
#endif

int main(int argc, char **argv);

#endif

/*
 * kovalen_impl.h - shared by the translation layer's files (src/kovalen/):
 * Kovalen's ABI headers, raw system calls, the descriptor table's
 * internal functions. Included only by the files of src/kovalen/, never by musl's
 * own sources (see the note at the top of kovalen_syscall.h).
 */
#ifndef KOVALEN_IMPL_H
#define KOVALEN_IMPL_H

#include <stdint.h>
#include <stddef.h>
#include "kovalen_syscall.h"
#include "abi/syscall.h"
#include "abi/file.h"
#include "abi/pipe.h"
#include "abi/clock.h"
#include "abi/memory.h"
#include "abi/thread.h"
#include "abi/socket.h"
#include "abi/signal.h"
#include "abi/process.h"

#define hidden __attribute__((__visibility__("hidden")))

/* Kovalen system calls with any number of arguments (all 64-bit). */
#define KV0(n)               __kv_raw5((n), 0, 0, 0, 0, 0)
#define KV1(n, a)            __kv_raw5((n), (long)(a), 0, 0, 0, 0)
#define KV2(n, a, b)         __kv_raw5((n), (long)(a), (long)(b), 0, 0, 0)
#define KV3(n, a, b, c)      __kv_raw5((n), (long)(a), (long)(b), (long)(c), 0, 0)
#define KV4(n, a, b, c, d)   __kv_raw5((n), (long)(a), (long)(b), (long)(c), (long)(d), 0)
#define KV5(n, a, b, c, d, e) __kv_raw5((n), (long)(a), (long)(b), (long)(c), (long)(d), (long)(e))

/* Linux's error numbers this file uses (the same as Kovalen's, which is
 * checked in dispatch.c; spelled out so musl's <errno.h> isn't needed
 * next to the ABI headers). */
#define KE_PERM     1
#define KE_NOENT    2
#define KE_INTR     4
#define KE_IO       5
#define KE_BADF     9
#define KE_AGAIN    11
#define KE_NOMEM    12
#define KE_ACCES    13
#define KE_FAULT    14
#define KE_EXIST    17
#define KE_NOTDIR   20
#define KE_ISDIR    21
#define KE_INVAL    22
#define KE_MFILE    24
#define KE_NOTTY    25
#define KE_SPIPE    29
#define KE_RANGE    34
#define KE_NOSYS    38
#define KE_CHILD    10
#define KE_SRCH     3
#define KE_2BIG     7
#define KE_NOSPC    28
#define KE_PIPE     32
#define KE_NAMETOOLONG 36
#define KE_NOTEMPTY 39
#define KE_LOOP     40
#define KE_TIMEDOUT 110
#define KE_OPNOTSUPP 95

/* One descriptor table entry (kovalen_syscall.h). */
static inline unsigned long long kv_fd_entry(int handle, unsigned kind, unsigned flags)
{
	return (unsigned long long)(unsigned)handle | ((unsigned long long)kind << 32) |
	       ((unsigned long long)(flags & 0xff) << 40);
}

/* The entry of `fd`, with descriptors 0-2 resolved on first use; 0 if
 * fd is not open (or out of range). */
hidden unsigned long long __kv_fd_get(long fd);
/* A new descriptor (the lowest free one at or above `minimum`) for an
 * entry; -EMFILE when none is free. Takes a reference on the handle. */
hidden int __kv_fd_install(unsigned long long entry, int minimum);
/* Does a descriptor name Kovalen handle h already? */
hidden int __kv_handle_named(int h);
/* process.c: THREAD_SET_NAME / THREAD_GET_NAME (abi/thread.h, K587),
 * Linux's negative errors; tid 0 is the calling thread. */
hidden long __kv_thread_set_name(long tid, const char *name);
hidden long __kv_thread_get_name(long tid, char *out, unsigned long size);
/* arena.c: small private anonymous mappings cut from shared chunks. */
#define ARENA_MAX_PAGES 32UL                    /* 128 KiB at most */
hidden unsigned long __kv_arena_alloc(unsigned long length);
hidden int __kv_arena_touches(unsigned long address, unsigned long end);
hidden long __kv_arena_unmap(unsigned long address, unsigned long end);
hidden void __kv_arena_foreign(unsigned long address, unsigned long end);
hidden void __kv_arena_protected(unsigned long address, unsigned long end);
hidden long __kv_close(long fd);
/* Descriptors 0-2 looked at: before any call that makes a handle. */
hidden void __kv_std_resolve(void);
hidden long __kv_dup3(long old, long new_fd, long flags);
hidden long __kv_fcntl(long fd, long cmd, long arg);
hidden long __kv_ioctl(long fd, long request, long arg);
hidden long __kv_lseek(long fd, long offset, long whence);
hidden long __kv_readv(long fd, const void *iov, long count);
hidden long __kv_writev(long fd, const void *iov, long count);

hidden long __kv_munmap(long address, long length);
hidden long __kv_mprotect(long address, long length, long prot);
hidden long __kv_madvise(long address, long length, long advice);
hidden long __kv_msync(long address, long length, long flags);

hidden long __kv_clock_getres(long clock, void *ts);
hidden long __kv_nanosleep(const void *request, void *remaining);
hidden long __kv_clock_nanosleep(long clock, long flags, const void *request, void *remaining);
hidden long __kv_getrandom(void *buffer, long size, long flags);


/* Blocking Kovalen calls: a cancellation point (musl's __syscall_cp) makes
 * them through __kv_cp_syscall, where pthread_cancel can stop them
 * (thread/x86_64/syscall_cp.c); otherwise plain. */
hidden long __kv_block(long n, long a, long b, long c, long d, long e);
#define KVB2(n, a, b)          __kv_block((n), (long)(a), (long)(b), 0, 0, 0)
#define KVB3(n, a, b, c)       __kv_block((n), (long)(a), (long)(b), (long)(c), 0, 0)
#define KVB4(n, a, b, c, d)    __kv_block((n), (long)(a), (long)(b), (long)(c), (long)(d), 0)
#define KVB5(n, a, b, c, d, e) __kv_block((n), (long)(a), (long)(b), (long)(c), (long)(d), (long)(e))

/* Read-ahead of the console (poll.c looks, fd.c's console read takes it
 * first). */
hidden long __kv_console_take(void *buffer, unsigned long size);
hidden int  __kv_console_ready(long timeout_ms);
hidden long __kv_console_ioctl(long request, long arg);
hidden void __kv_console_prepare(void);

/* file.c */
hidden const char *__kv_handle_path(int h);
hidden void __kv_set_handle_path(int h, const char *absolute);
hidden long __kv_resolve(long dirfd, const char *path, char *out);
hidden long __kv_openat(long dirfd, const char *path, long flags, long mode);
hidden long __kv_fstat(long fd, void *out);
hidden long __kv_fstatat(long dirfd, const char *path, void *out, long flags);
hidden long __kv_faccessat(long dirfd, const char *path, long mode, long flags);
hidden long __kv_getdents64(long fd, void *buffer, long size);
hidden long __kv_dir_rewind(int h);
hidden void __kv_handle_opened(int h);
hidden long __kv_mkdirat(long dirfd, const char *path, long mode);
hidden long __kv_unlinkat(long dirfd, const char *path, long flags);
hidden long __kv_renameat(long olddir, const char *from, long newdir, const char *to,
                          long flags);
hidden long __kv_chdir(const char *path);
hidden long __kv_fchdir(long fd);
hidden long __kv_getcwd(char *buffer, long size);
hidden long __kv_fchmodat(long dirfd, const char *path, long mode, long flags);
hidden long __kv_fchmod(long fd, long mode);
hidden long __kv_fchownat(long dirfd, const char *path, long uid, long gid, long flags);
hidden long __kv_utimensat(long dirfd, const char *path, const void *times, long flags);
hidden long __kv_futimesat(long dirfd, const char *path, const void *tv);
hidden long __kv_utime(const char *path, const void *buf);
hidden long __kv_symlinkat(const char *target, long dirfd, const char *path);
hidden long __kv_linkat(long olddir, const char *from, long newdir, const char *to, long flags);
hidden long __kv_readlinkat(long dirfd, const char *path, char *buffer, long size);
hidden long __kv_statfs(const char *path, void *out);
hidden long __kv_fstatfs(long fd, void *out);
hidden long __kv_ftruncate(long fd, long length);
hidden long __kv_truncate(const char *path, long length);
hidden long __kv_fsync(long fd);
hidden long __kv_syncfs(long fd);
hidden long __kv_pread(long fd, void *buffer, long size, long offset, int write);
hidden long __kv_pipe2(int *fds, long flags);
hidden long __kv_fcntl_lock(long fd, long cmd, void *arg);
hidden long __kv_flock(long fd, long op);
hidden long __kv_umask(long mask);

/* socket.c */
struct kv_msghdr;
hidden long __kv_socket(long domain, long type, long protocol);
hidden long __kv_socketpair(long domain, long type, long protocol, int *fds);
hidden long __kv_bind(long fd, const void *addr, long len);
hidden long __kv_connect(long fd, const void *addr, long len);
hidden long __kv_listen(long fd, long backlog);
hidden long __kv_accept4(long fd, void *addr, unsigned *lenp, long flags);
hidden long __kv_shutdown(long fd, long how);
hidden long __kv_sockname(long fd, void *addr, unsigned *lenp, int peer);
/* K465: -EPIPE from a socket send also raises SIGPIPE unless nosignal. */
hidden long __kv_send_result(long r, int nosignal);
hidden long __kv_sendto(long fd, const void *data, long size, long flags, const void *addr,
                        long alen);
hidden long __kv_recvfrom(long fd, void *buffer, long size, long flags, void *addr,
                          unsigned *alenp);
hidden long __kv_sendmsg(long fd, const struct kv_msghdr *m, long flags);
hidden long __kv_recvmsg(long fd, struct kv_msghdr *m, long flags);
hidden long __kv_sendmmsg(long fd, void *vec, long vlen, long flags);
hidden long __kv_recvmmsg(long fd, void *vec, long vlen, long flags, void *timeout);
/* readv/writev on a socket: recvmsg/sendmsg without address or flags. */
hidden long __kv_sock_readv(long fd, const void *iov, long count);
hidden long __kv_sock_writev(long fd, const void *iov, long count);
hidden long __kv_setsockopt(long fd, long level, long name, const void *value, long len);
hidden long __kv_getsockopt(long fd, long level, long name, void *value, unsigned *lenp);

/* signal.c */
hidden long __kv_sigaction(long sig, const void *act, void *old, long size);
hidden long __kv_sigpending(void *set, long size);
hidden long __kv_sigsuspend(const void *set, long size);
hidden long __kv_sigtimedwait(const void *set, void *info, const void *timeout, long size);
hidden long __kv_sigaltstack(const void *ss, void *old);
hidden long __kv_kill(long pid, long sig);
hidden long __kv_tgkill(long tgid, long tid, long sig);
hidden long __kv_sigqueueinfo(long pid, long sig, const void *info);
hidden long __kv_tgsigqueueinfo(long tgid, long tid, long sig, const void *info);
hidden long __kv_pause(void);

/* poll.c */
hidden long __kv_poll(void *fds, long n, long timeout_ms);
hidden long __kv_poll_mask(void *fds, long n, long timeout_ms, const uint64_t *mask);
/* __kv_poll_mask that also returns (maybe 0) once pipe handle `wake` is
 * readable: epoll_wait's "the interest list changed" (events.c). */
hidden long __kv_poll_wake(void *fds, long n, long timeout_ms, const uint64_t *mask, int wake);
hidden long __kv_ppoll(void *fds, long n, const void *ts, const void *mask, long size);
hidden long __kv_pselect(long n, void *r, void *w, void *e, const void *ts, long tv_us,
                         const void *mask_arg);

/* process.c */
hidden long __kv_wait4(long pid, int *status, long options, void *rusage);
hidden long __kv_waitid(long type, long id, void *info, long options, void *rusage);
hidden long __kv_getppid(void);
/* src/thread/kovalen_robust.c (K234) */
hidden long __kv_get_robust_list(long tid, void **head, size_t *length);
hidden long __kv_execve(const char *path, char *const *argv, char *const *envp);
/* K1242: the signals a new program starts with (PROCESS_SPAWN_SIGNALS). */
struct kv_spawn_signals {
	unsigned long long blocked;     /* its first thread's mask      */
	unsigned long long ignored;     /* at SIGNAL_IGNORE             */
};
/* What a program exec'ed or spawned from this one inherits now: this
 * thread's mask and the ignored signals (not SIGKILL; not musl's own
 * 32-34, which the child's library sets up itself). */
hidden void __kv_spawn_signals_now(struct kv_spawn_signals *out);
hidden long __kv_spawn(const char *path, char *const *argv, char *const *envp,
                       const int *std_fds, const char *cwd, int new_group,
                       const struct kv_spawn_signals *signals);
hidden long __kv_sched(long n, long a, long b, long c);
hidden long __kv_getrusage(long who, void *out);
hidden long __kv_times(void *out);
hidden long __kv_sysinfo(void *out);
hidden long __kv_prctl(long op, long a, long b, long c, long d);

/* timer.c */
hidden long __kv_setitimer(long which, const void *value, void *old);
hidden long __kv_getitimer(long which, void *value);
hidden long __kv_alarm(long seconds);
hidden long __kv_timer_create(long clock, void *sev, int *id);
hidden long __kv_timer_settime(long id, long flags, const void *value, void *old);
hidden long __kv_timer_gettime(long id, void *value);
hidden long __kv_timer_getoverrun(long id);
/* A timer's signal taken: fills siginfo's timer part (K241); -1 if
 * `value` names no live timer. */
hidden int __kv_timer_taken(int sig, unsigned long long value, void *siginfo);
/* `sig` thrown away or taken without a timer's value: no timer waits on it. */
hidden void __kv_timer_signal_dropped(int sig);
/* signal.c: whether `sig` sent now would be thrown away (ignored). */
hidden int __kv_signal_discarded(int sig);
hidden long __kv_timer_delete(long id);

/* time.c: nanoseconds on the monotonic clock. */
hidden unsigned long long __kv_monotonic_ns(void);

/* events.c: the layer's own objects behind KV_FD_OBJ descriptors. */
hidden void __kv_obj_ref(int obj);
hidden void __kv_obj_unref(int obj);
hidden long __kv_obj_read(int obj, void *buffer, unsigned long size, unsigned fd_flags);
hidden long __kv_obj_write(int obj, const void *data, unsigned long size, unsigned fd_flags);
/* What one SYS_HANDLE_WAIT of poll.c waits on, gathered from every
 * descriptor (K245): the handles (items[k] reports for pollfd slot[k],
 * or slot -1: only a wake-up - an object to be looked at again), the
 * signals whose arrival ends the wait (a signalfd's set: struct
 * handle_wait_signals' watch), and whether something can only be looked
 * at in slices (the console inside an epoll, more handles than one wait
 * takes). */
struct kv_wait_build {
	struct handle_wait items[HANDLE_WAIT_MAX];
	short slot[HANDLE_WAIT_MAX];
	int count;
	uint64_t watch;
	int slices;
};
/* Add a wake-up only handle (no room: b->slices). */
hidden void __kv_wait_wake(struct kv_wait_build *b, int handle, unsigned wanted);
/* For poll: what obj is ready for now (POLL* bits of `events`); when not,
 * what would tell that it may have become ready goes into `b`. */
hidden short __kv_obj_poll(int obj, short events, struct kv_wait_build *b);
/* events.c: the system calls. */
hidden long __kv_eventfd2(unsigned long initial, long flags);
hidden long __kv_timerfd_create(long clock, long flags);
hidden long __kv_timerfd_settime(long fd, long flags, const void *value, void *old);
hidden long __kv_timerfd_gettime(long fd, void *value);
hidden long __kv_signalfd4(long fd, const void *mask, long size, long flags);
hidden long __kv_epoll_create1(long flags);
/* Descriptor fd, whose table entry was `entry`, was closed (or replaced
 * by dup2): drop its entries from every epoll (events.c, K645). Call it
 * before the entry's last reference goes, so no new descriptor can have
 * the same file yet. */
hidden void __kv_epoll_forget(long fd, unsigned long long entry);
hidden long __kv_epoll_ctl(long epfd, long op, long fd, const void *event);
hidden long __kv_epoll_pwait(long epfd, void *events, long max, long timeout,
                             const void *mask, long mask_size);
hidden long __kv_memfd_create(const char *name, long flags);
/* timer.c, for timerfd: a timer slot whose expiry calls
 * __kv_timerfd_fired(obj, how many periods) instead of sending a signal. */
hidden long __kv_timer_fd_create(long clock, int obj);
hidden long __kv_timer_fd_arm(int slot, long flags, const void *value, void *old);
hidden long __kv_timer_fd_get(int slot, void *value);
hidden void __kv_timer_fd_delete(int slot);
hidden void __kv_timerfd_fired(int obj, unsigned long long periods);

/* RLIMIT_NOFILE: the soft and hard limits on descriptor numbers (fd.c). */
extern hidden int __kv_fd_limit, __kv_fd_hard_limit;

#endif

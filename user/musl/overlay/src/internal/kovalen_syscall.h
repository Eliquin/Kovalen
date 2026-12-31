/*
 * kovalen_syscall.h - the bottom of Kovalen's musl: its Linux system
 * calls become Kovalen's here, inside the C library (docs/MUSL.md).
 *
 * musl asks for everything through __syscallN(n, ...) with Linux's call
 * numbers (arch/x86_64/syscall_arch.h, which is Kovalen's in this port).
 * There is no Linux system call interface in Kovalen's kernel: each call
 * is translated by __kv_syscall below. n is a constant at almost every
 * call site, so the switch folds away at compile time:
 *   - the hot calls (read, write, clock_gettime, futex wait/wake, mmap,
 *     sched_yield, getpid...) become a few inline instructions and ONE
 *     Kovalen system call (the fast paths below);
 *   - everything else is one call to __kv_dispatch (src/kovalen/), which
 *     translates arguments, structures and errors.
 *
 * This header must not include Kovalen's ABI headers (src/abi/): it is
 * seen by every musl source file, and some names there (FUTEX_WAIT as
 * 0u, ...) differ in spelling from musl's own. Its KV_ numbers are
 * checked against the ABI headers in src/kovalen/dispatch.c.
 */
#ifndef KOVALEN_SYSCALL_H
#define KOVALEN_SYSCALL_H

/* Kovalen system call numbers used inline (abi/syscall.h). */
#define KV_SYS_EXIT            0
#define KV_SYS_CONSOLE_WRITE   1
#define KV_SYS_CONSOLE_READ    2
#define KV_SYS_GETPID          6
#define KV_SYS_YIELD           10
#define KV_SYS_FILE_READ       22
#define KV_SYS_FILE_WRITE      23
#define KV_SYS_THREAD          71
#define KV_SYS_FUTEX           72
#define KV_SYS_CLOCK           77
#define KV_SYS_MEMORY          78
#define KV_THREAD_SET_TLS      5
#define KV_FUTEX_WAKE          1
#define KV_CLOCK_OP_GET        0
#define KV_EUNTRUSTED          140      /* Kovalen's own error (abi/errno.h) */
#define KV_ENOTREADY           141      /* Kovalen's own error (abi/errno.h) */
#define KV_ESHUTTINGDOWN       142      /* Kovalen's own error (abi/errno.h) */

#ifdef KOVALEN_HOST_FUZZ
/* Built on the build machine for the host fuzzer (tools/fuzz/musl/): the
 * kernel is a made-up one there, which answers from the fuzzer's input. */
long __kv_raw5(long n, long a1, long a2, long a3, long a4, long a5);
static __inline long __kv_raw3(long n, long a1, long a2, long a3)
{
	return __kv_raw5(n, a1, a2, a3, 0, 0);
}
#else
/* The raw Kovalen system call: rax = number, rdi rsi rdx r10 r8 =
 * arguments, rax = result (negative: -error). rcx and r11 are clobbered,
 * as by every `syscall`. */
static __inline long __kv_raw5(long n, long a1, long a2, long a3, long a4, long a5)
{
	unsigned long ret;
	register long r10 __asm__("r10") = a4;
	register long r8 __asm__("r8") = a5;
	__asm__ __volatile__ ("syscall" : "=a"(ret) : "a"(n), "D"(a1), "S"(a2),
	                      "d"(a3), "r"(r10), "r"(r8) : "rcx", "r11", "memory");
	return ret;
}

static __inline long __kv_raw3(long n, long a1, long a2, long a3)
{
	unsigned long ret;
	__asm__ __volatile__ ("syscall" : "=a"(ret) : "a"(n), "D"(a1), "S"(a2), "d"(a3)
	                      : "rcx", "r11", "memory");
	return ret;
}
#endif

/* Kovalen's error numbers are Linux's, but for its own EUNTRUSTED
 * (a program in a place not trusted to hold programs): EACCES there;
 * ENOTREADY (the random generator not ready yet, K470): EAGAIN; and
 * ESHUTTINGDOWN (the computer is shutting down, K1106): EBUSY, what such
 * a refusal said before. */
static __inline long __kv_err(long r)
{
	if (r == -KV_ENOTREADY)
		return -11;                     /* EAGAIN */
	if (r == -KV_ESHUTTINGDOWN)
		return -16;                     /* EBUSY */
	return r == -KV_EUNTRUSTED ? -13 /* EACCES */ : r;
}

/* A read or write: also a handle used the wrong way round (Kovalen's
 * -EPERM, the handle lacks the right) is Unix's -EBADF. */
static __inline long __kv_rw_err(long r)
{
	return r == -1 ? -9 /* EBADF */ : __kv_err(r);
}

/*
 * THE DESCRIPTOR TABLE (src/kovalen/fd.c)
 * A Linux file descriptor is musl's index into __kv_fds, one 64-bit word
 * per descriptor read with a single load: the Kovalen handle in the low
 * 32 bits, what kind of thing it is (KV_FD_*) in the next 8, the
 * descriptor's flags (KV_FDF_*) in the next 8. 0 is a free descriptor.
 * Descriptors 0-2 start as KV_FD_STD: resolved on first use to the
 * program's standard handle if it was given one (a pipe or a file,
 * abi/pipe.h), or else to the console.
 */
#define KV_FD_MAX       1024
#define KV_FD_FREE      0
#define KV_FD_STD       1       /* 0-2, not looked at yet           */
#define KV_FD_CONSOLE   2       /* the program's console (no handle) */
#define KV_FD_FILE      3
#define KV_FD_DIR       4
#define KV_FD_PIPE      5
#define KV_FD_SOCKET    6
#define KV_FD_OBJ       7       /* a layer object (events.c): eventfd,
                                 * timerfd, signalfd, epoll; the "handle"
                                 * field is its number there          */
#define KV_FDF_CLOEXEC  1u      /* FD_CLOEXEC: closed by execve's stand-in (process.c) */
#define KV_FDF_NONBLOCK 2u      /* O_NONBLOCK                        */
#define KV_FDF_APPEND   4u      /* O_APPEND                          */
#define KV_FDF_RDONLY   8u      /* opened for reading only           */
#define KV_FDF_WRONLY   16u     /* opened for writing only           */
#define KV_FDF_DATAGRAM 32u     /* a socket: UDP (socket.c receives
                                 * with SOCKET_RECV_DATAGRAM)        */

extern unsigned long long __kv_fds[KV_FD_MAX] __attribute__((__visibility__("hidden")));

#define KV_FD_HANDLE(e) ((int)(unsigned)(e))
#define KV_FD_KIND(e)   ((unsigned)((e) >> 32) & 0xffu)
#define KV_FD_FLAGS(e)  ((unsigned)((e) >> 40) & 0xffu)

/* The out-of-line half (src/kovalen/). */
__attribute__((__visibility__("hidden")))
long __kv_dispatch(long n, long a, long b, long c, long d, long e, long f);
__attribute__((__visibility__("hidden")))
long __kv_read_slow(int fd, void *buffer, unsigned long size);
__attribute__((__visibility__("hidden")))
long __kv_write_slow(int fd, const void *data, unsigned long size);
__attribute__((__visibility__("hidden")))
long __kv_clock_gettime(long clock, void *ts);
__attribute__((__visibility__("hidden")))
long __kv_futex(long address, long op, long value, long timeout, long address2, long value3);
__attribute__((__visibility__("hidden")))
long __kv_mmap(long address, long length, long prot, long flags, long fd, long offset);

/* A read (writing 0) or write (1) on descriptor fd did all there was to
 * do now - EAGAIN, or fewer bytes than asked - or an accept took a
 * connection: an edge-triggered epoll entry for it may report again, as
 * Linux reports a new edge when new data or room comes (src/kovalen/
 * events.c, K645). */
__attribute__((__visibility__("hidden")))
void __kv_again(long fd, int writing);

/* After a read or write of `size` bytes on fd that gave r: EAGAIN or a
 * short transfer re-arms (above). A full one doesn't: there may be more,
 * and an edge-triggered program reads on until it is short. 0 (the end)
 * doesn't either: the end is reported once. */
static __inline void __kv_rearm(long fd, int writing, long r, unsigned long size)
{
	if (r == -11 /* EAGAIN */ || (r > 0 && (unsigned long)r < size))
		__kv_again(fd, writing);
}

/* read(2) on a file or pipe: one Kovalen call. Everything else (the
 * console, sockets, descriptors 0-2 not looked at yet, bad ones) goes
 * through the slow path. */
static __inline long __kv_read(long fd, long buffer, long size)
{
	if ((unsigned long)fd < KV_FD_MAX) {
		unsigned long long e = __atomic_load_n(&__kv_fds[fd], __ATOMIC_RELAXED);
		unsigned kind = KV_FD_KIND(e);
		if ((kind == KV_FD_FILE || kind == KV_FD_PIPE) && !(KV_FD_FLAGS(e) & KV_FDF_WRONLY)) {
			long r = __kv_rw_err(__kv_raw3(KV_SYS_FILE_READ, KV_FD_HANDLE(e), buffer, size));
			if (kind == KV_FD_PIPE)     /* (a file is never in an epoll) */
				__kv_rearm(fd, 0, r, (unsigned long)size);
			return r;
		}
	}
	return __kv_read_slow(fd, (void *)buffer, size);
}

static __inline long __kv_write(long fd, long data, long size)
{
	if ((unsigned long)fd < KV_FD_MAX) {
		unsigned long long e = __atomic_load_n(&__kv_fds[fd], __ATOMIC_RELAXED);
		unsigned kind = KV_FD_KIND(e);
		if ((kind == KV_FD_FILE || kind == KV_FD_PIPE) && !(KV_FD_FLAGS(e) & KV_FDF_RDONLY)) {
			long r = __kv_rw_err(__kv_raw3(KV_SYS_FILE_WRITE, KV_FD_HANDLE(e), data, size));
			if (kind == KV_FD_PIPE)     /* (a file is never in an epoll) */
				__kv_rearm(fd, 1, r, (unsigned long)size);
			return r;
		}
		if (kind == KV_FD_CONSOLE)
			return __kv_raw3(KV_SYS_CONSOLE_WRITE, data, size, 0);
	}
	return __kv_write_slow(fd, (const void *)data, size);
}

/* Linux system call numbers (x86-64) of the fast paths. Spelled out, not
 * taken from <sys/syscall.h>, so this header stands alone; checked in
 * src/kovalen/dispatch.c. */
#define KV_LINUX_read            0
#define KV_LINUX_write           1
#define KV_LINUX_mmap            9
#define KV_LINUX_sched_yield     24
#define KV_LINUX_getpid          39
#define KV_LINUX_futex           202
#define KV_LINUX_clock_gettime   228

static __inline long __kv_syscall(long n, long a, long b, long c, long d, long e, long f)
{
	switch (n) {
	case KV_LINUX_read:
		return __kv_read(a, b, c);
	case KV_LINUX_write:
		return __kv_write(a, b, c);
	case KV_LINUX_clock_gettime:
		return __kv_clock_gettime(a, (void *)b);
	case KV_LINUX_futex:
		/* FUTEX_WAKE (with or without FUTEX_PRIVATE): one Kovalen call,
		 * the count clamped to what Kovalen takes. Others: out of line. */
		if ((b & ~128L) == 1)
			return __kv_raw5(KV_SYS_FUTEX, KV_FUTEX_WAKE, a,
			                 c < 0 ? 0x7fffffffL : c, 0, 0);
		return __kv_futex(a, b, c, d, e, f);
	case KV_LINUX_mmap:
		return __kv_mmap(a, b, c, d, e, f);
	case KV_LINUX_sched_yield:
		return __kv_raw3(KV_SYS_YIELD, 0, 0, 0);
	case KV_LINUX_getpid:
		return __kv_raw3(KV_SYS_GETPID, 0, 0, 0);
	default:
		return __kv_dispatch(n, a, b, c, d, e, f);
	}
}

#endif

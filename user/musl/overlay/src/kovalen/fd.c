/*
 * fd.c - Linux file descriptors on top of Kovalen handles (docs/MUSL.md,
 * "Descriptors").
 *
 * WHY A TABLE
 * A Kovalen program's handles are small numbers too, but they are not
 * Unix descriptors: a program whose standard input, output and error were
 * not redirected has NO handles 0-2 (it writes to its console with
 * SYS_CONSOLE_WRITE), so the first file it opens would get handle 0 - and
 * C programs rely on 0, 1 and 2 meaning standard input, output and error.
 * And a read must know whether it reads a file (SYS_FILE_READ), a socket
 * (SYS_SOCKET) or the console. So musl's descriptors index __kv_fds: one
 * 64-bit word per descriptor - handle, kind, flags - read with one load
 * on every read and write (kovalen_syscall.h has the fast path).
 *
 * dup() and friends make two descriptors name the SAME handle (so they
 * share the file position, as dup'd descriptors do on Unix); each handle
 * has a count of the descriptors naming it, and the handle is closed
 * when the last one goes. No kernel call is needed for that.
 *
 * THREADS AND SIGNALS
 * Every change is one atomic operation on one word (a descriptor is taken
 * with a compare-and-swap of a free entry, closed with an exchange), so
 * the table needs no lock and close() stays async-signal-safe. Using a
 * descriptor while another thread closes it is the program's race, as on
 * Linux: the read may fail with EBADF, never crash the library.
 *
 * DESCRIPTORS 0-2
 * They start as KV_FD_STD and are looked at once, before anything can
 * create a handle: a handle 0-2 the program was started with (a pipe end
 * or a file, abi/pipe.h) becomes that descriptor; otherwise the
 * descriptor is the console.
 */
#include "kovalen_impl.h"

/* Descriptors 0-2: not looked at yet. Everything else: free. */
hidden unsigned long long __kv_fds[KV_FD_MAX] = {
	[0] = (unsigned long long)KV_FD_STD << 32 | 0,
	[1] = (unsigned long long)KV_FD_STD << 32 | 1,
	[2] = (unsigned long long)KV_FD_STD << 32 | 2,
};

/* How many descriptors name each handle (Kovalen's table has
 * HANDLE_TABLE_SIZE = 128 slots; room for more costs nothing). */
#define KV_HANDLES 256
static unsigned short handle_refs[KV_HANDLES];

static int has_handle(unsigned kind)
{
	return kind >= KV_FD_FILE && kind <= KV_FD_SOCKET;
}

static void handle_ref(int h)
{
	if ((unsigned)h < KV_HANDLES)
		__atomic_add_fetch(&handle_refs[h], 1, __ATOMIC_RELAXED);
}

static void handle_unref(int h)
{
	if ((unsigned)h < KV_HANDLES &&
	    __atomic_sub_fetch(&handle_refs[h], 1, __ATOMIC_ACQ_REL) == 0)
		KV1(SYS_HANDLE_CLOSE, h);
}

/* Does a descriptor name handle h already? (file.c, __kovalen_fd_adopt) */
hidden int __kv_handle_named(int h)
{
	return (unsigned)h < KV_HANDLES && __atomic_load_n(&handle_refs[h], __ATOMIC_ACQUIRE) != 0;
}

/* One more / one less descriptor names what entry e names: a handle's
 * count, or a layer object's (events.c). */
static void entry_ref(unsigned long long e)
{
	if (has_handle(KV_FD_KIND(e)))
		handle_ref(KV_FD_HANDLE(e));
	else if (KV_FD_KIND(e) == KV_FD_OBJ)
		__kv_obj_ref(KV_FD_HANDLE(e));
}

static void entry_unref(unsigned long long e)
{
	if (has_handle(KV_FD_KIND(e)))
		handle_unref(KV_FD_HANDLE(e));
	else if (KV_FD_KIND(e) == KV_FD_OBJ)
		__kv_obj_unref(KV_FD_HANDLE(e));
}

/* ------------------------------------------------- descriptors 0-2 -- */

static int std_state;               /* 0 not yet, 1 being done, 2 done */

/* What standard handle h is, as a descriptor entry. */
static unsigned long long std_entry(int h)
{
	if (KV2(SYS_PIPE, PIPE_GET_FLAGS, h) >= 0)
		return kv_fd_entry(h, KV_FD_PIPE, h == 0 ? KV_FDF_RDONLY : KV_FDF_WRONLY);
	struct file_info info;
	if (KV2(SYS_FILE_FSTAT, h, &info) == 0)
		return kv_fd_entry(h, info.type == FILE_TYPE_DIR ? KV_FD_DIR : KV_FD_FILE, 0);
	return kv_fd_entry(-1, KV_FD_CONSOLE, 0);
}

static void std_resolve(void)
{
	int s = __atomic_load_n(&std_state, __ATOMIC_ACQUIRE);
	if (s == 2)
		return;
	s = 0;
	if (__atomic_compare_exchange_n(&std_state, &s, 1, 0, __ATOMIC_ACQUIRE,
	                                __ATOMIC_ACQUIRE)) {
		for (int i = 0; i < 3; i++) {
			unsigned long long e = std_entry(i);
			if (has_handle(KV_FD_KIND(e)))
				handle_ref(i);
			unsigned long long expected = (unsigned long long)KV_FD_STD << 32 | (unsigned)i;
			/* (Closed or replaced meanwhile? Only possible after
			 * resolving, so the CAS always succeeds.) */
			__atomic_compare_exchange_n(&__kv_fds[i], &expected, e, 0,
			                            __ATOMIC_RELEASE, __ATOMIC_RELAXED);
		}
		__atomic_store_n(&std_state, 2, __ATOMIC_RELEASE);
		return;
	}
	while (__atomic_load_n(&std_state, __ATOMIC_ACQUIRE) != 2)
		KV0(SYS_YIELD);             /* another thread is at it */
}

/*
 * Every call that makes a handle resolves 0-2 first: a new handle could
 * otherwise take a free number 0-2 and be mistaken for a standard one.
 * And once at the start, before main (a constructor), for programs that
 * make handles some other way.
 */
hidden void __kv_std_resolve(void)
{
	std_resolve();
}

__attribute__((constructor)) static void resolve_at_start(void)
{
	std_resolve();
}

hidden unsigned long long __kv_fd_get(long fd)
{
	if ((unsigned long)fd >= KV_FD_MAX)
		return 0;
	unsigned long long e = __atomic_load_n(&__kv_fds[fd], __ATOMIC_ACQUIRE);
	if (KV_FD_KIND(e) == KV_FD_STD) {
		std_resolve();
		e = __atomic_load_n(&__kv_fds[fd], __ATOMIC_ACQUIRE);
	}
	return e;
}

/* RLIMIT_NOFILE (setrlimit, prlimit64): new descriptors stay below the
 * soft limit; the hard limit can only come down. */
hidden int __kv_fd_limit = KV_FD_MAX;
hidden int __kv_fd_hard_limit = KV_FD_MAX;

hidden int __kv_fd_install(unsigned long long entry, int minimum)
{
	std_resolve();                  /* before 0-2 can be taken */
	int limit = __atomic_load_n(&__kv_fd_limit, __ATOMIC_RELAXED);
	if (minimum < 0 || minimum >= limit)
		return -KE_INVAL;
	entry_ref(entry);
	for (int fd = minimum; fd < limit; fd++) {
		unsigned long long expected = 0;
		if (__atomic_load_n(&__kv_fds[fd], __ATOMIC_RELAXED) == 0 &&
		    __atomic_compare_exchange_n(&__kv_fds[fd], &expected, entry, 0,
		                                __ATOMIC_RELEASE, __ATOMIC_RELAXED))
			return fd;
	}
	entry_unref(entry);
	return -KE_MFILE;
}

hidden long __kv_close(long fd)
{
	if ((unsigned long)fd >= KV_FD_MAX)
		return -KE_BADF;
	if (fd < 3)
		std_resolve();
	unsigned long long e = __atomic_exchange_n(&__kv_fds[fd], 0, __ATOMIC_ACQ_REL);
	if (e == 0)
		return -KE_BADF;
	/* No epoll watches it now (K645) - forgotten before the unref, so
	 * no descriptor opened meanwhile can name the same file. */
	__kv_epoll_forget(fd, e);
	entry_unref(e);
	return 0;
}

/* dup3 (and dup2, F_DUPFD with a fixed target): make new_fd name what
 * old names, closing what new_fd named. */
hidden long __kv_dup3(long old, long new_fd, long flags)
{
	if (flags & ~02000000L)                         /* O_CLOEXEC */
		return -KE_INVAL;
	if (old == new_fd)
		return -KE_INVAL;
	unsigned long long e = __kv_fd_get(old);
	if (e == 0 || new_fd < 0 || new_fd >= __atomic_load_n(&__kv_fd_limit, __ATOMIC_RELAXED))
		return -KE_BADF;
	if (new_fd < 3)
		std_resolve();
	unsigned f = KV_FD_FLAGS(e) & ~KV_FDF_CLOEXEC;
	if (flags)
		f |= KV_FDF_CLOEXEC;
	unsigned long long n = kv_fd_entry(KV_FD_HANDLE(e), KV_FD_KIND(e), f);
	entry_ref(n);
	unsigned long long previous = __atomic_exchange_n(&__kv_fds[new_fd], n, __ATOMIC_ACQ_REL);
	if (previous != 0) {
		__kv_epoll_forget(new_fd, previous);    /* what it named is closed (K645) */
		entry_unref(previous);
	}
	return new_fd;
}

/* ---------------------------------------------------------- fcntl -- */

#define L_O_ACCMODE   03
#define L_O_RDONLY    0
#define L_O_WRONLY    01
#define L_O_RDWR      02
#define L_O_APPEND    02000
#define L_O_NONBLOCK  04000
#define L_F_DUPFD     0
#define L_F_GETFD     1
#define L_F_SETFD     2
#define L_F_GETFL     3
#define L_F_SETFL     4
#define L_F_DUPFD_CLOEXEC 1030
#define L_FD_CLOEXEC  1

/* Change a descriptor's flags (one atomic step; the entry may change). */
static long set_flags(long fd, unsigned set, unsigned clear)
{
	for (;;) {
		unsigned long long e = __kv_fd_get(fd);
		if (e == 0)
			return -KE_BADF;
		unsigned f = (KV_FD_FLAGS(e) | set) & ~clear;
		unsigned long long n = kv_fd_entry(KV_FD_HANDLE(e), KV_FD_KIND(e), f);
		if (__atomic_compare_exchange_n(&__kv_fds[fd], &e, n, 0, __ATOMIC_ACQ_REL,
		                                __ATOMIC_RELAXED))
			return 0;
	}
}

/* O_NONBLOCK belongs to the open file, not to one descriptor (Linux's
 * open file description): every descriptor naming the same handle (or
 * the same layer object, or the console) gets the change - a dup sees
 * it, as on Linux (K231). */
static long set_nonblock_shared(unsigned long long e, int on)
{
	unsigned kind = KV_FD_KIND(e);
	int h = KV_FD_HANDLE(e);
	for (int fd = 0; fd < KV_FD_MAX; fd++) {
		unsigned long long o = __atomic_load_n(&__kv_fds[fd], __ATOMIC_ACQUIRE);
		if (o == 0 || KV_FD_KIND(o) != kind || KV_FD_HANDLE(o) != h)
			continue;
		if (on)
			set_flags(fd, KV_FDF_NONBLOCK, 0);
		else
			set_flags(fd, 0, KV_FDF_NONBLOCK);
	}
	return 0;
}

/* Non-blocking mode where Kovalen has it on the object itself. */
static long object_nonblock(unsigned long long e, int on)
{
	int h = KV_FD_HANDLE(e);
	switch (KV_FD_KIND(e)) {
	case KV_FD_PIPE:
		return __kv_err(KV3(SYS_PIPE, PIPE_SET_FLAGS, h, on ? PIPE_NONBLOCK : 0));
	case KV_FD_SOCKET:
		return __kv_err(KV4(SYS_SOCKET, SOCKET_SETOPT, h, SOCKET_OPT_NONBLOCK, on));
	default:
		return 0;               /* files never wait; the console: in read */
	}
}

hidden long __kv_fcntl(long fd, long cmd, long arg)
{
	unsigned long long e = __kv_fd_get(fd);
	if (e == 0)
		return -KE_BADF;
	unsigned f = KV_FD_FLAGS(e);
	switch (cmd) {
	case L_F_DUPFD:
	case L_F_DUPFD_CLOEXEC: {
		if (arg < 0 || arg >= __atomic_load_n(&__kv_fd_limit, __ATOMIC_RELAXED))
			return -KE_INVAL;
		unsigned nf = (f & ~KV_FDF_CLOEXEC) | (cmd == L_F_DUPFD_CLOEXEC ? KV_FDF_CLOEXEC : 0);
		return __kv_fd_install(kv_fd_entry(KV_FD_HANDLE(e), KV_FD_KIND(e), nf), (int)arg);
	}
	case L_F_GETFD:
		return (f & KV_FDF_CLOEXEC) ? L_FD_CLOEXEC : 0;
	case L_F_SETFD:
		return (arg & L_FD_CLOEXEC) ? set_flags(fd, KV_FDF_CLOEXEC, 0)
		                            : set_flags(fd, 0, KV_FDF_CLOEXEC);
	case L_F_GETFL: {
		long mode = (f & KV_FDF_RDONLY) ? L_O_RDONLY : (f & KV_FDF_WRONLY) ? L_O_WRONLY : L_O_RDWR;
		if (f & KV_FDF_NONBLOCK)
			mode |= L_O_NONBLOCK;
		if (f & KV_FDF_APPEND)
			mode |= L_O_APPEND;
		return mode;
	}
	case L_F_SETFL: {
		/* Only O_NONBLOCK can change (O_APPEND is fixed at open:
		 * Kovalen's open file decides it). */
		int on = (arg & L_O_NONBLOCK) != 0;
		long r = object_nonblock(e, on);
		if (r < 0)
			return r;
		return set_nonblock_shared(e, on);
	}
	case 5: case 6: case 7:                 /* F_GETLK, F_SETLK, F_SETLKW */
	case 36: case 37: case 38:              /* F_OFD_GETLK, _SETLK, _SETLKW */
		return __kv_fcntl_lock(fd, cmd, (void *)arg);
	case 1033:                              /* F_ADD_SEALS */
	case 1034:                              /* F_GET_SEALS */
		/* Linux's answer for a file that can't be sealed. A seal the
		 * layer kept would bind only this program's own calls, not a
		 * sender using the kernel directly, so none is claimed (K246). */
		return -KE_INVAL;
	default:
		return -KE_INVAL;
	}
}

/* ---------------------------------------------------------- ioctl -- */

#define L_TCGETS      0x5401
#define L_TIOCGWINSZ  0x5413
#define L_FIONREAD    0x541B
#define L_FIONBIO     0x5421

hidden long __kv_ioctl(long fd, long request, long arg)
{
	unsigned long long e = __kv_fd_get(fd);
	if (e == 0)
		return -KE_BADF;
	unsigned kind = KV_FD_KIND(e);
	switch (request) {
	case L_TIOCGWINSZ:
	case L_TCGETS:
		if (kind != KV_FD_CONSOLE)
			return -KE_NOTTY;
		if (!arg)
			return -KE_FAULT;
		return __kv_console_ioctl(request, arg);
	case L_FIONBIO: {
		int on = arg && *(const int *)arg;
		long r = object_nonblock(e, on);
		if (r < 0)
			return r;
		return set_nonblock_shared(e, on);
	}
	case L_FIONREAD: {
		long n = 0;
		if (kind == KV_FD_PIPE) {
			n = KV2(SYS_PIPE, PIPE_AVAILABLE, KV_FD_HANDLE(e));
			if (n < 0)
				return __kv_err(n);
		} else if (kind == KV_FD_CONSOLE) {
			n = __kv_console_ready(0) > 0 ? 1 : 0;   /* at least */
		} else if (kind == KV_FD_SOCKET) {
			n = (KV2(SYS_SOCKET, SOCKET_POLL, KV_FD_HANDLE(e)) & HANDLE_READABLE) ? 1 : 0;
		} else if (kind != KV_FD_FILE) {
			return -KE_NOTTY;
		}
		if (arg)
			*(int *)arg = (int)n;
		return 0;
	}
	default:
		/* The other terminal requests (TCSETS, TCFLSH...): console.c. */
		if (kind == KV_FD_CONSOLE)
			return __kv_console_ioctl(request, arg);
		return -KE_NOTTY;
	}
}

/* ---------------------------------------------------------- lseek -- */

hidden long __kv_lseek(long fd, long offset, long whence)
{
	unsigned long long e = __kv_fd_get(fd);
	if (e == 0)
		return -KE_BADF;
	unsigned kind = KV_FD_KIND(e);
	if (kind != KV_FD_FILE && kind != KV_FD_DIR)
		return -KE_SPIPE;
	if (kind == KV_FD_DIR) {
		/* Back to the start (rewinddir) only: Kovalen's directory
		 * position counts entries it has handed out. */
		if (whence == 0 && offset == 0)
			return __kv_dir_rewind(KV_FD_HANDLE(e));
		return -KE_INVAL;
	}
	if (whence < 0 || whence > 2)
		return -KE_INVAL;           /* SEEK_DATA, SEEK_HOLE: not kept */
	return __kv_err(KV3(SYS_FILE_SEEK, KV_FD_HANDLE(e), offset, whence));
}

/* ------------------------------------------------- reads and writes -- */

/* A handle used the wrong way round (reading a write-only pipe end):
 * Kovalen says -EPERM (the handle lacks the right), Unix -EBADF. */
static long rw_err(long r)
{
	return r == -KE_PERM ? -KE_BADF : __kv_err(r);
}

static long read_slow(int fd, void *buffer, unsigned long size);
static long write_slow(int fd, const void *data, unsigned long size);

/* read and write's slow paths; EAGAIN or a short transfer re-arms an
 * edge-triggered epoll entry for fd (events.c, K645). */
hidden long __kv_read_slow(int fd, void *buffer, unsigned long size)
{
	long r = read_slow(fd, buffer, size);
	__kv_rearm(fd, 0, r, size);
	return r;
}

hidden long __kv_write_slow(int fd, const void *data, unsigned long size)
{
	long r = write_slow(fd, data, size);
	__kv_rearm(fd, 1, r, size);
	return r;
}

static long read_slow(int fd, void *buffer, unsigned long size)
{
	unsigned long long e = __kv_fd_get(fd);
	int h = KV_FD_HANDLE(e);
	switch (KV_FD_KIND(e)) {
	case KV_FD_CONSOLE: {
		if (size == 0)
			return 0;
		long ready = __kv_console_take(buffer, size);
		if (ready == 0)
			__kv_console_prepare();     /* line mode with echo, at first */
		if (ready > 0)
			return ready;
		if (KV_FD_FLAGS(e) & KV_FDF_NONBLOCK) {
			long n = KV4(SYS_CONSOLE_READ, buffer, size, CONSOLE_READ_TIMEOUT, 0);
			return n == 0 ? -KE_AGAIN : __kv_err(n);
		}
		return __kv_err(KVB2(SYS_CONSOLE_READ, buffer, size));
	}
	case KV_FD_FILE:
	case KV_FD_PIPE:
		if (KV_FD_FLAGS(e) & KV_FDF_WRONLY)
			return -KE_BADF;
		return rw_err(KVB3(SYS_FILE_READ, h, buffer, size));
	case KV_FD_SOCKET:
		return rw_err(KVB4(SYS_SOCKET, SOCKET_RECV, h, buffer, size));
	case KV_FD_OBJ:
		return __kv_obj_read(h, buffer, size, KV_FD_FLAGS(e));
	case KV_FD_DIR:
		return -KE_ISDIR;
	default:
		return -KE_BADF;
	}
}

static long write_slow(int fd, const void *data, unsigned long size)
{
	unsigned long long e = __kv_fd_get(fd);
	int h = KV_FD_HANDLE(e);
	switch (KV_FD_KIND(e)) {
	case KV_FD_CONSOLE:
		return __kv_err(KV2(SYS_CONSOLE_WRITE, data, size));
	case KV_FD_FILE:
	case KV_FD_PIPE:
		if (KV_FD_FLAGS(e) & KV_FDF_RDONLY)
			return -KE_BADF;
		return rw_err(KVB3(SYS_FILE_WRITE, h, data, size));
	case KV_FD_SOCKET:
		/* write() has no MSG_NOSIGNAL: -EPIPE raises SIGPIPE (K465). */
		return __kv_send_result(rw_err(KVB4(SYS_SOCKET, SOCKET_SEND, h, data, size)), 0);
	case KV_FD_OBJ:
		return __kv_obj_write(h, data, size, KV_FD_FLAGS(e));
	case KV_FD_DIR:
		return -KE_ISDIR;
	default:
		return -KE_BADF;
	}
}

struct kv_iovec {
	void *base;
	unsigned long length;
};

#define IOV_MAX_COUNT 1024
#define GATHER_MAX    4096          /* = PIPE_ATOMIC_MAX: one piece, one write */

/*
 * writev: Kovalen has no gathering write. Up to GATHER_MAX bytes are
 * copied together and written with ONE call - so a line stdio hands over
 * as two pieces reaches the console (or a pipe, atomically) in one piece.
 * Larger writes go piece by piece and stop at the first short write.
 */
hidden long __kv_writev(long fd, const void *iov_in, long count)
{
	const struct kv_iovec *iov = iov_in;
	if (count < 0 || count > IOV_MAX_COUNT)
		return -KE_INVAL;
	unsigned long total = 0;
	for (long i = 0; i < count; i++) {
		if (iov[i].length > 0x7fffffffffffffffUL - total)
			return -KE_INVAL;
		total += iov[i].length;
	}
	if (count == 1)
		return __kv_write(fd, (long)iov[0].base, (long)iov[0].length);
	/* A socket: sendmsg's rules - a datagram stays ONE datagram
	 * (audit 14: above GATHER_MAX it went piece by piece, several
	 * datagrams). */
	if (KV_FD_KIND(__kv_fd_get(fd)) == KV_FD_SOCKET)
		return __kv_sock_writev(fd, iov, count);
	if (total <= GATHER_MAX) {
		char buffer[GATHER_MAX];
		unsigned long at = 0;
		for (long i = 0; i < count; i++) {
			__builtin_memcpy(buffer + at, iov[i].base, iov[i].length);
			at += iov[i].length;
		}
		return __kv_write(fd, (long)buffer, (long)total);
	}
	long done = 0;
	for (long i = 0; i < count; i++) {
		if (iov[i].length == 0)
			continue;
		long n = __kv_write(fd, (long)iov[i].base, (long)iov[i].length);
		if (n < 0)
			return done > 0 ? done : n;
		done += n;
		if ((unsigned long)n < iov[i].length)
			break;
	}
	return done;
}

/* readv: piece by piece, stopping at a short read (which, for a pipe or
 * the console, is "that is all there is now"). */
hidden long __kv_readv(long fd, const void *iov_in, long count)
{
	const struct kv_iovec *iov = iov_in;
	if (count < 0 || count > IOV_MAX_COUNT)
		return -KE_INVAL;
	/* A socket: recvmsg's rules - one datagram scattered over the
	 * pieces (audit 14: it was read into the first piece only, the
	 * rest of it lost); a stream waits only for the first piece. */
	if (KV_FD_KIND(__kv_fd_get(fd)) == KV_FD_SOCKET)
		return __kv_sock_readv(fd, iov, count);
	long done = 0;
	for (long i = 0; i < count; i++) {
		if (iov[i].length == 0)
			continue;
		long n = __kv_read(fd, (long)iov[i].base, (long)iov[i].length);
		if (n < 0)
			return done > 0 ? done : n;
		done += n;
		if ((unsigned long)n < iov[i].length)
			break;
	}
	return done;
}

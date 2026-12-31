/*
 * dispatch.c - the translation of musl's Linux system calls into
 * Kovalen's (docs/MUSL.md has the whole table, call by call).
 *
 * __kv_dispatch gets every call that kovalen_syscall.h's inline fast
 * paths do not take: one switch on the Linux call number, then the
 * translation of arguments, structures and errors. A call Kovalen has no
 * equivalent for returns -ENOSYS (each one is listed in docs/MUSL.md with
 * the reason), which musl and the programs above it handle as on a Linux
 * kernel without that call.
 *
 * Only this layer knows both numberings. Nothing here reaches the kernel
 * in any other way than Kovalen's own system calls.
 */
#include <sys/syscall.h>
#include "kovalen_impl.h"
#include "abi/program.h"

/* --- the numbers kovalen_syscall.h spells out must be the right ones -- */
_Static_assert(KV_SYS_EXIT == SYS_EXIT && KV_SYS_CONSOLE_WRITE == SYS_CONSOLE_WRITE &&
               KV_SYS_CONSOLE_READ == SYS_CONSOLE_READ && KV_SYS_GETPID == SYS_GETPID &&
               KV_SYS_YIELD == SYS_YIELD && KV_SYS_FILE_READ == SYS_FILE_READ &&
               KV_SYS_FILE_WRITE == SYS_FILE_WRITE && KV_SYS_THREAD == SYS_THREAD &&
               KV_SYS_FUTEX == SYS_FUTEX && KV_SYS_CLOCK == SYS_CLOCK &&
               KV_SYS_MEMORY == SYS_MEMORY, "Kovalen system call numbers");
_Static_assert(KV_THREAD_SET_TLS == THREAD_SET_TLS && KV_FUTEX_WAKE == FUTEX_WAKE &&
               KV_CLOCK_OP_GET == CLOCK_OP_GET, "Kovalen operation numbers");
_Static_assert(KV_LINUX_read == SYS_read && KV_LINUX_write == SYS_write &&
               KV_LINUX_mmap == SYS_mmap && KV_LINUX_sched_yield == SYS_sched_yield &&
               KV_LINUX_getpid == SYS_getpid && KV_LINUX_futex == SYS_futex &&
               KV_LINUX_clock_gettime == SYS_clock_gettime, "Linux call numbers");
_Static_assert(CLOCK_ID_REALTIME == 0 && CLOCK_ID_MONOTONIC == 1 &&
               CLOCK_ID_PROCESS_CPU == 2 && CLOCK_ID_THREAD_CPU == 3 &&
               CLOCK_SLEEP_ABSOLUTE == 1 /* TIMER_ABSTIME */, "clock numbers");
_Static_assert(SIGNAL_BLOCK == 0 && SIGNAL_UNBLOCK == 1 && SIGNAL_SETMASK == 2,
               "SIG_BLOCK, SIG_UNBLOCK, SIG_SETMASK");
_Static_assert(SIGNAL_MAX == 64, "Linux's _NSIG - 1: a sigset is one 64-bit word");

/* --------------------------------------------------- who and where -- */

static struct account_entry identity;
static int identity_state;          /* 0 not read, 1 read */

static const struct account_entry *who(void)
{
	if (!__atomic_load_n(&identity_state, __ATOMIC_ACQUIRE)) {
		struct account_entry a;
		if (KV1(SYS_IDENTITY, &a) == 0) {
			identity = a;   /* the same bytes from every thread */
			__atomic_store_n(&identity_state, 1, __ATOMIC_RELEASE);
		} else {
			return 0;
		}
	}
	return &identity;
}

static long uid(void)
{
	const struct account_entry *a = who();
	return a ? (long)a->uid : 65534;
}

static long gid(void)
{
	const struct account_entry *a = who();
	return a ? (long)a->gid : 65534;
}

struct kv_utsname {
	char sysname[65], nodename[65], release[65], version[65], machine[65], domainname[65];
};

static void copy_field(char *to, const char *from)
{
	int i = 0;
	for (; from[i] && i < 64; i++)
		to[i] = from[i];
	for (; i < 65; i++)
		to[i] = 0;
}

static long uname(void *out)
{
	struct kv_utsname *u = out;
	copy_field(u->sysname, "Kovalen");
	copy_field(u->nodename, "kovalen");
	copy_field(u->release, "0.3");
	copy_field(u->version, "Kovalen musl port");
	copy_field(u->machine, "x86_64");
	copy_field(u->domainname, "(none)");
	return 0;
}

/* ------------------------------------------------------------ limits -- */

struct kv_rlimit {
	unsigned long long cur, max;
};
#define L_RLIM_INFINITY  (~0ULL)
#define L_RLIMIT_STACK   3
#define L_RLIMIT_NOFILE  7
#define L_RLIMIT_NLIMITS 16

/* The main stack's size, as the kernel tells it in the auxiliary vector
 * (AT_KOVALEN_STACK, abi/program.h): 256 KiB, or what the program was
 * linked to ask for with -Wl,-z,stack-size=N (at most 64 MiB). */
hidden unsigned long __getauxval(unsigned long);       /* (musl's own) */
#define L_STACK_DEFAULT  (256 * 1024)   /* USER_STACK_PAGES (proc/process.h) */

static unsigned long long stack_size(void)
{
	unsigned long size = __getauxval(AT_KOVALEN_STACK);
	return size ? size : L_STACK_DEFAULT;   /* (an older kernel) */
}

/* RLIMIT_STACK as setrlimit left it, once stack_changed is set (before
 * that: the real size, both). Lowering is remembered - getrlimit reports
 * it - but cannot shrink a stack that is already there; raising past the
 * real size is EPERM. */
static unsigned long long stack_cur, stack_max;
static int stack_changed;

/*
 * prlimit64 on ourselves (pid 0 or our own pid) - never a success that
 * limits nothing (audit 14; docs/AI.md 3.1, honest state):
 *   RLIMIT_NOFILE  enforced: the descriptor table is the layer's.
 *   RLIMIT_STACK   the main stack's real size; lowering is remembered
 *                  (getrlimit says it back) - the stack that is there
 *                  can't shrink, and nothing sized by it is made later;
 *                  raising past the real size is EPERM.
 *   RLIMIT_CORE    0 and 0: Kovalen writes no core files (a crash report
 *                  goes to the log), so 0 is the truth; more is EPERM.
 *   RLIMIT_RTPRIO  0 and 0: no realtime priorities (sched_setscheduler
 *                  refuses them); more is EPERM.
 *   the others     (CPU, FSIZE, DATA, RSS, NPROC, MEMLOCK, AS, LOCKS,
 *                  SIGPENDING, MSGQUEUE, NICE, RTTIME): Kovalen keeps no
 *                  per-process limit of the kind, so they read
 *                  RLIM_INFINITY, and any other value is EINVAL - before,
 *                  it was accepted and nothing enforced it. Kovalen's own
 *                  limits are per account (processes, threads) or per
 *                  resource group (memory, CPU): a program that must cap
 *                  a child starts it in a group (PROCESS_RGROUP_SPAWN,
 *                  abi/process.h). Debt K1241: kernel-enforced
 *                  per-process limits for these.
 */
#define L_RLIMIT_CORE    4
#define L_RLIMIT_RTPRIO  14

static long prlimit(long pid, long resource, const void *new_limit, void *old_limit)
{
	if (pid != 0 && pid != KV0(SYS_GETPID))
		return -KE_PERM;
	if ((unsigned long)resource >= L_RLIMIT_NLIMITS)
		return -KE_INVAL;
	struct kv_rlimit r = { L_RLIM_INFINITY, L_RLIM_INFINITY };
	int kept = 0;                   /* NOFILE, STACK: a new value is kept */
	if (resource == L_RLIMIT_STACK) {
		kept = 1;
		r.cur = r.max = stack_size();
		if (__atomic_load_n(&stack_changed, __ATOMIC_ACQUIRE)) {
			r.cur = __atomic_load_n(&stack_cur, __ATOMIC_RELAXED);
			r.max = __atomic_load_n(&stack_max, __ATOMIC_RELAXED);
		}
	} else if (resource == L_RLIMIT_NOFILE) {
		kept = 1;
		r.cur = (unsigned)__atomic_load_n(&__kv_fd_limit, __ATOMIC_RELAXED);
		r.max = (unsigned)__atomic_load_n(&__kv_fd_hard_limit, __ATOMIC_RELAXED);
	} else if (resource == L_RLIMIT_CORE || resource == L_RLIMIT_RTPRIO) {
		r.cur = r.max = 0;
	}
	struct kv_rlimit old = r;
	if (new_limit) {
		const struct kv_rlimit *n = new_limit;
		if (n->cur > n->max)
			return -KE_INVAL;
		if (n->max > r.max)
			return -KE_PERM;
		if (!kept && (n->cur != r.cur || n->max != r.max))
			return -KE_INVAL;       /* a limit nothing would enforce */
		if (resource == L_RLIMIT_NOFILE) {
			__atomic_store_n(&__kv_fd_hard_limit, (int)n->max, __ATOMIC_RELAXED);
			__atomic_store_n(&__kv_fd_limit, (int)n->cur, __ATOMIC_RELAXED);
		} else if (resource == L_RLIMIT_STACK) {
			__atomic_store_n(&stack_max, n->max, __ATOMIC_RELAXED);
			__atomic_store_n(&stack_cur, n->cur, __ATOMIC_RELAXED);
			__atomic_store_n(&stack_changed, 1, __ATOMIC_RELEASE);
		}
	}
	if (old_limit)
		*(struct kv_rlimit *)old_limit = old;
	return 0;
}

/* ----------------------------------------------------------- futexes -- */

#define L_FUTEX_WAIT          0
#define L_FUTEX_WAKE          1
#define L_FUTEX_REQUEUE       3
#define L_FUTEX_CMP_REQUEUE   4
#define L_FUTEX_WAIT_BITSET   9
#define L_FUTEX_WAKE_BITSET   10
#define L_FUTEX_PRIVATE  128
#define L_FUTEX_CLOCK_REALTIME 256

struct kv_timespec {
	long tv_sec;
	long tv_nsec;
};

static long count_of(long n)
{
	return n < 0 || n > 0x7fffffff ? 0x7fffffff : n;
}

/*
 * Linux's futex calls on Kovalen's (abi/thread.h): FUTEX_WAIT has a
 * relative timeout, FUTEX_WAIT_BITSET an absolute one (on the monotonic
 * clock, or the real-time one with FUTEX_CLOCK_REALTIME) - both become
 * FUTEX_WAIT_NS. Bitsets, FUTEX_REQUEUE and FUTEX_CMP_REQUEUE (musl's
 * condition variables) map one to one. A word is always private to the
 * program in Kovalen (FUTEX_PRIVATE_FLAG changes nothing).
 */
hidden long __kv_futex(long address, long op, long value, long timeout, long address2,
                       long value3)
{
	int realtime = (op & L_FUTEX_CLOCK_REALTIME) != 0;
	switch (op & ~(long)(L_FUTEX_PRIVATE | L_FUTEX_CLOCK_REALTIME)) {
	case L_FUTEX_WAIT:
	case L_FUTEX_WAIT_BITSET: {
		int bitset = (op & 127) == L_FUTEX_WAIT_BITSET;
		unsigned mask = bitset ? (unsigned)value3 : 0;
		if (bitset && mask == 0)
			return -KE_INVAL;
		if (!bitset && realtime)
			return -KE_NOSYS;   /* as Linux: only with an absolute time */
		uint64_t ns = TIMEOUT_FOREVER;
		uint64_t flags = 0;
		if (timeout) {
			const struct kv_timespec *t = (const void *)timeout;
			if (t->tv_sec < 0 || t->tv_nsec < 0 || t->tv_nsec >= 1000000000L)
				return -KE_INVAL;
			if ((unsigned long)t->tv_sec < (1UL << 33))
				ns = (uint64_t)t->tv_sec * 1000000000ull + (uint64_t)t->tv_nsec;
			if (bitset)
				flags = FUTEX_NS_ABSOLUTE | (realtime ? FUTEX_NS_REALTIME : 0);
		}
		if (mask == 0xffffffffu)
			mask = 0;           /* all bits: Kovalen's 0 */
		return __kv_err(KVB5(SYS_FUTEX, FUTEX_WAIT_NS, address, (uint32_t)value, ns,
		                     (uint64_t)mask | flags << 32));
	}
	case L_FUTEX_WAKE:
		return __kv_err(KV3(SYS_FUTEX, FUTEX_WAKE, address, count_of(value)));
	case L_FUTEX_WAKE_BITSET: {
		unsigned mask = (unsigned)value3;
		if (mask == 0)
			return -KE_INVAL;
		return __kv_err(KV4(SYS_FUTEX, FUTEX_WAKE_MASK, address, count_of(value),
		                    mask == 0xffffffffu ? 0 : mask));
	}
	case L_FUTEX_REQUEUE:
	case L_FUTEX_CMP_REQUEUE: {
		/* The requeue count comes in the timeout argument's place. */
		uint64_t counts = (uint64_t)count_of(value) | (uint64_t)count_of(timeout) << 32;
		uint64_t compare = (op & 127) == L_FUTEX_CMP_REQUEUE
		                 ? FUTEX_REQUEUE_COMPARE | (uint32_t)value3 : 0;
		return __kv_err(KV5(SYS_FUTEX, FUTEX_REQUEUE, address, counts, address2, compare));
	}
	default:
		return -KE_NOSYS;       /* PI futexes, FUTEX_WAKE_OP: none */
	}
}

/* --------------------------------------------------------- dispatch -- */

#define L_ARCH_SET_FS 0x1002
#define L_ARCH_GET_FS 0x1003
#define L_AT_FDCWD    (-100)
#define L_EINPROGRESS 115

static long dispatch(long n, long a, long b, long c, long d, long e, long f);

/* Every out-of-line call. A read, receive or accept that found nothing
 * (EAGAIN), or a write, send or connect that couldn't go on now (EAGAIN,
 * EINPROGRESS), lets an edge-triggered epoll entry for that descriptor
 * report again (events.c, K645) - the "until EAGAIN" that EPOLLET asks
 * of a program is what re-arms it. */
hidden long __kv_dispatch(long n, long a, long b, long c, long d, long e, long f)
{
	long r = dispatch(n, a, b, c, d, e, f);
	if (r == -KE_AGAIN || r == -L_EINPROGRESS) {
		switch (n) {
		case SYS_read: case SYS_readv: case SYS_recvfrom: case SYS_recvmsg:
		case SYS_accept: case SYS_accept4:
			__kv_again(a, 0);
			break;
		case SYS_write: case SYS_writev: case SYS_sendto: case SYS_sendmsg:
		case SYS_connect:
			__kv_again(a, 1);
			break;
		}
	}
	return r;
}

static long dispatch(long n, long a, long b, long c, long d, long e, long f)
{
	switch (n) {
	/* Descriptors (fd.c). read and write come here from a cancellation
	 * point (or syscall() with a number not known at compile time): the
	 * slow path, whose waits can be cancelled. */
	case SYS_read:          return __kv_read_slow((int)a, (void *)b, (unsigned long)c);
	case SYS_write:         return __kv_write_slow((int)a, (const void *)b, (unsigned long)c);
	case SYS_readv:         return __kv_readv(a, (const void *)b, c);
	case SYS_writev:        return __kv_writev(a, (const void *)b, c);
	case SYS_pread64:       return __kv_pread(a, (void *)b, c, d, 0);
	case SYS_pwrite64:      return __kv_pread(a, (void *)b, c, d, 1);
	case SYS_preadv:
	case SYS_preadv2:
	case SYS_pwritev:
	case SYS_pwritev2: {
		/* One piece at a time at increasing offsets. */
		const struct { void *base; unsigned long len; } *iov = (const void *)b;
		int w = n == SYS_pwritev || n == SYS_pwritev2;
		if (c < 0 || c > 1024)
			return -KE_INVAL;
		if (d == -1 && (n == SYS_preadv2 || n == SYS_pwritev2))
			return w ? __kv_writev(a, iov, c) : __kv_readv(a, iov, c);
		long done = 0;
		for (long i = 0; i < c; i++) {
			if (iov[i].len == 0)
				continue;
			long r = __kv_pread(a, iov[i].base, (long)iov[i].len, d + done, w);
			if (r < 0)
				return done ? done : r;
			done += r;
			if ((unsigned long)r < iov[i].len)
				break;
		}
		return done;
	}
	case SYS_close:         return __kv_close(a);
	case SYS_close_range: {
		if (c & ~4L)            /* CLOSE_RANGE_CLOEXEC: kept as nothing */
			return -KE_INVAL;
		if (c)
			return 0;
		for (unsigned long fd = (unsigned long)a; fd <= (unsigned long)b && fd < KV_FD_MAX; fd++)
			__kv_close((long)fd);
		return 0;
	}
	case SYS_dup: {
		unsigned long long en = __kv_fd_get(a);
		if (en == 0)
			return -KE_BADF;
		return __kv_fd_install(kv_fd_entry(KV_FD_HANDLE(en), KV_FD_KIND(en),
		                                   KV_FD_FLAGS(en) & ~KV_FDF_CLOEXEC), 0);
	}
	case SYS_dup2:
		if (a == b)
			return __kv_fd_get(a) ? b : -KE_BADF;
		return __kv_dup3(a, b, 0);
	case SYS_dup3:          return __kv_dup3(a, b, c);
	case SYS_fcntl:         return __kv_fcntl(a, b, c);
	case SYS_ioctl:         return __kv_ioctl(a, b, c);
	case SYS_lseek:         return __kv_lseek(a, b, c);
	case SYS_pipe:          return __kv_pipe2((int *)a, 0);
	case SYS_pipe2:         return __kv_pipe2((int *)a, b);
	case SYS_flock:         return __kv_flock(a, b);

	/* Files and folders (file.c). */
	case SYS_open:          return __kv_openat(L_AT_FDCWD, (const char *)a, b, c);
	case SYS_creat:         return __kv_openat(L_AT_FDCWD, (const char *)a, 01 | 0100 | 01000, b);
	case SYS_openat:        return __kv_openat(a, (const char *)b, c, d);
	case SYS_stat:          return __kv_fstatat(L_AT_FDCWD, (const char *)a, (void *)b, 0);
	case SYS_lstat:         return __kv_fstatat(L_AT_FDCWD, (const char *)a, (void *)b, 0x100);
	case SYS_fstat:         return __kv_fstat(a, (void *)b);
	case SYS_newfstatat:    return __kv_fstatat(a, (const char *)b, (void *)c, d);
	case SYS_statx:         return -KE_NOSYS;   /* musl uses newfstatat on x86-64 */
	case SYS_access:        return __kv_faccessat(L_AT_FDCWD, (const char *)a, b, 0);
	case SYS_faccessat:     return __kv_faccessat(a, (const char *)b, c, 0);
	case SYS_faccessat2:    return __kv_faccessat(a, (const char *)b, c, d);
	case SYS_getdents64:    return __kv_getdents64(a, (void *)b, c);
	case SYS_mkdir:         return __kv_mkdirat(L_AT_FDCWD, (const char *)a, b);
	case SYS_mkdirat:       return __kv_mkdirat(a, (const char *)b, c);
	case SYS_rmdir:         return __kv_unlinkat(L_AT_FDCWD, (const char *)a, 0x200);
	case SYS_unlink:        return __kv_unlinkat(L_AT_FDCWD, (const char *)a, 0);
	case SYS_unlinkat:      return __kv_unlinkat(a, (const char *)b, c);
	case SYS_rename:
		return __kv_renameat(L_AT_FDCWD, (const char *)a, L_AT_FDCWD, (const char *)b, 0);
	case SYS_renameat:      return __kv_renameat(a, (const char *)b, c, (const char *)d, 0);
	case SYS_renameat2:     return __kv_renameat(a, (const char *)b, c, (const char *)d, e);
	case SYS_chdir:         return __kv_chdir((const char *)a);
	case SYS_fchdir:        return __kv_fchdir(a);
	case SYS_getcwd:        return __kv_getcwd((char *)a, b);
	case SYS_chmod:         return __kv_fchmodat(L_AT_FDCWD, (const char *)a, b, 0);
	case SYS_fchmod:        return __kv_fchmod(a, b);
	case SYS_fchmodat:      return __kv_fchmodat(a, (const char *)b, c, 0);
	case SYS_fchmodat2:     return __kv_fchmodat(a, (const char *)b, c, d);
	case SYS_chown:         return __kv_fchownat(L_AT_FDCWD, (const char *)a, b, c, 0);
	case SYS_lchown:        return __kv_fchownat(L_AT_FDCWD, (const char *)a, b, c, 0x100);
	case SYS_fchown:        return __kv_fchownat(a, "", b, c, 0x1000);
	case SYS_fchownat:      return __kv_fchownat(a, (const char *)b, c, d, e);
	case SYS_symlink:       return __kv_symlinkat((const char *)a, L_AT_FDCWD, (const char *)b);
	case SYS_symlinkat:     return __kv_symlinkat((const char *)a, b, (const char *)c);
	case SYS_link:
		return __kv_linkat(L_AT_FDCWD, (const char *)a, L_AT_FDCWD, (const char *)b, 0);
	case SYS_linkat:        return __kv_linkat(a, (const char *)b, c, (const char *)d, e);
	case SYS_readlink:      return __kv_readlinkat(L_AT_FDCWD, (const char *)a, (char *)b, c);
	case SYS_readlinkat:    return __kv_readlinkat(a, (const char *)b, (char *)c, d);
	case SYS_statfs:        return __kv_statfs((const char *)a, (void *)b);
	case SYS_fstatfs:       return __kv_fstatfs(a, (void *)b);
	case SYS_truncate:      return __kv_truncate((const char *)a, b);
	case SYS_ftruncate:     return __kv_ftruncate(a, b);
	case SYS_fsync:
	case SYS_fdatasync:     return __kv_fsync(a);
	case SYS_syncfs:        return __kv_syncfs(a);
	case SYS_sync:          KV0(SYS_FS_SYNC); return 0;
	case SYS_umask:         return __kv_umask(a);
	case SYS_utimensat:     return __kv_utimensat(a, (const char *)b, (const void *)c, d);
	case SYS_utimes:        return __kv_futimesat(L_AT_FDCWD, (const char *)a, (const void *)b);
	case SYS_futimesat:     return __kv_futimesat(a, (const char *)b, (const void *)c);
	case SYS_utime:         return __kv_utime((const char *)a, (const void *)b);
	case SYS_mknod:
	case SYS_mknodat:
		return -KE_PERM;    /* no device or FIFO files */
	case SYS_fallocate:     return -KE_OPNOTSUPP;
	case SYS_fadvise64:
	case SYS_readahead:
	case SYS_sync_file_range:
		return __kv_fd_get(a) ? 0 : -KE_BADF;   /* advice: nothing to do */
	case SYS_sendfile: {
		/* sendfile(out, in, offset, count): read and write. The input
		 * must be a file, as Linux's must be one it can map (a pipe or a
		 * socket is EINVAL there too): it is read with pread from the
		 * position given, or from its own position, which then moves
		 * by what was WRITTEN - a short write (a full non-blocking
		 * socket, a signal) leaves the rest unread for the next call
		 * instead of read and lost (audit 14). */
		unsigned long long ie = __kv_fd_get(b);
		if (ie == 0)
			return -KE_BADF;
		if (KV_FD_KIND(ie) != KV_FD_FILE)
			return -KE_INVAL;
		if (d < 0)
			return -KE_INVAL;
		long *offset = (long *)c, at;
		if (offset) {
			at = *offset;
			if (at < 0)
				return -KE_INVAL;
		} else {
			at = __kv_lseek(b, 0, 1 /* SEEK_CUR */);
			if (at < 0)
				return at;
		}
		char buffer[4096];
		long done = 0, err = 0;
		while (done < d) {
			long want = d - done < (long)sizeof buffer ? d - done : (long)sizeof buffer;
			long r = __kv_pread(b, buffer, want, at + done, 0);
			if (r <= 0) {
				err = r;
				break;
			}
			long w = __kv_write_slow((int)a, buffer, (unsigned long)r);
			if (w < 0) {
				err = w;
				break;
			}
			done += w;
			if (w < r)
				break;
		}
		if (done > 0 || err == 0) {
			if (offset)
				*offset = at + done;
			else if (done > 0)
				__kv_lseek(b, at + done, 0 /* SEEK_SET */);
			return done;
		}
		return err;
	}
	case SYS_sendmmsg:
		return __kv_sendmmsg(a, (void *)b, c, d);
	case SYS_recvmmsg:
		return __kv_recvmmsg(a, (void *)b, c, d, (void *)e);

	/* Sockets (socket.c). */
	case SYS_socket:        return __kv_socket(a, b, c);
	case SYS_socketpair:    return __kv_socketpair(a, b, c, (int *)d);
	case SYS_bind:          return __kv_bind(a, (const void *)b, c);
	case SYS_connect:       return __kv_connect(a, (const void *)b, c);
	case SYS_listen:        return __kv_listen(a, b);
	case SYS_accept:        return __kv_accept4(a, (void *)b, (unsigned *)c, 0);
	case SYS_accept4:       return __kv_accept4(a, (void *)b, (unsigned *)c, d);
	case SYS_shutdown:      return __kv_shutdown(a, b);
	case SYS_getsockname:   return __kv_sockname(a, (void *)b, (unsigned *)c, 0);
	case SYS_getpeername:   return __kv_sockname(a, (void *)b, (unsigned *)c, 1);
	case SYS_sendto:        return __kv_sendto(a, (const void *)b, c, d, (const void *)e, f);
	case SYS_recvfrom:      return __kv_recvfrom(a, (void *)b, c, d, (void *)e, (unsigned *)f);
	case SYS_sendmsg:       return __kv_sendmsg(a, (const void *)b, c);
	case SYS_recvmsg:       return __kv_recvmsg(a, (void *)b, c);
	case SYS_setsockopt:    return __kv_setsockopt(a, b, c, (const void *)d, e);
	case SYS_getsockopt:    return __kv_getsockopt(a, b, c, (void *)d, (unsigned *)e);

	/* Waiting for several at once (poll.c). */
	case SYS_poll:          return __kv_poll((void *)a, b, c);
	case SYS_ppoll:         return __kv_ppoll((void *)a, b, (const void *)c, (const void *)d, e);
	case SYS_select:
		if (e) {
			const long *tv = (const long *)e;
			if (tv[0] < 0 || tv[1] < 0 || tv[1] >= 1000000)
				return -KE_INVAL;
			long us = tv[0] > 1000000000L ? -1 : tv[0] * 1000000 + tv[1];
			return __kv_pselect(a, (void *)b, (void *)c, (void *)d, 0, us, 0);
		}
		return __kv_pselect(a, (void *)b, (void *)c, (void *)d, 0, -1, 0);
	case SYS_pselect6:
		return __kv_pselect(a, (void *)b, (void *)c, (void *)d, (const void *)e,
		                    e ? -2 : -1, (const void *)f);
	/* The layer's own objects (events.c). */
	case SYS_epoll_create:  return a > 0 ? __kv_epoll_create1(0) : -KE_INVAL;
	case SYS_epoll_create1: return __kv_epoll_create1(a);
	case SYS_epoll_ctl:     return __kv_epoll_ctl(a, b, c, (const void *)d);
	case SYS_epoll_wait:    return __kv_epoll_pwait(a, (void *)b, c, d, 0, 8);
	case SYS_epoll_pwait:   return __kv_epoll_pwait(a, (void *)b, c, d, (const void *)e, f);
	case SYS_eventfd:       return __kv_eventfd2((unsigned long)a, 0);
	case SYS_eventfd2:      return __kv_eventfd2((unsigned long)a, b);
	case SYS_signalfd:      return __kv_signalfd4(a, (const void *)b, c, 0);
	case SYS_signalfd4:     return __kv_signalfd4(a, (const void *)b, c, d);
	case SYS_timerfd_create: return __kv_timerfd_create(a, b);
	case SYS_timerfd_settime:
		return __kv_timerfd_settime(a, b, (const void *)c, (void *)d);
	case SYS_timerfd_gettime: return __kv_timerfd_gettime(a, (void *)b);
	case SYS_memfd_create:  return __kv_memfd_create((const char *)a, b);
	case SYS_inotify_init:
	case SYS_inotify_init1:
		return -KE_NOSYS;   /* docs/MUSL.md: not in Kovalen (yet) */

	/* Memory (memory.c). */
	case SYS_mmap:          return __kv_mmap(a, b, c, d, e, f);
	case SYS_munmap:        return __kv_munmap(a, b);
	case SYS_mprotect:      return __kv_mprotect(a, b, c);
	case SYS_madvise:       return __kv_madvise(a, b, c);
	case SYS_msync:         return __kv_msync(a, b, c);
	case SYS_brk:           return -KE_NOMEM;   /* no heap break: musl's malloc maps */
	case SYS_mremap:        return -KE_NOSYS;   /* musl's realloc copies instead */
	case SYS_mlock:
	case SYS_munlock:
	case SYS_mlock2:
	case SYS_munlockall:    return 0;   /* Kovalen never pages memory out */
	case SYS_mlockall:      return (a & ~7L) ? -KE_INVAL : 0;
	case SYS_mincore:       return -KE_NOSYS;

	/* Time and chance (time.c, timer.c). */
	case SYS_clock_gettime: return __kv_clock_gettime(a, (void *)b);
	case SYS_clock_getres:  return __kv_clock_getres(a, (void *)b);
	case SYS_nanosleep:     return __kv_nanosleep((const void *)a, (void *)b);
	case SYS_clock_nanosleep:
		return __kv_clock_nanosleep(a, b, (const void *)c, (void *)d);
	case SYS_getrandom:     return __kv_getrandom((void *)a, b, c);
	case SYS_gettimeofday: {
		struct kv_timespec ts;
		long r = __kv_clock_gettime(0, &ts);
		if (r < 0)
			return r;
		if (a) {
			long *tv = (long *)a;
			tv[0] = ts.tv_sec;
			tv[1] = ts.tv_nsec / 1000;
		}
		if (b)
			((int *)b)[0] = ((int *)b)[1] = 0;
		return 0;
	}
	case SYS_time: {
		struct kv_timespec ts;
		__kv_clock_gettime(0, &ts);
		if (a)
			*(long *)a = ts.tv_sec;
		return ts.tv_sec;
	}
	case SYS_clock_settime:
	case SYS_settimeofday:
	case SYS_clock_adjtime:
	case SYS_adjtimex:      return -KE_PERM;   /* Kovalen's time service sets it */
	case SYS_alarm:         return __kv_alarm(a);
	case SYS_setitimer:     return __kv_setitimer(a, (const void *)b, (void *)c);
	case SYS_getitimer:     return __kv_getitimer(a, (void *)b);
	case SYS_timer_create:  return __kv_timer_create(a, (void *)b, (int *)c);
	case SYS_timer_settime: return __kv_timer_settime(a, b, (const void *)c, (void *)d);
	case SYS_timer_gettime: return __kv_timer_gettime(a, (void *)b);
	case SYS_timer_getoverrun: return __kv_timer_getoverrun(a);
	case SYS_timer_delete:  return __kv_timer_delete(a);
	case SYS_times:         return __kv_times((void *)a);
	case SYS_getrusage:     return __kv_getrusage(a, (void *)b);
	case SYS_sysinfo:       return __kv_sysinfo((void *)a);

	/* The process and its threads. */
	case SYS_exit_group:
		KV1(SYS_EXIT, a & 0xff);
		__builtin_unreachable();
	case SYS_exit:
		/* One thread ends; the last one ends the program with `a`. */
		for (;;)
			KV3(SYS_THREAD, THREAD_EXIT, a & 0xff, 0);
	case SYS_getpid:        return KV0(SYS_GETPID);
	case SYS_getppid:       return __kv_getppid();
	case SYS_gettid:        return KV1(SYS_THREAD, THREAD_SELF) & 0x3fffffff;
	case SYS_set_tid_address:
		/* The word the kernel clears and wakes when this thread ends
		 * (musl: the thread list's lock); returns the id. */
		{
			long id = __kv_err(KV2(SYS_THREAD, THREAD_SET_CLEAR_ID, a));
			return id < 0 ? id : id & 0x3fffffff;   /* (an error stays one) */
		}
	case SYS_set_robust_list:
		/* Accepted, nothing to keep: musl walks the list itself when a
		 * thread ends, and a thread can't end any other way on Kovalen
		 * (a fault ends the program; src/thread/kovalen_robust.c, K234). */
		return b == 24 ? 0 : -KE_INVAL;
	case SYS_get_robust_list:
		return __kv_get_robust_list(a, (void **)b, (size_t *)c);
	case SYS_arch_prctl:
		if (a == L_ARCH_SET_FS)
			return __kv_err(KV2(SYS_THREAD, THREAD_SET_TLS, b));
		if (a == L_ARCH_GET_FS) {
			/* The FS base itself can't be read from ring 3 without
			 * FSGSBASE; musl's (and the x86-64 TLS ABI's) word at
			 * %fs:0 is the thread pointer, which is the base. */
			unsigned long tp;
			__asm__ ("mov %%fs:0,%0" : "=r"(tp));
			*(unsigned long *)b = tp;
			return 0;
		}
		return -KE_INVAL;
	case SYS_sched_yield:   return KV0(SYS_YIELD);
	case SYS_futex:         return __kv_futex(a, b, c, d, e, f);
	case SYS_membarrier:    return -KE_NOSYS;   /* musl falls back to signals */
	case SYS_sched_getaffinity: case SYS_sched_setaffinity:
	case SYS_sched_getscheduler: case SYS_sched_setscheduler:
	case SYS_sched_getparam: case SYS_sched_setparam:
	case SYS_sched_get_priority_max: case SYS_sched_get_priority_min:
	case SYS_sched_rr_get_interval:
	case SYS_getpriority: case SYS_setpriority:
		return __kv_sched(n, a, b, c);
	case SYS_prctl:         return __kv_prctl(a, b, c, d, e);
	case SYS_getcpu:
		/* Which processor: Kovalen moves threads freely; 0 is as true
		 * as any (sched_getcpu is a hint). */
		if (a)
			*(unsigned *)a = 0;
		if (b)
			*(unsigned *)b = 0;
		return 0;
	case SYS_personality:   return (a == 0 || a == 0xffffffff) ? 0 : -KE_INVAL;
	case SYS_wait4:         return __kv_wait4(a, (int *)b, c, (void *)d);
	case SYS_waitid:        return __kv_waitid(a, b, (void *)c, d, (void *)e);
	case SYS_getpgid:
	case SYS_getsid:
		/* A program's group and session are taken to be itself (K240). */
		return (a == 0 || a == KV0(SYS_GETPID)) ? KV0(SYS_GETPID) : -KE_SRCH;
	case SYS_getpgrp:       return KV0(SYS_GETPID);
	case SYS_setpgid:       return (a == 0 || a == KV0(SYS_GETPID)) ? 0 : -KE_SRCH;
	case SYS_setsid:        return KV0(SYS_GETPID);

	/* Signals (signal.c). Linux's sigset is the same 64-bit word as
	 * Kovalen's: bit n - 1 for signal n. */
	case SYS_rt_sigprocmask:
		if (d != 8)
			return -KE_INVAL;
		return __kv_err(KV4(SYS_SIGNAL, SIGNAL_MASK, a, b, c));
	case SYS_rt_sigaction:  return __kv_sigaction(a, (const void *)b, (void *)c, d);
	case SYS_rt_sigpending: return __kv_sigpending((void *)a, b);
	case SYS_rt_sigsuspend: return __kv_sigsuspend((const void *)a, b);
	case SYS_rt_sigtimedwait:
		return __kv_sigtimedwait((const void *)a, (void *)b, (const void *)c, d);
	case SYS_sigaltstack:   return __kv_sigaltstack((const void *)a, (void *)b);
	case SYS_kill:          return __kv_kill(a, b);
	case SYS_tkill:         return __kv_tgkill(-1, a, b);
	case SYS_tgkill:        return __kv_tgkill(a, b, c);
	case SYS_rt_sigqueueinfo:   return __kv_sigqueueinfo(a, b, (const void *)c);
	case SYS_rt_tgsigqueueinfo: return __kv_tgsigqueueinfo(a, b, c, (const void *)d);
	case SYS_pause:         return __kv_pause();
	case SYS_rt_sigreturn:  return -KE_NOSYS;   /* __restore_rt: SIGNAL_RETURN */

	/* Who it runs as: Kovalen has no set-user-id, so real = effective =
	 * saved, and nothing may change it. */
	case SYS_getuid:
	case SYS_geteuid:       return uid();
	case SYS_getgid:
	case SYS_getegid:       return gid();
	case SYS_getresuid:
		*(unsigned *)a = *(unsigned *)b = *(unsigned *)c = (unsigned)uid();
		return 0;
	case SYS_getresgid:
		*(unsigned *)a = *(unsigned *)b = *(unsigned *)c = (unsigned)gid();
		return 0;
	case SYS_getgroups:
		if (a < 0)
			return -KE_INVAL;
		if (a == 0)
			return 1;
		*(unsigned *)b = (unsigned)gid();
		return 1;
	case SYS_setuid: case SYS_setgid: case SYS_setreuid: case SYS_setregid:
	case SYS_setresuid: case SYS_setresgid: case SYS_setgroups:
	case SYS_setfsuid: case SYS_setfsgid:
		return -KE_PERM;

	case SYS_uname:         return uname((void *)a);
	case SYS_prlimit64:     return prlimit(a, b, (const void *)c, (void *)d);
	case SYS_getrlimit:     return prlimit(0, a, 0, (void *)b);
	case SYS_setrlimit:     return prlimit(0, a, (const void *)b, 0);

	/* No fork: Kovalen starts programs with its own spawn
	 * (process/posix_spawn.c); execve is a spawn that the caller then
	 * stands in for until it ends (process.c). */
	case SYS_fork:
	case SYS_vfork:
	case SYS_clone:
	case SYS_clone3:
		return -KE_NOSYS;
	case SYS_execve:
		return __kv_execve((const char *)a, (char *const *)b, (char *const *)c);
	case SYS_execveat:
		if (a != L_AT_FDCWD && ((const char *)b)[0] != '/')
			return -KE_NOSYS;
		return __kv_execve((const char *)b, (char *const *)c, (char *const *)d);

	default:
		return -KE_NOSYS;
	}
}

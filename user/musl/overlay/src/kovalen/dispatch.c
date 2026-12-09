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
#include "abi/signal.h"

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

/* prlimit64 on ourselves (pid 0): what Kovalen allows, read only. */
static long prlimit(long pid, long resource, const void *new_limit, void *old_limit)
{
	if (pid != 0 && pid != KV0(SYS_GETPID))
		return -KE_PERM;
	if ((unsigned long)resource >= L_RLIMIT_NLIMITS)
		return -KE_INVAL;
	struct kv_rlimit r = { L_RLIM_INFINITY, L_RLIM_INFINITY };
	if (resource == L_RLIMIT_STACK)
		r.cur = r.max = 256 * 1024;     /* USER_STACK_PAGES (proc/process.h) */
	else if (resource == L_RLIMIT_NOFILE)
		r.cur = r.max = KV_FD_MAX;
	if (old_limit)
		*(struct kv_rlimit *)old_limit = r;
	if (new_limit) {
		const struct kv_rlimit *n = new_limit;
		if (n->cur > n->max)
			return -KE_INVAL;
		if (n->max > r.max)
			return -KE_PERM;
		/* Lowering is accepted and not enforced (docs/MUSL.md). */
	}
	return 0;
}

/* ----------------------------------------------------------- futexes -- */

#define L_FUTEX_WAIT     0
#define L_FUTEX_WAKE     1
#define L_FUTEX_PRIVATE  128
#define L_FUTEX_CLOCK_REALTIME 256

struct kv_timespec {
	long tv_sec;
	long tv_nsec;
};

/*
 * Phase 1: FUTEX_WAIT with a relative timeout, in Kovalen's milliseconds
 * (rounded up: never shorter than asked), and FUTEX_WAKE. Phase 2 adds
 * nanosecond and absolute deadlines, FUTEX_WAIT_BITSET (Rust's std) and
 * FUTEX_REQUEUE / CMP_REQUEUE (musl's condition variables) - see
 * docs/MUSL.md.
 */
hidden long __kv_futex(long address, long op, long value, long timeout, long address2,
                       long value3)
{
	(void)address2;
	(void)value3;
	switch (op & ~(long)(L_FUTEX_PRIVATE | L_FUTEX_CLOCK_REALTIME)) {
	case L_FUTEX_WAIT: {
		uint64_t ms = TIMEOUT_FOREVER;
		if (timeout) {
			const struct kv_timespec *t = (const void *)timeout;
			if (t->tv_sec < 0 || t->tv_nsec < 0 || t->tv_nsec >= 1000000000L)
				return -KE_INVAL;
			if ((unsigned long)t->tv_sec < (1UL << 40))
				ms = (uint64_t)t->tv_sec * 1000 + ((uint64_t)t->tv_nsec + 999999) / 1000000;
		}
		return __kv_err(KV4(SYS_FUTEX, FUTEX_WAIT, address, (uint32_t)value, ms));
	}
	case L_FUTEX_WAKE:
		return __kv_err(KV3(SYS_FUTEX, FUTEX_WAKE, address, value < 0 ? 0x7fffffff : value));
	default:
		return -KE_NOSYS;
	}
}

/* --------------------------------------------------------- dispatch -- */

#define L_ARCH_SET_FS 0x1002
#define L_ARCH_GET_FS 0x1003

hidden long __kv_dispatch(long n, long a, long b, long c, long d, long e, long f)
{
	switch (n) {
	/* Descriptors (fd.c). read and write come here only through
	 * syscall() with a number not known at compile time. */
	case SYS_read:          return __kv_read(a, b, c);
	case SYS_write:         return __kv_write(a, b, c);
	case SYS_readv:         return __kv_readv(a, (const void *)b, c);
	case SYS_writev:        return __kv_writev(a, (const void *)b, c);
	case SYS_close:         return __kv_close(a);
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

	/* Memory (memory.c). */
	case SYS_mmap:          return __kv_mmap(a, b, c, d, e, f);
	case SYS_munmap:        return __kv_munmap(a, b);
	case SYS_mprotect:      return __kv_mprotect(a, b, c);
	case SYS_madvise:       return __kv_madvise(a, b, c);
	case SYS_msync:         return __kv_msync(a, b, c);
	case SYS_brk:           return -KE_NOMEM;   /* no heap break: musl's malloc maps */

	/* Time and chance (time.c). */
	case SYS_clock_gettime: return __kv_clock_gettime(a, (void *)b);
	case SYS_clock_getres:  return __kv_clock_getres(a, (void *)b);
	case SYS_nanosleep:     return __kv_nanosleep((const void *)a, (void *)b);
	case SYS_clock_nanosleep:
		return __kv_clock_nanosleep(a, b, (const void *)c, (void *)d);
	case SYS_getrandom:     return __kv_getrandom((void *)a, b, c);

	/* The process and its threads. */
	case SYS_exit_group:
		KV1(SYS_EXIT, a & 0xff);
		__builtin_unreachable();
	case SYS_exit:
		/* One thread ends; the last one ends the program with `a`. */
		for (;;)
			KV3(SYS_THREAD, THREAD_EXIT, a & 0xff, 0);
	case SYS_getpid:        return KV0(SYS_GETPID);
	case SYS_gettid:        return KV1(SYS_THREAD, THREAD_SELF) & 0x3fffffff;
	case SYS_set_tid_address:
		/* Phase 1: the id only. Phase 2 registers the word the kernel
		 * clears and wakes when the thread ends (THREAD_SET_CLEAR_ID). */
		return KV1(SYS_THREAD, THREAD_SELF) & 0x3fffffff;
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

	/* Signals: the mask only, for now (Phase 2: actions, sending, the
	 * alternate stack, sigsuspend, sigtimedwait). Linux's sigset is the
	 * same 64-bit word as Kovalen's: bit n - 1 for signal n. */
	case SYS_rt_sigprocmask:
		if (d != 8)
			return -KE_INVAL;
		return __kv_err(KV4(SYS_SIGNAL, SIGNAL_MASK, a, b, c));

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

	/* No fork, no exec: Kovalen starts programs with its own spawn
	 * (posix_spawn, Phase 2). */
	case SYS_fork:
	case SYS_vfork:
	case SYS_execve:
	case SYS_execveat:
		return -KE_NOSYS;

	default:
		return -KE_NOSYS;
	}
}

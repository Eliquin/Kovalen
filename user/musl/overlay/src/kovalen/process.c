/*
 * process.c - children, spawning, scheduling and the process's own
 * numbers: wait4/waitid on SYS_WAIT, posix_spawn and execve on
 * PROCESS_SPAWN (abi/process.h), sched_* on SYS_SCHED, getrusage, times,
 * sysinfo, prctl.
 *
 * Kovalen has no fork and no exec: a program starts another with spawn.
 * posix_spawn (process/posix_spawn.c) comes here with its file actions
 * already applied to the child's standard descriptors; execve is spawn,
 * wait, then exit with the child's status (docs/MUSL.md: the pid changes,
 * which a program that exec's itself can see; debt K240), the stand-in
 * forwarding signals and closing close-on-exec descriptors meanwhile.
 */
#include "kovalen_impl.h"

/* ------------------------------------------------- exit statuses -- */

/* Kovalen's exit code as Linux's wait status. */
static int linux_status(int code)
{
	if (code >= 0 && code <= 255)
		return code << 8;
	if (EXIT_IS_SIGNAL(code))
		return EXIT_SIGNAL_NUMBER(code) & 0x7f;
	if (code == EXIT_KILLED)
		return SIGKILL;
	return SIGSEGV;             /* crashed (EXIT_CRASHED) and the like */
}

#define L_WNOHANG    1
#define L_WUNTRACED  2
#define L_WEXITED    4
#define L_WCONTINUED 8
#define L_WNOWAIT    0x01000000
#define L_WALL       0x40000000
#define L_WCLONE     0x80000000

hidden long __kv_wait4(long pid, int *status, long options, void *rusage)
{
	if (options & ~(long)(L_WNOHANG | L_WUNTRACED | L_WCONTINUED | L_WALL | L_WCLONE | 0x20000000))
		return -KE_INVAL;
	/* Process groups: Kovalen's children are all in ours (K240). */
	if (pid < -1 || pid == 0)
		pid = -1;
	int code = 0;
	long r = KVB3(SYS_WAIT, pid, &code, (options & L_WNOHANG) ? WAIT_NO_HANG : 0);
	if (r == -KE_AGAIN && (options & L_WNOHANG))
		return 0;
	if (r < 0)
		return __kv_err(r);
	if (status)
		*status = linux_status(code);
	if (rusage)
		__builtin_memset(rusage, 0, 144);
	return r;
}

struct kv_siginfo_child {
	int signo, errno_, code, pad;
	int pid;
	unsigned uid;
	int status;
	char rest[100];
};

hidden long __kv_waitid(long type, long id, void *info_out, long options, void *rusage)
{
	if (!(options & L_WEXITED) || (options & L_WNOWAIT))
		return -KE_INVAL;   /* stopped / continued children: none; WNOWAIT: K240 */
	long pid;
	if (type == 0)          /* P_ALL */
		pid = -1;
	else if (type == 1)     /* P_PID */
		pid = id;
	else if (type == 2)     /* P_PGID: one group */
		pid = -1;
	else
		return -KE_INVAL;
	int code = 0;
	long r = KVB3(SYS_WAIT, pid, &code, (options & L_WNOHANG) ? WAIT_NO_HANG : 0);
	struct kv_siginfo_child *info = info_out;
	if (r == -KE_AGAIN && (options & L_WNOHANG)) {
		if (info)
			__builtin_memset(info, 0, 128);
		return 0;
	}
	if (r < 0)
		return __kv_err(r);
	if (info) {
		__builtin_memset(info, 0, 128);
		info->signo = 17;       /* SIGCHLD */
		info->pid = (int)r;
		info->uid = 0;
		int s = linux_status(code);
		if ((s & 0x7f) == 0) {
			info->code = 1;     /* CLD_EXITED */
			info->status = (s >> 8) & 0xff;
		} else {
			info->code = 2;     /* CLD_KILLED */
			info->status = s & 0x7f;
		}
	}
	if (rusage)
		__builtin_memset(rusage, 0, 144);
	return 0;
}

/* ---------------------------------------------------------- getppid -- */

static struct process_entry list[PROCESS_LIST_MAX];
static int list_lock;

hidden long __kv_getppid(void)
{
	long self = KV0(SYS_GETPID);
	while (__atomic_exchange_n(&list_lock, 1, __ATOMIC_ACQUIRE))
		KV0(SYS_YIELD);
	long parent = 0;
	long n = KV2(SYS_PROCESS_LIST, list, PROCESS_LIST_MAX);
	for (long i = 0; i < n; i++)
		if (list[i].pid == self) {
			parent = list[i].parent_pid;
			break;
		}
	__atomic_store_n(&list_lock, 0, __ATOMIC_RELEASE);
	return parent;
}

/* ------------------------------------------------------------ spawn -- */

/* A standard handle for the child: the handle behind a descriptor of
 * ours, or PIPE_SPAWN_INHERIT (the console, or descriptor closed). */
static int std_handle(int fd)
{
	if (fd < 0)
		return PIPE_SPAWN_INHERIT;
	unsigned long long e = __kv_fd_get(fd);
	if (e == 0)
		return PIPE_SPAWN_INHERIT;
	unsigned kind = KV_FD_KIND(e);
	if (kind == KV_FD_FILE || kind == KV_FD_PIPE || kind == KV_FD_DIR)
		return KV_FD_HANDLE(e);
	return PIPE_SPAWN_INHERIT;  /* the console; a socket can't be one */
}

/*
 * THE SHELL (K242). musl's system() and popen(), and every ported program
 * that runs a command line, start "/bin/sh" (execl, posix_spawn,
 * posix_spawnp("sh"), execvp("sh") along PATH). Kovalen's shell is kosh
 * (/bin/kosh, G8d): that exact path is started as /bin/kosh instead, with
 * the arguments as given ("sh -c LINE" is kosh's -c). Nothing else is
 * renamed, and kosh is started like any program - the same account, the
 * same spawn checks and permissions: it can do only what the caller can.
 * kosh's syntax is its own, small one (user/programs/kosh/parse.h): pipes,
 * redirections, ; && || &, quotes and $NAME - no `[`, `{ }`, loops or
 * functions (docs/MUSL.md section 4.6).
 */
static const char *shell_path(const char *path)
{
	static const char sh[] = "/bin/sh";
	for (int i = 0; i < (int)sizeof sh; i++)
		if (path[i] != sh[i])
			return path;
	return "/bin/kosh";
}

/* musl's internal signals (SIGTIMER, SIGCANCEL, SIGSYNCCALL): never
 * passed on blocked or ignored - the child's own library needs them. */
#define KV_INTERNAL_SIGNALS (SIGNAL_BIT(32) | SIGNAL_BIT(33) | SIGNAL_BIT(34))

hidden void __kv_spawn_signals_now(struct kv_spawn_signals *out)
{
	uint64_t mask = 0;
	if (KV4(SYS_SIGNAL, SIGNAL_MASK, SIGNAL_BLOCK, 0, &mask) < 0)
		mask = 0;
	uint64_t ignored = 0;
	for (int sig = 1; sig <= SIGNAL_MAX; sig++) {
		struct signal_action a;
		if (sig != SIGKILL && KV4(SYS_SIGNAL, SIGNAL_ACTION, sig, 0, &a) == 0 &&
		    a.handler == SIGNAL_IGNORE)
			ignored |= SIGNAL_BIT(sig);
	}
	out->blocked = mask & ~(KV_INTERNAL_SIGNALS | SIGNAL_BIT(SIGKILL));
	out->ignored = ignored & ~KV_INTERNAL_SIGNALS;
}

/* PROCESS_SPAWN. `signals`: the child's mask and ignored signals
 * (PROCESS_SPAWN_SIGNALS, K1242), or NULL for none. */
hidden long __kv_spawn(const char *path, char *const *argv, char *const *envp,
                       const int *std_fds, const char *cwd, int new_group,
                       const struct kv_spawn_signals *signals)
{
	if (!path)
		return -KE_FAULT;
	path = shell_path(path);
	long argc = 0;
	while (argv && argv[argc])
		argc++;
	long envc = 0;
	while (envp && envp[envc])
		envc++;
	if (argc > SPAWN_MAX_ARGS || envc > SPAWN_MAX_ENV)
		return -KE_2BIG;
	struct process_spawn_sig request;
	__builtin_memset(&request, 0, sizeof request);
	request.env.spawn.program = (uint64_t)(unsigned long)path;
	request.env.spawn.argv = (uint64_t)(unsigned long)argv;
	request.env.spawn.argc = (uint64_t)argc;
	request.env.spawn.cwd = (uint64_t)(unsigned long)cwd;
	for (int i = 0; i < 3; i++)
		request.env.spawn.std[i] = std_handle(std_fds ? std_fds[i] : i);
	request.env.spawn.flags = PROCESS_SPAWN_ENVIRONMENT |
	                          (new_group ? PROCESS_SPAWN_NEW_GROUP : 0) |
	                          (signals ? PROCESS_SPAWN_SIGNALS : 0);
	request.env.spawn.uid = PROCESS_SPAWN_SAME_ACCOUNT;
	request.env.spawn.gid = PROCESS_SPAWN_SAME_ACCOUNT;
	request.env.envp = (uint64_t)(unsigned long)envp;
	request.env.envc = (uint64_t)envc;
	if (signals) {
		request.blocked = signals->blocked;
		request.ignored = signals->ignored & ~SIGNAL_BIT(SIGKILL);
	}
	struct process_spawned out;
	long pid = KV3(SYS_PROCESS, PROCESS_SPAWN, &request, &out);
	if (pid < 0)
		return __kv_err(pid);   /* ESHUTTINGDOWN as it is (K1281) */
	KV1(SYS_HANDLE_CLOSE, out.handle);   /* SYS_WAIT collects it by pid */
	return pid;
}

/*
 * execve's stand-in (audit 14). With no exec in place, the caller stays
 * as the child's stand-in until the child ends, and exits with its
 * status. What it does meanwhile to look like the program it "became":
 *   - every signal it may catch and is not ignoring is sent on to the
 *     child (a supervisor's SIGTERM to the pid it started reaches the
 *     real program), by a forwarder installed before the spawn - one
 *     that comes before the child's pid is known is kept and sent on
 *     once it is. Not SIGKILL and SIGSTOP (nobody can catch them: the
 *     stand-in ends and the child goes on - docs/MUSL.md 5.6, debt K1240), SIGCHLD
 *     (the child's own ending), SIGMEMORY (the kernel's word to this
 *     program) and musl's internal 32-34. An ignored signal stays
 *     ignored, as exec keeps it. A fault of the stand-in's own threads
 *     is never forwarded: the default comes back and the fault ends it.
 *   - its close-on-exec descriptors are closed, as exec closes them (a
 *     lock held through one is let go).
 * Its other threads and timers still run: only an exec in the kernel
 * could end them (debt K1240).
 */
hidden void __restore_rt(void);

static long standin_child;              /* the child, once known */
static uint64_t standin_early;          /* signals that came before */
static uint64_t standin_set;            /* the forwarded signals */
static struct signal_action standin_old[SIGNAL_MAX + 1];

static void standin_forward(int sig, struct signal_info *ki, struct signal_context *kc)
{
	(void)kc;
	if (ki->code == SIGNAL_FROM_FAULT) {
		struct signal_action dfl;
		__builtin_memset(&dfl, 0, sizeof dfl);
		KV4(SYS_SIGNAL, SIGNAL_ACTION, sig, &dfl, 0);
		return;                 /* runs the instruction again: ends */
	}
	long child = __atomic_load_n(&standin_child, __ATOMIC_ACQUIRE);
	if (child <= 0) {
		__atomic_fetch_or(&standin_early, SIGNAL_BIT(sig), __ATOMIC_ACQ_REL);
		return;
	}
	if (ki->code == SIGNAL_FROM_QUEUE)
		KV4(SYS_SIGNAL, SIGNAL_SEND_VALUE, child, sig, ki->value);
	else
		KV3(SYS_SIGNAL, SIGNAL_SEND, child, sig);
}

static int standin_forwards(int sig)
{
	return sig != SIGKILL && sig != 19 /* SIGSTOP */ && sig != SIGCHLD && sig != SIGMEMORY &&
	       (sig < 32 || sig > 34);
}

static void standin_install(void)
{
	struct signal_action fwd;
	__builtin_memset(&fwd, 0, sizeof fwd);
	fwd.handler = (uint64_t)(unsigned long)standin_forward;
	fwd.restorer = (uint64_t)(unsigned long)__restore_rt;
	fwd.mask = ~0ull;               /* one forward at a time */
	__atomic_store_n(&standin_child, 0, __ATOMIC_RELEASE);
	__atomic_store_n(&standin_early, 0, __ATOMIC_RELEASE);
	standin_set = 0;
	for (int sig = 1; sig <= SIGNAL_MAX; sig++) {
		if (!standin_forwards(sig))
			continue;
		if (KV4(SYS_SIGNAL, SIGNAL_ACTION, sig, 0, &standin_old[sig]) < 0 ||
		    standin_old[sig].handler == SIGNAL_IGNORE)
			continue;
		if (KV4(SYS_SIGNAL, SIGNAL_ACTION, sig, &fwd, 0) == 0)
			standin_set |= SIGNAL_BIT(sig);
	}
}

/* The spawn failed: the program goes on as it was, with what came
 * meanwhile delivered to it now. */
static void standin_remove(void)
{
	for (int sig = 1; sig <= SIGNAL_MAX; sig++)
		if (standin_set & SIGNAL_BIT(sig))
			KV4(SYS_SIGNAL, SIGNAL_ACTION, sig, &standin_old[sig], 0);
	uint64_t early = __atomic_exchange_n(&standin_early, 0, __ATOMIC_ACQ_REL);
	long self = KV0(SYS_GETPID);
	for (int sig = 1; sig <= SIGNAL_MAX; sig++)
		if (early & SIGNAL_BIT(sig))
			KV3(SYS_SIGNAL, SIGNAL_SEND, self, sig);
}

hidden long __kv_execve(const char *path, char *const *argv, char *const *envp)
{
	/* exec keeps the mask and the ignored signals (K1242): read before
	 * the forwarders change the actions. */
	struct kv_spawn_signals signals;
	__kv_spawn_signals_now(&signals);
	standin_install();
	long pid = __kv_spawn(path, argv, envp, 0, 0, 0, &signals);
	if (pid < 0) {
		standin_remove();
		return pid;
	}
	/* From here on this program is only the child's stand-in. */
	__atomic_store_n(&standin_child, pid, __ATOMIC_RELEASE);
	uint64_t early = __atomic_exchange_n(&standin_early, 0, __ATOMIC_ACQ_REL);
	for (int sig = 1; sig <= SIGNAL_MAX; sig++)
		if (early & SIGNAL_BIT(sig))
			KV3(SYS_SIGNAL, SIGNAL_SEND, pid, sig);
	for (int fd = 0; fd < KV_FD_MAX; fd++) {
		unsigned long long e = __kv_fd_get(fd);
		if (e != 0 && (KV_FD_FLAGS(e) & KV_FDF_CLOEXEC))
			__kv_close(fd);
	}
	/* This thread takes the forwarded signals (any thread may: the
	 * forwarder runs wherever one lands). */
	KV4(SYS_SIGNAL, SIGNAL_MASK, SIGNAL_UNBLOCK, &standin_set, 0);
	int code = 0;
	long r;
	do
		r = KV3(SYS_WAIT, pid, &code, 0);
	while (r == -KE_INTR);
	if (r < 0)
		code = 127;
	if (!(code >= 0 && code <= 255)) {
		int sig = EXIT_IS_SIGNAL(code) ? EXIT_SIGNAL_NUMBER(code)
		        : code == EXIT_KILLED ? SIGKILL : SIGSEGV;
		struct signal_action dfl = { 0 };
		uint64_t all = ~0ull;
		KV4(SYS_SIGNAL, SIGNAL_ACTION, sig, &dfl, 0);
		KV4(SYS_SIGNAL, SIGNAL_MASK, SIGNAL_UNBLOCK, &all, 0);
		KV3(SYS_SIGNAL, SIGNAL_SEND, KV0(SYS_GETPID), sig);
		code = 128 + sig;
	}
	for (;;)
		KV1(SYS_EXIT, code & 0xff);
}

/* ------------------------------------------------------- scheduling -- */

#define L_SCHED_OTHER 0
#define L_SCHED_BATCH 3
#define L_SCHED_IDLE  5

static int nice_of(long priority)
{
	switch (priority) {
	case PRIORITY_IDLE: return 19;
	case PRIORITY_LOW:  return 10;
	case PRIORITY_HIGH: return -10;
	default:            return 0;
	}
}

static unsigned priority_of(long nice)
{
	if (nice >= 15) return PRIORITY_IDLE;
	if (nice >= 5)  return PRIORITY_LOW;
	if (nice <= -5) return PRIORITY_HIGH;
	return PRIORITY_NORMAL;
}

static long cpu_count(void)
{
	static struct cpu_stats cpus[CPU_STATS_MAX];
	static long known;
	if (known)
		return known;
	long n = KV2(SYS_CPU_STATS, cpus, CPU_STATS_MAX);
	known = n > 0 ? n : 1;
	return known;
}

/* Linux numbers, so the dispatcher's switch can pass them through. */
#define L_sched_setparam          142
#define L_sched_getparam          143
#define L_sched_setscheduler      144
#define L_sched_getscheduler      145
#define L_sched_get_priority_max  146
#define L_sched_get_priority_min  147
#define L_sched_rr_get_interval   148
#define L_sched_setaffinity       203
#define L_sched_getaffinity       204
#define L_getpriority             140
#define L_setpriority             141

hidden long __kv_sched(long n, long a, long b, long c)
{
	switch (n) {
	case L_sched_getaffinity: {
		/* Every processor: Kovalen does not pin threads (K240). */
		long cpus = cpu_count();
		long bytes = (cpus + 63) / 64 * 8;
		if (b < bytes || (b & 7))
			return -KE_INVAL;
		unsigned long *mask = (unsigned long *)c;
		__builtin_memset(mask, 0, (unsigned long)bytes);
		for (long i = 0; i < cpus; i++)
			mask[i / 64] |= 1ul << (i % 64);
		return bytes;
	}
	case L_sched_setaffinity: {
		/* Kovalen does not pin threads (K240): a mask of every
		 * processor (what getaffinity says) changes nothing and is
		 * accepted; any narrower one would be a success that pins
		 * nothing, so it is EINVAL (audit 14; it used to be 0). */
		long cpus = cpu_count();
		const unsigned char *mask = (const unsigned char *)c;
		if (b < 0 || !mask)
			return -KE_INVAL;
		for (long i = 0; i < cpus; i++)
			if (i / 8 >= b || !(mask[i / 8] & (1u << (i % 8))))
				return -KE_INVAL;
		return 0;
	}
	case L_sched_getscheduler:
		return L_SCHED_OTHER;
	case L_sched_getparam:
		*(int *)b = 0;
		return 0;
	case L_sched_setscheduler:
		if (b != L_SCHED_OTHER && b != L_SCHED_BATCH && b != L_SCHED_IDLE)
			return -KE_PERM;    /* no realtime classes */
		if (c && *(const int *)c != 0)
			return -KE_INVAL;
		return 0;
	case L_sched_setparam:
		if (b && *(const int *)b != 0)
			return -KE_INVAL;
		return 0;
	case L_sched_get_priority_max:
	case L_sched_get_priority_min:
		return (a == L_SCHED_OTHER || a == L_SCHED_BATCH || a == L_SCHED_IDLE) ? 0 : -KE_INVAL;
	case L_sched_rr_get_interval: {
		long *ts = (long *)b;
		ts[0] = 0;
		ts[1] = 10000000;       /* the scheduler's 10 ms slice */
		return 0;
	}
	case L_getpriority: {
		if (a != 0)             /* PRIO_PROCESS only */
			return -KE_INVAL;
		long r = KV2(SYS_SCHED, SCHED_GET_PRIORITY, b);
		if (r < 0)
			return __kv_err(r);
		return 20 - nice_of(r);  /* the system call's 1..40 */
	}
	case L_setpriority:
		if (a != 0)
			return -KE_INVAL;
		return __kv_err(KV3(SYS_SCHED, SCHED_SET_PRIORITY, b, priority_of(c)));
	default:
		return -KE_NOSYS;
	}
}

/* --------------------------------------------------- usage, sysinfo -- */

struct kv_rusage {
	long utime_sec, utime_usec, stime_sec, stime_usec;
	long rest[14];
};

hidden long __kv_getrusage(long who, void *out)
{
	struct kv_rusage *u = out;
	__builtin_memset(u, 0, sizeof *u);
	uint64_t ns = 0;
	if (who == 0)               /* RUSAGE_SELF */
		KV3(SYS_CLOCK, CLOCK_OP_GET, CLOCK_ID_PROCESS_CPU, &ns);
	else if (who == 1)          /* RUSAGE_THREAD */
		KV3(SYS_CLOCK, CLOCK_OP_GET, CLOCK_ID_THREAD_CPU, &ns);
	else if (who != -1)         /* RUSAGE_CHILDREN: not counted (zero) */
		return -KE_INVAL;
	/* Kovalen does not split user and system time: all is user time. */
	u->utime_sec = (long)(ns / 1000000000ull);
	u->utime_usec = (long)(ns % 1000000000ull / 1000);
	return 0;
}

hidden long __kv_times(void *out)
{
	uint64_t ns = 0;
	KV3(SYS_CLOCK, CLOCK_OP_GET, CLOCK_ID_PROCESS_CPU, &ns);
	if (out) {
		long *t = out;
		t[0] = (long)(ns / 10000000ull);    /* clock ticks of 100 Hz */
		t[1] = t[2] = t[3] = 0;
	}
	return (long)(__kv_monotonic_ns() / 10000000ull);
}

struct kv_sysinfo {
	long uptime;
	unsigned long loads[3];
	unsigned long totalram, freeram, sharedram, bufferram, totalswap, freeswap;
	unsigned short procs, pad;
	unsigned long totalhigh, freehigh;
	unsigned mem_unit;
	char reserved[256];
};

hidden long __kv_sysinfo(void *out)
{
	struct system_info si;
	long r = KV1(SYS_SYSTEM_INFO, &si);
	if (r < 0)
		return __kv_err(r);
	struct kv_sysinfo *s = out;
	__builtin_memset(s, 0, 112);
	s->uptime = (long)(si.uptime_ms / 1000);
	s->totalram = si.ram_managed;
	s->freeram = si.ram_available;
	s->procs = (unsigned short)si.processes;
	s->mem_unit = 1;
	return 0;
}

/* ------------------------------------------------------------ prctl -- */

#define L_PR_SET_PDEATHSIG 1
#define L_PR_GET_PDEATHSIG 2
#define L_PR_GET_DUMPABLE  3
#define L_PR_SET_DUMPABLE  4
#define L_PR_SET_NAME      15
#define L_PR_GET_NAME      16
#define L_PR_SET_NO_NEW_PRIVS 38
#define L_PR_GET_NO_NEW_PRIVS 39

/*
 * Thread names (K587): the kernel keeps them (SYS_THREAD's
 * THREAD_SET_NAME, abi/thread.h), so crash reports and the kernel's
 * thread lists show them. Linux's PR_SET_NAME takes at most 15 bytes and
 * cuts a longer name; PR_GET_NAME gives 16 bytes with the '\0'. The
 * pthread_*name_np functions (src/thread/, Kovalen's own) take the
 * kernel's longer names and other threads of the program too.
 */
hidden long __kv_thread_set_name(long tid, const char *name)
{
	return __kv_err(KV3(SYS_THREAD, THREAD_SET_NAME, tid, name));
}

hidden long __kv_thread_get_name(long tid, char *out, unsigned long size)
{
	return __kv_err(KV4(SYS_THREAD, THREAD_GET_NAME, tid, out, size));
}

hidden long __kv_prctl(long op, long a, long b, long c, long d)
{
	(void)b; (void)c; (void)d;
	switch (op) {
	case L_PR_SET_NAME: {
		const char *name = (const char *)a;
		char cut[16];
		int i = 0;
		for (; i < 15 && name[i]; i++)
			cut[i] = name[i];
		cut[i] = 0;
		return __kv_thread_set_name(0, cut);
	}
	case L_PR_GET_NAME: {
		char name[THREAD_NAME_LENGTH_MAX + 1];
		long r = __kv_thread_get_name(0, name, sizeof name);
		if (r < 0)
			return r;
		char *out = (char *)a;
		int i = 0;
		for (; i < 15 && name[i]; i++)
			out[i] = name[i];
		for (; i < 16; i++)
			out[i] = 0;
		return 0;
	}
	case L_PR_GET_DUMPABLE:
		return 0;
	case L_PR_SET_DUMPABLE:
		return a == 0 || a == 1 ? 0 : -KE_INVAL;
	case L_PR_SET_NO_NEW_PRIVS:
		return a == 1 ? 0 : -KE_INVAL;  /* Kovalen has no set-user-id at all */
	case L_PR_GET_NO_NEW_PRIVS:
		return 1;
	case L_PR_GET_PDEATHSIG:
		*(int *)a = 0;
		return 0;
	default:
		return -KE_INVAL;
	}
}

/* -------------------------------------------------------- posix_spawn -- */

/* musl's src/process/fdop.h. */
struct kv_fdop {
	struct kv_fdop *next, *prev;
	int cmd, fd, srcfd, oflag;
	unsigned mode;
	char path[];
};
#define FDOP_CLOSE  1
#define FDOP_DUP2   2
#define FDOP_OPEN   3
#define FDOP_CHDIR  4
#define FDOP_FCHDIR 5
#define L_POSIX_SPAWN_SETPGROUP 2
#define L_POSIX_SPAWN_SETSIGDEF 4
#define L_POSIX_SPAWN_SETSIGMASK 8

/* Join folder and path into out (FILE_PATH_MAX); -ENAMETOOLONG rather
 * than a cut path that would name another file (audit 14). */
static long join(const char *folder, const char *path, char *out)
{
	long n = 0;
	for (; folder[n]; n++) {
		if (n >= FILE_PATH_MAX - 2)
			return -KE_NAMETOOLONG;
		out[n] = folder[n];
	}
	out[n++] = '/';
	for (long i = 0; path[i]; i++) {
		if (n >= FILE_PATH_MAX - 1)
			return -KE_NAMETOOLONG;
		out[n++] = path[i];
	}
	out[n] = 0;
	return 0;
}

/*
 * What the file actions have made so far (audit 14). std: our
 * descriptors the child's 0-2 name (-1: none). extra: files an addopen
 * opened as the child's descriptor 3 or up - never passed on (Kovalen
 * gives a program only 0-2), but a later adddup2 from that number must
 * find them, not our own descriptor of the same number. opened: every
 * descriptor the actions opened here; one nothing names any more is
 * closed when room is needed, and all are closed at the end - none
 * leaks, however many actions there are (it used to keep 16 and leak
 * the rest). closed: the child's descriptors 3 and up an addclose closed
 * (fresh review of audit 14, N2): a later adddup2 from such a number
 * fails with EBADF, as in the child on Linux, instead of finding our own
 * descriptor of that number. A bitmap, so no number of addcloses runs
 * out of room.
 */
#define SPAWN_EXTRA   16
#define SPAWN_OPENED  24
#define SPAWN_CLOSED_WORDS (KV_FD_MAX / (8 * sizeof(unsigned long)))
struct spawn_fds {
	int std[3];
	struct { int child, ours; } extra[SPAWN_EXTRA];
	int extra_count;
	int opened[SPAWN_OPENED];
	int opened_count;
	unsigned long closed[SPAWN_CLOSED_WORDS];
};

static void spawn_mark_closed(struct spawn_fds *s, int fd, int closed)
{
	if (fd < 3 || fd >= KV_FD_MAX)
		return;                         /* (no descriptor that high exists) */
	unsigned long bit = 1ul << (fd % (8 * sizeof(unsigned long)));
	if (closed)
		s->closed[fd / (8 * sizeof(unsigned long))] |= bit;
	else
		s->closed[fd / (8 * sizeof(unsigned long))] &= ~bit;
}

static int spawn_is_closed(const struct spawn_fds *s, int fd)
{
	return fd >= 3 && fd < KV_FD_MAX &&
	       (s->closed[fd / (8 * sizeof(unsigned long))] >> (fd % (8 * sizeof(unsigned long)))) & 1;
}

static int spawn_named(const struct spawn_fds *s, int fd)
{
	for (int i = 0; i < 3; i++)
		if (s->std[i] == fd)
			return 1;
	for (int i = 0; i < s->extra_count; i++)
		if (s->extra[i].ours == fd)
			return 1;
	return 0;
}

/* Keep `fd` (opened here) to close at the end; -ENOMEM (fd closed) only
 * if more than SPAWN_OPENED are named at once - which 3 + SPAWN_EXTRA
 * can't reach. */
static long spawn_keep(struct spawn_fds *s, int fd)
{
	if (s->opened_count == SPAWN_OPENED) {
		int kept = 0;
		for (int i = 0; i < s->opened_count; i++) {
			if (spawn_named(s, s->opened[i]) || s->opened[i] == fd)
				s->opened[kept++] = s->opened[i];
			else
				__kv_close(s->opened[i]);
		}
		s->opened_count = kept;
	}
	if (s->opened_count == SPAWN_OPENED) {
		__kv_close(fd);
		return -KE_NOMEM;
	}
	s->opened[s->opened_count++] = fd;
	return 0;
}

/* Our descriptor behind the child's `fd` as the actions left it. */
static int spawn_source(const struct spawn_fds *s, int fd)
{
	if (fd >= 0 && fd < 3)
		return s->std[fd];
	for (int i = 0; i < s->extra_count; i++)
		if (s->extra[i].child == fd)
			return s->extra[i].ours;
	return spawn_is_closed(s, fd) ? -1 : fd;
}

/* The child's `fd` names `ours` (-1: closed). */
static long spawn_set(struct spawn_fds *s, int fd, int ours)
{
	if (fd < 0)
		return -KE_BADF;
	if (fd < 3) {
		s->std[fd] = ours;
		return 0;
	}
	spawn_mark_closed(s, fd, ours < 0);
	for (int i = 0; i < s->extra_count; i++) {
		if (s->extra[i].child == fd) {
			if (ours < 0)
				s->extra[i] = s->extra[--s->extra_count];
			else
				s->extra[i].ours = ours;
			return 0;
		}
	}
	if (ours < 0)
		return 0;
	/* Remembered: a descriptor the actions opened, and one of ours
	 * dup'ed to 3 or up under another number (the child's `fd` then
	 * names `ours`, not our own `fd`; fresh review of audit 14, N3). */
	if (s->extra_count == SPAWN_EXTRA)
		return -KE_NOMEM;
	s->extra[s->extra_count].child = fd;
	s->extra[s->extra_count++].ours = ours;
	return 0;
}

/* posix_spawn (process/posix_spawn.c): the file actions, oldest first
 * from `first` (along ->prev), as the child's descriptors 0-2 and
 * working folder; then the spawn. The pid, or -errno. */
hidden long __kv_posix_spawn(const char *path, const struct kv_fdop *first, int flags, int pgrp,
                             const unsigned long *sigdef, const unsigned long *sigmask,
                             char *const argv[], char *const envp[])
{
	/* The child's signals (K1242), as POSIX has them after the fork and
	 * exec musl's own posix_spawn does: the caller's mask, or the
	 * attribute's with POSIX_SPAWN_SETSIGMASK; the signals the caller
	 * ignores stay ignored, but those POSIX_SPAWN_SETSIGDEF names go back
	 * to their default (a caught one is at its default anyway). Signals
	 * 1-64 are the first word of musl's sigset_t (bit n - 1). */
	struct kv_spawn_signals signals;
	__kv_spawn_signals_now(&signals);
	if (flags & L_POSIX_SPAWN_SETSIGMASK)
		signals.blocked = (unsigned long long)sigmask[0] &
		                  ~(KV_INTERNAL_SIGNALS | SIGNAL_BIT(SIGKILL));
	if (flags & L_POSIX_SPAWN_SETSIGDEF)
		signals.ignored &= ~(unsigned long long)sigdef[0];
	struct spawn_fds s;
	s.std[0] = 0;
	s.std[1] = 1;
	s.std[2] = 2;
	s.extra_count = 0;
	s.opened_count = 0;
	__builtin_memset(s.closed, 0, sizeof s.closed);
	char cwd[FILE_PATH_MAX], scratch[FILE_PATH_MAX];
	int have_cwd = 0;
	long r = 0;
	for (const struct kv_fdop *op = first; op && r >= 0; op = op->prev) {
		switch (op->cmd) {
		case FDOP_CLOSE:
			r = spawn_set(&s, op->fd, -1);
			break;
		case FDOP_DUP2: {
			int src = spawn_source(&s, op->srcfd);
			if (src < 0 || !__kv_fd_get(src))
				r = -KE_BADF;
			else
				r = spawn_set(&s, op->fd, src);
			break;
		}
		case FDOP_OPEN: {
			const char *p = op->path;
			if (have_cwd && p[0] != '/') {
				r = join(cwd, p, scratch);
				if (r < 0)
					break;
				p = scratch;
			}
			long fd = __kv_openat(-100, p, op->oflag, op->mode);
			if (fd < 0) {
				r = fd;
				break;
			}
			r = spawn_keep(&s, (int)fd);
			if (r == 0)
				r = spawn_set(&s, op->fd, (int)fd);
			break;
		}
		case FDOP_CHDIR:
			if (have_cwd && op->path[0] != '/') {
				r = join(cwd, op->path, scratch);
				if (r == 0)
					r = __kv_resolve(-100, scratch, cwd);
			} else {
				r = __kv_resolve(-100, op->path, cwd);
			}
			have_cwd = 1;
			break;
		case FDOP_FCHDIR: {
			unsigned long long e = __kv_fd_get(op->fd);
			if (e == 0) {
				r = -KE_BADF;
			} else if (KV_FD_KIND(e) != KV_FD_DIR) {
				r = -KE_NOTDIR;
			} else {
				const char *d = __kv_handle_path(KV_FD_HANDLE(e));
				long n = 0;
				for (; d[n] && n < FILE_PATH_MAX - 1; n++)
					cwd[n] = d[n];
				cwd[n] = 0;
				have_cwd = 1;
			}
			break;
		}
		default:
			r = -KE_INVAL;
		}
	}
	if (r >= 0)
		r = __kv_spawn(path, argv, envp, s.std, have_cwd ? cwd : 0,
		               (flags & L_POSIX_SPAWN_SETPGROUP) && pgrp == 0, &signals);
	for (int i = 0; i < s.opened_count; i++)
		__kv_close(s.opened[i]);
	return r;
}

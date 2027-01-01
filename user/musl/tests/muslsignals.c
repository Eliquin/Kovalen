/*
 * muslsignals.c - signals on Kovalen's musl (docs/MUSL.md, Phase 2):
 * sigaction with SA_SIGINFO (the siginfo_t and ucontext_t the layer's
 * trampoline builds from Kovalen's frame), raise and kill, the mask,
 * sigpending, sigsuspend, sigwait/sigtimedwait, the alternate stack,
 * SA_RESETHAND, SA_RESTART against EINTR, a handler changing the
 * interrupted registers, alarm, setitimer and POSIX timers (SIGEV_SIGNAL
 * and SIGEV_THREAD), and (K238) sigqueue's value, sigtimedwait and
 * sigwaitinfo on the kernel's SIGNAL_WAIT (how soon they wake),
 * kill(0) and kill(-1), (K239) ppoll's, pselect's and epoll_pwait's
 * mask set atomically with the wait, and (K241) timer overruns with
 * SI_TIMER and the sigevent's value. Exits 0 only if everything holds.
 *
 * Other modes, for itself and the kernel tests (src/proc/musl_test.c):
 * "target PID" (a child waiting for SIGUSR1 from PID), "exit7",
 * "killall" and "waitlong" (below); "dflrace", "execwrap" and "execchild"
 * for the audit 14 checks (an action changed while a signal is on its
 * way; execve's stand-in forwarding signals and closing close-on-exec
 * descriptors); "spawnstate N" and "execsig" for posix_spawn's and
 * execve's signal inheritance (K1242).
 */
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/auxv.h>
#include <unistd.h>
#include <spawn.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <sys/epoll.h>
#include <sys/file.h>
#include <sys/select.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

static int failures;

#define CHECK(condition)                                                      \
	do {                                                                  \
		if (!(condition)) {                                           \
			fprintf(stderr, "muslsignals: FAILED %s (line %d, errno %d)\n", \
			        #condition, __LINE__, errno);                 \
			failures++;                                           \
		}                                                             \
	} while (0)

static volatile sig_atomic_t got, got_code, got_pid;
static volatile int got_signal;
static volatile uintptr_t handler_stack;
static volatile int context_ok;

static void on_info(int sig, siginfo_t *si, void *ctx)
{
	ucontext_t *uc = ctx;
	got_signal = sig;
	got_code = si->si_code;
	got_pid = si->si_pid;
	handler_stack = (uintptr_t)&sig;
	/* The interrupted context: a plausible stack and instruction
	 * pointer, and the FPU image. */
	context_ok = uc != NULL && uc->uc_mcontext.gregs[REG_RSP] != 0 &&
	             uc->uc_mcontext.gregs[REG_RIP] != 0 && uc->uc_mcontext.fpregs != NULL;
	got++;
}

static void check_sigaction(void)
{
	struct sigaction sa, old;
	memset(&sa, 0, sizeof sa);
	sa.sa_sigaction = on_info;
	sa.sa_flags = SA_SIGINFO;
	sigemptyset(&sa.sa_mask);
	CHECK(sigaction(SIGUSR1, &sa, NULL) == 0);
	CHECK(sigaction(SIGUSR1, NULL, &old) == 0);
	CHECK(old.sa_sigaction == on_info && (old.sa_flags & SA_SIGINFO));

	got = 0;
	CHECK(raise(SIGUSR1) == 0);
	CHECK(got == 1 && got_signal == SIGUSR1);
	CHECK(context_ok);

	got = 0;
	CHECK(kill(getpid(), SIGUSR1) == 0);
	CHECK(got == 1 && got_code == SI_USER && got_pid == getpid());

	CHECK(sigaction(SIGKILL, &sa, NULL) == -1 && errno == EINVAL);
	CHECK(sigaction(SIGUSR1, &(struct sigaction){ .sa_handler = SIG_IGN }, NULL) == 0);
	got = 0;
	raise(SIGUSR1);
	CHECK(got == 0);
}

static void check_mask_pending_suspend(void)
{
	struct sigaction sa = { .sa_sigaction = on_info, .sa_flags = SA_SIGINFO };
	sigaction(SIGUSR2, &sa, NULL);
	sigset_t block, old, pending;
	sigemptyset(&block);
	sigaddset(&block, SIGUSR2);
	CHECK(sigprocmask(SIG_BLOCK, &block, &old) == 0);
	got = 0;
	raise(SIGUSR2);
	CHECK(got == 0);
	CHECK(sigpending(&pending) == 0 && sigismember(&pending, SIGUSR2));
	/* sigsuspend: unblocked for the wait, the handler runs, -EINTR. */
	sigset_t during = old;
	sigdelset(&during, SIGUSR2);
	CHECK(sigsuspend(&during) == -1 && errno == EINTR);
	CHECK(got == 1);
	CHECK(sigpending(&pending) == 0 && !sigismember(&pending, SIGUSR2));

	/* sigwait takes a pending blocked signal without its handler. */
	got = 0;
	raise(SIGUSR2);
	int sig = 0;
	CHECK(sigwait(&block, &sig) == 0 && sig == SIGUSR2);
	CHECK(got == 0);

	/* sigtimedwait: a timeout, then one sent from another thread's
	 * point of view (here: ourselves, before the wait). */
	struct timespec ts = { 0, 20 * 1000000 };
	errno = 0;
	CHECK(sigtimedwait(&block, NULL, &ts) == -1 && errno == EAGAIN);
	siginfo_t si;
	kill(getpid(), SIGUSR2);
	CHECK(sigtimedwait(&block, &si, &ts) == SIGUSR2 && si.si_signo == SIGUSR2 &&
	      si.si_pid == getpid());
	CHECK(sigprocmask(SIG_SETMASK, &old, NULL) == 0);
	signal(SIGUSR2, SIG_DFL);
}

static void check_altstack_and_resethand(void)
{
	static char alt[SIGSTKSZ * 2];
	stack_t ss = { .ss_sp = alt, .ss_size = sizeof alt, .ss_flags = 0 }, old;
	CHECK(sigaltstack(&ss, &old) == 0);
	struct sigaction sa = { .sa_sigaction = on_info, .sa_flags = SA_SIGINFO | SA_ONSTACK | SA_RESETHAND };
	CHECK(sigaction(SIGUSR1, &sa, NULL) == 0);
	got = 0;
	raise(SIGUSR1);
	CHECK(got == 1);
	CHECK(handler_stack >= (uintptr_t)alt && handler_stack < (uintptr_t)alt + sizeof alt);
	struct sigaction now;
	CHECK(sigaction(SIGUSR1, NULL, &now) == 0 && now.sa_handler == SIG_DFL);
	ss.ss_flags = SS_DISABLE;
	CHECK(sigaltstack(&ss, NULL) == 0);
	CHECK(sigaltstack(NULL, &old) == 0 && (old.ss_flags & SS_DISABLE));
}

/* K1244: the alternate stack's minimum is what a handler needs - the
 * kernel's frame (AT_MINSIGSTKSZ), the layer's trampoline and room for
 * the handler - and is said by MINSIGSTKSZ and sysconf. Smaller is
 * refused, by musl's own check and by the layer's (reached straight
 * through syscall()). A handler on a stack of exactly the minimum runs
 * inside it with room left, and nothing below the stack is written: the
 * depth it reached is measured and printed. */
static volatile uintptr_t deep_sp;

static void on_deep(int sig, siginfo_t *si, void *ctx)
{
	(void)si;
	(void)ctx;
	volatile char local[64];
	local[0] = (char)sig;
	deep_sp = (uintptr_t)local;
}

static void check_altstack_minimum(void)
{
	long frame = (long)getauxval(AT_MINSIGSTKSZ);
	CHECK(frame >= 200 + 512 + 64 && frame <= 200 + 2688 + 64);
	long min = sysconf(_SC_MINSIGSTKSZ);
	CHECK(MINSIGSTKSZ == 6144 && SIGSTKSZ == 16384);
	CHECK(min >= MINSIGSTKSZ && min >= frame + 1536 + 1024 && min % 64 == 0);
	CHECK(sysconf(_SC_SIGSTKSZ) == min + SIGSTKSZ - MINSIGSTKSZ);

	static char buf[4096 + 16384] __attribute__((aligned(64)));
	char *base = buf + 4096;                /* 4096 bytes below: a guard */
	stack_t ss = { .ss_sp = base, .ss_size = MINSIGSTKSZ - 1, .ss_flags = 0 };
	errno = 0;
	CHECK(sigaltstack(&ss, NULL) == -1 && errno == ENOMEM);
	ss.ss_size = (size_t)min - 1;
	errno = 0;
	CHECK(syscall(SYS_sigaltstack, &ss, NULL) == -1 && errno == ENOMEM);
	stack_t now;
	CHECK(sigaltstack(NULL, &now) == 0 && (now.ss_flags & SS_DISABLE));

	memset(buf, 0xa5, sizeof buf);
	ss.ss_size = (size_t)min;
	CHECK(sigaltstack(&ss, NULL) == 0);
	struct sigaction sa = { .sa_sigaction = on_deep, .sa_flags = SA_SIGINFO | SA_ONSTACK };
	CHECK(sigaction(SIGUSR1, &sa, NULL) == 0);
	deep_sp = 0;
	raise(SIGUSR1);
	uintptr_t top = (uintptr_t)base + (uintptr_t)min;
	CHECK(deep_sp > (uintptr_t)base && deep_sp < top);
	long depth = (long)(top - deep_sp);
	printf("muslsignals: measured: K1244: kernel frame %ld bytes, handler at %ld below the top, "
	       "minimum %ld\n", frame, depth, min);
	CHECK(depth <= frame + 1536);           /* the trampoline within its allowance */
	CHECK(depth + 1024 <= min);             /* the handler's room left */
	int below = 0;
	for (int i = 0; i < 4096; i++)
		below += buf[i] != (char)0xa5;
	CHECK(below == 0);
	signal(SIGUSR1, SIG_DFL);
	ss.ss_flags = SS_DISABLE;
	CHECK(sigaltstack(&ss, NULL) == 0);
}

/* A handler that skips the faulting instruction: ud2 is 2 bytes. */
static void skip_ud2(int sig, siginfo_t *si, void *ctx)
{
	(void)si;
	ucontext_t *uc = ctx;
	got_signal = sig;
	uc->uc_mcontext.gregs[REG_RIP] += 2;
	uc->uc_mcontext.gregs[REG_RAX] = 1234;
}

static void check_context_change(void)
{
	struct sigaction sa = { .sa_sigaction = skip_ud2, .sa_flags = SA_SIGINFO };
	CHECK(sigaction(SIGILL, &sa, NULL) == 0);
	long rax = 0;
	got_signal = 0;
	__asm__ volatile ("xor %%eax,%%eax\n\tud2\n\tmov %%rax,%0" : "=r"(rax) : : "rax");
	CHECK(got_signal == SIGILL);
	CHECK(rax == 1234);
	signal(SIGILL, SIG_DFL);
}

/* K1243: si_code tells a fault on an address nothing maps (SEGV_MAPERR)
 * from one a mapping refuses (SEGV_ACCERR): a write to a read-only page,
 * a read of a PROT_NONE one - what a garbage collector's write barrier
 * by protection relies on. The handler skips the 3-byte access. */
static volatile int segv_code;
static void *volatile segv_addr;

static void skip_access(int sig, siginfo_t *si, void *ctx)
{
	ucontext_t *uc = ctx;
	got_signal = sig;
	segv_code = si->si_code;
	segv_addr = si->si_addr;
	uc->uc_mcontext.gregs[REG_RIP] += 3;
}

static void check_fault_codes(void)
{
	struct sigaction sa = { .sa_sigaction = skip_access, .sa_flags = SA_SIGINFO };
	CHECK(sigaction(SIGSEGV, &sa, NULL) == 0);
	char *p = mmap(NULL, 2 * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	CHECK(p != MAP_FAILED);
	if (p == MAP_FAILED)
		return;
	p[0] = 1;
	CHECK(mprotect(p, 4096, PROT_READ) == 0);
	CHECK(mprotect(p + 4096, 4096, PROT_NONE) == 0);
	/* mov %rax, (%rdx): 48 89 02 */
	got_signal = 0;
	__asm__ volatile (".byte 0x48, 0x89, 0x02" : : "a"(7L), "d"(p) : "memory");
	CHECK(got_signal == SIGSEGV && segv_code == SEGV_ACCERR && segv_addr == p);
	/* mov (%rdx), %rax: 48 8b 02 */
	long v = 0;
	got_signal = 0;
	__asm__ volatile (".byte 0x48, 0x8b, 0x02" : "+a"(v) : "d"(p + 4096) : "memory");
	CHECK(got_signal == SIGSEGV && segv_code == SEGV_ACCERR && segv_addr == p + 4096);
	CHECK(munmap(p, 2 * 4096) == 0);
	/* Nothing mapped there now: SEGV_MAPERR. */
	got_signal = 0;
	__asm__ volatile (".byte 0x48, 0x8b, 0x02" : "+a"(v) : "d"(p) : "memory");
	CHECK(got_signal == SIGSEGV && segv_code == SEGV_MAPERR && segv_addr == p);
	signal(SIGSEGV, SIG_DFL);
}

/* ------------------------------------------- EINTR and SA_RESTART -- */

static void on_alarm(int sig)
{
	(void)sig;
	got++;
}

static int restart_pipe[2];

static void *late_writer(void *arg)
{
	(void)arg;
	usleep(100000);
	write(restart_pipe[1], "x", 1);
	return NULL;
}

static void check_eintr_and_restart(void)
{
	CHECK(pipe(restart_pipe) == 0);
	char c;
	/* Without SA_RESTART: the read is interrupted. */
	struct sigaction sa = { .sa_handler = on_alarm };
	sigaction(SIGALRM, &sa, NULL);
	got = 0;
	struct itimerval it = { { 0, 0 }, { 0, 30000 } };
	CHECK(setitimer(ITIMER_REAL, &it, NULL) == 0);
	errno = 0;
	CHECK(read(restart_pipe[0], &c, 1) == -1 && errno == EINTR);
	CHECK(got == 1);

	/* With SA_RESTART: a periodic alarm interrupts the read several
	 * times; each time it goes on, until a thread (which blocks
	 * SIGALRM, so the alarms come here) writes a byte. */
	sa.sa_flags = SA_RESTART;
	sigaction(SIGALRM, &sa, NULL);
	sigset_t alrm, old;
	sigemptyset(&alrm);
	sigaddset(&alrm, SIGALRM);
	pthread_sigmask(SIG_BLOCK, &alrm, &old);
	pthread_t writer;
	CHECK(pthread_create(&writer, NULL, late_writer, NULL) == 0);
	pthread_sigmask(SIG_SETMASK, &old, NULL);
	got = 0;
	it.it_value.tv_usec = 20000;
	it.it_interval.tv_usec = 20000;
	CHECK(setitimer(ITIMER_REAL, &it, NULL) == 0);
	struct itimerval left;
	CHECK(getitimer(ITIMER_REAL, &left) == 0 && left.it_interval.tv_usec == 20000);
	CHECK(read(restart_pipe[0], &c, 1) == 1 && c == 'x');
	CHECK(got >= 2);
	it = (struct itimerval){ { 0, 0 }, { 0, 0 } };
	CHECK(setitimer(ITIMER_REAL, &it, NULL) == 0);
	CHECK(pthread_join(writer, NULL) == 0);
	close(restart_pipe[0]);
	close(restart_pipe[1]);
	signal(SIGALRM, SIG_DFL);
}

/* ------------------------------------------- ppoll's mask (K239) -- */

/* The self-pipe race ppoll exists to close: SIGUSR1 blocked, sent, then
 * ppoll with a mask that unblocks it must end at once with EINTR (the
 * handler run), never sleep through it; afterwards the old mask is back.
 * The same for pselect and epoll_pwait. */
/*
 * Review of K239: a program-wide signal wakes a thread in ppoll, and
 * another thread (which doesn't block it) takes it first. The waiter gets
 * -EINTR with nothing to deliver; its own mask must still be back as it
 * was, not the wait's. Many rounds, to hit both orders.
 */
static volatile int race_taken, race_stop;
static void on_race(int sig)
{
	(void)sig;
	race_taken++;
}
static void *race_taker(void *arg)
{
	(void)arg;
	sigset_t none;
	sigemptyset(&none);
	pthread_sigmask(SIG_SETMASK, &none, NULL);
	while (!race_stop)
		sched_yield();
	return NULL;
}
static void check_ppoll_mask_when_another_thread_takes_it(void)
{
	struct sigaction sa = { .sa_handler = on_race };
	sigaction(SIGUSR2, &sa, NULL);
	sigset_t usr2, before, empty, now;
	sigemptyset(&usr2);
	sigaddset(&usr2, SIGUSR2);
	sigemptyset(&empty);
	CHECK(pthread_sigmask(SIG_BLOCK, &usr2, &before) == 0);
	race_stop = 0;
	pthread_t taker;
	CHECK(pthread_create(&taker, NULL, race_taker, NULL) == 0);
	int ends[2];
	CHECK(pipe(ends) == 0);
	struct timespec short_wait = { 0, 20 * 1000000 };
	int wrong = 0;
	for (int round = 0; round < 200; round++) {
		CHECK(kill(getpid(), SIGUSR2) == 0);
		struct pollfd p = { ends[0], POLLIN, 0 };
		(void)ppoll(&p, 1, &short_wait, &empty);
		CHECK(pthread_sigmask(SIG_BLOCK, NULL, &now) == 0);
		if (!sigismember(&now, SIGUSR2))
			wrong++;
	}
	CHECK(wrong == 0);
	race_stop = 1;
	pthread_join(taker, NULL);
	close(ends[0]);
	close(ends[1]);
	CHECK(pthread_sigmask(SIG_SETMASK, &before, NULL) == 0);
	signal(SIGUSR2, SIG_DFL);
}

static void check_ppoll_mask(void)
{
	struct sigaction sa = { .sa_handler = on_alarm };
	sigaction(SIGUSR1, &sa, NULL);
	sigset_t usr1, before, empty, after;
	sigemptyset(&usr1);
	sigaddset(&usr1, SIGUSR1);
	sigemptyset(&empty);
	CHECK(sigprocmask(SIG_BLOCK, &usr1, &before) == 0);
	int ends[2];
	CHECK(pipe(ends) == 0);
	struct timespec five = { 5, 0 };
	for (int round = 0; round < 3; round++) {
		got = 0;
		CHECK(raise(SIGUSR1) == 0);
		CHECK(got == 0);                /* blocked: pending */
		struct timespec start, end;
		clock_gettime(CLOCK_MONOTONIC, &start);
		errno = 0;
		int r;
		if (round == 0) {
			struct pollfd p = { ends[0], POLLIN, 0 };
			r = ppoll(&p, 1, &five, &empty);
		} else if (round == 1) {
			fd_set in;
			FD_ZERO(&in);
			FD_SET(ends[0], &in);
			r = pselect(ends[0] + 1, &in, NULL, NULL, &five, &empty);
		} else {
			int ep = epoll_create1(0);
			struct epoll_event ev = { .events = EPOLLIN };
			CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, ends[0], &ev) == 0);
			r = epoll_pwait(ep, &ev, 1, 5000, &empty);
			close(ep);
		}
		clock_gettime(CLOCK_MONOTONIC, &end);
		long ms = (end.tv_sec - start.tv_sec) * 1000 + (end.tv_nsec - start.tv_nsec) / 1000000;
		CHECK(r == -1 && errno == EINTR);
		CHECK(got == 1);
		CHECK(ms < 2000);
		CHECK(sigprocmask(SIG_BLOCK, NULL, &after) == 0 && sigismember(&after, SIGUSR1));
	}
	/* Ready with nothing pending: the mask is back, nothing delivered. */
	CHECK(write(ends[1], "x", 1) == 1);
	struct pollfd p = { ends[0], POLLIN, 0 };
	got = 0;
	CHECK(ppoll(&p, 1, &five, &empty) == 1 && (p.revents & POLLIN));
	CHECK(got == 0);
	CHECK(sigprocmask(SIG_BLOCK, NULL, &after) == 0 && sigismember(&after, SIGUSR1));
	/* poll with nothing to watch sleeps its timeout. */
	struct timespec start, end;
	clock_gettime(CLOCK_MONOTONIC, &start);
	CHECK(poll(NULL, 0, 50) == 0);
	clock_gettime(CLOCK_MONOTONIC, &end);
	long ms = (end.tv_sec - start.tv_sec) * 1000 + (end.tv_nsec - start.tv_nsec) / 1000000;
	CHECK(ms >= 49);
	close(ends[0]);
	close(ends[1]);
	CHECK(sigprocmask(SIG_SETMASK, &before, NULL) == 0);
	signal(SIGUSR1, SIG_DFL);
}

/* ------------------------------------------------- alarm and timers -- */

static void check_alarm(void)
{
	struct sigaction sa = { .sa_handler = on_alarm };
	sigaction(SIGALRM, &sa, NULL);
	got = 0;
	CHECK(alarm(1) == 0);
	CHECK(alarm(5) == 1);           /* the first one's second, rounded */
	CHECK(alarm(0) >= 4);
	struct timespec ts = { 0, 50 * 1000000 };
	nanosleep(&ts, NULL);
	CHECK(got == 0);                /* cancelled */
	signal(SIGALRM, SIG_DFL);
}

static void check_posix_timers(void)
{
	struct sigaction sa = { .sa_sigaction = on_info, .sa_flags = SA_SIGINFO };
	sigaction(SIGRTMIN + 2, &sa, NULL);
	struct sigevent sev = { .sigev_notify = SIGEV_SIGNAL, .sigev_signo = SIGRTMIN + 2 };
	timer_t t;
	CHECK(timer_create(CLOCK_MONOTONIC, &sev, &t) == 0);
	struct itimerspec its = { { 0, 10 * 1000000 }, { 0, 10 * 1000000 } };
	got = 0;
	CHECK(timer_settime(t, 0, &its, NULL) == 0);
	for (int i = 0; i < 200 && got < 3; i++)
		usleep(5000);
	CHECK(got >= 3);
	struct itimerspec cur;
	CHECK(timer_gettime(t, &cur) == 0 && cur.it_interval.tv_nsec == 10 * 1000000);
	CHECK(timer_delete(t) == 0);
	signal(SIGRTMIN + 2, SIG_DFL);
}

static volatile int thread_notified;
static void notified(union sigval v)
{
	thread_notified += v.sival_int;
}

static void check_timer_thread(void)
{
	struct sigevent sev = {
		.sigev_notify = SIGEV_THREAD,
		.sigev_notify_function = notified,
		.sigev_value.sival_int = 5,
	};
	timer_t t;
	CHECK(timer_create(CLOCK_REALTIME, &sev, &t) == 0);
	struct itimerspec its = { { 0, 0 }, { 0, 20 * 1000000 } };
	CHECK(timer_settime(t, 0, &its, NULL) == 0);
	for (int i = 0; i < 400 && thread_notified == 0; i++)
		usleep(5000);
	CHECK(thread_notified == 5);
	CHECK(timer_delete(t) == 0);
}

/*
 * Overruns (K241): a timer whose signal is blocked sends it once; the
 * expirations meanwhile are counted, handed over with it (si_overrun,
 * then timer_getoverrun), with SI_TIMER, the timer's id and the
 * sigevent's value - taken by sigtimedwait and by a handler. A timer
 * whose pending signal was thrown away (made ignored) keeps sending.
 */
static volatile int ov_code, ov_overrun;
static void *volatile ov_value;

static void on_overrun(int sig, siginfo_t *si, void *ctx)
{
	(void)sig;
	(void)ctx;
	ov_code = si->si_code;
	ov_overrun = si->si_overrun;
	ov_value = si->si_value.sival_ptr;
	got++;
}

static void check_timer_overruns(void)
{
	int sig = SIGRTMIN + 3;
	sigset_t set;
	sigemptyset(&set);
	sigaddset(&set, sig);
	CHECK(sigprocmask(SIG_BLOCK, &set, NULL) == 0);
	struct sigevent sev = { .sigev_notify = SIGEV_SIGNAL, .sigev_signo = sig,
	                        .sigev_value.sival_ptr = (void *)0x1234 };
	timer_t t;
	CHECK(timer_create(CLOCK_MONOTONIC, &sev, &t) == 0);
	CHECK(timer_getoverrun(t) == 0);
	struct itimerspec its = { { 0, 2 * 1000000 }, { 0, 2 * 1000000 } };
	struct itimerspec off = { { 0, 0 }, { 0, 0 } };
	struct timespec zero = { 0, 0 };

	/* Blocked for ~100 ms: ~50 expirations, one signal. */
	CHECK(timer_settime(t, 0, &its, NULL) == 0);
	usleep(100 * 1000);
	CHECK(timer_settime(t, 0, &off, NULL) == 0);
	siginfo_t si;
	CHECK(sigtimedwait(&set, &si, &zero) == sig);
	CHECK(si.si_code == SI_TIMER);
	CHECK(si.si_value.sival_ptr == (void *)0x1234);
	CHECK(si.si_timerid == (int)(intptr_t)t);
	CHECK(si.si_overrun >= 10 && si.si_overrun <= 1000);
	CHECK(timer_getoverrun(t) == si.si_overrun);
	CHECK(sigtimedwait(&set, &si, &zero) == -1 && errno == EAGAIN);   /* only one */

	/* The same through a handler, when the mask lets it in. */
	struct sigaction sa = { .sa_sigaction = on_overrun, .sa_flags = SA_SIGINFO };
	CHECK(sigaction(sig, &sa, NULL) == 0);
	got = 0;
	CHECK(timer_settime(t, 0, &its, NULL) == 0);
	usleep(60 * 1000);
	CHECK(got == 0);
	CHECK(sigprocmask(SIG_UNBLOCK, &set, NULL) == 0);
	CHECK(got >= 1);
	CHECK(ov_code == SI_TIMER && ov_value == (void *)0x1234);
	CHECK(ov_overrun >= 5);
	/* Unblocked, it goes on firing (taken each time: few overruns). */
	int before = got;
	for (int i = 0; i < 100 && got < before + 5; i++)
		usleep(5000);
	CHECK(got >= before + 5);

	/* Its pending signal thrown away (made ignored while blocked): the
	 * timer still sends the next one. */
	CHECK(sigprocmask(SIG_BLOCK, &set, NULL) == 0);
	usleep(20 * 1000);
	signal(sig, SIG_IGN);
	CHECK(sigaction(sig, &sa, NULL) == 0);
	got = 0;
	CHECK(sigprocmask(SIG_UNBLOCK, &set, NULL) == 0);
	for (int i = 0; i < 100 && got == 0; i++)
		usleep(5000);
	CHECK(got >= 1);
	CHECK(timer_settime(t, 0, &off, NULL) == 0);

	/* No sigevent: the value is the timer's id (as Linux). */
	timer_t plain;
	sigaddset(&set, SIGALRM);
	CHECK(sigprocmask(SIG_BLOCK, &set, NULL) == 0);
	CHECK(timer_create(CLOCK_MONOTONIC, NULL, &plain) == 0);
	struct itimerspec once = { { 0, 0 }, { 0, 1000000 } };
	CHECK(timer_settime(plain, 0, &once, NULL) == 0);
	struct timespec second = { 1, 0 };
	sigset_t alrm;
	sigemptyset(&alrm);
	sigaddset(&alrm, SIGALRM);
	CHECK(sigtimedwait(&alrm, &si, &second) == SIGALRM);
	CHECK(si.si_code == SI_TIMER && si.si_value.sival_int == (int)(intptr_t)plain);
	CHECK(timer_getoverrun(plain) == 0);
	CHECK(timer_delete(plain) == 0);
	CHECK(timer_delete(t) == 0);
	CHECK(timer_getoverrun(t) == -1 && errno == EINVAL);
	CHECK(sigprocmask(SIG_UNBLOCK, &set, NULL) == 0);
	signal(sig, SIG_DFL);
}

/* -------------------------------------- other copies of this program -- */

extern char **environ;
static const char *self_path;

/* This program again, as `mode` (with our pid as its next argument), its
 * standard output a pipe whose read end goes to *from (if from is not
 * NULL). Its pid, or -1. */
static pid_t spawn_self_reading(const char *mode, int *from)
{
	char me[16];
	snprintf(me, sizeof me, "%d", (int)getpid());
	char *argv[] = { (char *)self_path, (char *)mode, me, 0 };
	posix_spawn_file_actions_t fa;
	posix_spawn_file_actions_init(&fa);
	int p[2] = { -1, -1 };
	if (from) {
		if (pipe(p) != 0)
			return -1;
		posix_spawn_file_actions_adddup2(&fa, p[1], 1);
	}
	pid_t pid = -1;
	if (posix_spawn(&pid, self_path, &fa, NULL, argv, environ) != 0)
		pid = -1;
	posix_spawn_file_actions_destroy(&fa);
	if (from) {
		close(p[1]);
		*from = p[0];
	}
	return pid;
}

static pid_t spawn_self(const char *mode)
{
	return spawn_self_reading(mode, NULL);
}

/* ------------------------------------------- sigqueue's value (K238) -- */

static volatile int q_got, q_code, q_value, q_pid;
static volatile unsigned q_uid;

static void on_queued(int sig, siginfo_t *si, void *ctx)
{
	(void)sig;
	(void)ctx;
	q_code = si->si_code;
	q_value = si->si_value.sival_int;
	q_pid = si->si_pid;
	q_uid = si->si_uid;
	q_got++;
}

/* pthread_sigqueue, which musl does not have: rt_tgsigqueueinfo. */
static int thread_sigqueue(int sig, union sigval value)
{
	siginfo_t si;
	memset(&si, 0, sizeof si);
	si.si_signo = sig;
	si.si_code = SI_QUEUE;
	si.si_value = value;
	return (int)syscall(SYS_rt_tgsigqueueinfo, getpid(), gettid(), sig, &si);
}

/* The next signal of `set`: its number, code and value. */
static int take_one(const sigset_t *set, int *code, union sigval *value)
{
	siginfo_t si;
	memset(&si, 0, sizeof si);
	int sig = sigwaitinfo(set, &si);
	*code = si.si_code;
	*value = si.si_value;
	return sig;
}

static void check_sigqueue(void)
{
	const int s = SIGRTMIN + 3;
	struct sigaction sa = { .sa_sigaction = on_queued, .sa_flags = SA_SIGINFO };
	CHECK(sigaction(s, &sa, NULL) == 0);
	/* Delivered to a handler: SI_QUEUE, the value, who sent it. */
	q_got = 0;
	CHECK(sigqueue(getpid(), s, (union sigval){ .sival_int = 42 }) == 0);
	CHECK(q_got == 1 && q_code == SI_QUEUE && q_value == 42);
	CHECK(q_pid == getpid() && q_uid == getuid());

	/* Blocked: three to the process, each with its own value, in order
	 * (a pointer as well as an int: the whole union sigval). */
	sigset_t set, old;
	sigemptyset(&set);
	sigaddset(&set, s);
	CHECK(sigprocmask(SIG_BLOCK, &set, &old) == 0);
	static int x;
	CHECK(sigqueue(getpid(), s, (union sigval){ .sival_int = 1 }) == 0);
	CHECK(sigqueue(getpid(), s, (union sigval){ .sival_int = 2 }) == 0);
	CHECK(sigqueue(getpid(), s, (union sigval){ .sival_ptr = &x }) == 0);
	int code = 0;
	union sigval v;
	CHECK(take_one(&set, &code, &v) == s && code == SI_QUEUE && v.sival_int == 1);
	CHECK(take_one(&set, &code, &v) == s && code == SI_QUEUE && v.sival_int == 2);
	CHECK(take_one(&set, &code, &v) == s && code == SI_QUEUE && v.sival_ptr == &x);

	/* To this thread: a plain one, then two with values behind it; and
	 * one with a value that is the first pending. */
	CHECK(pthread_kill(pthread_self(), s) == 0);
	CHECK(thread_sigqueue(s, (union sigval){ .sival_int = 7 }) == 0);
	CHECK(thread_sigqueue(s, (union sigval){ .sival_int = 8 }) == 0);
	CHECK(take_one(&set, &code, &v) == s && code == SI_TKILL);
	CHECK(take_one(&set, &code, &v) == s && code == SI_QUEUE && v.sival_int == 7);
	CHECK(take_one(&set, &code, &v) == s && code == SI_QUEUE && v.sival_int == 8);
	CHECK(thread_sigqueue(s, (union sigval){ .sival_int = 9 }) == 0);
	CHECK(take_one(&set, &code, &v) == s && code == SI_QUEUE && v.sival_int == 9);
	sigset_t pending;
	CHECK(sigpending(&pending) == 0 && !sigismember(&pending, s));

	/* Nobody: ESRCH, as on Linux (sigqueue reaches one process). */
	errno = 0;
	CHECK(sigqueue(0, s, (union sigval){ .sival_int = 1 }) == -1 && errno == ESRCH);
	CHECK(sigprocmask(SIG_SETMASK, &old, NULL) == 0);
	signal(s, SIG_DFL);
}

/* -------------------------- sigtimedwait without polling (K238) -- */

static long long now_us(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (long long)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

static volatile long long sent_us;
static int late_signal = SIGUSR2;

/* Sends late_signal to the process 20 ms after it starts. */
static void *late_sender(void *arg)
{
	(void)arg;
	usleep(20000);
	sent_us = now_us();
	sigqueue(getpid(), late_signal, (union sigval){ .sival_int = 5 });
	return NULL;
}

static int compare_ll(const void *a, const void *b)
{
	long long x = *(const long long *)a, y = *(const long long *)b;
	return x < y ? -1 : x > y;
}

/* `rounds` (at most 16) waits for a signal another thread sends, with a
 * timeout or without (sigwaitinfo): the median time from the send to the
 * wait's return, in microseconds. */
static long long wake_latency(const sigset_t *set, int timed, int rounds)
{
	long long took[16];
	for (int i = 0; i < rounds; i++) {
		pthread_t sender;
		took[i] = 1000000;
		if (pthread_create(&sender, NULL, late_sender, NULL) != 0) {
			CHECK(!"pthread_create");
			continue;
		}
		siginfo_t si;
		struct timespec ts = { 5, 0 };
		int sig = timed ? sigtimedwait(set, &si, &ts) : sigwaitinfo(set, &si);
		long long now = now_us();
		CHECK(sig == SIGUSR2 && si.si_code == SI_QUEUE && si.si_value.sival_int == 5);
		pthread_join(sender, NULL);
		took[i] = now - sent_us;
	}
	qsort(took, (size_t)rounds, sizeof took[0], compare_ll);
	return took[rounds / 2];
}

static void check_sigtimedwait(void)
{
	sigset_t set, old;
	sigemptyset(&set);
	sigaddset(&set, SIGUSR2);
	CHECK(sigprocmask(SIG_BLOCK, &set, &old) == 0);

	/* The waits wake when the signal comes, not at the next look: the
	 * layer used to look every 5 ms with a timeout (a median of 2.5 ms
	 * or more); the kernel's SIGNAL_WAIT wakes the waiter at once. The
	 * kernel test musl_sigtimedwait_sleeps_once_until_its_deadline
	 * checks from the inside that the waiter does not run meanwhile. */
	long long timed = wake_latency(&set, 1, 9);
	long long untimed = wake_latency(&set, 0, 9);
	printf("muslsignals: a signal wakes sigtimedwait in %lld us, sigwaitinfo in %lld us "
	       "(medians)\n", timed, untimed);
	CHECK(timed < 2000);
	CHECK(untimed < 2000);

	/* A timeout that runs out: EAGAIN, after the time asked (not long
	 * after either); a zero timeout only looks. */
	struct timespec ts = { 0, 50 * 1000000 };
	long long start = now_us();
	errno = 0;
	CHECK(sigtimedwait(&set, NULL, &ts) == -1 && errno == EAGAIN);
	long long waited = now_us() - start;
	CHECK(waited >= 49000 && waited < 150000);
	ts.tv_nsec = 0;
	errno = 0;
	CHECK(sigtimedwait(&set, NULL, &ts) == -1 && errno == EAGAIN);
	ts.tv_nsec = 1000000000;
	errno = 0;
	CHECK(sigtimedwait(&set, NULL, &ts) == -1 && errno == EINVAL);

	/* Another signal, not in the set, ends the wait with EINTR and its
	 * handler runs (SA_RESTART or not: the call is never restarted).
	 * musl's sigtimedwait itself waits again after an EINTR, so the
	 * call is made raw here. */
	struct sigaction sa = { .sa_handler = on_alarm, .sa_flags = SA_RESTART };
	sigaction(SIGUSR1, &sa, NULL);
	sigset_t usr1;
	sigemptyset(&usr1);
	sigaddset(&usr1, SIGUSR1);
	pthread_sigmask(SIG_BLOCK, &usr1, NULL);    /* the sender won't take it */
	late_signal = SIGUSR1;
	pthread_t sender;
	CHECK(pthread_create(&sender, NULL, late_sender, NULL) == 0);
	pthread_sigmask(SIG_UNBLOCK, &usr1, NULL);
	got = 0;
	ts = (struct timespec){ 5, 0 };
	errno = 0;
	CHECK(syscall(SYS_rt_sigtimedwait, &set, NULL, &ts, 8) == -1 && errno == EINTR);
	CHECK(got == 1);
	pthread_join(sender, NULL);
	late_signal = SIGUSR2;
	signal(SIGUSR1, SIG_DFL);

	/* sigwaitinfo for a blocked SIGCHLD with its default action: a
	 * child's end is kept for it, even when it comes before the wait. */
	sigset_t chld;
	sigemptyset(&chld);
	sigaddset(&chld, SIGCHLD);
	CHECK(sigprocmask(SIG_BLOCK, &chld, NULL) == 0);
	pid_t pid = spawn_self("exit7");
	CHECK(pid > 0);
	usleep(50000);                      /* it has ended, most likely */
	siginfo_t si;
	memset(&si, 0, sizeof si);
	CHECK(sigwaitinfo(&chld, &si) == SIGCHLD && si.si_pid == pid &&
	      si.si_code == CLD_EXITED && si.si_status == 7);
	int status = 0;
	CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 7);
	CHECK(sigprocmask(SIG_SETMASK, &old, NULL) == 0);
}

/* ---------------------------------- kill(0) and kill(-1) (K238) -- */

/* A "target" child: started, and ready (its handler installed). */
static pid_t start_target(void)
{
	int from = -1;
	pid_t pid = spawn_self_reading("target", &from);
	char c = 0;
	if (pid > 0 && (read(from, &c, 1) != 1 || c != 'r'))
		CHECK(!"the target said it was ready");
	if (from >= 0)
		close(from);
	return pid;
}

/* A target's end: 0 if it had SIGUSR1 from us, 2 if nothing came, 4 if
 * something else; 100 + n if signal n ended it. */
static int target_result(pid_t pid)
{
	int status = 0;
	if (waitpid(pid, &status, 0) != pid)
		return -1;
	return WIFEXITED(status) ? WEXITSTATUS(status) : 100 + WTERMSIG(status);
}

/* As a "target": SIGUSR1 from the parent (`parent`) within 10 s. */
static int target_main(const char *parent)
{
	struct sigaction sa = { .sa_sigaction = on_info, .sa_flags = SA_SIGINFO };
	sigaction(SIGUSR1, &sa, NULL);
	got = 0;
	if (write(1, "r", 1) != 1)
		return 3;
	for (int i = 0; i < 1000 && got == 0; i++)
		usleep(10000);
	if (got == 0)
		return 2;
	return got_code == SI_USER && got_pid == atoi(parent) && got_signal == SIGUSR1 ? 0 : 4;
}

static void check_kill_groups(void)
{
	struct sigaction sa = { .sa_sigaction = on_info, .sa_flags = SA_SIGINFO };
	CHECK(sigaction(SIGUSR1, &sa, NULL) == 0);

	/* kill(0): ourselves and the programs we started. */
	pid_t child = start_target();
	CHECK(child > 0);
	got = 0;
	CHECK(kill(0, SIGUSR1) == 0);
	CHECK(got == 1 && got_code == SI_USER && got_pid == getpid());
	CHECK(target_result(child) == 0);
	/* kill(-getpid()) names the same group. */
	child = start_target();
	got = 0;
	CHECK(kill(-getpid(), SIGUSR1) == 0);
	CHECK(got == 1);
	CHECK(target_result(child) == 0);
	/* Another program's group: nobody is in it. */
	errno = 0;
	CHECK(kill(-12345, SIGUSR1) == -1 && errno == ESRCH);

	/* kill(-1): every program we may signal (here, run in the
	 * background: our children only), never ourselves. */
	child = start_target();
	got = 0;
	CHECK(kill(-1, SIGUSR1) == 0);
	usleep(20000);
	CHECK(got == 0);
	CHECK(target_result(child) == 0);
	/* Signal 0 only asks who is there: our child is. */
	child = start_target();
	CHECK(kill(-1, 0) == 0);
	CHECK(kill(0, 0) == 0);
	CHECK(kill(child, SIGUSR1) == 0);
	CHECK(target_result(child) == 0);
	signal(SIGUSR1, SIG_DFL);
}

/*
 * "killall", run by the kernel test (musl_kill_reaches_the_group_and_
 * everyone_it_may) as a user of its own, in the foreground: kill(0,
 * SIGUSR2), then kill(-1, SIGUSR1) with a target child of ours. The test
 * has started two `spin`s: one of this user, which only kill(-1) may
 * reach (it must end with SIGUSR1, not SIGUSR2), and one of another user,
 * which nothing here may reach.
 */
static int killall_main(void)
{
	struct sigaction sa = { .sa_sigaction = on_info, .sa_flags = SA_SIGINFO };
	sigaction(SIGUSR2, &sa, NULL);
	sigaction(SIGUSR1, &sa, NULL);
	got = 0;
	CHECK(kill(0, SIGUSR2) == 0);
	CHECK(got == 1 && got_signal == SIGUSR2);
	pid_t child = start_target();
	got = 0;
	CHECK(kill(-1, SIGUSR1) == 0);
	usleep(20000);
	CHECK(got == 0);
	CHECK(target_result(child) == 0);
	if (failures == 0)
		printf("muslsignals: all checks passed\n");
	return failures == 0 ? 0 : 1;
}

/* "waitlong", run by the kernel test (musl_sigtimedwait_sleeps_once_
 * until_its_deadline): wait for SIGUSR1 with a 10 s timeout; the test
 * looks at the waiting thread meanwhile, then sends it. */
static int waitlong_main(void)
{
	sigset_t set;
	sigemptyset(&set);
	sigaddset(&set, SIGUSR1);
	sigprocmask(SIG_BLOCK, &set, NULL);
	struct timespec ts = { 10, 0 };
	siginfo_t si;
	int sig = sigtimedwait(&set, &si, &ts);
	return sig == SIGUSR1 && si.si_code == SI_KERNEL ? 0 : 1;
}

/* ------------------------------------------------- audit 14: actions -- */

static volatile sig_atomic_t toggle_hits;
static atomic_int toggle_stop;

static void on_toggle(int sig)
{
	(void)sig;
	toggle_hits++;
}

static void *raiser(void *arg)
{
	(void)arg;
	while (!atomic_load(&toggle_stop))
		raise(SIGUSR2);
	return NULL;
}

static long now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

/* One thread raises SIGUSR2 without pause while another switches its
 * action between a handler and SIG_IGN. A delivery the kernel sent to
 * the layer's trampoline (a handler was installed) that finds SIG_IGN in
 * the layer's table by the time it reads it must be dropped: before
 * audit 14 the trampoline called address 1 and the program died of
 * SIGSEGV (on several processors within a fraction of a second). */
static void check_action_change_during_delivery(void)
{
	toggle_hits = 0;
	atomic_store(&toggle_stop, 0);
	CHECK(signal(SIGUSR2, on_toggle) != SIG_ERR);
	pthread_t t;
	CHECK(pthread_create(&t, NULL, raiser, NULL) == 0);
	long end = now_ms() + 1500;
	for (int i = 0; i < 300000 && now_ms() < end; i++) {
		signal(SIGUSR2, SIG_IGN);
		signal(SIGUSR2, on_toggle);
	}
	atomic_store(&toggle_stop, 1);
	CHECK(pthread_join(t, NULL) == 0);
	signal(SIGUSR2, SIG_DFL);
	CHECK(toggle_hits > 0);
}

/* "dflrace": the same between a handler and SIG_DFL - so some SIGUSR2
 * finds the default and must end the program BY SIGUSR2 (the kernel's
 * default, or the trampoline's), never by SIGSEGV. */
static int dflrace_main(void)
{
	signal(SIGUSR2, on_toggle);
	pthread_t t;
	if (pthread_create(&t, NULL, raiser, NULL) != 0)
		return 2;
	long end = now_ms() + 5000;
	while (now_ms() < end) {
		signal(SIGUSR2, SIG_DFL);
		signal(SIGUSR2, on_toggle);
	}
	return 3;                           /* never ended: wrong too */
}

static void check_default_while_on_the_way(void)
{
	pid_t pid;
	char *argv[] = { (char *)self_path, "dflrace", 0 };
	CHECK(posix_spawn(&pid, self_path, NULL, NULL, argv, environ) == 0);
	int status = 0;
	CHECK(waitpid(pid, &status, 0) == pid);
	CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGUSR2);
	if (!(WIFSIGNALED(status) && WTERMSIG(status) == SIGUSR2))
		fprintf(stderr, "muslsignals: dflrace ended with status %#x\n", status);
}

/* ------------------------------------------------- audit 14: execve -- */

static volatile sig_atomic_t term_seen;

static void on_term(int sig)
{
	(void)sig;
	term_seen = 1;
}

/* "execchild LOCK": what execwrap's execve started. Takes the lock the
 * wrapper held through a close-on-exec descriptor (free only if the
 * stand-in closed it), says "ready", waits up to 5 s for SIGTERM. */
static int execchild_main(const char *lock)
{
	signal(SIGTERM, on_term);
	int fd = open(lock, O_RDWR);
	int locked = fd >= 0 && flock(fd, LOCK_EX | LOCK_NB) == 0;
	printf("ready\n");
	fflush(stdout);
	long end = now_ms() + 5000;
	while (!term_seen && now_ms() < end)
		usleep(2000);
	if (!term_seen)
		return 44;                  /* SIGTERM never came through */
	return locked ? 42 : 43;        /* 43: the lock was still held */
}

/* "execwrap LOCK": hold the lock through a close-on-exec descriptor,
 * then execve the child. */
static int execwrap_main(const char *lock)
{
	int fd = open(lock, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
	if (fd < 0 || flock(fd, LOCK_EX) != 0)
		return 91;
	char *argv[] = { (char *)self_path, "execchild", (char *)lock, 0 };
	execv(self_path, argv);
	return 90;
}

/* Kovalen has no exec in place: execve is spawn, wait, exit with the
 * child's status (docs/MUSL.md 4.6). Since audit 14 the stand-in sends
 * the signals it gets on to the child (a supervisor's SIGTERM to the pid
 * it started reaches the real program) and closes its close-on-exec
 * descriptors as exec would. */
static void check_execve_stand_in(void)
{
	char lock[64];
	snprintf(lock, sizeof lock, "/tmp/muslsignals-%d.lock", (int)getpid());
	int p[2];
	CHECK(pipe(p) == 0);
	posix_spawn_file_actions_t fa;
	posix_spawn_file_actions_init(&fa);
	posix_spawn_file_actions_adddup2(&fa, p[1], 1);
	pid_t pid;
	char *argv[] = { (char *)self_path, "execwrap", lock, 0 };
	CHECK(posix_spawn(&pid, self_path, &fa, NULL, argv, environ) == 0);
	posix_spawn_file_actions_destroy(&fa);
	close(p[1]);
	struct pollfd pf = { p[0], POLLIN, 0 };
	char said[16] = { 0 };
	CHECK(poll(&pf, 1, 5000) == 1);
	CHECK(read(p[0], said, sizeof said - 1) > 0);
	CHECK(strncmp(said, "ready", 5) == 0);
	CHECK(kill(pid, SIGTERM) == 0);
	int status = 0;
	CHECK(waitpid(pid, &status, 0) == pid);
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 42);
	if (!(WIFEXITED(status) && WEXITSTATUS(status) == 42))
		fprintf(stderr, "muslsignals: execwrap ended with status %#x\n", status);
	close(p[0]);
	unlink(lock);
}

/* "spawnstate B": exit 0 if this program started with exactly the
 * signals its parent said (K1242): B=1 SIGUSR2 blocked, SIGUSR1 and
 * SIGPIPE ignored; B=2 SIGTERM blocked, SIGPIPE ignored; every other
 * signal at its default (the parent's SIGINT handler isn't one). */
static int spawnstate_main(const char *which)
{
	int b = atoi(which);
	sigset_t now;
	if (sigprocmask(SIG_BLOCK, NULL, &now) != 0)
		return 10;
	for (int sig = 1; sig < 65; sig++) {
		if (sig == SIGKILL || sig == SIGSTOP || (sig >= 32 && sig <= 34))
			continue;
		int want_blocked = b == 1 ? sig == SIGUSR2 : sig == SIGTERM;
		int want_ignored = sig == SIGPIPE || (b == 1 && sig == SIGUSR1);
		if (sigismember(&now, sig) != want_blocked) {
			fprintf(stderr, "muslsignals spawnstate %d: signal %d blocked %d\n", b, sig,
			        sigismember(&now, sig));
			return 11;
		}
		struct sigaction sa;
		if (sigaction(sig, NULL, &sa) != 0)
			return 12;
		int is_ignored = sa.sa_handler == SIG_IGN;
		if (is_ignored != want_ignored || (!is_ignored && sa.sa_handler != SIG_DFL)) {
			fprintf(stderr, "muslsignals spawnstate %d: signal %d's action %p\n", b, sig,
			        (void *)sa.sa_handler);
			return 13;
		}
	}
	return 0;
}

/* "execsig": execv spawnstate 1 (the stand-in's child keeps the mask and
 * the ignored signals, as exec does). */
static int execsig_main(void)
{
	char *argv[] = { (char *)self_path, "spawnstate", "1", 0 };
	execv(self_path, argv);
	return 90;
}

static int run_child(char *const *argv, const posix_spawnattr_t *attr)
{
	pid_t pid;
	if (posix_spawn(&pid, self_path, NULL, attr, argv, environ) != 0)
		return -1;
	int status = 0;
	if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status))
		return -2;
	return WEXITSTATUS(status);
}

static void on_int(int sig)
{
	(void)sig;
}

/* posix_spawn's signal attributes (K1242, PROCESS_SPAWN_SIGNALS): the
 * caller's mask and ignored signals reach the child unless
 * POSIX_SPAWN_SETSIGMASK / SETSIGDEF say otherwise; a caught signal
 * starts at its default. */
static void check_posix_spawn_signals(void)
{
	struct sigaction ign = { .sa_handler = SIG_IGN }, catch = { .sa_handler = on_int };
	struct sigaction old_usr1, old_pipe, old_int;
	sigemptyset(&ign.sa_mask);
	sigemptyset(&catch.sa_mask);
	CHECK(sigaction(SIGUSR1, &ign, &old_usr1) == 0);
	CHECK(sigaction(SIGPIPE, &ign, &old_pipe) == 0);
	CHECK(sigaction(SIGINT, &catch, &old_int) == 0);
	sigset_t block, old_mask;
	sigemptyset(&block);
	sigaddset(&block, SIGUSR2);
	CHECK(sigprocmask(SIG_BLOCK, &block, &old_mask) == 0);

	char *one[] = { (char *)self_path, "spawnstate", "1", 0 };
	int r = run_child(one, NULL);
	CHECK(r == 0);
	if (r != 0)
		fprintf(stderr, "muslsignals: posix_spawn without attributes: %d\n", r);

	posix_spawnattr_t attr;
	posix_spawnattr_init(&attr);
	sigset_t mask, def;
	sigemptyset(&mask);
	sigaddset(&mask, SIGTERM);
	sigemptyset(&def);
	sigaddset(&def, SIGUSR1);
	posix_spawnattr_setsigmask(&attr, &mask);
	posix_spawnattr_setsigdefault(&attr, &def);
	posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF);
	char *two[] = { (char *)self_path, "spawnstate", "2", 0 };
	r = run_child(two, &attr);
	CHECK(r == 0);
	if (r != 0)
		fprintf(stderr, "muslsignals: posix_spawn with SETSIGMASK/SETSIGDEF: %d\n", r);
	posix_spawnattr_destroy(&attr);

	char *ex[] = { (char *)self_path, "execsig", 0 };
	r = run_child(ex, NULL);
	CHECK(r == 0);
	if (r != 0)
		fprintf(stderr, "muslsignals: execv's child: %d\n", r);

	sigprocmask(SIG_SETMASK, &old_mask, NULL);
	sigaction(SIGUSR1, &old_usr1, NULL);
	sigaction(SIGPIPE, &old_pipe, NULL);
	sigaction(SIGINT, &old_int, NULL);
}

int main(int argc, char **argv)
{
	self_path = argv[0];
	if (argc >= 3 && strcmp(argv[1], "spawnstate") == 0)
		return spawnstate_main(argv[2]);
	if (argc >= 2 && strcmp(argv[1], "execsig") == 0)
		return execsig_main();
	if (argc >= 3 && strcmp(argv[1], "target") == 0)
		return target_main(argv[2]);
	if (argc >= 2 && strcmp(argv[1], "exit7") == 0)
		return 7;
	if (argc >= 2 && strcmp(argv[1], "killall") == 0)
		return killall_main();
	if (argc >= 2 && strcmp(argv[1], "waitlong") == 0)
		return waitlong_main();
	if (argc >= 2 && strcmp(argv[1], "dflrace") == 0)
		return dflrace_main();
	if (argc >= 3 && strcmp(argv[1], "execwrap") == 0)
		return execwrap_main(argv[2]);
	if (argc >= 3 && strcmp(argv[1], "execchild") == 0)
		return execchild_main(argv[2]);
	check_sigaction();
	check_mask_pending_suspend();
	check_altstack_and_resethand();
	check_altstack_minimum();
	check_context_change();
	check_fault_codes();
	check_eintr_and_restart();
	check_ppoll_mask();
	check_ppoll_mask_when_another_thread_takes_it();
	check_alarm();
	check_posix_timers();
	check_timer_thread();
	check_timer_overruns();
	check_sigqueue();
	check_sigtimedwait();
	check_kill_groups();
	check_action_change_during_delivery();
	check_default_while_on_the_way();
	check_execve_stand_in();
	check_posix_spawn_signals();
	if (failures == 0)
		printf("muslsignals: all checks passed\n");
	return failures == 0 ? 0 : 1;
}

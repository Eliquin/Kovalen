/*
 * muslsignals.c - signals on Kovalen's musl (docs/MUSL.md, Phase 2):
 * sigaction with SA_SIGINFO (the siginfo_t and ucontext_t the layer's
 * trampoline builds from Kovalen's frame), raise and kill, the mask,
 * sigpending, sigsuspend, sigwait/sigtimedwait, the alternate stack,
 * SA_RESETHAND, SA_RESTART against EINTR, a handler changing the
 * interrupted registers, alarm, setitimer and POSIX timers (SIGEV_SIGNAL
 * and SIGEV_THREAD). Exits 0 only if everything holds.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <signal.h>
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

int main(void)
{
	check_sigaction();
	check_mask_pending_suspend();
	check_altstack_and_resethand();
	check_context_change();
	check_eintr_and_restart();
	check_alarm();
	check_posix_timers();
	check_timer_thread();
	if (failures == 0)
		printf("muslsignals: all checks passed\n");
	return failures == 0 ? 0 : 1;
}

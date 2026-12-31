/*
 * muslevents.c - Phase 3's calls on Kovalen's musl (docs/MUSL.md section
 * 5.6): eventfd, timerfd, signalfd, epoll (alone and over all of them, a
 * pipe and a socket), waits that only a wake-up ends (a signalfd, nested
 * epolls: K245), memfd_create, /dev/null and /dev/zero, and
 * shm_open/shm_unlink shared between two programs (the parent and itself
 * started again as "shm-child"). epoll's K645 checks: members added
 * while a thread waits, EPOLLET (re-armed by EAGAIN, short transfers and
 * accepts), closes meeting opens on one number, an epoll closed under a
 * waiter. Exits 0 only if everything holds.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/timerfd.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <netinet/in.h>
#include <time.h>
#include <unistd.h>

extern char **environ;
static int failures;

#define CHECK(condition)                                                      \
	do {                                                                  \
		if (!(condition)) {                                           \
			fprintf(stderr, "muslevents: FAILED %s (line %d, errno %d)\n", \
			        #condition, __LINE__, errno);                 \
			failures++;                                           \
		}                                                             \
	} while (0)

static long long now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000LL + ts.tv_nsec / 1000000;
}

/* ----------------------------------------------------------- eventfd -- */

static void *add_later(void *arg)
{
	struct timespec ts = { 0, 30 * 1000000L };
	nanosleep(&ts, 0);
	uint64_t one = 5;
	write(*(int *)arg, &one, 8);
	return 0;
}

static void check_eventfd(void)
{
	int fd = eventfd(3, EFD_NONBLOCK | EFD_CLOEXEC);
	CHECK(fd >= 0);
	uint64_t v = 0;
	CHECK(read(fd, &v, 8) == 8 && v == 3);
	CHECK(read(fd, &v, 8) == -1 && errno == EAGAIN);
	CHECK(read(fd, &v, 4) == -1 && errno == EINVAL);
	v = 2;
	CHECK(write(fd, &v, 8) == 8);
	CHECK(write(fd, &v, 8) == 8);
	struct pollfd p = { fd, POLLIN | POLLOUT, 0 };
	CHECK(poll(&p, 1, 0) == 1 && (p.revents & POLLIN) && (p.revents & POLLOUT));
	CHECK(eventfd_read(fd, &v) == 0 && v == 4);
	p.revents = 0;
	CHECK(poll(&p, 1, 0) == 1 && !(p.revents & POLLIN));
	v = UINT64_MAX;
	CHECK(write(fd, &v, 8) == -1 && errno == EINVAL);
	int flags = fcntl(fd, F_GETFD);
	CHECK(flags >= 0 && (flags & FD_CLOEXEC));
	close(fd);

	/* Semaphore mode, blocking: a thread adds while we wait. */
	fd = eventfd(0, EFD_SEMAPHORE);
	CHECK(fd >= 0);
	pthread_t t;
	CHECK(pthread_create(&t, 0, add_later, &fd) == 0);
	long long start = now_ms();
	CHECK(read(fd, &v, 8) == 8 && v == 1);
	CHECK(now_ms() - start >= 20);
	pthread_join(t, 0);
	CHECK(read(fd, &v, 8) == 8 && v == 1);
	int copy = dup(fd);             /* a dup names the same counter */
	CHECK(copy >= 0 && read(copy, &v, 8) == 8 && v == 1);
	close(fd);
	CHECK(read(copy, &v, 8) == 8 && v == 1);
	close(copy);
}

/* ----------------------------------------------------------- timerfd -- */

static void check_timerfd(void)
{
	int fd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC);
	CHECK(fd >= 0);
	struct itimerspec spec = { { 0, 10 * 1000000L }, { 0, 20 * 1000000L } };
	long long start = now_ms();
	CHECK(timerfd_settime(fd, 0, &spec, 0) == 0);
	uint64_t n = 0;
	CHECK(read(fd, &n, 8) == 8 && n >= 1);
	CHECK(now_ms() - start >= 15);
	struct timespec pause = { 0, 55 * 1000000L };
	nanosleep(&pause, 0);
	CHECK(read(fd, &n, 8) == 8 && n >= 4);      /* periods counted */
	struct itimerspec cur;
	CHECK(timerfd_gettime(fd, &cur) == 0 && cur.it_interval.tv_nsec == 10 * 1000000L);
	/* Disarmed: nothing more; non-blocking read says so. */
	struct itimerspec off = { { 0, 0 }, { 0, 0 } };
	CHECK(timerfd_settime(fd, 0, &off, 0) == 0);
	CHECK(fcntl(fd, F_SETFL, O_NONBLOCK) == 0);
	CHECK(read(fd, &n, 8) == -1 && errno == EAGAIN);
	/* Absolute, on the real-time clock. */
	close(fd);
	fd = timerfd_create(CLOCK_REALTIME, TFD_NONBLOCK);
	CHECK(fd >= 0);
	struct timespec real;
	clock_gettime(CLOCK_REALTIME, &real);
	real.tv_nsec += 30 * 1000000L;
	if (real.tv_nsec >= 1000000000L) {
		real.tv_sec++;
		real.tv_nsec -= 1000000000L;
	}
	struct itimerspec at = { { 0, 0 }, real };
	CHECK(timerfd_settime(fd, TFD_TIMER_ABSTIME, &at, 0) == 0);
	struct pollfd p = { fd, POLLIN, 0 };
	CHECK(poll(&p, 1, 1000) == 1 && (p.revents & POLLIN));
	CHECK(read(fd, &n, 8) == 8 && n == 1);
	close(fd);
	CHECK(timerfd_create(12345, 0) == -1 && errno == EINVAL);
}

/* ---------------------------------------------------------- signalfd -- */

static void check_signalfd(void)
{
	sigset_t set;
	sigemptyset(&set);
	sigaddset(&set, SIGUSR1);
	sigaddset(&set, SIGUSR2);
	CHECK(sigprocmask(SIG_BLOCK, &set, 0) == 0);
	int fd = signalfd(-1, &set, SFD_NONBLOCK);
	CHECK(fd >= 0);
	struct signalfd_siginfo info[2];
	CHECK(read(fd, info, sizeof info) == -1 && errno == EAGAIN);
	struct pollfd p = { fd, POLLIN, 0 };
	CHECK(poll(&p, 1, 0) == 0);
	raise(SIGUSR1);
	CHECK(poll(&p, 1, 1000) == 1 && (p.revents & POLLIN));
	CHECK(read(fd, info, sizeof info) == (ssize_t)sizeof info[0]);
	CHECK(info[0].ssi_signo == SIGUSR1 && info[0].ssi_pid == (uint32_t)getpid());
	raise(SIGUSR1);
	raise(SIGUSR2);
	CHECK(read(fd, info, sizeof info) == (ssize_t)sizeof info);
	CHECK(info[0].ssi_signo == SIGUSR1 && info[1].ssi_signo == SIGUSR2);
	/* Changing the set of an existing signalfd. */
	sigset_t only2;
	sigemptyset(&only2);
	sigaddset(&only2, SIGUSR2);
	CHECK(signalfd(fd, &only2, 0) == fd);
	raise(SIGUSR1);
	CHECK(read(fd, info, sizeof info) == -1 && errno == EAGAIN);
	sigset_t pending;
	CHECK(sigpending(&pending) == 0 && sigismember(&pending, SIGUSR1));
	int sig = 0;
	CHECK(sigwait(&set, &sig) == 0 && sig == SIGUSR1);
	close(fd);
	CHECK(sigprocmask(SIG_UNBLOCK, &set, 0) == 0);
}

/* ------------------------------------------------------------- epoll -- */

static void check_epoll(void)
{
	int ep = epoll_create1(EPOLL_CLOEXEC);
	CHECK(ep >= 0);
	int pipefd[2];
	CHECK(pipe(pipefd) == 0);
	int ev = eventfd(0, EFD_NONBLOCK);
	int tf = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK);
	int sv[2] = { -1, -1 };
	int lst = socket(AF_INET, SOCK_STREAM, 0);
	CHECK(ev >= 0 && tf >= 0 && lst >= 0);

	struct epoll_event e = { .events = EPOLLIN, .data.u64 = 1 };
	CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, pipefd[0], &e) == 0);
	CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, pipefd[0], &e) == -1 && errno == EEXIST);
	e.data.u64 = 2;
	CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, ev, &e) == 0);
	e.data.u64 = 3;
	e.events = EPOLLIN | EPOLLONESHOT;
	CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, tf, &e) == 0);
	e.data.u64 = 4;
	e.events = EPOLLOUT;
	CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, pipefd[1], &e) == 0);
	CHECK(epoll_ctl(ep, EPOLL_CTL_DEL, 999, 0) == -1 && errno == EBADF);
	CHECK(epoll_ctl(ep, EPOLL_CTL_MOD, lst, &e) == -1 && errno == ENOENT);
	CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, ep, &e) == -1 && errno == EINVAL);
	int file = open("/tmp/muslevents.txt", O_RDWR | O_CREAT | O_TRUNC, 0600);
	CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, file, &e) == -1 && errno == EPERM);
	close(file);
	unlink("/tmp/muslevents.txt");
	(void)sv;

	struct epoll_event out[8];
	/* Only the pipe's write end is ready. */
	int n = epoll_wait(ep, out, 8, 0);
	CHECK(n == 1 && out[0].data.u64 == 4 && (out[0].events & EPOLLOUT));
	e.events = EPOLLOUT;
	CHECK(epoll_ctl(ep, EPOLL_CTL_DEL, pipefd[1], 0) == 0);
	CHECK(epoll_wait(ep, out, 8, 0) == 0);

	/* A timeout is kept. */
	long long start = now_ms();
	CHECK(epoll_wait(ep, out, 8, 40) == 0);
	CHECK(now_ms() - start >= 35);

	/* The timer fires while we wait: one-shot, so reported once. */
	struct itimerspec spec = { { 0, 5 * 1000000L }, { 0, 20 * 1000000L } };
	CHECK(timerfd_settime(tf, 0, &spec, 0) == 0);
	n = epoll_wait(ep, out, 8, 1000);
	CHECK(n == 1 && out[0].data.u64 == 3 && (out[0].events & EPOLLIN));
	struct timespec pause = { 0, 20 * 1000000L };
	nanosleep(&pause, 0);
	CHECK(epoll_wait(ep, out, 8, 0) == 0);     /* disarmed until MOD */
	e.events = EPOLLIN;
	e.data.u64 = 3;
	CHECK(epoll_ctl(ep, EPOLL_CTL_MOD, tf, &e) == 0);
	CHECK(epoll_wait(ep, out, 8, 0) == 1 && out[0].data.u64 == 3);
	uint64_t count;
	CHECK(read(tf, &count, 8) == 8 && count >= 1);
	struct itimerspec off = { { 0, 0 }, { 0, 0 } };
	timerfd_settime(tf, 0, &off, 0);
	read(tf, &count, 8);

	/* Two at once: the pipe and the eventfd. */
	CHECK(write(pipefd[1], "x", 1) == 1);
	CHECK(eventfd_write(ev, 7) == 0);
	n = epoll_wait(ep, out, 8, 1000);
	int seen = 0;
	for (int i = 0; i < n; i++)
		seen |= 1 << out[i].data.u64;
	CHECK(n == 2 && seen == ((1 << 1) | (1 << 2)));
	/* maxevents 1: one at a time, both in turn. */
	CHECK(epoll_wait(ep, out, 1, 0) == 1);
	int first = (int)out[0].data.u64;
	CHECK(epoll_wait(ep, out, 1, 0) == 1);
	CHECK((int)out[0].data.u64 != first);

	/* An epoll inside poll. */
	struct pollfd p = { ep, POLLIN, 0 };
	CHECK(poll(&p, 1, 0) == 1 && (p.revents & POLLIN));

	/* A closed descriptor leaves the list. */
	close(pipefd[0]);
	eventfd_t got;
	CHECK(eventfd_read(ev, &got) == 0 && got == 7);
	CHECK(epoll_wait(ep, out, 8, 0) == 0);
	CHECK(poll(&p, 1, 0) == 0);

	/* The hang-up of a pipe whose writer went: EPOLLHUP. */
	int other[2];
	CHECK(pipe(other) == 0);
	e.events = EPOLLIN | EPOLLRDHUP;
	e.data.u64 = 9;
	CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, other[0], &e) == 0);
	close(other[1]);
	n = epoll_wait(ep, out, 8, 1000);
	CHECK(n == 1 && out[0].data.u64 == 9 && (out[0].events & EPOLLHUP));
	close(other[0]);

	close(pipefd[1]);
	close(ev);
	close(tf);
	close(lst);
	close(ep);
}

/* ----------------------------------------- waking, not looking (K245) -- */

struct later {
	int how;                    /* 0: kill the process, 1: the main thread, 2: write */
	pthread_t main;
	int fd;
};

static void *act_later(void *arg)
{
	struct later *l = arg;
	struct timespec ts = { 0, 40 * 1000000L };
	nanosleep(&ts, 0);
	if (l->how == 0)
		kill(getpid(), SIGUSR1);
	else if (l->how == 1)
		pthread_kill(l->main, SIGUSR2);
	else
		write(l->fd, "w", 1);
	return 0;
}

static pthread_t start_later(struct later *l)
{
	pthread_t t;
	CHECK(pthread_create(&t, 0, act_later, l) == 0);
	return t;
}

/*
 * What only a wake-up can end: poll on a signalfd while a blocked signal
 * comes from another thread (to the process, then to this thread), an
 * epoll holding the signalfd, and an epoll inside an epoll inside poll
 * when a pipe it watches is written. Each with no timeout: the wait ends
 * because the kernel's wait was told (the watch, the members' handles).
 */
/* A member added (or re-armed by MOD) while another thread already
 * waits forever in epoll_wait is seen at once (K645): .NET's socket
 * engine waits on an epoll holding only its own pipe, then adds each
 * socket from other threads. */
struct adder {
	int ep, fd, op;
	unsigned long long data;
};

static void *add_to_epoll(void *arg)
{
	struct adder *a = arg;
	struct timespec ts = { 0, 40 * 1000000L };
	nanosleep(&ts, 0);
	struct epoll_event e = { .events = EPOLLIN, .data.u64 = a->data };
	epoll_ctl(a->ep, a->op, a->fd, &e);
	return 0;
}

static void check_added_while_waiting(void)
{
	int ep = epoll_create1(0), ready[2], other[2];
	CHECK(ep >= 0 && pipe(ready) == 0 && pipe(other) == 0);
	CHECK(write(ready[1], "x", 1) == 1);            /* readable from the start */
	struct epoll_event e = { .events = EPOLLIN, .data.u64 = 1 }, out[2];
	CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, other[0], &e) == 0);  /* never ready */
	struct adder a = { ep, ready[0], EPOLL_CTL_ADD, 42 };
	pthread_t t;
	CHECK(pthread_create(&t, 0, add_to_epoll, &a) == 0);
	long long start = now_ms();
	int n = epoll_wait(ep, out, 2, 5000);
	long long took = now_ms() - start;
	CHECK(n == 1 && out[0].data.u64 == 42);
	CHECK(took >= 30 && took < 2000);               /* not at the 5 s timeout */
	pthread_join(t, 0);

	/* A one-shot entry reported, then re-armed by MOD while waiting. */
	e.events = EPOLLIN | EPOLLONESHOT;
	e.data.u64 = 7;
	CHECK(epoll_ctl(ep, EPOLL_CTL_MOD, ready[0], &e) == 0);
	CHECK(epoll_wait(ep, out, 2, 0) == 1 && out[0].data.u64 == 7);
	CHECK(epoll_wait(ep, out, 2, 0) == 0);          /* disarmed */
	a.op = EPOLL_CTL_MOD;
	a.data = 8;
	CHECK(pthread_create(&t, 0, add_to_epoll, &a) == 0);
	start = now_ms();
	n = epoll_wait(ep, out, 2, -1);
	took = now_ms() - start;
	CHECK(n == 1 && out[0].data.u64 == 8 && took < 2000);
	pthread_join(t, 0);
	/* Nothing changed since: a short wait still times out. */
	CHECK(epoll_ctl(ep, EPOLL_CTL_DEL, ready[0], 0) == 0);
	CHECK(epoll_wait(ep, out, 2, 30) == 0);
	close(ready[0]);
	close(ready[1]);
	close(other[0]);
	close(other[1]);
	close(ep);
}

/* EPOLLET (K645): a reported condition comes again only after the
 * program found nothing to do on that side (EAGAIN) or a MOD; a
 * level-triggered entry keeps reporting. */
static void check_edge_triggered(void)
{
	int ep = epoll_create1(0), p[2];
	CHECK(ep >= 0 && pipe2(p, O_NONBLOCK) == 0);
	struct epoll_event e = { .events = EPOLLIN | EPOLLET, .data.u64 = 1 }, out[4];
	CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, p[0], &e) == 0);
	e.events = EPOLLOUT | EPOLLET;
	e.data.u64 = 2;
	CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, p[1], &e) == 0);

	/* The write end: writable, reported once, then quiet. */
	CHECK(epoll_wait(ep, out, 4, 0) == 1 && out[0].data.u64 == 2 && (out[0].events & EPOLLOUT));
	CHECK(epoll_wait(ep, out, 4, 0) == 0);
	CHECK(epoll_wait(ep, out, 4, 30) == 0);         /* waits, doesn't spin through */

	/* One byte: the read end reports once; reading it all to EAGAIN and a
	 * new byte bring it back. */
	CHECK(write(p[1], "a", 1) == 1);
	int n = epoll_wait(ep, out, 4, 1000);
	CHECK(n == 1 && out[0].data.u64 == 1 && (out[0].events & EPOLLIN));
	CHECK(epoll_wait(ep, out, 4, 0) == 0);          /* still there, not new */
	char buf[4096];
	CHECK(read(p[0], buf, sizeof buf) == 1);
	CHECK(read(p[0], buf, sizeof buf) == -1 && errno == EAGAIN);
	CHECK(epoll_wait(ep, out, 4, 0) == 0);          /* empty: nothing */
	CHECK(write(p[1], "b", 1) == 1);
	CHECK(epoll_wait(ep, out, 4, 1000) == 1 && out[0].data.u64 == 1);

	/* Filled to EAGAIN, the write end reports again once room is made. */
	CHECK(read(p[0], buf, sizeof buf) == 1);
	CHECK(read(p[0], buf, sizeof buf) == -1 && errno == EAGAIN);
	long filled = 0;
	for (;;) {
		ssize_t w = write(p[1], buf, sizeof buf);
		if (w < 0)
			break;
		filled += w;
		if (filled > (64L << 20))
			break;
	}
	CHECK(errno == EAGAIN && filled > 0 && filled <= (64L << 20));
	/* (the read end has news: it was emptied to EAGAIN before; the full
	 * write end has none) */
	n = epoll_wait(ep, out, 4, 0);
	CHECK(n == 1 && out[0].data.u64 == 1);
	CHECK(read(p[0], buf, sizeof buf) > 0);         /* room now */
	n = epoll_wait(ep, out, 4, 1000);
	CHECK(n == 1 && out[0].data.u64 == 2 && (out[0].events & EPOLLOUT));
	CHECK(epoll_wait(ep, out, 4, 0) == 0);

	/* MOD re-arms; a level-triggered entry reports every time. */
	e.events = EPOLLOUT | EPOLLET;
	CHECK(epoll_ctl(ep, EPOLL_CTL_MOD, p[1], &e) == 0);
	CHECK(epoll_wait(ep, out, 4, 0) == 1 && out[0].data.u64 == 2);
	e.events = EPOLLIN;
	e.data.u64 = 1;
	CHECK(epoll_ctl(ep, EPOLL_CTL_MOD, p[0], &e) == 0);
	for (int i = 0; i < 3; i++) {
		n = epoll_wait(ep, out, 4, 0);
		CHECK(n == 1 && out[0].data.u64 == 1);
	}
	close(p[0]);
	close(p[1]);

	/* A closed descriptor leaves every epoll (K645): the next one given
	 * the same number (and maybe the same handle) can be added, and a
	 * descriptor replaced by dup2 is gone too. */
	int q[2], r[2];
	CHECK(pipe(q) == 0);
	e.events = EPOLLIN;
	e.data.u64 = 20;
	CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, q[0], &e) == 0);
	int number = q[0];
	close(q[0]);
	close(q[1]);
	CHECK(pipe(r) == 0);
	CHECK(r[0] == number);                          /* the lowest free, again */
	CHECK(epoll_ctl(ep, EPOLL_CTL_MOD, r[0], &e) == -1 && errno == ENOENT);
	e.data.u64 = 21;
	CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, r[0], &e) == 0);
	CHECK(write(r[1], "z", 1) == 1);
	n = epoll_wait(ep, out, 4, 1000);
	CHECK(n == 1 && out[0].data.u64 == 21);
	int s[2];
	CHECK(pipe(s) == 0);
	CHECK(dup2(s[0], r[0]) == r[0]);               /* r[0] now another pipe */
	CHECK(epoll_ctl(ep, EPOLL_CTL_DEL, r[0], 0) == -1 && errno == ENOENT);
	CHECK(write(s[1], "y", 1) == 1);
	CHECK(epoll_wait(ep, out, 4, 0) == 0);          /* not watched: nothing */
	close(s[0]);
	close(s[1]);
	close(r[0]);
	close(r[1]);
	close(ep);
}

/* .NET's socket engine (K645): one thread waits forever on an epoll; a
 * connected TCP socket is added edge-triggered for in, out and the
 * peer's close after a receive said EAGAIN; its "writable" is reported
 * once; data sent later wakes the waiter with "readable". */
struct engine {
	int ep;
	int got;                    /* events seen for data 9 */
	unsigned events;
	int stop;
};

static void *engine_loop(void *arg)
{
	struct engine *g = arg;
	struct epoll_event out[8];
	while (!__atomic_load_n(&g->stop, __ATOMIC_ACQUIRE)) {
		int n = epoll_wait(g->ep, out, 8, -1);
		for (int i = 0; i < n; i++) {
			if (out[i].data.u64 == 9) {
				__atomic_or_fetch(&g->events, out[i].events, __ATOMIC_RELEASE);
				__atomic_add_fetch(&g->got, 1, __ATOMIC_RELEASE);
			}
		}
	}
	return 0;
}

static unsigned wait_events(struct engine *g, unsigned want, int ms)
{
	long long end = now_ms() + ms;
	while (now_ms() < end) {
		unsigned have = __atomic_load_n(&g->events, __ATOMIC_ACQUIRE);
		if (have & want)
			return have;
		struct timespec ts = { 0, 5 * 1000000L };
		nanosleep(&ts, 0);
	}
	return __atomic_load_n(&g->events, __ATOMIC_ACQUIRE);
}

static void check_socket_engine(void)
{
	int lst = socket(AF_INET, SOCK_STREAM, 0);
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(0x7f000001) };
	socklen_t len = sizeof a;
	CHECK(lst >= 0 && bind(lst, (struct sockaddr *)&a, sizeof a) == 0 && listen(lst, 4) == 0);
	CHECK(getsockname(lst, (struct sockaddr *)&a, &len) == 0);
	int c = socket(AF_INET, SOCK_STREAM, 0);
	CHECK(c >= 0 && connect(c, (struct sockaddr *)&a, sizeof a) == 0);
	int p = accept4(lst, 0, 0, SOCK_NONBLOCK);
	CHECK(p >= 0);

	struct engine g = { epoll_create1(EPOLL_CLOEXEC), 0, 0, 0 };
	CHECK(g.ep >= 0);
	int wake[2];
	CHECK(pipe2(wake, O_NONBLOCK) == 0);
	struct epoll_event e = { .events = EPOLLIN, .data.u64 = 1 };
	CHECK(epoll_ctl(g.ep, EPOLL_CTL_ADD, wake[0], &e) == 0);
	pthread_t t;
	CHECK(pthread_create(&t, 0, engine_loop, &g) == 0);
	struct timespec ts = { 0, 30 * 1000000L };
	nanosleep(&ts, 0);                              /* the engine waits */

	char buf[64];
	CHECK(recv(p, buf, sizeof buf, 0) == -1 && errno == EAGAIN);
	e.events = EPOLLIN | EPOLLOUT | EPOLLRDHUP | EPOLLET;
	e.data.u64 = 9;
	CHECK(epoll_ctl(g.ep, EPOLL_CTL_ADD, p, &e) == 0);
	unsigned seen = wait_events(&g, EPOLLOUT, 2000);
	CHECK(seen & EPOLLOUT);
	CHECK(!(seen & EPOLLIN));
	nanosleep(&ts, 0);
	int before = __atomic_load_n(&g.got, __ATOMIC_ACQUIRE);
	nanosleep(&ts, 0);
	CHECK(__atomic_load_n(&g.got, __ATOMIC_ACQUIRE) == before);  /* quiet: not spinning */
	CHECK(send(c, "data", 4, 0) == 4);
	seen = wait_events(&g, EPOLLIN, 2000);
	CHECK(seen & EPOLLIN);                          /* the data woke the engine */
	CHECK(recv(p, buf, sizeof buf, 0) == 4);
	CHECK(recv(p, buf, sizeof buf, 0) == -1 && errno == EAGAIN);
	__atomic_and_fetch(&g.events, 0, __ATOMIC_RELEASE);
	CHECK(send(c, "more", 4, 0) == 4);
	seen = wait_events(&g, EPOLLIN, 2000);
	CHECK(seen & EPOLLIN);                          /* again after EAGAIN */
	close(c);                                       /* the peer's close */
	CHECK(recv(p, buf, sizeof buf, 0) == 4);
	__atomic_and_fetch(&g.events, 0, __ATOMIC_RELEASE);
	CHECK(recv(p, buf, sizeof buf, 0) == 0 || errno == EAGAIN);
	seen = wait_events(&g, EPOLLRDHUP | EPOLLHUP | EPOLLIN, 2000);
	CHECK(seen & (EPOLLRDHUP | EPOLLHUP | EPOLLIN));

	__atomic_store_n(&g.stop, 1, __ATOMIC_RELEASE);
	CHECK(write(wake[1], "w", 1) == 1);
	pthread_join(t, 0);
	close(p);
	close(lst);
	close(wake[0]);
	close(wake[1]);
	close(g.ep);
}

/* EPOLLET re-arms where Linux would see a new edge (K645 review): after a
 * short read (an nginx-style program stops there, it doesn't read on to
 * EAGAIN), a short write, and an accept - a listener that takes one
 * connection and waits is told of the next one queued. A full read does
 * not re-arm: there may be more, and the program reads on. */
static void check_edges_like_linux(void)
{
	int ep = epoll_create1(0), p[2], q[2];
	CHECK(ep >= 0 && pipe2(p, O_NONBLOCK) == 0 && pipe2(q, O_NONBLOCK) == 0);
	struct epoll_event e = { .events = EPOLLIN | EPOLLET, .data.u64 = 1 }, out[4];
	CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, p[0], &e) == 0);
	char buf[4096];
	CHECK(write(p[1], "abc", 3) == 3);
	CHECK(epoll_wait(ep, out, 4, 1000) == 1 && out[0].data.u64 == 1);
	CHECK(read(p[0], buf, 100) == 3);               /* short: all there was */
	CHECK(write(p[1], "d", 1) == 1);
	CHECK(epoll_wait(ep, out, 4, 0) == 1 && out[0].data.u64 == 1);  /* the new data */
	CHECK(write(p[1], "ef", 2) == 2);
	CHECK(epoll_wait(ep, out, 4, 0) == 0);          /* reported, not read since */
	CHECK(read(p[0], buf, 1) == 1);                 /* full: may be more */
	CHECK(epoll_wait(ep, out, 4, 0) == 0);
	CHECK(read(p[0], buf, 100) == 2);               /* short */
	CHECK(epoll_wait(ep, out, 4, 0) == 0);          /* re-armed, but empty */
	CHECK(write(p[1], "g", 1) == 1);
	CHECK(epoll_wait(ep, out, 4, 0) == 1 && out[0].data.u64 == 1);

	/* A short write: the pipe is full there; room made later is news. */
	e.events = EPOLLOUT | EPOLLET;
	e.data.u64 = 2;
	CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, q[1], &e) == 0);
	CHECK(epoll_wait(ep, out, 4, 0) == 1 && out[0].data.u64 == 2);
	ssize_t w = 0;
	long total = 0;
	static char big[5000];          /* past PIPE_ATOMIC_MAX: may go in in part */
	memset(big, 'x', sizeof big);
	do {                            /* 5000 doesn't divide the pipe's size */
		w = write(q[1], big, sizeof big);
		total += w > 0 ? w : 0;
	} while (w == (ssize_t)sizeof big && total < (64L << 20));
	CHECK(w > 0 && w < (ssize_t)sizeof big);       /* stopped at a short write, no EAGAIN */
	CHECK(read(q[0], buf, sizeof buf) == (ssize_t)sizeof buf);      /* room */
	CHECK(epoll_wait(ep, out, 4, 0) == 1 && out[0].data.u64 == 2 && (out[0].events & EPOLLOUT));

	/* A listener: one accept, then the next connection queued is told. */
	int lst = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(0x7f000001) };
	socklen_t len = sizeof a;
	CHECK(lst >= 0 && bind(lst, (struct sockaddr *)&a, sizeof a) == 0 && listen(lst, 4) == 0);
	CHECK(getsockname(lst, (struct sockaddr *)&a, &len) == 0);
	e.events = EPOLLIN | EPOLLET;
	e.data.u64 = 3;
	CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, lst, &e) == 0);
	int c1 = socket(AF_INET, SOCK_STREAM, 0), c2 = socket(AF_INET, SOCK_STREAM, 0);
	CHECK(c1 >= 0 && connect(c1, (struct sockaddr *)&a, sizeof a) == 0);
	CHECK(c2 >= 0 && connect(c2, (struct sockaddr *)&a, sizeof a) == 0);
	CHECK(epoll_wait(ep, out, 4, 1000) == 1 && out[0].data.u64 == 3);
	int s1 = accept(lst, 0, 0);
	CHECK(s1 >= 0);
	CHECK(epoll_wait(ep, out, 4, 1000) == 1 && out[0].data.u64 == 3);   /* the second */
	int s2 = accept(lst, 0, 0);
	CHECK(s2 >= 0);
	CHECK(epoll_wait(ep, out, 4, 0) == 0);          /* none left */
	CHECK(accept(lst, 0, 0) == -1 && errno == EAGAIN);
	close(s1);
	close(s2);
	close(c1);
	close(c2);
	close(lst);
	close(p[0]);
	close(p[1]);
	close(q[0]);
	close(q[1]);
	close(ep);
}

/* fcntl's flags don't make a descriptor another file (K645 review): an
 * entry added before O_NONBLOCK or FD_CLOEXEC was set still reports. */
static void check_flags_keep_the_entry(void)
{
	int ep = epoll_create1(0), p[2];
	CHECK(ep >= 0 && pipe(p) == 0);
	struct epoll_event e = { .events = EPOLLIN, .data.u64 = 31 }, out[2];
	CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, p[0], &e) == 0);
	CHECK(fcntl(p[0], F_SETFL, O_NONBLOCK) == 0);
	CHECK(fcntl(p[0], F_SETFD, FD_CLOEXEC) == 0);
	CHECK(write(p[1], "k", 1) == 1);
	CHECK(epoll_wait(ep, out, 2, 1000) == 1 && out[0].data.u64 == 31);
	CHECK(epoll_ctl(ep, EPOLL_CTL_DEL, p[0], 0) == 0);  /* and it is still there */
	close(p[0]);
	close(p[1]);
	close(ep);
}

/* Two threads open, add, remove and close descriptors on one epoll, so
 * one's close and the other's open meet on the same number (K645
 * review): a close takes only its own file's entry - never an entry the
 * other thread just added (its DEL said ENOENT), and an entry left for
 * the closed file never makes the new one's ADD fail (EEXIST). */
struct churn {
	int ep;
	int bad;
};

static void *churn_loop(void *arg)
{
	struct churn *c = arg;
	for (int i = 0; i < 20000; i++) {
		int f[2];
		if (pipe(f) != 0) {
			__atomic_add_fetch(&c->bad, 1, __ATOMIC_RELAXED);
			break;
		}
		struct epoll_event e = { .events = EPOLLIN, .data.u64 = (uint64_t)f[0] };
		if (epoll_ctl(c->ep, EPOLL_CTL_ADD, f[0], &e) != 0)
			__atomic_add_fetch(&c->bad, 1, __ATOMIC_RELAXED);
		else if (epoll_ctl(c->ep, EPOLL_CTL_DEL, f[0], 0) != 0)
			__atomic_add_fetch(&c->bad, 1, __ATOMIC_RELAXED);
		close(f[0]);
		close(f[1]);
	}
	return 0;
}

static void check_close_meets_open(void)
{
	struct churn c = { epoll_create1(0), 0 };
	CHECK(c.ep >= 0);
	pthread_t t[3];
	for (int i = 0; i < 3; i++)
		CHECK(pthread_create(&t[i], 0, churn_loop, &c) == 0);
	for (int i = 0; i < 3; i++)
		pthread_join(t[i], 0);
	CHECK(c.bad == 0);
	if (c.bad)
		fprintf(stderr, "muslevents: %d adds or removes failed\n", c.bad);
	close(c.ep);
}

/* An epoll closed by another thread while one waits on it (K645 review):
 * the wait holds it, so nothing is freed under it, and it ends with the
 * event that came, as on Linux. Before, the close unmapped the interest
 * list the waiter then read. */
struct closed_wait {
	int ep;
	int n;
	uint64_t data;
};

static void *wait_on_closed(void *arg)
{
	struct closed_wait *w = arg;
	struct epoll_event out[2];
	w->n = epoll_wait(w->ep, out, 2, 5000);
	if (w->n == 1)
		w->data = out[0].data.u64;
	return 0;
}

static void check_epoll_closed_while_waiting(void)
{
	int p[2];
	struct closed_wait w = { epoll_create1(0), -2, 0 };
	CHECK(w.ep >= 0 && pipe(p) == 0);
	struct epoll_event e = { .events = EPOLLIN, .data.u64 = 42 };
	CHECK(epoll_ctl(w.ep, EPOLL_CTL_ADD, p[0], &e) == 0);
	pthread_t t;
	CHECK(pthread_create(&t, 0, wait_on_closed, &w) == 0);
	struct timespec ts = { 0, 50 * 1000000L };
	nanosleep(&ts, 0);                              /* it waits */
	CHECK(close(w.ep) == 0);
	CHECK(epoll_ctl(w.ep, EPOLL_CTL_ADD, p[0], &e) == -1 && errno == EBADF);
	CHECK(write(p[1], "c", 1) == 1);
	pthread_join(t, 0);
	CHECK(w.n == 1 && w.data == 42);
	close(p[0]);
	close(p[1]);
}

/* A sendmsg or recvmsg that moved less than the program's pieces hold is
 * a short transfer to it, so an edge-triggered entry re-arms (second
 * review: a 200 KB sendmsg that sent 65536 counted as whole, and the
 * program waited for ever). The pieces go one after another since audit
 * 14 (no 64 KiB gather): 450000 bytes against the sender's 128 KiB send
 * buffer and the receiver's 128 KiB receive buffer, which nobody reads,
 * is short however it is cut. */
static void check_gathered_edges(void)
{
	int lst = socket(AF_INET, SOCK_STREAM, 0);
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(0x7f000001) };
	socklen_t len = sizeof a;
	CHECK(lst >= 0 && bind(lst, (struct sockaddr *)&a, sizeof a) == 0 && listen(lst, 4) == 0);
	CHECK(getsockname(lst, (struct sockaddr *)&a, &len) == 0);
	int c = socket(AF_INET, SOCK_STREAM, 0);
	CHECK(c >= 0 && connect(c, (struct sockaddr *)&a, sizeof a) == 0);
	int p = accept4(lst, 0, 0, SOCK_NONBLOCK);
	CHECK(p >= 0);
	static char big[3][150000];
	struct iovec v[3];
	for (int i = 0; i < 3; i++) {
		memset(big[i], 'a' + i, sizeof big[i]);
		v[i].iov_base = big[i];
		v[i].iov_len = sizeof big[i];
	}
	struct msghdr m = { .msg_iov = v, .msg_iovlen = 3 };

	/* sendmsg: writable reported, 450000 asked, less sent - re-armed. (A
	 * full send buffer is not writable at once: on one processor the net
	 * thread hasn't moved anything yet, so room is looked for below,
	 * after the reader took what was sent.) */
	int ep = epoll_create1(0);
	struct epoll_event e = { .events = EPOLLOUT | EPOLLET, .data.u64 = 51 }, out[2];
	CHECK(ep >= 0 && epoll_ctl(ep, EPOLL_CTL_ADD, p, &e) == 0);
	CHECK(epoll_wait(ep, out, 2, 1000) == 1 && out[0].data.u64 == 51);
	ssize_t sent = sendmsg(p, &m, 0);
	CHECK(sent > 0 && sent < 450000);

	/* recvmsg: the other way, 100000 bytes queued, readable reported,
	 * taken into 450000 of buffers - short, so re-armed: what is left, or
	 * the next bytes to come, are told (an entry left sitting out would never
	 * report again: the layer sees no edges). */
	int q = c;
	CHECK(fcntl(q, F_SETFL, O_NONBLOCK) == 0);
	char drain[8192];
	long got = 0;
	while (got < sent) {
		ssize_t r = recv(q, drain, sizeof drain, 0);
		if (r > 0) {
			got += r;
		} else {
			struct pollfd pq = { q, POLLIN, 0 };
			if (poll(&pq, 1, 1000) != 1)
				break;
		}
	}
	CHECK(got == sent);
	/* Room again now that it was read: told, as the short send re-armed
	 * the entry (one left sitting out would never report it). */
	CHECK(epoll_wait(ep, out, 2, 1000) == 1 && out[0].data.u64 == 51 && (out[0].events & EPOLLOUT));
	CHECK(epoll_ctl(ep, EPOLL_CTL_DEL, p, 0) == 0);
	e.events = EPOLLIN | EPOLLET;
	e.data.u64 = 52;
	CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, q, &e) == 0);
	long put = 0;
	while (put < 100000) {
		ssize_t w = send(p, big[0], (size_t)(100000 - put), 0);
		if (w <= 0)
			break;
		put += w;
	}
	CHECK(put == 100000);
	struct timespec ts = { 0, 100 * 1000000L };
	nanosleep(&ts, 0);                              /* all of it arrived */
	CHECK(epoll_wait(ep, out, 2, 1000) == 1 && out[0].data.u64 == 52);
	ssize_t taken = recvmsg(q, &m, 0);
	CHECK(taken > 0 && taken <= 100000);
	if (taken == 100000)                            /* (else some is still there) */
		CHECK(send(p, "more", 4, 0) == 4);
	CHECK(epoll_wait(ep, out, 2, 1000) == 1 && out[0].data.u64 == 52 && (out[0].events & EPOLLIN));
	close(ep);
	close(p);
	close(q);
	close(lst);
}

static void check_wakeups(void)
{
	sigset_t set;
	sigemptyset(&set);
	sigaddset(&set, SIGUSR1);
	sigaddset(&set, SIGUSR2);
	CHECK(sigprocmask(SIG_BLOCK, &set, 0) == 0);    /* the helpers inherit it */
	int sfd = signalfd(-1, &set, SFD_NONBLOCK);
	CHECK(sfd >= 0);
	struct signalfd_siginfo info;

	/* poll on the signalfd; a signal to the whole process. */
	struct later l = { 0, pthread_self(), -1 };
	pthread_t t = start_later(&l);
	struct pollfd p = { sfd, POLLIN, 0 };
	long long start = now_ms();
	CHECK(poll(&p, 1, -1) == 1 && (p.revents & POLLIN));
	long long took = now_ms() - start;
	CHECK(took >= 30 && took < 2000);
	CHECK(read(sfd, &info, sizeof info) == (ssize_t)sizeof info && info.ssi_signo == SIGUSR1);
	pthread_join(t, 0);

	/* epoll_wait on an epoll holding the signalfd; to this thread. */
	int ep = epoll_create1(0);
	CHECK(ep >= 0);
	struct epoll_event e = { .events = EPOLLIN, .data.u64 = 77 }, out[2];
	CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, sfd, &e) == 0);
	l.how = 1;
	t = start_later(&l);
	start = now_ms();
	CHECK(epoll_wait(ep, out, 2, -1) == 1 && out[0].data.u64 == 77);
	took = now_ms() - start;
	CHECK(took >= 30 && took < 2000);
	CHECK(read(sfd, &info, sizeof info) == (ssize_t)sizeof info && info.ssi_signo == SIGUSR2);
	pthread_join(t, 0);
	/* Nothing pending now: a short wait times out. */
	CHECK(epoll_wait(ep, out, 2, 30) == 0);

	/* poll on an epoll inside an epoll; a pipe written meanwhile. */
	int pipefd[2];
	CHECK(pipe(pipefd) == 0);
	int inner = epoll_create1(0), outer = epoll_create1(0);
	CHECK(inner >= 0 && outer >= 0);
	e.data.u64 = 5;
	CHECK(epoll_ctl(inner, EPOLL_CTL_ADD, pipefd[0], &e) == 0);
	e.data.u64 = 6;
	CHECK(epoll_ctl(outer, EPOLL_CTL_ADD, inner, &e) == 0);
	l.how = 2;
	l.fd = pipefd[1];
	t = start_later(&l);
	struct pollfd q = { outer, POLLIN, 0 };
	start = now_ms();
	CHECK(poll(&q, 1, -1) == 1 && (q.revents & POLLIN));
	took = now_ms() - start;
	CHECK(took >= 30 && took < 2000);
	CHECK(epoll_wait(outer, out, 2, 0) == 1 && out[0].data.u64 == 6);
	CHECK(epoll_wait(inner, out, 2, 0) == 1 && out[0].data.u64 == 5);
	pthread_join(t, 0);
	char c;
	CHECK(read(pipefd[0], &c, 1) == 1);
	CHECK(poll(&q, 1, 0) == 0);

	close(outer);
	close(inner);
	close(pipefd[0]);
	close(pipefd[1]);
	close(ep);
	close(sfd);
	CHECK(sigprocmask(SIG_UNBLOCK, &set, 0) == 0);
	check_added_while_waiting();
	check_edge_triggered();
	check_socket_engine();
	check_edges_like_linux();
	check_flags_keep_the_entry();
	check_close_meets_open();
	check_epoll_closed_while_waiting();
	check_gathered_edges();
}

/* ------------------------------------------------------------ memfd -- */

/* How many names /dev/shm holds (-1: can't list it). */
static int shm_names(void)
{
	DIR *d = opendir("/dev/shm");
	if (!d)
		return -1;
	int n = 0;
	while (readdir(d))
		n++;
	closedir(d);
	return n;
}

static void check_memfd(void)
{
	int names = shm_names();
	CHECK(names >= 0);
	int fd = memfd_create("frames", MFD_CLOEXEC);
	CHECK(fd >= 0);
	/* K246: no name in /dev/shm, not even for a moment; two are two. */
	CHECK(shm_names() == names);
	int other = memfd_create("frames", 0);
	CHECK(other >= 0);
	struct stat st_other;
	CHECK(fstat(other, &st_other) == 0 && st_other.st_size == 0);
	close(other);
	/* Seals are refused, not claimed (K246). */
	CHECK(fcntl(fd, F_GET_SEALS) == -1 && errno == EINVAL);
	CHECK(ftruncate(fd, 65536) == 0);
	struct stat st;
	CHECK(fstat(fd, &st) == 0 && st.st_size == 65536 && S_ISREG(st.st_mode));
	char *m = mmap(0, 65536, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	CHECK(m != MAP_FAILED);
	if (m != MAP_FAILED) {
		strcpy(m + 4096, "through the mapping");
		char back[32] = { 0 };
		CHECK(pread(fd, back, 19, 4096) == 19 && strcmp(back, "through the mapping") == 0);
		CHECK(pwrite(fd, "by write", 8, 100) == 8);
		CHECK(memcmp(m + 100, "by write", 8) == 0);
		munmap(m, 65536);
	}
	CHECK(memfd_create("x", 0x40) == -1 && errno == EINVAL);
	close(fd);
}

/* ------------------------------------------------ /dev/null and zero -- */

static void check_devices(const char *self)
{
	struct stat st;
	CHECK(stat("/dev/null", &st) == 0 && S_ISCHR(st.st_mode));
	int fd = open("/dev/null", O_RDWR);
	CHECK(fd >= 0);
	char buffer[64];
	CHECK(write(fd, "gone", 4) == 4);
	CHECK(read(fd, buffer, sizeof buffer) == 0);
	struct pollfd p = { fd, POLLIN | POLLOUT, 0 };
	CHECK(poll(&p, 1, 0) == 1);
	close(fd);
	fd = open("/dev/zero", O_RDONLY);
	CHECK(fd >= 0);
	memset(buffer, 7, sizeof buffer);
	CHECK(read(fd, buffer, sizeof buffer) == (ssize_t)sizeof buffer);
	int zero = 1;
	for (size_t i = 0; i < sizeof buffer; i++)
		zero &= buffer[i] == 0;
	CHECK(zero);
	close(fd);
	CHECK(open("/dev/made", O_RDWR | O_CREAT, 0600) == -1 && (errno == EACCES || errno == EPERM));

	/* A child with its output thrown away (Rust's Stdio::null). */
	posix_spawn_file_actions_t fa;
	posix_spawn_file_actions_init(&fa);
	posix_spawn_file_actions_addopen(&fa, 1, "/dev/null", O_WRONLY, 0);
	pid_t pid;
	char *argv[] = { (char *)self, "noisy", 0 };
	CHECK(posix_spawn(&pid, self, &fa, 0, argv, environ) == 0);
	int status = 0;
	CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
	posix_spawn_file_actions_destroy(&fa);
}

/* ---------------------------------------------- shm_open, two programs -- */

#define SHM_NAME "/muslevents-shm"

static int shm_child(void)
{
	int fd = shm_open(SHM_NAME, O_RDWR, 0);
	if (fd < 0)
		return 2;
	char *m = mmap(0, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (m == MAP_FAILED)
		return 3;
	if (strcmp(m, "from the parent") != 0)
		return 4;
	strcpy(m + 4096, "from the child");
	munmap(m, 8192);
	close(fd);
	return 0;
}

static void check_shm(const char *self)
{
	shm_unlink(SHM_NAME);
	int fd = shm_open(SHM_NAME, O_RDWR | O_CREAT | O_EXCL, 0600);
	CHECK(fd >= 0);
	CHECK(ftruncate(fd, 8192) == 0);
	char *m = mmap(0, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	CHECK(m != MAP_FAILED);
	if (m == MAP_FAILED)
		return;
	strcpy(m, "from the parent");
	CHECK(shm_open(SHM_NAME, O_RDWR | O_CREAT | O_EXCL, 0600) == -1 && errno == EEXIST);
	pid_t pid;
	char *argv[] = { (char *)self, "shm-child", 0 };
	CHECK(posix_spawn(&pid, self, 0, 0, argv, environ) == 0);
	int status = 0;
	CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status));
	CHECK(WEXITSTATUS(status) == 0);
	CHECK(strcmp(m + 4096, "from the child") == 0);
	/* The name goes while it is open and mapped; the memory stays. */
	CHECK(shm_unlink(SHM_NAME) == 0);
	CHECK(shm_open(SHM_NAME, O_RDWR, 0) == -1 && errno == ENOENT);
	CHECK(strcmp(m, "from the parent") == 0);
	munmap(m, 8192);
	close(fd);
}

/* The small-mapping arena (src/kovalen/arena.c): far more small mappings
 * than Kovalen's 1024 regions a program, unmapped and mapped again
 * zeroed, a MAP_FIXED mapping laid over some, malloc holding 40 MB in
 * small pieces, and pages given back after an mprotect (K585). */
static double now_s(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

/* Thread B of the MAP_FIXED race: small mappings in a loop, every byte
 * written (a page another thread maps over read-only would fault). */
static volatile int race_stop;
static void *arena_writer(void *arg)
{
	(void)arg;
	while (!race_stop) {
		unsigned char *n = mmap(0, 4096, PROT_READ | PROT_WRITE,
		                        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (n == MAP_FAILED)
			continue;
		memset(n, 0x33, 4096);
		munmap(n, 4096);
	}
	return 0;
}

/*
 * The arena's edges (the outside review of Rust step 1):
 *  - an mprotect of a huge range starting in the arena returns at once
 *    (the chunks are walked, not the range page by page under the lock);
 *  - a protected page that can't be made read and write again at its
 *    munmap (the program at its region cap) is never handed out
 *    protected;
 *  - MAP_FIXED over a free arena page takes it out of the arena before
 *    the kernel maps it: another thread mapping small pages meanwhile is
 *    never given it.
 */
static void check_arena_edges(void)
{
	unsigned char *a = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	CHECK(a != MAP_FAILED);
	if (a == MAP_FAILED)
		return;
	double t0 = now_s();
	CHECK(mprotect(a, 1UL << 50, PROT_READ) != 0);  /* not all mapped: refused */
	CHECK(now_s() - t0 < 2.0);
	a[0] = 1;                                       /* still read and write */
	CHECK(munmap(a, 4096) == 0);

	/* At the region cap. */
	enum { FILL = 9000 };
	static void *fill[FILL];
	unsigned char *g = mmap(0, 3 * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS,
	                        -1, 0);
	CHECK(g != MAP_FAILED && mprotect(g, 3 * 4096, PROT_NONE) == 0);
	int filled = 0;
	while (filled < FILL) {
		void *f = mmap(0, 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (f == MAP_FAILED)
			break;
		fill[filled++] = f;
	}
	CHECK(filled > 0 && filled < FILL);             /* the cap was reached */
	/* Each page alone would need a split the cap refuses. */
	CHECK(munmap(g + 4096, 4096) == 0);
	CHECK(munmap(g, 4096) == 0);
	CHECK(munmap(g + 2 * 4096, 4096) == 0);
	for (int i = 0; i < filled; i++)
		munmap(fill[i], 4096);
	/* Three chunks' worth of small mappings, each written whole: one of
	 * the three pages handed out still PROT_NONE would fault here. */
	enum { MANY = 1536 };
	static unsigned char *many[MANY];
	int got = 0;
	for (; got < MANY; got++) {
		many[got] = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS,
		                 -1, 0);
		if (many[got] == MAP_FAILED)
			break;
		memset(many[got], 0x44, 4096);
	}
	CHECK(got == MANY);
	for (int i = 0; i < got; i++)
		munmap(many[i], 4096);

	/* MAP_FIXED over a free arena page: out of the arena from then on -
	 * three chunks' worth of small mappings never include it. */
	int fd = memfd_create("over-free", 0);
	CHECK(fd >= 0 && ftruncate(fd, 4096) == 0 && pwrite(fd, "fixed", 5, 0) == 5);
	unsigned char *x = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	CHECK(x != MAP_FAILED && munmap(x, 4096) == 0);         /* a free arena page */
	CHECK(mmap(x, 4096, PROT_READ, MAP_SHARED | MAP_FIXED, fd, 0) == x);
	int never = 1;
	for (got = 0; got < MANY; got++) {
		many[got] = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS,
		                 -1, 0);
		if (many[got] == MAP_FAILED)
			break;
		never &= many[got] != x;
		if (many[got] != x)
			many[got][0] = 1;
	}
	CHECK(got == MANY && never);
	for (int i = 0; i < got; i++)
		munmap(many[i], 4096);
	CHECK(memcmp(x, "fixed", 5) == 0 && munmap(x, 4096) == 0);

	/* MAP_FIXED over the program's own arena pages while another thread
	 * maps and unmaps small pages all the while: the arena's books stay
	 * right (that thread is never handed such a page; its munmap goes
	 * to the kernel). (A page the program does not own - a free one -
	 * may of course be taken by another thread before the MAP_FIXED:
	 * the program's own race. The arena marks pages before the kernel
	 * maps, so none is handed out after the call began.) */
	pthread_t writer;
	race_stop = 0;
	CHECK(pthread_create(&writer, 0, arena_writer, 0) == 0);
	int ok = 1;
	for (int round = 0; ok && round < 2000; round++) {
		unsigned char *y = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS,
		                        -1, 0);
		if (y == MAP_FAILED ||
		    mmap(y, 4096, PROT_READ, MAP_SHARED | MAP_FIXED, fd, 0) != y) {
			ok = 0;
			break;
		}
		ok = memcmp(y, "fixed", 5) == 0 && munmap(y, 4096) == 0;
	}
	race_stop = 1;
	pthread_join(writer, 0);
	close(fd);
	CHECK(ok);
}

/* K586: only MAP_STACK asks for memory promised as it is touched.
 * 1 GiB is far more than the 256 MiB test machine can promise, and
 * within what one program may map at all (PROCESS_MAPPED_LIMIT_PAGES,
 * eight times its memory limit, which also bounds on-touch mappings, as
 * address space set aside): as a stack it is
 * mapped (pages promised one by one; one touched here), with
 * MAP_NORESERVE it is ordinary memory, promised whole at the mmap, and
 * so refused there (everything but stacks stays no-overcommit). */
static void check_stack_and_noreserve(void)
{
	const size_t big = 1ul << 30;
	unsigned char *s = mmap(0, big, PROT_READ | PROT_WRITE,
	                        MAP_PRIVATE | MAP_ANONYMOUS | MAP_STACK, -1, 0);
	CHECK(s != MAP_FAILED);
	if (s != MAP_FAILED) {
		s[big - 1] = 1;
		CHECK(s[big - 1] == 1 && munmap(s, big) == 0);
	}
	errno = 0;
	void *n = mmap(0, big, PROT_READ | PROT_WRITE,
	               MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	CHECK(n == MAP_FAILED && errno == ENOMEM);
	if (n != MAP_FAILED)
		munmap(n, big);
	/* A small one is promised and works as ordinary memory. */
	unsigned char *k = mmap(0, 1 << 20, PROT_READ | PROT_WRITE,
	                        MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	CHECK(k != MAP_FAILED);
	if (k != MAP_FAILED) {
		memset(k, 7, 1 << 20);
		CHECK(k[12345] == 7 && munmap(k, 1 << 20) == 0);
	}
}

static void check_small_mappings(void)
{
	enum { COUNT = 3000 };
	static unsigned char *map[COUNT];
	int ok = 1;
	for (int i = 0; i < COUNT && ok; i++) {
		size_t len = 4096 * (1 + i % 3);
		map[i] = mmap(0, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (map[i] == MAP_FAILED) {
			ok = 0;
			break;
		}
		map[i][0] = (unsigned char)(i + 1);
		map[i][len - 1] = (unsigned char)(i + 2);
	}
	CHECK(ok);
	for (int i = 0; ok && i < COUNT; i++)
		if (map[i][0] != (unsigned char)(i + 1) ||
		    map[i][4096 * (1 + i % 3) - 1] != (unsigned char)(i + 2))
			ok = 0;
	CHECK(ok);              /* no two overlap */
	for (int i = 0; ok && i < COUNT; i += 2)
		if (munmap(map[i], 4096 * (1 + i % 3)) != 0)
			ok = 0;
	CHECK(ok);
	/* Mapped again: zeroes, never an old page's bytes. */
	for (int i = 0; ok && i < COUNT; i += 2) {
		map[i] = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (map[i] == MAP_FAILED || map[i][0] != 0 || map[i][4095] != 0)
			ok = 0;
		else
			map[i][0] = 0x5a;
	}
	CHECK(ok);
	/* A file mapped with MAP_FIXED over an arena page, then unmapped. */
	int fd = memfd_create("over", 0);
	CHECK(fd >= 0 && write(fd, "fixed", 5) == 5);
	unsigned char *at = map[1];
	CHECK(mmap(at, 4096, PROT_READ, MAP_SHARED | MAP_FIXED, fd, 0) == at);
	CHECK(memcmp(at, "fixed", 5) == 0);
	CHECK(munmap(at, 4096 * 2) == 0);
	close(fd);
	for (int i = 2; i < COUNT; i++)
		munmap(map[i], i % 2 ? 4096 * (1 + i % 3) : 4096);
	munmap(map[0], 4096);
	/* malloc: 40 MB in 64-byte pieces (about 2700 chunks' worth of
	 * mallocng groups were separate mappings before the arena). */
	enum { PIECES = 40 * 1024 * 1024 / 64 };
	void **piece = malloc(PIECES * sizeof *piece);
	CHECK(piece != 0);
	int got = 0;
	for (int i = 0; piece && i < PIECES; i++, got++)
		if ((piece[i] = malloc(48)) == 0)
			break;
		else
			memset(piece[i], i & 0xff, 48);
	CHECK(got == PIECES);
	for (int i = 0; piece && i < got; i++)
		free(piece[i]);
	free(piece);

	/* K585: a guard page made with mprotect in a small mapping (as Rust's
	 * std guards each thread's signal stack), then the whole mapping
	 * unmapped: every page handed out again is read and write, as a
	 * fresh mapping's. 600 rounds: more than the 1024 regions a program
	 * may have, if the kernel's pieces were not merged again. */
	for (int round = 0; ok && round < 600; round++) {
		unsigned char *g = mmap(0, 3 * 4096, PROT_READ | PROT_WRITE,
		                        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (g == MAP_FAILED || mprotect(g, 4096, PROT_NONE) != 0) {
			ok = 0;
			break;
		}
		g[4096] = 1;
		if (munmap(g, 3 * 4096) != 0)
			ok = 0;
		for (int k = 0; ok && k < 3; k++) {
			unsigned char *n = mmap(0, 4096, PROT_READ | PROT_WRITE,
			                        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
			if (n == MAP_FAILED) {
				ok = 0;
				break;
			}
			n[0] = 0x77;    /* faulted on a PROT_NONE page before K585 */
			ok = n[0] == 0x77 && munmap(n, 4096) == 0;
		}
	}
	CHECK(ok);
	/* An arena page made read-only and back by the program stays its own
	 * to use. */
	unsigned char *ro = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	CHECK(ro != MAP_FAILED);
	if (ro != MAP_FAILED) {
		CHECK(mprotect(ro, 4096, PROT_READ) == 0);
		CHECK(mprotect(ro, 4096, PROT_READ | PROT_WRITE) == 0);
		ro[1] = 2;
		CHECK(ro[1] == 2 && munmap(ro, 4096) == 0);
	}
	check_arena_edges();
}

int main(int argc, char **argv)
{
	if (argc > 1 && strcmp(argv[1], "shm-child") == 0)
		return shm_child();
	if (argc > 1 && strcmp(argv[1], "noisy") == 0) {
		printf("this goes to /dev/null\n");
		return fflush(stdout) == 0 ? 0 : 1;
	}
	check_eventfd();
	check_timerfd();
	check_signalfd();
	check_epoll();
	check_wakeups();
	check_memfd();
	check_devices(argv[0]);
	check_shm(argv[0]);
	check_small_mappings();
	check_stack_and_noreserve();
	if (failures == 0)
		printf("muslevents: all checks passed\n");
	return failures == 0 ? 0 : 1;
}

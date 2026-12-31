/*
 * muslthreads.c - POSIX threads on Kovalen's musl (docs/MUSL.md, Phase 2):
 * pthread_create and join on THREAD_CREATE_EX, mutexes and condition
 * variables on the futex calls (FUTEX_WAIT_NS, FUTEX_REQUEUE), detached
 * threads that free their own stacks (THREAD_EXIT_RANGE), thread-local
 * storage, cancellation (also of a thread blocked in a read), barriers,
 * semaphores, timed waits, pthread_once and thread-directed signals. A
 * stress round makes and joins many threads that hammer one mutex.
 * Robust mutexes (K234): a thread that ends holding one - returning,
 * cancelled, detached - leaves it "owner died" for the next locker, in
 * both process-private and process-shared form; priority inheritance is
 * refused with ENOSYS until the kernel has it (K808).
 * Exits 0 only if everything holds (src/proc/musl_test.c runs it).
 */
#include <errno.h>
#include <pthread.h>
#include <semaphore.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static int failures;

#define CHECK(condition)                                                      \
	do {                                                                  \
		if (!(condition)) {                                           \
			fprintf(stderr, "muslthreads: FAILED %s (line %d, errno %d)\n", \
			        #condition, __LINE__, errno);                 \
			failures++;                                           \
		}                                                             \
	} while (0)

/* ------------------------------------------------ create, join, TLS -- */

static __thread int tls_value = 7;

static void *returns_arg(void *arg)
{
	tls_value += (int)(long)arg;
	return (void *)(long)(tls_value * 2);
}

static void check_create_join(void)
{
	pthread_t t[8];
	for (long i = 0; i < 8; i++)
		CHECK(pthread_create(&t[i], NULL, returns_arg, (void *)i) == 0);
	for (long i = 0; i < 8; i++) {
		void *r = NULL;
		CHECK(pthread_join(t[i], &r) == 0);
		CHECK((long)r == (7 + i) * 2);
	}
	CHECK(tls_value == 7);          /* each thread had its own */
}

/* ------------------------------------------------------- mutex stress -- */

#define STRESS_THREADS 16
#define STRESS_ROUNDS  20000

static pthread_mutex_t counter_lock = PTHREAD_MUTEX_INITIALIZER;
static long counter;

static void *hammer(void *arg)
{
	(void)arg;
	for (int i = 0; i < STRESS_ROUNDS; i++) {
		pthread_mutex_lock(&counter_lock);
		counter++;
		if ((i & 1023) == 0)
			sched_yield();
		pthread_mutex_unlock(&counter_lock);
	}
	return NULL;
}

static void check_mutex_stress(void)
{
	for (int round = 0; round < 3; round++) {
		pthread_t t[STRESS_THREADS];
		counter = 0;
		int made = 0;
		for (int i = 0; i < STRESS_THREADS; i++)
			if (pthread_create(&t[i], NULL, hammer, NULL) == 0)
				made++;
			else
				break;
		CHECK(made == STRESS_THREADS);
		for (int i = 0; i < made; i++)
			CHECK(pthread_join(t[i], NULL) == 0);
		CHECK(counter == (long)made * STRESS_ROUNDS);
	}
}

/* -------------------------------------- condition variables, requeue -- */

static pthread_mutex_t gate_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t gate = PTHREAD_COND_INITIALIZER;
static int gate_open, waiting, passed;

static void *wait_gate(void *arg)
{
	(void)arg;
	pthread_mutex_lock(&gate_lock);
	waiting++;
	while (!gate_open)
		pthread_cond_wait(&gate, &gate_lock);
	passed++;
	pthread_mutex_unlock(&gate_lock);
	return NULL;
}

static void check_broadcast(void)
{
	pthread_t t[10];
	for (int i = 0; i < 10; i++)
		CHECK(pthread_create(&t[i], NULL, wait_gate, NULL) == 0);
	for (;;) {
		pthread_mutex_lock(&gate_lock);
		int w = waiting;
		pthread_mutex_unlock(&gate_lock);
		if (w == 10)
			break;
		usleep(1000);
	}
	pthread_mutex_lock(&gate_lock);
	gate_open = 1;
	pthread_cond_broadcast(&gate);
	pthread_mutex_unlock(&gate_lock);
	for (int i = 0; i < 10; i++)
		CHECK(pthread_join(t[i], NULL) == 0);
	CHECK(passed == 10);
}

static void check_timed_wait(void)
{
	pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
	pthread_cond_t c = PTHREAD_COND_INITIALIZER;
	struct timespec start, deadline, end;
	clock_gettime(CLOCK_REALTIME, &start);
	deadline = start;
	deadline.tv_nsec += 30 * 1000000;
	if (deadline.tv_nsec >= 1000000000) {
		deadline.tv_sec++;
		deadline.tv_nsec -= 1000000000;
	}
	pthread_mutex_lock(&m);
	int r = pthread_cond_timedwait(&c, &m, &deadline);
	pthread_mutex_unlock(&m);
	clock_gettime(CLOCK_REALTIME, &end);
	CHECK(r == ETIMEDOUT);
	long long waited = (end.tv_sec - start.tv_sec) * 1000000000LL + end.tv_nsec - start.tv_nsec;
	CHECK(waited >= 25 * 1000000LL && waited < 2000 * 1000000LL);

	/* A monotonic-clock condition variable and a timed mutex lock. */
	pthread_condattr_t ca;
	pthread_condattr_init(&ca);
	CHECK(pthread_condattr_setclock(&ca, CLOCK_MONOTONIC) == 0);
	CHECK(pthread_cond_init(&c, &ca) == 0);
	clock_gettime(CLOCK_MONOTONIC, &deadline);
	deadline.tv_nsec += 10 * 1000000;
	if (deadline.tv_nsec >= 1000000000) {
		deadline.tv_sec++;
		deadline.tv_nsec -= 1000000000;
	}
	pthread_mutex_lock(&m);
	CHECK(pthread_cond_timedwait(&c, &m, &deadline) == ETIMEDOUT);
	pthread_mutex_unlock(&m);
}

/* ---------------------------------------------------------- detached -- */

static atomic_int detached_done;

static void *detached(void *arg)
{
	(void)arg;
	atomic_fetch_add(&detached_done, 1);
	return NULL;
}

static void check_detached(void)
{
	pthread_attr_t a;
	pthread_attr_init(&a);
	pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
	/* Many: their stacks must be given back (THREAD_EXIT_RANGE), or
	 * memory would run out. */
	int made = 0;
	for (int i = 0; i < 200; i++) {
		pthread_t t;
		int r = pthread_create(&t, &a, detached, NULL);
		if (r == EAGAIN) {          /* too many at once: let some end */
			usleep(2000);
			i--;
			continue;
		}
		CHECK(r == 0);
		made++;
	}
	for (int i = 0; i < 2000 && atomic_load(&detached_done) < made; i++)
		usleep(1000);
	CHECK(atomic_load(&detached_done) == made);
}

/* ------------------------------------------------------ cancellation -- */

static int cancel_pipe[2];

static void *blocked_reader(void *arg)
{
	(void)arg;
	char c;
	for (;;)
		read(cancel_pipe[0], &c, 1);       /* a cancellation point */
	return NULL;
}

static void *sleeper(void *arg)
{
	(void)arg;
	for (;;)
		sleep(10);
	return NULL;
}

static void unlock_it(void *m)
{
	pthread_mutex_unlock(m);
}

static void *cond_waiter(void *arg)
{
	pthread_mutex_t *m = arg;
	static pthread_cond_t never = PTHREAD_COND_INITIALIZER;
	pthread_mutex_lock(m);
	pthread_cleanup_push(unlock_it, m);
	for (;;)
		pthread_cond_wait(&never, m);
	pthread_cleanup_pop(1);
	return NULL;
}

static void check_cancel(void)
{
	CHECK(pipe(cancel_pipe) == 0);
	pthread_t t;
	void *r = NULL;
	CHECK(pthread_create(&t, NULL, blocked_reader, NULL) == 0);
	usleep(20000);
	CHECK(pthread_cancel(t) == 0);
	CHECK(pthread_join(t, &r) == 0);
	CHECK(r == PTHREAD_CANCELED);

	CHECK(pthread_create(&t, NULL, sleeper, NULL) == 0);
	usleep(20000);
	CHECK(pthread_cancel(t) == 0);
	CHECK(pthread_join(t, &r) == 0);
	CHECK(r == PTHREAD_CANCELED);

	static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
	CHECK(pthread_create(&t, NULL, cond_waiter, &m) == 0);
	usleep(20000);
	CHECK(pthread_cancel(t) == 0);
	CHECK(pthread_join(t, &r) == 0);
	CHECK(r == PTHREAD_CANCELED);
	CHECK(pthread_mutex_trylock(&m) == 0);  /* the cleanup handler ran */
	pthread_mutex_unlock(&m);
	close(cancel_pipe[0]);
	close(cancel_pipe[1]);
}

/* Audit 14: a cleanup handler of a cancelled thread is no longer inside
 * the cancellation point - its blocking calls block. Before the fix the
 * layer's cancellation-point flag stayed set after the cancel was acted
 * on, so a contended pthread_mutex_lock in the handler returned at once
 * (ECANCELED from the futex wait) without the lock, and a nanosleep
 * there did not sleep. The handler locks an error-checking mutex the
 * main thread holds for 50 ms, sleeps 20 ms, and unlocks it. */
static pthread_mutex_t held;
static int handler_lock_rc = -1, handler_unlock_rc = -1;
static long handler_slept_ms = -1;

static long now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

static void lock_in_cleanup(void *arg)
{
	(void)arg;
	handler_lock_rc = pthread_mutex_lock(&held);
	long start = now_ms();
	struct timespec nap = { 0, 20 * 1000000L };
	nanosleep(&nap, NULL);
	handler_slept_ms = now_ms() - start;
	handler_unlock_rc = pthread_mutex_unlock(&held);
}

static void *reader_with_cleanup(void *arg)
{
	(void)arg;
	char c;
	pthread_cleanup_push(lock_in_cleanup, NULL);
	for (;;)
		read(cancel_pipe[0], &c, 1);
	pthread_cleanup_pop(0);
	return NULL;
}

static void check_cancel_cleanup_blocks(void)
{
	pthread_mutexattr_t a;
	pthread_mutexattr_init(&a);
	pthread_mutexattr_settype(&a, PTHREAD_MUTEX_ERRORCHECK);
	CHECK(pthread_mutex_init(&held, &a) == 0);
	pthread_mutexattr_destroy(&a);
	CHECK(pipe(cancel_pipe) == 0);
	CHECK(pthread_mutex_lock(&held) == 0);
	pthread_t t;
	void *r = NULL;
	CHECK(pthread_create(&t, NULL, reader_with_cleanup, NULL) == 0);
	usleep(20000);
	CHECK(pthread_cancel(t) == 0);
	usleep(50000);                      /* the handler waits for the lock */
	CHECK(pthread_mutex_unlock(&held) == 0);
	CHECK(pthread_join(t, &r) == 0);
	CHECK(r == PTHREAD_CANCELED);
	CHECK(handler_lock_rc == 0);        /* it got the lock ... */
	CHECK(handler_unlock_rc == 0);      /* ... and owned it */
	CHECK(handler_slept_ms >= 15);      /* its nanosleep slept */
	CHECK(pthread_mutex_trylock(&held) == 0);
	pthread_mutex_unlock(&held);
	pthread_mutex_destroy(&held);
	close(cancel_pipe[0]);
	close(cancel_pipe[1]);
}

/* ------------------------------------ barriers, semaphores, once, rw -- */

static pthread_barrier_t barrier;
static sem_t sem;
static atomic_int serial_seen, once_runs;
static pthread_once_t once = PTHREAD_ONCE_INIT;
static pthread_rwlock_t rw = PTHREAD_RWLOCK_INITIALIZER;

static void run_once(void)
{
	atomic_fetch_add(&once_runs, 1);
}

static void *meet(void *arg)
{
	(void)arg;
	pthread_once(&once, run_once);
	if (pthread_barrier_wait(&barrier) == PTHREAD_BARRIER_SERIAL_THREAD)
		atomic_fetch_add(&serial_seen, 1);
	pthread_rwlock_rdlock(&rw);
	pthread_rwlock_unlock(&rw);
	sem_post(&sem);
	return NULL;
}

static void check_sync(void)
{
	CHECK(pthread_barrier_init(&barrier, NULL, 5) == 0);
	CHECK(sem_init(&sem, 0, 0) == 0);
	pthread_t t[5];
	for (int i = 0; i < 5; i++)
		CHECK(pthread_create(&t[i], NULL, meet, NULL) == 0);
	for (int i = 0; i < 5; i++)
		CHECK(sem_wait(&sem) == 0);
	for (int i = 0; i < 5; i++)
		CHECK(pthread_join(t[i], NULL) == 0);
	CHECK(atomic_load(&serial_seen) == 1);
	CHECK(atomic_load(&once_runs) == 1);
	struct timespec ts;
	clock_gettime(CLOCK_REALTIME, &ts);
	ts.tv_nsec += 5000000;
	if (ts.tv_nsec >= 1000000000) {
		ts.tv_sec++;
		ts.tv_nsec -= 1000000000;
	}
	errno = 0;
	CHECK(sem_timedwait(&sem, &ts) == -1 && errno == ETIMEDOUT);
	pthread_barrier_destroy(&barrier);
	sem_destroy(&sem);
}

/* ------------------------------------------- thread-directed signals -- */

static volatile pthread_t usr1_thread;
static volatile int usr1_count;

static void on_usr1(int sig)
{
	(void)sig;
	usr1_thread = pthread_self();
	usr1_count++;
}

static atomic_int target_ready, target_stop;

static void *target(void *arg)
{
	(void)arg;
	atomic_store(&target_ready, 1);
	while (!atomic_load(&target_stop))
		usleep(1000);
	return NULL;
}

static void check_pthread_kill(void)
{
	signal(SIGUSR1, on_usr1);
	pthread_t t;
	CHECK(pthread_create(&t, NULL, target, NULL) == 0);
	while (!atomic_load(&target_ready))
		usleep(1000);
	CHECK(pthread_kill(t, SIGUSR1) == 0);
	for (int i = 0; i < 1000 && usr1_count == 0; i++)
		usleep(1000);
	CHECK(usr1_count == 1);
	CHECK(pthread_equal(usr1_thread, t));
	CHECK(pthread_kill(t, 0) == 0);
	atomic_store(&target_stop, 1);
	CHECK(pthread_join(t, NULL) == 0);
	signal(SIGUSR1, SIG_DFL);
}

/* ---------------------------------------------- robust mutexes (K234) -- */

static void *lock_and_return(void *m)
{
	pthread_mutex_lock(m);
	return NULL;                    /* ends holding it */
}

static sem_t robust_held;

static void *lock_post_and_return(void *m)
{
	pthread_mutex_lock(m);
	sem_post(&robust_held);
	return NULL;                    /* ends holding it */
}

static void *lock_and_wait(void *arg)
{
	void **a = arg;
	pthread_mutex_lock(a[0]);
	pthread_barrier_wait(a[1]);
	for (;;)
		pause();                /* cancelled here, holding it */
	return NULL;
}

static void check_robust_one(int pshared)
{
	pthread_mutexattr_t a;
	pthread_mutex_t m;
	pthread_t t;
	CHECK(pthread_mutexattr_init(&a) == 0);
	CHECK(pthread_mutexattr_setrobust(&a, PTHREAD_MUTEX_ROBUST) == 0);
	int robust = -1;
	CHECK(pthread_mutexattr_getrobust(&a, &robust) == 0 && robust == PTHREAD_MUTEX_ROBUST);
	if (pshared)
		CHECK(pthread_mutexattr_setpshared(&a, PTHREAD_PROCESS_SHARED) == 0);
	/* The owner returns: the next lock says so; left inconsistent, it
	 * becomes unusable. */
	CHECK(pthread_mutex_init(&m, &a) == 0);
	CHECK(pthread_create(&t, NULL, lock_and_return, &m) == 0);
	CHECK(pthread_join(t, NULL) == 0);
	CHECK(pthread_mutex_lock(&m) == EOWNERDEAD);
	CHECK(pthread_mutex_unlock(&m) == 0);
	CHECK(pthread_mutex_lock(&m) == ENOTRECOVERABLE);
	CHECK(pthread_mutex_destroy(&m) == 0);
	/* Made consistent: an ordinary mutex again. */
	CHECK(pthread_mutex_init(&m, &a) == 0);
	CHECK(pthread_create(&t, NULL, lock_and_return, &m) == 0);
	CHECK(pthread_join(t, NULL) == 0);
	CHECK(pthread_mutex_trylock(&m) == EOWNERDEAD);
	CHECK(pthread_mutex_consistent(&m) == 0);
	CHECK(pthread_mutex_unlock(&m) == 0);
	CHECK(pthread_mutex_lock(&m) == 0);
	CHECK(pthread_mutex_unlock(&m) == 0);
	CHECK(pthread_mutex_destroy(&m) == 0);
	/* A waiter is woken when the owner is cancelled holding it. */
	pthread_barrier_t b;
	CHECK(pthread_barrier_init(&b, NULL, 2) == 0);
	CHECK(pthread_mutex_init(&m, &a) == 0);
	CHECK(pthread_create(&t, NULL, lock_and_wait, (void *[]){ &m, &b }) == 0);
	pthread_barrier_wait(&b);
	CHECK(pthread_cancel(t) == 0);
	CHECK(pthread_mutex_lock(&m) == EOWNERDEAD);    /* waits until it ends */
	CHECK(pthread_join(t, NULL) == 0);
	CHECK(pthread_mutex_consistent(&m) == 0);
	CHECK(pthread_mutex_unlock(&m) == 0);
	CHECK(pthread_mutex_destroy(&m) == 0);
	CHECK(pthread_barrier_destroy(&b) == 0);
	/* Priority inheritance needs the kernel's (K808): refused cleanly. */
	CHECK(pthread_mutexattr_setprotocol(&a, PTHREAD_PRIO_INHERIT) == ENOSYS);
	CHECK(pthread_mutexattr_destroy(&a) == 0);
}

static void check_robust(void)
{
	check_robust_one(0);
	check_robust_one(1);
	/* A detached thread ending with one held (its list is walked before
	 * its stack goes). */
	pthread_mutexattr_t a;
	pthread_mutex_t m;
	pthread_attr_t ta;
	pthread_t t;
	CHECK(pthread_mutexattr_init(&a) == 0);
	CHECK(pthread_mutexattr_setrobust(&a, PTHREAD_MUTEX_ROBUST) == 0);
	CHECK(pthread_mutex_init(&m, &a) == 0);
	CHECK(pthread_attr_init(&ta) == 0);
	CHECK(pthread_attr_setdetachstate(&ta, PTHREAD_CREATE_DETACHED) == 0);
	CHECK(sem_init(&robust_held, 0, 0) == 0);
	CHECK(pthread_create(&t, &ta, lock_post_and_return, &m) == 0);
	CHECK(sem_wait(&robust_held) == 0);     /* it holds it now */
	int r;
	struct timespec pause_ = { 0, 2000000 };
	for (int i = 0; i < 1000 && (r = pthread_mutex_trylock(&m)) == EBUSY; i++)
		nanosleep(&pause_, NULL);
	sem_destroy(&robust_held);
	CHECK(r == EOWNERDEAD);
	CHECK(pthread_mutex_consistent(&m) == 0);
	CHECK(pthread_mutex_unlock(&m) == 0);
	CHECK(pthread_mutex_destroy(&m) == 0);
	pthread_attr_destroy(&ta);
	pthread_mutexattr_destroy(&a);
}

int main(void)
{
	check_create_join();
	check_mutex_stress();
	check_broadcast();
	check_timed_wait();
	check_detached();
	check_cancel();
	check_cancel_cleanup_blocks();
	check_sync();
	check_pthread_kill();
	check_robust();
	if (failures == 0)
		printf("muslthreads: all checks passed\n");
	return failures == 0 ? 0 : 1;
}

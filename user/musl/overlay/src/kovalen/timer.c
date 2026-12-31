/*
 * timer.c - alarm, setitimer and POSIX timers (timer_create...).
 *
 * Kovalen's kernel has no timers that send signals. The layer keeps a
 * table of them and one helper thread - a bare kernel thread
 * (THREAD_CREATE, no TLS of its own, every signal blocked: it never runs
 * program code) - that sleeps on a futex until the earliest deadline, then sends
 * each timer's signal (SIGNAL_SEND to the process, or SIGNAL_SEND_THREAD
 * for musl's SIGEV_THREAD_ID) and re-arms the periodic ones. A change to
 * the table wakes it. The thread is made on the first timer and lives as
 * long as the program.
 *
 * Deadlines are on the monotonic clock: an absolute CLOCK_REALTIME time
 * is converted when it is set (a clock change afterwards is not followed:
 * the kernel tells nobody that the wall clock stepped; debt K241).
 * ITIMER_VIRTUAL and ITIMER_PROF (CPU time) are not kept: -EINVAL.
 *
 * OVERRUNS (K241), as POSIX has them for timer_create's timers: while a
 * timer's signal is sent and not yet taken (`queued`), further
 * expirations send nothing and are counted instead; the count goes to
 * the one signal when it is taken (si_overrun, and timer_getoverrun
 * from then on). The signal goes with a value (SIGNAL_SEND_VALUE) that
 * names the timer - TIMER_MAGIC, the slot and its generation - so the
 * signal code (signal.c: fill_siginfo -> __kv_timer_taken) knows which
 * timer it was when a handler or a sigwait takes it, and fills in
 * SI_TIMER, si_timerid, si_overrun and the sigevent's value. A signal
 * that will be thrown away (its action ignores it) is never `queued`,
 * one thrown away later (the action changed: __kv_timer_signal_dropped)
 * is forgotten, and a process-wide one the helper no longer sees
 * pending was taken some other way: a timer can't stay silent.
 */
#include "kovalen_impl.h"

#define TIMERS 32               /* 0: setitimer/alarm; 1..: timer_create */
#define NS 1000000000ull

struct timer {
	int used;
	int signo;
	long thread;                /* 0: the process; else SIGNAL_SEND_THREAD */
	unsigned long long deadline;    /* monotonic ns; 0: disarmed */
	unsigned long long interval;
	int obj;                    /* a timerfd's object + 1 (events.c), or 0 */
	unsigned gen;               /* bumped by timer_create (TIMER_MAGIC) */
	int queued;                 /* its signal sent, not yet taken */
	unsigned long long overrun; /* expirations since that signal was sent */
	int last_overrun;           /* what the last signal taken carried */
	unsigned long value;        /* the sigevent's value (si_value) */
};

/* The value a timer's signal carries: "KVTM", the generation, the slot. */
#define TIMER_MAGIC 0x4b56544dull
#define TIMER_VALUE(i) (TIMER_MAGIC << 32 | (unsigned long long)(timers[i].gen & 0xffffff) << 8 | \
                        (unsigned long long)(i))
#define OVERRUN_MAX 0x7fffffff      /* DELAYTIMER_MAX: the count stops there */

static struct timer timers[TIMERS];
static int table_lock;
static unsigned wake_word;      /* the helper's futex */
static int helper_state;        /* 0 none, 1 starting, 2 running */

static void lock(uint64_t *saved)
{
	/* No signal handler of this thread may take the lock meanwhile. */
	uint64_t all = ~0ull;
	KV4(SYS_SIGNAL, SIGNAL_MASK, SIGNAL_BLOCK, &all, saved);
	while (__atomic_exchange_n(&table_lock, 1, __ATOMIC_ACQUIRE))
		KV0(SYS_YIELD);
}

static void unlock(const uint64_t *saved)
{
	__atomic_store_n(&table_lock, 0, __ATOMIC_RELEASE);
	KV4(SYS_SIGNAL, SIGNAL_MASK, SIGNAL_SETMASK, saved, 0);
}

static void poke(void)
{
	__atomic_add_fetch(&wake_word, 1, __ATOMIC_RELEASE);
	KV3(SYS_FUTEX, FUTEX_WAKE, &wake_word, 1);
}

static void helper(void *unused)
{
	(void)unused;
	long pid = KV0(SYS_GETPID);
	for (;;) {
		unsigned seen = __atomic_load_n(&wake_word, __ATOMIC_ACQUIRE);
		unsigned long long now = __kv_monotonic_ns(), next = 0;
		int fire[TIMERS], fire_obj[TIMERS], fire_slot[TIMERS], fire_count = 0;
		long fire_thread[TIMERS];
		unsigned long long fire_periods[TIMERS], fire_value[TIMERS];
		/* Which signals are pending for the program now (the helper's
		 * own are none: it blocks all and is never sent one). */
		uint64_t pending = 0;
		KV2(SYS_SIGNAL, SIGNAL_PENDING, &pending);
		while (__atomic_exchange_n(&table_lock, 1, __ATOMIC_ACQUIRE))
			KV0(SYS_YIELD);
		for (int i = 0; i < TIMERS; i++) {
			struct timer *t = &timers[i];
			if (!t->used || t->deadline == 0)
				continue;
			if (t->deadline <= now) {
				unsigned long long periods = 1;
				fire[fire_count] = t->signo;
				fire_obj[fire_count] = t->obj;
				fire_thread[fire_count] = t->thread;
				fire_slot[fire_count] = i;
				fire_value[fire_count] = 0;
				if (t->interval) {
					/* Skipped periods: overruns for a signal,
					 * expirations for a timerfd. */
					unsigned long long late = now - t->deadline;
					periods = late / t->interval + 1;
					t->deadline += periods * t->interval;
				} else {
					t->deadline = 0;
				}
				fire_periods[fire_count] = periods;
				/* A timer_create timer's signal (not alarm's, not a
				 * timerfd's): one at a time, the rest counted. */
				if (i > 0 && !t->obj && t->signo) {
					/* Taken without the helper seeing it (a
					 * process-wide one no longer pending): free. */
					if (t->queued && !t->thread &&
					    !(pending & SIGNAL_BIT(t->signo)))
						t->queued = 0;
					if (t->queued) {
						t->overrun += periods;
						if (t->overrun > OVERRUN_MAX)
							t->overrun = OVERRUN_MAX;
						fire[fire_count] = 0;   /* nothing sent */
					} else {
						t->overrun = periods - 1;
						if (t->overrun > OVERRUN_MAX)
							t->overrun = OVERRUN_MAX;
						/* Thrown away when sent: never taken. */
						t->queued = !__kv_signal_discarded(t->signo);
						fire_value[fire_count] = TIMER_VALUE(i);
					}
				}
				fire_count++;
			}
			if (t->deadline && (next == 0 || t->deadline < next))
				next = t->deadline;
		}
		__atomic_store_n(&table_lock, 0, __ATOMIC_RELEASE);
		for (int i = 0; i < fire_count; i++) {
			if (fire_obj[i]) {
				__kv_timerfd_fired(fire_obj[i] - 1, fire_periods[i]);
				continue;
			}
			if (fire[i] == 0)
				continue;       /* SIGEV_NONE, or counted as an overrun */
			long r;
			if (fire_value[i] && fire_thread[i])
				r = KV4(SYS_SIGNAL, SIGNAL_SEND_THREAD_VALUE, fire_thread[i], fire[i],
				        fire_value[i]);
			else if (fire_value[i])
				r = KV4(SYS_SIGNAL, SIGNAL_SEND_VALUE, pid, fire[i], fire_value[i]);
			else if (fire_thread[i])
				r = KV3(SYS_SIGNAL, SIGNAL_SEND_THREAD, fire_thread[i], fire[i]);
			else
				r = KV3(SYS_SIGNAL, SIGNAL_SEND, pid, fire[i]);
			if (r < 0 && fire_value[i]) {
				/* Not sent (the thread is gone): nothing to wait for. */
				while (__atomic_exchange_n(&table_lock, 1, __ATOMIC_ACQUIRE))
					KV0(SYS_YIELD);
				int k = fire_slot[i];
				if (timers[k].used && TIMER_VALUE(k) == fire_value[i])
					timers[k].queued = 0;
				__atomic_store_n(&table_lock, 0, __ATOMIC_RELEASE);
			}
		}
		if (fire_count)
			continue;       /* look again: time went on */
		KV5(SYS_FUTEX, FUTEX_WAIT_NS, &wake_word, seen,
		    next ? next : TIMEOUT_FOREVER,
		    next ? (unsigned long long)FUTEX_NS_ABSOLUTE << 32 : 0);
	}
}

/*
 * The helper's thread pointer. It uses no TLS variable, but the layer is
 * built with -fstack-protector-strong (audit 14), and a protected
 * function reads its canary at %fs:0x28 - with no FS base at all the
 * helper died on its first protected frame (a NULL read at 0x28), and
 * with it every program that used alarm, a POSIX timer or a timerfd
 * (found by the fresh review's test runs). So it gets a block of its own
 * laid out as musl's thread header begins: the self pointer at 0, the
 * process's canary at 0x28 (copied from the starting thread's).
 */
static uint64_t helper_tcb[8] __attribute__((aligned(64)));

static long start_helper(void)
{
	int s = 0;
	if (__atomic_load_n(&helper_state, __ATOMIC_ACQUIRE) == 2)
		return 0;
	if (!__atomic_compare_exchange_n(&helper_state, &s, 1, 0, __ATOMIC_ACQUIRE,
	                                  __ATOMIC_ACQUIRE)) {
		while (__atomic_load_n(&helper_state, __ATOMIC_ACQUIRE) != 2) {
			if (__atomic_load_n(&helper_state, __ATOMIC_ACQUIRE) == 0)
				return start_helper();
			KV0(SYS_YIELD);
		}
		return 0;
	}
	const unsigned long size = 16384;
	long stack = KV1(SYS_MEMORY_MAP, size);
	if (stack < 0) {
		__atomic_store_n(&helper_state, 0, __ATOMIC_RELEASE);
		return -KE_AGAIN;
	}
	/* It starts with our mask: everything blocked, so it never runs a
	 * handler (it has no TLS for one). */
	uint64_t all = ~0ull, saved;
	KV4(SYS_SIGNAL, SIGNAL_MASK, SIGNAL_BLOCK, &all, &saved);
	uint64_t canary;
	__asm__ volatile("mov %%fs:0x28, %0" : "=r"(canary));
	helper_tcb[0] = (uint64_t)(unsigned long)helper_tcb;
	helper_tcb[5] = canary;                 /* offset 0x28 */
	struct thread_create request = {
		.entry = (uint64_t)(unsigned long)helper,
		.stack_top = (uint64_t)stack + size,
		.tls = (uint64_t)(unsigned long)helper_tcb,
	};
	long id = KV2(SYS_THREAD, THREAD_CREATE_EX, &request);
	KV4(SYS_SIGNAL, SIGNAL_MASK, SIGNAL_SETMASK, &saved, 0);
	if (id < 0) {
		KV1(SYS_MEMORY_UNMAP, stack);
		__atomic_store_n(&helper_state, 0, __ATOMIC_RELEASE);
		return -KE_AGAIN;
	}
	__atomic_store_n(&helper_state, 2, __ATOMIC_RELEASE);
	return 0;
}

/* ------------------------------------------------- times and values -- */

struct kv_timespec {
	long sec, nsec;
};

struct kv_itimerspec {
	struct kv_timespec interval, value;
};

struct kv_timeval {
	long sec, usec;
};

struct kv_itimerval {
	struct kv_timeval interval, value;
};

static int ts_ok(const struct kv_timespec *t)
{
	return t->sec >= 0 && t->nsec >= 0 && t->nsec < 1000000000L;
}

static unsigned long long ts_ns(const struct kv_timespec *t)
{
	if ((unsigned long)t->sec > 1000000000000ul)
		return 1000000000000ull * NS;  /* far enough */
	return (unsigned long long)t->sec * NS + (unsigned long long)t->nsec;
}

static void ns_ts(unsigned long long ns, struct kv_timespec *t)
{
	t->sec = (long)(ns / NS);
	t->nsec = (long)(ns % NS);
}

/* What is left of timer i, and its interval (table locked). */
static void current(int i, struct kv_itimerspec *out)
{
	unsigned long long now = __kv_monotonic_ns(), left = 0;
	if (timers[i].deadline)
		left = timers[i].deadline > now ? timers[i].deadline - now : 1;
	ns_ts(left, &out->value);
	ns_ts(timers[i].interval, &out->interval);
}

/* Arm (value 0: disarm) timer i; absolute on `clock` if abs. */
static long arm(int i, const struct kv_itimerspec *v, int abs, long clock, struct kv_itimerspec *old)
{
	if (!ts_ok(&v->value) || !ts_ok(&v->interval))
		return -KE_INVAL;
	long r = start_helper();
	if (r < 0)
		return r;
	unsigned long long value = ts_ns(&v->value), deadline = 0;
	unsigned long long now = __kv_monotonic_ns();
	if (value) {
		if (abs) {
			unsigned long long base = 0;
			if (clock == 0) {   /* CLOCK_REALTIME: as a time from now */
				uint64_t real = 0;
				KV3(SYS_CLOCK, CLOCK_OP_GET, CLOCK_ID_REALTIME, &real);
				base = now;
				deadline = value > real ? base + (value - real) : now;
			} else {
				deadline = value;
			}
		} else {
			deadline = now + value;
		}
		if (deadline == 0)
			deadline = 1;
	}
	uint64_t saved;
	lock(&saved);
	if (old)
		current(i, old);
	timers[i].deadline = deadline;
	timers[i].interval = ts_ns(&v->interval);
	unlock(&saved);
	poke();
	return 0;
}

/* ------------------------------------------------------- setitimer -- */

static void timer0_init(void)
{
	timers[0].used = 1;
	timers[0].signo = SIGALRM;
	timers[0].thread = 0;
}

hidden long __kv_setitimer(long which, const void *value_in, void *old_out)
{
	if (which != 0)             /* ITIMER_REAL only */
		return -KE_INVAL;
	const struct kv_itimerval *v = value_in;
	struct kv_itimerspec spec = {
		{ v->interval.sec, v->interval.usec * 1000 },
		{ v->value.sec, v->value.usec * 1000 },
	};
	if (v->interval.usec < 0 || v->interval.usec >= 1000000 ||
	    v->value.usec < 0 || v->value.usec >= 1000000)
		return -KE_INVAL;
	timer0_init();
	struct kv_itimerspec old;
	long r = arm(0, &spec, 0, 1, &old);
	if (r < 0)
		return r;
	if (old_out) {
		struct kv_itimerval *o = old_out;
		o->interval.sec = old.interval.sec;
		o->interval.usec = old.interval.nsec / 1000;
		o->value.sec = old.value.sec;
		o->value.usec = (old.value.nsec + 999) / 1000;
		if (o->value.usec == 1000000) {
			o->value.sec++;
			o->value.usec = 0;
		}
	}
	return 0;
}

hidden long __kv_getitimer(long which, void *value_out)
{
	if (which != 0)
		return -KE_INVAL;
	struct kv_itimerspec cur;
	uint64_t saved;
	lock(&saved);
	current(0, &cur);
	unlock(&saved);
	struct kv_itimerval *o = value_out;
	o->interval.sec = cur.interval.sec;
	o->interval.usec = cur.interval.nsec / 1000;
	o->value.sec = cur.value.sec;
	o->value.usec = (cur.value.nsec + 999) / 1000;
	return 0;
}

hidden long __kv_alarm(long seconds)
{
	struct kv_itimerval v = { { 0, 0 }, { seconds, 0 } }, old;
	long r = __kv_setitimer(0, &v, &old);
	if (r < 0)
		return r;
	return old.value.sec + (old.value.usec >= 500000 || (old.value.sec == 0 && old.value.usec));
}

/* ------------------------------------------------------- timer_create -- */

/* Linux's struct sigevent (the parts used). */
struct kv_sigevent {
	union { int i; void *p; } value;
	int signo;
	int notify;
	int tid;                    /* SIGEV_THREAD_ID */
};

#define L_SIGEV_SIGNAL    0
#define L_SIGEV_NONE      1
#define L_SIGEV_THREAD    2
#define L_SIGEV_THREAD_ID 4

hidden long __kv_timer_create(long clock, void *sev_in, int *id)
{
	if (clock != 0 && clock != 1 && clock != 7 && clock != 4 && clock != 6 && clock != 5)
		return -KE_INVAL;       /* CPU-time clocks: not kept */
	const struct kv_sigevent *sev = sev_in;
	int signo = SIGALRM;
	long thread = 0;
	unsigned long value = 0;
	int value_given = 0;
	if (sev) {
		__builtin_memcpy(&value, &sev->value, sizeof value);
		value_given = 1;
		switch (sev->notify) {
		case L_SIGEV_NONE:      signo = 0; break;
		case L_SIGEV_SIGNAL:    signo = sev->signo; break;
		case L_SIGEV_THREAD_ID: signo = sev->signo; thread = sev->tid; break;
		default:                return -KE_INVAL;   /* SIGEV_THREAD: musl's own */
		}
		if (signo < 0 || signo > SIGNAL_MAX || (sev->notify != L_SIGEV_NONE && signo == 0))
			return -KE_INVAL;
	}
	uint64_t saved;
	lock(&saved);
	for (int i = 1; i < TIMERS; i++) {
		if (!timers[i].used) {
			timers[i].used = 1;
			timers[i].signo = signo;
			timers[i].thread = thread;
			timers[i].obj = 0;
			timers[i].deadline = 0;
			timers[i].interval = 0;
			timers[i].used |= (clock == 0) ? 2 : 0;     /* realtime */
			timers[i].gen++;
			timers[i].queued = 0;
			timers[i].overrun = 0;
			timers[i].last_overrun = 0;
			/* No sigevent: si_value is the timer's id, as Linux. */
			timers[i].value = value_given ? value : (unsigned long)i;
			unlock(&saved);
			*id = i;
			return 0;
		}
	}
	unlock(&saved);
	return -KE_AGAIN;
}

static int valid(long id)
{
	return id >= 1 && id < TIMERS && timers[id].used && !timers[id].obj;
}

hidden long __kv_timer_settime(long id, long flags, const void *value, void *old)
{
	if (!valid(id))
		return -KE_INVAL;
	long clock = (timers[id].used & 2) ? 0 : 1;
	return arm((int)id, value, flags & 1 /* TIMER_ABSTIME */, clock, old);
}

hidden long __kv_timer_gettime(long id, void *value)
{
	if (!valid(id))
		return -KE_INVAL;
	uint64_t saved;
	lock(&saved);
	current((int)id, value);
	unlock(&saved);
	return 0;
}

hidden long __kv_timer_getoverrun(long id)
{
	if (!valid(id))
		return -KE_INVAL;
	return __atomic_load_n(&timers[id].last_overrun, __ATOMIC_ACQUIRE);
}

/*
 * A timer's signal taken (signal.c, for a handler or a sigwait): which
 * timer `value` names, its overrun count handed over, the timer free to
 * send again. Fills the Linux siginfo's timer part: si_timerid (+16),
 * si_overrun (+20), si_value (+24). 0, or -1 if `value` names no live
 * timer (then nothing is filled).
 */
hidden int __kv_timer_taken(int sig, unsigned long long value, void *siginfo)
{
	if ((value >> 32) != TIMER_MAGIC)
		return -1;
	int i = (int)(value & 0xff);
	if (i < 1 || i >= TIMERS)
		return -1;
	uint64_t saved;
	lock(&saved);
	struct timer *t = &timers[i];
	int found = t->used && !t->obj && t->signo == sig && TIMER_VALUE(i) == value;
	int overrun = 0;
	unsigned long sigval = 0;
	if (found) {
		overrun = (int)t->overrun;
		sigval = t->value;
		t->overrun = 0;
		t->queued = 0;
		__atomic_store_n(&t->last_overrun, overrun, __ATOMIC_RELEASE);
	}
	unlock(&saved);
	if (!found)
		return -1;
	char *si = siginfo;
	int id = i;
	__builtin_memcpy(si + 16, &id, 4);
	__builtin_memcpy(si + 20, &overrun, 4);
	__builtin_memcpy(si + 24, &sigval, 8);
	return 0;
}

/* Signal `sig` thrown away now (its action set to ignore it), or taken
 * without a timer's value (the kernel had no queue record left for one
 * sent to a thread, abi/signal.h QUEUING): the timers that sent it wait
 * for nothing - a count lost at worst, never a timer that stays silent.
 * Cheap when no timer waits on `sig` (looked at without the lock). */
hidden void __kv_timer_signal_dropped(int sig)
{
	int any = 0;
	for (int i = 1; i < TIMERS && !any; i++)
		any = __atomic_load_n(&timers[i].queued, __ATOMIC_RELAXED) &&
		      __atomic_load_n(&timers[i].signo, __ATOMIC_RELAXED) == sig;
	if (!any)
		return;
	uint64_t saved;
	lock(&saved);
	for (int i = 1; i < TIMERS; i++)
		if (timers[i].used && timers[i].signo == sig)
			timers[i].queued = 0;
	unlock(&saved);
}

hidden long __kv_timer_delete(long id)
{
	if (!valid(id))
		return -KE_INVAL;
	uint64_t saved;
	lock(&saved);
	timers[id].used = 0;
	timers[id].deadline = 0;
	timers[id].queued = 0;
	timers[id].gen++;           /* a signal still on its way names nothing */
	unlock(&saved);
	poke();
	return 0;
}

/* ------------------------------------------------- timerfd (events.c) -- */

hidden long __kv_timer_fd_create(long clock, int obj)
{
	uint64_t saved;
	lock(&saved);
	for (int i = 1; i < TIMERS; i++) {
		if (!timers[i].used) {
			timers[i].used = 1 | (clock == 0 ? 2 : 0);
			timers[i].signo = 0;
			timers[i].thread = 0;
			timers[i].obj = obj + 1;
			timers[i].deadline = 0;
			timers[i].interval = 0;
			unlock(&saved);
			return i;
		}
	}
	unlock(&saved);
	return -KE_MFILE;
}

hidden long __kv_timer_fd_arm(int slot, long flags, const void *value, void *old)
{
	long clock = (timers[slot].used & 2) ? 0 : 1;
	return arm(slot, value, flags & 1 /* TFD_TIMER_ABSTIME */, clock, old);
}

hidden long __kv_timer_fd_get(int slot, void *value)
{
	uint64_t saved;
	lock(&saved);
	current(slot, value);
	unlock(&saved);
	return 0;
}

hidden void __kv_timer_fd_delete(int slot)
{
	uint64_t saved;
	lock(&saved);
	timers[slot].used = 0;
	timers[slot].obj = 0;
	timers[slot].deadline = 0;
	unlock(&saved);
	poke();
}

/*
 * time.c - clocks, sleeps and random bytes on Kovalen's SYS_CLOCK
 * (abi/clock.h, whose clock numbers are Linux's first four) and
 * SOCKET_RANDOM.
 */
#include "kovalen_impl.h"

struct kv_timespec {
	long tv_sec;
	long tv_nsec;
};

#define NS 1000000000L

/* Linux's clock id to Kovalen's, or -1. */
static long kovalen_clock(long clock)
{
	switch (clock) {
	case 0:                 /* CLOCK_REALTIME          */
	case 5:                 /* CLOCK_REALTIME_COARSE   */
		return CLOCK_ID_REALTIME;
	case 1:                 /* CLOCK_MONOTONIC         */
	case 4:                 /* CLOCK_MONOTONIC_RAW (Kovalen's monotonic is never slewed) */
	case 6:                 /* CLOCK_MONOTONIC_COARSE  */
	case 7:                 /* CLOCK_BOOTTIME (Kovalen does not suspend yet) */
		return CLOCK_ID_MONOTONIC;
	case 2:                 /* CLOCK_PROCESS_CPUTIME_ID */
		return CLOCK_ID_PROCESS_CPU;
	case 3:                 /* CLOCK_THREAD_CPUTIME_ID  */
		return CLOCK_ID_THREAD_CPU;
	default:
		return -1;          /* alarms, TAI, other programs' CPU clocks */
	}
}

hidden long __kv_clock_gettime(long clock, void *ts_out)
{
	long id = kovalen_clock(clock);
	if (id < 0)
		return -KE_INVAL;
	uint64_t ns;
	long r = __kv_raw5(KV_SYS_CLOCK, KV_CLOCK_OP_GET, id, (long)&ns, 0, 0);
	if (r < 0)
		return __kv_err(r);
	struct kv_timespec *ts = ts_out;
	ts->tv_sec = (long)(ns / NS);
	ts->tv_nsec = (long)(ns % NS);
	return 0;
}

hidden unsigned long long __kv_monotonic_ns(void)
{
	uint64_t ns = 0;
	KV3(SYS_CLOCK, CLOCK_OP_GET, CLOCK_ID_MONOTONIC, &ns);
	return ns;
}

hidden long __kv_clock_getres(long clock, void *ts_out)
{
	long id = kovalen_clock(clock);
	if (id < 0)
		return -KE_INVAL;
	uint64_t ns;
	long r = KV3(SYS_CLOCK, CLOCK_OP_RESOLUTION, id, &ns);
	if (r < 0)
		return __kv_err(r);
	if (ts_out) {
		struct kv_timespec *ts = ts_out;
		ts->tv_sec = (long)(ns / NS);
		ts->tv_nsec = (long)(ns % NS);
	}
	return 0;
}

/* A timespec as nanoseconds (saturated), or -EINVAL. */
static long to_ns(const struct kv_timespec *t, uint64_t *out)
{
	if (t->tv_nsec < 0 || t->tv_nsec >= NS)
		return -KE_INVAL;
	if (t->tv_sec < 0) {
		*out = 0;
		return 1;           /* in the past */
	}
	if ((uint64_t)t->tv_sec > (UINT64_MAX - 2 * (uint64_t)NS) / (uint64_t)NS)
		*out = UINT64_MAX - 2;      /* "until the program is ended" */
	else
		*out = (uint64_t)t->tv_sec * (uint64_t)NS + (uint64_t)t->tv_nsec;
	return 0;
}

static void from_ns(uint64_t ns, void *out)
{
	struct kv_timespec *t = out;
	t->tv_sec = (long)(ns / NS);
	t->tv_nsec = (long)(ns % NS);
}

hidden long __kv_clock_nanosleep(long clock, long flags, const void *request, void *remaining)
{
	if (flags & ~1L)
		return -KE_INVAL;
	long id = kovalen_clock(clock);
	if (id == CLOCK_ID_PROCESS_CPU)
		return -KE_OPNOTSUPP;
	if (id != CLOCK_ID_REALTIME && id != CLOCK_ID_MONOTONIC)
		return -KE_INVAL;
	uint64_t ns;
	long past = to_ns(request, &ns);
	if (past < 0)
		return past;
	if (past && (flags & 1))
		return 0;           /* an absolute moment before 1970 */
	uint64_t left = 0;
	int relative = !(flags & 1);
	long r = KVB5(SYS_CLOCK, CLOCK_OP_SLEEP, id, relative ? 0 : CLOCK_SLEEP_ABSOLUTE, ns,
	             relative && remaining ? &left : 0);
	if (r == -KE_INTR && relative && remaining)
		from_ns(left, remaining);
	return __kv_err(r);
}

hidden long __kv_nanosleep(const void *request, void *remaining)
{
	uint64_t ns, left = 0;
	long past = to_ns(request, &ns);
	if (past < 0)
		return past;
	if (past)
		return -KE_INVAL;   /* a negative duration */
	long r = KVB5(SYS_CLOCK, CLOCK_OP_SLEEP, CLOCK_ID_MONOTONIC, 0, ns,
	             remaining ? &left : 0);
	if (r == -KE_INTR && remaining)
		from_ns(left, remaining);
	return __kv_err(r);
}

#define GRND_NONBLOCK_FLAG 1L        /* <sys/random.h>'s values */

hidden long __kv_getrandom(void *buffer, long size, long flags)
{
	if (flags & ~7L)        /* GRND_NONBLOCK, GRND_RANDOM, GRND_INSECURE */
		return -KE_INVAL;
	if ((flags & 6L) == 6L) /* GRND_RANDOM | GRND_INSECURE: EINVAL, as Linux */
		return -KE_INVAL;
	if (size < 0)
		return -KE_INVAL;
	/* Kovalen's generator never runs dry once it is seeded. Until then
	 * SOCKET_RANDOM waits up to a second and gives -EAGAIN (abi/socket.h).
	 * Linux's getrandom without GRND_NONBLOCK blocks until the pool is
	 * ready (K466), so a plain call tries again - each try is itself a
	 * kernel wait of a second, never a busy loop. GRND_NONBLOCK gets the
	 * EAGAIN (after that one wait: the kernel has no zero-wait form).
	 * Differences from Linux, on purpose: GRND_INSECURE gets no unseeded
	 * bytes - it waits like a plain call, since on Linux it never fails
	 * and its callers count on that (Rust's standard library seeds every
	 * HashMap with it and panics on EAGAIN; Rust step 1, K584); with
	 * GRND_NONBLOCK too it says EAGAIN. And a signal does not end the
	 * wait with EINTR (its handler runs; the wait goes on).
	 * The price of GRND_INSECURE waiting: where the generator seeds
	 * slowly (no trusted CPU source, little timing jitter, so it waits
	 * for input events, docs/MUSL.md), a program calling it at boot -
	 * a headless Rust service making its first HashMap - waits until
	 * the generator is ready, possibly until a person types. Never
	 * unseeded bytes, by choice. */
	long done = 0;
	while (done < size) {
		long n = size - done > (long)SOCKET_RANDOM_MAX ? (long)SOCKET_RANDOM_MAX : size - done;
		long r = KV3(SYS_SOCKET, SOCKET_RANDOM, (char *)buffer + done, n);
		if (r == -KE_AGAIN && done == 0 && !(flags & GRND_NONBLOCK_FLAG))
			continue;               /* not seeded yet: wait as Linux does */
		if (r < 0)
			return done > 0 ? done : __kv_err(r);
		done += n;
	}
	return done;
}

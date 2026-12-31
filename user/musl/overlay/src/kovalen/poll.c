/*
 * poll.c - poll, ppoll, select and pselect on SYS_HANDLE_WAIT
 * (abi/syscall.h).
 *
 * Pipes and sockets are handles: one SYS_HANDLE_WAIT watches them all
 * (readable, writable, hung up). Files and folders never wait: they are
 * always ready, as on Linux. The console is not a handle: when it is
 * watched for input too, the wait takes turns - the handles for a
 * moment, then the console (a read ahead with a timeout, console.c) -
 * until something is ready (debt K239: up to CONSOLE_SLICE_MS later than
 * the event). Signals end a wait with -EINTR, never restarted (as Linux's
 * poll after a handler). ppoll's and pselect's mask goes to the kernel
 * with each wait (struct handle_wait_signals), which sets it in the same
 * step as the wait begins (K239); with the console, the mask's signals
 * are looked at between its slices.
 *
 * The layer's objects (events.c: eventfd, timerfd, signalfd, epoll) say
 * what they are ready for now, and what would wake a wait for them
 * (struct kv_wait_build): a readiness pipe, a signalfd's signals (the
 * kernel's watch), an epoll's members. Each turn of the wait looks at
 * everything again, so a wake-up that is only a hint is enough (K245).
 */
#include "kovalen_impl.h"

#define L_POLLIN     0x001
#define L_POLLPRI    0x002
#define L_POLLOUT    0x004
#define L_POLLERR    0x008
#define L_POLLHUP    0x010
#define L_POLLNVAL   0x020
#define L_POLLRDNORM 0x040
#define L_POLLRDBAND 0x080
#define L_POLLWRNORM 0x100
#define L_POLLWRBAND 0x200

#define IN_BITS  (L_POLLIN | L_POLLRDNORM)
#define OUT_BITS (L_POLLOUT | L_POLLWRNORM)

#define WAIT_MAX HANDLE_WAIT_MAX /* SYS_HANDLE_WAIT's limit */
#define CONSOLE_SLICE_MS 20

struct kv_pollfd {
	int fd;
	short events, revents;
};

/* Ready now without waiting: what a file, a folder or the console's
 * output always is. */
static short immediate(unsigned kind, short events)
{
	switch (kind) {
	case KV_FD_FILE:
	case KV_FD_DIR:
		return events & (IN_BITS | OUT_BITS);
	case KV_FD_CONSOLE:
		return events & OUT_BITS;
	default:
		return 0;
	}
}

static short from_ready(unsigned ready, short events)
{
	short r = 0;
	if (ready & HANDLE_READABLE)
		r |= events & IN_BITS;
	if (ready & HANDLE_WRITABLE)
		r |= events & OUT_BITS;
	if (ready & HANDLE_HUNG_UP)
		r |= L_POLLHUP;
	if (ready & HANDLE_INVALID)
		r |= L_POLLNVAL;
	return r;
}

hidden void __kv_wait_wake(struct kv_wait_build *b, int handle, unsigned wanted)
{
	if (b->count == HANDLE_WAIT_MAX) {
		b->slices = 1;      /* no room: looked at again in slices */
		return;
	}
	b->items[b->count] = (struct handle_wait){ handle, wanted, 0, 0 };
	b->slot[b->count++] = -1;
}

/*
 * One look at every descriptor: revents set for those ready now, and `b`
 * filled with what to wait on. Pipes and sockets first (each needs a
 * place of its own: more than one wait takes is -EINVAL, as before);
 * then the objects, whose wake-ups take the places left. *console: the
 * first console watched for input and not ready (-1: none). Returns how
 * many are ready, or an error.
 */
static long look(struct kv_pollfd *fds, long n, struct kv_wait_build *b, int *console)
{
	long ready = 0;
	b->count = 0;
	b->watch = 0;
	b->slices = 0;
	*console = -1;
	for (long i = 0; i < n; i++) {
		fds[i].revents = 0;
		if (fds[i].fd < 0)
			continue;
		unsigned long long e = __kv_fd_get(fds[i].fd);
		if (e == 0) {
			fds[i].revents = L_POLLNVAL;
			ready++;
			continue;
		}
		unsigned kind = KV_FD_KIND(e);
		short now = immediate(kind, fds[i].events);
		if (kind == KV_FD_CONSOLE && (fds[i].events & IN_BITS)) {
			if (__kv_console_ready(0) > 0)
				now |= fds[i].events & IN_BITS;
			else if (*console < 0)
				*console = (int)i;
		}
		if (kind == KV_FD_PIPE || kind == KV_FD_SOCKET) {
			if (b->count == WAIT_MAX)
				return -KE_INVAL;   /* more than Kovalen can watch at once */
			b->items[b->count] = (struct handle_wait){
				KV_FD_HANDLE(e),
				((fds[i].events & IN_BITS) ? HANDLE_READABLE : 0) |
				((fds[i].events & OUT_BITS) ? HANDLE_WRITABLE : 0), 0, 0 };
			b->slot[b->count++] = (short)i;
		}
		if (now) {
			fds[i].revents = now;
			ready++;
		}
	}
	for (long i = 0; i < n; i++) {
		unsigned long long e = fds[i].fd >= 0 ? __kv_fd_get(fds[i].fd) : 0;
		if (!e || KV_FD_KIND(e) != KV_FD_OBJ)
			continue;
		short now = __kv_obj_poll(KV_FD_HANDLE(e), fds[i].events, b);
		if (now) {
			if (fds[i].revents == 0)
				ready++;
			fds[i].revents |= now;
		}
	}
	return ready;
}

/* A wait's place for __kv_poll_wake's handle: when it is ready the poll
 * returns what it has (maybe 0) instead of looking again. */
#define SLOT_RETURN (-2)

/* timeout_ms < 0: no timeout. `mask`: ppoll's signal mask for the wait,
 * or 0 to keep the thread's. `wake`: a pipe handle (or -1) whose
 * readability ends the poll early - epoll's "the list changed" (events.c),
 * so a member added while a thread waits is looked at at once. */
static long poll_core(void *fds_in, long n, long timeout_ms, const uint64_t *mask, int wake)
{
	struct kv_pollfd *fds = fds_in;
	if (n < 0 || n > KV_FD_MAX)
		return -KE_INVAL;
	unsigned long long deadline = 0;
	if (timeout_ms > 0)
		deadline = __kv_monotonic_ns() + (unsigned long long)timeout_ms * 1000000ull;
	struct kv_wait_build b;
	int fruitless = 0;
	/* Each turn looks at everything again (what woke the wait may be
	 * an object's wake-up only), then waits once. */
	for (;;) {
		int console, wake_lost = 0;
		long ready = look(fds, n, &b, &console);
		if (ready < 0)
			return ready;
		if (wake >= 0 && !ready) {
			if (b.count < HANDLE_WAIT_MAX) {
				b.items[b.count] = (struct handle_wait){ wake, HANDLE_READABLE, 0, 0 };
				b.slot[b.count++] = SLOT_RETURN;
			} else {
				b.slices = 1;   /* no room: the caller looks again each slice */
				wake_lost = 1;
			}
		}
		long wait = timeout_ms;
		if (ready) {
			wait = 0;
		} else if (timeout_ms > 0) {
			unsigned long long now = __kv_monotonic_ns();
			wait = now >= deadline ? 0 : (long)((deadline - now + 999999) / 1000000);
		}
		/* A guard: wake-ups that twice in a row led to nothing ready
		 * (they shouldn't) are left out, the objects looked at in
		 * slices instead, so a stuck one can't make this spin. */
		if (fruitless >= 2) {
			int kept = 0;
			for (int k = 0; k < b.count; k++) {
				if (b.slot[k] == -1)
					continue;
				b.items[kept] = b.items[k];
				b.slot[kept++] = b.slot[k];
			}
			b.slices |= kept != b.count;
			b.count = kept;
		}
		long slice = wait;
		/* (The console can't be in the kernel's wait: with handles,
		 * a mask or signals to watch it takes turns with them.) */
		int others = b.count > 0 || mask || b.watch;
		if ((console >= 0 && others) || b.slices)
			if (slice < 0 || slice > CONSOLE_SLICE_MS)
				slice = CONSOLE_SLICE_MS;
		int woke = 0;
		/* With only the console, its own read ahead waits; otherwise
		 * the kernel (with nothing at all to watch, a plain wait for
		 * the time: poll with no descriptors sleeps, as on Linux). The
		 * mask is set by the kernel in the same step as the wait
		 * (K239): a signal it unblocks that came before ends the wait
		 * at once with -EINTR. The watched signals (a signalfd's set,
		 * K245) end it without being delivered. */
		if (console < 0 || others) {
			struct handle_wait_signals sigs = { mask ? *mask : 0, b.watch, 0,
			                                    mask ? HANDLE_WAIT_SET_MASK : 0, 0 };
			long r = KVB4(SYS_HANDLE_WAIT, b.count ? b.items : 0, b.count,
			              console >= 0 ? 0 : (slice < 0 ? (long)TIMEOUT_FOREVER : slice),
			              &sigs);
			if (r < 0)
				return __kv_err(r);
			int changed = 0;
			for (int k = 0; r > 0 && k < b.count; k++) {
				if (!b.items[k].ready)
					continue;
				if (b.slot[k] == SLOT_RETURN) {
					changed = 1;
					continue;
				}
				if (b.slot[k] < 0) {
					woke = 1;
					continue;
				}
				short got = from_ready(b.items[k].ready, fds[b.slot[k]].events);
				if (got) {
					if (fds[b.slot[k]].revents == 0)
						ready++;
					fds[b.slot[k]].revents |= got;
				}
			}
			woke |= sigs.pending != 0;
			if (changed)
				return ready;   /* the caller's list changed: it looks again */
		}
		if (console >= 0 && !ready) {
			int r = __kv_console_ready(slice);
			if (r < 0)
				return r;
			if (r > 0) {
				for (long i = 0; i < n; i++) {
					unsigned long long e = fds[i].fd >= 0 ? __kv_fd_get(fds[i].fd) : 0;
					if (e && KV_FD_KIND(e) == KV_FD_CONSOLE && (fds[i].events & IN_BITS)) {
						if (fds[i].revents == 0)
							ready++;
						fds[i].revents |= fds[i].events & IN_BITS;
					}
				}
			}
		}
		if (ready)
			return ready;
		/* Woken by an object (or a slice ended): look again, unless
		 * the time is up. */
		if (wait == 0 && !woke)
			return 0;
		if (timeout_ms > 0 && __kv_monotonic_ns() >= deadline && !woke)
			return 0;
		fruitless = woke ? fruitless + 1 : 0;
		/* In slices with a wake handle that found no room: return, so
		 * the caller can see a changed list. */
		if (wake_lost && wait != 0)
			return 0;
	}
}

hidden long __kv_poll_mask(void *fds, long n, long timeout_ms, const uint64_t *mask)
{
	return poll_core(fds, n, timeout_ms, mask, -1);
}

hidden long __kv_poll_wake(void *fds, long n, long timeout_ms, const uint64_t *mask, int wake)
{
	return poll_core(fds, n, timeout_ms, mask, wake);
}

hidden long __kv_poll(void *fds, long n, long timeout_ms)
{
	return __kv_poll_mask(fds, n, timeout_ms, 0);
}

struct kv_timespec {
	long sec, nsec;
};

static long timeout_of(const struct kv_timespec *ts)
{
	if (!ts)
		return -1;
	if (ts->sec < 0 || ts->nsec < 0 || ts->nsec >= 1000000000L)
		return -KE_INVAL - 1000;    /* marker, see callers */
	if (ts->sec > 1000000000L)
		return -1;
	return ts->sec * 1000 + (ts->nsec + 999999) / 1000000;
}

/* ppoll's and pselect's mask: none, or 8 bytes (Linux's sigset size). */
static long mask_ok(const void *mask, long size)
{
	return mask && size != 8 ? -KE_INVAL : 0;
}

hidden long __kv_ppoll(void *fds, long n, const void *ts, const void *mask, long size)
{
	long t = timeout_of(ts);
	if (t == -KE_INVAL - 1000)
		return -KE_INVAL;
	long r = mask_ok(mask, size);
	if (r < 0)
		return r;
	return __kv_poll_mask(fds, n, t, mask);
}

/* select and pselect6: the sets become a poll array. tv_us >= 0 is
 * select's timeval in microseconds (ts is then unused); mask_arg is
 * pselect6's { const sigset_t *, size_t } (or 0). */
hidden long __kv_pselect(long n, void *r_in, void *w_in, void *e_in, const void *ts,
                         long tv_us, const void *mask_arg)
{
	unsigned long *rs = r_in, *ws = w_in, *es = e_in;
	if (n < 0 || n > KV_FD_MAX)
		return -KE_INVAL;
	long timeout;
	if (tv_us >= -1 && !ts) {
		timeout = tv_us < 0 ? -1 : (tv_us + 999) / 1000;
	} else {
		timeout = timeout_of(ts);
		if (timeout == -KE_INVAL - 1000)
			return -KE_INVAL;
	}
	/* As many entries as descriptors asked about (audit 14: not
	 * KV_FD_MAX of them, 8 KiB of a thread's stack for every select).
	 * The sets are read ONCE, into a copy both passes use (fresh review
	 * of audit 14, F2): read twice, another thread or a signal handler
	 * setting bits in between made the second pass write past the
	 * array the first one sized. */
	const int bits = 8 * sizeof(unsigned long);
	enum { SET_WORDS = (KV_FD_MAX + 8 * sizeof(unsigned long) - 1) / (8 * sizeof(unsigned long)) };
	unsigned long r_set[SET_WORDS], w_set[SET_WORDS], e_set[SET_WORDS];
	int words = (int)((n + bits - 1) / bits);
	for (int i = 0; i < words; i++) {
		r_set[i] = rs ? __atomic_load_n(&rs[i], __ATOMIC_RELAXED) : 0;
		w_set[i] = ws ? __atomic_load_n(&ws[i], __ATOMIC_RELAXED) : 0;
		e_set[i] = es ? __atomic_load_n(&es[i], __ATOMIC_RELAXED) : 0;
	}
	int asked = 0;
	for (int fd = 0; fd < n; fd++) {
		unsigned long m = 1ul << (fd % bits);
		if ((r_set[fd / bits] | w_set[fd / bits] | e_set[fd / bits]) & m)
			asked++;
	}
	struct kv_pollfd fds[asked > 0 ? asked : 1];
	int count = 0;
	for (int fd = 0; fd < n && count < asked; fd++) {
		unsigned long m = 1ul << (fd % bits);
		short ev = 0;
		if (r_set[fd / bits] & m) ev |= L_POLLIN;
		if (w_set[fd / bits] & m) ev |= L_POLLOUT;
		if (e_set[fd / bits] & m) ev |= L_POLLPRI;
		if (!ev)
			continue;
		fds[count].fd = fd;
		fds[count].events = ev;
		fds[count].revents = 0;
		count++;
	}
	const void *mask = 0;
	if (mask_arg) {
		const unsigned long *a = mask_arg;
		mask = (const void *)a[0];
		long r = mask_ok(mask, (long)a[1]);
		if (r < 0)
			return r;
	}
	long r = __kv_poll_mask(fds, count, timeout, mask);
	if (r < 0)
		return r;
	for (int i = 0; i < count; i++)
		if (fds[i].revents & L_POLLNVAL)
			return -KE_BADF;
	for (int i = 0; i < words; i++) {
		if (rs) rs[i] = 0;
		if (ws) ws[i] = 0;
		if (es) es[i] = 0;
	}
	long total = 0;
	for (int i = 0; i < count; i++) {
		int fd = fds[i].fd;
		unsigned long m = 1ul << (fd % bits);
		short got = fds[i].revents;
		if (rs && (fds[i].events & L_POLLIN) && (got & (L_POLLIN | L_POLLHUP | L_POLLERR))) {
			rs[fd / bits] |= m;
			total++;
		}
		if (ws && (fds[i].events & L_POLLOUT) && (got & (L_POLLOUT | L_POLLERR))) {
			ws[fd / bits] |= m;
			total++;
		}
		if (es && (fds[i].events & L_POLLPRI) && (got & L_POLLPRI)) {
			es[fd / bits] |= m;
			total++;
		}
	}
	return total;
}

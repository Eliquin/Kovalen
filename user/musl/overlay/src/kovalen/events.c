/*
 * events.c - eventfd, timerfd, signalfd, epoll and memfd_create on
 * Kovalen's own mechanisms (docs/MUSL.md section 5.6).
 *
 * The first four are LAYER OBJECTS: a descriptor of kind KV_FD_OBJ names
 * an entry of objs[] below, counted by the descriptors that name it
 * (dup), freed with the last. Kovalen's SYS_HANDLE_WAIT watches pipes, so
 * an object that becomes "readable" without anyone reading it carries a
 * pipe of its own (its two handles, never descriptors) holding ONE byte
 * exactly while it is readable:
 *
 *   eventfd    a 64-bit counter: write adds, read takes it (or 1 in
 *              EFD_SEMAPHORE mode); readable while it is not 0
 *   timerfd    a timer slot of timer.c whose helper thread counts
 *              expirations here instead of sending a signal; read takes
 *              the count; readable while it is not 0
 *   signalfd   a signal set; read takes pending signals of the set
 *              (sigtimedwait, signal.c) as signalfd_siginfo records.
 *              A poll or epoll that watches one hands the set to the
 *              kernel's wait (struct handle_wait_signals' watch): a
 *              blocked signal of the set ends the wait at once (K245)
 *   epoll      an interest list (descriptor, events, data, the
 *              descriptor's table entry when added); epoll_wait is a
 *              poll of the list. An epoll inside a poll or an epoll
 *              adds its members' wake-ups to that wait (epoll_wake), so
 *              it too wakes at once (K245). Its pipe says "the list
 *              changed": epoll_ctl's ADD or MOD puts the byte while a
 *              thread waits in epoll_wait, which then looks at the list
 *              again at once (K645: .NET's socket engine waits before
 *              it adds its sockets). With several threads waiting on one
 *              epoll, one of them sees the change at once and the others
 *              at their next wake-up, as Linux wakes one waiter per
 *              event; an epoll inside a poll sees it at that poll's next
 *              wake-up or slice. EPOLLET (K645): a reported condition
 *              of an edge-triggered entry is not reported (nor waited
 *              for) again until that side re-arms. Linux reports a new
 *              edge when new data or room comes; the layer can't see
 *              that, so it re-arms where the program has done all there
 *              was: a read or receive that said EAGAIN or gave fewer
 *              bytes than asked, or any accept, for the read side; a
 *              write or send that said EAGAIN or took fewer bytes, or a
 *              connect that said EINPROGRESS, for the write side
 *              (__kv_again: a count per descriptor and side); MOD re-
 *              arms too. The first re-arm of a side an entry sits out
 *              also wakes the epolls' waiters to look again. So both
 *              "read until EAGAIN" (.NET, mio, libuv) and "stop at a
 *              short read" (nginx) work, and an idle connected socket
 *              (always writable) is not reported without end, as it was
 *              level-triggered (1012 ms of CPU a second in .NET's
 *              engine). A re-armed side is reported again if it is
 *              still ready, which Linux would only do on new data: a
 *              spare wake-up, which EPOLLET programs take. An entry
 *              whose descriptor was closed (or now names another file)
 *              is dropped - Linux keeps watching the open file while any
 *              duplicate of it lives (K245); fcntl's flags don't make it
 *              another file
 *
 * memfd_create is not an object: it is a file in /dev/shm (src/fs/devfs.c)
 * made with no name at all (FILE_UNNAMED, K246), so it is an ordinary
 * descriptor (read, write, ftruncate, mmap MAP_SHARED, fstat) that no
 * other program can find, whose memory goes with its last open or
 * mapping, as on Linux. Its pages count in /dev/shm's file system, and
 * file seals are refused (fd.c; debt K246).
 *
 * Locking: each object has a spin lock, taken with every signal blocked
 * (a handler may write to an eventfd); timer.c's helper thread takes it
 * too and has no TLS, so nothing here that it calls may use TLS.
 */
#include "kovalen_impl.h"

#define OBJ_MAX 64

enum { OBJ_FREE, OBJ_EVENT, OBJ_TIMER, OBJ_SIGNAL, OBJ_EPOLL };

/* Linux's flags and numbers. */
#define L_O_NONBLOCK        04000
#define L_O_CLOEXEC         02000000
#define L_EFD_SEMAPHORE     1
#define L_TFD_TIMER_ABSTIME 1
#define L_TFD_CANCEL_ON_SET 2
#define L_EPOLL_CTL_ADD     1
#define L_EPOLL_CTL_DEL     2
#define L_EPOLL_CTL_MOD     3
#define L_EPOLLIN      0x001
#define L_EPOLLPRI     0x002
#define L_EPOLLOUT     0x004
#define L_EPOLLERR     0x008
#define L_EPOLLHUP     0x010
#define L_EPOLLNVAL    0x020
#define L_EPOLLRDNORM  0x040
#define L_EPOLLRDBAND  0x080
#define L_EPOLLWRNORM  0x100
#define L_EPOLLWRBAND  0x200
#define L_EPOLLRDHUP   0x2000
#define L_EPOLLEXCLUSIVE (1u << 28)
#define L_EPOLLWAKEUP  (1u << 29)
#define L_EPOLLONESHOT (1u << 30)
#define L_EPOLLET      (1u << 31)
#define POLL_BITS (L_EPOLLIN | L_EPOLLPRI | L_EPOLLOUT | L_EPOLLRDNORM | L_EPOLLRDBAND | \
                   L_EPOLLWRNORM | L_EPOLLWRBAND)
#define L_MFD_CLOEXEC       1u
#define L_MFD_ALLOW_SEALING 2u
#define L_MFD_HUGETLB       4u
#define COUNTER_MAX 0xfffffffffffffffeull

struct interest {
	int fd;
	unsigned events;
	unsigned long long data;
	unsigned long long entry;   /* the descriptor's table entry when added */
	int disabled;               /* EPOLLONESHOT, reported */
	unsigned reported;          /* EPOLLET: what was reported, not yet re-armed */
	unsigned seen[2];           /* EPOLLET: __kv_again's counts when reported */
	unsigned look[2];           /* ... and at the last look, before its wait */
	unsigned serial;            /* which ADD made it: a report checks it    */
};
#define INTEREST_MAX KV_FD_MAX
#define INTEREST_BYTES (INTEREST_MAX * sizeof(struct interest))

struct obj {
	int type;
	int refs;
	int lock;
	int rd, wr;                     /* the readiness pipe, or -1 */
	unsigned long long count;       /* eventfd: the counter; timerfd: expirations */
	int semaphore;                  /* EFD_SEMAPHORE */
	int timer;                      /* timerfd: timer.c's slot */
	uint64_t mask;                  /* signalfd: its signals */
	struct interest *list;          /* epoll: SYS_MEMORY_MAP'd, or 0 */
	int n;
	int waiters;                    /* epoll: threads in epoll_wait     */
	int changed;                    /* epoll: the byte is in the pipe   */
	int rotate;                     /* where the next report starts */
	unsigned serial;                /* epoll: the last ADD's number */
};

static struct obj objs[OBJ_MAX];
static int table_lock;

/* How many epolls exist: close skips the epoll walk when none (K645). */
static int epolls_alive;

/* EPOLLET's re-arm (K645): how many times a read (0) or a write (1) on
 * each descriptor did all there was to do (__kv_again). Only compared
 * for change. */
static unsigned again_count[2][KV_FD_MAX];
/* The sides of each descriptor (bit 0 read, bit 1 write) an edge-
 * triggered entry reported and sits out: only the first re-arm of such a
 * side wakes the epolls' waiters, and clears its bit - the next report
 * sets it again. So a busy socket costs one wake-up per report, not one
 * per read (K645 review). */
static unsigned char et_reported[KV_FD_MAX];

static void wake_epoll_waiters(void);

hidden void __kv_again(long fd, int writing)
{
	if ((unsigned long)fd >= KV_FD_MAX)
		return;
	__atomic_add_fetch(&again_count[writing != 0][fd], 1, __ATOMIC_RELEASE);
	/* An entry sitting out this side is re-armed: a thread already
	 * waiting must look again, or it would sleep through the data. */
	unsigned char bit = writing ? 2 : 1;
	if ((__atomic_load_n(&et_reported[fd], __ATOMIC_ACQUIRE) & bit) &&
	    (__atomic_fetch_and(&et_reported[fd], (unsigned char)~bit, __ATOMIC_ACQ_REL) & bit))
		wake_epoll_waiters();
}

/* Do two table entries name the same open file? The handle (or object)
 * and the kind; not the flags, which fcntl changes (O_NONBLOCK, FD_
 * CLOEXEC) without making it another file. */
static int same_file(unsigned long long a, unsigned long long b)
{
	return a != 0 && ((a ^ b) & 0xffffffffffull) == 0;
}

static void lock_obj(struct obj *o, uint64_t *saved)
{
	uint64_t all = ~0ull;
	KV4(SYS_SIGNAL, SIGNAL_MASK, SIGNAL_BLOCK, &all, saved);
	while (__atomic_exchange_n(&o->lock, 1, __ATOMIC_ACQUIRE))
		KV0(SYS_YIELD);
}

static void unlock_obj(struct obj *o, const uint64_t *saved)
{
	__atomic_store_n(&o->lock, 0, __ATOMIC_RELEASE);
	KV4(SYS_SIGNAL, SIGNAL_MASK, SIGNAL_SETMASK, saved, 0);
}

/* A new object of `type` (refs 0: the descriptor installed counts). */
static int obj_new(int type, int with_pipe)
{
	int ends[2] = { -1, -1 };
	if (with_pipe) {
		__kv_std_resolve();
		long r = KV3(SYS_PIPE, PIPE_CREATE, ends, PIPE_NONBLOCK);
		if (r < 0)
			return (int)__kv_err(r);
	}
	while (__atomic_exchange_n(&table_lock, 1, __ATOMIC_ACQUIRE))
		KV0(SYS_YIELD);
	int found = -KE_MFILE;
	for (int i = 0; i < OBJ_MAX; i++) {
		if (objs[i].type == OBJ_FREE) {
			__builtin_memset(&objs[i], 0, sizeof objs[i]);
			objs[i].type = type;
			objs[i].rd = ends[0];
			objs[i].wr = ends[1];
			objs[i].timer = -1;
			found = i;
			break;
		}
	}
	__atomic_store_n(&table_lock, 0, __ATOMIC_RELEASE);
	if (found < 0 && with_pipe) {
		KV1(SYS_HANDLE_CLOSE, ends[0]);
		KV1(SYS_HANDLE_CLOSE, ends[1]);
	}
	return found;
}

static void obj_free(int i)
{
	struct obj *o = &objs[i];
	if (o->type == OBJ_EPOLL)
		__atomic_sub_fetch(&epolls_alive, 1, __ATOMIC_RELAXED);
	if (o->timer >= 0)
		__kv_timer_fd_delete(o->timer);
	if (o->rd >= 0)
		KV1(SYS_HANDLE_CLOSE, o->rd);
	if (o->wr >= 0)
		KV1(SYS_HANDLE_CLOSE, o->wr);
	if (o->list)
		KV3(SYS_MEMORY, MEMORY_UNMAP, (long)o->list, INTEREST_BYTES);
	__atomic_store_n(&o->type, OBJ_FREE, __ATOMIC_RELEASE);
}

hidden void __kv_obj_ref(int i)
{
	if ((unsigned)i < OBJ_MAX)
		__atomic_add_fetch(&objs[i].refs, 1, __ATOMIC_RELAXED);
}

hidden void __kv_obj_unref(int i)
{
	if ((unsigned)i < OBJ_MAX && __atomic_sub_fetch(&objs[i].refs, 1, __ATOMIC_ACQ_REL) == 0)
		obj_free(i);
}

/* Install object i as a descriptor (freeing it if that fails). */
static long install(int i, long flags)
{
	unsigned f = ((flags & L_O_CLOEXEC) ? KV_FDF_CLOEXEC : 0) |
	             ((flags & L_O_NONBLOCK) ? KV_FDF_NONBLOCK : 0);
	int fd = __kv_fd_install(kv_fd_entry(i, KV_FD_OBJ, f), 0);
	if (fd < 0)
		obj_free(i);
	return fd;
}

/* The object descriptor fd names, of `type` (0: any); -1 if none. */
static int obj_of(long fd, int type)
{
	unsigned long long e = __kv_fd_get(fd);
	if (e == 0 || KV_FD_KIND(e) != KV_FD_OBJ)
		return -1;
	int i = KV_FD_HANDLE(e);
	if ((unsigned)i >= OBJ_MAX || (type && objs[i].type != type))
		return -1;
	return i;
}

/* The readiness byte (object locked): put while readable, taken when
 * not. The pipe never holds more than one. */
static void set_readable(struct obj *o, int on, int was)
{
	char byte = 1;
	if (on && !was)
		KV3(SYS_FILE_WRITE, o->wr, &byte, 1);
	else if (!on && was)
		KV3(SYS_FILE_READ, o->rd, &byte, 1);
}

/* Wait until o's pipe is readable (blocking, cancellable): 0 or -EINTR. */
static long wait_readable(struct obj *o)
{
	struct handle_wait w = { o->rd, HANDLE_READABLE, 0, 0 };
	long r = KVB3(SYS_HANDLE_WAIT, &w, 1, (long)TIMEOUT_FOREVER);
	return r < 0 ? __kv_err(r) : 0;
}

/* --------------------------------------------------------- eventfd -- */

hidden long __kv_eventfd2(unsigned long initial, long flags)
{
	if (flags & ~(long)(L_EFD_SEMAPHORE | L_O_CLOEXEC | L_O_NONBLOCK))
		return -KE_INVAL;
	int i = obj_new(OBJ_EVENT, 1);
	if (i < 0)
		return i;
	struct obj *o = &objs[i];
	o->semaphore = (flags & L_EFD_SEMAPHORE) != 0;
	o->count = (unsigned)initial;
	if (o->count)
		set_readable(o, 1, 0);
	return install(i, flags);
}

static long eventfd_read(struct obj *o, void *buffer, unsigned long size, unsigned fdf)
{
	if (size < 8)
		return -KE_INVAL;
	for (;;) {
		uint64_t saved;
		lock_obj(o, &saved);
		unsigned long long c = o->count;
		if (c) {
			unsigned long long take = o->semaphore ? 1 : c;
			o->count = c - take;
			set_readable(o, o->count != 0, 1);
			unlock_obj(o, &saved);
			__builtin_memcpy(buffer, &take, 8);
			return 8;
		}
		unlock_obj(o, &saved);
		if (fdf & KV_FDF_NONBLOCK)
			return -KE_AGAIN;
		long r = wait_readable(o);
		if (r < 0)
			return r;
	}
}

static long eventfd_write(struct obj *o, const void *data, unsigned long size, unsigned fdf)
{
	if (size < 8)
		return -KE_INVAL;
	unsigned long long add;
	__builtin_memcpy(&add, data, 8);
	if (add == ~0ull)
		return -KE_INVAL;
	for (;;) {
		uint64_t saved;
		lock_obj(o, &saved);
		if (add <= COUNTER_MAX - o->count) {
			int was = o->count != 0;
			o->count += add;
			set_readable(o, o->count != 0, was);
			unlock_obj(o, &saved);
			return 8;
		}
		unlock_obj(o, &saved);
		if (fdf & KV_FDF_NONBLOCK)
			return -KE_AGAIN;
		/* Full (a reader will make room): rare; look again soon. */
		long r = KVB2(SYS_SLEEP, 1, 0);
		if (r == -KE_INTR)
			return -KE_INTR;
	}
}

/* --------------------------------------------------------- timerfd -- */

hidden long __kv_timerfd_create(long clock, long flags)
{
	if (clock != 0 && clock != 1 && clock != 7 && clock != 8 && clock != 9)
		return -KE_INVAL;       /* REALTIME, MONOTONIC, BOOTTIME (+ _ALARM) */
	if (flags & ~(long)(L_O_CLOEXEC | L_O_NONBLOCK))
		return -KE_INVAL;
	int i = obj_new(OBJ_TIMER, 1);
	if (i < 0)
		return i;
	long slot = __kv_timer_fd_create(clock == 0 || clock == 8 ? 0 : 1, i);
	if (slot < 0) {
		obj_free(i);
		return slot;
	}
	objs[i].timer = (int)slot;
	return install(i, flags);
}

/* timer.c's helper thread: `periods` more expirations. No TLS here. */
hidden void __kv_timerfd_fired(int i, unsigned long long periods)
{
	struct obj *o = &objs[i];
	uint64_t saved;
	lock_obj(o, &saved);
	if (o->type == OBJ_TIMER) {
		int was = o->count != 0;
		o->count += periods;
		set_readable(o, 1, was);
	}
	unlock_obj(o, &saved);
}

hidden long __kv_timerfd_settime(long fd, long flags, const void *value, void *old)
{
	int i = obj_of(fd, 0);
	if (i < 0)
		return __kv_fd_get(fd) ? -KE_INVAL : -KE_BADF;
	if (objs[i].type != OBJ_TIMER)
		return -KE_INVAL;
	if (flags & ~(long)(L_TFD_TIMER_ABSTIME | L_TFD_CANCEL_ON_SET))
		return -KE_INVAL;
	struct obj *o = &objs[i];
	/* Setting it starts the count afresh. */
	uint64_t saved;
	lock_obj(o, &saved);
	set_readable(o, 0, o->count != 0);
	o->count = 0;
	unlock_obj(o, &saved);
	return __kv_timer_fd_arm(o->timer, flags & L_TFD_TIMER_ABSTIME, value, old);
}

hidden long __kv_timerfd_gettime(long fd, void *value)
{
	int i = obj_of(fd, 0);
	if (i < 0)
		return __kv_fd_get(fd) ? -KE_INVAL : -KE_BADF;
	if (objs[i].type != OBJ_TIMER)
		return -KE_INVAL;
	return __kv_timer_fd_get(objs[i].timer, value);
}

static long timerfd_read(struct obj *o, void *buffer, unsigned long size, unsigned fdf)
{
	if (size < 8)
		return -KE_INVAL;
	for (;;) {
		uint64_t saved;
		lock_obj(o, &saved);
		unsigned long long c = o->count;
		if (c) {
			o->count = 0;
			set_readable(o, 0, 1);
			unlock_obj(o, &saved);
			__builtin_memcpy(buffer, &c, 8);
			return 8;
		}
		unlock_obj(o, &saved);
		if (fdf & KV_FDF_NONBLOCK)
			return -KE_AGAIN;
		long r = wait_readable(o);
		if (r < 0)
			return r;
	}
}

/* -------------------------------------------------------- signalfd -- */

#define UNCATCHABLE (SIGNAL_BIT(SIGKILL) | SIGNAL_BIT(19) /* SIGSTOP */)

hidden long __kv_signalfd4(long fd, const void *mask, long size, long flags)
{
	if (size != 8 || (flags & ~(long)(L_O_CLOEXEC | L_O_NONBLOCK)))
		return -KE_INVAL;
	uint64_t set = *(const uint64_t *)mask & ~UNCATCHABLE;
	if (fd != -1) {
		int i = obj_of(fd, OBJ_SIGNAL);
		if (i < 0)
			return __kv_fd_get(fd) ? -KE_INVAL : -KE_BADF;
		__atomic_store_n(&objs[i].mask, set, __ATOMIC_RELEASE);
		return fd;
	}
	int i = obj_new(OBJ_SIGNAL, 0);
	if (i < 0)
		return i;
	objs[i].mask = set;
	return install(i, flags);
}

/* Linux's struct signalfd_siginfo (128 bytes). */
struct kv_sfd_info {
	uint32_t signo;
	int32_t  error;
	int32_t  code;
	uint32_t pid, uid;
	int32_t  fd;
	uint32_t tid, band, overrun, trapno;
	int32_t  status, int_value;
	uint64_t ptr, utime, stime, addr;
	uint16_t addr_lsb;
	uint8_t  pad[46];
};
_Static_assert(sizeof(struct kv_sfd_info) == 128, "struct signalfd_siginfo");

/* From the Linux siginfo_t that sigtimedwait fills (signal.c). */
static void to_sfd(const unsigned char *si, struct kv_sfd_info *out)
{
	__builtin_memset(out, 0, sizeof *out);
	int32_t w[8];
	__builtin_memcpy(w, si, sizeof w);
	out->signo = (uint32_t)w[0];
	out->error = w[1];
	out->code = w[2];
	if (out->code == -2) {                  /* SI_TIMER */
		out->tid = (uint32_t)w[4];
		out->overrun = (uint32_t)w[5];
	} else {
		out->pid = (uint32_t)w[4];
		out->uid = (uint32_t)w[5];
	}
	if (out->signo == SIGCHLD) {
		out->status = w[6];
	} else {
		__builtin_memcpy(&out->ptr, si + 24, 8);
		out->int_value = w[6];
	}
}

static long signalfd_read(struct obj *o, void *buffer, unsigned long size, unsigned fdf)
{
	if (size < sizeof(struct kv_sfd_info))
		return -KE_INVAL;
	uint64_t set = __atomic_load_n(&o->mask, __ATOMIC_ACQUIRE);
	const long zero[2] = { 0, 0 };
	unsigned long done = 0;
	while (done + sizeof(struct kv_sfd_info) <= size) {
		unsigned char si[128];
		/* The first may wait; the rest only take what is there. */
		int wait = done == 0 && !(fdf & KV_FDF_NONBLOCK);
		long sig = __kv_sigtimedwait(&set, si, wait ? 0 : zero, 8);
		if (sig < 0) {
			if (done)
				break;
			return sig;
		}
		to_sfd(si, (struct kv_sfd_info *)((char *)buffer + done));
		done += sizeof(struct kv_sfd_info);
	}
	return (long)done;
}

/* ----------------------------------------------------------- epoll -- */

hidden long __kv_epoll_create1(long flags)
{
	if (flags & ~(long)L_O_CLOEXEC)
		return -KE_INVAL;
	int i = obj_new(OBJ_EPOLL, 1);     /* the pipe: "the list changed" */
	if (i < 0)
		return i;
	__atomic_add_fetch(&epolls_alive, 1, __ATOMIC_RELAXED);
	return install(i, flags);
}

/*
 * Descriptor fd was closed (or replaced by dup2): no epoll watches it any
 * more (K645). Linux drops a closed file from every epoll; an entry left
 * behind would make an ADD of the next descriptor given that number fail
 * with EEXIST (.NET closes and opens sockets all the time, and the
 * descriptor and the kernel's handle are both the lowest free, so the
 * table entry can even be the same). Each epoll is held by a reference
 * taken only while it is alive, so none is freed under the walk.
 */
/* Take a reference on object i if it is alive and of `type` (0: any):
 * 1, or 0 if not. A count of 0 is an object being freed (or not yet
 * installed): never brought back. */
static int obj_try_ref(int i, int type)
{
	if ((unsigned)i >= OBJ_MAX)
		return 0;
	struct obj *o = &objs[i];
	int t = __atomic_load_n(&o->type, __ATOMIC_ACQUIRE);
	if (t == OBJ_FREE || (type && t != type))
		return 0;
	int refs = __atomic_load_n(&o->refs, __ATOMIC_RELAXED);
	do {
		if (refs <= 0)
			return 0;
	} while (!__atomic_compare_exchange_n(&o->refs, &refs, refs + 1, 0,
	                                      __ATOMIC_ACQUIRE, __ATOMIC_RELAXED));
	t = __atomic_load_n(&o->type, __ATOMIC_ACQUIRE);
	if (t == OBJ_FREE || (type && t != type)) {
		__kv_obj_unref(i);
		return 0;
	}
	return 1;
}

static int epoll_try_ref(int i)
{
	return obj_try_ref(i, OBJ_EPOLL);
}

/*
 * The epoll descriptor epfd names, held by a reference for one call
 * (K645 review): without it, a close of epfd by another thread during an
 * epoll_ctl or epoll_wait freed the object - its interest list unmapped -
 * under the call. Returns the object's index, or -EBADF / -EINVAL as
 * Linux says them. The caller drops it with __kv_obj_unref.
 */
static int epoll_hold(long epfd)
{
	int i = obj_of(epfd, 0);
	if (i < 0)
		return __kv_fd_get(epfd) ? -KE_INVAL : -KE_BADF;
	if (!obj_try_ref(i, 0))
		return -KE_BADF;                /* closed meanwhile */
	unsigned long long e = __kv_fd_get(epfd);
	if (e == 0 || KV_FD_KIND(e) != KV_FD_OBJ || KV_FD_HANDLE(e) != i) {
		__kv_obj_unref(i);
		return -KE_BADF;                /* ... and its number reused */
	}
	if (__atomic_load_n(&objs[i].type, __ATOMIC_ACQUIRE) != OBJ_EPOLL) {
		__kv_obj_unref(i);
		return -KE_INVAL;
	}
	return i;
}

/* Every epoll with a thread in epoll_wait looks at its list again. */
static void wake_epoll_waiters(void)
{
	if (__atomic_load_n(&epolls_alive, __ATOMIC_RELAXED) == 0)
		return;
	for (int i = 0; i < OBJ_MAX; i++) {
		if (!epoll_try_ref(i))
			continue;
		struct obj *o = &objs[i];
		uint64_t saved;
		lock_obj(o, &saved);
		if (o->waiters > 0 && !o->changed) {
			char byte = 1;
			KV3(SYS_FILE_WRITE, o->wr, &byte, 1);
			o->changed = 1;
		}
		unlock_obj(o, &saved);
		__kv_obj_unref(i);
	}
}

/* Only the entries for fd AND its closed file go (K645 review): the slot
 * is free before this runs, so another thread may already have opened a
 * descriptor with the same number and added it - a new file, as the
 * closed one's last reference is still held (fd.c), so same_file tells
 * them apart. */
hidden void __kv_epoll_forget(long fd, unsigned long long entry)
{
	if (__atomic_load_n(&epolls_alive, __ATOMIC_RELAXED) == 0)
		return;
	for (int i = 0; i < OBJ_MAX; i++) {
		if (!epoll_try_ref(i))
			continue;
		struct obj *o = &objs[i];
		uint64_t saved;
		lock_obj(o, &saved);
		for (int k = 0; o->list && k < o->n; ) {
			if (o->list[k].fd == fd && same_file(o->list[k].entry, entry)) {
				o->list[k] = o->list[--o->n];
			} else {
				k++;
			}
		}
		unlock_obj(o, &saved);
		__kv_obj_unref(i);
	}
	/* et_reported[fd] stays: the number may already be a new socket's,
	 * reported meanwhile, and clearing its bit would keep its EAGAIN from
	 * waking the waiter (second review). A stale bit costs one spare
	 * wake-up at the next re-arm. */
}

static int find_interest(struct obj *o, long fd)
{
	for (int k = 0; k < o->n; k++)
		if (o->list[k].fd == fd)
			return k;
	return -1;
}

struct kv_epoll_event {
	uint32_t events;
	uint64_t data;
} __attribute__((__packed__));

static long epoll_ctl_obj(struct obj *o, long op, long fd, const void *event_in);

hidden long __kv_epoll_ctl(long epfd, long op, long fd, const void *event_in)
{
	int i = epoll_hold(epfd);       /* held: a close meanwhile frees nothing */
	if (i < 0)
		return i;
	long r = fd == epfd ? -KE_INVAL : epoll_ctl_obj(&objs[i], op, fd, event_in);
	__kv_obj_unref(i);
	return r;
}

static long epoll_ctl_obj(struct obj *o, long op, long fd, const void *event_in)
{
	unsigned long long e = __kv_fd_get(fd);
	if (e == 0)
		return -KE_BADF;
	unsigned kind = KV_FD_KIND(e);
	if (kind == KV_FD_FILE || kind == KV_FD_DIR)
		return -KE_PERM;        /* as Linux: files are always ready */
	struct kv_epoll_event ev = { 0, 0 };
	if (op != L_EPOLL_CTL_DEL) {
		if (!event_in)
			return -KE_FAULT;
		__builtin_memcpy(&ev, event_in, sizeof ev);
	}
	if (!o->list) {
		struct memory_map_request req = {
			.length = INTEREST_BYTES, .protection = MEMORY_READ | MEMORY_WRITE,
			.flags = MEMORY_PRIVATE | MEMORY_ANONYMOUS,
		};
		long a = KV2(SYS_MEMORY, MEMORY_MAP, &req);
		if (a < 0)
			return -KE_NOMEM;
		uint64_t saved;
		lock_obj(o, &saved);
		if (!o->list)
			o->list = (struct interest *)a;
		else
			a = -1;
		unlock_obj(o, &saved);
		if (a != -1 && (struct interest *)a != o->list)
			KV3(SYS_MEMORY, MEMORY_UNMAP, a, INTEREST_BYTES);
	}
	uint64_t saved;
	lock_obj(o, &saved);
	/* Closed (or replaced) since it was read above: an entry made now
	 * would be for a file nobody has, and its close's forget may have
	 * run already (second review). */
	if (!same_file(__kv_fd_get(fd), e)) {
		unlock_obj(o, &saved);
		return -KE_BADF;
	}
	int k = find_interest(o, fd);
	/* An entry for an earlier file with this number (closed, its forget
	 * not yet run): it is not this descriptor's, so it goes (K645
	 * review) - an ADD takes its place, a MOD or DEL finds nothing. */
	if (k >= 0 && !same_file(o->list[k].entry, e)) {
		o->list[k] = o->list[--o->n];
		k = -1;
	}
	long r = 0;
	switch (op) {
	case L_EPOLL_CTL_ADD:
		if (k >= 0)
			r = -KE_EXIST;
		else if (o->n == INTEREST_MAX)
			r = -KE_NOSPC;
		else
			o->list[o->n++] = (struct interest){ (int)fd, ev.events, ev.data, e, 0, 0,
			                                     { 0, 0 }, { 0, 0 }, ++o->serial };
		break;
	case L_EPOLL_CTL_MOD:
		if (k < 0) {
			r = -KE_NOENT;
		} else {
			o->list[k].events = ev.events;
			o->list[k].data = ev.data;
			o->list[k].disabled = 0;
			o->list[k].reported = 0;    /* MOD re-arms an EPOLLET entry */
		}
		break;
	case L_EPOLL_CTL_DEL:
		if (k < 0)
			r = -KE_NOENT;
		else
			o->list[k] = o->list[--o->n];
		break;
	default:
		r = -KE_INVAL;
	}
	/* A thread waiting on the old list looks at the new one at once
	 * (DEL needs no wake-up: a gone member's report is dropped). */
	if (r == 0 && op != L_EPOLL_CTL_DEL && o->waiters > 0 && !o->changed) {
		char byte = 1;
		KV3(SYS_FILE_WRITE, o->wr, &byte, 1);
		o->changed = 1;
	}
	unlock_obj(o, &saved);
	return r;
}

struct kv_pollfd {
	int fd;
	short events, revents;
};

#define IN_SIDE  (L_EPOLLIN | L_EPOLLRDNORM | L_EPOLLRDBAND | L_EPOLLPRI | L_EPOLLRDHUP)
#define OUT_SIDE (L_EPOLLOUT | L_EPOLLWRNORM | L_EPOLLWRBAND)
#define BOTH_SIDES (L_EPOLLHUP | L_EPOLLERR)

/* What entry t waits for now (object locked): its poll bits, less what an
 * edge-triggered entry reported and the program hasn't re-armed (K645).
 * A side re-arms when its again_count moved since; the hang-up and error
 * re-arm with either side. *skip: nothing at all to wait for or report. */
static short armed_events(struct interest *t, int *skip)
{
	unsigned ev = t->events & POLL_BITS;
	*skip = 0;
	if (!(t->events & L_EPOLLET) || t->reported == 0)
		return (short)ev;
	int moved_in = __atomic_load_n(&again_count[0][t->fd], __ATOMIC_ACQUIRE) != t->seen[0];
	int moved_out = __atomic_load_n(&again_count[1][t->fd], __ATOMIC_ACQUIRE) != t->seen[1];
	if (moved_in)
		t->reported &= ~IN_SIDE;
	if (moved_out)
		t->reported &= ~OUT_SIDE;
	if (moved_in || moved_out)
		t->reported &= ~BOTH_SIDES;
	ev &= ~t->reported;
	/* A hang-up or error reported and not re-armed: poll would say it
	 * again whatever is asked, so the entry sits this wait out. */
	if ((t->reported & BOTH_SIDES) || ev == 0)
		*skip = 1;
	return (short)ev;
}

/* The interest list as a poll array (object locked): entries whose
 * descriptor is gone (or names another file now) are dropped. Returns
 * how many; serial[] says which ADD made each, so a report after the
 * wait goes to the same entry, not one that took its place. */
static int snapshot(struct obj *o, struct kv_pollfd *pfd, int *index, unsigned *serial, int max)
{
	int n = 0;
	for (int k = 0; k < o->n && n < max; ) {
		struct interest *t = &o->list[k];
		if (!same_file(__kv_fd_get(t->fd), t->entry)) {
			*t = o->list[--o->n];       /* closed or reused: dropped */
			continue;
		}
		int skip = 0;
		short ev = t->disabled ? 0 : armed_events(t, &skip);
		if (!t->disabled && !skip) {
			/* The counts before the wait: an EAGAIN after this
			 * look re-arms what the wait then reports. */
			t->look[0] = __atomic_load_n(&again_count[0][t->fd], __ATOMIC_ACQUIRE);
			t->look[1] = __atomic_load_n(&again_count[1][t->fd], __ATOMIC_ACQUIRE);
			pfd[n].fd = t->fd;
			pfd[n].events = ev;
			pfd[n].revents = 0;
			serial[n] = t->serial;
			index[n++] = k;
		}
		k++;
	}
	return n;
}

static __thread int epoll_depth;    /* an epoll watched by an epoll ... */

/* Wait on epoll object o; `peek`: only say whether something is ready
 * (for poll on an epoll descriptor - one-shot entries stay armed). */
static long epoll_wait_obj(struct obj *o, struct kv_epoll_event *out, long max, long timeout,
                           int peek, const uint64_t *mask)
{
	unsigned long long deadline = 0;
	if (timeout > 0)
		deadline = __kv_monotonic_ns() + (unsigned long long)timeout * 1000000ull;
	long got = 0;
	for (;;) {
		/* The look's arrays, as long as the list is now (audit 14: not
		 * INTEREST_MAX entries - 16 KiB of a thread's stack for every
		 * wait, four times over for nested epolls); a list that grew
		 * between the two looks is measured again. */
		uint64_t saved;
		lock_obj(o, &saved);
		int room = o->list ? o->n : 0;
		unlock_obj(o, &saved);
		struct kv_pollfd pfd[room > 0 ? room : 1];
		int index[room > 0 ? room : 1];
		unsigned serial[room > 0 ? room : 1];
		lock_obj(o, &saved);
		if (o->list && o->n > room) {
			unlock_obj(o, &saved);  /* grew meanwhile: again, with room */
			if (timeout > 0) {
				unsigned long long now = __kv_monotonic_ns();
				timeout = now >= deadline ? 0 : (long)((deadline - now + 999999) / 1000000);
			}
			continue;
		}
		/* The change is seen by this look: the byte is taken. */
		if (o->changed && !peek) {
			char byte;
			KV3(SYS_FILE_READ, o->rd, &byte, 1);
			o->changed = 0;
		}
		int n = o->list ? snapshot(o, pfd, index, serial, room) : 0;
		int waits = !peek && timeout != 0;
		o->waiters += waits;
		unlock_obj(o, &saved);
		epoll_depth++;
		long r = waits ? __kv_poll_wake(pfd, n, timeout, mask, o->rd)
		               : __kv_poll_mask(pfd, n, timeout, mask);
		epoll_depth--;
		if (waits) {
			lock_obj(o, &saved);
			o->waiters--;
			unlock_obj(o, &saved);
		}
		if (r < 0) {
			got = r;
			break;
		}
		if (r > 0) {
			lock_obj(o, &saved);
			int start = n ? o->rotate % n : 0;
			for (int j = 0; j < n && got < max; j++) {
				int p = (start + j) % n;
				if (!pfd[p].revents || (pfd[p].revents & L_EPOLLNVAL))
					continue;
				int k = index[p];
				struct interest *t = &o->list[k];
				if (k >= o->n || t->serial != serial[p] || t->disabled)
					continue;   /* changed meanwhile: not the entry looked at */
				unsigned rev = (unsigned)(unsigned short)pfd[p].revents &
				               (t->events | L_EPOLLERR | L_EPOLLHUP);
				if ((rev & L_EPOLLHUP) && (t->events & L_EPOLLRDHUP))
					rev |= L_EPOLLRDHUP;
				if (!rev)
					continue;
				if (peek) {
					got = 1;
					break;
				}
				out[got].events = rev;
				out[got].data = t->data;
				got++;
				if (t->events & L_EPOLLONESHOT)
					t->disabled = 1;
				if (t->events & L_EPOLLET) {
					/* Reported: not again until re-armed (K645). */
					t->reported |= rev & (IN_SIDE | OUT_SIDE | BOTH_SIDES);
					t->seen[0] = t->look[0];
					t->seen[1] = t->look[1];
					unsigned char bits =
						((rev & (IN_SIDE | BOTH_SIDES)) ? 1 : 0) |
						((rev & (OUT_SIDE | BOTH_SIDES)) ? 2 : 0);
					__atomic_fetch_or(&et_reported[t->fd], bits, __ATOMIC_ACQ_REL);
				}
			}
			if (!peek)
				o->rotate = start + 1;
			unlock_obj(o, &saved);
		}
		if (got || timeout == 0)
			break;
		if (timeout > 0) {
			unsigned long long now = __kv_monotonic_ns();
			if (now >= deadline)
				break;
			timeout = (long)((deadline - now + 999999) / 1000000);
		}
	}
	return got;
}

hidden long __kv_epoll_pwait(long epfd, void *events_out, long max, long timeout,
                             const void *mask, long mask_size)
{
	/* maxevents: any positive count Linux takes (up to INT_MAX / the
	 * event's 12 bytes; audit 14 - 4096, common in servers, was EINVAL
	 * here); no more than the list holds is ever written. */
	if (max <= 0 || max > 0x7fffffffL / 12 || epoll_depth > 4 || (mask && mask_size != 8))
		return -KE_INVAL;       /* (Linux looks at the count first too) */
	int i = epoll_hold(epfd);       /* held: a close meanwhile frees nothing */
	if (i < 0)
		return i;
	/* The mask is set with each wait, atomically (as ppoll, K239). */
	long r = epoll_wait_obj(&objs[i], events_out, max, timeout, 0, mask);
	__kv_obj_unref(i);
	return r;
}

/* ---------------------------------------------------- reads, writes -- */

/* Reads and writes hold the object for the call: a close by another
 * thread meanwhile frees it (its pipe closed, its timer deleted) only
 * when the call is done (K645 review). */
hidden long __kv_obj_read(int i, void *buffer, unsigned long size, unsigned fdf)
{
	if (!obj_try_ref(i, 0))
		return -KE_BADF;
	struct obj *o = &objs[i];
	long r;
	switch (o->type) {
	case OBJ_EVENT:  r = eventfd_read(o, buffer, size, fdf); break;
	case OBJ_TIMER:  r = timerfd_read(o, buffer, size, fdf); break;
	case OBJ_SIGNAL: r = signalfd_read(o, buffer, size, fdf); break;
	default:         r = -KE_INVAL; break;
	}
	__kv_obj_unref(i);
	return r;
}

hidden long __kv_obj_write(int i, const void *data, unsigned long size, unsigned fdf)
{
	if (!obj_try_ref(i, 0))
		return -KE_BADF;
	struct obj *o = &objs[i];
	long r = o->type == OBJ_EVENT ? eventfd_write(o, data, size, fdf) : -KE_INVAL;
	__kv_obj_unref(i);
	return r;
}

/* ------------------------------------------------------------ poll -- */

#define IN_BITS  (L_EPOLLIN | L_EPOLLRDNORM)
#define OUT_BITS (L_EPOLLOUT | L_EPOLLWRNORM)

/*
 * What would wake a waiter on epoll o when one of its members becomes
 * ready (K245): each member's own wake-up added to `b` - a pipe's or
 * socket's handle, an object's readiness pipe or signals, a nested
 * epoll's members in turn. Read a few entries at a time (no copy of the
 * whole list on the stack: epolls nest); a list changed meanwhile is
 * looked at again in a slice.
 */
#define WAKE_CHUNK 32

static void epoll_wake(struct obj *o, struct kv_wait_build *b)
{
	struct { int fd; short events; unsigned long long entry; } m[WAKE_CHUNK];
	epoll_depth++;
	for (int k = 0;;) {
		uint64_t saved;
		lock_obj(o, &saved);
		int n = o->list ? o->n : 0, got = 0;
		for (; k < n && got < WAKE_CHUNK; k++) {
			struct interest *t = &o->list[k];
			int skip = 0;
			short armed = t->disabled ? 0 : armed_events(t, &skip);
			if (t->disabled || skip)
				continue;
			m[got].fd = t->fd;
			m[got].events = armed;
			m[got].entry = t->entry;
			got++;
		}
		unlock_obj(o, &saved);
		for (int j = 0; j < got; j++) {
			unsigned long long e = __kv_fd_get(m[j].fd);
			if (!same_file(e, m[j].entry))
				continue;           /* closed or reused: dropped at the next look */
			short ev = m[j].events;
			switch (KV_FD_KIND(e)) {
			case KV_FD_PIPE:
			case KV_FD_SOCKET:
				__kv_wait_wake(b, KV_FD_HANDLE(e),
				               ((ev & IN_BITS) ? HANDLE_READABLE : 0) |
				               ((ev & OUT_BITS) ? HANDLE_WRITABLE : 0));
				break;
			case KV_FD_OBJ:
				/* Ready meanwhile (after the look found nothing):
				 * looked at again soon. */
				if (__kv_obj_poll(KV_FD_HANDLE(e), ev, b))
					b->slices = 1;
				break;
			case KV_FD_CONSOLE:
				if (ev & IN_BITS)
					b->slices = 1;  /* not a handle (K239) */
				break;
			}
		}
		if (k >= n)
			break;
		lock_obj(o, &saved);
		int changed = (o->list ? o->n : 0) != n;
		unlock_obj(o, &saved);
		if (changed) {
			b->slices = 1;
			break;
		}
	}
	epoll_depth--;
}

hidden short __kv_obj_poll(int i, short events, struct kv_wait_build *b)
{
	if ((unsigned)i >= OBJ_MAX)
		return L_EPOLLNVAL;
	struct obj *o = &objs[i];
	short now = 0;
	switch (o->type) {
	case OBJ_EVENT:
	case OBJ_TIMER:
		if (__atomic_load_n(&o->count, __ATOMIC_ACQUIRE))
			now |= events & IN_BITS;
		if (o->type == OBJ_EVENT && __atomic_load_n(&o->count, __ATOMIC_ACQUIRE) < COUNTER_MAX)
			now |= events & OUT_BITS;
		if (!now && (events & IN_BITS))
			__kv_wait_wake(b, o->rd, HANDLE_READABLE);
		return now;
	case OBJ_SIGNAL: {
		/* Not pending yet: the wait ends when one of the set comes
		 * (the kernel's watch, K245) - blocked, as signalfd's are. */
		uint64_t set = __atomic_load_n(&o->mask, __ATOMIC_ACQUIRE);
		uint64_t pending = 0;
		KV2(SYS_SIGNAL, SIGNAL_PENDING, &pending);
		if (pending & set)
			now |= events & IN_BITS;
		else if (events & IN_BITS)
			b->watch |= set;
		return now;
	}
	case OBJ_EPOLL: {
		/* Ready if anything it watches is; if not, its members'
		 * wake-ups go into this wait (K245). Held for the look: a
		 * close meanwhile would unmap its list (K645 review). */
		if (!(events & IN_BITS) || epoll_depth > 4)
			return 0;
		if (!epoll_try_ref(i))
			return L_EPOLLNVAL;
		if (epoll_wait_obj(o, 0, 1, 0, 1, 0) > 0)
			now = events & IN_BITS;
		else
			epoll_wake(o, b);
		__kv_obj_unref(i);
		return now;
	}
	default:
		return L_EPOLLNVAL;
	}
}

/* ---------------------------------------------------- memfd_create -- */

static char *put_number(char *p, unsigned long v)
{
	char digits[24];
	int n = 0;
	do {
		digits[n++] = (char)('0' + v % 10);
		v /= 10;
	} while (v);
	while (n)
		*p++ = digits[--n];
	return p;
}

hidden long __kv_memfd_create(const char *name, long flags)
{
	/* No huge pages; seals are refused by fcntl (fd.c, K246). */
	if ((unsigned long)flags & ~(unsigned long)(L_MFD_CLOEXEC | L_MFD_ALLOW_SEALING))
		return -KE_INVAL;
	unsigned long length = 0;
	while (name[length])
		if (++length > 249)
			return -KE_INVAL;
	/* A file with no name in /dev/shm (FILE_UNNAMED, abi/file.h): made
	 * and opened in one step, so it is never seen in the folder. */
	__kv_std_resolve();
	long h = KV2(SYS_FILE_OPEN, "/dev/shm", FILE_UNNAMED | FILE_READ | FILE_WRITE);
	if (h < 0)
		return h == -KE_NOENT ? -KE_NOSYS : __kv_err(h);   /* no /dev/shm */
	/* The path the layer keeps for a handle names no file here (fstat's
	 * st_ino is a hash of it, so it must be one per memfd); Linux shows
	 * "/memfd:NAME (deleted)" in /proc. */
	static unsigned sequence;
	char path[64] = "/dev/shm/.memfd-";
	char *p = path + 16;
	p = put_number(p, (unsigned long)KV0(SYS_GETPID));
	*p++ = '-';
	p = put_number(p, __atomic_add_fetch(&sequence, 1, __ATOMIC_RELAXED));
	*p = 0;
	__kv_set_handle_path((int)h, path);
	__kv_handle_opened((int)h);
	unsigned fdf = (flags & L_MFD_CLOEXEC) ? KV_FDF_CLOEXEC : 0;
	/* (A failed install has closed the handle already.) */
	return __kv_fd_install(kv_fd_entry((int)h, KV_FD_FILE, fdf), 0);
}

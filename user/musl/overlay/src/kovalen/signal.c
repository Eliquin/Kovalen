/*
 * signal.c - Linux signals on Kovalen's SYS_SIGNAL (abi/signal.h).
 *
 * The numbers, the 64-bit masks and the alternate stack's layout are
 * Linux's already. What differs is how a handler is called: Kovalen calls
 *     handler(int signal, struct signal_info *, struct signal_context *)
 * and Linux (SA_SIGINFO)
 *     handler(int signal, siginfo_t *, ucontext_t *).
 * So every handler a program installs is registered with the kernel as
 * this file's trampoline; the trampoline builds the siginfo_t and the
 * ucontext_t from Kovalen's frame, calls the program's handler, and
 * copies back what the handler may change (the registers, the mask to
 * return to) before the kernel's restorer (__restore_rt, SIGNAL_RETURN)
 * puts everything back. The FPU image is the same fxsave layout in both,
 * so uc_mcontext.fpregs points at the kernel's own copy.
 *
 * SIGCANCEL (33, pthread_cancel) is registered without SIGNAL_RESTART
 * (docs/MUSL.md): an interrupted wait returns -EINTR, and the trampoline
 * shows musl's handler the `syscall` instruction of __kv_cp_syscall as
 * where the thread was, so it is ended there (thread/x86_64/syscall_cp.c).
 *
 * sigtimedwait has no kernel call: it is built from SIGNAL_SUSPEND and a
 * catching action (below; debt K238).
 */
#include "kovalen_impl.h"

#define L_SA_SIGINFO   4u
#define L_SA_ONSTACK   0x08000000u
#define L_SA_RESTART   0x10000000u
#define L_SA_NODEFER   0x40000000u
#define L_SA_RESETHAND 0x80000000u
#define L_SA_RESTORER  0x04000000u
#define L_SIG_DFL      0ul
#define L_SIG_IGN      1ul
#define L_SIGCANCEL    33
#define L_SIGCHLD      17

#define L_SI_USER      0
#define L_SI_KERNEL    0x80
#define L_SI_TKILL     (-6)
#define L_CLD_EXITED   1
#define L_CLD_KILLED   2

extern char __cp_begin[], __cp_end[];
hidden void __restore_rt(void);
extern hidden __thread volatile int *__kv_cp_flag __attribute__((tls_model("initial-exec")));

/* musl's struct k_sigaction (src/internal/ksigaction.h). */
struct kv_ksigaction {
	unsigned long handler;
	unsigned long flags;
	unsigned long restorer;
	unsigned long long mask;
};

/* What the program installed, by signal: the handler and its flags. */
static struct {
	unsigned long handler;
	unsigned long flags;
	unsigned long long mask;
} actions[SIGNAL_MAX + 1];

/* --------------------------------------------- the handler's frame -- */

struct kv_siginfo {
	int signo, errno_, code, pad;
	union {
		struct { int pid; unsigned uid; int status; } kill;
		struct { void *addr; } fault;
		char bytes[112];
	};
};
_Static_assert(sizeof(struct kv_siginfo) == 128, "siginfo_t");

struct kv_stack {
	void *sp;
	int flags;
	unsigned long size;
};

struct kv_ucontext {
	unsigned long flags;
	struct kv_ucontext *link;
	struct kv_stack stack;
	unsigned long long gregs[23];
	void *fpregs;
	unsigned long long reserved1[8];
	unsigned long long sigmask[16];
	unsigned long fpregs_mem[64];
};
_Static_assert(sizeof(struct kv_ucontext) == 936, "ucontext_t");

enum { R8, R9, R10, R11, R12, R13, R14, R15, RDI, RSI, RBP, RBX, RDX, RAX, RCX, RSP, RIP,
       EFL, CSGSFS, ERR, TRAPNO, OLDMASK, CR2 };

static void fill_siginfo(int sig, const struct signal_info *ki, struct kv_siginfo *si)
{
	__builtin_memset(si, 0, sizeof *si);
	si->signo = sig;
	switch (ki->code) {
	case SIGNAL_FROM_PROCESS:
		si->code = L_SI_USER;
		si->kill.pid = (int)ki->sender_pid;
		si->kill.uid = ki->sender_uid;
		break;
	case SIGNAL_FROM_THREAD:
		/* SIGTIMER (32) from the layer's timer thread (timer.c): musl's
		 * SIGEV_THREAD timers look for SI_TIMER. */
		si->code = sig == 32 ? -2 /* SI_TIMER */ : L_SI_TKILL;
		si->kill.pid = (int)ki->sender_pid;
		si->kill.uid = ki->sender_uid;
		break;
	case SIGNAL_FROM_FAULT:
		si->code = sig == SIGSEGV ? 1 /* SEGV_MAPERR */ : sig == SIGILL ? 2 /* ILL_ILLOPN */
		         : sig == SIGFPE ? 1 /* FPE_INTDIV */ : sig == SIGBUS ? 1 : L_SI_KERNEL;
		si->fault.addr = (void *)ki->fault_address;
		break;
	default:
		if (sig == L_SIGCHLD) {
			int code = ki->status;
			si->kill.pid = (int)ki->child_pid;
			if (code >= 0 && code <= 255) {
				si->code = L_CLD_EXITED;
				si->kill.status = code;
			} else {
				si->code = L_CLD_KILLED;
				si->kill.status = EXIT_IS_SIGNAL(code) ? EXIT_SIGNAL_NUMBER(code)
				                : code == EXIT_KILLED ? SIGKILL : SIGSEGV;
			}
		} else {
			si->code = L_SI_KERNEL;
			si->kill.pid = (int)ki->sender_pid;
		}
		break;
	}
}

/* Every handler the program installs runs through here. */
static void trampoline(int sig, struct signal_info *ki, struct signal_context *kc)
{
	unsigned long handler = actions[sig].handler;
	if (actions[sig].flags & L_SA_RESETHAND)
		actions[sig].handler = L_SIG_DFL;   /* the kernel did the same */

	struct kv_siginfo si;
	fill_siginfo(sig, ki, &si);

	struct kv_ucontext uc;
	__builtin_memset(&uc, 0, sizeof uc);
	struct signal_stack alt;
	if (KV3(SYS_SIGNAL, SIGNAL_ALTSTACK, 0, &alt) == 0) {
		uc.stack.sp = (void *)alt.base;
		uc.stack.flags = (int)alt.flags;
		uc.stack.size = alt.size;
	}
	unsigned long long *g = uc.gregs;
	g[R8] = kc->r8;   g[R9] = kc->r9;   g[R10] = kc->r10; g[R11] = kc->r11;
	g[R12] = kc->r12; g[R13] = kc->r13; g[R14] = kc->r14; g[R15] = kc->r15;
	g[RDI] = kc->rdi; g[RSI] = kc->rsi; g[RBP] = kc->rbp; g[RBX] = kc->rbx;
	g[RDX] = kc->rdx; g[RAX] = kc->rax; g[RCX] = kc->rcx; g[RSP] = kc->rsp;
	g[RIP] = kc->rip; g[EFL] = kc->rflags;
	g[CSGSFS] = 0x33;   /* user code segment, as Linux reports it */
	if (sig == SIGSEGV || sig == SIGBUS)
		g[CR2] = ki->fault_address;
	/* A cancellation point's wait interrupted: it was "at" the
	 * syscall instruction, as for Linux's restartable calls. */
	int moved = 0;
	if (kc->rip == (unsigned long long)(unsigned long)__cp_end &&
	    (long)kc->rax == -KE_INTR) {
		g[RIP] = kc->rip - 2;
		moved = 1;
	}
	uc.fpregs = kc->fpu;
	uc.sigmask[0] = kc->blocked;

	/* A handler is not inside the cancellation point it interrupted. */
	volatile int *cp = __kv_cp_flag;
	__kv_cp_flag = 0;
	((void (*)(int, void *, void *))handler)(sig, &si, &uc);
	__kv_cp_flag = cp;

	kc->r8 = g[R8];   kc->r9 = g[R9];   kc->r10 = g[R10]; kc->r11 = g[R11];
	kc->r12 = g[R12]; kc->r13 = g[R13]; kc->r14 = g[R14]; kc->r15 = g[R15];
	kc->rdi = g[RDI]; kc->rsi = g[RSI]; kc->rbp = g[RBP]; kc->rbx = g[RBX];
	kc->rdx = g[RDX]; kc->rax = g[RAX]; kc->rcx = g[RCX]; kc->rsp = g[RSP];
	kc->rflags = g[EFL];
	if (!(moved && g[RIP] == kc->rip - 2))
		kc->rip = g[RIP];
	kc->blocked = uc.sigmask[0];
}

/* ------------------------------------------------------- sigaction -- */

hidden long __kv_sigaction(long sig, const void *act_in, void *old_out, long size)
{
	if (size != 8)
		return -KE_INVAL;
	if (sig < 1 || sig > SIGNAL_MAX)
		return -KE_INVAL;
	const struct kv_ksigaction *act = act_in;
	struct signal_action k, kold;
	struct signal_action *kp = 0;
	unsigned long saved_handler = actions[sig].handler;
	unsigned long saved_flags = actions[sig].flags;
	unsigned long long saved_mask = actions[sig].mask;
	if (act) {
		if (sig == SIGKILL || sig == 19 /* SIGSTOP */)
			return -KE_INVAL;
		__builtin_memset(&k, 0, sizeof k);
		unsigned long f = act->flags;
		k.mask = act->mask;
		k.flags = ((f & L_SA_RESTART) && sig != L_SIGCANCEL ? SIGNAL_RESTART : 0) |
		          (f & L_SA_NODEFER ? SIGNAL_NODEFER : 0) |
		          (f & L_SA_RESETHAND ? SIGNAL_RESETHAND : 0) |
		          (f & L_SA_ONSTACK ? SIGNAL_ONSTACK : 0);
		if (act->handler == L_SIG_DFL || act->handler == L_SIG_IGN) {
			k.handler = act->handler == L_SIG_DFL ? SIGNAL_DEFAULT : SIGNAL_IGNORE;
		} else {
			k.handler = (uint64_t)(unsigned long)trampoline;
			k.restorer = (uint64_t)(unsigned long)__restore_rt;
		}
		/* The table first: a signal may arrive the moment the kernel
		 * has the new action. */
		actions[sig].handler = act->handler;
		actions[sig].flags = f & ~(unsigned long)L_SA_RESTORER;
		actions[sig].mask = act->mask;
		kp = &k;
	}
	long r = KV4(SYS_SIGNAL, SIGNAL_ACTION, sig, kp, &kold);
	if (r < 0) {
		actions[sig].handler = saved_handler;
		actions[sig].flags = saved_flags;
		actions[sig].mask = saved_mask;
		return __kv_err(r);
	}
	if (old_out) {
		struct kv_ksigaction *old = old_out;
		__builtin_memset(old, 0, sizeof *old);
		if (kold.handler == SIGNAL_DEFAULT || kold.handler == SIGNAL_IGNORE) {
			old->handler = kold.handler == SIGNAL_DEFAULT ? L_SIG_DFL : L_SIG_IGN;
			old->flags = saved_flags;
			old->mask = kold.mask;
		} else {
			old->handler = saved_handler;
			old->flags = saved_flags | L_SA_RESTORER;
			old->restorer = (unsigned long)__restore_rt;
			old->mask = saved_mask;
		}
	}
	return 0;
}

/* ------------------------------------------ the mask and waiting -- */

hidden long __kv_sigpending(void *set, long size)
{
	if (size != 8)
		return -KE_INVAL;
	return __kv_err(KV2(SYS_SIGNAL, SIGNAL_PENDING, set));
}

hidden long __kv_sigsuspend(const void *set, long size)
{
	if (size != 8)
		return -KE_INVAL;
	return __kv_err(KVB2(SYS_SIGNAL, SIGNAL_SUSPEND, set));
}

hidden long __kv_pause(void)
{
	uint64_t mask;
	KV4(SYS_SIGNAL, SIGNAL_MASK, SIGNAL_BLOCK, 0, &mask);
	return __kv_err(KVB2(SYS_SIGNAL, SIGNAL_SUSPEND, &mask));
}

hidden long __kv_sigaltstack(const void *ss, void *old)
{
	return __kv_err(KV3(SYS_SIGNAL, SIGNAL_ALTSTACK, ss, old));
}

/*
 * sigtimedwait(set, info, timeout): take one of `set`'s signals (which
 * the caller blocks) without running its handler. Kovalen can only
 * deliver a signal, so for the moment of the wait the signals of `set`
 * get a catching action (this file's `caught`), and SIGNAL_SUSPEND
 * unblocks them; the old actions are put back afterwards. With a
 * timeout, the pending set is looked at every few milliseconds instead
 * (Kovalen's SIGNAL_SUSPEND has no timeout). Debt K238: the catching
 * actions are the process's, so another thread that does not block
 * those signals can take one meanwhile; the waits are serialised.
 */
static int wait_lock;
static volatile int caught_signal;
static struct signal_info caught_info;

static void caught(int sig, struct signal_info *ki, struct signal_context *kc)
{
	(void)kc;
	caught_info = *ki;
	caught_signal = sig;
}

static void lock(void)
{
	while (__atomic_exchange_n(&wait_lock, 1, __ATOMIC_ACQUIRE))
		KV0(SYS_YIELD);
}

static void unlock(void)
{
	__atomic_store_n(&wait_lock, 0, __ATOMIC_RELEASE);
}

/* Take the lowest pending signal of `want` (pending now). */
static int take(uint64_t want, uint64_t blocked, struct signal_info *info)
{
	struct signal_action catch_action = {
		.handler = (uint64_t)(unsigned long)caught,
		.mask = ~0ull,
		.restorer = (uint64_t)(unsigned long)__restore_rt,
	};
	struct signal_action old[SIGNAL_MAX + 1];
	for (int s = 1; s <= SIGNAL_MAX; s++)
		if (want & SIGNAL_BIT(s))
			KV4(SYS_SIGNAL, SIGNAL_ACTION, s, &catch_action, &old[s]);
	caught_signal = 0;
	uint64_t mask = blocked & ~want;
	long r = 0;
	while (caught_signal == 0 && r != -KE_INTR)
		r = KVB2(SYS_SIGNAL, SIGNAL_SUSPEND, &mask);
	for (int s = 1; s <= SIGNAL_MAX; s++)
		if (want & SIGNAL_BIT(s))
			KV4(SYS_SIGNAL, SIGNAL_ACTION, s, &old[s], 0);
	*info = caught_info;
	return caught_signal;
}

hidden long __kv_sigtimedwait(const void *set_in, void *info_out, const void *timeout, long size)
{
	if (size != 8)
		return -KE_INVAL;
	uint64_t want = *(const uint64_t *)set_in & ~(SIGNAL_BIT(SIGKILL) | SIGNAL_BIT(19));
	unsigned long long deadline = 0;
	if (timeout) {
		const long *ts = timeout;
		if (ts[0] < 0 || ts[1] < 0 || ts[1] >= 1000000000L)
			return -KE_INVAL;
		unsigned long long ns = (unsigned long long)ts[0] * 1000000000ull + (unsigned long long)ts[1];
		deadline = __kv_monotonic_ns() + ns;
	}
	uint64_t blocked;
	KV4(SYS_SIGNAL, SIGNAL_MASK, SIGNAL_BLOCK, 0, &blocked);
	for (;;) {
		uint64_t pending = 0;
		KV2(SYS_SIGNAL, SIGNAL_PENDING, &pending);
		if (pending & want) {
			/* Only the lowest: the others stay pending. */
			uint64_t one = pending & want & -(pending & want);
			struct signal_info ki;
			lock();
			int sig = take(one, blocked, &ki);
			unlock();
			if (sig > 0) {
				if (info_out)
					fill_siginfo(sig, &ki, info_out);
				return sig;
			}
			continue;
		}
		if (timeout) {
			unsigned long long now = __kv_monotonic_ns();
			if (now >= deadline)
				return -KE_AGAIN;
			unsigned long long left = (deadline - now) / 1000000 + 1;
			long r = KVB2(SYS_SLEEP, left < 5 ? left : 5, 0);
			if (r == -KE_INTR)
				return -KE_INTR;
			continue;
		}
		/* Without a timeout: sleep until one of them (or another,
		 * unblocked signal) comes. */
		struct signal_info ki;
		lock();
		int sig = take(want, blocked, &ki);
		unlock();
		if (sig > 0) {
			if (info_out)
				fill_siginfo(sig, &ki, info_out);
			return sig;
		}
		return -KE_INTR;
	}
}

/* --------------------------------------------------------- sending -- */

hidden long __kv_kill(long pid, long sig)
{
	long self = KV0(SYS_GETPID);
	/* Process groups: Kovalen's groups are services' (abi/process.h,
	 * root only); a program's own group is taken to be itself. */
	if (pid == 0 || pid == -self)
		pid = self;
	else if (pid == -1)
		pid = self;     /* "everyone we may signal": only ourselves (K238) */
	else if (pid < 0)
		return -KE_SRCH;
	return __kv_err(KV3(SYS_SIGNAL, SIGNAL_SEND, pid, sig));
}

hidden long __kv_tgkill(long tgid, long tid, long sig)
{
	if (tgid != -1 && tgid != KV0(SYS_GETPID))
		return -KE_SRCH;
	if (tid <= 0)
		return -KE_INVAL;
	return __kv_err(KV3(SYS_SIGNAL, SIGNAL_SEND_THREAD, tid, sig));
}

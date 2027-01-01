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
 * sigtimedwait, sigwaitinfo and sigwait are SIGNAL_WAIT (K238), sigqueue
 * is SIGNAL_SEND_VALUE (the value arrives in si_value with SI_QUEUE), and
 * kill(0) and kill(-1) are SIGNAL_SEND_TREE and SIGNAL_SEND_ALL - the
 * caller with the programs it started, and every program it may signal
 * (docs/MUSL.md, abi/signal.h).
 */
#include "kovalen_impl.h"
#include "abi/program.h"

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
#define L_SI_QUEUE     (-1)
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
		struct { int pid; unsigned uid; unsigned long value; } queue;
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

static void fill_kinds(int sig, const struct signal_info *ki, struct kv_siginfo *si);

static void fill_siginfo(int sig, const struct signal_info *ki, struct kv_siginfo *si)
{
	__builtin_memset(si, 0, sizeof *si);
	si->signo = sig;
	fill_kinds(sig, ki, si);
	/* Taken, but not as a timer's (no value left for it, K241): a timer
	 * that waits for its signal to be taken waits no longer. */
	if (si->code != -2)
		__kv_timer_signal_dropped(sig);
}

static void fill_kinds(int sig, const struct signal_info *ki, struct kv_siginfo *si)
{
	switch (ki->code) {
	case SIGNAL_FROM_PROCESS:
		si->code = L_SI_USER;
		si->kill.pid = (int)ki->sender_pid;
		si->kill.uid = ki->sender_uid;
		break;
	case SIGNAL_FROM_QUEUE:
		/* A timer's signal (timer.c, K241): from this program's own
		 * helper, with the value that names the timer. */
		if ((ki->value >> 32) == 0x4b56544dull /* TIMER_MAGIC */ &&
		    ki->sender_pid == KV0(SYS_GETPID) &&
		    __kv_timer_taken(sig, ki->value, si) == 0) {
			si->code = -2;  /* SI_TIMER */
			break;
		}
		/* sigqueue / pthread_sigqueue (K238): si_value is the union
		 * sigval the sender gave, both of its members. */
		si->code = L_SI_QUEUE;
		si->queue.pid = (int)ki->sender_pid;
		si->queue.uid = ki->sender_uid;
		si->queue.value = (unsigned long)ki->value;
		break;
	case SIGNAL_FROM_THREAD:
		/* SIGTIMER (32) from the layer's timer thread (timer.c): musl's
		 * SIGEV_THREAD timers look for SI_TIMER. */
		si->code = sig == 32 ? -2 /* SI_TIMER */ : L_SI_TKILL;
		si->kill.pid = (int)ki->sender_pid;
		si->kill.uid = ki->sender_uid;
		break;
	case SIGNAL_FROM_FAULT:
		/* SEGV_ACCERR when a mapping is there that refuses the access
		 * (the kernel's SIGNAL_FAULT_PROTECTION, K1243), else
		 * SEGV_MAPERR: nothing is mapped there. */
		si->code = sig == SIGSEGV ? ((ki->fault_flags & SIGNAL_FAULT_PROTECTION)
		                             ? 2 /* SEGV_ACCERR */ : 1 /* SEGV_MAPERR */)
		         : sig == SIGILL ? 2 /* ILL_ILLOPN */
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

/*
 * A delivery that finds SIG_DFL or SIG_IGN in the table (audit 14): the
 * kernel queued it to the trampoline while a handler was installed, and
 * the action changed before the trampoline read the table - another
 * thread's sigaction or signal(), or SA_RESETHAND. Linux applies the
 * action in force when the signal is delivered, so this does too:
 * ignored, it is dropped; default, it is what the kernel's default does -
 * nothing for the signals the kernel ignores by default (SIGCHLD,
 * SIGMEMORY; proc/signal.c default_ignores), else the program ends by
 * the signal: the kernel's action is set to the default, the signal
 * unblocked and sent to this thread again, which the kernel then acts on
 * as it would have. (Before, the trampoline called address 0 or 1 and
 * the program died of SIGSEGV instead.)
 */
static void trampoline(int sig, struct signal_info *ki, struct signal_context *kc);

/* The kernel's action for what the table holds for `sig` now (handler
 * `h`): as sigaction sets it. */
static void kernel_action_of(int sig, unsigned long h, struct signal_action *k)
{
	__builtin_memset(k, 0, sizeof *k);
	unsigned long f = __atomic_load_n(&actions[sig].flags, __ATOMIC_RELAXED);
	k->mask = actions[sig].mask;
	k->flags = ((f & L_SA_RESTART) && sig != L_SIGCANCEL ? SIGNAL_RESTART : 0) |
	           (f & L_SA_NODEFER ? SIGNAL_NODEFER : 0) |
	           (f & L_SA_RESETHAND ? SIGNAL_RESETHAND : 0) |
	           (f & L_SA_ONSTACK ? SIGNAL_ONSTACK : 0);
	if (h == L_SIG_DFL || h == L_SIG_IGN) {
		k->handler = h == L_SIG_DFL ? SIGNAL_DEFAULT : SIGNAL_IGNORE;
	} else {
		k->handler = (uint64_t)(unsigned long)trampoline;
		k->restorer = (uint64_t)(unsigned long)__restore_rt;
	}
}

/*
 * (Fresh review of audit 14, F4.) The default is put in the kernel only
 * while the table still says SIG_DFL, judged with a compare-exchange as
 * the SA_RESETHAND path does, and checked again after the kernel call: a
 * handler another thread installs meanwhile (table first, then kernel)
 * would otherwise be overwritten in the kernel by this default for good,
 * and a terminating signal kill the program with a handler installed. If
 * the table changed, the kernel gets the table's action back and the
 * signal is sent again, for the new handler to take (or dropped if it is
 * now ignored), instead of ending the program.
 */
static void act_without_handler(int sig, unsigned long handler)
{
	if (handler == L_SIG_IGN || sig == L_SIGCHLD || sig == SIGMEMORY)
		return;
	uint64_t bit = SIGNAL_BIT(sig);
	long self = KV1(SYS_THREAD, THREAD_SELF);
	struct signal_action k;
	unsigned long now = L_SIG_DFL;
	if (__atomic_compare_exchange_n(&actions[sig].handler, &now, L_SIG_DFL, 0,
	                                __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
		__builtin_memset(&k, 0, sizeof k);
		k.handler = SIGNAL_DEFAULT;
		KV4(SYS_SIGNAL, SIGNAL_ACTION, sig, &k, 0);
		now = __atomic_load_n(&actions[sig].handler, __ATOMIC_ACQUIRE);
	}
	if (now != L_SIG_DFL) {
		/* A sigaction ran since the table said SIG_DFL: the kernel may
		 * hold a default (ours, or the earlier signal(SIG_DFL)'s) that
		 * its own kernel write hasn't replaced yet, or replaced before
		 * ours. Put the table's action in (the same as its own write). */
		kernel_action_of(sig, now, &k);
		KV4(SYS_SIGNAL, SIGNAL_ACTION, sig, &k, 0);
		if (now != L_SIG_IGN)
			KV3(SYS_SIGNAL, SIGNAL_SEND_THREAD, self, sig);
		return;
	}
	KV4(SYS_SIGNAL, SIGNAL_MASK, SIGNAL_UNBLOCK, &bit, 0);
	KV3(SYS_SIGNAL, SIGNAL_SEND_THREAD, self, sig);
}

/* Every handler the program installs runs through here. */
static void trampoline(int sig, struct signal_info *ki, struct signal_context *kc)
{
	unsigned long handler = __atomic_load_n(&actions[sig].handler, __ATOMIC_ACQUIRE);
	if (__atomic_load_n(&actions[sig].flags, __ATOMIC_RELAXED) & L_SA_RESETHAND) {
		/* The kernel did the same at this delivery. Only if the table
		 * still holds what was read: a handler another thread installed
		 * meanwhile (the kernel has the trampoline again) stays. */
		unsigned long expected = handler;
		__atomic_compare_exchange_n(&actions[sig].handler, &expected, L_SIG_DFL, 0,
		                            __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
	}

	struct kv_siginfo si;
	fill_siginfo(sig, ki, &si);
	if (handler == L_SIG_DFL || handler == L_SIG_IGN) {
		act_without_handler(sig, handler);
		return;
	}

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

/* Whether `sig` sent now would be thrown away (its action ignores it:
 * SIG_IGN, or SIG_DFL for SIGCHLD, as the kernel's default_ignores) -
 * unless blocked. For timer.c's helper (no TLS: only the table read). */
hidden int __kv_signal_discarded(int sig)
{
	if (sig < 1 || sig > SIGNAL_MAX)
		return 1;
	unsigned long h = __atomic_load_n(&actions[sig].handler, __ATOMIC_ACQUIRE);
	return h == L_SIG_IGN || (h == L_SIG_DFL && sig == L_SIGCHLD);
}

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
		int plain = act->handler == L_SIG_DFL || act->handler == L_SIG_IGN;
		if (plain) {
			k.handler = act->handler == L_SIG_DFL ? SIGNAL_DEFAULT : SIGNAL_IGNORE;
		} else {
			k.handler = (uint64_t)(unsigned long)trampoline;
			k.restorer = (uint64_t)(unsigned long)__restore_rt;
		}
		kp = &k;
		/* The order (audit 14): a handler goes into the table first, a
		 * signal may reach the trampoline the moment the kernel has the
		 * new action; SIG_DFL or SIG_IGN goes to the kernel first, so
		 * while the kernel can still send a signal to the trampoline
		 * the table holds the old handler (the trampoline copes with
		 * DFL and IGN anyway, for SA_RESETHAND and other threads). */
		if (plain) {
			long r = KV4(SYS_SIGNAL, SIGNAL_ACTION, sig, kp, &kold);
			if (r < 0)
				return __kv_err(r);
			actions[sig].flags = f & ~(unsigned long)L_SA_RESTORER;
			actions[sig].mask = act->mask;
			__atomic_store_n(&actions[sig].handler, act->handler, __ATOMIC_RELEASE);
		} else {
			actions[sig].flags = f & ~(unsigned long)L_SA_RESTORER;
			actions[sig].mask = act->mask;
			__atomic_store_n(&actions[sig].handler, act->handler, __ATOMIC_RELEASE);
			long r = KV4(SYS_SIGNAL, SIGNAL_ACTION, sig, kp, &kold);
			if (r < 0) {
				actions[sig].flags = saved_flags;
				actions[sig].mask = saved_mask;
				__atomic_store_n(&actions[sig].handler, saved_handler, __ATOMIC_RELEASE);
				return __kv_err(r);
			}
		}
	} else {
		long r = KV4(SYS_SIGNAL, SIGNAL_ACTION, sig, 0, &kold);
		if (r < 0)
			return __kv_err(r);
	}
	/* Ignored now: the kernel threw away what was queued of it, the
	 * timers' signals too (timer.c, K241). */
	if (act && __kv_signal_discarded((int)sig))
		__kv_timer_signal_dropped((int)sig);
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

/*
 * The alternate stack's minimum (K1244). A handler on it needs the
 * kernel's frame (AT_MINSIGSTKSZ: 200 bytes, the FPU image - 512, 832
 * with AVX, 2688 with AVX-512 - and 64 of alignment), then the
 * trampoline above (its frame holds the siginfo_t, 128 bytes, and the
 * ucontext_t, 936: 1200 bytes at the handler's call, measured from the
 * object code; KV_TRAMPOLINE_STACK leaves room for a compiler's change),
 * then the handler's own frame (KV_HANDLER_ROOM, as Linux's MINSIGSTKSZ
 * leaves about 1 KB past its frame). Never below MINSIGSTKSZ (6144, the
 * most any processor Kovalen runs on takes today): musl's sigaltstack
 * refuses less, and sysconf(_SC_MINSIGSTKSZ) says this.
 */
#define KV_TRAMPOLINE_STACK 1536
#define KV_HANDLER_ROOM     1024
#define KV_FRAME_WORST      (200 + 2688 + 64)   /* a kernel without AT_MINSIGSTKSZ */
#define L_MINSIGSTKSZ       6144                /* arch/x86_64/bits/signal.h (patch 0013) */
#define L_SS_DISABLE        2

hidden unsigned long __getauxval(unsigned long);       /* (musl's own) */

hidden long __kv_minsigstksz(void)
{
	unsigned long frame = __getauxval(AT_MINSIGSTKSZ);
	if (frame == 0 || frame > (1ul << 20))
		frame = KV_FRAME_WORST;         /* (an older kernel; nonsense) */
	unsigned long need = (frame + KV_TRAMPOLINE_STACK + KV_HANDLER_ROOM + 63) & ~63ul;
	return need < L_MINSIGSTKSZ ? L_MINSIGSTKSZ : (long)need;
}

hidden long __kv_sigaltstack(const void *ss, void *old)
{
	/* The same layout as the kernel's struct signal_stack (Linux's
	 * stack_t). A stack smaller than a handler needs is refused here,
	 * whatever the caller's headers said MINSIGSTKSZ was: the trampoline
	 * would otherwise run below the stack it was given. */
	if (ss != 0) {
		struct signal_stack s;
		__builtin_memcpy(&s, ss, sizeof s);
		if (!(s.flags & L_SS_DISABLE) && s.size < (unsigned long)__kv_minsigstksz())
			return -KE_NOMEM;
	}
	return __kv_err(KV3(SYS_SIGNAL, SIGNAL_ALTSTACK, ss, old));
}

/*
 * sigtimedwait(set, info, timeout), and so sigwaitinfo and sigwait: take
 * one of `set`'s signals (which the caller normally blocks) without
 * running its handler - the kernel's SIGNAL_WAIT (K238), which sleeps
 * until one is pending, another signal interrupts (EINTR) or the
 * timeout passes (EAGAIN), and hands back the kernel's signal_info.
 */
hidden long __kv_sigtimedwait(const void *set_in, void *info_out, const void *timeout, long size)
{
	if (size != 8)
		return -KE_INVAL;
	uint64_t want = *(const uint64_t *)set_in & ~(SIGNAL_BIT(SIGKILL) | SIGNAL_BIT(19));
	unsigned long long ns = TIMEOUT_FOREVER;
	if (timeout) {
		const long *ts = timeout;
		if (ts[0] < 0 || ts[1] < 0 || ts[1] >= 1000000000L)
			return -KE_INVAL;
		/* Beyond ~584 years: as good as for ever. */
		ns = (unsigned long)ts[0] >= 18000000000ul ? TIMEOUT_FOREVER - 1
		   : (unsigned long long)ts[0] * 1000000000ull + (unsigned long long)ts[1];
	}
	struct signal_info ki;
	long sig = KVB4(SYS_SIGNAL, SIGNAL_WAIT, &want, &ki, ns);
	if (sig < 0)
		return __kv_err(sig);
	if (info_out)
		fill_siginfo((int)sig, &ki, info_out);
	return sig;
}

/* --------------------------------------------------------- sending -- */

hidden long __kv_kill(long pid, long sig)
{
	/* Process groups: Kovalen's groups are services' (abi/process.h,
	 * root only), and a program reports itself as its own group. For
	 * kill, "our group" is ourselves and the programs we started
	 * (SIGNAL_SEND_TREE); -1 is every program we may signal but
	 * process 1, the services and ourselves (SIGNAL_SEND_ALL). Another
	 * program's group (-pid) is ESRCH, as no program is in it (K238). */
	if (pid == 0 || (pid < -1 && pid == -KV0(SYS_GETPID)))
		return __kv_err(KV2(SYS_SIGNAL, SIGNAL_SEND_TREE, sig));
	if (pid == -1)
		return __kv_err(KV2(SYS_SIGNAL, SIGNAL_SEND_ALL, sig));
	if (pid < 0)
		return -KE_SRCH;
	return __kv_err(KV3(SYS_SIGNAL, SIGNAL_SEND, pid, sig));
}

/* sigqueue's rt_sigqueueinfo(pid, sig, siginfo_t *): the value is
 * si_value (offset 24); the kernel fills in who sent it (K238). */
hidden long __kv_sigqueueinfo(long pid, long sig, const void *info)
{
	if (!info)
		return -KE_FAULT;
	if (pid <= 0)
		return -KE_SRCH;            /* one process, as on Linux */
	uint64_t value;
	__builtin_memcpy(&value, (const char *)info + 24, sizeof value);
	return __kv_err(KV4(SYS_SIGNAL, SIGNAL_SEND_VALUE, pid, sig, value));
}

/* pthread_sigqueue's rt_tgsigqueueinfo(tgid, tid, sig, siginfo_t *). */
hidden long __kv_tgsigqueueinfo(long tgid, long tid, long sig, const void *info)
{
	if (!info)
		return -KE_FAULT;
	if (tgid != KV0(SYS_GETPID))
		return -KE_SRCH;
	if (tid <= 0)
		return -KE_INVAL;
	uint64_t value;
	__builtin_memcpy(&value, (const char *)info + 24, sizeof value);
	return __kv_err(KV4(SYS_SIGNAL, SIGNAL_SEND_THREAD_VALUE, tid, sig, value));
}

hidden long __kv_tgkill(long tgid, long tid, long sig)
{
	if (tgid != -1 && tgid != KV0(SYS_GETPID))
		return -KE_SRCH;
	if (tid <= 0)
		return -KE_INVAL;
	return __kv_err(KV3(SYS_SIGNAL, SIGNAL_SEND_THREAD, tid, sig));
}

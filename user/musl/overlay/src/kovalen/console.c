/*
 * console.c - the console as a terminal: its size (SYS_CONSOLE_INFO), its
 * termios (SYS_CONSOLE_MODE), and input read ahead for poll and select.
 *
 * The console is not a handle, so SYS_HANDLE_WAIT can't watch it. To know
 * whether it has input, poll reads it with a timeout (SYS_CONSOLE_READ's
 * CONSOLE_READ_TIMEOUT) into a small buffer here; read() on the console
 * takes from that buffer first.
 *
 * TERMIOS. The kernel keeps the console's mode (abi/syscall.h,
 * SYS_CONSOLE_MODE): line mode or not, echo, Ctrl+C as a signal or a
 * byte, Enter as '\n' or '\r', VMIN and VTIME. TCGETS builds a termios
 * from it, TCSETS* set it from one: ICANON, ECHO, ISIG, ICRNL and
 * VMIN/VTIME are honoured; every other flag is accepted and TCGETS then
 * reports what the console really does (docs/MUSL.md section 5.5).
 *
 * Kovalen's default mode is "keys as typed, no echo" - its own programs
 * edit lines themselves. A Linux program expects a terminal that reads
 * lines with echo, so the first time a program reads the console and
 * nobody has set a mode on it (depth 0), the layer sets line mode with
 * echo and signals (console_prepare). The kernel puts the mode back when
 * the program ends, however it ends.
 */
#include "kovalen_impl.h"

#define AHEAD 512

static char ahead[AHEAD];
static unsigned ahead_start, ahead_end;
static int ahead_lock;

static void lock(void)
{
	while (__atomic_exchange_n(&ahead_lock, 1, __ATOMIC_ACQUIRE))
		KV0(SYS_YIELD);
}

static void unlock(void)
{
	__atomic_store_n(&ahead_lock, 0, __ATOMIC_RELEASE);
}

/* What was read ahead, up to size bytes; 0 if nothing. */
hidden long __kv_console_take(void *buffer, unsigned long size)
{
	if (__atomic_load_n(&ahead_end, __ATOMIC_ACQUIRE) == 0)
		return 0;
	lock();
	unsigned long n = ahead_end - ahead_start;
	if (n > size)
		n = size;
	__builtin_memcpy(buffer, ahead + ahead_start, n);
	ahead_start += (unsigned)n;
	if (ahead_start == ahead_end)
		ahead_start = ahead_end = 0;
	unlock();
	return (long)n;
}

/* Has the console input? Waits up to timeout_ms (< 0: as long as it
 * takes). 1 yes, 0 no, or -error (-EINTR). */
hidden int __kv_console_ready(long timeout_ms)
{
	if (__atomic_load_n(&ahead_end, __ATOMIC_ACQUIRE) != 0)
		return 1;
	__kv_console_prepare();
	char buffer[AHEAD];
	long n = timeout_ms < 0 ? KVB2(SYS_CONSOLE_READ, buffer, sizeof buffer)
	                        : KVB4(SYS_CONSOLE_READ, buffer, sizeof buffer,
	                               CONSOLE_READ_TIMEOUT, timeout_ms);
	if (n <= 0)
		return n == 0 ? 0 : (int)__kv_err(n);
	lock();
	/* Another thread may have read ahead too: keep both, in order. */
	unsigned room = AHEAD - ahead_end;
	if ((unsigned long)n > room)
		n = room;           /* (cannot happen with one reader) */
	__builtin_memcpy(ahead + ahead_end, buffer, (unsigned long)n);
	__atomic_store_n(&ahead_end, ahead_end + (unsigned)n, __ATOMIC_RELEASE);
	unlock();
	return 1;
}

/* ------------------------------------------------ the console's mode -- */

/* What a Linux terminal does when nobody changed it. */
#define LINUX_MODE (CONSOLE_LINE_MODE | CONSOLE_ECHO | CONSOLE_SIGNALS)

static int prepared;            /* the mode was looked at (or set) once */

/* Before the first read: line mode with echo, unless a program (this
 * one, or the one that started it) has set a mode already - then that
 * one is used, as a Unix program inherits its terminal's. */
hidden void __kv_console_prepare(void)
{
	if (__atomic_load_n(&prepared, __ATOMIC_ACQUIRE))
		return;
	struct console_mode mode;
	if (KV3(SYS_CONSOLE_MODE, CONSOLE_MODE_GET, &mode, 0) < 0)
		return;
	if (mode.depth == 0) {
		struct console_mode linux_mode = { .flags = LINUX_MODE, .min = 1, .time = 0 };
		/* Waits until this program is in the foreground (as the read
		 * would); interrupted: tried again at the next read. */
		if (KV3(SYS_CONSOLE_MODE, CONSOLE_MODE_SET, &linux_mode, 0) < 0)
			return;
	}
	__atomic_store_n(&prepared, 1, __ATOMIC_RELEASE);
}

/* ------------------------------------------------- terminal ioctls -- */

#define L_TCGETS      0x5401
#define L_TCSETS      0x5402
#define L_TCSETSW     0x5403
#define L_TCSETSF     0x5404
#define L_TCSBRK      0x5409
#define L_TCXONC      0x540A
#define L_TCFLSH      0x540B
#define L_TIOCGPGRP   0x540F
#define L_TIOCSPGRP   0x5410
#define L_TIOCGWINSZ  0x5413
#define L_TIOCSWINSZ  0x5414

/* The kernel's struct termios (what TCGETS writes: 36 bytes). */
struct kv_termios {
	unsigned iflag, oflag, cflag, lflag;
	unsigned char line;
	unsigned char cc[19];
};

#define L_ICRNL   0000400u
#define L_OPOST   0000001u
#define L_ONLCR   0000004u
#define L_B38400  0000017u
#define L_CS8     0000060u
#define L_CREAD   0000200u
#define L_ISIG    0000001u
#define L_ICANON  0000002u
#define L_ECHO    0000010u
#define L_ECHOE   0000020u
#define L_ECHOK   0000040u
#define L_ECHOCTL 0001000u
#define L_ECHOKE  0004000u

#define L_VINTR   0
#define L_VERASE  2
#define L_VKILL   3
#define L_VEOF    4
#define L_VTIME   5
#define L_VMIN    6
#define L_VWERASE 14

/* The termios of a mode: what the console really does. Flags it can't
 * do are not reported, whatever was asked (no flow control: no IXON; no
 * job control or Ctrl+V: no VSUSP, VLNEXT, IEXTEN); output is always
 * translated (OPOST, ONLCR); the speed is a constant. */
static void mode_to_termios(const struct console_mode *mode, struct kv_termios *t)
{
	__builtin_memset(t, 0, sizeof *t);
	t->iflag = (mode->flags & CONSOLE_ENTER_CR) ? 0 : L_ICRNL;
	t->oflag = L_OPOST | L_ONLCR;
	t->cflag = L_B38400 | L_CS8 | L_CREAD;
	if (mode->flags & CONSOLE_SIGNALS)
		t->lflag |= L_ISIG;
	if (mode->flags & CONSOLE_LINE_MODE)
		t->lflag |= L_ICANON;
	if (mode->flags & CONSOLE_ECHO)
		/* Erasing rubs the characters out; control bytes show as ^X. */
		t->lflag |= L_ECHO | L_ECHOE | L_ECHOK | L_ECHOKE | L_ECHOCTL;
	t->cc[L_VINTR] = 3;         /* ^C                               */
	t->cc[L_VERASE] = 010;      /* Backspace sends ^H (DEL works too) */
	t->cc[L_VKILL] = 025;       /* ^U                               */
	t->cc[L_VEOF] = 4;          /* ^D                               */
	t->cc[L_VWERASE] = 027;     /* ^W                               */
	t->cc[L_VTIME] = mode->time;
	t->cc[L_VMIN] = mode->min;
}

static void termios_to_mode(const struct kv_termios *t, struct console_mode *mode)
{
	__builtin_memset(mode, 0, sizeof *mode);
	if (t->lflag & L_ICANON)
		mode->flags |= CONSOLE_LINE_MODE;
	if (t->lflag & L_ECHO)
		mode->flags |= CONSOLE_ECHO;
	if (t->lflag & L_ISIG)
		mode->flags |= CONSOLE_SIGNALS;
	if (!(t->iflag & L_ICRNL))
		mode->flags |= CONSOLE_ENTER_CR;
	mode->min = t->cc[L_VMIN];
	mode->time = t->cc[L_VTIME];
}

hidden long __kv_console_ioctl(long request, long arg)
{
	switch (request) {
	case L_TIOCGWINSZ: {
		struct console_info info;
		long r = KV1(SYS_CONSOLE_INFO, &info);
		if (r < 0) {
			info.columns = 80;
			info.rows = 25;
		}
		unsigned short *ws = (unsigned short *)arg;
		ws[0] = (unsigned short)info.rows;
		ws[1] = (unsigned short)info.columns;
		ws[2] = 0;
		ws[3] = 0;
		return 0;
	}
	case L_TIOCSWINSZ:
		return -KE_INVAL;           /* the console decides its size */
	case L_TCGETS: {
		struct console_mode mode;
		long r = KV3(SYS_CONSOLE_MODE, CONSOLE_MODE_GET, &mode, 0);
		if (r < 0)
			return __kv_err(r);
		/* Nobody set one yet: what the first read will set. */
		if (mode.depth == 0 && !__atomic_load_n(&prepared, __ATOMIC_ACQUIRE)) {
			mode.flags = LINUX_MODE;
			mode.min = 1;
			mode.time = 0;
		}
		mode_to_termios(&mode, (struct kv_termios *)arg);
		return 0;
	}
	case L_TCSETS:
	case L_TCSETSW:             /* output is written at once: nothing to drain */
	case L_TCSETSF: {
		if (!arg)
			return -KE_FAULT;
		struct console_mode mode;
		termios_to_mode((const struct kv_termios *)arg, &mode);
		long r = KV3(SYS_CONSOLE_MODE,
		             request == L_TCSETSF ? CONSOLE_MODE_SET_FLUSH : CONSOLE_MODE_SET,
		             &mode, 0);
		if (r < 0)
			return __kv_err(r);
		__atomic_store_n(&prepared, 1, __ATOMIC_RELEASE);
		if (request == L_TCSETSF) {
			lock();
			ahead_start = ahead_end = 0;
			unlock();
		}
		return 0;
	}
	case L_TCFLSH:
		if (arg == 0 || arg == 2) { /* TCIFLUSH, TCIOFLUSH */
			/* The kernel forgets what was typed: the same mode set
			 * again, with a flush. */
			__kv_console_prepare();
			struct console_mode mode;
			long r = KV3(SYS_CONSOLE_MODE, CONSOLE_MODE_GET, &mode, 0);
			if (r == 0)
				r = KV3(SYS_CONSOLE_MODE, CONSOLE_MODE_SET_FLUSH, &mode, 0);
			if (r < 0)
				return __kv_err(r);
			lock();
			ahead_start = ahead_end = 0;
			unlock();
		}
		return 0;
	case L_TCSBRK:
	case L_TCXONC:
		return 0;
	case L_TIOCGPGRP:
		*(int *)arg = (int)KV0(SYS_GETPID);
		return 0;
	case L_TIOCSPGRP:
		return 0;
	default:
		return -KE_INVAL;
	}
}

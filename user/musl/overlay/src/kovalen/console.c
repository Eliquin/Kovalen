/*
 * console.c - the console as a terminal: its size and modes
 * (SYS_CONSOLE_INFO), and input read ahead for poll and select.
 *
 * The console is not a handle, so SYS_HANDLE_WAIT can't watch it. To know
 * whether it has input, poll reads it with a timeout (SYS_CONSOLE_READ's
 * CONSOLE_READ_TIMEOUT) into a small buffer here; read() on the console
 * takes from that buffer first.
 *
 * Kovalen's console always reads lines with echo (abi/syscall.h,
 * SYS_CONSOLE_INFO): TCGETS reports exactly that, and TCSETS accepts the
 * settings that keep it (and -EINVAL for raw or no-echo modes, debt K235).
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
#define L_IXON    0002000u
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
#define L_IEXTEN  0100000u

static void console_termios(struct kv_termios *t)
{
	__builtin_memset(t, 0, sizeof *t);
	t->iflag = L_ICRNL | L_IXON;
	t->oflag = L_OPOST | L_ONLCR;
	t->cflag = L_B38400 | L_CS8 | L_CREAD;
	t->lflag = L_ISIG | L_ICANON | L_ECHO | L_ECHOE | L_ECHOK | L_ECHOCTL | L_ECHOKE | L_IEXTEN;
	t->cc[0] = 3;        /* VINTR  ^C */
	t->cc[1] = 034;      /* VQUIT  ^\ */
	t->cc[2] = 0177;     /* VERASE    */
	t->cc[3] = 025;      /* VKILL  ^U */
	t->cc[4] = 4;        /* VEOF   ^D */
	t->cc[6] = 1;        /* VMIN      */
	t->cc[8] = 021;      /* VSTART ^Q */
	t->cc[9] = 023;      /* VSTOP  ^S */
	t->cc[10] = 032;     /* VSUSP  ^Z */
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
	case L_TCGETS:
		console_termios((struct kv_termios *)arg);
		return 0;
	case L_TCSETS:
	case L_TCSETSW:
	case L_TCSETSF: {
		const struct kv_termios *t = (const struct kv_termios *)arg;
		/* Line mode with echo is all Kovalen's console does. */
		if ((t->lflag & (L_ICANON | L_ECHO)) != (L_ICANON | L_ECHO))
			return -KE_INVAL;
		if (request == L_TCSETSF)
			ahead_start = ahead_end = 0;
		return 0;
	}
	case L_TCFLSH:
		if (arg == 0 || arg == 2)   /* TCIFLUSH, TCIOFLUSH */
			ahead_start = ahead_end = 0;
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

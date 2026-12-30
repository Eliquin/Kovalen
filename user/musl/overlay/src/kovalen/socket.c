/*
 * socket.c - BSD sockets on Kovalen's SYS_SOCKET (abi/socket.h): TCP and
 * UDP over IPv4. Linux's sockaddr_in (network byte order) becomes
 * Kovalen's socket_address (host order); options and flags are
 * translated one by one. What Kovalen has no equivalent for answers as a
 * Linux kernel without that feature would: AF_INET6 and AF_UNIX
 * (EAFNOSUPPORT), MSG_PEEK and MSG_OOB (EOPNOTSUPP), unknown options
 * (ENOPROTOOPT). A UDP socket's descriptor is marked KV_FDF_DATAGRAM, and
 * receives with SOCKET_RECV_DATAGRAM: a datagram cut short to fit the
 * buffer is reported as Linux does (MSG_TRUNC, G7), never passed off as
 * a whole one.
 *
 * Sending on a stream after shutdown or the peer's reset is -EPIPE and,
 * as on Linux, SIGPIPE to the sending thread unless MSG_NOSIGNAL was
 * given (K465): send, sendto, sendmsg, sendmmsg, and write/writev on a
 * socket (fd.c). The signal is raised here, in the C library, not by the
 * kernel: Kovalen's own SOCKET_SEND has no flags to say "no signal", and
 * native callers (kv_tls, fetch, the services) get the error alone, as
 * the ABI always promised (abi/socket.h). A pipe's SIGPIPE stays the
 * kernel's (proc/pipe.c).
 */
#include "kovalen_impl.h"

#define L_AF_UNIX   1
#define L_AF_INET   2
#define L_AF_INET6  10
#define L_SOCK_STREAM 1
#define L_SOCK_DGRAM  2
#define L_SOCK_NONBLOCK 04000
#define L_SOCK_CLOEXEC  02000000
#define L_IPPROTO_TCP 6
#define L_IPPROTO_UDP 17

#define KE_AFNOSUPPORT    97
#define KE_PROTONOSUPPORT 93
#define KE_NOPROTOOPT     92
#define KE_NOTSOCK        88
#define KE_DESTADDRREQ    89


struct kv_sockaddr_in {
	unsigned short family;
	unsigned short port;        /* network order */
	unsigned int   address;     /* network order */
	unsigned char  zero[8];
};

static unsigned short swap16(unsigned short v)
{
	return (unsigned short)((v >> 8) | (v << 8));
}

static unsigned int swap32(unsigned int v)
{
	return __builtin_bswap32(v);
}

static long from_linux(const void *addr, long len, struct socket_address *out)
{
	if (addr == 0 || len < 2)
		return -KE_INVAL;
	unsigned short family = *(const unsigned short *)addr;
	if (family != L_AF_INET)
		return family == L_AF_INET6 || family == L_AF_UNIX ? -KE_AFNOSUPPORT : -KE_AFNOSUPPORT;
	if ((unsigned long)len < sizeof(struct kv_sockaddr_in))
		return -KE_INVAL;
	const struct kv_sockaddr_in *in = addr;
	out->address = swap32(in->address);
	out->port = swap16(in->port);
	out->reserved = 0;
	return 0;
}

/* Write a Kovalen address as sockaddr_in into (addr, *lenp), cut to fit
 * as Linux does; *lenp becomes the full size. */
static void to_linux(const struct socket_address *a, void *addr, unsigned *lenp)
{
	if (addr == 0 || lenp == 0)
		return;
	struct kv_sockaddr_in in;
	__builtin_memset(&in, 0, sizeof in);
	in.family = L_AF_INET;
	in.port = swap16(a->port);
	in.address = swap32(a->address);
	unsigned n = *lenp < sizeof in ? *lenp : (unsigned)sizeof in;
	__builtin_memcpy(addr, &in, n);
	*lenp = sizeof in;
}

static long socket_handle(long fd, int *h)
{
	unsigned long long e = __kv_fd_get(fd);
	if (e == 0)
		return -KE_BADF;
	if (KV_FD_KIND(e) != KV_FD_SOCKET)
		return -KE_NOTSOCK;
	*h = KV_FD_HANDLE(e);
	return 0;
}

static long install(long h, long type_flags, int datagram)
{
	unsigned f = ((type_flags & L_SOCK_CLOEXEC) ? KV_FDF_CLOEXEC : 0) |
	             ((type_flags & L_SOCK_NONBLOCK) ? KV_FDF_NONBLOCK : 0) |
	             (datagram ? KV_FDF_DATAGRAM : 0);
	__kv_set_handle_path((int)h, "");
	return __kv_fd_install(kv_fd_entry((int)h, KV_FD_SOCKET, f), 0);
}

hidden long __kv_socket(long domain, long type, long protocol)
{
	if (domain != L_AF_INET)
		return -KE_AFNOSUPPORT;
	long base = type & ~(long)(L_SOCK_NONBLOCK | L_SOCK_CLOEXEC);
	unsigned kt;
	if (base == L_SOCK_STREAM && (protocol == 0 || protocol == L_IPPROTO_TCP))
		kt = SOCKET_STREAM;
	else if (base == L_SOCK_DGRAM && (protocol == 0 || protocol == L_IPPROTO_UDP))
		kt = SOCKET_DATAGRAM;
	else if (base == L_SOCK_STREAM || base == L_SOCK_DGRAM)
		return -KE_PROTONOSUPPORT;
	else
		return -KE_PROTONOSUPPORT;
	__kv_std_resolve();
	long h = KV3(SYS_SOCKET, SOCKET_CREATE, kt, (type & L_SOCK_NONBLOCK) ? SOCKET_NONBLOCK : 0);
	if (h < 0)
		return __kv_err(h);
	return install(h, type, kt == SOCKET_DATAGRAM);
}

hidden long __kv_socketpair(long domain, long type, long protocol, int *fds)
{
	(void)type; (void)protocol; (void)fds;
	return domain == L_AF_UNIX ? -KE_OPNOTSUPP : -KE_AFNOSUPPORT;
}

hidden long __kv_bind(long fd, const void *addr, long len)
{
	int h;
	long r = socket_handle(fd, &h);
	struct socket_address a;
	if (r == 0)
		r = from_linux(addr, len, &a);
	return r < 0 ? r : __kv_err(KV3(SYS_SOCKET, SOCKET_BIND, h, &a));
}

hidden long __kv_connect(long fd, const void *addr, long len)
{
	int h;
	long r = socket_handle(fd, &h);
	struct socket_address a;
	if (r == 0)
		r = from_linux(addr, len, &a);
	return r < 0 ? r : __kv_err(KVB3(SYS_SOCKET, SOCKET_CONNECT, h, &a));
}

hidden long __kv_listen(long fd, long backlog)
{
	int h;
	long r = socket_handle(fd, &h);
	if (backlog < 1)
		backlog = 1;
	if (backlog > SOCKET_BACKLOG_MAX)
		backlog = SOCKET_BACKLOG_MAX;
	return r < 0 ? r : __kv_err(KV3(SYS_SOCKET, SOCKET_LISTEN, h, backlog));
}

hidden long __kv_accept4(long fd, void *addr, unsigned *lenp, long flags)
{
	if (flags & ~(long)(L_SOCK_NONBLOCK | L_SOCK_CLOEXEC))
		return -KE_INVAL;
	int h;
	long r = socket_handle(fd, &h);
	if (r < 0)
		return r;
	struct socket_address peer;
	__kv_std_resolve();
	long n = KVB3(SYS_SOCKET, SOCKET_ACCEPT, h, &peer);
	/* Taken or none waiting: an edge-triggered epoll entry for the
	 * listener re-arms (events.c, K645), so a connection still queued,
	 * or one that comes later, is reported. */
	__kv_again(fd, 0);
	if (n < 0)
		return __kv_err(n);
	if (flags & L_SOCK_NONBLOCK)
		KV4(SYS_SOCKET, SOCKET_SETOPT, n, SOCKET_OPT_NONBLOCK, 1);
	to_linux(&peer, addr, lenp);
	return install(n, flags, 0);                  /* (always a stream) */
}

hidden long __kv_shutdown(long fd, long how)
{
	int h;
	long r = socket_handle(fd, &h);
	if (r < 0)
		return r;
	if (how < 0 || how > 2)
		return -KE_INVAL;
	return __kv_err(KV3(SYS_SOCKET, SOCKET_SHUTDOWN, h, how + 1));
}

hidden long __kv_sockname(long fd, void *addr, unsigned *lenp, int peer)
{
	int h;
	long r = socket_handle(fd, &h);
	if (r < 0)
		return r;
	struct socket_address a;
	r = KV4(SYS_SOCKET, SOCKET_NAME, h, &a, peer);
	if (r < 0)
		return __kv_err(r);
	to_linux(&a, addr, lenp);
	return 0;
}

/* ------------------------------------------------- sending, receiving -- */

#define L_MSG_OOB      1
#define L_MSG_PEEK     2
#define L_MSG_TRUNC    0x20
#define L_MSG_DONTWAIT 0x40
#define L_MSG_EOR      0x80
#define L_MSG_WAITALL  0x100
#define L_MSG_NOSIGNAL 0x4000
#define L_MSG_MORE     0x8000

/* K465: the error of a send on a socket; -EPIPE also sends SIGPIPE to
 * this thread (as Linux's send does unless MSG_NOSIGNAL). The signal is
 * pending when the call returns, so a handler runs, or the default
 * action ends the program, before the caller sees EPIPE - Linux's order.
 * Ignored or blocked, only the error is left. SIGNAL_SEND_THREAD to
 * ourselves cannot be refused; were it to fail, EPIPE still stands. */
hidden long __kv_send_result(long r, int nosignal)
{
	if (r == -KE_PIPE && !nosignal) {
		long tid = KV1(SYS_THREAD, THREAD_SELF);    /* (the whole id) */
		(void)KV3(SYS_SIGNAL, SIGNAL_SEND_THREAD, tid, SIGPIPE);
	}
	return r;
}

/* MSG_DONTWAIT on a blocking socket: non-blocking for this one call
 * (another thread using the same socket meanwhile sees it too). */
static int dontwait_begin(int h, long flags)
{
	if (!(flags & L_MSG_DONTWAIT))
		return 0;
	if (KV3(SYS_SOCKET, SOCKET_GETOPT, h, SOCKET_OPT_NONBLOCK) == 1)
		return 0;
	KV4(SYS_SOCKET, SOCKET_SETOPT, h, SOCKET_OPT_NONBLOCK, 1);
	return 1;
}

static void dontwait_end(int h, int was)
{
	if (was)
		KV4(SYS_SOCKET, SOCKET_SETOPT, h, SOCKET_OPT_NONBLOCK, 0);
}

static long sock_err(long r)
{
	return r == -KE_PERM ? -KE_BADF : __kv_err(r);
}

hidden long __kv_sendto(long fd, const void *data, long size, long flags, const void *addr,
                        long alen)
{
	int h;
	long r = socket_handle(fd, &h);
	if (r < 0)
		return r;
	if (flags & L_MSG_OOB)
		return -KE_OPNOTSUPP;
	struct socket_address a;
	if (addr != 0) {
		r = from_linux(addr, alen, &a);
		if (r < 0)
			return r;
	}
	int dw = dontwait_begin(h, flags);
	r = addr ? KVB5(SYS_SOCKET, SOCKET_SENDTO, h, data, size, &a)
	         : KVB4(SYS_SOCKET, SOCKET_SEND, h, data, size);
	dontwait_end(h, dw);
	r = sock_err(r);
	__kv_rearm(fd, 1, r, (unsigned long)size);      /* EPOLLET (events.c) */
	return __kv_send_result(r, (flags & L_MSG_NOSIGNAL) != 0);
}

/* One datagram (a UDP socket), by SOCKET_RECV_DATAGRAM, which also says
 * how long the datagram really was. Linux's MSG_TRUNC rules: the bytes
 * that fit are copied and the rest of the datagram is gone; with
 * MSG_TRUNC in `flags` the answer is the datagram's whole length, not
 * what was copied (so a program can see what it missed); *truncated
 * (recvmsg's msg_flags) says whether it was cut. MSG_WAITALL means
 * nothing for datagrams, as on Linux: one is received. */
static long recv_datagram(int h, void *buffer, long size, long flags, void *addr,
                          unsigned *alenp, int *truncated)
{
	struct socket_datagram info;
	int dw = dontwait_begin(h, flags);
	long r = KVB5(SYS_SOCKET, SOCKET_RECV_DATAGRAM, h, buffer, size, &info);
	dontwait_end(h, dw);
	if (r < 0)
		return sock_err(r);
	if (addr && alenp)
		to_linux(&info.from, addr, alenp);
	int cut = (info.flags & SOCKET_DATAGRAM_TRUNCATED) != 0;
	if (truncated)
		*truncated = cut;
	if ((flags & L_MSG_TRUNC) && info.length > (unsigned long)r)
		return (long)info.length;
	return r;
}

static long recvfrom_flags(long fd, void *buffer, long size, long flags, void *addr,
                           unsigned *alenp, int *truncated);

hidden long __kv_recvfrom(long fd, void *buffer, long size, long flags, void *addr,
                          unsigned *alenp)
{
	return recvfrom_flags(fd, buffer, size, flags, addr, alenp, 0);
}

static long recvfrom_core(long fd, void *buffer, long size, long flags, void *addr,
                          unsigned *alenp, int *truncated);

/* Every receive: EAGAIN or a short one re-arms an edge-triggered epoll
 * entry (events.c, K645) - a datagram smaller than the buffer too, so
 * the next one queued is reported. */
/* (noinline: a function with a system call in it must be one libc.a
 * names, or rust_check_program.sh refuses the program that links it) */
__attribute__((__noinline__))
static long recvfrom_flags(long fd, void *buffer, long size, long flags, void *addr,
                           unsigned *alenp, int *truncated)
{
	long r = recvfrom_core(fd, buffer, size, flags, addr, alenp, truncated);
	__kv_rearm(fd, 0, r, (unsigned long)size);
	return r;
}

static long recvfrom_core(long fd, void *buffer, long size, long flags, void *addr,
                          unsigned *alenp, int *truncated)
{
	if (truncated)
		*truncated = 0;
	unsigned long long e = __kv_fd_get(fd);
	int h;
	long r = socket_handle(fd, &h);
	if (r < 0)
		return r;
	if (flags & (L_MSG_PEEK | L_MSG_OOB))
		return -KE_OPNOTSUPP;
	if (KV_FD_FLAGS(e) & KV_FDF_DATAGRAM)
		return recv_datagram(h, buffer, size, flags, addr, alenp, truncated);
	/* On a stream Linux's MSG_TRUNC throws the bytes away unread; nothing
	 * here does that: refused, like MSG_PEEK, rather than taken as a
	 * plain receive that would hand over the bytes after all. */
	if (flags & L_MSG_TRUNC)
		return -KE_OPNOTSUPP;
	/* The address buffer's size as the program gave it: with MSG_WAITALL
	 * the address may be written more than once, and *alenp already says
	 * the full size after the first (found by the host fuzzer). */
	unsigned room = alenp ? *alenp : 0;
	int dw = dontwait_begin(h, flags);
	long done = 0;
	for (;;) {
		struct socket_address a;
		r = addr ? KVB5(SYS_SOCKET, SOCKET_RECVFROM, h, (char *)buffer + done, size - done, &a)
		         : KVB4(SYS_SOCKET, SOCKET_RECV, h, (char *)buffer + done, size - done);
		if (r > 0 && addr && alenp) {
			*alenp = room;
			to_linux(&a, addr, alenp);
		}
		if (r <= 0 || !(flags & L_MSG_WAITALL))
			break;
		done += r;
		if (done >= size) {
			r = 0;
			break;
		}
	}
	dontwait_end(h, dw);
	if (r < 0)
		return done > 0 ? done : sock_err(r);
	return done + r;
}

struct kv_iovec {
	void *base;
	unsigned long length;
};

struct kv_msghdr {
	void *name;
	unsigned namelen;
	struct kv_iovec *iov;
	int iovlen, pad1;
	void *control;
	unsigned controllen, pad2;
	int flags;
};

#define GATHER_MAX 65536

hidden long __kv_sendmsg(long fd, const struct kv_msghdr *m, long flags)
{
	unsigned long total = 0;
	if (m->iovlen < 0 || m->iovlen > 1024)
		return -KE_INVAL;
	for (int i = 0; i < m->iovlen; i++)
		total += m->iov[i].length;
	if (m->iovlen == 1)
		return __kv_sendto(fd, m->iov[0].base, (long)m->iov[0].length, flags, m->name,
		                   m->namelen);
	/* One datagram (or one piece of a stream): gather first. */
	unsigned long asked = total;
	if (total > GATHER_MAX)
		total = GATHER_MAX;
	char *buffer = __builtin_alloca(total ? total : 1);
	unsigned long at = 0;
	for (int i = 0; i < m->iovlen && at < total; i++) {
		unsigned long n = m->iov[i].length;
		if (n > total - at)
			n = total - at;
		__builtin_memcpy(buffer + at, m->iov[i].base, n);
		at += n;
	}
	long r = __kv_sendto(fd, buffer, (long)total, flags, m->name, m->namelen);
	/* Less than the program asked (the gather cap took the rest): a
	 * short write to it, so an edge-triggered entry re-arms (events.c,
	 * K645) - __kv_sendto only saw the capped size go whole. */
	if (r >= 0 && (unsigned long)r < asked)
		__kv_again(fd, 1);
	return r;
}

hidden long __kv_recvmsg(long fd, struct kv_msghdr *m, long flags)
{
	if (m->iovlen < 0 || m->iovlen > 1024)
		return -KE_INVAL;
	m->controllen = 0;
	m->flags = 0;
	int truncated = 0;
	if (m->iovlen == 1) {
		unsigned len = m->namelen;
		long r = recvfrom_flags(fd, m->iov[0].base, (long)m->iov[0].length, flags, m->name,
		                        m->name ? &len : 0, &truncated);
		if (r >= 0 && m->name)
			m->namelen = len;
		if (r >= 0 && truncated)
			m->flags |= L_MSG_TRUNC;
		return r;
	}
	unsigned long total = 0;
	for (int i = 0; i < m->iovlen; i++)
		total += m->iov[i].length;
	unsigned long asked = total;
	if (total > GATHER_MAX)
		total = GATHER_MAX;
	char *buffer = __builtin_alloca(total ? total : 1);
	unsigned len = m->namelen;
	long r = recvfrom_flags(fd, buffer, (long)total, flags, m->name, m->name ? &len : 0,
	                        &truncated);
	if (r < 0)
		return r;
	/* Less than the program's buffers hold: a short read to it (as in
	 * __kv_sendmsg), whatever the gather cap made of it. */
	if ((unsigned long)r < asked)
		__kv_again(fd, 0);
	if (m->name)
		m->namelen = len;
	if (truncated)
		m->flags |= L_MSG_TRUNC;
	/* What was copied: with MSG_TRUNC, r may be the datagram's whole
	 * length, more than the gather buffer holds. */
	unsigned long copied = (unsigned long)r < total ? (unsigned long)r : total;
	unsigned long at = 0;
	for (int i = 0; i < m->iovlen && at < copied; i++) {
		unsigned long n = m->iov[i].length;
		if (n > copied - at)
			n = copied - at;
		__builtin_memcpy(m->iov[i].base, buffer + at, n);
		at += n;
	}
	return r;
}

/* ----------------------------------------------------------- options -- */

#define L_SOL_SOCKET 1
#define L_SO_REUSEADDR 2
#define L_SO_TYPE 3
#define L_SO_ERROR 4
#define L_SO_DONTROUTE 5
#define L_SO_BROADCAST 6
#define L_SO_SNDBUF 7
#define L_SO_RCVBUF 8
#define L_SO_KEEPALIVE 9
#define L_SO_LINGER 13
#define L_SO_REUSEPORT 15
#define L_SO_RCVTIMEO 20
#define L_SO_SNDTIMEO 21
#define L_SO_ACCEPTCONN 30
#define L_SO_DOMAIN 39
#define L_SO_PROTOCOL 38
#define L_TCP_NODELAY 1

struct kv_timeval {
	long sec, usec;
};

hidden long __kv_setsockopt(long fd, long level, long name, const void *value, long len)
{
	int h;
	long r = socket_handle(fd, &h);
	if (r < 0)
		return r;
	long v = 0;
	if (value && len >= (long)sizeof(int))
		v = *(const int *)value;
	unsigned opt;
	if (level == L_SOL_SOCKET) {
		switch (name) {
		case L_SO_REUSEADDR: opt = SOCKET_OPT_REUSEADDR; v = v != 0; break;
		case L_SO_KEEPALIVE: opt = SOCKET_OPT_KEEPALIVE; v = v != 0; break;
		case L_SO_SNDBUF:    opt = SOCKET_OPT_SEND_BUFFER; break;
		case L_SO_RCVBUF:    opt = SOCKET_OPT_RECV_BUFFER; break;
		case L_SO_RCVTIMEO:
		case L_SO_SNDTIMEO: {
			if (!value || len < (long)sizeof(struct kv_timeval))
				return -KE_INVAL;
			const struct kv_timeval *tv = value;
			if (tv->sec < 0 || tv->usec < 0 || tv->usec >= 1000000)
				return -33;     /* EDOM, as Linux */
			unsigned long ms = (unsigned long)tv->sec * 1000 + ((unsigned long)tv->usec + 999) / 1000;
			v = (tv->sec == 0 && tv->usec == 0) ? (long)TIMEOUT_FOREVER : (long)ms;
			opt = name == L_SO_RCVTIMEO ? SOCKET_OPT_RECV_TIMEOUT : SOCKET_OPT_SEND_TIMEOUT;
			break;
		}
		case L_SO_REUSEPORT:
		case L_SO_LINGER:
		case L_SO_BROADCAST:
		case L_SO_DONTROUTE:
			return 0;               /* accepted; Kovalen has no such knob */
		default:
			return -KE_NOPROTOOPT;
		}
	} else if (level == L_IPPROTO_TCP) {
		if (name != L_TCP_NODELAY)
			return -KE_NOPROTOOPT;
		opt = SOCKET_OPT_NODELAY;
		v = v != 0;
	} else {
		return -KE_NOPROTOOPT;
	}
	if (v < 0 && opt != SOCKET_OPT_RECV_TIMEOUT && opt != SOCKET_OPT_SEND_TIMEOUT)
		return -KE_INVAL;
	if ((opt == SOCKET_OPT_SEND_BUFFER || opt == SOCKET_OPT_RECV_BUFFER)) {
		if (v < SOCKET_BUFFER_MIN)
			v = SOCKET_BUFFER_MIN;
		if (v > SOCKET_BUFFER_MAX)
			v = SOCKET_BUFFER_MAX;
	}
	return __kv_err(KV4(SYS_SOCKET, SOCKET_SETOPT, h, opt, v));
}

hidden long __kv_getsockopt(long fd, long level, long name, void *value, unsigned *lenp)
{
	int h;
	long r = socket_handle(fd, &h);
	if (r < 0)
		return r;
	if (!value || !lenp)
		return -KE_FAULT;
	long v;
	if (level == L_SOL_SOCKET) {
		switch (name) {
		case L_SO_TYPE:
			v = KV3(SYS_SOCKET, SOCKET_GETOPT, h, SOCKET_OPT_TYPE);
			if (v >= 0)
				v = v == SOCKET_STREAM ? L_SOCK_STREAM : L_SOCK_DGRAM;
			break;
		case L_SO_ERROR:      v = KV3(SYS_SOCKET, SOCKET_GETOPT, h, SOCKET_OPT_ERROR); break;
		case L_SO_REUSEADDR:  v = KV3(SYS_SOCKET, SOCKET_GETOPT, h, SOCKET_OPT_REUSEADDR); break;
		case L_SO_KEEPALIVE:  v = KV3(SYS_SOCKET, SOCKET_GETOPT, h, SOCKET_OPT_KEEPALIVE); break;
		case L_SO_SNDBUF:     v = KV3(SYS_SOCKET, SOCKET_GETOPT, h, SOCKET_OPT_SEND_BUFFER); break;
		case L_SO_RCVBUF:     v = KV3(SYS_SOCKET, SOCKET_GETOPT, h, SOCKET_OPT_RECV_BUFFER); break;
		case L_SO_DOMAIN:     v = L_AF_INET; break;
		case L_SO_PROTOCOL:
			v = KV3(SYS_SOCKET, SOCKET_GETOPT, h, SOCKET_OPT_TYPE);
			if (v >= 0)
				v = v == SOCKET_STREAM ? L_IPPROTO_TCP : L_IPPROTO_UDP;
			break;
		case L_SO_ACCEPTCONN:
			v = KV3(SYS_SOCKET, SOCKET_GETOPT, h, SOCKET_OPT_STATE);
			if (v >= 0)
				v = v == SOCKET_STATE_LISTEN;
			break;
		case L_SO_RCVTIMEO:
		case L_SO_SNDTIMEO: {
			v = KV3(SYS_SOCKET, SOCKET_GETOPT, h, name == L_SO_RCVTIMEO ?
			        SOCKET_OPT_RECV_TIMEOUT : SOCKET_OPT_SEND_TIMEOUT);
			if (v < 0)
				return __kv_err(v);
			struct kv_timeval tv = { 0, 0 };
			if ((unsigned long)v != TIMEOUT_FOREVER) {
				tv.sec = v / 1000;
				tv.usec = (v % 1000) * 1000;
			}
			unsigned n = *lenp < sizeof tv ? *lenp : (unsigned)sizeof tv;
			__builtin_memcpy(value, &tv, n);
			*lenp = sizeof tv;
			return 0;
		}
		default:
			return -KE_NOPROTOOPT;
		}
	} else if (level == L_IPPROTO_TCP && name == L_TCP_NODELAY) {
		v = KV3(SYS_SOCKET, SOCKET_GETOPT, h, SOCKET_OPT_NODELAY);
	} else {
		return -KE_NOPROTOOPT;
	}
	if (v < 0)
		return __kv_err(v);
	int iv = (int)v;
	unsigned n = *lenp < sizeof iv ? *lenp : (unsigned)sizeof iv;
	__builtin_memcpy(value, &iv, n);
	*lenp = sizeof iv;
	return 0;
}

/*
 * fuzz_musl.c - the musl translation layer's conversions (user/musl/
 * overlay/src/kovalen, docs/MUSL.md section 8.4), on the build machine.
 *
 * The layer turns a program's Linux calls into Kovalen's and Kovalen's
 * answers back into Linux structures. Here it is built unchanged
 * (KOVALEN_HOST_FUZZ only swaps the `syscall` instruction for a call to
 * fake_kernel below) and fed made-up input from both sides: what a
 * program passes in (paths, socket addresses and their lengths, buffer
 * sizes, flags, signal actions) and what the kernel answers (any VALUES
 * - file information, directory entries, addresses, signal frames, exit
 * codes - within the kernel's documented promises: a name or path it
 * returns is NUL-terminated and fits, a count it returns is at most what
 * was asked).
 *
 * Input: byte 0 picks the conversion, the rest drives it:
 *   0 paths     __kv_resolve: the working folder, a folder descriptor,
 *               ".", "..", "//", too long (FILE_PATH_MAX)
 *   1 stat      fstatat / fstat on files, folders, devices, links, pipes,
 *               sockets, the console -> Linux's struct stat
 *   2 dirent    getdents64 with any buffer size -> linux_dirent64 records
 *   3 to-kernel bind / connect / sendto with any sockaddr and length
 *   4 from-kern accept4 / getsockname / recvfrom (MSG_WAITALL too) into
 *               an address buffer of any length; on a UDP descriptor
 *               recvfrom and recvmsg (one piece or several) with and
 *               without MSG_TRUNC, the kernel's datagram any length
 *   5 signals   sigaction, then the kernel's frame (signal_info and
 *               signal_context) through the trampoline -> Linux siginfo_t
 *               and ucontext_t, which the handler changes, back
 *   6 wait      wait4 / waitid: any exit code -> Linux's wait status
 *   7 statfs    statfs / readlinkat with any buffer size
 * Checked, besides ASan and UBSan: the promises of each Linux call (a
 * normalised absolute path, records that tile the buffer exactly, an
 * address never written past its length, the registers a handler sets
 * being the ones the program continues with...).
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "fuzz_net.h"
#include "kovalen_impl.h"

const char *fuzz_target_name = "musl";

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "musl: broken promise: %s (line %d)\n", #c, __LINE__); abort(); } } while (0)

/* What the layer needs from the rest of musl. */
char __cp_end[1];
__thread volatile int *__kv_cp_flag;
void __restore_rt(void) {}
/* dispatch.c's main stack size (K232): no AT_KOVALEN_STACK here. */
unsigned long __getauxval(unsigned long type) { (void)type; return 0; }

static struct fuzz_input in;

/* ------------------------------------------------- the made-up kernel -- */

static uint64_t kernel_handler;         /* the last SIGNAL_ACTION's handler */
static struct socket_address sent_to;   /* the last address given to the kernel */
static int sent_count;
static int dir_entries_left;
static uint32_t datagram_length;        /* the last SOCKET_RECV_DATAGRAM's answer */
static long datagram_copied;
static int datagram_cut;

/* A NUL-terminated string of at most max - 1 bytes from the input. */
static void fuzz_string(char *out, size_t max)
{
    size_t n = fuzz_u8(&in);
    if (n > max - 1)
        n = max - 1;
    n = fuzz_bytes(&in, (uint8_t *)out, n);
    out[n] = 0;
}

static long fuzz_error(void)
{
    /* Mostly success; sometimes one of the errors the kernel gives. */
    static const long errors[] = { 2, 13, 20, 21, 22, 9, 4, 11, 140 };
    uint8_t b = fuzz_u8(&in);
    return b < 224 ? 0 : -errors[b % (sizeof errors / sizeof errors[0])];
}

long __kv_raw5(long n, long a1, long a2, long a3, long a4, long a5)
{
    (void)a5;
    switch (n) {
    case SYS_GETCWD: {
        char *buffer = (char *)a1;
        size_t cap = (size_t)a2;
        char cwd[FILE_PATH_MAX];
        cwd[0] = '/';               /* the kernel's is absolute */
        fuzz_string(cwd + 1, sizeof cwd - 1);
        size_t len = strlen(cwd);
        CHECK(cap >= FILE_PATH_MAX);
        memcpy(buffer, cwd, len + 1);
        return (long)len;
    }
    case SYS_FILE_STAT:
    case SYS_FILE_FSTAT: {
        long e = fuzz_error();
        if (e < 0)
            return e;
        struct file_info *info = (struct file_info *)a2;
        fuzz_bytes(&in, (uint8_t *)info, sizeof *info);
        return 0;
    }
    case SYS_LINK:
        if (a1 == LINK_LSTAT) {
            long e = fuzz_error();
            if (e < 0)
                return e;
            fuzz_bytes(&in, (uint8_t *)a3, sizeof(struct file_info));
            return 0;
        }
        if (a1 == LINK_READ) {
            long e = fuzz_error();
            if (e < 0)
                return e;
            char target[FILE_PATH_MAX];
            fuzz_string(target, sizeof target);
            size_t len = strlen(target), cap = (size_t)a4;
            if (len >= cap)
                len = cap - 1;
            memcpy((char *)a3, target, len);
            ((char *)a3)[len] = 0;
            return (long)len;
        }
        return 0;
    case SYS_DIR_READ: {
        if (dir_entries_left <= 0 || fuzz_left(&in) == 0)
            return 0;
        dir_entries_left--;
        long e = fuzz_error();
        if (e < 0)
            return e;
        struct file_entry *entry = (struct file_entry *)a2;
        memset(entry, 0, sizeof *entry);
        fuzz_string(entry->name, sizeof entry->name);
        entry->type = fuzz_u8(&in) % 6;
        return 1;
    }
    case SYS_FS_INFO: {
        long e = fuzz_error();
        if (e < 0)
            return e;
        struct fs_info *info = (struct fs_info *)a2;
        fuzz_bytes(&in, (uint8_t *)info, sizeof *info);
        info->type[sizeof info->type - 1] = 0;
        info->label[sizeof info->label - 1] = 0;
        info->device[sizeof info->device - 1] = 0;
        return 0;
    }
    case SYS_SOCKET:
        switch (a1) {
        case SOCKET_BIND:
        case SOCKET_CONNECT:
            sent_to = *(const struct socket_address *)a3;
            sent_count++;
            return fuzz_error();
        case SOCKET_SENDTO:
            sent_to = *(const struct socket_address *)a5;
            sent_count++;
            return a4;
        case SOCKET_ACCEPT:
        case SOCKET_NAME: {
            long e = fuzz_error();
            if (e < 0)
                return e;
            struct socket_address *a = (struct socket_address *)a3;
            a->address = fuzz_u32(&in);
            a->port = fuzz_u16(&in);
            a->reserved = 0;
            return a1 == SOCKET_ACCEPT ? 9 : 0;
        }
        case SOCKET_RECV:
        case SOCKET_RECVFROM: {
            long e = fuzz_error();
            if (e < 0)
                return e;
            size_t want = (size_t)a4, got = fuzz_u16(&in);
            if (got > want)
                got = want;             /* never more than asked */
            memset((void *)a3, 0x5a, got);
            if (a1 == SOCKET_RECVFROM) {
                struct socket_address *a = (struct socket_address *)a5;
                a->address = fuzz_u32(&in);
                a->port = fuzz_u16(&in);
                a->reserved = 0;
            }
            return (long)got;
        }
        case SOCKET_RECV_DATAGRAM: {
            /* The kernel's promises: at most what was asked is copied,
             * the length is the datagram's whole one, TRUNCATED exactly
             * when it is longer than what was copied. */
            long e = fuzz_error();
            if (e < 0)
                return e;
            size_t want = (size_t)a4, got = fuzz_u16(&in);
            if (got > want)
                got = want;
            memset((void *)a3, 0x5a, got);
            struct socket_datagram *d = (struct socket_datagram *)a5;
            memset(d, 0, sizeof *d);
            d->from.address = fuzz_u32(&in);
            d->from.port = fuzz_u16(&in);
            uint32_t more = fuzz_u8(&in) & 1 ? fuzz_u16(&in) : 0;
            d->length = (uint32_t)got + more;
            d->flags = more ? SOCKET_DATAGRAM_TRUNCATED : 0;
            datagram_length = d->length;
            datagram_copied = (long)got;
            datagram_cut = more != 0;
            return (long)got;
        }
        case SOCKET_GETOPT:
            return fuzz_u8(&in) & 1;
        default:
            return 0;
        }
    case SYS_SIGNAL:
        if (a1 == SIGNAL_ACTION) {
            const struct signal_action *k = (const struct signal_action *)a3;
            struct signal_action *old = (struct signal_action *)a4;
            if (old) {
                memset(old, 0, sizeof *old);
                old->handler = kernel_handler ? kernel_handler : SIGNAL_DEFAULT;
            }
            if (k) {
                CHECK(k->handler == SIGNAL_DEFAULT || k->handler == SIGNAL_IGNORE ||
                      k->restorer != 0);
                kernel_handler = k->handler == SIGNAL_DEFAULT || k->handler == SIGNAL_IGNORE
                               ? 0 : k->handler;
            }
            return 0;
        }
        if (a1 == SIGNAL_ALTSTACK && a3) {
            struct signal_stack *old = (struct signal_stack *)a3;
            old->base = fuzz_u32(&in);
            old->flags = fuzz_u8(&in) & 3;
            old->reserved = 0;
            old->size = fuzz_u16(&in);
            return 0;
        }
        return 0;
    case SYS_WAIT: {
        long e = fuzz_error();
        if (e < 0)
            return e;
        *(int *)a2 = (int)fuzz_u32(&in);
        return 1 + fuzz_u8(&in);
    }
    default:
        return 0;
    }
}

/* get_robust_list (K234) lives in musl's src/thread (it needs musl's
 * private thread structure, which this build doesn't have): the same
 * contract here - another thread ESRCH, a NULL pointer EFAULT, else a
 * thread's own list head (three words, as musl's) and its size. */
static __thread void *fuzz_robust_head[3];
hidden long __kv_get_robust_list(long tid, void **head, size_t *length)
{
    if (tid != 0)
        return -3;                      /* KE_SRCH */
    if (!head || !length)
        return -14;                     /* KE_FAULT */
    *head = (void *)fuzz_robust_head;
    *length = sizeof fuzz_robust_head;
    return 0;
}

long __kv_block(long n, long a, long b, long c, long d, long e)
{
    return __kv_raw5(n, a, b, c, d, e);
}

/* ------------------------------------------- the layer's descriptors -- */

/* What the Linux side sees (the layer's own definitions are in its files). */
struct l_stat {
    unsigned long st_dev, st_ino, st_nlink;
    unsigned st_mode, st_uid, st_gid, pad0;
    unsigned long st_rdev;
    long st_size, st_blksize, st_blocks;
    long rest[9];
};
struct l_dirent64 {
    unsigned long d_ino;
    long d_off;
    unsigned short d_reclen;
    unsigned char d_type;
    char d_name[];
};
struct l_sockaddr_in {
    unsigned short family, port;
    unsigned int address;
    unsigned char zero[8];
};

#define FD_DIR      3
#define FD_FILE     4
#define FD_SOCKET   5
#define FD_PIPE     6
#define FD_CONSOLE  7
#define FD_DGRAM    8
#define H_DIR       20
#define H_FILE      21
#define H_SOCKET    22
#define H_PIPE      23
#define H_DGRAM     24
#define L_AT_FDCWD  (-100)

static void set_fds(void)
{
    static int done;
    if (done)
        return;
    done = 1;
    __kv_fds[FD_DIR] = kv_fd_entry(H_DIR, KV_FD_DIR, 0);
    __kv_fds[FD_FILE] = kv_fd_entry(H_FILE, KV_FD_FILE, 0);
    __kv_fds[FD_SOCKET] = kv_fd_entry(H_SOCKET, KV_FD_SOCKET, 0);
    __kv_fds[FD_PIPE] = kv_fd_entry(H_PIPE, KV_FD_PIPE, 0);
    __kv_fds[FD_CONSOLE] = kv_fd_entry(0, KV_FD_CONSOLE, 0);
    __kv_fds[FD_DGRAM] = kv_fd_entry(H_DGRAM, KV_FD_SOCKET, KV_FDF_DATAGRAM);
}

/* A folder descriptor's path: absolute and normalised (the layer keeps
 * what it resolved), or "" when unknown. */
static void set_dir_path(void)
{
    char path[FILE_PATH_MAX];
    fuzz_string(path, sizeof path);
    char abs[FILE_PATH_MAX];
    if (path[0] && __kv_resolve(L_AT_FDCWD, path, abs) == 0)
        __kv_set_handle_path(H_DIR, abs);
    else
        __kv_set_handle_path(H_DIR, path[0] ? "/" : "");
}

/* A NUL-terminated path from the input, in a buffer of exactly its size. */
static char *fuzz_path(size_t max)
{
    size_t n = fuzz_u16(&in) % max;
    char *p = malloc(n + 1);
    n = fuzz_bytes(&in, (uint8_t *)p, n);
    for (size_t i = 0; i < n; i++)
        if (p[i] == 0)
            p[i] = '/';
    p[n] = 0;
    return p;
}

static long pick_dirfd(void)
{
    static const long fds[] = { L_AT_FDCWD, FD_DIR, FD_FILE, FD_SOCKET, 99, -1 };
    return fds[fuzz_u8(&in) % 6];
}

/* ------------------------------------------------------- the checks -- */

static void check_normalised(const char *p)
{
    size_t len = strlen(p);
    CHECK(len >= 1 && len < FILE_PATH_MAX && p[0] == '/');
    CHECK(len == 1 || p[len - 1] != '/');
    CHECK(strstr(p, "//") == NULL);
    CHECK(strstr(p, "/./") == NULL && strstr(p, "/../") == NULL);
    CHECK(!(len >= 2 && strcmp(p + len - 2, "/.") == 0));
    CHECK(!(len >= 3 && strcmp(p + len - 3, "/..") == 0));
}

static void paths(void)
{
    set_dir_path();
    long dirfd = pick_dirfd();
    char *path = fuzz_path(700);
    char *out = malloc(FILE_PATH_MAX);
    long r = __kv_resolve(dirfd, path, out);
    CHECK(r == 0 || r == -KE_NAMETOOLONG || r == -KE_BADF || r == -KE_NOTDIR);
    if (r == 0) {
        check_normalised(out);
        /* Normalised already: resolving it again changes nothing. */
        char *again = malloc(FILE_PATH_MAX);
        CHECK(__kv_resolve(L_AT_FDCWD, out, again) == 0 && strcmp(out, again) == 0);
        free(again);
    }
    free(out);
    free(path);
}

static void stats(void)
{
    set_dir_path();
    struct l_stat *st = malloc(sizeof *st);
    long r;
    uint8_t how = fuzz_u8(&in);
    if (how & 1) {
        static const long fds[] = { FD_DIR, FD_FILE, FD_SOCKET, FD_PIPE, FD_CONSOLE, 99 };
        r = __kv_fstat(fds[(how >> 1) % 6], st);
    } else {
        long dirfd = pick_dirfd();
        char *path = fuzz_path(400);
        long flags = (long)fuzz_u16(&in) << 4;    /* AT_SYMLINK_NOFOLLOW 0x100, AT_EMPTY_PATH 0x1000 */
        r = __kv_fstatat(dirfd, path, st, flags);
        free(path);
    }
    if (r == 0) {
        unsigned type = st->st_mode & 0170000;
        CHECK(type == 0010000 || type == 0020000 || type == 0040000 || type == 0100000 ||
              type == 0120000 || type == 0140000);
        CHECK((st->st_mode & ~0170000u) <= 07777);
        CHECK(st->st_nlink >= 1 && st->st_ino != 0 && st->st_blksize == 4096);
        CHECK(st->st_size < 0 || st->st_blocks == (long)(((unsigned long)st->st_size + 511) / 512));
    } else {
        CHECK(r < 0 && r >= -4095);
    }
    free(st);
}

static void dirents(void)
{
    set_dir_path();
    size_t size = fuzz_u16(&in) % 6000;
    dir_entries_left = fuzz_u8(&in) % 40;
    char *buffer = malloc(size ? size : 1);
    long fd = (fuzz_u8(&in) % 8) ? FD_DIR : FD_FILE;
    long r = __kv_getdents64(fd, buffer, (long)size);
    if (r < 0) {
        CHECK(r == -KE_INVAL || r == -KE_NOTDIR || r >= -4095);
    } else {
        CHECK((size_t)r <= size);
        long at = 0, prev_off = 0;
        while (at < r) {
            CHECK(r - at >= (long)sizeof(struct l_dirent64));
            struct l_dirent64 d;
            memcpy(&d, buffer + at, sizeof d);
            CHECK(d.d_reclen % 8 == 0 && d.d_reclen >= sizeof d + 1 && at + d.d_reclen <= r);
            const char *name = buffer + at + offsetof(struct l_dirent64, d_name);
            CHECK(memchr(name, 0, d.d_reclen - offsetof(struct l_dirent64, d_name)) != NULL);
            CHECK(d.d_type == 2 || d.d_type == 4 || d.d_type == 8 || d.d_type == 10);
            CHECK(d.d_off > prev_off);
            prev_off = d.d_off;
            at += d.d_reclen;
        }
        CHECK(at == r);
    }
    free(buffer);
}

static void to_kernel(void)
{
    size_t len = fuzz_u8(&in) % 40;
    uint8_t *addr = malloc(len ? len : 1);
    fuzz_bytes(&in, addr, len);
    int before = sent_count;
    uint8_t which = fuzz_u8(&in) % 3;
    long r = which == 0 ? __kv_bind(FD_SOCKET, len ? addr : NULL, (long)len)
           : which == 1 ? __kv_connect(FD_SOCKET, len ? addr : NULL, (long)len)
           : __kv_sendto(FD_SOCKET, "x", 1, 0, len ? addr : NULL, (long)len);
    unsigned short family = len >= 2 ? (unsigned short)(addr[0] | addr[1] << 8) : 0;
    if (len >= sizeof(struct l_sockaddr_in) && family == 2 /* AF_INET */) {
        struct l_sockaddr_in a;
        memcpy(&a, addr, sizeof a);
        CHECK(sent_count == before + 1);
        CHECK(sent_to.address == __builtin_bswap32(a.address) &&
              sent_to.port == __builtin_bswap16(a.port) && sent_to.reserved == 0);
    } else if (len > 0) {
        /* Too short, or not IPv4: refused before the kernel hears of it. */
        CHECK(r == -KE_INVAL || r == -97 /* EAFNOSUPPORT */);
        CHECK(sent_count == before);
    }
    free(addr);
}

#define L_MSG_TRUNC 0x20

/* recvfrom on a UDP descriptor: without MSG_TRUNC what was copied (never
 * more than the buffer); with it the datagram's whole length; a stream
 * descriptor refuses MSG_TRUNC. */
static void datagram_receive(void)
{
    size_t size = fuzz_u16(&in) % 3000;
    char *buffer = malloc(size ? size : 1);
    long flags = (fuzz_u8(&in) & 1 ? L_MSG_TRUNC : 0) | (fuzz_u8(&in) & 1 ? 0x100 : 0);
    struct l_sockaddr_in from;
    unsigned alen = sizeof from;
    datagram_copied = -1;
    long r = __kv_recvfrom(FD_DGRAM, buffer, (long)size, flags, &from, &alen);
    if (r >= 0) {
        CHECK(datagram_copied >= 0 && (size_t)datagram_copied <= size);
        CHECK(r == ((flags & L_MSG_TRUNC) ? (long)datagram_length : datagram_copied));
        CHECK(alen == sizeof from);
    }
    if (flags & L_MSG_TRUNC)
        CHECK(__kv_recvfrom(FD_SOCKET, buffer, (long)size, flags, NULL, NULL) == -KE_OPNOTSUPP);
    free(buffer);
}

/* The layer's struct msghdr: socket.c's kv_msghdr (Linux's layout),
 * declared in kovalen_impl.h only by name. */
struct kv_iovec { void *base; unsigned long length; };
struct kv_msghdr {
    void *name;
    unsigned namelen;
    struct kv_iovec *iov;
    int iovlen, pad1;
    void *control;
    unsigned controllen, pad2;
    int flags;
};

/* recvmsg on a UDP descriptor into 1-4 pieces: MSG_TRUNC in msg_flags
 * exactly when the datagram was cut; the pieces get the bytes copied and
 * nothing past their lengths (ASan's redzones see that). */
static void datagram_receive_msg(void)
{
    struct kv_iovec iov[4];
    char *pieces[4];
    int count = 1 + fuzz_u8(&in) % 4;
    for (int i = 0; i < count; i++) {
        size_t n = fuzz_u16(&in) % 1500;
        pieces[i] = malloc(n ? n : 1);
        iov[i] = (struct kv_iovec){ pieces[i], n };
    }
    struct l_sockaddr_in from;
    struct kv_msghdr m = { .name = &from, .namelen = sizeof from, .iov = iov, .iovlen = count };
    long flags = fuzz_u8(&in) & 1 ? L_MSG_TRUNC : 0;
    datagram_copied = -1;
    long r = __kv_recvmsg(FD_DGRAM, &m, flags);
    if (r >= 0) {
        CHECK(datagram_copied >= 0);
        CHECK(r == ((flags & L_MSG_TRUNC) ? (long)datagram_length : datagram_copied));
        CHECK(((m.flags & L_MSG_TRUNC) != 0) == datagram_cut);
    }
    for (int i = 0; i < count; i++)
        free(pieces[i]);
}

static void from_kernel(void)
{
    unsigned len = fuzz_u8(&in) % 40;
    uint8_t *addr = malloc(len ? len : 1);
    memset(addr, 0xee, len);
    unsigned alen = len;
    uint8_t which = fuzz_u8(&in) % 5;
    long r;
    if (which == 3) {
        free(addr);
        datagram_receive();
        return;
    }
    if (which == 4) {
        free(addr);
        datagram_receive_msg();
        return;
    }
    if (which == 0) {
        long flags = (long)fuzz_u8(&in) << 11;    /* SOCK_NONBLOCK 0x800, SOCK_CLOEXEC 0x80000 */
        r = __kv_accept4(FD_SOCKET, addr, &alen, flags);
        if (r >= 0)
            __kv_close(r);
    } else if (which == 1) {
        r = __kv_sockname(FD_SOCKET, addr, &alen, fuzz_u8(&in) & 1);
    } else {
        size_t size = fuzz_u16(&in) % 3000;
        char *buffer = malloc(size ? size : 1);
        long flags = fuzz_u8(&in) & 1 ? 0x100 /* MSG_WAITALL */ : 0;
        r = __kv_recvfrom(FD_SOCKET, buffer, (long)size, flags, addr, &alen);
        CHECK(r < 0 || (size_t)r <= size);
        free(buffer);
    }
    if (r >= 0 && alen != len) {
        /* An address was written: Linux's full size, cut to the buffer. */
        CHECK(alen == sizeof(struct l_sockaddr_in));
        if (len >= 2)
            CHECK(addr[0] == 2 && addr[1] == 0);
    }
    free(addr);
}

static int handler_sig, handler_ran;
static struct signal_context *expect;
static void *expect_fpu;
static uint64_t new_rip, new_rax;

/* The program's SA_SIGINFO handler: what it sees is the kernel's frame in
 * Linux's clothes; it changes rip and rax, as a handler may. */
static void program_handler(int sig, void *info, void *context)
{
    handler_ran++;
    const int *si = info;
    CHECK(si[0] == sig && sig == handler_sig);
    unsigned long long *gregs = (unsigned long long *)((char *)context + 40);
    CHECK(gregs[16 /* RIP */] == expect->rip || gregs[16] == expect->rip - 2);
    CHECK(gregs[15 /* RSP */] == expect->rsp && gregs[13 /* RAX */] == expect->rax &&
          gregs[8 /* RDI */] == expect->rdi && gregs[17 /* EFL */] == expect->rflags);
    void *fpregs = *(void **)((char *)context + 40 + 23 * 8);
    CHECK(fpregs == expect_fpu);
    gregs[16] = new_rip;
    gregs[13] = new_rax;
}

static void signals(void)
{
    int sig = 1 + fuzz_u8(&in) % SIGNAL_MAX;
    if (sig == 9 || sig == 19)
        sig = 10;
    struct { unsigned long handler, flags, restorer; unsigned long long mask; } act = {
        (unsigned long)program_handler, 4 /* SA_SIGINFO */ | ((unsigned long)fuzz_u8(&in) << 24), 0,
        fuzz_u32(&in) };
    CHECK(__kv_sigaction(sig, &act, NULL, 8) == 0);
    CHECK(kernel_handler != 0);
    struct signal_info info;
    fuzz_bytes(&in, (uint8_t *)&info, sizeof info);
    info.signal = sig;
    static struct signal_context context __attribute__((aligned(64)));
    fuzz_bytes(&in, (uint8_t *)&context, sizeof context);
    if (fuzz_u8(&in) & 1)
        context.rip = (uint64_t)(unsigned long)__cp_end;
    struct signal_context before = context;
    expect = &before;
    expect_fpu = context.fpu;
    handler_sig = sig;
    new_rip = fuzz_u32(&in);
    new_rax = fuzz_u32(&in);
    int ran = handler_ran;
    ((void (*)(int, struct signal_info *, struct signal_context *))kernel_handler)(sig, &info, &context);
    CHECK(handler_ran == ran + 1);
    /* What the handler set is what the program continues with. */
    CHECK(context.rax == new_rax);
    CHECK(context.rip == new_rip || (before.rip == (uint64_t)(unsigned long)__cp_end &&
                                     new_rip == before.rip - 2 && context.rip == before.rip));
    CHECK(context.rsp == before.rsp && context.rdi == before.rdi);
    /* SA_RESETHAND: the handler is gone afterwards. */
    act.handler = 0;
    act.flags = 0;
    __kv_sigaction(sig, &act, NULL, 8);
}

static void waits(void)
{
    uint8_t how = fuzz_u8(&in);
    if (how & 1) {
        int status = 0x7777;
        long r = __kv_wait4(-1, &status, 0, NULL);
        if (r > 0) {
            int low = status & 0x7f;
            CHECK(low == 0 ? (status & ~0xff00) == 0 : (status >> 8) == 0 && low <= 64);
        }
    } else {
        uint8_t *info = malloc(128);
        long r = __kv_waitid(0, 0, info, 4 /* WEXITED */, NULL);
        if (r == 0) {
            int code;
            memcpy(&code, info + 8, 4);
            CHECK(code == 1 || code == 2);   /* CLD_EXITED, CLD_KILLED */
        }
        free(info);
    }
}

static void statfs_and_links(void)
{
    set_dir_path();
    if (fuzz_u8(&in) & 1) {
        uint8_t *out = malloc(120);
        char *path = fuzz_path(300);
        long r = (fuzz_u8(&in) & 1) ? __kv_statfs(path, out) : __kv_fstatfs(FD_DIR, out);
        if (r == 0) {
            unsigned long bsize;
            memcpy(&bsize, out + 8, 8);
            CHECK(bsize != 0);
        }
        free(path);
        free(out);
    } else {
        long size = fuzz_u16(&in) % 400;
        char *buffer = malloc(size ? (size_t)size : 1);
        char *path = fuzz_path(300);
        long r = __kv_readlinkat(pick_dirfd(), path, buffer, size);
        CHECK(r < 0 || r <= size);
        free(path);
        free(buffer);
    }
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    in.data = data;
    in.size = size;
    in.at = 0;
    set_fds();
    switch (fuzz_u8(&in) % 8) {
    case 0: paths(); break;
    case 1: stats(); break;
    case 2: dirents(); break;
    case 3: to_kernel(); break;
    case 4: from_kernel(); break;
    case 5: signals(); break;
    case 6: waits(); break;
    case 7: statfs_and_links(); break;
    }
    return 0;
}

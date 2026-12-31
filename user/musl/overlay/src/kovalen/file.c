/*
 * file.c - files and folders by path: open, stat, directories, links,
 * permissions, pipes, positional reads and writes, locks (docs/MUSL.md
 * section 6). Kovalen's file calls take paths relative to the working
 * folder; Linux's *at calls take a folder descriptor too, so the layer
 * remembers the path each open file was opened by (one per handle) and
 * joins relative paths to it.
 *
 * WHAT KOVALEN DOES NOT KEEP
 *   - inode numbers: st_ino and d_ino are a hash of the file's absolute
 *     path (FNV-1a, never 0): the same name gives the same number, which
 *     is what programs compare (cp a a, find's loop check). Two hard links
 *     to one file get two numbers (debt K236).
 *   - access times are kept but never moved by reading (abi/file.h,
 *     FILE TIMES: "noatime"); utimensat and futimens set them, and the
 *     modification time, through SYS_FILE_TIMES (K236). What each file
 *     system keeps is there too (FAT32 keeps an access day, no ctime).
 *     stat and fstat are one call (FILE_TIMES_STAT / FSTAT: the details
 *     and the nanoseconds from one walk of the path).
 *   - a mode at creation: Kovalen's FILE_OPEN makes a new file private
 *     (FILE_PRIVATE, 0600, in the same step: no other account can open
 *     it first - K1013); it then gets mode & ~umask with SYS_CHMOD, so
 *     a file only ever widens. A kernel from before FILE_PRIVATE says
 *     -EINVAL: asked again without it.
 */
#include "kovalen_impl.h"
#include "abi/program.h"

/* --------------------------------------------------- paths of handles -- */

/* The absolute path each handle was opened by ("" unknown). Indexed by
 * handle: a handle is unique while open, so no locking beyond "set
 * before the descriptor is installed". */
#define KV_HANDLES 256
static char handle_paths[KV_HANDLES][FILE_PATH_MAX];

static size_t kv_strlen(const char *s)
{
	size_t n = 0;
	while (s[n])
		n++;
	return n;
}

static void kv_strcpy(char *to, const char *from, size_t size)
{
	size_t i = 0;
	for (; from[i] && i + 1 < size; i++)
		to[i] = from[i];
	to[i] = 0;
}

hidden const char *__kv_handle_path(int h)
{
	return (unsigned)h < KV_HANDLES ? handle_paths[h] : "";
}

hidden void __kv_set_handle_path(int h, const char *absolute)
{
	if ((unsigned)h < KV_HANDLES)
		kv_strcpy(handle_paths[h], absolute, FILE_PATH_MAX);
}

/*
 * The absolute, normalised path of `path` seen from `dirfd` (AT_FDCWD:
 * the working folder) into out. 0, -ENAMETOOLONG, -EBADF, -ENOTDIR.
 */
#define L_AT_FDCWD (-100)
hidden long __kv_resolve(long dirfd, const char *path, char *out)
{
	char base[FILE_PATH_MAX];
	if (path[0] == '/') {
		base[0] = 0;
	} else if (dirfd == L_AT_FDCWD) {
		long n = KV2(SYS_GETCWD, base, sizeof base);
		if (n < 0)
			return __kv_err(n);
	} else {
		unsigned long long e = __kv_fd_get(dirfd);
		if (e == 0)
			return -KE_BADF;
		if (KV_FD_KIND(e) != KV_FD_DIR)
			return -KE_NOTDIR;
		kv_strcpy(base, __kv_handle_path(KV_FD_HANDLE(e)), sizeof base);
		if (!base[0])
			return -KE_BADF;
	}
	/* Join, then drop "." and resolve ".." textually (Kovalen's own
	 * paths are resolved the same way: vfs_join). */
	char joined[2 * FILE_PATH_MAX + 2];
	size_t at = 0;
	for (size_t i = 0; base[i]; i++)
		joined[at++] = base[i];
	joined[at++] = '/';
	for (size_t i = 0; path[i]; i++) {
		if (at + 1 >= sizeof joined)
			return -36;     /* ENAMETOOLONG */
		joined[at++] = path[i];
	}
	joined[at] = 0;
	size_t o = 0;
	const char *p = joined;
	while (*p) {
		while (*p == '/')
			p++;
		if (!*p)
			break;
		const char *end = p;
		while (*end && *end != '/')
			end++;
		size_t len = (size_t)(end - p);
		if (len == 1 && p[0] == '.') {
			/* nothing */
		} else if (len == 2 && p[0] == '.' && p[1] == '.') {
			while (o > 0 && out[o - 1] != '/')
				o--;
			if (o > 0)
				o--;
		} else {
			if (o + 1 + len + 1 > FILE_PATH_MAX)
				return -36;
			out[o++] = '/';
			for (size_t i = 0; i < len; i++)
				out[o++] = p[i];
		}
		p = end;
	}
	if (o == 0)
		out[o++] = '/';
	out[o] = 0;
	return 0;
}

hidden void __kv_handle_opened(int h);

/* The inode number Kovalen doesn't keep: a hash of the path. */
hidden unsigned long long __kv_ino(const char *absolute)
{
	unsigned long long h = 1469598103934665603ULL;
	for (const char *c = absolute; *c; c++) {
		h ^= (unsigned char)*c;
		h *= 1099511628211ULL;
	}
	return h ? h : 1;
}

/* ------------------------------------------------------------- umask -- */

static unsigned current_umask = 022;

static long kv_umask(long mask)
{
	return (long)__atomic_exchange_n(&current_umask, (unsigned)mask & 0777, __ATOMIC_RELAXED);
}

/* -------------------------------------------------------------- open -- */

#define L_O_ACCMODE   03
#define L_O_WRONLY    01
#define L_O_RDWR      02
#define L_O_CREAT     0100
#define L_O_EXCL      0200
#define L_O_TRUNC     01000
#define L_O_APPEND    02000
#define L_O_NONBLOCK  04000
#define L_O_DIRECTORY 0200000
#define L_O_NOFOLLOW  0400000
#define L_O_CLOEXEC   02000000
#define L_O_PATH      010000000
#define L_O_TMPFILE   020000000

hidden long __kv_openat(long dirfd, const char *path, long flags, long mode)
{
	if (flags & L_O_TMPFILE)
		return -KE_OPNOTSUPP;
	char abs[FILE_PATH_MAX];
	long r = __kv_resolve(dirfd, path, abs);
	if (r < 0)
		return r;
	unsigned acc = flags & L_O_ACCMODE;
	unsigned kf = 0;
	if (flags & L_O_PATH)
		kf = FILE_READ;
	else if (acc == L_O_WRONLY)
		kf = FILE_WRITE;
	else if (acc == L_O_RDWR)
		kf = FILE_READ | FILE_WRITE;
	else
		kf = FILE_READ;
	if (flags & L_O_CREAT)
		kf |= FILE_CREATE;
	if ((flags & L_O_EXCL) && (flags & L_O_CREAT))
		kf |= FILE_EXCLUSIVE;
	if ((flags & L_O_TRUNC) && (kf & FILE_WRITE))
		kf |= FILE_TRUNCATE;
	if (flags & L_O_APPEND)
		kf |= FILE_APPEND;
	if (flags & L_O_NOFOLLOW)
		kf |= FILE_NOFOLLOW;
	/* Was it there before? (A new file gets the mode asked for.) */
	int created = 0;
	if (flags & L_O_CREAT) {
		struct file_info before;
		created = KV2(SYS_FILE_STAT, abs, &before) == -KE_NOENT;
	}
	__kv_std_resolve();
	unsigned dir = (flags & L_O_DIRECTORY) ? FILE_DIRECTORY : 0;
	long h = KV2(SYS_FILE_OPEN, abs, kf | dir | ((kf & FILE_CREATE) ? FILE_PRIVATE : 0));
	if (h == -KE_INVAL && (kf & FILE_CREATE))
		h = KV2(SYS_FILE_OPEN, abs, kf | dir);
	if (h == -KE_ISDIR && !(kf & FILE_WRITE))
		h = KV2(SYS_FILE_OPEN, abs, FILE_READ | FILE_DIRECTORY);
	if (h < 0)
		return __kv_err(h);
	struct file_info info;
	unsigned kind = KV_FD_FILE;
	if (KV2(SYS_FILE_FSTAT, h, &info) == 0 && info.type == FILE_TYPE_DIR)
		kind = KV_FD_DIR;
	if ((flags & L_O_DIRECTORY) && kind != KV_FD_DIR) {
		KV1(SYS_HANDLE_CLOSE, h);
		return -KE_NOTDIR;
	}
	if (created)
		KV2(SYS_CHMOD, abs, (unsigned)mode & 07777 & ~current_umask);
	unsigned fdf = 0;
	if (flags & L_O_CLOEXEC)
		fdf |= KV_FDF_CLOEXEC;
	if (flags & L_O_NONBLOCK)
		fdf |= KV_FDF_NONBLOCK;
	if (flags & L_O_APPEND)
		fdf |= KV_FDF_APPEND;
	if (!(kf & FILE_WRITE))
		fdf |= KV_FDF_RDONLY;
	else if (!(kf & FILE_READ))
		fdf |= KV_FDF_WRONLY;
	__kv_set_handle_path((int)h, abs);
	__kv_handle_opened((int)h);
	/* (A failed install has closed the handle already.) */
	return __kv_fd_install(kv_fd_entry((int)h, kind, fdf), 0);
}

/*
 * Kovalen's own, outside POSIX (declared where it is used: wm/wm_flat.c):
 * a descriptor that owns Kovalen handle `handle`, one the program was
 * given rather than opened through this layer - the system file
 * chooser's answer (wm.h WM_EVENT_CHOSEN). `access`: 0 read only, 1 write
 * only (what the chooser's handle allows: Open and Folder read, Save
 * writes). `path`: where it is (absolute), for the calls that resolve
 * names beside it (openat on a folder), or NULL. The descriptor is
 * close-on-exec; close() closes the handle. The descriptor, or
 * -EBADF (not a file or folder handle, or a descriptor names it already:
 * it is not the caller's to give), -EINVAL, -EMFILE (no descriptor free:
 * the handle is closed, as open's would be).
 */
int __kovalen_fd_adopt(int handle, int access, const char *path)
{
	if (access != 0 && access != 1)
		return -KE_INVAL;
	/* 0-2 resolved first, so "named" is the whole truth: an unresolved
	 * standard number would otherwise look free here and then be made
	 * stdout too. (fd.c's constructor resolves them before main, so this
	 * is the second line of defence, not the first.) */
	__kv_std_resolve();
	if ((unsigned)handle >= KV_HANDLES || __kv_handle_named(handle))
		return -KE_BADF;
	struct file_info info;
	if (KV2(SYS_FILE_FSTAT, handle, &info) < 0)
		return -KE_BADF;
	unsigned kind = info.type == FILE_TYPE_DIR ? KV_FD_DIR : KV_FD_FILE;
	unsigned fdf = KV_FDF_CLOEXEC | (access == 1 ? KV_FDF_WRONLY : KV_FDF_RDONLY);
	__kv_set_handle_path(handle, path != NULL && path[0] == '/' ? path : "");
	__kv_handle_opened(handle);
	/* (A failed install has closed the handle already.) */
	return __kv_fd_install(kv_fd_entry(handle, kind, fdf), 0);
}

/* -------------------------------------------------------------- stat -- */

struct kv_stat {
	unsigned long st_dev, st_ino, st_nlink;
	unsigned st_mode, st_uid, st_gid, pad0;
	unsigned long st_rdev;
	long st_size, st_blksize, st_blocks;
	long st_atime_sec, st_atime_nsec;
	long st_mtime_sec, st_mtime_nsec;
	long st_ctime_sec, st_ctime_nsec;
	long unused[3];
};
_Static_assert(sizeof(struct kv_stat) == 144, "Linux x86-64 struct stat");

#define L_S_IFIFO  0010000
#define L_S_IFCHR  0020000
#define L_S_IFDIR  0040000
#define L_S_IFREG  0100000
#define L_S_IFLNK  0120000
#define L_S_IFSOCK 0140000

static void fill_stat(struct kv_stat *st, const struct file_info *info, const char *abs)
{
	__builtin_memset(st, 0, sizeof *st);
	unsigned type = info->type == FILE_TYPE_DIR ? L_S_IFDIR :
	                info->type == FILE_TYPE_LINK ? L_S_IFLNK :
	                info->type == FILE_TYPE_DEVICE ? L_S_IFCHR : L_S_IFREG;
	st->st_dev = 1;
	st->st_ino = __kv_ino(abs);
	st->st_nlink = info->links ? info->links : 1;
	st->st_mode = type | (info->mode & 07777);
	if (type == L_S_IFCHR)          /* Linux's numbers: mem 1,3 and 1,5 */
		st->st_rdev = __builtin_strcmp(abs, "/dev/zero") == 0 ? 0x105 : 0x103;
	st->st_uid = info->uid;
	st->st_gid = info->gid;
	st->st_size = (long)info->size;
	st->st_blksize = 4096;
	st->st_blocks = (long)((info->size + 511) / 512);
	st->st_mtime_sec = info->modified;
	st->st_atime_sec = info->modified;
	st->st_ctime_sec = info->created ? info->created : info->modified;
}

/* The four times with their nanoseconds (SYS_FILE_TIMES), over what
 * fill_stat put there from struct file_info. On a kernel or a file that
 * gives none (a device), fill_stat's stay. */
static void fill_times(struct kv_stat *st, const struct file_times *t)
{
	st->st_atime_sec = t->accessed;
	st->st_atime_nsec = t->accessed_ns;
	st->st_mtime_sec = t->modified;
	st->st_mtime_nsec = t->modified_ns;
	st->st_ctime_sec = t->changed;
	st->st_ctime_nsec = t->changed_ns;
}

/* A descriptor with no file behind it: a pipe, socket or the console. */
static long stat_special(unsigned long long e, struct kv_stat *st)
{
	__builtin_memset(st, 0, sizeof *st);
	unsigned kind = KV_FD_KIND(e);
	st->st_dev = 2;
	st->st_ino = (unsigned long)KV_FD_HANDLE(e) + 2;
	st->st_nlink = 1;
	st->st_blksize = 4096;
	st->st_mode = kind == KV_FD_PIPE ? (L_S_IFIFO | 0600) :
	              kind == KV_FD_SOCKET ? (L_S_IFSOCK | 0777) : (L_S_IFCHR | 0620);
	long uid = __kv_dispatch(102 /* getuid */, 0, 0, 0, 0, 0, 0);
	long gid = __kv_dispatch(104 /* getgid */, 0, 0, 0, 0, 0, 0);
	st->st_uid = (unsigned)uid;
	st->st_gid = (unsigned)gid;
	return 0;
}

hidden long __kv_fstat(long fd, void *out)
{
	unsigned long long e = __kv_fd_get(fd);
	if (e == 0)
		return -KE_BADF;
	unsigned kind = KV_FD_KIND(e);
	if (kind != KV_FD_FILE && kind != KV_FD_DIR)
		return stat_special(e, out);
	/* The details and the times in one call (FILE_TIMES_FSTAT); a kernel
	 * before it (-EINVAL) is asked twice. */
	struct file_details d;
	long r = KV4(SYS_FILE_TIMES, FILE_TIMES_FSTAT, KV_FD_HANDLE(e), &d, 0);
	if (r == 0) {
		fill_stat(out, &d.info, __kv_handle_path(KV_FD_HANDLE(e)));
		fill_times(out, &d.times);
		return 0;
	}
	if (r != -KE_INVAL)
		return __kv_err(r);
	r = KV2(SYS_FILE_FSTAT, KV_FD_HANDLE(e), &d.info);
	if (r < 0)
		return __kv_err(r);
	fill_stat(out, &d.info, __kv_handle_path(KV_FD_HANDLE(e)));
	if (KV4(SYS_FILE_TIMES, FILE_TIMES_FGET, KV_FD_HANDLE(e), &d.times, 0) == 0)
		fill_times(out, &d.times);
	return 0;
}

#define L_AT_SYMLINK_NOFOLLOW 0x100
#define L_AT_EMPTY_PATH       0x1000
#define L_AT_REMOVEDIR        0x200
#define L_AT_SYMLINK_FOLLOW   0x400
#define L_AT_EACCESS          0x200

hidden long __kv_fstatat(long dirfd, const char *path, void *out, long flags)
{
	if ((flags & L_AT_EMPTY_PATH) && path[0] == 0)
		return dirfd == L_AT_FDCWD ? __kv_fstatat(L_AT_FDCWD, ".", out, 0)
		                           : __kv_fstat(dirfd, out);
	if (flags & ~(L_AT_SYMLINK_NOFOLLOW | L_AT_EMPTY_PATH))
		return -KE_INVAL;
	if (path[0] == 0)
		return -KE_NOENT;
	char abs[FILE_PATH_MAX];
	long r = __kv_resolve(dirfd, path, abs);
	if (r < 0)
		return r;
	/* One walk of the path (FILE_TIMES_STAT); a kernel before it
	 * (-EINVAL) is asked twice. */
	unsigned nofollow = (flags & L_AT_SYMLINK_NOFOLLOW) ? FILE_TIMES_NOFOLLOW : 0;
	struct file_details d;
	r = KV4(SYS_FILE_TIMES, FILE_TIMES_STAT, abs, &d, nofollow);
	if (r == 0) {
		fill_stat(out, &d.info, abs);
		fill_times(out, &d.times);
		return 0;
	}
	if (r != -KE_INVAL)
		return __kv_err(r);
	r = nofollow ? KV3(SYS_LINK, LINK_LSTAT, abs, &d.info) : KV2(SYS_FILE_STAT, abs, &d.info);
	if (r < 0)
		return __kv_err(r);
	fill_stat(out, &d.info, abs);
	if (KV4(SYS_FILE_TIMES, FILE_TIMES_GET, abs, &d.times, nofollow) == 0)
		fill_times(out, &d.times);
	return 0;
}

/* ------------------------------------------------------------- times -- */

#define L_UTIME_NOW  0x3fffffffL
#define L_UTIME_OMIT 0x3ffffffeL

struct kv_timespec { long tv_sec, tv_nsec; };

/* One time of utimensat's pair into Kovalen's: UTIME_NOW and UTIME_OMIT
 * are FILE_TIME_NOW and FILE_TIME_OMIT; anything else must be a real
 * nanosecond count. */
static long one_time(const struct kv_timespec *ts, int64_t *seconds, uint32_t *ns)
{
	if (ts->tv_nsec == L_UTIME_NOW || ts->tv_nsec == L_UTIME_OMIT) {
		*seconds = 0;
		*ns = ts->tv_nsec == L_UTIME_NOW ? FILE_TIME_NOW : FILE_TIME_OMIT;
		return 0;
	}
	if (ts->tv_nsec < 0 || ts->tv_nsec >= 1000000000L)
		return -KE_INVAL;
	*seconds = ts->tv_sec;
	*ns = (uint32_t)ts->tv_nsec;
	return 0;
}

/* utimensat (and futimens: path NULL, or "" with AT_EMPTY_PATH, means
 * the descriptor's own file). times NULL: both now. A link's own times
 * can't be set (AT_SYMLINK_NOFOLLOW on a link: EOPNOTSUPP). */
hidden long __kv_utimensat(long dirfd, const char *path, const void *times, long flags)
{
	if (flags & ~(L_AT_SYMLINK_NOFOLLOW | L_AT_EMPTY_PATH))
		return -KE_INVAL;
	struct file_times t;
	__builtin_memset(&t, 0, sizeof t);
	if (times == 0) {
		t.accessed_ns = t.modified_ns = FILE_TIME_NOW;
	} else {
		const struct kv_timespec *ts = times;
		long r = one_time(&ts[0], &t.accessed, &t.accessed_ns);
		if (r == 0)
			r = one_time(&ts[1], &t.modified, &t.modified_ns);
		if (r < 0)
			return r;
	}
	if (path == 0 || (path[0] == 0 && (flags & L_AT_EMPTY_PATH))) {
		unsigned long long e = __kv_fd_get(dirfd);
		if (e == 0)
			return -KE_BADF;
		if (KV_FD_KIND(e) != KV_FD_FILE && KV_FD_KIND(e) != KV_FD_DIR)
			return -KE_NOSYS;       /* a pipe, socket or the console */
		/* A folder's handle can't be opened to write, which FSET needs
		 * (abi/file.h): its times go by its path, as fchdir does, with
		 * the path's own checks. */
		const char *dir = KV_FD_KIND(e) == KV_FD_DIR ? __kv_handle_path(KV_FD_HANDLE(e)) : "";
		if (dir[0] != 0)
			return __kv_err(KV4(SYS_FILE_TIMES, FILE_TIMES_SET, dir, &t, 0));
		return __kv_err(KV4(SYS_FILE_TIMES, FILE_TIMES_FSET, KV_FD_HANDLE(e), &t, 0));
	}
	if (path[0] == 0)
		return -KE_NOENT;
	char abs[FILE_PATH_MAX];
	long r = __kv_resolve(dirfd, path, abs);
	if (r < 0)
		return r;
	int nofollow = (flags & L_AT_SYMLINK_NOFOLLOW) != 0;
	r = KV4(SYS_FILE_TIMES, FILE_TIMES_SET, abs, &t, nofollow ? FILE_TIMES_NOFOLLOW : 0);
	if (r == -KE_LOOP && nofollow)
		return -KE_OPNOTSUPP;           /* the link itself was meant */
	return __kv_err(r);
}

/* utimes and futimesat (timevals, microseconds) - musl's own functions
 * go through utimensat; these are for a direct syscall(). */
hidden long __kv_futimesat(long dirfd, const char *path, const void *tv)
{
	if (tv == 0)
		return __kv_utimensat(dirfd, path, 0, 0);
	const long *v = tv;
	struct kv_timespec ts[2];
	for (int i = 0; i < 2; i++) {
		if (v[2 * i + 1] < 0 || v[2 * i + 1] >= 1000000L)
			return -KE_INVAL;
		ts[i].tv_sec = v[2 * i];
		ts[i].tv_nsec = v[2 * i + 1] * 1000;
	}
	return __kv_utimensat(dirfd, path, ts, 0);
}

/* utime: struct utimbuf (seconds only). */
hidden long __kv_utime(const char *path, const void *buf)
{
	if (buf == 0)
		return __kv_utimensat(L_AT_FDCWD, path, 0, 0);
	const long *v = buf;
	struct kv_timespec ts[2] = { { v[0], 0 }, { v[1], 0 } };
	return __kv_utimensat(L_AT_FDCWD, path, ts, 0);
}

/* statx: what musl's fstatat does not use on x86-64, but programs may
 * call it directly (syscall(SYS_statx)): ENOSYS makes them fall back. */

/* ------------------------------------------------------------ access -- */

#define L_R_OK 4
#define L_W_OK 2
#define L_X_OK 1

hidden long __kv_faccessat(long dirfd, const char *path, long mode, long flags)
{
	if (mode & ~7L)
		return -KE_INVAL;
	struct kv_stat st;
	long r = __kv_fstatat(dirfd, path, &st, flags & L_AT_SYMLINK_NOFOLLOW);
	if (r < 0 || mode == 0)
		return r;
	long uid = __kv_dispatch(102, 0, 0, 0, 0, 0, 0);
	long gid = __kv_dispatch(104, 0, 0, 0, 0, 0, 0);
	unsigned bits;
	if (uid == 0) {
		/* root reads and writes everything; runs what has some x bit. */
		if ((mode & L_X_OK) && !(st.st_mode & 0111) && (st.st_mode & 0170000) != L_S_IFDIR)
			return -KE_ACCES;
		return 0;
	}
	if ((unsigned)uid == st.st_uid)
		bits = (st.st_mode >> 6) & 7;
	else if ((unsigned)gid == st.st_gid)
		bits = (st.st_mode >> 3) & 7;
	else
		bits = st.st_mode & 7;
	return ((unsigned)mode & ~bits) ? -KE_ACCES : 0;
}

/* ------------------------------------------------------- directories -- */

struct kv_dirent64 {
	unsigned long d_ino;
	long d_off;
	unsigned short d_reclen;
	unsigned char d_type;
	char d_name[];
};

#define L_DT_CHR 2
#define L_DT_DIR 4
#define L_DT_REG 8
#define L_DT_LNK 10

/* Entries read so far per directory handle (d_off). */
static long dir_offsets[KV_HANDLES];

hidden long __kv_getdents64(long fd, void *buffer, long size)
{
	unsigned long long e = __kv_fd_get(fd);
	if (e == 0)
		return -KE_BADF;
	if (KV_FD_KIND(e) != KV_FD_DIR)
		return -KE_NOTDIR;
	int h = KV_FD_HANDLE(e);
	/* Read another entry only while the biggest one still fits: an
	 * entry taken from the kernel can't be put back. */
	const long biggest = (long)((sizeof(struct kv_dirent64) + FILE_NAME_MAX + 1 + 7) & ~7UL);
	if (size < biggest)
		return -KE_INVAL;
	const char *dir = __kv_handle_path(h);
	long used = 0;
	struct file_entry entry;
	while (size - used >= biggest) {
		long r = KV2(SYS_DIR_READ, h, &entry);
		if (r < 0)
			return used > 0 ? used : __kv_err(r);
		if (r == 0)
			break;
		size_t name_len = kv_strlen(entry.name);
		struct kv_dirent64 *d = (struct kv_dirent64 *)((char *)buffer + used);
		unsigned short reclen = (unsigned short)((sizeof *d + name_len + 1 + 7) & ~7UL);
		char path[2 * FILE_PATH_MAX];
		size_t dl = kv_strlen(dir);
		kv_strcpy(path, dir, sizeof path);
		if (dl > 1)
			path[dl++] = '/';
		kv_strcpy(path + dl, entry.name, sizeof path - dl);
		d->d_ino = __kv_ino(path);
		d->d_off = ++dir_offsets[(unsigned)h % KV_HANDLES];
		d->d_reclen = reclen;
		d->d_type = entry.type == FILE_TYPE_DIR ? L_DT_DIR :
		            entry.type == FILE_TYPE_LINK ? L_DT_LNK :
		            entry.type == FILE_TYPE_DEVICE ? L_DT_CHR : L_DT_REG;
		__builtin_memcpy(d->d_name, entry.name, name_len + 1);
		used += reclen;
	}
	return used;
}

/* lseek on a directory: only back to the start (rewinddir). */
hidden long __kv_dir_rewind(int h)
{
	dir_offsets[(unsigned)h % KV_HANDLES] = 0;
	return __kv_err(KV3(SYS_FILE_SEEK, h, 0, SEEK_SET));
}

hidden void __kv_handle_opened(int h)
{
	if ((unsigned)h < KV_HANDLES)
		dir_offsets[h] = 0;
}

/* -------------------------------------------------- the path calls -- */

static long path_call1(long sys, long dirfd, const char *path)
{
	char abs[FILE_PATH_MAX];
	long r = __kv_resolve(dirfd, path, abs);
	return r < 0 ? r : __kv_err(KV1(sys, abs));
}

hidden long __kv_mkdirat(long dirfd, const char *path, long mode)
{
	char abs[FILE_PATH_MAX];
	long r = __kv_resolve(dirfd, path, abs);
	if (r < 0)
		return r;
	r = KV1(SYS_DIR_CREATE, abs);
	if (r < 0)
		return __kv_err(r);
	KV2(SYS_CHMOD, abs, (unsigned)mode & 07777 & ~current_umask);
	return 0;
}

hidden long __kv_unlinkat(long dirfd, const char *path, long flags)
{
	if (flags & ~(long)L_AT_REMOVEDIR)
		return -KE_INVAL;
	if (flags & L_AT_REMOVEDIR)
		return path_call1(SYS_DIR_DELETE, dirfd, path);
	char abs[FILE_PATH_MAX];
	long r = __kv_resolve(dirfd, path, abs);
	if (r < 0)
		return r;
	r = KV1(SYS_FILE_DELETE, abs);
	/* Linux: unlink of a folder is EISDIR. */
	if (r == -KE_ISDIR || r == -KE_PERM) {
		struct file_info info;
		if (KV3(SYS_LINK, LINK_LSTAT, abs, &info) == 0 && info.type == FILE_TYPE_DIR)
			return -KE_ISDIR;
	}
	return __kv_err(r);
}

#define L_RENAME_NOREPLACE 1

/* What is at `path`, a link not followed: FILE_TYPE_*, or an error
 * (-KE_NOENT: nothing). */
static long type_at(const char *path)
{
	struct file_info info;
	long r = KV3(SYS_LINK, LINK_LSTAT, path, &info);
	return r < 0 ? r : (long)info.type;
}

/* Kovalen's rename refused because `to` exists (FAT, exFAT and the RAM
 * file system keep the old name; ext4 replaces by itself). Linux's answer:
 * a file over a file replaces it - file_replace, in one step a power cut
 * can't leave half done (docs/SAFE_SAVING.md); a folder over something
 * else ENOTDIR, something else over a folder EISDIR. Still EEXIST: a
 * folder over a folder (Linux would replace an empty one) and a link on
 * either side (file_replace follows the link at `to`, rename must not). */
static long rename_over(const char *from, const char *to)
{
	long source = type_at(from);
	long target = type_at(to);
	if (source < 0 || target < 0)
		return __kv_err(source < 0 ? source : target);
	if (source == FILE_TYPE_DIR && target != FILE_TYPE_DIR)
		return -KE_NOTDIR;
	if (source != FILE_TYPE_DIR && target == FILE_TYPE_DIR)
		return -KE_ISDIR;
	if (source == FILE_TYPE_FILE && target == FILE_TYPE_FILE)
		return __kv_err(KV2(SYS_FILE_REPLACE, from, to));
	return -KE_EXIST;
}

/* rename, renameat, renameat2. RENAME_NOREPLACE: EEXIST if `to` is there
 * (looked at first, so not atomic against another process making it);
 * RENAME_EXCHANGE and RENAME_WHITEOUT are not kept (EINVAL). The same
 * path twice: nothing to do (the kernel's rename). */
hidden long __kv_renameat(long olddir, const char *from, long newdir, const char *to,
                          long flags)
{
	if (flags & ~(long)L_RENAME_NOREPLACE)
		return -KE_INVAL;
	char a[FILE_PATH_MAX], b[FILE_PATH_MAX];
	long r = __kv_resolve(olddir, from, a);
	if (r == 0)
		r = __kv_resolve(newdir, to, b);
	if (r < 0)
		return r;
	if (flags & L_RENAME_NOREPLACE) {
		r = type_at(b);
		if (r >= 0)
			return -KE_EXIST;
		if (r != -KE_NOENT)
			return __kv_err(r);
	}
	r = KV2(SYS_RENAME, a, b);
	if (r == -KE_EXIST && !(flags & L_RENAME_NOREPLACE))
		return rename_over(a, b);
	return __kv_err(r);
}

hidden long __kv_chdir(const char *path)
{
	return path_call1(SYS_CHDIR, L_AT_FDCWD, path);
}

hidden long __kv_fchdir(long fd)
{
	unsigned long long e = __kv_fd_get(fd);
	if (e == 0)
		return -KE_BADF;
	if (KV_FD_KIND(e) != KV_FD_DIR)
		return -KE_NOTDIR;
	return __kv_err(KV1(SYS_CHDIR, __kv_handle_path(KV_FD_HANDLE(e))));
}

hidden long __kv_getcwd(char *buffer, long size)
{
	long n = KV2(SYS_GETCWD, buffer, size);
	if (n < 0)
		return __kv_err(n);
	return n + 1;                   /* Linux: the length with its '\0' */
}

/*
 * AT_SYMLINK_NOFOLLOW for chmod and chown (audit 14): the name itself,
 * never what a link there names - an archive extractor running as root
 * that restores modes with fchmodat(..., AT_SYMLINK_NOFOLLOW) must not
 * change the file a planted link points at. Kovalen's SYS_CHMOD and
 * SYS_CHOWN follow the last part; the confined calls on its folder
 * (SYS_FILE_BENEATH CHMOD and CHOWN, abi/file.h) never do, and decide
 * under the file system's lock, so no link can be put there in between.
 * A link itself: EOPNOTSUPP, Linux's answer for a link's mode (a link's
 * mode is always 0777, its owner whoever made it). Unknown flags: EINVAL.
 *
 * nofollow_call: `abs`'s folder opened as the base, op on the last part;
 * 1 if abs is "/" (no last part, and never a link).
 */
static long nofollow_call(unsigned op, const char *abs, unsigned long a, unsigned long b,
                          long *result)
{
	size_t n = kv_strlen(abs), cut = n;
	while (cut > 0 && abs[cut - 1] != '/')
		cut--;
	if (cut == 0 || cut == n)
		return 1;                   /* "/" (resolved paths are absolute) */
	char dir[FILE_PATH_MAX];
	size_t dn = cut > 1 ? cut - 1 : 1;  /* "/a" -> "/", "/a/b" -> "/a" */
	__builtin_memcpy(dir, abs, dn);
	dir[dn] = 0;
	long base = KV2(SYS_FILE_OPEN, dir, FILE_READ | FILE_DIRECTORY);
	if (base < 0) {
		*result = __kv_err(base);
		return 0;
	}
	long r = KV5(SYS_FILE_BENEATH, op, base, abs + cut, a, b);
	KV1(SYS_HANDLE_CLOSE, base);
	*result = r == -KE_LOOP ? -KE_OPNOTSUPP : __kv_err(r);
	return 0;
}

hidden long __kv_fchmodat(long dirfd, const char *path, long mode, long flags)
{
	if (flags & ~(long)L_AT_SYMLINK_NOFOLLOW)
		return -KE_INVAL;
	char abs[FILE_PATH_MAX];
	long r = __kv_resolve(dirfd, path, abs);
	if (r < 0)
		return r;
	unsigned m = (unsigned)mode & 07777;
	if ((flags & L_AT_SYMLINK_NOFOLLOW) && nofollow_call(FILE_BENEATH_CHMOD, abs, m, 0, &r) == 0)
		return r;
	return __kv_err(KV2(SYS_CHMOD, abs, m));
}

/*
 * fchmod and fchown (fresh review of audit 14, F1): the open file itself.
 * Kovalen's handles have no chmod of their own, and by the name they were
 * opened at, a program running as root that does mkstemp, write, fchown,
 * rename in a folder others write could have its fchown applied to a hard
 * link to another file put at that name meanwhile. FILE_BENEATH_RIGHTS on
 * the name's folder acts only if the name is still the file the handle is
 * open on (else ESTALE: the file was renamed or replaced since it was
 * opened, where Linux would still change it).
 */
static long handle_rights(unsigned long long e, unsigned mode, unsigned uid, unsigned gid)
{
	const char *p = __kv_handle_path(KV_FD_HANDLE(e));
	if (!p[0] || (KV_FD_KIND(e) != KV_FD_FILE && KV_FD_KIND(e) != KV_FD_DIR))
		return -KE_BADF;
	struct file_rights rights = { mode, uid, gid, 0 };
	long r;
	if (nofollow_call(FILE_BENEATH_RIGHTS, p, (unsigned long)&rights,
	                  (unsigned long)KV_FD_HANDLE(e), &r) == 0)
		return r;
	/* "/" itself: no name to swap. */
	if (uid != FILE_RIGHTS_KEEP || gid != FILE_RIGHTS_KEEP) {
		struct file_info info;
		r = KV2(SYS_FILE_STAT, p, &info);
		if (r < 0)
			return __kv_err(r);
		r = KV3(SYS_CHOWN, p, uid != FILE_RIGHTS_KEEP ? uid : info.uid,
		        gid != FILE_RIGHTS_KEEP ? gid : info.gid);
		if (r < 0 || mode == FILE_RIGHTS_KEEP)
			return __kv_err(r);
	}
	return __kv_err(KV2(SYS_CHMOD, p, mode));
}

hidden long __kv_fchmod(long fd, long mode)
{
	unsigned long long e = __kv_fd_get(fd);
	if (e == 0)
		return -KE_BADF;
	return handle_rights(e, (unsigned)mode & 07777, FILE_RIGHTS_KEEP, FILE_RIGHTS_KEEP);
}

hidden long __kv_fchownat(long dirfd, const char *path, long uid, long gid, long flags)
{
	if (flags & ~(long)(L_AT_SYMLINK_NOFOLLOW | L_AT_EMPTY_PATH))
		return -KE_INVAL;
	char abs[FILE_PATH_MAX];
	long r;
	int nofollow = (flags & L_AT_SYMLINK_NOFOLLOW) != 0;
	if ((flags & L_AT_EMPTY_PATH) && path[0] == 0) {
		/* The open file itself (it is never a link): fchown. -1 keeps
		 * a part (FILE_RIGHTS_KEEP is the same number); both -1 change
		 * nothing, as on Linux. */
		unsigned long long e = __kv_fd_get(dirfd);
		if (e == 0)
			return -KE_BADF;
		if ((unsigned)uid == 0xffffffffu && (unsigned)gid == 0xffffffffu)
			return __kv_handle_path(KV_FD_HANDLE(e))[0] ? 0 : -KE_BADF;
		return handle_rights(e, FILE_RIGHTS_KEEP, (unsigned)uid, (unsigned)gid);
	} else {
		r = __kv_resolve(dirfd, path, abs);
	}
	if (r < 0)
		return r;
	/* -1 keeps that part: Kovalen's chown takes both, so read them (of
	 * the name itself with AT_SYMLINK_NOFOLLOW: a link is refused by the
	 * chown below anyway). */
	if (uid == -1 || gid == -1 || (unsigned)uid == 0xffffffffu || (unsigned)gid == 0xffffffffu) {
		struct file_info info;
		r = nofollow ? KV3(SYS_LINK, LINK_LSTAT, abs, &info) : KV2(SYS_FILE_STAT, abs, &info);
		if (r < 0)
			return __kv_err(r);
		if (nofollow && info.type == FILE_TYPE_LINK)
			return -KE_OPNOTSUPP;
		if ((unsigned)uid == 0xffffffffu)
			uid = info.uid;
		if ((unsigned)gid == 0xffffffffu)
			gid = info.gid;
	}
	if (nofollow &&
	    nofollow_call(FILE_BENEATH_CHOWN, abs, (unsigned)uid, (unsigned)gid, &r) == 0)
		return r;
	return __kv_err(KV3(SYS_CHOWN, abs, (unsigned)uid, (unsigned)gid));
}

hidden long __kv_symlinkat(const char *target, long dirfd, const char *path)
{
	char abs[FILE_PATH_MAX];
	long r = __kv_resolve(dirfd, path, abs);
	return r < 0 ? r : __kv_err(KV3(SYS_LINK, LINK_SYMLINK, target, abs));
}

hidden long __kv_linkat(long olddir, const char *from, long newdir, const char *to, long flags)
{
	(void)flags;
	char a[FILE_PATH_MAX], b[FILE_PATH_MAX];
	long r = __kv_resolve(olddir, from, a);
	if (r == 0)
		r = __kv_resolve(newdir, to, b);
	return r < 0 ? r : __kv_err(KV3(SYS_LINK, LINK_HARD, a, b));
}

/*
 * "/proc/self/exe" (K587): Kovalen has no /proc, but Linux programs find
 * their own file through this link - Rust's std::env::current_exe, and so
 * its backtraces' symbols. The kernel gives every program its path at its
 * start (AT_EXECFN, abi/program.h: where the program file really is,
 * links resolved - the path Task Manager shows), so the answer needs no
 * system call. Only this name: /proc/PID/exe and the rest of /proc stay
 * ENOENT (docs/MUSL.md).
 */
unsigned long getauxval(unsigned long);

static long self_exe(char *target, unsigned long size)
{
	const char *path = (const char *)getauxval(AT_EXECFN);
	if (path == 0 || path[0] != '/')
		return -KE_NOENT;
	unsigned long n = 0;
	while (path[n] != '\0') {
		if (n + 1 >= size)
			return -KE_NAMETOOLONG;
		target[n] = path[n];
		n++;
	}
	target[n] = '\0';
	return (long)n;
}

hidden long __kv_readlinkat(long dirfd, const char *path, char *buffer, long size)
{
	if (size <= 0)
		return -KE_INVAL;
	char abs[FILE_PATH_MAX];
	long r = __kv_resolve(dirfd, path, abs);
	if (r < 0)
		return r;
	char target[FILE_PATH_MAX];
	static const char proc_self_exe[] = "/proc/self/exe";
	if (__builtin_memcmp(abs, proc_self_exe, sizeof proc_self_exe) == 0)
		r = self_exe(target, sizeof target);
	else
		r = KV4(SYS_LINK, LINK_READ, abs, target, sizeof target);
	if (r < 0)
		return __kv_err(r);
	/* Linux: no '\0', cut to the buffer. */
	long n = r < size ? r : size;
	__builtin_memcpy(buffer, target, (size_t)n);
	return n;
}

/* ----------------------------------------------------------- statfs -- */

struct kv_statfs {
	unsigned long f_type, f_bsize, f_blocks, f_bfree, f_bavail, f_files, f_ffree;
	int f_fsid[2];
	unsigned long f_namelen, f_frsize, f_flags, f_spare[4];
};
_Static_assert(sizeof(struct kv_statfs) == 120, "Linux x86-64 struct statfs");

static long fill_statfs(const char *abs, struct kv_statfs *out)
{
	struct fs_info info;
	long r = KV2(SYS_FS_INFO, abs, &info);
	if (r < 0)
		return __kv_err(r);
	__builtin_memset(out, 0, sizeof *out);
	unsigned long bs = info.block_size ? info.block_size : 4096;
	out->f_type = info.type[0] == 'f' ? 0x4d44 /* MSDOS */ :
	              info.type[0] == 'e' ? 0xef53 /* ext */ : 0x858458f6 /* ramfs */;
	out->f_bsize = bs;
	out->f_frsize = bs;
	out->f_blocks = info.total_bytes / bs;
	out->f_bfree = info.free_bytes / bs;
	out->f_bavail = out->f_bfree;
	/* Kovalen's file systems keep no count of file nodes: as many as
	 * blocks, as on Linux's tmpfs (programs divide by f_files). */
	out->f_files = out->f_blocks;
	out->f_ffree = out->f_bfree;
	out->f_namelen = 255;
	out->f_flags = info.read_only ? 1 /* ST_RDONLY */ : 0;
	return 0;
}

hidden long __kv_statfs(const char *path, void *out)
{
	char abs[FILE_PATH_MAX];
	long r = __kv_resolve(L_AT_FDCWD, path, abs);
	return r < 0 ? r : fill_statfs(abs, out);
}

hidden long __kv_fstatfs(long fd, void *out)
{
	unsigned long long e = __kv_fd_get(fd);
	if (e == 0)
		return -KE_BADF;
	const char *p = __kv_handle_path(KV_FD_HANDLE(e));
	if (!p[0])
		return -KE_INVAL;
	return fill_statfs(p, out);
}

/* --------------------------------------------- truncate, sync, pread -- */

hidden long __kv_ftruncate(long fd, long length)
{
	unsigned long long e = __kv_fd_get(fd);
	if (e == 0)
		return -KE_BADF;
	if (KV_FD_KIND(e) != KV_FD_FILE)
		return -KE_INVAL;
	if (length < 0)
		return -KE_INVAL;
	return __kv_err(KV2(SYS_FILE_TRUNCATE, KV_FD_HANDLE(e), length));
}

hidden long __kv_truncate(const char *path, long length)
{
	long fd = __kv_openat(L_AT_FDCWD, path, L_O_WRONLY | L_O_CLOEXEC, 0);
	if (fd < 0)
		return fd;
	long r = __kv_ftruncate(fd, length);
	__kv_close(fd);
	return r;
}

/*
 * fsync, fdatasync: SYS_FILE_SYNC on the descriptor's own handle - that
 * file's data and what describes it, not the whole disk. fdatasync is the
 * same call (Kovalen's file systems write a file's size and entry with
 * its data anyway). A folder works too (its entries: what a rename
 * changed); a pipe, socket or the console is EINVAL, as on Linux.
 * syncfs: the whole file system the descriptor is on (SYS_FS_SYNC with
 * the descriptor's path; every one when the path isn't known).
 */
hidden long __kv_fsync(long fd)
{
	unsigned long long e = __kv_fd_get(fd);
	if (e == 0)
		return -KE_BADF;
	unsigned kind = KV_FD_KIND(e);
	if (kind != KV_FD_FILE && kind != KV_FD_DIR)
		return -KE_INVAL;
	return __kv_err(KV1(SYS_FILE_SYNC, KV_FD_HANDLE(e)));
}

hidden long __kv_syncfs(long fd)
{
	unsigned long long e = __kv_fd_get(fd);
	if (e == 0)
		return -KE_BADF;
	const char *path = __kv_handle_path(KV_FD_HANDLE(e));
	return __kv_err(KV1(SYS_FS_SYNC, path[0] ? path : 0));
}

/*
 * pread / pwrite: SYS_FILE_PREAD / SYS_FILE_PWRITE, at the offset with the
 * position untouched, so threads sharing a descriptor don't disturb each
 * other (K237, done). O_APPEND still writes at the end, as on Linux.
 */
hidden long __kv_pread(long fd, void *buffer, long size, long offset, int write)
{
	unsigned long long e = __kv_fd_get(fd);
	if (e == 0)
		return -KE_BADF;
	if (KV_FD_KIND(e) != KV_FD_FILE)
		return KV_FD_KIND(e) == KV_FD_DIR ? -KE_ISDIR : -KE_SPIPE;
	if (offset < 0)
		return -KE_INVAL;
	int h = KV_FD_HANDLE(e);
	long r = write ? KV4(SYS_FILE_PWRITE, h, buffer, size, offset)
	               : KV4(SYS_FILE_PREAD, h, buffer, size, offset);
	return r == -KE_PERM ? -KE_BADF : __kv_err(r);
}

/* ------------------------------------------------------------- pipes -- */

hidden long __kv_pipe2(int *fds, long flags)
{
	if (flags & ~(long)(L_O_CLOEXEC | L_O_NONBLOCK | 040000 /* O_DIRECT */))
		return -KE_INVAL;
	int ends[2];
	__kv_std_resolve();
	long r = KV3(SYS_PIPE, PIPE_CREATE, ends, (flags & L_O_NONBLOCK) ? PIPE_NONBLOCK : 0);
	if (r < 0)
		return __kv_err(r);
	unsigned f = ((flags & L_O_CLOEXEC) ? KV_FDF_CLOEXEC : 0) |
	             ((flags & L_O_NONBLOCK) ? KV_FDF_NONBLOCK : 0);
	__kv_set_handle_path(ends[0], "");
	__kv_set_handle_path(ends[1], "");
	/* (A failed install closes its handle.) */
	int a = __kv_fd_install(kv_fd_entry(ends[0], KV_FD_PIPE, f | KV_FDF_RDONLY), 0);
	if (a < 0) {
		KV1(SYS_HANDLE_CLOSE, ends[1]);
		return a;
	}
	int b = __kv_fd_install(kv_fd_entry(ends[1], KV_FD_PIPE, f | KV_FDF_WRONLY), 0);
	if (b < 0) {
		__kv_close(a);
		return b;
	}
	fds[0] = a;
	fds[1] = b;
	return 0;
}

/* ------------------------------------------------------------- locks -- */

struct kv_flock {
	short l_type, l_whence;
	long l_start, l_len;
	int l_pid;
};

#define L_F_RDLCK 0
#define L_F_WRLCK 1
#define L_F_UNLCK 2
#define L_F_GETLK 5
#define L_F_SETLK 6
#define L_F_SETLKW 7
#define L_F_OFD_GETLK 36
#define L_F_OFD_SETLK 37
#define L_F_OFD_SETLKW 38

/*
 * fcntl locks are Kovalen's advisory locks (SYS_LOCK). F_GETLK, F_SETLK
 * and F_SETLKW ask for the PROGRAM's locks (FILE_LOCK_PROCESS, K237), as
 * POSIX says: one program's never conflict with each other, and closing
 * any descriptor of the file drops them all. The F_OFD_* ones (and
 * flock) belong to the open file description, as on Linux.
 */
hidden long __kv_fcntl_lock(long fd, long cmd, void *arg)
{
	unsigned long long e = __kv_fd_get(fd);
	if (e == 0)
		return -KE_BADF;
	if (KV_FD_KIND(e) != KV_FD_FILE)
		return -KE_INVAL;
	struct kv_flock *fl = arg;
	int h = KV_FD_HANDLE(e);
	long start = fl->l_start;
	if (fl->l_whence == 1) {
		long cur = KV3(SYS_FILE_SEEK, h, 0, SEEK_CUR);
		if (cur < 0)
			return __kv_err(cur);
		start += cur;
	} else if (fl->l_whence == 2) {
		struct file_info info;
		long r = KV2(SYS_FILE_FSTAT, h, &info);
		if (r < 0)
			return __kv_err(r);
		start += (long)info.size;
	} else if (fl->l_whence != 0) {
		return -KE_INVAL;
	}
	long len = fl->l_len;
	if (len < 0) {
		start += len;
		len = -len;
	}
	if (start < 0)
		return -KE_INVAL;
	struct file_lock lk = { 0 };
	if (cmd == L_F_GETLK || cmd == L_F_SETLK || cmd == L_F_SETLKW)
		lk.reserved = FILE_LOCK_PROCESS;
	lk.start = (unsigned long)start;
	lk.length = (unsigned long)len;
	lk.type = fl->l_type == L_F_RDLCK ? FILE_LOCK_SHARED :
	          fl->l_type == L_F_WRLCK ? FILE_LOCK_EXCLUSIVE : FILE_LOCK_UNLOCK;
	if (fl->l_type != L_F_RDLCK && fl->l_type != L_F_WRLCK && fl->l_type != L_F_UNLCK)
		return -KE_INVAL;
	switch (cmd) {
	case L_F_GETLK:
	case L_F_OFD_GETLK: {
		long r = KV3(SYS_LOCK, FILE_LOCK_QUERY, h, &lk);
		if (r < 0)
			return __kv_err(r);
		if (lk.type == FILE_LOCK_UNLOCK) {
			fl->l_type = L_F_UNLCK;
		} else {
			fl->l_type = lk.type == FILE_LOCK_SHARED ? L_F_RDLCK : L_F_WRLCK;
			fl->l_whence = 0;
			fl->l_start = (long)lk.start;
			fl->l_len = (long)lk.length;
			fl->l_pid = cmd == L_F_GETLK ? (int)lk.pid : -1;
		}
		return 0;
	}
	case L_F_SETLK:
	case L_F_OFD_SETLK: {
		long r = KV3(SYS_LOCK, FILE_LOCK_TRY, h, &lk);
		return r == -KE_AGAIN ? -KE_AGAIN : __kv_err(r);
	}
	default: /* SETLKW */
		return __kv_err(KV4(SYS_LOCK, FILE_LOCK_WAIT, h, &lk, TIMEOUT_FOREVER));
	}
}

#define L_LOCK_SH 1
#define L_LOCK_EX 2
#define L_LOCK_NB 4
#define L_LOCK_UN 8

hidden long __kv_flock(long fd, long op)
{
	unsigned long long e = __kv_fd_get(fd);
	if (e == 0)
		return -KE_BADF;
	if (KV_FD_KIND(e) != KV_FD_FILE && KV_FD_KIND(e) != KV_FD_DIR)
		return -KE_INVAL;
	struct file_lock lk = { 0 };
	lk.start = 0;
	lk.length = 0;
	switch (op & ~L_LOCK_NB) {
	case L_LOCK_SH: lk.type = FILE_LOCK_SHARED; break;
	case L_LOCK_EX: lk.type = FILE_LOCK_EXCLUSIVE; break;
	case L_LOCK_UN: lk.type = FILE_LOCK_UNLOCK; break;
	default: return -KE_INVAL;
	}
	int h = KV_FD_HANDLE(e);
	if ((op & L_LOCK_NB) || lk.type == FILE_LOCK_UNLOCK) {
		long r = KV3(SYS_LOCK, FILE_LOCK_TRY, h, &lk);
		return r == -KE_AGAIN ? -11 /* EWOULDBLOCK */ : __kv_err(r);
	}
	return __kv_err(KV4(SYS_LOCK, FILE_LOCK_WAIT, h, &lk, TIMEOUT_FOREVER));
}

hidden long __kv_umask(long mask)
{
	return kv_umask(mask);
}

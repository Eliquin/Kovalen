/*
 * muslfiles.c - files, folders, pipes, poll/select, sockets, processes
 * and the environment on Kovalen's musl (docs/MUSL.md, Phase 2): the
 * calls of the file and socket families as a ported Unix program uses
 * them, each checked against what POSIX says. Run with "child" it is the
 * program posix_spawn starts (it reports its environment and standard
 * descriptors and exits 7), with "shellexec" it execle's the shell (K242:
 * "/bin/sh" is kosh, checked with system, popen, execle and
 * posix_spawnp); with "rename FOLDER" it checks only rename
 * over existing names, in FOLDER (made and removed; the kernel test runs
 * it on the RAM file system, FAT32 and exFAT). Exits 0 only if everything
 * holds.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sched.h>
#include <pthread.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <sys/sysinfo.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

extern char **environ;
static int failures;

#define CHECK(condition)                                                      \
	do {                                                                  \
		if (!(condition)) {                                           \
			fprintf(stderr, "muslfiles: FAILED %s (line %d, errno %d)\n", \
			        #condition, __LINE__, errno);                 \
			failures++;                                           \
		}                                                             \
	} while (0)

#define DIR_ "/tmp/muslfiles"

/* ------------------------------------------------------------- files -- */


/* A thread that preads one byte at its offset, again and again. */
struct preader { int fd; int offset; int wrong; };

static void *preader_run(void *arg)
{
	struct preader *p = arg;
	for (int i = 0; i < 200; i++) {
		char c = 0;
		if (pread(p->fd, &c, 1, p->offset) != 1 || c != "0123456789abcdef"[p->offset])
			p->wrong++;
	}
	return NULL;
}

static void check_files(void)
{
	mkdir(DIR_, 0755);
	CHECK(access(DIR_, F_OK) == 0);
	struct stat st;
	CHECK(stat(DIR_, &st) == 0 && S_ISDIR(st.st_mode));

	int fd = open(DIR_ "/a.txt", O_RDWR | O_CREAT | O_TRUNC, 0640);
	CHECK(fd >= 3);
	CHECK(write(fd, "hello, world\n", 13) == 13);
	CHECK(lseek(fd, 0, SEEK_CUR) == 13);
	CHECK(lseek(fd, 7, SEEK_SET) == 7);
	char buf[64] = { 0 };
	CHECK(read(fd, buf, 5) == 5 && memcmp(buf, "world", 5) == 0);
	CHECK(fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size == 13);
	CHECK((st.st_mode & 0777) == (0640 & ~022) || (st.st_mode & 0777) == 0640);

	/* pread/pwrite leave the position alone. */
	CHECK(pwrite(fd, "HELLO", 5, 0) == 5);
	memset(buf, 0, sizeof buf);
	CHECK(pread(fd, buf, 5, 0) == 5 && memcmp(buf, "HELLO", 5) == 0);
	CHECK(lseek(fd, 0, SEEK_CUR) == 12);
	/* Two threads reading one descriptor at their own offsets, while
	 * this one reads it in order: none disturbs another (K237). */
	{
		CHECK(pwrite(fd, "0123456789abcdef", 16, 0) == 16);
		CHECK(lseek(fd, 0, SEEK_SET) == 0);
		struct preader pr[2] = { { fd, 2, 0 }, { fd, 11, 0 } };
		pthread_t t[2];
		CHECK(pthread_create(&t[0], NULL, preader_run, &pr[0]) == 0);
		CHECK(pthread_create(&t[1], NULL, preader_run, &pr[1]) == 0);
		int in_order = 1;
		for (int i = 0; i < 200; i++) {
			char c;
			if (lseek(fd, i % 16, SEEK_SET) != i % 16 || read(fd, &c, 1) != 1 ||
			    c != "0123456789abcdef"[i % 16])
				in_order = 0;
		}
		pthread_join(t[0], NULL);
		pthread_join(t[1], NULL);
		CHECK(in_order && pr[0].wrong == 0 && pr[1].wrong == 0);
		CHECK(lseek(fd, 12, SEEK_SET) == 12);
	}

	CHECK(ftruncate(fd, 5) == 0);
	CHECK(fstat(fd, &st) == 0 && st.st_size == 5);
	CHECK(fsync(fd) == 0);
	/* fsync and fdatasync: this file's own sync (SYS_FILE_SYNC); a
	 * folder's too (what a rename changed); not a pipe's. syncfs: the
	 * file system the descriptor is on. */
	CHECK(fdatasync(fd) == 0);
	CHECK(syncfs(fd) == 0);
	int dir_fd = open(DIR_, O_RDONLY | O_DIRECTORY);
	CHECK(dir_fd >= 0 && fsync(dir_fd) == 0);
	close(dir_fd);
	int sp[2];
	CHECK(pipe(sp) == 0);
	errno = 0;
	CHECK(fsync(sp[0]) == -1 && errno == EINVAL);
	close(sp[0]);
	close(sp[1]);
	errno = 0;
	CHECK(fsync(9999) == -1 && errno == EBADF);

	/* Descriptor flags. */
	CHECK((fcntl(fd, F_GETFL) & O_ACCMODE) == O_RDWR);
	CHECK(fcntl(fd, F_SETFD, FD_CLOEXEC) == 0 && fcntl(fd, F_GETFD) == FD_CLOEXEC);
	int fd2 = dup(fd);
	CHECK(fd2 > fd && fcntl(fd2, F_GETFD) == 0);
	CHECK(lseek(fd2, 0, SEEK_CUR) == lseek(fd, 0, SEEK_CUR));
	close(fd2);

	/* Locks: an exclusive one, seen from the same process (POSIX: own
	 * locks never conflict) and flock. */
	struct flock fl = { .l_type = F_WRLCK, .l_whence = SEEK_SET, .l_start = 0, .l_len = 0 };
	CHECK(fcntl(fd, F_SETLK, &fl) == 0);
	fl.l_type = F_UNLCK;
	CHECK(fcntl(fd, F_SETLK, &fl) == 0);
	CHECK(flock(fd, LOCK_EX | LOCK_NB) == 0);
	CHECK(flock(fd, LOCK_UN) == 0);
	/* POSIX locks are the program's (K237): taken through one open, they
	 * don't stop the program through another; an OFD lock (another
	 * owner) is stopped; closing ANY descriptor of the file drops them. */
	{
		int other = open(DIR_ "/a.txt", O_RDWR);
		CHECK(other >= 0);
		struct flock w = { .l_type = F_WRLCK, .l_whence = SEEK_SET };
		CHECK(fcntl(fd, F_SETLK, &w) == 0);
		CHECK(fcntl(other, F_SETLK, &w) == 0);
		struct flock g = { .l_type = F_WRLCK, .l_whence = SEEK_SET };
		CHECK(fcntl(other, F_GETLK, &g) == 0 && g.l_type == F_UNLCK);
		struct flock o = { .l_type = F_WRLCK, .l_whence = SEEK_SET };
		errno = 0;
		CHECK(fcntl(other, F_OFD_SETLK, &o) == -1 && errno == EAGAIN);
		int third = open(DIR_ "/a.txt", O_RDONLY);
		CHECK(third >= 0);
		close(third);                   /* drops the program's locks */
		CHECK(fcntl(other, F_OFD_SETLK, &o) == 0);
		o.l_type = F_UNLCK;
		CHECK(fcntl(other, F_OFD_SETLK, &o) == 0);
		close(other);
	}
	close(fd);

	/* O_EXCL, O_APPEND, rename, link, symlink, unlink. */
	errno = 0;
	CHECK(open(DIR_ "/a.txt", O_WRONLY | O_CREAT | O_EXCL, 0600) == -1 && errno == EEXIST);
	fd = open(DIR_ "/a.txt", O_WRONLY | O_APPEND);
	CHECK(fd >= 0);
	CHECK(write(fd, "!", 1) == 1);
	close(fd);
	CHECK(stat(DIR_ "/a.txt", &st) == 0 && st.st_size == 6);
	CHECK(rename(DIR_ "/a.txt", DIR_ "/b.txt") == 0);
	errno = 0;
	CHECK(stat(DIR_ "/a.txt", &st) == -1 && errno == ENOENT);
	CHECK(symlink("b.txt", DIR_ "/link") == 0);
	char target[64] = { 0 };
	CHECK(readlink(DIR_ "/link", target, sizeof target) == 5 && strcmp(target, "b.txt") == 0);
	CHECK(lstat(DIR_ "/link", &st) == 0 && S_ISLNK(st.st_mode));
	CHECK(stat(DIR_ "/link", &st) == 0 && S_ISREG(st.st_mode));
	CHECK(chmod(DIR_ "/b.txt", 0600) == 0);
	CHECK(stat(DIR_ "/b.txt", &st) == 0 && (st.st_mode & 0777) == 0600);
	/* Audit 14: AT_SYMLINK_NOFOLLOW is honoured - the link is not
	 * followed (Linux: EOPNOTSUPP for a link's mode), the file it
	 * names keeps its mode; a file that is not a link is changed;
	 * unknown flags are refused. lchown of a link likewise. */
	errno = 0;
	CHECK(fchmodat(AT_FDCWD, DIR_ "/link", 0644, AT_SYMLINK_NOFOLLOW) == -1 &&
	      errno == EOPNOTSUPP);
	CHECK(stat(DIR_ "/b.txt", &st) == 0 && (st.st_mode & 0777) == 0600);
	CHECK(fchmodat(AT_FDCWD, DIR_ "/b.txt", 0640, AT_SYMLINK_NOFOLLOW) == 0);
	CHECK(stat(DIR_ "/b.txt", &st) == 0 && (st.st_mode & 0777) == 0640);
	int folder_fd = open(DIR_, O_RDONLY | O_DIRECTORY);
	CHECK(folder_fd >= 0);
	CHECK(fchmodat(folder_fd, "b.txt", 0600, AT_SYMLINK_NOFOLLOW) == 0);
	CHECK(stat(DIR_ "/b.txt", &st) == 0 && (st.st_mode & 0777) == 0600);
	close(folder_fd);
	errno = 0;
	CHECK(fchmodat(AT_FDCWD, DIR_ "/b.txt", 0644, 0x4000) == -1 && errno == EINVAL);
	errno = 0;
	CHECK(lchown(DIR_ "/link", (uid_t)-1, (gid_t)-1) == -1 && errno == EOPNOTSUPP);
	errno = 0;
	CHECK(fchownat(AT_FDCWD, DIR_ "/b.txt", (uid_t)-1, (gid_t)-1, 0x4000) == -1 &&
	      errno == EINVAL);
	CHECK(fchownat(AT_FDCWD, DIR_ "/b.txt", (uid_t)-1, (gid_t)-1, AT_SYMLINK_NOFOLLOW) == 0 ||
	      errno == EPERM);      /* (chown is root's; the name is not a link) */
	/* fchmod and fchown act on the open file itself, by its name only
	 * while that name is still this file (fresh review of audit 14,
	 * F1: FILE_BENEATH_RIGHTS); both -1 change nothing. */
	int own_fd = open(DIR_ "/b.txt", O_RDONLY);
	CHECK(own_fd >= 0);
	CHECK(fchmod(own_fd, 0604) == 0);
	CHECK(stat(DIR_ "/b.txt", &st) == 0 && (st.st_mode & 0777) == 0604);
	CHECK(fchown(own_fd, (uid_t)-1, (gid_t)-1) == 0);
	errno = 0;
	CHECK(fchown(own_fd, getuid(), getgid()) == 0 || errno == EPERM);
	CHECK(fchmod(own_fd, 0600) == 0);
	close(own_fd);
	errno = 0;
	CHECK(fchmod(own_fd, 0600) == -1 && errno == EBADF);
	/* The hole F1 closes, with no timing: /dev/shm lets an open file's
	 * name go (as Unix does), so the name is removed and a hard link to
	 * another file put there. fchmod and fchown must not reach that file
	 * (ESTALE: the fd's file has no name now); by name they did. */
	int shm_fd = open("/dev/shm/muslfiles-temp", O_RDWR | O_CREAT | O_EXCL, 0600);
	CHECK(shm_fd >= 0);
	int victim_fd = open("/dev/shm/muslfiles-victim", O_RDWR | O_CREAT | O_EXCL, 0600);
	CHECK(victim_fd >= 0);
	close(victim_fd);
	CHECK(unlink("/dev/shm/muslfiles-temp") == 0);
	CHECK(link("/dev/shm/muslfiles-victim", "/dev/shm/muslfiles-temp") == 0);
	errno = 0;
	CHECK(fchmod(shm_fd, 0666) == -1 && errno == ESTALE);
	errno = 0;
	CHECK(fchown(shm_fd, getuid(), getgid()) == -1 && (errno == ESTALE || errno == EPERM));
	CHECK(stat("/dev/shm/muslfiles-victim", &st) == 0 && (st.st_mode & 0777) == 0600);
	close(shm_fd);
	unlink("/dev/shm/muslfiles-temp");
	unlink("/dev/shm/muslfiles-victim");

	/* stdio on top. */
	FILE *f = fopen(DIR_ "/c.txt", "w+");
	CHECK(f != NULL);
	if (f) {
		fprintf(f, "%d %s\n", 42, "lines");
		rewind(f);
		int n = 0;
		char word[16];
		CHECK(fscanf(f, "%d %15s", &n, word) == 2 && n == 42 && strcmp(word, "lines") == 0);
		fclose(f);
	}

	/* The folder: readdir sees the three, *at calls relative to it. */
	DIR *d = opendir(DIR_);
	CHECK(d != NULL);
	int seen = 0;
	if (d) {
		struct dirent *e;
		while ((e = readdir(d)) != NULL)
			if (!strcmp(e->d_name, "b.txt") || !strcmp(e->d_name, "c.txt") ||
			    !strcmp(e->d_name, "link"))
				seen++;
		rewinddir(d);
		CHECK(readdir(d) != NULL);
		int dfd = dirfd(d);
		CHECK(fstatat(dfd, "b.txt", &st, 0) == 0 && st.st_size == 6);
		int at = openat(dfd, "c.txt", O_RDONLY);
		CHECK(at >= 0);
		close(at);
		CHECK(unlinkat(dfd, "c.txt", 0) == 0);
		closedir(d);
	}
	CHECK(seen == 3);

	/* The working folder. */
	char cwd[256];
	CHECK(getcwd(cwd, sizeof cwd) != NULL);
	CHECK(chdir(DIR_) == 0);
	char here[256];
	CHECK(getcwd(here, sizeof here) != NULL && strcmp(here, DIR_) == 0);
	CHECK(access("b.txt", R_OK | W_OK) == 0);
	CHECK(chdir(cwd) == 0);

	struct statvfs vfs;
	CHECK(statvfs(DIR_, &vfs) == 0 && vfs.f_bsize > 0);

	CHECK(unlink(DIR_ "/link") == 0);
	CHECK(unlink(DIR_ "/b.txt") == 0);
	errno = 0;
	CHECK(rmdir("/tmp") == -1);
	CHECK(rmdir(DIR_) == 0);
}

/* ---------------------------------------------- rename over a name -- */

#define L_RENAME_NOREPLACE 1
#define L_RENAME_EXCHANGE  2

static void put_text(const char *path, const char *text)
{
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	CHECK(fd >= 0);
	if (fd >= 0) {
		CHECK(write(fd, text, strlen(text)) == (ssize_t)strlen(text));
		close(fd);
	}
}

/* Does the file at `path` hold exactly `text`? */
static int holds(const char *path, const char *text)
{
	char buf[64] = { 0 };
	int fd = open(path, O_RDONLY);
	if (fd < 0)
		return 0;
	ssize_t n = read(fd, buf, sizeof buf - 1);
	close(fd);
	return n == (ssize_t)strlen(text) && memcmp(buf, text, (size_t)n) == 0;
}

static long renameat2_(int olddir, const char *from, int newdir, const char *to,
                       unsigned flags)
{
	return syscall(SYS_renameat2, olddir, from, newdir, to, flags);
}

/* Linux's rename: a file over a file replaces it (Kovalen's FAT, exFAT and
 * RAM file system refuse the name, so the layer uses file_replace, K321);
 * the usual errors for folders; the same name, nothing; renameat and
 * renameat2 the same, RENAME_NOREPLACE EEXIST. */
static void check_rename_over(const char *dir)
{
	char old[256], new[256], sub[256], other[256];
	snprintf(old, sizeof old, "%s/old.txt", dir);
	snprintf(new, sizeof new, "%s/new.txt", dir);
	snprintf(sub, sizeof sub, "%s/sub", dir);
	snprintf(other, sizeof other, "%s/other.txt", dir);
	mkdir(dir, 0755);
	struct stat st;
	CHECK(stat(dir, &st) == 0 && S_ISDIR(st.st_mode));

	put_text(old, "old");
	put_text(new, "the new one");
	CHECK(rename(new, old) == 0);
	CHECK(holds(old, "the new one"));
	errno = 0;
	CHECK(stat(new, &st) == -1 && errno == ENOENT);
	CHECK(rename(old, old) == 0 && holds(old, "the new one"));

	/* Folders: a file over one EISDIR, one over a file ENOTDIR; both
	 * left as they were. */
	CHECK(mkdir(sub, 0755) == 0);
	errno = 0;
	CHECK(rename(old, sub) == -1 && errno == EISDIR);
	errno = 0;
	CHECK(rename(sub, old) == -1 && errno == ENOTDIR);
	CHECK(holds(old, "the new one"));
	CHECK(stat(sub, &st) == 0 && S_ISDIR(st.st_mode));

	/* renameat, relative to the folder. */
	int dfd = open(dir, O_RDONLY | O_DIRECTORY);
	CHECK(dfd >= 0);
	errno = 0;
	CHECK(renameat(dfd, "no-such-file", dfd, "old.txt") == -1 && errno == ENOENT);
	put_text(new, "by renameat");
	CHECK(renameat(dfd, "new.txt", dfd, "old.txt") == 0);
	CHECK(holds(old, "by renameat"));

	/* renameat2: no flags replaces; RENAME_NOREPLACE keeps both; to a
	 * free name it moves; RENAME_EXCHANGE is not kept. */
	put_text(new, "by renameat2");
	CHECK(renameat2_(dfd, "new.txt", dfd, "old.txt", 0) == 0);
	CHECK(holds(old, "by renameat2"));
	put_text(new, "kept");
	errno = 0;
	CHECK(renameat2_(dfd, "new.txt", dfd, "old.txt", L_RENAME_NOREPLACE) == -1 &&
	      errno == EEXIST);
	CHECK(holds(old, "by renameat2") && holds(new, "kept"));
	CHECK(renameat2_(dfd, "new.txt", dfd, "other.txt", L_RENAME_NOREPLACE) == 0);
	CHECK(holds(other, "kept"));
	errno = 0;
	CHECK(renameat2_(dfd, "other.txt", dfd, "old.txt", L_RENAME_EXCHANGE) == -1 &&
	      errno == EINVAL);
	close(dfd);

	CHECK(unlink(old) == 0);
	CHECK(unlink(other) == 0);
	CHECK(rmdir(sub) == 0);
	CHECK(rmdir(dir) == 0);
}

/* ------------------------------------------------- pipes and polling -- */

static void check_pipes_poll(void)
{
	int p[2];
	CHECK(pipe2(p, O_CLOEXEC) == 0);
	struct pollfd pf[2] = { { p[0], POLLIN, 0 }, { p[1], POLLOUT, 0 } };
	CHECK(poll(pf, 2, 0) == 1 && pf[1].revents == POLLOUT && pf[0].revents == 0);
	CHECK(poll(pf, 1, 30) == 0);    /* nothing to read: a timeout */
	CHECK(write(p[1], "ab", 2) == 2);
	CHECK(poll(pf, 1, 1000) == 1 && (pf[0].revents & POLLIN));
	int avail = 0;
	CHECK(ioctl(p[0], FIONREAD, &avail) == 0 && avail == 2);

	fd_set r;
	FD_ZERO(&r);
	FD_SET(p[0], &r);
	struct timeval tv = { 1, 0 };
	CHECK(select(p[0] + 1, &r, NULL, NULL, &tv) == 1 && FD_ISSET(p[0], &r));
	char c[2];
	CHECK(read(p[0], c, 2) == 2 && c[0] == 'a');

	/* Non-blocking: EAGAIN; the writer gone: end of file and POLLHUP. */
	int dup_end = dup(p[0]);
	CHECK(dup_end >= 0 && !(fcntl(dup_end, F_GETFL) & O_NONBLOCK));
	CHECK(fcntl(p[0], F_SETFL, O_NONBLOCK) == 0);
	errno = 0;
	CHECK(read(p[0], c, 1) == -1 && errno == EAGAIN);
	/* O_NONBLOCK is the open file's: the dup sees it, both ways (K231). */
	CHECK(fcntl(dup_end, F_GETFL) & O_NONBLOCK);
	errno = 0;
	CHECK(read(dup_end, c, 1) == -1 && errno == EAGAIN);
	CHECK(fcntl(dup_end, F_SETFL, 0) == 0 && !(fcntl(p[0], F_GETFL) & O_NONBLOCK));
	CHECK(fcntl(p[0], F_SETFL, O_NONBLOCK) == 0);
	close(dup_end);
	close(p[1]);
	CHECK(poll(pf, 1, 1000) == 1 && (pf[0].revents & POLLHUP));
	CHECK(read(p[0], c, 1) == 0);
	close(p[0]);
}

/* ----------------------------------------------------------- sockets -- */

static int listener;
static unsigned short port;

static void *echo_server(void *arg)
{
	(void)arg;
	struct sockaddr_in peer;
	socklen_t len = sizeof peer;
	int s = accept(listener, (struct sockaddr *)&peer, &len);
	if (s < 0)
		return (void *)1;
	char buf[256];
	ssize_t n;
	while ((n = recv(s, buf, sizeof buf, 0)) > 0)
		send(s, buf, (size_t)n, 0);
	close(s);
	return NULL;
}

static void check_tcp(void)
{
	listener = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
	CHECK(listener >= 0);
	int one = 1;
	CHECK(setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one) == 0);
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = 0,
	                         .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	CHECK(bind(listener, (struct sockaddr *)&a, sizeof a) == 0);
	socklen_t len = sizeof a;
	CHECK(getsockname(listener, (struct sockaddr *)&a, &len) == 0 && a.sin_port != 0);
	port = ntohs(a.sin_port);
	CHECK(listen(listener, 4) == 0);
	int type = 0;
	len = sizeof type;
	CHECK(getsockopt(listener, SOL_SOCKET, SO_TYPE, &type, &len) == 0 && type == SOCK_STREAM);

	pthread_t server;
	CHECK(pthread_create(&server, NULL, echo_server, NULL) == 0);

	int c = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
	CHECK(c >= 0);
	CHECK(setsockopt(c, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one) == 0);
	CHECK(connect(c, (struct sockaddr *)&a, sizeof a) == 0);
	struct sockaddr_in peer;
	len = sizeof peer;
	CHECK(getpeername(c, (struct sockaddr *)&peer, &len) == 0 && peer.sin_port == htons(port));
	const char *msg = "ping over loopback";
	CHECK(send(c, msg, strlen(msg), 0) == (ssize_t)strlen(msg));
	char buf[64] = { 0 };
	CHECK(recv(c, buf, strlen(msg), MSG_WAITALL) == (ssize_t)strlen(msg));
	CHECK(strcmp(buf, msg) == 0);

	/* writev / readv and poll on a socket. */
	struct iovec iov[2] = { { "ab", 2 }, { "cd", 2 } };
	CHECK(writev(c, iov, 2) == 4);
	struct pollfd pf = { c, POLLIN, 0 };
	CHECK(poll(&pf, 1, 2000) == 1 && (pf.revents & POLLIN));
	memset(buf, 0, sizeof buf);
	CHECK(recv(c, buf, 4, MSG_WAITALL) == 4 && strcmp(buf, "abcd") == 0);

	struct timeval tv = { 0, 50000 };
	CHECK(setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv) == 0);
	errno = 0;
	CHECK(recv(c, buf, 1, 0) == -1 && (errno == EAGAIN || errno == ETIMEDOUT));
	errno = 0;
	CHECK(recv(c, buf, 1, MSG_DONTWAIT) == -1 && errno == EAGAIN);

	CHECK(shutdown(c, SHUT_WR) == 0);
	void *result = (void *)1;
	CHECK(pthread_join(server, &result) == 0 && result == NULL);
	CHECK(recv(c, buf, 1, 0) == 0);       /* the server closed: end */
	close(c);
	close(listener);

	errno = 0;
	CHECK(socket(AF_INET6, SOCK_STREAM, 0) == -1 && errno == EAFNOSUPPORT);
}

static void check_udp(void)
{
	int a = socket(AF_INET, SOCK_DGRAM, 0), b = socket(AF_INET, SOCK_DGRAM, 0);
	CHECK(a >= 0 && b >= 0);
	struct sockaddr_in sa = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	CHECK(bind(b, (struct sockaddr *)&sa, sizeof sa) == 0);
	socklen_t len = sizeof sa;
	CHECK(getsockname(b, (struct sockaddr *)&sa, &len) == 0);
	CHECK(sendto(a, "datagram", 8, 0, (struct sockaddr *)&sa, sizeof sa) == 8);
	char buf[32] = { 0 };
	struct sockaddr_in from;
	len = sizeof from;
	CHECK(recvfrom(b, buf, sizeof buf, 0, (struct sockaddr *)&from, &len) == 8);
	CHECK(strcmp(buf, "datagram") == 0 && from.sin_family == AF_INET &&
	      from.sin_addr.s_addr == htonl(INADDR_LOOPBACK));
	/* sendmsg / recvmsg with two pieces. */
	struct iovec out[2] = { { "two ", 4 }, { "parts", 5 } };
	struct msghdr m = { .msg_name = &sa, .msg_namelen = sizeof sa, .msg_iov = out, .msg_iovlen = 2 };
	CHECK(sendmsg(a, &m, 0) == 9);
	char p1[4] = { 0 }, p2[16] = { 0 };
	struct iovec in[2] = { { p1, 4 }, { p2, sizeof p2 } };
	struct msghdr r = { .msg_iov = in, .msg_iovlen = 2 };
	CHECK(recvmsg(b, &r, 0) == 9 && memcmp(p1, "two ", 4) == 0 && strcmp(p2, "parts") == 0);
	CHECK(!(r.msg_flags & MSG_TRUNC));
	/* A datagram longer than the buffer (G7): the rest is gone, and
	 * that is said - recvmsg's MSG_TRUNC, and with MSG_TRUNC as a flag
	 * the datagram's whole length; never passed off as a whole one. */
	CHECK(sendto(a, "0123456789", 10, 0, (struct sockaddr *)&sa, sizeof sa) == 10);
	char small[4] = { 0 };
	struct iovec one = { small, sizeof small };
	struct msghdr t = { .msg_iov = &one, .msg_iovlen = 1 };
	CHECK(recvmsg(b, &t, 0) == 4 && memcmp(small, "0123", 4) == 0 && (t.msg_flags & MSG_TRUNC));
	CHECK(sendto(a, "abcdefgh", 8, 0, (struct sockaddr *)&sa, sizeof sa) == 8);
	CHECK(recvfrom(b, small, sizeof small, MSG_TRUNC, NULL, NULL) == 8);
	CHECK(memcmp(small, "abcd", 4) == 0);
	CHECK(sendto(a, "xy", 2, 0, (struct sockaddr *)&sa, sizeof sa) == 2);
	CHECK(recvfrom(b, small, sizeof small, MSG_TRUNC, NULL, NULL) == 2);   /* not cut */
	close(a);
	close(b);
}

/* ------------------------------------------- processes, environment -- */

/* How many descriptors are open (the layer's table holds 1024). */
static int open_descriptors(void)
{
	int n = 0;
	for (int fd = 0; fd < 1024; fd++)
		n += fcntl(fd, F_GETFD) != -1;
	return n;
}

static void check_spawn(const char *self)
{
	/* The environment from the kernel's spawn (K229 / Phase 2). */
	CHECK(environ != NULL && environ[0] != NULL);
	CHECK(getenv("PATH") != NULL);

	int p[2];
	CHECK(pipe(p) == 0);
	posix_spawn_file_actions_t fa;
	posix_spawn_file_actions_init(&fa);
	posix_spawn_file_actions_adddup2(&fa, p[1], 1);
	posix_spawn_file_actions_addclose(&fa, p[0]);
	char *argv[] = { (char *)self, "child", NULL };
	char *envp[] = { "MUSLFILES_GREETING=from the parent", "PATH=/bin", NULL };
	pid_t pid = -1;
	CHECK(posix_spawn(&pid, self, &fa, NULL, argv, envp) == 0);
	posix_spawn_file_actions_destroy(&fa);
	close(p[1]);
	char buf[256] = { 0 };
	size_t got = 0;
	ssize_t n;
	while (got < sizeof buf - 1 && (n = read(p[0], buf + got, sizeof buf - 1 - got)) > 0)
		got += (size_t)n;
	close(p[0]);
	int status = 0;
	CHECK(waitpid(pid, &status, 0) == pid);
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 7);
	CHECK(strstr(buf, "greeting=from the parent\n") != NULL);
	CHECK(strstr(buf, "parent=yes\n") != NULL);

	/* Audit 14: many addopen actions leak nothing (it kept 16 and
	 * leaked the rest), and posix_spawnp runs the file actions once:
	 * PATH's first folder has no such program, so the O_EXCL redirect
	 * must not run there first (it did: EEXIST at the second folder). */
	int before_open = open_descriptors();
	put_text("/tmp/muslfiles-spawn.txt", "x");
	posix_spawn_file_actions_init(&fa);
	for (int i = 0; i < 24; i++)
		posix_spawn_file_actions_addopen(&fa, 1, "/tmp/muslfiles-spawn.txt", O_RDONLY, 0);
	posix_spawn_file_actions_addopen(&fa, 1, "/dev/null", O_WRONLY, 0);
	CHECK(posix_spawn(&pid, self, &fa, NULL, argv, envp) == 0);
	posix_spawn_file_actions_destroy(&fa);
	CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 7);
	CHECK(open_descriptors() == before_open);
	unlink("/tmp/muslfiles-spawn.txt");
	const char *slash = strrchr(self, '/');
	char *old_path = getenv("PATH") ? strdup(getenv("PATH")) : NULL;
	CHECK(setenv("PATH", "/no-such-folder:/bin", 1) == 0);
	unlink("/tmp/muslfiles-excl.txt");
	posix_spawn_file_actions_init(&fa);
	posix_spawn_file_actions_addopen(&fa, 1, "/tmp/muslfiles-excl.txt", O_WRONLY | O_CREAT | O_EXCL, 0600);
	int sr = posix_spawnp(&pid, slash ? slash + 1 : self, &fa, NULL, argv, envp);
	CHECK(sr == 0);
	posix_spawn_file_actions_destroy(&fa);
	if (sr == 0)
		CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 7);
	else
		fprintf(stderr, "muslfiles: posix_spawnp with O_EXCL: %s\n", strerror(sr));
	unlink("/tmp/muslfiles-excl.txt");
	if (old_path) {
		setenv("PATH", old_path, 1);
		free(old_path);
	}

	/* No such program: posix_spawnp reports it. */
	CHECK(posix_spawnp(&pid, "no-such-program-here", NULL, NULL, argv, envp) == ENOENT);
	errno = 0;
	CHECK(waitpid(-1, &status, WNOHANG) == -1 && errno == ECHILD);
}

/* K242: the shell for ported programs - "/bin/sh" is kosh (the layer,
 * src/kovalen/process.c). system, popen both ways, execle with an
 * environment, posix_spawnp of "sh" and of a command in /bin. */
static int read_all(int fd, char *buf, size_t size)
{
	size_t got = 0;
	ssize_t n;
	while (got < size - 1 && (n = read(fd, buf + got, size - 1 - got)) > 0)
		got += (size_t)n;
	buf[got] = 0;
	return (int)got;
}

/* Run as "muslfiles shellexec": what execle hands over is the shell's
 * exit status and output; this process is only its stand-in. */
static int shell_exec(void)
{
	char *env[] = { "VAR=abc", "PATH=/bin", NULL };
	execle("/bin/sh", "sh", "-c", "echo \"var=$VAR\"; exit 5", (char *)0, env);
	return 99;                  /* execle failed */
}

static void check_shell(const char *self)
{
	int status = system("exit 3");
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 3);
	CHECK(system("echo shell-said-this > " DIR_ "-sh.out") == 0);
	CHECK(holds(DIR_ "-sh.out", "shell-said-this\n"));
	unlink(DIR_ "-sh.out");
	status = system("no-such-program-here");
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 127);
	CHECK(system("echo a && no-such-program-here || exit 6") == (6 << 8));

	char line[64] = { 0 };
	FILE *f = popen("echo hello", "r");
	CHECK(f != NULL);
	if (f) {
		CHECK(fgets(line, sizeof line, f) != NULL && strcmp(line, "hello\n") == 0);
		CHECK(pclose(f) == 0);
	}
	f = popen("cat > " DIR_ "-sh.cat", "w");
	CHECK(f != NULL);
	if (f) {
		CHECK(fputs("piped in\n", f) >= 0);
		CHECK(pclose(f) == 0);
		CHECK(holds(DIR_ "-sh.cat", "piped in\n"));
		unlink(DIR_ "-sh.cat");
	}

	/* execle("/bin/sh") with an environment of its own, in a child. */
	int p[2];
	CHECK(pipe(p) == 0);
	posix_spawn_file_actions_t fa;
	posix_spawn_file_actions_init(&fa);
	posix_spawn_file_actions_adddup2(&fa, p[1], 1);
	posix_spawn_file_actions_addclose(&fa, p[0]);
	char *argv[] = { (char *)self, "shellexec", NULL };
	char *envp[] = { "PATH=/bin", NULL };
	pid_t pid = -1;
	CHECK(posix_spawn(&pid, self, &fa, NULL, argv, envp) == 0);
	close(p[1]);
	char buf[128];
	read_all(p[0], buf, sizeof buf);
	close(p[0]);
	CHECK(waitpid(pid, &status, 0) == pid);
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 5);
	CHECK(strcmp(buf, "var=abc\n") == 0);

	/* posix_spawnp: "echo" from /bin (libc-test functional/spawn), and
	 * "sh" along PATH. */
	CHECK(pipe(p) == 0);
	posix_spawn_file_actions_t fb;
	posix_spawn_file_actions_init(&fb);
	posix_spawn_file_actions_addclose(&fb, p[0]);
	posix_spawn_file_actions_adddup2(&fb, p[1], 1);
	posix_spawn_file_actions_addclose(&fb, p[1]);
	char *echo[] = { "echo", "hello", NULL };
	CHECK(posix_spawnp(&pid, "echo", &fb, NULL, echo, envp) == 0);
	close(p[1]);
	CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
	read_all(p[0], buf, sizeof buf);
	close(p[0]);
	CHECK(strcmp(buf, "hello\n") == 0);
	posix_spawn_file_actions_destroy(&fb);
	char *sh[] = { "sh", "-c", "exit 4", NULL };
	CHECK(posix_spawnp(&pid, "sh", NULL, NULL, sh, envp) == 0);
	CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 4);
	/* A descriptor the actions closed is closed for a later adddup2 too
	 * (fresh review of audit 14, N2): EBADF, as in the child on Linux -
	 * not our own open descriptor of that number. */
	CHECK(pipe(p) == 0);
	posix_spawn_file_actions_t fc;
	posix_spawn_file_actions_init(&fc);
	posix_spawn_file_actions_addclose(&fc, p[1]);
	posix_spawn_file_actions_adddup2(&fc, p[1], 1);
	CHECK(posix_spawnp(&pid, "sh", &fc, NULL, sh, envp) == EBADF);
	posix_spawn_file_actions_destroy(&fc);
	/* Opened again by the actions after the close: found again. */
	posix_spawn_file_actions_init(&fc);
	posix_spawn_file_actions_addclose(&fc, p[1]);
	posix_spawn_file_actions_addopen(&fc, p[1], "/dev/null", O_WRONLY, 0);
	posix_spawn_file_actions_adddup2(&fc, p[1], 1);
	CHECK(posix_spawnp(&pid, "sh", &fc, NULL, sh, envp) == 0);
	CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 4);
	posix_spawn_file_actions_destroy(&fc);
	close(p[0]);
	close(p[1]);
	posix_spawn_file_actions_destroy(&fa);
}

static int child(void)
{
	const char *g = getenv("MUSLFILES_GREETING");
	printf("greeting=%s\n", g ? g : "(none)");
	printf("parent=%s\n", getppid() > 1 ? "yes" : "no");
	fflush(stdout);
	return 7;
}

/* Names in /tmp (not below it). */
static int tmp_names(void)
{
	DIR *d = opendir("/tmp");
	int n = 0;
	if (!d)
		return -1;
	struct dirent *e;
	while ((e = readdir(d)) != NULL)
		if (strcmp(e->d_name, ".") != 0 && strcmp(e->d_name, "..") != 0)
			n++;
	closedir(d);
	return n;
}

/* tmpfile(): a working file that has no name and goes with its last
 * close (overlay/src/stdio/tmpfile.c; K654: musl's own left each one in
 * /tmp for good, Kovalen refusing to delete an open file). */
static void check_tmpfile(void)
{
	int before = tmp_names();
	FILE *f = tmpfile();
	CHECK(f != NULL);
	if (!f)
		return;
	CHECK(tmp_names() == before);
	CHECK(fputs("temporary\n", f) >= 0 && fflush(f) == 0);
	rewind(f);
	char line[32];
	CHECK(fgets(line, sizeof line, f) != NULL && strcmp(line, "temporary\n") == 0);
	struct stat st;
	CHECK(fstat(fileno(f), &st) == 0 && S_ISREG(st.st_mode) && st.st_size == 10);
	CHECK(fclose(f) == 0);
	CHECK(tmp_names() == before);
}

static void check_misc(void)
{
	struct rlimit rl;
	CHECK(getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur >= 256);
	/* Audit 14 (r4 M4): no success that limits nothing. A limit Kovalen
	 * doesn't keep per process reads infinity and is refused (EINVAL;
	 * it was accepted and ignored); setting it to what it is works. Core
	 * files and realtime priorities: 0, the truth. NOFILE is kept. */
	struct rlimit as;
	CHECK(getrlimit(RLIMIT_AS, &as) == 0 && as.rlim_cur == RLIM_INFINITY &&
	      as.rlim_max == RLIM_INFINITY);
	struct rlimit cap = { 1 << 30, RLIM_INFINITY };
	errno = 0;
	CHECK(setrlimit(RLIMIT_AS, &cap) == -1 && errno == EINVAL);
	CHECK(setrlimit(RLIMIT_AS, &as) == 0);
	struct rlimit none = { 0, 0 };
	errno = 0;
	CHECK(setrlimit(RLIMIT_NPROC, &none) == -1 && errno == EINVAL);
	struct rlimit core;
	CHECK(getrlimit(RLIMIT_CORE, &core) == 0 && core.rlim_cur == 0 && core.rlim_max == 0);
	CHECK(setrlimit(RLIMIT_CORE, &core) == 0);
	struct rlimit more = { 1 << 20, 1 << 20 };
	errno = 0;
	CHECK(setrlimit(RLIMIT_CORE, &more) == -1 && errno == EPERM);
	struct rlimit fewer = { 200, rl.rlim_max };
	CHECK(setrlimit(RLIMIT_NOFILE, &fewer) == 0);
	struct rlimit back;
	CHECK(getrlimit(RLIMIT_NOFILE, &back) == 0 && back.rlim_cur == 200);
	CHECK(setrlimit(RLIMIT_NOFILE, &rl) == 0);
	/* sched_setaffinity: Kovalen pins no thread, so a mask that leaves a
	 * CPU out is refused (EINVAL; it was accepted), every CPU is fine. */
	cpu_set_t set;
	CHECK(sched_getaffinity(0, sizeof set, &set) == 0);
	CHECK(CPU_COUNT(&set) == sysconf(_SC_NPROCESSORS_ONLN));
	CHECK(sched_setaffinity(0, sizeof set, &set) == 0);
	if (CPU_COUNT(&set) > 1) {
		cpu_set_t one;
		CPU_ZERO(&one);
		CPU_SET(0, &one);
		errno = 0;
		CHECK(sched_setaffinity(0, sizeof one, &one) == -1 && errno == EINVAL);
	}
	struct sysinfo si;
	CHECK(sysinfo(&si) == 0 && si.totalram > 0 && si.procs > 0);
	CHECK(sysconf(_SC_NPROCESSORS_ONLN) >= 1);
	struct rusage ru;
	CHECK(getrusage(RUSAGE_SELF, &ru) == 0);
	CHECK(getppid() >= 0);     /* 0: started by the kernel (a test) */
	if (isatty(1)) {
		/* On the console: its real size and its (line) modes. */
		struct winsize ws;
		CHECK(ioctl(1, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0 && ws.ws_row > 0);
		struct termios t;
		CHECK(tcgetattr(1, &t) == 0 && (t.c_lflag & ICANON) && (t.c_lflag & ECHO));
		CHECK(tcsetattr(1, TCSANOW, &t) == 0);
	}
}

int main(int argc, char **argv)
{
	if (argc > 1 && strcmp(argv[1], "child") == 0)
		return child();
	if (argc > 1 && strcmp(argv[1], "shellexec") == 0)
		return shell_exec();
	if (argc > 2 && strcmp(argv[1], "rename") == 0) {
		check_rename_over(argv[2]);
		if (failures == 0)
			printf("muslfiles: all checks passed\n");
		return failures == 0 ? 0 : 1;
	}
	check_files();
	check_rename_over(DIR_ "-rename");
	check_pipes_poll();
	check_tcp();
	check_udp();
	check_spawn(argv[0]);
	check_shell(argv[0]);
	check_tmpfile();
	check_misc();
	if (failures == 0)
		printf("muslfiles: all checks passed\n");
	return failures == 0 ? 0 : 1;
}

/*
 * tmpfile.c - Kovalen's tmpfile(): a file with no name, gone when closed.
 *
 * musl's own makes /tmp/tmpfile_XXXXXX and unlinks it at once, leaving
 * the open file nameless - POSIX's way. Kovalen refused that in /tmp
 * until K760, so every tmpfile() stayed there, in RAM, for good: the
 * kernel tests' libc-test left 18 of them (K654). Here the file is made
 * without a name in the first place, as memfd_create does (FILE_UNNAMED
 * in /dev/shm, a ramfs: what a temporary file is anyway); its last close
 * frees it.
 * Without /dev/shm tmpfile fails (ENOSYS) rather than leave a file
 * behind.
 */
#include <stdio.h>
#include <errno.h>
#include "stdio_impl.h"
#include "syscall.h"

FILE *tmpfile(void)
{
	long fd = __syscall(SYS_memfd_create, "tmpfile", 0);
	if (fd < 0) {
		errno = (int)-fd;
		return 0;
	}
	FILE *f = __fdopen((int)fd, "w+");
	if (!f)
		__syscall(SYS_close, fd);
	return f;
}

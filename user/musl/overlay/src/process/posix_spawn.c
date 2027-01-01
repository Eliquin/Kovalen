/*
 * posix_spawn.c - Kovalen's replacement of musl's
 * src/process/posix_spawn.c, which made a CLONE_VM|CLONE_VFORK child run
 * the file actions and then execve. Kovalen has neither: it starts a
 * program with PROCESS_SPAWN (abi/process.h), giving it its working
 * folder, its environment and its standard handles 0-2.
 *
 * So the file actions are worked out here, in the parent, as what they
 * leave in the child's descriptors 0-2 and its working folder
 * (src/kovalen/process.c, __kv_posix_spawn):
 *   addopen    the file is opened here (relative to the child's folder
 *              so far) and handed over; closed here afterwards
 *   adddup2    the child's descriptor names what the source names
 *   addclose   descriptors 0-2: the child gets the console there (it
 *              can't be started without them; debt K240)
 *   (an addopen or adddup2 to descriptor 3 and up is remembered, so a
 *   later adddup2 from that number finds it - audit 14)
 *   addchdir, addfchdir   the child's working folder
 * Descriptors 3 and up are never passed on (Kovalen gives a program only
 * its standard handles), which is what close-on-exec would do to most of
 * them anyway. Attributes: POSIX_SPAWN_SETPGROUP with group 0 starts a
 * new group. The signals (K1242, PROCESS_SPAWN_SIGNALS): the child's
 * mask is the caller's, or POSIX_SPAWN_SETSIGMASK's; the signals the
 * caller ignores stay ignored in the child (POSIX keeps them across
 * exec) except those POSIX_SPAWN_SETSIGDEF puts back to the default;
 * every other signal starts at its default. The kernel sets both before
 * the child's first instruction.
 */
#define _GNU_SOURCE
#include <spawn.h>
#include <errno.h>
#include <fcntl.h>
#include "syscall.h"
#include "fdop.h"

hidden long __kv_posix_spawn(const char *path, const struct fdop *first, int flags, int pgrp,
                             const unsigned long *sigdef, const unsigned long *sigmask,
                             char *const argv[], char *const envp[]);

int posix_spawn(pid_t *restrict res, const char *restrict path,
	const posix_spawn_file_actions_t *fa,
	const posix_spawnattr_t *restrict attr,
	char *const argv[restrict], char *const envp[restrict])
{
	/* The actions are kept newest first; they are done oldest first. */
	const struct fdop *op = fa ? fa->__actions : 0;
	while (op && op->next)
		op = op->next;
	int flags = attr ? attr->__flags : 0;
	int pgrp = attr ? attr->__pgrp : 0;
	static const unsigned long none[1];
	const unsigned long *sigdef = attr ? (const unsigned long *)&attr->__def : none;
	const unsigned long *sigmask = attr ? (const unsigned long *)&attr->__mask : none;
	long pid = __kv_posix_spawn(path, op, flags, pgrp, sigdef, sigmask, argv, envp);
	if (pid < 0)
		return (int)-pid;
	if (res)
		*res = (pid_t)pid;
	return 0;
}

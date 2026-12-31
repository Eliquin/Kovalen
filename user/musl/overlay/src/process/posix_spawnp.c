/*
 * posix_spawnp.c - Kovalen's replacement of musl's
 * src/process/posix_spawnp.c. musl's ran execvp in the vfork'd child; in
 * Kovalen the search along PATH is done here, before the spawn
 * (posix_spawn.c): each folder of PATH in turn, as execvp does, then the
 * bare name, which Kovalen's spawn looks up among the system's programs
 * (/bin). Only a folder that has the name (or /bin/sh, which the layer
 * turns into kosh) is tried (audit 14): the file
 * actions run in the parent at each try, so trying every folder ran an
 * O_EXCL redirect twice (EEXIST) or truncated an output again.
 */
#define _GNU_SOURCE
#include <spawn.h>
#include <string.h>
#include <stdlib.h>
#include <errno.h>
#include <limits.h>
#include <unistd.h>

int posix_spawnp(pid_t *restrict res, const char *restrict file,
	const posix_spawn_file_actions_t *fa,
	const posix_spawnattr_t *restrict attr,
	char *const argv[restrict], char *const envp[restrict])
{
	if (!*file)
		return ENOENT;
	if (strchr(file, '/'))
		return posix_spawn(res, file, fa, attr, argv, envp);
	const char *path = getenv("PATH");
	if (!path)
		path = "/usr/local/bin:/bin:/usr/bin";
	size_t k = strnlen(file, NAME_MAX + 1);
	if (k > NAME_MAX)
		return ENAMETOOLONG;
	int seen_eacces = 0;
	char b[PATH_MAX];
	for (const char *p = path, *z; ; p = z + 1) {
		z = strchrnul(p, ':');
		size_t l = (size_t)(z - p);
		if (l + 1 + k + 1 <= sizeof b) {
			memcpy(b, p, l);
			b[l] = '/';
			memcpy(b + l + (l > 0), file, k + 1);
			/* (/bin/sh is no file: the layer starts kosh for it,
			 * kovalen/process.c shell_path.) */
			if (access(b, F_OK) == 0 || strcmp(b, "/bin/sh") == 0) {
				int r = posix_spawn(res, b, fa, attr, argv, envp);
				if (r != EACCES)
					return r;
				seen_eacces = 1;
			} else if (errno == EACCES) {
				seen_eacces = 1;
			}
		}
		if (!*z)
			break;
	}
	int r = posix_spawn(res, file, fa, attr, argv, envp);
	if (r == ENOENT && seen_eacces)
		return EACCES;
	return r;
}

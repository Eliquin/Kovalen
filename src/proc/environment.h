/*
 * environment.h - a program's environment ("PATH=/bin", "HOME=/home/ana"):
 * the strings a new program finds after its arguments on its start stack
 * (abi/program.h; musl's `environ`, getenv). user/lib's programs may
 * ignore them.
 *
 * WHERE IT COMES FROM (process_spawn_env)
 *   1. Given at spawn: PROCESS_SPAWN with PROCESS_SPAWN_ENVIRONMENT
 *      (abi/process.h) - what musl's posix_spawn and execve pass.
 *   2. Otherwise the parent's own, as it was given to the parent at its
 *      start (a program's later setenv is its own business, as on Unix:
 *      only what it passes on explicitly reaches a child) - if the child
 *      runs as the parent's account.
 *   3. Otherwise (started by the kernel, or as another account) the
 *      default one for the account it runs as: PATH=/bin, HOME=/home/NAME,
 *      USER and LOGNAME = NAME, LANG=C.UTF-8.
 *
 * A block is the strings one after another, each '\0'-terminated; each
 * holds a '=' that is not its first character. At most SPAWN_MAX_ENV
 * strings and SPAWN_MAX_ENV_BYTES bytes in all (abi/syscall.h). Set at
 * spawn, never changed, freed with the process.
 */
#ifndef PROC_ENVIRONMENT_H
#define PROC_ENVIRONMENT_H

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

struct cred;

struct spawn_env {
    char   *block;          /* kmalloc'd; NULL with count 0: empty */
    size_t  size;           /* bytes, the last '\0' included        */
    size_t  count;          /* strings                              */
};

/* Is `block` (`size` bytes) a well-formed environment of `count` strings? */
bool env_valid(const char *block, size_t size, size_t count);

/* Copy `count` strings from the user pointer array `envp` into out.
 * 0, -E2BIG (too many or too long), -EINVAL (a string with no '=' or
 * starting with it), -EFAULT, -ENOMEM. */
int env_copy_from_user(uint64_t envp, uint64_t count, struct spawn_env *out);

/* A copy of `from` (which may be empty). 0 or -ENOMEM. */
int env_copy(const struct spawn_env *from, struct spawn_env *out);

/* The default environment for `cred` (rule 3 above). 0 or -ENOMEM. */
int env_default(const struct cred *cred, struct spawn_env *out);

/* Free what one of the above made (out may be all zeros). */
void env_free(struct spawn_env *env);

/* The value of `name` in env, or NULL (for the kernel's tests). */
const char *env_get(const struct spawn_env *env, const char *name);

#endif

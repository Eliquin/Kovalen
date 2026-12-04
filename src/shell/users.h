/* users.h - shell commands about accounts and permissions. See users.c. */
#ifndef SHELL_USERS_H
#define SHELL_USERS_H

#include <stdbool.h>

void cmd_whoami(const char *args);
void cmd_id(const char *args);
void cmd_su(const char *args);
void cmd_exit(const char *args);
void cmd_sudo(const char *args);
void cmd_logout(const char *args);
void cmd_passwd(const char *args);
void cmd_users(const char *args);
void cmd_chmod(const char *args);
void cmd_chown(const char *args);

/* Is the shell acting as root now (for the prompt and root-only commands)? */
bool shell_is_root(void);

/*
 * The parsing behind chmod and chown, separate so the kernel tests can
 * check it without a console.
 *
 * chmod_parse: `spec` is octal ("755", "1777") or symbolic, as on Unix -
 * comma-separated clauses [ugoa]*[+-=][rwxt]*, e.g. "u+x", "go-w",
 * "a=r,u+w", "+t". Symbolic clauses change `current` (the file's mode
 * now); octal replaces it. 0 and the new mode in *out, or -EINVAL.
 *
 * chown_parse: "user", "user:group", ":group" or "user:" (the user's own
 * group); names or numbers. A part not given keeps `uid`/`gid` as passed
 * in. 0, or -EINVAL for an unknown name or a malformed spec.
 */
int chmod_parse(const char *spec, unsigned current, unsigned *out);
int chown_parse(const char *spec, unsigned *uid, unsigned *gid);

#endif

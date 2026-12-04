/*
 * users.c - shell commands about accounts and permissions.
 *
 *   whoami                       who the shell acts as now
 *   id [name]                    the numbers: uid, gid, and the names
 *   su [name]                    act as another account (root if none)
 *   exit                         go back to the account before `su`
 *   sudo COMMAND                 run one command as root
 *   chmod MODE PATH...           change permissions: 755, u+x, go-w, +t
 *   chown USER[:GROUP] PATH...   change the owner (root only)
 *
 * HOW THE SHELL'S ACCOUNT WORKS
 * The console shell is a kernel thread acting for the person at the
 * computer: it starts as `user` (session.c) and every file operation it
 * does is checked as the credentials of its thread (proc/cred.h). `su`
 * and `sudo` simply change those credentials - which is why only a KERNEL
 * thread may do it (a program's credentials are fixed when it starts).
 *
 * Programs started from the shell (`run`) get the shell's credentials at
 * that moment: `sudo run hello` runs hello as root, and it stays root
 * even after sudo returns.
 *
 * NO PASSWORD - ON PURPOSE
 * LearnOS has one person at one computer and no login screen, so there is
 * nobody to keep out at the keyboard: `su` asks nothing, like an
 * administrator's elevation prompt on Windows. What the accounts DO
 * protect against is the far more common danger - a program (or a typo)
 * running as `user` damaging what the system needs. The protection a
 * password adds only matters once several people share a machine; the
 * account table in cred.c is where that would start.
 */
#include "shell/users.h"
#include "shell/common.h"
#include "shell/shell.h"
#include "proc/cred.h"
#include "fs/vfs.h"
#include "lib/kprintf.h"
#include "lib/string.h"
#include "lib/errno.h"

#define MAX_WORDS   16
#define SU_DEPTH    SHELL_SU_DEPTH

/* The credentials before each `su` are in the shell's session (common.h):
 * each terminal window has its own. */

bool shell_is_root(void)
{
    struct cred me = cred_current();
    return cred_is_root(&me);
}

/* "123" -> 123; false if it isn't a whole number below 2^31. */
static bool parse_number(const char *text, unsigned *out)
{
    if (*text == '\0')
        return false;
    unsigned long value = 0;
    for (const char *p = text; *p; p++) {
        if (*p < '0' || *p > '9')
            return false;
        value = value * 10 + (unsigned)(*p - '0');
        if (value > 0x7fffffffUL)
            return false;
    }
    *out = (unsigned)value;
    return true;
}

/* A user given by name or number. */
static bool find_user(const char *text, struct account_entry *out)
{
    unsigned number;
    if (parse_number(text, &number))
        return account_by_uid(number, out);
    return account_by_name(text, out);
}

/* A group given by name or number. The group table is the accounts'
 * groups (every account has its own primary group). */
static bool find_group(const char *text, unsigned *gid)
{
    unsigned number;
    if (parse_number(text, &number)) {
        if (!account_group_exists(number))
            return false;
        *gid = number;
        return true;
    }
    struct account_entry a;
    for (size_t i = 0; account_at(i, &a); i++)
        if (strcmp(a.group, text) == 0) {
            *gid = a.gid;
            return true;
        }
    return false;
}

static int words_of(const char *args, char *line, const char **words, const char *command)
{
    strlcpy(line, args, SHELL_LINE_MAX);
    int count = shell_split(line, words, MAX_WORDS);
    if (count < 0)
        kprintf("%s: too many arguments, or a missing \"\n", command);
    return count;
}

/* -------------------------------------------------------------- whoami -- */

void cmd_whoami(const char *args)
{
    (void)args;
    struct cred me = cred_current();
    char number[16];
    kprintf("%s\n", account_user_name(me.uid, number, sizeof number));
}

/* ------------------------------------------------------------------ id -- */

void cmd_id(const char *args)
{
    struct account_entry a;
    struct cred c = cred_current();
    if (*args != '\0') {
        if (!find_user(args, &a)) {
            kprintf("id: no account '%s'\n", args);
            return;
        }
        c.uid = a.uid;
        c.gid = a.gid;
    }
    char user[16], group[16];
    kprintf("uid=%u(%s) gid=%u(%s)\n", c.uid, account_user_name(c.uid, user, sizeof user),
            c.gid, account_group_name(c.gid, group, sizeof group));
}

/* ------------------------------------------------------------ su, exit -- */

void cmd_su(const char *args)
{
    const char *name = *args != '\0' ? args : "root";
    struct account_entry a;
    if (!find_user(name, &a)) {
        kprintf("su: no account '%s'. 'id root' and 'id user' show the two there are.\n",
                name);
        return;
    }
    struct shell_session *session = shell_session();
    if (session->su_depth == SU_DEPTH) {
        kprintf("su: %d nested su's is the limit; 'exit' leaves one\n", SU_DEPTH);
        return;
    }
    session->su_stack[session->su_depth++] = cred_set_current((struct cred){ a.uid, a.gid });
    kprintf("You are %s now; 'exit' goes back.\n", a.name);
}

void cmd_exit(const char *args)
{
    (void)args;
    struct shell_session *session = shell_session();
    if (session->su_depth == 0) {
        if (session->terminal != NULL) {
            session->ended = true;      /* closes the terminal window */
            return;
        }
        /* The console IS the session: there is nothing to leave to. */
        kprintf("exit: no 'su' to leave. 'shutdown' or 'reboot' end the session.\n");
        return;
    }
    cred_set_current(session->su_stack[--session->su_depth]);
    char number[16];
    struct cred me = cred_current();
    kprintf("You are %s again.\n", account_user_name(me.uid, number, sizeof number));
}

/* ---------------------------------------------------------------- sudo -- */

void cmd_sudo(const char *args)
{
    while (*args == ' ')
        args++;
    if (*args == '\0') {
        kprintf("Usage: sudo <command>, e.g. 'sudo format sata1'\n");
        return;
    }
    /* sudo's whole job is to put the account back afterwards; commands
     * that change the account themselves would fight that. */
    static const char *const refused[] = { "su", "exit", "sudo" };
    for (size_t i = 0; i < sizeof refused / sizeof refused[0]; i++) {
        size_t n = strlen(refused[i]);
        if (strncmp(args, refused[i], n) == 0 && (args[n] == '\0' || args[n] == ' ')) {
            kprintf("sudo: '%s' changes the account itself; type it without sudo\n",
                    refused[i]);
            return;
        }
    }
    char line[SHELL_LINE_MAX];
    strlcpy(line, args, sizeof line);
    struct cred old = cred_set_current(CRED_ROOT);
    shell_execute(line);
    cred_set_current(old);
}

/* --------------------------------------------------------------- chmod -- */

int chmod_parse(const char *spec, unsigned current, unsigned *out)
{
    if (spec == NULL || *spec == '\0')
        return -EINVAL;

    /* Octal: 1 to 4 digits 0-7. */
    if (*spec >= '0' && *spec <= '7') {
        unsigned mode = 0;
        size_t digits = 0;
        for (const char *p = spec; *p; p++, digits++) {
            if (*p < '0' || *p > '7' || digits == 4)
                return -EINVAL;
            mode = mode * 8 + (unsigned)(*p - '0');
        }
        if (mode & ~(unsigned)FILE_MODE_BITS)
            return -EINVAL;            /* setuid/setgid: LearnOS has neither */
        *out = mode;
        return 0;
    }

    /* Symbolic: clauses separated by ','. */
    unsigned mode = current & FILE_MODE_BITS;
    const char *p = spec;
    for (;;) {
        unsigned who = 0;                       /* bits of the classes named */
        for (; *p == 'u' || *p == 'g' || *p == 'o' || *p == 'a'; p++)
            who |= *p == 'u' ? 0700u : *p == 'g' ? 0070u : *p == 'o' ? 0007u : 0777u;
        if (who == 0)
            who = 0777u;                        /* "+x" means "a+x" */
        bool any_op = false;
        while (*p == '+' || *p == '-' || *p == '=') {
            any_op = true;
            char op = *p++;
            unsigned bits = 0;
            for (; *p == 'r' || *p == 'w' || *p == 'x' || *p == 't'; p++) {
                if (*p == 't')
                    bits |= FILE_MODE_STICKY;
                else
                    bits |= who & (*p == 'r' ? 0444u : *p == 'w' ? 0222u : 0111u);
            }
            if (op == '+')
                mode |= bits;
            else if (op == '-')
                mode &= ~bits;
            else    /* '=': exactly these rwx for the classes named; the
                     * sticky bit stays unless 't' sets it (as on Linux) */
                mode = (mode & ~who) | bits;
        }
        if (!any_op)
            return -EINVAL;                     /* "u", "ug" or garbage */
        if (*p == '\0')
            break;
        if (*p++ != ',' || *p == '\0')
            return -EINVAL;
    }
    *out = mode;
    return 0;
}

void cmd_chmod(const char *args)
{
    char line[SHELL_LINE_MAX];
    const char *words[MAX_WORDS];
    int count = words_of(args, line, words, "chmod");
    if (count < 0)
        return;
    if (count < 2) {
        kprintf("Usage: chmod <mode> <path>...   modes: 644, 755, 1777, u+x, go-w, a=r, +t\n"
                "On a FAT disk only w matters: no w bits makes a file read-only.\n");
        return;
    }
    for (int i = 1; i < count; i++) {
        char path[FILE_PATH_MAX];
        struct file_info info;
        int err = shell_path(words[i], path);
        if (err == 0)
            err = vfs_stat(path, &info);
        unsigned mode = 0;
        if (err == 0) {
            err = chmod_parse(words[0], info.mode, &mode);
            if (err < 0) {
                kprintf("chmod: '%s' is not a mode: try 644, 755, u+x or go-w\n", words[0]);
                return;                         /* the same for every path */
            }
        }
        if (err == 0)
            err = vfs_chmod(path, mode);
        if (err == -ENOSYS)
            kprintf("chmod: %s: this file system can't store that mode\n", words[i]);
        else if (err == -EPERM)
            kprintf("chmod: %s: only its owner or root may change it\n", words[i]);
        else if (err < 0)
            kprintf("chmod: %s: %s\n", words[i], error_name(err));
    }
}

/* --------------------------------------------------------------- chown -- */

int chown_parse(const char *spec, unsigned *uid, unsigned *gid)
{
    if (spec == NULL || *spec == '\0')
        return -EINVAL;
    char user[ACCOUNT_NAME_MAX], group[ACCOUNT_NAME_MAX];
    const char *colon = strchr(spec, ':');
    size_t user_length = colon ? (size_t)(colon - spec) : strlen(spec);
    if (user_length >= sizeof user)
        return -EINVAL;
    memcpy(user, spec, user_length);
    user[user_length] = '\0';
    if (colon) {
        if (strlen(colon + 1) >= sizeof group)
            return -EINVAL;
        strlcpy(group, colon + 1, sizeof group);
    } else {
        group[0] = '\0';
    }
    if (user[0] == '\0' && group[0] == '\0')
        return -EINVAL;                         /* ":" alone */

    unsigned new_uid = *uid, new_gid = *gid;
    if (user[0] != '\0') {
        struct account_entry a;
        if (!find_user(user, &a))
            return -EINVAL;
        new_uid = a.uid;
        if (colon && group[0] == '\0')
            new_gid = a.gid;                    /* "user:" - the user's group */
    }
    if (group[0] != '\0' && !find_group(group, &new_gid))
        return -EINVAL;
    *uid = new_uid;
    *gid = new_gid;
    return 0;
}

void cmd_chown(const char *args)
{
    char line[SHELL_LINE_MAX];
    const char *words[MAX_WORDS];
    int count = words_of(args, line, words, "chown");
    if (count < 0)
        return;
    if (count < 2) {
        kprintf("Usage: chown <user>[:<group>] <path>...   e.g. 'chown user:users notes.txt'\n"
                "Only root may (try 'sudo chown ...').\n");
        return;
    }
    for (int i = 1; i < count; i++) {
        char path[FILE_PATH_MAX];
        struct file_info info;
        int err = shell_path(words[i], path);
        if (err == 0)
            err = vfs_stat(path, &info);
        unsigned uid = 0, gid = 0;
        if (err == 0) {
            uid = info.uid;
            gid = info.gid;
            if (chown_parse(words[0], &uid, &gid) < 0) {
                kprintf("chown: '%s': no such user or group ('id root', 'id user')\n",
                        words[0]);
                return;
            }
            err = vfs_chown(path, uid, gid);
        }
        if (err == -ENOSYS)
            kprintf("chown: %s: this file system has no owners (a FAT disk belongs to "
                    "whoever uses the computer)\n", words[i]);
        else if (err == -EPERM)
            kprintf("chown: %s: only root may give a file away (try 'sudo chown')\n",
                    words[i]);
        else if (err < 0)
            kprintf("chown: %s: %s\n", words[i], error_name(err));
    }
}

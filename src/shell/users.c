/*
 * users.c - shell commands about accounts and permissions.
 *
 *   whoami                       who the shell acts as now
 *   id [name]                    the numbers: uid, gid, and the names
 *   su [name]                    act as another account (root if none)
 *   exit                         go back to the account before `su`
 *                                (none: log out)
 *   sudo COMMAND                 run one command as root
 *   logout                       end the session: back to the login
 *   passwd [name]                change a password (root: anyone's)
 *   users                        root: list, create and delete accounts
 *   chmod MODE PATH...           change permissions: 755, u+x, go-w, +t
 *   chown USER[:GROUP] PATH...   change the owner (root only)
 *
 * HOW THE SHELL'S ACCOUNT WORKS
 * The console shell is a kernel thread acting for whoever logged in
 * (session/session.c), and every file operation it does is checked as
 * the credentials of its thread (proc/cred.h). `su` and `sudo` simply
 * change those credentials - which is why only a KERNEL thread may do it
 * (a program's credentials are fixed when it starts).
 *
 * Programs started from the shell (`run`) get the shell's credentials at
 * that moment: `sudo run hello` runs hello as root, and it stays root
 * even after sudo returns.
 *
 * PASSWORDS
 * `su NAME` asks for NAME's password, `sudo` for root's - unless the
 * shell already acts as root (root may become anyone). Passwords are
 * read without showing them and never kept in the history. None is
 * taken on a command line (audit 13: `users create bob secret` echoed it
 * to the serial port and left it in the line buffers); such a line is
 * refused and taken out of the history.
 */
#include "shell/users.h"
#include "shell/common.h"
#include "shell/shell.h"
#include "proc/cred.h"
#include "proc/accounts.h"
#include "session/session.h"
#include "session/homes.h"
#include "lib/sha256.h"
#include "mm/kheap.h"
#include "security/security.h"
#include "fs/vfs.h"
#include "lib/kprintf.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/password_rule.h"         /* PASSWORD_RULE_TEXT (K1435) */

#define MAX_WORDS   16
#define SU_DEPTH    SHELL_SU_DEPTH

/* The credentials before each `su` are in the shell's session (common.h). */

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

/* ---------------------------------------------------------- passwords -- */

/* Ask for `name`'s password and check it. True if right. */
static bool ask_password(const char *prompt, const char *name)
{
    /* After wrong passwords the kernel makes the name wait (S10): say so
     * before asking, rather than take a password it won't look at. */
    uint64_t wait = account_wait_ms(name);
    if (wait > 0) {
        kprintf("Too many wrong passwords. Try again in %lu s.\n", (wait + 999) / 1000);
        return false;
    }
    char secret[ACCOUNT_PASSWORD_MAX + 1];
    kprintf("%s", prompt);
    shell_read_secret(secret, sizeof secret);
    if (secret[0] == '\0') {
        /* Ctrl+C, too long or nothing typed: not a wrong try. */
        kprintf("Cancelled.\n");
        return false;
    }
    int err = account_check_password(name, secret, NULL);
    secure_zero(secret, sizeof secret);
    if (err == -EAGAIN) {               /* another try came first */
        wait = account_wait_ms(name);
        kprintf("Too many wrong passwords. Try again in %lu s.\n",
                wait > 0 ? (wait + 999) / 1000 : 1);
    } else if (err == -EHOSTDOWN || err == -ETIMEDOUT) {
        kprintf("No password can be checked: the account service (accountk) is not "
                "running.\n");
    } else if (err < 0) {
        wait = account_wait_ms(name);
        kprintf("Wrong password.");
        if (wait > 0)
            kprintf(" The next try is possible in %lu s.", (wait + 999) / 1000);
        kprintf("\n");
    }
    return err == 0;
}

/* Ask for a new password twice. True with it in `out` (the caller
 * zeroes it). */
static bool ask_new_password(char *out, size_t size)
{
    char again[ACCOUNT_PASSWORD_MAX + 1];
    kprintf("New password: ");
    shell_read_secret(out, size);
    if (out[0] == '\0') {
        kprintf("No password given; nothing changed.\n");
        return false;
    }
    kprintf("The same again: ");
    shell_read_secret(again, sizeof again);
    bool ok = strcmp(out, again) == 0;
    secure_zero(again, sizeof again);
    if (!ok)
        kprintf("The two don't match; nothing changed.\n");
    return ok;
}

/* The command line just run had a password in it: out of the history. */
static void forget_command_line(void)
{
    line_history_forget_newest(&shell_session()->history);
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
    if (!find_user(name, &a) || a.uid == UID_NOBODY) {
        kprintf("su: no account '%s'\n", name);
        return;
    }
    struct shell_session *session = shell_session();
    if (session->su_depth == SU_DEPTH) {
        kprintf("su: %d nested su's is the limit; 'exit' leaves one\n", SU_DEPTH);
        return;
    }
    /* Root may become anyone; anyone else needs that account's password. */
    if (!shell_is_root()) {
        /* Not while it still has the built-in password (G8): that change
         * is forced at the login, and `su` must not be the way around it
         * - "toor" would give root to anyone who knows Kovalen. */
        if (account_must_change_password(a.name)) {
            kprintf("su: %s still has the built-in password; log in as %s (the login screen "
                    "or the console) and choose a new one first\n", a.name, a.name);
            return;
        }
        char prompt[ACCOUNT_NAME_MAX + 32];
        ksnprintf(prompt, sizeof prompt, "%s's password: ", a.name);
        if (!ask_password(prompt, a.name))
            return;
    }
    struct cred before = cred_current();
    char was[ACCOUNT_NAME_MAX];
    account_user_name(before.uid, was, sizeof was);
    /* In the security log (audit 13), as kosh's su is (PROCESS_SPAWN_AS). */
    security_event(SECURITY_EVENT_ADMIN, before.uid, 0, a.name,
                   "console: su from %.31s to %.31s", was, a.name);
    session->su_stack[session->su_depth++] = cred_set_current((struct cred){ a.uid, a.gid, 0 });
    kprintf("You are %s now; 'exit' goes back.\n", a.name);
}

void cmd_exit(const char *args)
{
    (void)args;
    struct shell_session *session = shell_session();
    if (session->su_depth == 0) {
        session->ended = true;          /* the console logs out */
        return;
    }
    cred_set_current(session->su_stack[--session->su_depth]);
    char number[16];
    struct cred me = cred_current();
    kprintf("You are %s again.\n", account_user_name(me.uid, number, sizeof number));
}

/* ---------------------------------------------------------------- sudo -- */

/* As many words as a console line can hold (one letter and a space
 * each): the log splits every line it can run, never cuts it short. */
#define SUDO_WORDS  (SHELL_LINE_MAX / 2 + 1)

/* `users create NAME PASSWORD...`: a password on the command line, with
 * any number of words after the name (review r3, finding 13). */
static bool users_create_has_password(const char *const *words, int count)
{
    return count >= 3 && strcmp(words[0], "create") == 0;
}

/* Such a line is refused before anything else - before sudo logs it
 * (review r3, finding 1) - and goes out of the history. */
static void refuse_password_line(const char *name)
{
    forget_command_line();
    kprintf("users: the password is not given on the command line; type "
            "'users create %s' and it is asked for (this line is out of the history)\n",
            name);
}

/*
 * The command run as root, in the security log (audit 13): its words,
 * each argument in the log's parts, as PROCESS_SPAWN_AS logs kosh's sudo.
 * A secret argument (`wifi connect NAME PASSWORD`) is logged as "(a
 * secret: not logged)" (security_argument_is_secret, review r3 finding
 * 1); `users create NAME PASSWORD` never gets here (cmd_sudo refuses it
 * first). A line longer than the log's parts ends with a "cut here" mark
 * and the SHA-256 (security_log_command). A line that can't be split (a
 * quote not closed: no command runs it as words) is logged as its length
 * and SHA-256 only, never as text that might hold a secret (finding 10).
 */
static void log_sudo(const char *line)
{
    char *copy = kmalloc(SHELL_LINE_MAX);
    const char **words = kmalloc(SUDO_WORDS * sizeof *words);
    struct cred me = cred_current();
    char who[ACCOUNT_NAME_MAX];
    account_user_name(me.uid, who, sizeof who);
    int count = -1;
    if (copy != NULL && words != NULL) {
        strlcpy(copy, line, SHELL_LINE_MAX);
        count = shell_split(copy, words, SUDO_WORDS);
    }
    if (count <= 0) {
        uint8_t digest[SHA256_SIZE];
        struct sha256 h;
        size_t length = strlen(line);
        sha256_init(&h);
        sha256_update(&h, line, length);
        sha256_final(&h, digest);
        char hex[SHA256_SIZE * 2 + 1];
        for (size_t i = 0; i < SHA256_SIZE; i++)
            ksnprintf(hex + i * 2, 3, "%02x", digest[i]);
        security_event(SECURITY_EVENT_ADMIN, me.uid, 0, who,
                       "console: sudo by %.31s, a line of %lu bytes not split into words "
                       "(%s)", who, (unsigned long)length,
                       copy == NULL || words == NULL ? "out of memory" : "a missing quote");
        security_event(SECURITY_EVENT_ADMIN, me.uid, 0, who, "sudo sha256 %s", hex);
    } else {
        char header[64];
        ksnprintf(header, sizeof header, "console: sudo by %.31s, %d word(s)", who, count);
        security_log_command(SECURITY_EVENT_ADMIN, me.uid, 0, who, header, "sudo", NULL,
                             words[0], count > 1 ? words + 1 : NULL, (size_t)(count - 1));
    }
    if (copy != NULL)
        secure_zero(copy, SHELL_LINE_MAX);
    kfree(copy);
    kfree(words);
}

/* Is `line` `users create NAME PASSWORD...`? 1 (its NAME into `name`),
 * 0, or -ENOMEM (couldn't look). A line that can't be split (a missing
 * quote) isn't run as words by any command, so it is none. */
static int sudo_line_has_password(const char *line, char name[ACCOUNT_NAME_MAX])
{
    char *copy = kmalloc(SHELL_LINE_MAX);
    const char **words = kmalloc(SUDO_WORDS * sizeof *words);
    int found = -ENOMEM;
    if (copy != NULL && words != NULL) {
        strlcpy(copy, line, SHELL_LINE_MAX);
        int count = shell_split(copy, words, SUDO_WORDS);
        found = count >= 1 && strcmp(words[0], "users") == 0 &&
                users_create_has_password(words + 1, count - 1);
        if (found == 1)
            strlcpy(name, words[2], ACCOUNT_NAME_MAX);
        secure_zero(copy, SHELL_LINE_MAX);
    }
    kfree(copy);
    kfree(words);
    return found;
}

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
    char named[ACCOUNT_NAME_MAX];
    int password_line = sudo_line_has_password(args, named);
    if (password_line < 0) {
        kprintf("sudo: out of memory; nothing was run\n");
        return;
    }
    if (password_line > 0) {
        refuse_password_line(named);
        return;
    }
    if (!shell_is_root() && account_must_change_password("root")) {
        /* As su (G8): not with the built-in password. */
        kprintf("sudo: root still has the built-in password; log in as root (the login "
                "screen or the console) and choose a new one first\n");
        return;
    }
    if (!shell_is_root() && !ask_password("root's password: ", "root"))
        return;
    char line[SHELL_LINE_MAX];
    strlcpy(line, args, sizeof line);
    log_sudo(line);
    struct cred old = cred_set_current(CRED_ROOT);
    shell_execute(line);
    cred_set_current(old);
    secure_zero(line, sizeof line);
}

/* -------------------------------------------------------------- logout -- */

void cmd_logout(const char *args)
{
    (void)args;
    struct shell_session *session = shell_session();
    if (!session_user(NULL, 0, NULL)) {
        kprintf("logout: nobody is logged in\n");
        return;
    }
    session_request_logout();
    session->ended = true;
}

/* -------------------------------------------------------------- passwd -- */

void cmd_passwd(const char *args)
{
    char line[SHELL_LINE_MAX];
    const char *words[MAX_WORDS];
    int count = words_of(args, line, words, "passwd");
    if (count < 0)
        return;
    if (count > 1) {
        kprintf("Usage: passwd [name]   (it asks for the new password)\n");
        return;
    }
    struct cred me = cred_current();
    char own[ACCOUNT_NAME_MAX];
    account_user_name(me.uid, own, sizeof own);
    const char *name = count == 1 ? words[0] : own;
    struct account_entry a;
    if (!account_by_name(name, &a) || a.uid == UID_NOBODY) {
        kprintf("passwd: no account '%s'\n", name);
        return;
    }
    if (!cred_is_root(&me)) {
        if (a.uid != me.uid) {
            kprintf("passwd: only root may change someone else's password\n");
            return;
        }
        if (!ask_password("Current password: ", name))
            return;
    }
    char secret[ACCOUNT_PASSWORD_MAX + 1];
    if (ask_new_password(secret, sizeof secret)) {
        int err = account_set_password(name, secret);
        if (err == 0)
            kprintf("The password of %s was changed%s.\n", name,
                    accounts_persistent() ? "" : " (kept in memory only: no system disk)");
        else if (err == -EINVAL)
            kprintf("passwd: refused by %s (at most %d bytes, no control characters, "
                    "not the built-in one)\n", PASSWORD_RULE_TEXT, ACCOUNT_PASSWORD_MAX);
        else
            kprintf("passwd: %s\n", error_name(err));
    }
    secure_zero(secret, sizeof secret);
}

/* --------------------------------------------------------------- users -- */

static void users_list(void)
{
    struct account_entry a;
    char where[FILE_PATH_MAX];
    bool kept = homes_where(where, sizeof where);
    kprintf("  uid   name\n");
    for (size_t i = 0; account_at(i, &a); i++)
        kprintf("  %-5u %s%s\n", a.uid, a.name,
                a.uid == UID_ROOT && account_root_password_is_default()
                    ? "   (built-in password: change it with 'passwd')" : "");
    kprintf("Homes: %s\n", kept ? where : "/home, in memory (no FAT32 disk): forgotten at "
                                           "shutdown");
}

static void users_create(const char *name)
{
    if (!account_name_valid(name)) {
        kprintf("users: '%s' can't be a name: 1-31 of a-z 0-9 _ -, starting with a letter,\n"
                "       and not one of the reserved ones (root, nobody, login, ...)\n", name);
        return;
    }
    struct account_entry existing;
    if (account_by_name(name, &existing)) {
        kprintf("users: '%s' exists already\n", name);
        return;
    }
    char secret[ACCOUNT_PASSWORD_MAX + 1];
    if (!ask_new_password(secret, sizeof secret)) {
        secure_zero(secret, sizeof secret);
        return;
    }
    uint32_t uid;
    int err = account_create(name, secret, &uid);
    secure_zero(secret, sizeof secret);
    if (err == -EINVAL) {
        kprintf("users: refused by %s (at most %d bytes, no control characters, "
                "not the built-in one)\n", PASSWORD_RULE_TEXT, ACCOUNT_PASSWORD_MAX);
        return;
    }
    if (err == -ENOSPC) {
        kprintf("users: %d accounts is the most there can be\n", ACCOUNT_LIST_MAX);
        return;
    }
    if (err < 0) {
        kprintf("users: can't create '%s': %s\n", name, error_name(err));
        return;
    }
    err = homes_create(name, uid);
    kprintf("Account '%s' created (uid %u). Home: /home/%s%s\n", name, uid, name,
            err < 0 ? " - which could not be made now; it will be at the first login" : "");
    if (!accounts_persistent())
        kprintf("No system disk: the account is kept in memory only, until shutdown.\n");
}

static void users_delete(const char *name, bool delete_home)
{
    struct account_entry a;
    if (strcmp(name, "root") == 0) {
        kprintf("users: root can't be deleted\n");
        return;
    }
    if (!account_by_name(name, &a)) {
        kprintf("users: no account '%s'\n", name);
        return;
    }
    char current[ACCOUNT_NAME_MAX];
    if (session_user(current, sizeof current, NULL) && strcmp(current, name) == 0) {
        kprintf("users: '%s' is logged in now\n", name);
        return;
    }
    /* The check again, the delete and the home, under the login gate
     * (K496): the check above is only for the plain message. */
    char kept[FILE_PATH_MAX];
    int home_err = 0;
    int err = session_delete_account(name, delete_home, kept, sizeof kept, &home_err);
    if (err < 0) {
        kprintf("users: can't delete '%s': %s\n", name, error_name(err));
        return;
    }
    err = home_err;
    if (err < 0)
        kprintf("Account '%s' deleted; its home could not be %s: %s\n", name,
                delete_home ? "deleted" : "kept", error_name(err));
    else if (delete_home)
        kprintf("Account '%s' and its home deleted.\n", name);
    else if (kept[0] != '\0')
        kprintf("Account '%s' deleted. Its files are root's now, in %s\n", name, kept);
    else
        kprintf("Account '%s' deleted.\n", name);
}

void cmd_users(const char *args)
{
    char line[SHELL_LINE_MAX];
    const char *words[MAX_WORDS];
    int count = words_of(args, line, words, "users");
    if (count < 0)
        return;
    if (count == 0 || (count == 1 && strcmp(words[0], "list") == 0)) {
        accounts_reload();
        users_list();
        return;
    }
    if (users_create_has_password(words, count)) {
        /* Audit 13: a password on the command line went to the serial
         * port (the echo), stayed in the line buffers and was easy to
         * see over a shoulder. It is asked for, as /bin/users does; any
         * number of words after the name (review r3, finding 13). */
        char name[ACCOUNT_NAME_MAX];
        strlcpy(name, words[1], sizeof name);
        secure_zero(line, sizeof line);
        refuse_password_line(name);
        return;
    }
    if (strcmp(words[0], "create") == 0 && count == 2) {
        accounts_reload();
        users_create(words[1]);
        return;
    }
    if (strcmp(words[0], "delete") == 0 && (count == 2 || count == 3) &&
        (count == 2 || strcmp(words[2], "--delete-home") == 0)) {
        accounts_reload();
        users_delete(words[1], count == 3);
        return;
    }
    kprintf("Usage: users [list]                     the accounts\n"
            "       users create NAME                a new account and its home, /home/NAME\n"
            "                                        (its password is asked for)\n"
            "       users delete NAME [--delete-home]  without --delete-home, root keeps\n"
            "                                        the files, as /home/NAME.old\n");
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
            return -EINVAL;            /* setuid/setgid: Kovalen has neither */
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
        if (err < 0) {
            kprintf("chmod: %s: %s\n", words[i], error_name(err));
            continue;
        }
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
        if (err == -ENOSYS) {
            kprintf("chmod: %s: this file system can't store that mode\n", path);
        } else if (err == -EPERM) {
            char owner[16];
            kprintf("chmod: %s is %s's: only its owner or root may change it%s\n", path,
                    account_user_name(info.uid, owner, sizeof owner),
                    shell_is_root() ? "" : " (try 'sudo chmod ...')");
        } else if (err < 0) {
            shell_fail("chmod", "change the permissions of", path, err);
        } else {
            /* What it has now: a FAT disk keeps only "may be written". */
            char text[11], asked[11];
            struct file_info now;
            if (vfs_stat(path, &now) < 0) {
                now = info;
                now.mode = mode;
            }
            mode_string(now.type, now.mode, text);
            mode_string(now.type, mode, asked);
            kprintf("Changed the permissions of %s to %s%s\n", path, text + 1,
                    strcmp(text, asked) == 0 ? ""
                        : " (this disk keeps only whether it may be written)");
        }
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
        kprintf("Usage: chown <user>[:<group>] <path>...   e.g. 'chown alice:alice notes.txt'\n"
                "Only root may (try 'sudo chown ...').\n");
        return;
    }
    for (int i = 1; i < count; i++) {
        char path[FILE_PATH_MAX];
        struct file_info info;
        int err = shell_path(words[i], path);
        if (err < 0) {
            kprintf("chown: %s: %s\n", words[i], error_name(err));
            continue;
        }
        err = vfs_stat(path, &info);
        unsigned uid = 0, gid = 0;
        if (err == 0) {
            uid = info.uid;
            gid = info.gid;
            if (chown_parse(words[0], &uid, &gid) < 0) {
                kprintf("chown: '%s': no such user or group ('users' lists them)\n",
                        words[0]);
                return;
            }
            err = vfs_chown(path, uid, gid);
        }
        if (err == -ENOSYS) {
            kprintf("chown: %s: this file system has no owners to change (on a FAT disk "
                    "the place decides: a home is its account's)\n", path);
        } else if (err == -EPERM) {
            kprintf("chown: %s: only root may give a file away (try 'sudo chown')\n", path);
        } else if (err < 0) {
            shell_fail("chown", "change the owner of", path, err);
        } else {
            char user[16], group[16];
            kprintf("%s belongs to %s:%s now\n", path, account_user_name(uid, user, sizeof user),
                    account_group_name(gid, group, sizeof group));
        }
    }
}

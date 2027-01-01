/*
 * accounts.c - the accounts themselves: the file, the passwords, the
 * rules, and every request the kernel sends (moved out of the kernel's
 * src/proc/accounts.c in Foundation 2 item 3, same file, same rules).
 *
 * THE FILE  (Kovalen/System/accounts on the system disk)
 *     # comment
 *     name:uid:gid:iterations:salt:PBKDF2-HMAC-SHA256
 *     # next-uid 1003                 the uid the next account gets (K499;
 *                                     older files lack it)
 *     root:0:0:default::             root still has the built-in password
 *     # end of the accounts           the last line (K426; older files
 *                                     lack it)
 * Read strictly: anything wrong at all - a bad line, a name or number
 * twice, no root - rejects the whole file: half a list of accounts is
 * worse than none. A rejected file FAILS CLOSED (G8, accounts_reload):
 * kept aside, never written over, root locked until a recovery. Written
 * whole, only through the kernel (the security service writes it:
 * NAME.new, synced, then in NAME's place in one step), and a change that
 * can't be saved doesn't happen.
 *
 * UIDS ARE NEVER GIVEN TWICE (K499). A new account gets the next uid,
 * which only grows: deleting the newest account and making one of the
 * same name gives it another uid. So the kernel's login commit, which
 * checks that the name still has the uid its password check gave, can't
 * let a password checked for the old account in as the new one; nor does
 * a new person get files a deleted one left. The next uid is kept in the
 * file as the comment line `# next-uid N` (older builds skip it as a
 * comment); a file without it (older ones) starts from the highest uid
 * + 1, as before. Read strictly like the rest: a malformed next-uid line,
 * or two, refuses the file. When it reaches the end of the people's
 * numbers, no account can be made any more (-ENOSPC).
 *
 * THE DIRECTORY
 * After every load and change the kernel gets the list of names and
 * numbers (no hashes): the people from the file and the service accounts
 * below. It is what `ls`, `id`, private homes and the login screen see.
 *
 * SERVICE ACCOUNTS (debts K141, K142; abi/accountservice.h)
 * Built in, not in the file, never able to log in (no password, no home):
 * services that need nothing of root's run as one. Their names are
 * reserved for people.
 */
#include "accountk.h"
#include "lib/sha256.h"
#include "lib/password_rule.h"      /* K1435: the rule for new passwords */

#define MIN_ITERATIONS  1
#define MAX_ITERATIONS  10000000u

static const struct {
    const char *name;
    uint32_t    uid;
} service_accounts[] = ACCOUNT_SVC_SERVICE_ACCOUNTS;   /* netk, accountk, securityk */
#define SERVICE_ACCOUNTS (sizeof service_accounts / sizeof service_accounts[0])

static const char *const reserved_names[] = {
    "root", "nobody", "login", "admin", "administrator", "system", "home", "user",
    "users", "guest", "settings",
};

static struct accountk_account table[ACCOUNT_LIST_MAX];
static uint32_t next_uid = ACCOUNT_SVC_PEOPLE_FIRST;   /* K499: only grows */
static bool     persistent;             /* a system disk keeps them       */
/* FAIL CLOSED (G8): STORE_WHOLE, or why root is locked and nobody can log
 * in (the file damaged, or unreadable). See accounts_reload. */
enum store_state { STORE_WHOLE, STORE_DAMAGED, STORE_UNREADABLE };
static enum store_state state = STORE_WHOLE;
static bool     kept_aside;             /* the damaged file is out of the way */
static struct accountk_account salvaged[ACCOUNT_LIST_MAX];  /* its whole lines */
static size_t   salvaged_count;
static struct accounts_salvage_report salvage_report;      /* what wasn't kept */
static uint64_t last_read_try_ms;       /* unreadable: the last read tried */
static bool     test_mode;
static bool     keep_default;           /* test-keep-default-password     */
static uint32_t iterations_for_new = ACCOUNTK_ITERATIONS;

/* ------------------------------------------------------------ the rules -- */

bool accounts_name_valid(const char *name)
{
    size_t n = strlen(name);
    if (n == 0 || n >= ACCOUNT_NAME_MAX)
        return false;
    if (!((name[0] >= 'a' && name[0] <= 'z') || name[0] == '_'))
        return false;
    for (size_t i = 1; i < n; i++) {
        char c = name[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-'))
            return false;
    }
    for (size_t i = 0; i < sizeof reserved_names / sizeof reserved_names[0]; i++)
        if (strcmp(name, reserved_names[i]) == 0)
            return false;
    for (size_t i = 0; i < SERVICE_ACCOUNTS; i++)
        if (strcmp(name, service_accounts[i].name) == 0)
            return false;
    return true;
}

bool accounts_password_valid(const char *password)
{
    size_t n = strlen(password);
    if (n == 0 || n > ACCOUNT_SVC_SECRET_MAX - 8)
        return false;
    for (size_t i = 0; i < n; i++)
        if ((unsigned char)password[i] < 0x20 || password[i] == 0x7f)
            return false;                   /* no control characters */
    return true;
}

/* K1435: a NEW password (change, create, set, recovery) meets the rule
 * of lib/password_rule.h - at least PASSWORD_MIN_CHARACTERS (8) characters,
 * not bytes, and not one of the most common - and isn't root's built-in
 * one. The kernel checks the same before it asks; this is the check
 * that holds whoever asks. Passwords in the file stay valid until their
 * next change. */
bool accounts_new_password_acceptable(const char *password)
{
    return accounts_password_valid(password) &&
           password_rule_met(password) &&
           strcmp(password, ACCOUNTK_DEFAULT_ROOT_PASSWORD) != 0;
}

/* ------------------------------------------------------------- the file -- */

static void hex_write(char *out, const uint8_t *bytes, size_t n)
{
    static const char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < n; i++) {
        out[2 * i] = digits[bytes[i] >> 4];
        out[2 * i + 1] = digits[bytes[i] & 15];
    }
    out[2 * n] = '\0';
}

static int hex_digit(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool hex_read(const char *text, size_t length, uint8_t *out, size_t n)
{
    if (length != 2 * n)
        return false;
    for (size_t i = 0; i < n; i++) {
        int hi = hex_digit(text[2 * i]), lo = hex_digit(text[2 * i + 1]);
        if (hi < 0 || lo < 0)
            return false;
        out[i] = (uint8_t)(hi << 4 | lo);
    }
    return true;
}

static bool number_read(const char *text, size_t length, uint32_t *out)
{
    if (length == 0 || length > 10)
        return false;
    uint64_t value = 0;
    for (size_t i = 0; i < length; i++) {
        if (text[i] < '0' || text[i] > '9')
            return false;
        value = value * 10 + (uint64_t)(text[i] - '0');
    }
    if (value > 0xffffffffull)
        return false;
    *out = (uint32_t)value;
    return true;
}

/* One line (no '\n', no '\r') into *a: 0, or -EINVAL. The rules every
 * account's line must keep, whatever the rest of the file is. */
static int parse_line(const char *line, size_t length, struct accountk_account *a)
{
    memset(a, 0, sizeof *a);
    if (memchr(line, '\0', length) != NULL)
        return -EINVAL;
    /* Six fields. */
    const char *field[6];
    size_t field_length[6];
    size_t f = 0, start = 0;
    for (size_t k = 0; k <= length; k++) {
        if (k == length || line[k] == ':') {
            if (f == 6)
                return -EINVAL;
            field[f] = line + start;
            field_length[f] = k - start;
            f++;
            start = k + 1;
        }
    }
    if (f != 6)
        return -EINVAL;
    if (field_length[0] == 0 || field_length[0] >= ACCOUNT_NAME_MAX)
        return -EINVAL;
    memcpy(a->name, field[0], field_length[0]);
    a->name[field_length[0]] = '\0';
    if (!number_read(field[1], field_length[1], &a->uid) ||
        !number_read(field[2], field_length[2], &a->gid))
        return -EINVAL;
    bool is_root = strcmp(a->name, "root") == 0;
    if (is_root != (a->uid == 0) || (is_root && a->gid != 0))
        return -EINVAL;
    if (!is_root && (!accounts_name_valid(a->name) || a->uid < ACCOUNT_SVC_PEOPLE_FIRST ||
                     a->uid > ACCOUNT_SVC_PEOPLE_LAST || a->gid != a->uid))
        return -EINVAL;
    if (is_root && field_length[3] == 7 && memcmp(field[3], "default", 7) == 0) {
        if (field_length[4] != 0 || field_length[5] != 0)
            return -EINVAL;
        a->default_password = true;
    } else if (!number_read(field[3], field_length[3], &a->iterations) ||
               a->iterations < MIN_ITERATIONS || a->iterations > MAX_ITERATIONS ||
               !hex_read(field[4], field_length[4], a->salt, ACCOUNTK_SALT) ||
               !hex_read(field[5], field_length[5], a->hash, ACCOUNTK_HASH)) {
        return -EINVAL;
    }
    a->used = true;
    return 0;
}

/* The next line of text[*at..size): its start and length (without the
 * '\n' and a '\r' before it); false at the end. */
static bool next_line(const char *text, size_t size, size_t *at, const char **line,
                      size_t *length)
{
    if (*at >= size)
        return false;
    size_t end = *at;
    while (end < size && text[end] != '\n')
        end++;
    *line = text + *at;
    *length = end - *at;
    *at = end + 1;
    if (*length > 0 && (*line)[*length - 1] == '\r')
        (*length)--;
    return true;
}

/* The next-uid line (K499), its text up to the number. */
#define NEXT_UID_LINE "# next-uid "

/* The uid a new account gets: `kept` (from the file, 0 if none) or one
 * past the highest uid in `list`, whichever is higher - never one in
 * use, never one given before (as far as the file remembers). */
static uint32_t next_uid_of(const struct accountk_account *list, uint32_t kept)
{
    uint32_t next = kept > ACCOUNT_SVC_PEOPLE_FIRST ? kept : ACCOUNT_SVC_PEOPLE_FIRST;
    for (size_t i = 0; i < ACCOUNT_LIST_MAX; i++)
        if (list[i].used && list[i].uid >= next)
            next = list[i].uid + 1;
    return next;
}

int accounts_parse(const char *text, size_t size, struct accountk_account *out,
                   uint32_t *next_uid_out)
{
    memset(out, 0, sizeof(struct accountk_account) * ACCOUNT_LIST_MAX);
    size_t count = 0, at = 0, length;
    bool have_root = false;
    uint32_t kept = 0;
    const char *line;
    while (next_line(text, size, &at, &line, &length)) {
        size_t m = sizeof NEXT_UID_LINE - 1;
        if (length >= m && memcmp(line, NEXT_UID_LINE, m) == 0) {
            /* Once, a plain number, a people's uid or one past the last. */
            uint32_t value;
            if (kept != 0 || !number_read(line + m, length - m, &value) ||
                value < ACCOUNT_SVC_PEOPLE_FIRST || value > ACCOUNT_SVC_PEOPLE_LAST + 1)
                return -EINVAL;
            kept = value;
            continue;
        }
        if (length == 0 || line[0] == '#')
            continue;
        if (count == ACCOUNT_LIST_MAX)
            return -EINVAL;
        struct accountk_account *a = &out[count];
        if (parse_line(line, length, a) < 0)
            return -EINVAL;
        for (size_t k = 0; k < count; k++)
            if (out[k].uid == a->uid || strcmp(out[k].name, a->name) == 0)
                return -EINVAL;
        have_root |= a->uid == 0;
        count++;
    }
    if (!have_root)
        return -EINVAL;
    if (next_uid_out != NULL)
        *next_uid_out = next_uid_of(out, kept);
    return 0;
}

/* The uid a damaged account line still shows (K499 review): its second
 * field, if that is a plain people's number, whatever else on the line is
 * broken. A line refused, or dropped as a name or number twice, may hold
 * the highest uid ever given: the next uid after a recovery must still be
 * past it, or a new account would get it (and the files and the login
 * identity it had). */
static bool line_uid_hint(const char *line, size_t length, uint32_t *uid)
{
    const char *first = memchr(line, ':', length);
    if (first == NULL)
        return false;
    size_t rest = length - (size_t)(first + 1 - line);
    const char *second = memchr(first + 1, ':', rest);
    size_t field = second != NULL ? (size_t)(second - (first + 1)) : rest;
    return number_read(first + 1, field, uid) && *uid >= ACCOUNT_SVC_PEOPLE_FIRST &&
           *uid <= ACCOUNT_SVC_PEOPLE_LAST;
}

size_t accounts_salvage(const char *text, size_t size, struct accountk_account *out,
                        struct accounts_salvage_report *report)
{
    memset(out, 0, sizeof(struct accountk_account) * ACCOUNT_LIST_MAX);
    size_t count = 0, at = 0, length, refused = 0;
    uint32_t next = 0;
    const char *line;
    struct accountk_account a;
    while (next_line(text, size, &at, &line, &length)) {
        size_t m = sizeof NEXT_UID_LINE - 1;
        uint32_t value;
        if (length >= m && memcmp(line, NEXT_UID_LINE, m) == 0) {
            /* Kept only if whole and a people's number (or one past). */
            if (number_read(line + m, length - m, &value) && value >= ACCOUNT_SVC_PEOPLE_FIRST &&
                value <= ACCOUNT_SVC_PEOPLE_LAST + 1 && value > next)
                next = value;
            continue;
        }
        if (length == 0 || line[0] == '#')
            continue;
        /* Every account line counts for the next uid, kept or not. */
        if (line_uid_hint(line, length, &value) && value + 1 > next)
            next = value + 1;
        if (parse_line(line, length, &a) < 0) {
            refused++;
            continue;
        }
        if (a.uid == 0)
            continue;                   /* root: it gets a new password */
        if (count == ACCOUNT_LIST_MAX) {
            refused++;                  /* (a file can't have had more) */
            continue;
        }
        out[count++] = a;
    }
    /* A name or number twice: which line is the real one can't be told,
     * so neither is kept. */
    bool twice[ACCOUNT_LIST_MAX] = { false };
    for (size_t i = 0; i < count; i++)
        for (size_t k = i + 1; k < count; k++)
            if (out[i].uid == out[k].uid || strcmp(out[i].name, out[k].name) == 0)
                twice[i] = twice[k] = true;
    size_t kept = 0;
    for (size_t i = 0; i < count; i++)
        if (!twice[i])
            out[kept++] = out[i];
        else
            refused++;
    for (size_t i = kept; i < ACCOUNT_LIST_MAX; i++)
        secure_zero(&out[i], sizeof out[i]);
    secure_zero(&a, sizeof a);
    if (report != NULL) {
        report->refused = refused;
        report->next_uid = next;
    }
    return kept;
}

/* The file's last line (K426): a first save cut short is a prefix of the
 * file, and a prefix that ends between two lines parses as a shorter
 * list. Only a whole file ends with this line, so an unfinished save is
 * taken only with it (accounts_complete). Older files lack it: as a
 * comment it changes nothing else, and a file that is not an unfinished
 * save is never asked for it. */
#define END_LINE "# end of the accounts\n"

/* The longest file: the header, ACCOUNT_LIST_MAX of the longest line
 * (name, three 10-digit numbers, the salt and the hash in hex, 5 ':' and
 * '\n') and the end line - it must fit ACCOUNT_SVC_FILE_MAX. */
_Static_assert(120 + sizeof NEXT_UID_LINE + 10 + ACCOUNT_LIST_MAX * (ACCOUNT_NAME_MAX + 3 * 10 + 2 * ACCOUNTK_SALT +
                                         2 * ACCOUNTK_HASH + 6) + sizeof END_LINE
               <= ACCOUNT_SVC_FILE_MAX, "the accounts file fits");

bool accounts_complete(const char *text, size_t size)
{
    size_t n = sizeof END_LINE - 1;
    return size >= n && memcmp(text + size - n, END_LINE, n) == 0 &&
           (size == n || text[size - n - 1] == '\n');
}

size_t accounts_format(const struct accountk_account *list, uint32_t next, char *out,
                       size_t size)
{
    int w = snprintf(out, size, "# Kovalen accounts - written by accountk (users, passwd).\n"
                                "# name:uid:gid:iterations:salt:PBKDF2-HMAC-SHA256\n"
                                NEXT_UID_LINE "%u\n", next_uid_of(list, next));
    size_t n = w > 0 ? (size_t)w : 0;
    for (size_t i = 0; i < ACCOUNT_LIST_MAX && n < size; i++) {
        const struct accountk_account *a = &list[i];
        if (!a->used)
            continue;
        if (a->default_password) {
            w = snprintf(out + n, size - n, "%s:%u:%u:default::\n", a->name, a->uid, a->gid);
        } else {
            char salt[2 * ACCOUNTK_SALT + 1], hash[2 * ACCOUNTK_HASH + 1];
            hex_write(salt, a->salt, ACCOUNTK_SALT);
            hex_write(hash, a->hash, ACCOUNTK_HASH);
            w = snprintf(out + n, size - n, "%s:%u:%u:%u:%s:%s\n", a->name, a->uid, a->gid,
                         a->iterations, salt, hash);
        }
        n += w > 0 ? (size_t)w : 0;
    }
    if (n < size) {
        w = snprintf(out + n, size - n, "%s", END_LINE);
        n += w > 0 ? (size_t)w : 0;
    }
    return n < size ? n : size;
}

/* ------------------------------------------------------- the table -- */

static void make_root(struct accountk_account *a)
{
    memset(a, 0, sizeof *a);
    a->used = true;
    a->default_password = true;
    strlcpy(a->name, "root", sizeof a->name);
}

/* A new password: a fresh salt first - not ready (K470: -ENOTREADY),
 * and `a` is left as it was. */
static int set_password(struct accountk_account *a, const char *password)
{
    uint8_t salt[ACCOUNTK_SALT];
    int err = accountk_io->random(salt, sizeof salt);
    if (err < 0) {
        secure_zero(salt, sizeof salt);
        return err;
    }
    a->default_password = false;
    a->iterations = iterations_for_new;
    memcpy(a->salt, salt, sizeof a->salt);
    secure_zero(salt, sizeof salt);
    if (pbkdf2_sha256(password, strlen(password), a->salt, sizeof a->salt, a->iterations,
                      a->hash, sizeof a->hash) != 0)
        return -EINVAL;
    return 0;
}

static struct accountk_account *find(struct accountk_account *list, const char *name)
{
    for (size_t i = 0; i < ACCOUNT_LIST_MAX; i++)
        if (list[i].used && strcmp(list[i].name, name) == 0)
            return &list[i];
    return NULL;
}

static bool must_change(const struct accountk_account *a)
{
    return a->uid == 0 && a->default_password && !keep_default;
}

/* The directory for the kernel: the people, then the service accounts. */
static void publish(void)
{
    struct account_svc_entry list[ACCOUNT_SVC_DIRECTORY_MAX];
    memset(list, 0, sizeof list);
    size_t n = 0;
    for (size_t i = 0; i < ACCOUNT_LIST_MAX; i++) {
        const struct accountk_account *a = &table[i];
        if (!a->used)
            continue;
        strlcpy(list[n].name, a->name, sizeof list[n].name);
        list[n].uid = a->uid;
        list[n].gid = a->gid;
        if (state != STORE_WHOLE)       /* locked: root alone, no password */
            list[n].flags = state == STORE_DAMAGED ? ACCOUNT_ENTRY_STORE_DAMAGED
                                                   : ACCOUNT_ENTRY_STORE_UNREADABLE;
        else
            list[n].flags = (a->default_password ? ACCOUNT_ENTRY_DEFAULT_PASSWORD : 0) |
                            (must_change(a) ? ACCOUNT_ENTRY_MUST_CHANGE : 0);
        n++;
    }
    for (size_t i = 0; i < SERVICE_ACCOUNTS && n < ACCOUNT_SVC_DIRECTORY_MAX; i++) {
        strlcpy(list[n].name, service_accounts[i].name, sizeof list[n].name);
        list[n].uid = list[n].gid = service_accounts[i].uid;
        list[n].flags = ACCOUNT_ENTRY_SERVICE;
        n++;
    }
    int err = accountk_io->publish(list, n);
    if (err < 0)
        accountk_log("the kernel refused the directory (%s)", error_name(-err));
}

/* Save the changed copy, and only then make it the table - a change that
 * can't be kept doesn't happen. */
static int commit(struct accountk_account *changed, uint32_t next)
{
    /* Never over a file found damaged or unreadable (G8): only a
     * recovery writes again, once that file is out of the way. */
    if (state != STORE_WHOLE)
        return -EROFS;
    if (persistent) {
        static char text[ACCOUNT_SVC_FILE_MAX];
        size_t length = accounts_format(changed, next, text, sizeof text);
        int err = accountk_io->store_replace(text, length);
        secure_zero(text, sizeof text);
        if (err < 0) {
            /* -ENODEV too (audit 16 L5): the disk the accounts were kept
             * on went away. Taking the change in memory only would answer
             * "done" for a password that comes back at the next start (a
             * leaked one, changed for that reason) - refused like K1022's
             * -EROFS. Memory-only accounts are only for boots that never
             * had a store (accounts_reload). */
            accountk_log("can't save the accounts: %s", error_name(-err));
            return err;
        }
    }
    memcpy(table, changed, sizeof table);
    next_uid = next_uid_of(table, next);
    publish();
    return 0;
}

static void reset_root(uint64_t request)
{
    if (state != STORE_WHOLE) {
        accountk_log("reset-root-password not done: the accounts file is damaged or can't be "
                     "read (recover with the recovery key or at the rescue console)");
        return;
    }
    struct accountk_account copy[ACCOUNT_LIST_MAX];
    memcpy(copy, table, sizeof copy);
    struct accountk_account *root = find(copy, "root");
    int err = 0;
    if (root != NULL && !root->default_password) {
        make_root(root);
        err = commit(copy, next_uid);
    }
    secure_zero(copy, sizeof copy);
    if (err == 0) {
        accountk_log("root's password was reset to the built-in one by the boot option "
                     "reset-root-password; it must be changed at the next login");
        accountk_io->event(request, SECURITY_EVENT_RECOVERY, "boot",
                           "reset-root-password: root has the built-in password again");
    } else {
        accountk_log("reset-root-password: can't save the change (%s)", error_name(-err));
    }
}

/*
 * FAIL CLOSED (G8; the owner's decision, 15 December 2026). Until G8 a
 * file that could not be read or parsed left the accounts in memory -
 * at a start, root alone with the built-in password - and the next change
 * wrote that over the file: a damaged file gave whoever came next root
 * with "toor", and lost every account for good. Now:
 *
 *   - DAMAGED (it doesn't parse; too big; not a file): the kernel keeps
 *     it aside (accounts.damaged-N, STORE_SET_ASIDE) and it is never
 *     written over; its whole lines are remembered (accounts_salvage) -
 *     and after a restart of accountk or of the computer read back from
 *     the newest accounts.damaged-N (STORE_READ_ASIDE, K427), so a
 *     recovery keeps them either way. The log says how many a recovery
 *     keeps and how many lines it can't.
 *   - UNREADABLE (the disk's error, after a few tries a short wait apart
 *     for errors that may pass): not touched at all; read again at the
 *     next RELOAD, and at a login try at most every UNREADABLE_RETRY_MS.
 *   - in both: root alone, LOCKED - no password opens it, the built-in
 *     one neither; nobody else can log in; no change is made (-EROFS);
 *     the directory says why (ACCOUNT_ENTRY_STORE_DAMAGED/_UNREADABLE),
 *     so the login screens can say it.
 *   - the way back is RECOVER, which only the kernel sends, once it knows
 *     who asks (the encrypted homes' recovery key, or the rescue console
 *     of a computer without them: proc/accounts.h).
 *
 * What is NOT damage: no system disk (-ENODEV: memory only, as before),
 * a store that comes later (RELOAD then), and no file at all (-ENOENT: a
 * new system disk) - unless a damaged one was kept aside (-ESTALE): then
 * it is still damaged, after a restart of accountk or of the computer.
 */
#define READ_TRIES              4
#define READ_FIRST_PAUSE_MS     100
#define UNREADABLE_RETRY_MS     5000

static bool passes(int64_t err)
{
    return err == -EAGAIN || err == -EBUSY || err == -ETIMEDOUT || err == -EINTR ||
           err == -ENOMEM;
}

static int64_t read_store(char *text, size_t size)
{
    int64_t got = accountk_io->store_read(text, size);
    uint64_t pause = READ_FIRST_PAUSE_MS;
    for (int i = 1; i < READ_TRIES && passes(got); i++, pause *= 2) {
        accountk_io->pause_ms(pause);
        got = accountk_io->store_read(text, size);
    }
    return got;
}

static void lock(enum store_state why)
{
    state = why;
    memset(table, 0, sizeof table);
    make_root(&table[0]);               /* (its password is never looked at) */
}

/* The damaged file's whole lines, for the next recovery, and a line in
 * the log about what a recovery would keep and what not. */
static void salvage(const char *text, size_t size, const char *from)
{
    memset(&salvage_report, 0, sizeof salvage_report);
    salvaged_count = accounts_salvage(text, size, salvaged, &salvage_report);
    accountk_log("%s: a recovery keeps %lu account(s) with their own passwords; %lu line(s) "
                 "can't be kept (broken, or a name or number twice); root gets a new password",
                 from, (unsigned long)salvaged_count, (unsigned long)salvage_report.refused);
}

/* -ESTALE: the damaged file was kept aside before this accountk started
 * (a restart, or a reboot, before any recovery). Its whole lines are read
 * back (K427): a recovery then keeps them as it would have before the
 * restart. Bounded (ACCOUNT_SVC_FILE_MAX) and checked line by line like
 * any read; if it can't be read, a recovery keeps root alone and says so. */
static void salvage_from_aside(void)
{
    static char text[ACCOUNT_SVC_FILE_MAX];
    secure_zero(salvaged, sizeof salvaged);
    salvaged_count = 0;
    memset(&salvage_report, 0, sizeof salvage_report);
    int64_t got = accountk_io->store_read_aside(text, sizeof text);
    if (got >= 0)
        salvage(text, (size_t)got, "the damaged accounts file kept aside earlier was read back");
    else
        accountk_log("the damaged accounts file kept aside earlier can't be read back (%s): a "
                     "recovery keeps only root; the file stays aside, untouched",
                     error_name((int)-got));
    secure_zero(text, sizeof text);
}

static void damaged(const char *text, size_t size, const char *what)
{
    bool news = state != STORE_DAMAGED;
    if (text != NULL) {
        salvage(text, size, "the damaged accounts file");
    } else {
        secure_zero(salvaged, sizeof salvaged);
        salvaged_count = 0;
        memset(&salvage_report, 0, sizeof salvage_report);
    }
    int aside = accountk_io->store_set_aside();
    kept_aside = aside > 0;
    lock(STORE_DAMAGED);
    if (kept_aside)
        accountk_log("the accounts file is damaged (%s): kept aside as accounts.damaged-%d, "
                     "never written over; root is locked until a recovery (the recovery key, "
                     "or the rescue console)", what, aside);
    else
        accountk_log("the accounts file is damaged (%s) and can't be kept aside (%s): it "
                     "stays, never written over; root is locked until a recovery", what,
                     error_name(-aside));
    if (news)
        accountk_io->event(0, SECURITY_EVENT_RECOVERY, "accounts",
                           kept_aside ? "the accounts file is damaged: kept aside, nobody "
                                        "can log in until a recovery"
                                      : "the accounts file is damaged: left in place, "
                                        "nobody can log in until a recovery");
}

void accounts_reload(bool keep)
{
    persistent = keep;
    if (!persistent) {
        publish();                      /* (locked stays locked: memory only now) */
        return;
    }
    static char text[ACCOUNT_SVC_FILE_MAX];
    /* Once (a block to break out of). */
    do {
        int64_t size = read_store(text, sizeof text);
        last_read_try_ms = accountk_io->now_ms();
        if (size == -ENODEV) {
            persistent = false;
            accountk_log("no system disk: the accounts are kept in memory only");
        } else if (size == -EROFS) {
            /* A system disk that takes no writes (K1022): what is in
             * memory stays as it is, and every change is refused as
             * unsaved (commit: STORE_REPLACE answers -EROFS) - never
             * reported done and lost at the next start, and never root
             * locked out for a disk's fault. */
            accountk_log("the system disk takes no writes: the accounts are in memory, and no "
                         "change to them can be saved until it does");
        } else if (size == -ENOENT && state == STORE_WHOLE) {
            /* A new system disk: what is in memory goes onto it. */
            struct accountk_account copy[ACCOUNT_LIST_MAX];
            memcpy(copy, table, sizeof copy);
            if (commit(copy, next_uid) == 0)
                accountk_log("the accounts are kept on the system disk from now on");
            secure_zero(copy, sizeof copy);
        } else if (size == -ENOENT) {
            /* Locked, and the store has no file (nor a damaged one aside):
             * another disk. Nothing to read, nothing written: still locked
             * until a recovery or a restart. */
            accountk_log("the system disk has no accounts file; the accounts stay locked");
        } else if (size == -ESTALE) {
            if (state != STORE_DAMAGED) {
                kept_aside = true;
                lock(STORE_DAMAGED);
                salvage_from_aside();       /* its whole lines, for the recovery */
                accountk_log("the accounts file was found damaged and kept aside earlier, and "
                             "no recovery has been made since: root is locked");
            }
        } else if (size == -EFBIG || size == -EISDIR || size == -EINVAL) {
            damaged(NULL, 0, size == -EFBIG ? "too big" : "not a file");
        } else if (size < 0) {
            if (state != STORE_UNREADABLE)
                accountk_io->event(0, SECURITY_EVENT_RECOVERY, "accounts",
                                   "the accounts file can't be read: nobody can log in "
                                   "until it can, or a recovery");
            if (state == STORE_WHOLE)
                lock(STORE_UNREADABLE);
            accountk_log("can't read the accounts file (%s): root is locked, the file is not "
                         "touched; it is read again at the next login", error_name((int)-size));
        } else {
            static struct accountk_account parsed[ACCOUNT_LIST_MAX];
            uint32_t parsed_next = ACCOUNT_SVC_PEOPLE_FIRST;
            int err = accounts_parse(text, (size_t)size, parsed, &parsed_next);
            /* What was read may be accounts.new, a first save cut before its
             * rename (K426): the kernel can't tell a short one from a whole
             * one, accountk can - it parses, and it ends with the end line
             * (a prefix cut between two lines parses too, as a shorter
             * list). Whole: it becomes the file. Short: kept
             * aside as damaged (K498, the owner's decision, 27 December 2026:
             * fail closed): root is locked until a recovery, which keeps the
             * accounts whose lines are whole. Until K498 the store was then
             * read again as before that save - none: a fresh disk, root with
             * the built-in password - which gave root to whoever cut the
             * power during a first save, or left an old build's lone
             * accounts.new. */
            int settled = accountk_io->store_settle(err == 0 &&
                                                    accounts_complete(text, (size_t)size));
            if (settled < 0 && settled != -ENODEV) {
                accountk_log("can't settle an unfinished save of the accounts (%s)",
                             error_name(-settled));
                /* What was read may be a cut accounts.new that parses (cut
                 * between two lines): taking it would drop the accounts at
                 * the end of the list, and the next save would make that
                 * permanent (review of K426). Without the end line, do as
                 * for a file that can't be read: root locked, nothing
                 * touched, read again at the next login. */
                if (!(err == 0 && accounts_complete(text, (size_t)size))) {
                    if (state == STORE_WHOLE)
                        lock(STORE_UNREADABLE);
                    secure_zero(parsed, sizeof parsed);
                    accountk_log("the accounts file may be an unfinished save: root is locked, "
                                 "it is read again at the next login");
                    break;
                }
            }
            if (settled == 1 && !accounts_complete(text, (size_t)size))
                err = -EINVAL;              /* (kept aside: never the file) */
            if (err != 0 && settled == 1) {
                secure_zero(parsed, sizeof parsed);
                salvage(text, (size_t)size, "the accounts' first save, cut short");
                kept_aside = true;
                lock(STORE_DAMAGED);
                accountk_log("the accounts' first save was cut short by a power cut or a crash: "
                             "kept aside as damaged, never written over; root is locked until a "
                             "recovery (the recovery key, or the rescue console)");
                break;
            }
            if (err == 0) {
                if (state != STORE_WHOLE)
                    accountk_log("the accounts file can be read again: the accounts are unlocked");
                state = STORE_WHOLE;
                kept_aside = false;
                secure_zero(salvaged, sizeof salvaged);
                salvaged_count = 0;
                memcpy(table, parsed, sizeof table);
                next_uid = parsed_next;
                accountk_log("read the accounts from the system disk");
            } else {
                damaged(text, (size_t)size, "a line that breaks the rules");
            }
            secure_zero(parsed, sizeof parsed);
        }
    } while (0);
    secure_zero(text, sizeof text);
    publish();
}

/* Unreadable: read again, at most every UNREADABLE_RETRY_MS (a disk that
 * came good, or was put back in, needs no restart). */
static void read_again_if_unreadable(void)
{
    if (state != STORE_UNREADABLE || !persistent)
        return;
    if (accountk_io->now_ms() - last_read_try_ms < UNREADABLE_RETRY_MS)
        return;
    accounts_reload(true);
}

/* A restart keeps the waits (throttle.c): handed to the kernel after
 * every change - before the answer goes out, so a crash right after a
 * wrong password still leaves its wait - and taken back at the start. */
static uint8_t waits[ACCOUNT_SVC_KEEP_MAX];

static void keep_waits(void)
{
    if (!throttle_changed())
        return;
    size_t size = throttle_save(waits, sizeof waits);
    int err = size > 0 ? accountk_io->keep(waits, size) : -EINVAL;
    if (err < 0)
        accountk_log("can't hand the waits to the kernel (%s): a restart would forget "
                     "them", error_name(-err));
}

static void recall_waits(void)
{
    int64_t size = accountk_io->recall(waits, sizeof waits);
    if (size > 0 && throttle_restore(waits, (size_t)size))
        accountk_log("the waits after wrong passwords are kept from the last accountk");
    else if (size != 0)
        accountk_log("the waits the kernel kept are not usable (%s): starting without",
                     size < 0 ? error_name((int)-size) : "not ours");
}

void accounts_start(uint32_t boot)
{
    test_mode = (boot & ACCOUNT_SVC_BOOT_TEST) != 0;
    keep_default = (boot & ACCOUNT_SVC_BOOT_KEEP_DEFAULT) != 0;
    iterations_for_new = test_mode ? ACCOUNTK_TEST_ITERATIONS : ACCOUNTK_ITERATIONS;
    throttle_enable(!test_mode);
    recall_waits();
    state = STORE_WHOLE;
    kept_aside = false;
    secure_zero(salvaged, sizeof salvaged);
    salvaged_count = 0;
    memset(&salvage_report, 0, sizeof salvage_report);
    memset(table, 0, sizeof table);
    make_root(&table[0]);
    next_uid = ACCOUNT_SVC_PEOPLE_FIRST;
    accounts_reload((boot & ACCOUNT_SVC_BOOT_STORE) != 0);
    if (boot & ACCOUNT_SVC_BOOT_RESET_ROOT)
        reset_root(0);
}

/* ---------------------------------------------------------- requests -- */

static void event(const struct account_svc_request *r, uint32_t type, const char *who,
                  const char *format, ...) __attribute__((format(printf, 4, 5)));
static void event(const struct account_svc_request *r, uint32_t type, const char *who,
                  const char *format, ...)
{
    char text[ACCOUNT_SVC_TEXT_MAX];
    va_list args;
    va_start(args, format);
    vsnprintf(text, sizeof text, format, args);
    va_end(args);
    accountk_io->event(r->id, type, who, text);
}

/*
 * A right password whose hash has fewer rounds than new ones get (made by
 * an older accountk, ACCOUNTK_ITERATIONS was 30 000): made again now, with
 * a fresh salt and today's rounds, and saved (audit 16 M4). This is the
 * only moment it can be: the password itself is needed. If it can't be
 * saved (a disk that takes no writes, the store locked, no random salt
 * yet), the old hash stays - it still opens the account - and the next
 * right password tries again; the login itself is never refused for it.
 */
static void upgrade_hash(const char *name, const char *password)
{
    static struct accountk_account copy[ACCOUNT_LIST_MAX];
    memcpy(copy, table, sizeof copy);
    struct accountk_account *a = find(copy, name);
    uint32_t before = a != NULL ? a->iterations : 0;
    int err = a != NULL ? set_password(a, password) : -ENOENT;
    if (err == 0)
        err = commit(copy, next_uid);
    secure_zero(copy, sizeof copy);
    if (err == 0)
        accountk_log("%s: password hash made stronger (%u to %u PBKDF2 rounds); the password "
                     "is unchanged", name, before, iterations_for_new);
    else
        accountk_log("%s: the password hash could not be made stronger now (%s); the old one "
                     "still opens the account", name, error_name(-err));
}

/* Is it the password? The same work whether the account exists or not, so
 * the time taken says nothing about which names exist. */
static int check(const struct account_svc_request *r, struct account_svc_answer *out,
                 bool upgrade)
{
    read_again_if_unreadable();
    uint64_t wait = throttle_wait_ms(r->name);
    if (wait > 0) {
        out->wait_ms = wait;
        return -EAGAIN;                 /* not even looked at */
    }
    struct accountk_account a;
    /* Locked (FAIL CLOSED): nobody's password is right - the same work,
     * as for a name that doesn't exist. */
    struct accountk_account *found = state == STORE_WHOLE ? find(table, r->name) : NULL;
    bool exists = found != NULL;
    if (exists)
        a = *found;
    size_t length = strlen(r->secret);
    bool ok;
    if (exists && a.default_password) {
        uint8_t ignored[ACCOUNTK_HASH];
        /* (Only the time it takes matters; the count is never 0.) */
        if (pbkdf2_sha256(r->secret, length, "kovalen-default", 15, iterations_for_new,
                          ignored, sizeof ignored) != 0)
            memset(ignored, 0, sizeof ignored);
        size_t n = sizeof ACCOUNTK_DEFAULT_ROOT_PASSWORD - 1;
        ok = length == n && constant_time_equal(r->secret, ACCOUNTK_DEFAULT_ROOT_PASSWORD, n);
    } else {
        if (!exists) {
            memset(&a, 0, sizeof a);
            a.iterations = iterations_for_new;
        }
        uint8_t hash[ACCOUNTK_HASH];
        /* A refusal (0 iterations: the store's reader already keeps the
         * count in its bounds) never lets anyone in (K887). */
        bool derived = pbkdf2_sha256(r->secret, length, a.salt, sizeof a.salt, a.iterations,
                                     hash, sizeof hash) == 0;
        ok = derived && constant_time_equal(hash, a.hash, sizeof hash) && exists;
        secure_zero(hash, sizeof hash);
    }
    if (ok) {
        throttle_succeeded(r->name);
        out->uid = a.uid;
        out->gid = a.gid;
        if (upgrade && !a.default_password && a.iterations < iterations_for_new)
            upgrade_hash(r->name, r->secret);
    }
    secure_zero(&a, sizeof a);
    if (ok)
        return 0;
    wait = throttle_failed(r->name);
    /* An unknown name is not written down: it is often a password typed
     * into the name field. */
    const char *who = exists || (state != STORE_WHOLE && strcmp(r->name, "root") == 0)
                    ? r->name : "(unknown name)";
    if (wait == 0)                      /* the waits are off (test mode) */
        event(r, SECURITY_EVENT_LOGIN_FAILED, who, "wrong password");
    else
        event(r, SECURITY_EVENT_LOGIN_FAILED, who, "wrong password; next try in %lu s%s",
              (unsigned long)(wait / 1000), wait >= THROTTLE_MAX_MS ? " (the longest wait)" : "");
    return -EACCES;
}

static int set(const struct account_svc_request *r, const char *password)
{
    struct accountk_account copy[ACCOUNT_LIST_MAX];
    memcpy(copy, table, sizeof copy);
    struct accountk_account *a = find(copy, r->name);
    int err = -ENOENT;
    /* Root given the built-in password back (audit 16 L6; a test or a
     * person putting it back): stored as the built-in one, so it must be
     * changed again at the next login - never a well-known password
     * without the mark. Any other new password meets the rule (K1435). */
    bool built_in = a != NULL && a->uid == 0 &&
                    strcmp(password, ACCOUNTK_DEFAULT_ROOT_PASSWORD) == 0;
    if (!built_in && !accounts_new_password_acceptable(password)) {
        secure_zero(copy, sizeof copy);
        return -EINVAL;
    }
    if (built_in) {
        make_root(a);
        err = commit(copy, next_uid);
    } else if (a != NULL) {
        err = set_password(a, password);
        if (err == 0)
            err = commit(copy, next_uid);
    }
    secure_zero(copy, sizeof copy);
    if (err == 0)
        event(r, SECURITY_EVENT_PASSWORD_CHANGED, r->name, built_in
              ? "password set back to the built-in one: it must be changed at the next login"
              : "password changed");
    return err;
}

static int change(const struct account_svc_request *r, struct account_svc_answer *out)
{
    int err = check(r, out, false);     /* (the new password's hash follows) */
    if (err < 0)
        return err;
    if (!accounts_new_password_acceptable(r->secret2))
        return -EINVAL;
    return set(r, r->secret2);
}

static int create(const struct account_svc_request *r, struct account_svc_answer *out)
{
    if (!accounts_name_valid(r->name) || !accounts_new_password_acceptable(r->secret))
        return -EINVAL;                 /* (K1435: a new account's password too) */
    struct accountk_account copy[ACCOUNT_LIST_MAX];
    memcpy(copy, table, sizeof copy);
    struct accountk_account *slot = NULL;
    /* The next uid, never one given before (K499; the top of the file). */
    uint32_t uid = next_uid_of(copy, next_uid);
    int err = 0;
    for (size_t i = 0; i < ACCOUNT_LIST_MAX; i++) {
        if (!copy[i].used) {
            if (slot == NULL)
                slot = &copy[i];
            continue;
        }
        if (strcmp(copy[i].name, r->name) == 0)
            err = -EEXIST;
    }
    if (err == 0 && (slot == NULL || uid > ACCOUNT_SVC_PEOPLE_LAST))
        err = -ENOSPC;
    if (err == -ENOSPC && slot != NULL)
        accountk_log("no account can be made: every uid up to %u has been given once, and "
                     "uids are never given twice", ACCOUNT_SVC_PEOPLE_LAST);
    if (err == 0) {
        memset(slot, 0, sizeof *slot);
        slot->used = true;
        slot->uid = slot->gid = uid;
        strlcpy(slot->name, r->name, sizeof slot->name);
        err = set_password(slot, r->secret);
        if (err == 0)
            err = commit(copy, uid + 1);    /* (PEOPLE_LAST + 1: the numbers are used up) */
    }
    secure_zero(copy, sizeof copy);
    if (err == 0) {
        out->uid = out->gid = uid;
        event(r, SECURITY_EVENT_ACCOUNT, r->name, "account created (uid %u)", uid);
    }
    return err;
}

static int delete(const struct account_svc_request *r)
{
    if (strcmp(r->name, "root") == 0)
        return -EPERM;
    struct accountk_account copy[ACCOUNT_LIST_MAX];
    memcpy(copy, table, sizeof copy);
    struct accountk_account *a = find(copy, r->name);
    int err = -ENOENT;
    if (a != NULL) {
        memset(a, 0, sizeof *a);
        err = commit(copy, next_uid);
    }
    secure_zero(copy, sizeof copy);
    if (err == 0)
        event(r, SECURITY_EVENT_ACCOUNT, r->name, "account deleted");
    return err;
}

/*
 * RECOVER (only the kernel sends it, once it knows who asks; see
 * accounts_reload). Root gets `secret`; the people whose lines in the
 * damaged file were whole come back with their own passwords (a name or
 * number twice: neither; also after a restart, K427), and the log and
 * the security event say how many came back and how many lines didn't;
 * a new file is written - never over the damaged
 * one: an unreadable file is first kept aside too, and if it can't be,
 * or the new file can't be written, the recovery holds in memory only
 * (root can log in to repair the disk; the next start is locked again).
 */
static int recover(const struct account_svc_request *r)
{
    if (state == STORE_WHOLE)
        return -EALREADY;
    if (strcmp(r->name, "root") != 0 || !accounts_new_password_acceptable(r->secret) ||
        (r->flags != ACCOUNT_REQ_BY_RECOVERY_KEY && r->flags != ACCOUNT_REQ_BY_RESCUE))
        return -EINVAL;
    /* Root's new password first: without random bytes (K470) nothing
     * else may change - not even the damaged file moved aside. */
    struct accountk_account fresh[ACCOUNT_LIST_MAX];
    memset(fresh, 0, sizeof fresh);
    make_root(&fresh[0]);
    int salted = set_password(&fresh[0], r->secret);
    if (salted < 0) {
        secure_zero(fresh, sizeof fresh);
        return salted;
    }
    if (persistent && !kept_aside) {
        int aside = accountk_io->store_set_aside();
        kept_aside = aside > 0 || aside == -ENOENT;    /* (gone meanwhile: out of the way) */
        if (aside == -ENODEV)
            persistent = false;
    }
    size_t n = 1;
    for (size_t i = 0; i < salvaged_count && n < ACCOUNT_LIST_MAX; i++)
        fresh[n++] = salvaged[i];
    /* Never a uid given before (K499): the damaged file's next uid, if
     * its line was whole, or past every uid kept. */
    uint32_t next = salvage_report.next_uid > next_uid ? salvage_report.next_uid : next_uid;
    size_t refused = salvage_report.refused;
    const char *how = r->flags == ACCOUNT_REQ_BY_RESCUE ? "at the rescue console"
                                                         : "with the recovery key";
    enum store_state was = state;
    state = STORE_WHOLE;                /* (commit writes only when whole) */
    bool saved = false;
    if (persistent && kept_aside) {
        int err = commit(fresh, next);
        saved = err == 0 && persistent;
        if (err < 0)
            accountk_log("recovered %s, but the new accounts file can't be written (%s): "
                         "in memory only until the restart", how, error_name(-err));
    }
    if (!saved) {
        if (persistent && !kept_aside)
            accountk_log("recovered %s, but the old accounts file can't be moved aside: "
                         "it is not written over; in memory only until the restart", how);
        persistent = false;
        memcpy(table, fresh, sizeof table);
        next_uid = next_uid_of(table, next);
        publish();
    }
    secure_zero(fresh, sizeof fresh);
    size_t people = salvaged_count;
    secure_zero(salvaged, sizeof salvaged);
    salvaged_count = 0;
    memset(&salvage_report, 0, sizeof salvage_report);
    kept_aside = false;
    throttle_succeeded("root");
    accountk_log("recovered %s (the file was %s): root has a new password, %lu account(s) "
                 "kept from the damaged file, %lu line(s) of it not (broken or twice)%s", how,
                 was == STORE_DAMAGED ? "damaged" : "unreadable", (unsigned long)people,
                 (unsigned long)refused, saved ? "" : " - in memory only");
    event(r, SECURITY_EVENT_RECOVERY, "root",
          "accounts recovered %s: root has a new password, %lu kept, %lu not%s", how,
          (unsigned long)people, (unsigned long)refused, saved ? "" : ", in memory only");
    return 0;
}

void accounts_handle(const struct account_svc_request *r, struct account_svc_answer *out)
{
    out->result = 0;
    out->uid = out->gid = 0;
    out->wait_ms = 0;
    /* The kernel copies strings in NUL-terminated; a name that isn't one
     * can't be any account's. */
    if (memchr(r->name, '\0', sizeof r->name) == NULL ||
        memchr(r->secret, '\0', sizeof r->secret) == NULL ||
        memchr(r->secret2, '\0', sizeof r->secret2) == NULL) {
        out->result = -EINVAL;
        return;
    }
    /* The waits' key before anything that looks up a name's wait (every
     * check, change, set and recovery says whether a name is waiting, or
     * clears its wait). Not ready (K470): "not yet" - the login screen
     * and the console say so, and the same request a moment later passes;
     * nothing was looked at or changed. A delete and a reload need no
     * key. */
    if (r->kind != ACCOUNT_REQ_DELETE && r->kind != ACCOUNT_REQ_RELOAD) {
        int err = throttle_prepare();
        if (err < 0) {
            out->result = err;
            return;
        }
    }
    switch (r->kind) {
    case ACCOUNT_REQ_CHECK:
        out->result = check(r, out, true);
        break;
    case ACCOUNT_REQ_WAIT_MS:
        out->wait_ms = throttle_wait_ms(r->name);
        break;
    case ACCOUNT_REQ_CHANGE:
        out->result = change(r, out);
        out->uid = out->gid = 0;
        break;
    case ACCOUNT_REQ_SET:
        out->result = set(r, r->secret);
        break;
    case ACCOUNT_REQ_CREATE:
        out->result = create(r, out);
        break;
    case ACCOUNT_REQ_DELETE:
        out->result = delete(r);
        break;
    case ACCOUNT_REQ_RELOAD:
        accounts_reload((r->flags & ACCOUNT_REQ_STORE) != 0);
        break;
    case ACCOUNT_REQ_RECOVER:
        out->result = recover(r);
        break;
    default:
        out->result = -EINVAL;
        break;
    }
    keep_waits();
}

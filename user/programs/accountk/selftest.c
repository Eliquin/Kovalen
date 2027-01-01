/*
 * selftest.c - `accountk --selftest`: the file, the passwords, the waits
 * and the rules, with no kernel in the loop. The kernel is replaced by a
 * stand-in (struct accountk_io): a store in memory that can be made to
 * fail, a clock the test moves, and a recorder for every directory and
 * every security-log line accountk sends.
 *
 * The throttle's tests are the kernel's (security_test.c until Foundation
 * 2 item 3), the accounts' tests are the kernel's accounts_test.c, both
 * now asked through requests as the kernel asks them.
 *
 * Exit 0 when everything passed; each failure is one line.
 */
#include "accountk.h"
#include "lib/sha256.h"

static int failures, checks;

#define CHECK(cond, ...)                                                     \
    do {                                                                     \
        checks++;                                                            \
        if (!(cond)) {                                                       \
            failures++;                                                      \
            printf("FAIL %s:%d: ", __FILE__, __LINE__);                      \
            printf(__VA_ARGS__);                                             \
            printf("\n");                                                    \
        }                                                                    \
    } while (0)
#define CHECK_EQ(a, b)                                                       \
    CHECK((int64_t)(a) == (int64_t)(b), "%s = %ld, expected %ld", #a,        \
          (long)(int64_t)(a), (long)(int64_t)(b))

/* ------------------------------------------------------ the stand-in -- */

static char     store[ACCOUNT_SVC_FILE_MAX];
static int64_t  store_size = -ENOENT;   /* or -ENODEV: no system disk     */
static int      store_replace_answer;   /* < 0: the save fails            */
static size_t   store_writes;
static struct account_svc_entry directory[ACCOUNT_SVC_DIRECTORY_MAX];
static size_t   directory_count, publishes;
static uint64_t last_event_request;
static uint32_t last_event_type;
static char     last_event_who[ACCOUNT_NAME_MAX], last_event_text[ACCOUNT_SVC_TEXT_MAX];
static size_t   events;
static uint64_t clock_ms = 1000000;
static uint64_t random_state = 0x9E3779B97F4A7C15ull;

/* The kept-aside copies (STORE_SET_ASIDE), and errors a read gives first. */
static char     aside[ACCOUNT_SVC_FILE_MAX];
static int64_t  aside_size;
static int      asides;                 /* how many were kept aside       */
static int      aside_answer;           /* < 0: keeping aside fails       */
static int      read_errors;            /* this many reads fail first...  */
static int64_t  read_error;             /* ...with this                   */
static uint64_t paused_ms;

static int64_t t_store_read(void *out, size_t size)
{
    if (read_errors > 0) {
        read_errors--;
        return read_error;
    }
    if (store_size < 0)
        return store_size == -ENOENT && asides > 0 ? -ESTALE : store_size;
    if ((size_t)store_size > size)
        return -EFBIG;
    memcpy(out, store, (size_t)store_size);
    return store_size;
}

static int t_store_replace(const void *data, size_t size)
{
    if (store_replace_answer < 0)
        return store_replace_answer;
    if (store_size == -ENODEV)
        return -ENODEV;
    if (size > sizeof store)
        return -EFBIG;
    memcpy(store, data, size);
    store_size = (int64_t)size;
    store_writes++;
    return 0;
}

static int t_store_set_aside(void)
{
    if (aside_answer < 0)
        return aside_answer;
    if (store_size == -ENODEV)
        return -ENODEV;
    if (store_size < 0)
        return -ENOENT;
    memcpy(aside, store, (size_t)store_size);
    aside_size = store_size;
    store_size = -ENOENT;
    return ++asides;
}

/* K427: the damaged file kept aside, read back (aside_read_error < 0:
 * that read fails). */
static int64_t aside_read_error;
static int     aside_reads;

static int64_t t_store_read_aside(void *out, size_t size)
{
    aside_reads++;
    if (aside_read_error < 0)
        return aside_read_error;
    if (store_size == -ENODEV)
        return -ENODEV;
    if (asides == 0)
        return -ENOENT;
    if ((size_t)aside_size > size)
        return -EFBIG;
    memcpy(out, aside, (size_t)aside_size);
    return aside_size;
}

/* K426: what the store holds is accounts.new without accounts (a first
 * save cut before its rename) while `store_unfinished`; settled, it
 * becomes the file (whole) or is kept aside (not: unfinished_asides) -
 * as accounts.damaged-N since K498, so it counts in `asides` too. */
static bool     store_unfinished;
static int      unfinished_asides;
static int      settles;

static int settle_error;                /* 0, or what settle fails with */

static int t_store_settle(bool whole)
{
    settles++;
    if (settle_error != 0)
        return settle_error;
    if (store_size == -ENODEV)
        return -ENODEV;
    if (!store_unfinished)
        return 0;
    store_unfinished = false;
    if (!whole) {
        memcpy(aside, store, (size_t)store_size);   /* accounts.damaged-N (K498) */
        aside_size = store_size;
        store_size = -ENOENT;
        unfinished_asides++;
        asides++;
    }
    return 1;
}

static void t_pause_ms(uint64_t ms)
{
    paused_ms += ms;
    clock_ms += ms;
}

static int t_publish(const struct account_svc_entry *list, size_t count)
{
    if (count > ACCOUNT_SVC_DIRECTORY_MAX)
        return -EINVAL;
    memcpy(directory, list, count * sizeof list[0]);
    directory_count = count;
    publishes++;
    return 0;
}

static void t_event(uint64_t request, uint32_t type, const char *who, const char *text)
{
    last_event_request = request;
    last_event_type = type;
    strlcpy(last_event_who, who, sizeof last_event_who);
    strlcpy(last_event_text, text, sizeof last_event_text);
    events++;
}

static bool random_not_ready;           /* K470: the generator not ready */
static int  random_calls;

static int t_random(void *out, size_t size)
{
    random_calls++;
    if (random_not_ready)
        return -ENOTREADY;
    uint8_t *p = out;
    for (size_t i = 0; i < size; i++) {
        random_state ^= random_state << 13;
        random_state ^= random_state >> 7;
        random_state ^= random_state << 17;
        p[i] = (uint8_t)random_state;
    }
    return 0;
}

static uint64_t t_now_ms(void)
{
    return clock_ms;
}

/* What the kernel keeps for the next accountk (ACCOUNT_SVC_KEEP). */
static uint8_t kept_buf[ACCOUNT_SVC_KEEP_MAX];
static size_t  kept_len;
static int     keeps;

static int t_keep(const void *data, size_t size)
{
    if (size > sizeof kept_buf)
        return -EFBIG;
    memcpy(kept_buf, data, size);
    kept_len = size;
    keeps++;
    return 0;
}

static int64_t t_recall(void *out, size_t size)
{
    if (kept_len > size)
        return -EFBIG;
    memcpy(out, kept_buf, kept_len);
    return (int64_t)kept_len;
}

static const struct accountk_io test_io = {
    .store_read = t_store_read,
    .store_replace = t_store_replace,
    .store_set_aside = t_store_set_aside,
    .store_settle = t_store_settle,
    .store_read_aside = t_store_read_aside,
    .pause_ms = t_pause_ms,
    .publish = t_publish,
    .event = t_event,
    .random = t_random,
    .now_ms = t_now_ms,
    .keep = t_keep,
    .recall = t_recall,
};

/* ------------------------------------------------------- the requests -- */

static uint64_t next_id = 1;
static struct account_svc_answer answer;

static int ask(uint32_t kind, const char *name, const char *secret, const char *secret2)
{
    struct account_svc_request r;
    memset(&r, 0, sizeof r);
    r.id = next_id++;
    r.kind = kind;
    if (name != NULL)
        strlcpy(r.name, name, sizeof r.name);
    if (secret != NULL)
        strlcpy(r.secret, secret, sizeof r.secret);
    if (secret2 != NULL)
        strlcpy(r.secret2, secret2, sizeof r.secret2);
    memset(&answer, 0x5a, sizeof answer);
    answer.id = r.id;
    accounts_handle(&r, &answer);
    return answer.result;
}

static int check(const char *name, const char *password)
{
    return ask(ACCOUNT_REQ_CHECK, name, password, NULL);
}

static const struct account_svc_entry *listed(const char *name)
{
    for (size_t i = 0; i < directory_count; i++)
        if (strcmp(directory[i].name, name) == 0)
            return &directory[i];
    return NULL;
}

static bool store_has(const char *text)
{
    size_t n = strlen(text);
    for (int64_t i = 0; store_size > 0 && i + (int64_t)n <= store_size; i++)
        if (memcmp(store + i, text, n) == 0)
            return true;
    return false;
}

/* A fresh accountk: test mode (2 rounds, no waits), a system disk. */
static void start(uint32_t extra)
{
    store_size = -ENOENT;
    store_replace_answer = 0;
    store_writes = 0;
    asides = 0;
    aside_answer = 0;
    read_errors = 0;
    kept_len = 0;                       /* a new boot: nothing kept */
    store_unfinished = false;
    unfinished_asides = 0;
    aside_read_error = 0;
    aside_reads = 0;
    keeps = 0;
    throttle_reset();
    accounts_start(ACCOUNT_SVC_BOOT_TEST | ACCOUNT_SVC_BOOT_STORE | extra);
}

/* ---------------------------------------------------------- accounts -- */

static void test_names(void)
{
    CHECK(accounts_name_valid("alice"), "alice");
    CHECK(accounts_name_valid("_svc"), "_svc");
    CHECK(accounts_name_valid("bob-2"), "bob-2");
    CHECK(accounts_name_valid("a234567890123456789012345678901"), "31 characters");
    CHECK(!accounts_name_valid("a2345678901234567890123456789012"), "32 characters");
    CHECK(!accounts_name_valid(""), "empty");
    CHECK(!accounts_name_valid("Alice"), "upper case");
    CHECK(!accounts_name_valid("1alice"), "starts with a digit");
    CHECK(!accounts_name_valid("al ice"), "space");
    CHECK(!accounts_name_valid("al/ice"), "slash");
    CHECK(!accounts_name_valid("alice.old"), "how retired homes are named");
    CHECK(!accounts_name_valid(".."), "..");
    CHECK(!accounts_name_valid("root"), "root");
    CHECK(!accounts_name_valid("nobody"), "nobody");
    CHECK(!accounts_name_valid("login"), "login");
    CHECK(!accounts_name_valid("netk"), "a service account's name");
    CHECK(!accounts_name_valid("accountk") && !accounts_name_valid("securityk"),
          "the services' own accounts' names");

    CHECK(accounts_password_valid("x"), "one character");
    CHECK(!accounts_password_valid(""), "no password");
    CHECK(!accounts_password_valid("tab\there"), "a control character");
    CHECK(!accounts_new_password_acceptable("toor"), "the built-in one as a new one");
    CHECK(!accounts_new_password_acceptable("abc"), "shorter than the minimum");
    /* K1435: 8 characters (not bytes), not one of the most common. */
    CHECK(!accounts_new_password_acceptable("abcd"), "the old minimum");
    CHECK(!accounts_new_password_acceptable("abcdefg"), "7 characters");
    CHECK(accounts_new_password_acceptable("abcdefgh x"), "8 or more");
    CHECK(!accounts_new_password_acceptable("\xC5\xBC\xC3\xB3\xC5\x82wiak"),
          "7 characters in 10 bytes");
    CHECK(accounts_new_password_acceptable("\xC5\xBC\xC3\xB3\xC5\x82wiaki"), "8 characters");
    CHECK(!accounts_new_password_acceptable("password") &&
          !accounts_new_password_acceptable("PASSWORD") &&
          !accounts_new_password_acceptable("12345678") &&
          !accounts_new_password_acceptable("123456789") &&
          !accounts_new_password_acceptable("qwertyuiop") &&
          !accounts_new_password_acceptable("11111111") &&
          !accounts_new_password_acceptable("00000000") &&
          !accounts_new_password_acceptable("ILoveYou") &&
          !accounts_new_password_acceptable("kovalen1"), "the most common ones, any case");
    CHECK(accounts_new_password_acceptable("password 2"), "not on the list");
}

/* K1435: the rule holds for every new password accountk is given -
 * create, set and change alike, whoever asks (the kernel checks first;
 * this is the check that holds) - while a password already in the file
 * stays valid until its next change, and root may still be given the
 * built-in one back (it must be changed at the next login). */
static void test_new_passwords_follow_the_rule(void)
{
    start(0);
    static struct accountk_account list[ACCOUNT_LIST_MAX];
    memset(list, 0, sizeof list);
    list[0].used = true;
    list[0].default_password = true;
    strlcpy(list[0].name, "root", sizeof list[0].name);
    struct accountk_account *a = &list[1];
    a->used = true;
    strlcpy(a->name, "ktshort", sizeof a->name);
    a->uid = a->gid = 1003;
    a->iterations = 2;
    for (size_t i = 0; i < sizeof a->salt; i++)
        a->salt[i] = (uint8_t)(i * 5 + 3);
    CHECK(pbkdf2_sha256("abcd", 4, a->salt, sizeof a->salt, 2, a->hash, sizeof a->hash) == 0,
          "an old 4-character password's hash");
    store_size = (int64_t)accounts_format(list, 1004, store, sizeof store);
    accounts_start(ACCOUNT_SVC_BOOT_TEST | ACCOUNT_SVC_BOOT_STORE);
    CHECK_EQ(check("ktshort", "abcd"), 0);             /* still valid */
    CHECK_EQ(ask(ACCOUNT_REQ_CHANGE, "ktshort", "abcd", "abcdefg"), -EINVAL);
    CHECK_EQ(ask(ACCOUNT_REQ_CHANGE, "ktshort", "abcd", "Password"), -EINVAL);
    CHECK_EQ(check("ktshort", "abcd"), 0);             /* nothing changed */
    CHECK_EQ(ask(ACCOUNT_REQ_SET, "ktshort", "short", NULL), -EINVAL);
    CHECK_EQ(ask(ACCOUNT_REQ_SET, "ktshort", "12345678", NULL), -EINVAL);
    CHECK_EQ(ask(ACCOUNT_REQ_SET, "ktshort", "toor", NULL), -EINVAL);  /* not root */
    CHECK_EQ(ask(ACCOUNT_REQ_CREATE, "ktnew", "short", NULL), -EINVAL);
    CHECK_EQ(ask(ACCOUNT_REQ_CREATE, "ktnew", "iloveyou", NULL), -EINVAL);
    CHECK(listed("ktnew") == NULL, "no account made");
    CHECK_EQ(ask(ACCOUNT_REQ_CREATE, "ktnew", "a long one", NULL), 0);
    CHECK_EQ(ask(ACCOUNT_REQ_CHANGE, "ktshort", "abcd", "abcd efgh"), 0);
    CHECK_EQ(check("ktshort", "abcd"), -EACCES);
    CHECK_EQ(check("ktshort", "abcd efgh"), 0);
    CHECK_EQ(ask(ACCOUNT_REQ_SET, "root", ACCOUNTK_DEFAULT_ROOT_PASSWORD, NULL), 0);
    const struct account_svc_entry *root = listed("root");
    CHECK(root != NULL && (root->flags & ACCOUNT_ENTRY_MUST_CHANGE), "toor back: must change");
}

static void test_root_and_the_directory(void)
{
    start(0);
    CHECK_EQ(check("root", "toor"), 0);
    CHECK_EQ(answer.uid, 0);
    CHECK_EQ(answer.gid, 0);
    CHECK_EQ(check("root", "toorx"), -EACCES);
    CHECK_EQ(check("root", "too"), -EACCES);
    CHECK_EQ(check("root", ""), -EACCES);
    CHECK_EQ(check("root", "TOOR"), -EACCES);
    CHECK(answer.uid == 0 && answer.gid == 0, "no identity with a wrong password");

    /* The directory: root (with the built-in password, which must be
     * changed) and the service accounts, never able to log in. */
    const struct account_svc_entry *root = listed("root");
    CHECK(root != NULL, "root is in the directory");
    if (root != NULL)
        CHECK(root->flags == (ACCOUNT_ENTRY_DEFAULT_PASSWORD | ACCOUNT_ENTRY_MUST_CHANGE),
              "root's flags %#x", root->flags);
    const struct account_svc_entry *netk = listed("netk");
    CHECK(netk != NULL && netk->uid == 100 && netk->gid == 100 &&
          netk->flags == ACCOUNT_ENTRY_SERVICE, "netk is service account 100");
    const struct account_svc_entry *ak = listed("accountk"), *sk = listed("securityk");
    CHECK(ak != NULL && ak->uid == 101 && ak->flags == ACCOUNT_ENTRY_SERVICE &&
          sk != NULL && sk->uid == 102 && sk->flags == ACCOUNT_ENTRY_SERVICE,
          "accountk is 101, securityk 102");
    CHECK_EQ(check("securityk", ""), -EACCES);
    CHECK_EQ(check("netk", ""), -EACCES);
    CHECK_EQ(check("netk", "netk"), -EACCES);
    CHECK_EQ(check("nobody", ""), -EACCES);
    CHECK(store_has("root:0:0:default::"), "a new disk gets the accounts in memory");

    /* test-keep-default-password: no change is asked for. */
    start(ACCOUNT_SVC_BOOT_KEEP_DEFAULT);
    root = listed("root");
    CHECK(root != NULL && root->flags == ACCOUNT_ENTRY_DEFAULT_PASSWORD,
          "keep-default: root need not change it");
}

static void test_create_check_change_delete(void)
{
    start(0);
    size_t before = directory_count;
    CHECK_EQ(ask(ACCOUNT_REQ_CREATE, "ktalice", "wonder land", NULL), 0);
    uint32_t alice = answer.uid;
    CHECK_EQ(last_event_type, SECURITY_EVENT_ACCOUNT);
    CHECK(strcmp(last_event_who, "ktalice") == 0 && strstr(last_event_text, "account created"),
          "the creation is in the security log: %s", last_event_text);
    CHECK_EQ(last_event_request, next_id - 1);
    CHECK_EQ(ask(ACCOUNT_REQ_CREATE, "ktbob", "builder secret", NULL), 0);
    uint32_t bob = answer.uid;
    CHECK(alice >= ACCOUNT_SVC_PEOPLE_FIRST && alice <= ACCOUNT_SVC_PEOPLE_LAST, "alice's uid %u",
          alice);
    CHECK(bob != alice, "two numbers");
    CHECK_EQ(directory_count, before + 2);
    CHECK_EQ(ask(ACCOUNT_REQ_CREATE, "ktalice", "again secret", NULL), -EEXIST);
    CHECK_EQ(ask(ACCOUNT_REQ_CREATE, "Bad Name", "x secret", NULL), -EINVAL);
    CHECK_EQ(ask(ACCOUNT_REQ_CREATE, "ktcarol", "", NULL), -EINVAL);
    CHECK_EQ(ask(ACCOUNT_REQ_CREATE, "ktcarol", "tab\there", NULL), -EINVAL);
    CHECK_EQ(ask(ACCOUNT_REQ_CREATE, "netk", "service secret", NULL), -EINVAL);
    const struct account_svc_entry *e = listed("ktalice");
    CHECK(e != NULL && e->uid == alice && e->gid == alice && e->flags == 0,
          "each its own group, of the same number");

    CHECK_EQ(check("ktalice", "wonder land"), 0);
    CHECK_EQ(answer.uid, alice);
    CHECK_EQ(answer.gid, alice);
    CHECK_EQ(check("ktalice", "wonder lane"), -EACCES);
    CHECK_EQ(check("ktalice", "builder secret"), -EACCES);
    CHECK(strcmp(last_event_who, "ktalice") == 0, "a wrong password is logged");
    CHECK_EQ(check("nosuchuser", "builder secret"), -EACCES);
    CHECK(strcmp(last_event_who, "(unknown name)") == 0,
          "an unknown name is not written down: %s", last_event_who);

    /* Setting (root's `passwd NAME`): the old one goes. */
    CHECK_EQ(ask(ACCOUNT_REQ_SET, "ktalice", "rabbit secret", NULL), 0);
    CHECK_EQ(last_event_type, SECURITY_EVENT_PASSWORD_CHANGED);
    CHECK_EQ(check("ktalice", "wonder land"), -EACCES);
    CHECK_EQ(check("ktalice", "rabbit secret"), 0);
    CHECK_EQ(ask(ACCOUNT_REQ_SET, "nosuchuser", "x secret", NULL), -ENOENT);

    /* Changing (one's own `passwd`): the old one first, and a good new one. */
    CHECK_EQ(ask(ACCOUNT_REQ_CHANGE, "ktalice", "wrong", "hatter secret"), -EACCES);
    CHECK_EQ(ask(ACCOUNT_REQ_CHANGE, "ktalice", "rabbit secret", "toor"), -EINVAL);
    CHECK_EQ(ask(ACCOUNT_REQ_CHANGE, "ktalice", "rabbit secret", "abc"), -EINVAL);
    CHECK_EQ(ask(ACCOUNT_REQ_CHANGE, "ktalice", "rabbit secret", "hatter secret"), 0);
    CHECK(answer.uid == 0 && answer.gid == 0, "a change grants no identity");
    CHECK_EQ(check("ktalice", "rabbit secret"), -EACCES);
    CHECK_EQ(check("ktalice", "hatter secret"), 0);

    /* Root's own: then it need not be changed any more. */
    CHECK_EQ(ask(ACCOUNT_REQ_CHANGE, "root", "toor", "s3cret secret"), 0);
    const struct account_svc_entry *root = listed("root");
    CHECK(root != NULL && root->flags == 0, "root's flags after the change");
    CHECK_EQ(check("root", "toor"), -EACCES);
    CHECK_EQ(check("root", "s3cret secret"), 0);

    CHECK_EQ(ask(ACCOUNT_REQ_DELETE, "root", NULL, NULL), -EPERM);
    CHECK_EQ(ask(ACCOUNT_REQ_DELETE, "netk", NULL, NULL), -ENOENT);
    CHECK_EQ(ask(ACCOUNT_REQ_DELETE, "ktalice", NULL, NULL), 0);
    CHECK(strstr(last_event_text, "account deleted") != NULL, "%s", last_event_text);
    CHECK_EQ(ask(ACCOUNT_REQ_DELETE, "ktalice", NULL, NULL), -ENOENT);
    CHECK(listed("ktalice") == NULL, "gone from the directory");
    CHECK_EQ(check("ktalice", "hatter secret"), -EACCES);
    CHECK_EQ(ask(ACCOUNT_REQ_DELETE, "ktbob", NULL, NULL), 0);
    CHECK_EQ(directory_count, before);

    /* A new account after a deleted one doesn't get a number in use. */
    CHECK_EQ(ask(ACCOUNT_REQ_CREATE, "ktcarol", "x secret", NULL), 0);
    CHECK(answer.uid >= ACCOUNT_SVC_PEOPLE_FIRST, "carol's uid");
}

static void test_the_store(void)
{
    start(0);
    CHECK_EQ(ask(ACCOUNT_REQ_CREATE, "ktcarol", "persist me", NULL), 0);
    uint32_t uid = answer.uid;
    CHECK(store_has("ktcarol:"), "the account is in the file");
    CHECK(!store_has("persist me"), "the file holds no password, only its hash");

    /* Read back by a restarted accountk (the file stays). */
    accounts_start(ACCOUNT_SVC_BOOT_TEST | ACCOUNT_SVC_BOOT_STORE);
    const struct account_svc_entry *e = listed("ktcarol");
    CHECK(e != NULL && e->uid == uid, "read back after a restart");
    CHECK_EQ(check("ktcarol", "persist me"), 0);

    /* A change that can't be saved doesn't happen. */
    size_t writes = store_writes;
    store_replace_answer = -EIO;
    CHECK_EQ(ask(ACCOUNT_REQ_SET, "ktcarol", "other secret", NULL), -EIO);
    CHECK_EQ(ask(ACCOUNT_REQ_CREATE, "ktdave", "x secret", NULL), -EIO);
    CHECK_EQ(ask(ACCOUNT_REQ_DELETE, "ktcarol", NULL, NULL), -EIO);
    store_replace_answer = 0;
    CHECK_EQ(store_writes, writes);
    CHECK_EQ(check("ktcarol", "persist me"), 0);
    CHECK(listed("ktdave") == NULL && listed("ktcarol") != NULL, "nothing changed");

    /* (A damaged file: test_fail_closed.) The disk goes: memory only,
     * and changes still work. */
    store_size = -ENODEV;
    accounts_reload(true);
    CHECK_EQ(ask(ACCOUNT_REQ_CREATE, "ktdave", "x secret", NULL), 0);
    CHECK(listed("ktdave") != NULL, "memory only");
}

/* Audit 16 M4: a hash with fewer rounds than new ones get (an older
 * accountk's) still opens its account, and is made again with today's
 * rounds at the next right password - a wrong one, or a store that
 * can't save, leaves it as it was and the login still works. */
static void test_old_hashes_are_made_stronger(void)
{
    start(0);
    static struct accountk_account list[ACCOUNT_LIST_MAX];
    memset(list, 0, sizeof list);
    list[0].used = true;
    list[0].default_password = true;
    strlcpy(list[0].name, "root", sizeof list[0].name);
    struct accountk_account *a = &list[1];
    a->used = true;
    strlcpy(a->name, "ktold", sizeof a->name);
    a->uid = a->gid = 1003;
    a->iterations = 1;                  /* fewer than test mode's 2 */
    for (size_t i = 0; i < sizeof a->salt; i++)
        a->salt[i] = (uint8_t)(i * 7 + 1);
    CHECK(pbkdf2_sha256("old secret", 10, a->salt, sizeof a->salt, 1, a->hash,
                        sizeof a->hash) == 0, "the old hash");
    store_size = (int64_t)accounts_format(list, 1004, store, sizeof store);
    accounts_start(ACCOUNT_SVC_BOOT_TEST | ACCOUNT_SVC_BOOT_STORE);
    CHECK(store_has("ktold:1003:1003:1:"), "stored at 1 round");

    size_t writes = store_writes;
    CHECK_EQ(check("ktold", "wrong one"), -EACCES);
    CHECK(store_has("ktold:1003:1003:1:") && store_writes == writes,
          "a wrong password changes nothing");
    store_replace_answer = -EIO;
    CHECK_EQ(check("ktold", "old secret"), 0);
    store_replace_answer = 0;
    CHECK(store_has("ktold:1003:1003:1:"), "a store that can't save: the old hash stays");
    CHECK_EQ(check("ktold", "old secret"), 0);
    CHECK(store_has("ktold:1003:1003:2:") && !store_has("ktold:1003:1003:1:"),
          "the right password: made again with today's rounds");
    writes = store_writes;
    CHECK_EQ(check("ktold", "old secret"), 0);
    CHECK_EQ(store_writes, writes);     /* once is enough */
    accounts_start(ACCOUNT_SVC_BOOT_TEST | ACCOUNT_SVC_BOOT_STORE);
    CHECK_EQ(check("ktold", "old secret"), 0);
    CHECK_EQ(check("ktold", "wrong one"), -EACCES);
    secure_zero(list, sizeof list);
}

/* Audit 16 L5: the disk the accounts were kept on goes away - a change is
 * refused (-ENODEV), never answered done in memory only; the old password
 * still works. */
static void test_a_disk_that_went_refuses_changes(void)
{
    start(0);
    CHECK_EQ(ask(ACCOUNT_REQ_CREATE, "ktcarol", "leaked one", NULL), 0);
    store_size = -ENODEV;
    CHECK_EQ(ask(ACCOUNT_REQ_SET, "ktcarol", "a new one", NULL), -ENODEV);
    CHECK_EQ(ask(ACCOUNT_REQ_CREATE, "ktdave", "x secret", NULL), -ENODEV);
    CHECK_EQ(check("ktcarol", "leaked one"), 0);
    CHECK_EQ(check("ktcarol", "a new one"), -EACCES);
    CHECK(listed("ktdave") == NULL, "nothing changed");
    store_size = -ENOENT;
}

/* Audit 16 L6: root set back to the built-in password is stored as the
 * built-in one, so it must be changed again. */
static void test_root_set_to_the_built_in_password_must_change(void)
{
    start(0);
    CHECK_EQ(ask(ACCOUNT_REQ_SET, "root", "a real one", NULL), 0);
    const struct account_svc_entry *root = listed("root");
    CHECK(root != NULL && !(root->flags & ACCOUNT_ENTRY_MUST_CHANGE), "changed");
    CHECK_EQ(ask(ACCOUNT_REQ_SET, "root", ACCOUNTK_DEFAULT_ROOT_PASSWORD, NULL), 0);
    root = listed("root");
    CHECK(root != NULL && (root->flags & ACCOUNT_ENTRY_MUST_CHANGE) &&
          (root->flags & ACCOUNT_ENTRY_DEFAULT_PASSWORD), "the built-in one: must change");
    CHECK(store_has("root:0:0:default::"), "saved as the built-in one");
    CHECK_EQ(check("root", ACCOUNTK_DEFAULT_ROOT_PASSWORD), 0);
    CHECK_EQ(check("root", "a real one"), -EACCES);
}

/* K1022: a system disk that takes no writes (the kernel's store calls
 * answer -EROFS). The accounts stay in memory, usable and unlocked, and
 * every change is refused - never taken as done like "no disk". */
static void test_a_disk_that_takes_no_writes(void)
{
    start(0);
    CHECK_EQ(ask(ACCOUNT_REQ_CREATE, "ktcarol", "kept here", NULL), 0);
    store_size = -EROFS;
    store_replace_answer = -EROFS;
    accounts_reload(true);
    CHECK_EQ(check("ktcarol", "kept here"), 0);
    CHECK(listed("root") != NULL && listed("ktcarol") != NULL, "not locked");
    CHECK_EQ(ask(ACCOUNT_REQ_SET, "ktcarol", "other one", NULL), -EROFS);
    CHECK_EQ(ask(ACCOUNT_REQ_CREATE, "ktdave", "x secret", NULL), -EROFS);
    CHECK_EQ(check("ktcarol", "kept here"), 0);
    CHECK(listed("ktdave") == NULL, "nothing changed");
    store_replace_answer = 0;
    store_size = -ENOENT;
}

static void test_reset_root(void)
{
    start(0);
    CHECK_EQ(ask(ACCOUNT_REQ_CHANGE, "root", "toor", "forgotten"), 0);
    accounts_start(ACCOUNT_SVC_BOOT_TEST | ACCOUNT_SVC_BOOT_STORE | ACCOUNT_SVC_BOOT_RESET_ROOT);
    CHECK_EQ(check("root", "toor"), 0);
    CHECK_EQ(check("root", "forgotten"), -EACCES);
    CHECK(store_has("root:0:0:default::"), "the reset is saved");
    const struct account_svc_entry *root = listed("root");
    CHECK(root != NULL && (root->flags & ACCOUNT_ENTRY_MUST_CHANGE), "and must be changed");
}

/* K499: a uid is never given twice. Deleting the newest account and
 * making one of its name gives another uid (so a login whose password
 * was checked for the old one is refused at the kernel's commit), after
 * a restart too; an older file without the next-uid line starts from
 * its highest uid + 1; and when the numbers are used up, no account. */
static void test_uids_are_never_given_twice(void)
{
    start(0);
    CHECK_EQ(ask(ACCOUNT_REQ_CREATE, "ktuida", "one secret", NULL), 0);
    CHECK_EQ(ask(ACCOUNT_REQ_CREATE, "ktuidb", "two secret", NULL), 0);
    uint32_t b = answer.uid;
    CHECK_EQ(ask(ACCOUNT_REQ_DELETE, "ktuidb", NULL, NULL), 0);
    CHECK_EQ(ask(ACCOUNT_REQ_CREATE, "ktuidb", "again secret", NULL), 0);
    uint32_t b2 = answer.uid;
    CHECK(b2 > b, "made again, ktuidb gets a new uid (%u, was %u)", b2, b);
    char line[32];
    snprintf(line, sizeof line, "# next-uid %u\n", b2 + 1);
    CHECK(store_has(line), "the file keeps the next uid");
    /* A restart reads it: deleted again, then made again, still new. */
    CHECK_EQ(ask(ACCOUNT_REQ_DELETE, "ktuidb", NULL, NULL), 0);
    accounts_start(ACCOUNT_SVC_BOOT_TEST | ACCOUNT_SVC_BOOT_STORE);
    CHECK_EQ(ask(ACCOUNT_REQ_CREATE, "ktuidb", "third secret", NULL), 0);
    CHECK(answer.uid == b2 + 1, "after a restart, %u (not %u again)", answer.uid, b2);

    /* An older file (no next-uid line) is read; the next is highest + 1. */
    static const char old[] =
        "root:0:0:default::\n"
        "alice:1004:1004:1:00000000000000000000000000000000:"
        "0000000000000000000000000000000000000000000000000000000000000000\n";
    start(0);
    memcpy(store, old, sizeof old - 1);
    store_size = (int64_t)(sizeof old - 1);
    accounts_reload(true);
    CHECK(listed("alice") != NULL, "an older file is read");
    CHECK_EQ(ask(ACCOUNT_REQ_CREATE, "ktuidc", "x secret", NULL), 0);
    CHECK_EQ(answer.uid, 1005u);
    CHECK(store_has("# next-uid 1006\n"), "and the line is written from then on");

    /* The numbers used up: -ENOSPC, nothing written. */
    static const char full[] = "# next-uid 65534\nroot:0:0:default::\n";
    start(0);
    memcpy(store, full, sizeof full - 1);
    store_size = (int64_t)(sizeof full - 1);
    accounts_reload(true);
    size_t writes = store_writes;
    CHECK_EQ(ask(ACCOUNT_REQ_CREATE, "ktuidd", "x secret", NULL), -ENOSPC);
    CHECK_EQ(store_writes, writes);
    static const char last[] = "# next-uid 65533\nroot:0:0:default::\n";
    memcpy(store, last, sizeof last - 1);
    store_size = (int64_t)(sizeof last - 1);
    accounts_reload(true);
    CHECK_EQ(ask(ACCOUNT_REQ_CREATE, "ktuidd", "x secret", NULL), 0);
    CHECK_EQ(answer.uid, 65533u);
    CHECK_EQ(ask(ACCOUNT_REQ_DELETE, "ktuidd", NULL, NULL), 0);
    CHECK_EQ(ask(ACCOUNT_REQ_CREATE, "ktuidd", "x secret", NULL), -ENOSPC);
}

static const char *const bad_files[] = {
    "",                                                 /* no root            */
    "root:0:0:default::\nroot:0:0:default::\n",         /* twice              */
    "root:1:0:default::\n",                             /* root isn't 0       */
    "root:0:0:default::\nalice:0:0:default::\n",        /* 0 isn't root       */
    "root:0:0:default::\nalice:100:100:1:00000000000000000000000000000000:"
    "0000000000000000000000000000000000000000000000000000000000000000\n",  /* a service uid */
    "root:0:0:default::\nalice:1000:1001:1:00000000000000000000000000000000:"
    "0000000000000000000000000000000000000000000000000000000000000000\n",  /* gid != uid */
    "root:0:0:default::\nalice:1000:1000:default::\n",  /* only root has it  */
    "root:0:0:default::\nalice:1000:1000:1:0000:00\n",  /* short salt/hash   */
    "root:0:0:default::\nalice:1000:1000:0:00000000000000000000000000000000:"
    "0000000000000000000000000000000000000000000000000000000000000000\n",  /* 0 rounds */
    "root:0:0:default::\nAlice:1000:1000:1:00000000000000000000000000000000:"
    "0000000000000000000000000000000000000000000000000000000000000000\n",  /* a bad name */
    "root:0:0:default::\nnetk:1000:1000:1:00000000000000000000000000000000:"
    "0000000000000000000000000000000000000000000000000000000000000000\n",  /* a service name */
    "root:0:0:default::x\n",                            /* seven fields       */
    "root:0:0:default:\n",                              /* five               */
    "root:0:0:default::\nbob:99999999999:1:1:x:y\n",    /* a number too big   */
    "# next-uid 999\nroot:0:0:default::\n",             /* K499: not a person's */
    "# next-uid 65535\nroot:0:0:default::\n",           /* past the last + 1  */
    "# next-uid \nroot:0:0:default::\n",                /* no number          */
    "# next-uid 1000x\nroot:0:0:default::\n",           /* not a number       */
    "# next-uid 1000\n# next-uid 1001\nroot:0:0:default::\n",   /* twice    */
};

static void test_the_file_is_read_strictly(void)
{
    static struct accountk_account list[ACCOUNT_LIST_MAX];
    for (size_t i = 0; i < sizeof bad_files / sizeof bad_files[0]; i++)
        CHECK_EQ(accounts_parse(bad_files[i], strlen(bad_files[i]), list, NULL), -EINVAL);
    static const char nul[] = "root:0:0:\0default::\n";
    CHECK_EQ(accounts_parse(nul, sizeof nul - 1, list, NULL), -EINVAL);

    /* What accountk writes it reads back, the same. */
    start(0);
    ask(ACCOUNT_REQ_CREATE, "ktalice", "one secret", NULL);
    ask(ACCOUNT_REQ_CREATE, "ktbob", "two secret", NULL);
    uint32_t next = 0;
    CHECK_EQ(accounts_parse(store, (size_t)store_size, list, &next), 0);
    static char again[ACCOUNT_SVC_FILE_MAX];
    size_t n = accounts_format(list, next, again, sizeof again);
    CHECK(n == (size_t)store_size && memcmp(again, store, n) == 0, "format(parse(file)) = file");
    /* K426: only a whole file ends with the end line; a prefix that ends
     * between two lines still parses. */
    CHECK(accounts_complete(store, (size_t)store_size), "a written file is complete");
    const char *bob = strstr(store, "ktbob:");
    if (bob != NULL) {
        size_t prefix = (size_t)(bob - store);
        CHECK_EQ(accounts_parse(store, prefix, list, NULL), 0);
        CHECK(!accounts_complete(store, prefix), "a prefix between two lines is not complete");
    }
    CHECK(!accounts_complete(store, (size_t)store_size - 1), "nor one byte short");
    static const char crlf[] = "# comment\r\n\r\nroot:0:0:default::\r\n";
    CHECK_EQ(accounts_parse(crlf, sizeof crlf - 1, list, NULL), 0);

    /* A full table: no more. */
    start(0);
    int made = 0;
    for (int i = 0; i < ACCOUNT_LIST_MAX + 2; i++) {
        char name[16];
        snprintf(name, sizeof name, "ktfull%d", i);
        if (ask(ACCOUNT_REQ_CREATE, name, "x secret", NULL) == 0)
            made++;
        else
            CHECK_EQ(answer.result, -ENOSPC);
    }
    CHECK_EQ(made, ACCOUNT_LIST_MAX - 1);
}

static void test_requests_from_a_broken_kernel(void)
{
    start(0);
    struct account_svc_request r;
    memset(&r, 'a', sizeof r);          /* no NUL anywhere */
    r.id = 77;
    r.kind = ACCOUNT_REQ_CHECK;
    accounts_handle(&r, &answer);
    CHECK_EQ(answer.result, -EINVAL);
    memset(&r, 0, sizeof r);
    r.kind = 99;
    accounts_handle(&r, &answer);
    CHECK_EQ(answer.result, -EINVAL);
    CHECK_EQ(ask(ACCOUNT_REQ_CHECK, "", "", NULL), -EACCES);
}

/* K470: the kernel's random generator not ready (no processor source
 * Kovalen counts on, early in a boot). Every request that needs fresh
 * bytes - the waits' key for a check, a new password's salt - answers
 * -ENOTREADY ("not yet") and changes nothing; once it is ready, the same
 * requests pass. accountk itself keeps running. */
static void test_not_ready_is_not_yet(void)
{
    start(0);
    CHECK_EQ(ask(ACCOUNT_REQ_CREATE, "ktready", "first one", NULL), 0);
    size_t before = directory_count;
    int writes = store_writes;
    throttle_reset();                   /* a new accountk: no waits' key yet */
    random_not_ready = true;
    random_calls = 0;
    CHECK_EQ(check("ktready", "first one"), -ENOTREADY);
    CHECK_EQ(check("root", "toor"), -ENOTREADY);
    CHECK_EQ(ask(ACCOUNT_REQ_WAIT_MS, "ktready", NULL, NULL), -ENOTREADY);
    CHECK_EQ(answer.wait_ms, 0);
    CHECK_EQ(ask(ACCOUNT_REQ_CREATE, "ktlater", "second one", NULL), -ENOTREADY);
    CHECK(random_calls > 0, "the generator was asked");
    /* The key comes; a salt still can't: the password stays as it was. */
    random_not_ready = false;
    CHECK_EQ(throttle_prepare(), 0);
    random_not_ready = true;
    CHECK_EQ(check("ktready", "first one"), 0);
    CHECK_EQ(ask(ACCOUNT_REQ_SET, "ktready", "new one secret", NULL), -ENOTREADY);
    CHECK_EQ(ask(ACCOUNT_REQ_CHANGE, "ktready", "first one", "new one secret"), -ENOTREADY);
    CHECK_EQ(ask(ACCOUNT_REQ_CREATE, "ktlater", "second one", NULL), -ENOTREADY);
    CHECK_EQ(ask(ACCOUNT_REQ_CHANGE, "root", "toor", "s3cret secret"), -ENOTREADY);
    CHECK(listed("ktlater") == NULL, "nothing made");
    CHECK_EQ(directory_count, before);
    CHECK_EQ(store_writes, writes);
    CHECK_EQ(check("ktready", "first one"), 0);
    CHECK_EQ(check("ktready", "new one secret"), -EACCES);
    const struct account_svc_entry *root = listed("root");
    CHECK(root != NULL && (root->flags & ACCOUNT_ENTRY_DEFAULT_PASSWORD),
          "root keeps the built-in password");
    /* A delete needs no random bytes. */
    CHECK_EQ(ask(ACCOUNT_REQ_DELETE, "ktready", NULL, NULL), 0);
    /* Ready: the same requests pass. */
    random_not_ready = false;
    CHECK_EQ(ask(ACCOUNT_REQ_CREATE, "ktlater", "second one", NULL), 0);
    CHECK_EQ(check("ktlater", "second one"), 0);
}

/* ---------------------------------------------------------- throttle -- */

static void throttle_on(uint64_t now)
{
    start(0);
    throttle_enable(true);
    throttle_reset();
    CHECK_EQ(throttle_prepare(), 0);    /* the waits' key, as a request makes it */
    clock_ms = now;
}

static void test_waits_grow_up_to_30_s(void)
{
    throttle_on(10000000);
    const char *name = "ktthrottle";
    CHECK_EQ(throttle_wait_ms(name), 0);
    static const uint64_t schedule[] = { 1000, 2000, 4000, 8000, 16000, 30000, 30000, 30000 };
    for (size_t i = 0; i < sizeof schedule / sizeof schedule[0]; i++) {
        CHECK_EQ(throttle_failed(name), schedule[i]);
        CHECK_EQ(throttle_wait_ms(name), schedule[i]);
        clock_ms += schedule[i] / 2;
        CHECK_EQ(throttle_wait_ms(name), schedule[i] - schedule[i] / 2);
        clock_ms += schedule[i] - schedule[i] / 2;
        CHECK_EQ(throttle_wait_ms(name), 0);
    }
    CHECK(THROTTLE_MAX_MS <= 30000, "never locked out for longer");

    throttle_succeeded(name);           /* the right password: again from 1 s */
    CHECK_EQ(throttle_failed(name), 1000);

    clock_ms += 1000;                   /* forgotten after a long quiet time */
    for (int i = 0; i < 4; i++) {
        throttle_failed(name);
        clock_ms += THROTTLE_MAX_MS;
    }
    clock_ms += THROTTLE_FORGET_MS;
    CHECK_EQ(throttle_failed(name), 1000);
}

/* Through the requests: a try during the wait is not even looked at. */
static void test_the_check_keeps_the_wait(void)
{
    throttle_on(20000000);
    ask(ACCOUNT_REQ_CREATE, "ktwait", "right secret", NULL);
    CHECK_EQ(check("ktwait", "wrong"), -EACCES);
    CHECK(strstr(last_event_text, "next try in 1 s") != NULL, "%s", last_event_text);
    CHECK_EQ(check("ktwait", "right secret"), -EAGAIN);
    CHECK_EQ(answer.wait_ms, 1000);
    CHECK(answer.uid == 0, "no identity");
    CHECK_EQ(ask(ACCOUNT_REQ_WAIT_MS, "ktwait", NULL, NULL), 0);
    CHECK_EQ(answer.wait_ms, 1000);
    clock_ms += 1000;
    CHECK_EQ(check("ktwait", "right secret"), 0);
    CHECK_EQ(check("ktwait", "wrong"), -EACCES);
    CHECK_EQ(answer.wait_ms, 0);
    clock_ms += 1000;
    /* An unknown name waits the same: the waits say nothing of who exists. */
    CHECK_EQ(check("ktnobody", "x secret"), -EACCES);
    CHECK_EQ(check("ktnobody", "x secret"), -EAGAIN);
    CHECK_EQ(answer.wait_ms, 1000);
    /* A change asks for the old password: it waits too. */
    CHECK_EQ(ask(ACCOUNT_REQ_CHANGE, "ktwait", "wrong", "newone secret"), -EACCES);
    CHECK_EQ(ask(ACCOUNT_REQ_CHANGE, "ktwait", "right secret", "newone secret"), -EAGAIN);
}

/* K142: crashing or restarting accountk must not clear a wait. */
static void test_a_restart_keeps_the_waits(void)
{
    throttle_on(40000000);
    ask(ACCOUNT_REQ_CREATE, "ktkeep", "right secret", NULL);
    keeps = 0;
    CHECK_EQ(check("root", "guess1"), -EACCES);
    CHECK(keeps == 1 && kept_len > 0, "a wrong password is handed to the kernel at once");
    clock_ms += 1000;
    CHECK_EQ(check("root", "guess2"), -EACCES);
    clock_ms += 2000;
    CHECK_EQ(check("root", "guess3"), -EACCES);
    CHECK_EQ(throttle_wait_ms("root"), 4000);
    int before = keeps;
    CHECK_EQ(check("root", "guess4"), -EAGAIN);     /* in the wait: nothing changed */
    CHECK(keeps == before, "a refused try changes nothing to keep");

    /* A new accountk: no key, no records - until it takes them back. */
    throttle_reset();
    accounts_start(0);
    CHECK_EQ(throttle_wait_ms("root"), 4000);
    CHECK_EQ(check("root", "guess4"), -EAGAIN);
    clock_ms += 4000;
    CHECK_EQ(check("root", "guess4"), -EACCES);
    CHECK_EQ(answer.wait_ms, 0);
    CHECK_EQ(throttle_wait_ms("root"), 8000);       /* the count went on: 4 in a row */

    /* What the kernel hands back is checked: a copy that isn't ours is
     * not taken, and the new accountk starts without waits. */
    memset(kept_buf, 0x5a, sizeof kept_buf);
    kept_len = 1000;
    throttle_reset();
    accounts_start(0);
    CHECK_EQ(throttle_prepare(), 0);    /* (a new key: none was taken back) */
    CHECK_EQ(throttle_wait_ms("root"), 0);
    CHECK(!throttle_restore(kept_buf, kept_len), "a foreign copy is refused");
    throttle_enable(false);
}

static void test_names_in_one_bucket_keep_separate_waits(void)
{
    throttle_on(30000000);
    char a[24] = "", b[24] = "";
    uint32_t bucket_of[THROTTLE_BUCKETS + 1];
    for (uint32_t i = 0; i <= THROTTLE_BUCKETS && b[0] == '\0'; i++) {
        char name[24];
        snprintf(name, sizeof name, "ktcollide%u", i);
        bucket_of[i] = throttle_bucket(name);
        for (uint32_t j = 0; j < i; j++) {
            if (bucket_of[j] == bucket_of[i]) {
                snprintf(a, sizeof a, "ktcollide%u", j);
                snprintf(b, sizeof b, "ktcollide%u", i);
                break;
            }
        }
    }
    CHECK(a[0] != '\0' && b[0] != '\0', "two names in one bucket");
    for (int i = 0; i < 3; i++) {
        throttle_failed(a);
        clock_ms += 1000ull << i;
    }
    CHECK_EQ(throttle_failed(a), 8000);
    CHECK_EQ(throttle_failed(b), 1000);
    CHECK_EQ(throttle_wait_ms(a), 8000);
    CHECK_EQ(throttle_wait_ms(b), 1000);
    clock_ms += 1000;
    throttle_succeeded(b);
    CHECK_EQ(throttle_wait_ms(b), 0);
    CHECK_EQ(throttle_wait_ms(a), 7000);
    clock_ms += 7000;
    CHECK_EQ(throttle_failed(a), 16000);
    CHECK_EQ(throttle_failed(b), 1000);
}

static void fail_on_names(const char *prefix, uint32_t count)
{
    for (uint32_t i = 0; i < count; i++) {
        char name[32];
        snprintf(name, sizeof name, "%s%u", prefix, i);
        if (throttle_wait_ms(name) == 0)
            throttle_failed(name);
    }
}

static void test_a_flood_of_names_does_not_reset_a_wait(void)
{
    throttle_on(40000000);
    const char *victim = "ktvictim";
    for (int i = 0; i < 4; i++) {
        throttle_failed(victim);
        if (i < 3)
            clock_ms += 1000ull << i;
    }
    CHECK_EQ(throttle_wait_ms(victim), 8000);
    clock_ms += 1;
    fail_on_names("ktflood", THROTTLE_ENTRIES + 16);
    CHECK(throttle_has_entry(victim), "a running wait's entry is never taken");
    CHECK_EQ(throttle_wait_ms(victim), 7999);
    clock_ms += 60000;
    fail_on_names("ktdeluge", THROTTLE_ENTRIES);
    CHECK(!throttle_has_entry(victim), "the oldest entry was taken");
    clock_ms += throttle_wait_ms(victim);
    CHECK(throttle_failed(victim) >= 16000, "its count went to its bucket");
}

/* ------------------------------------------------- fail closed (G8) -- */

static const struct account_svc_entry *root_entry(void)
{
    return listed("root");
}

static int recover_as(const char *password, uint32_t how)
{
    struct account_svc_request r;
    memset(&r, 0, sizeof r);
    r.id = next_id++;
    r.kind = ACCOUNT_REQ_RECOVER;
    r.flags = how;
    strlcpy(r.name, "root", sizeof r.name);
    strlcpy(r.secret, password, sizeof r.secret);
    accounts_handle(&r, &answer);
    return (int)answer.result;
}

/* Root locked, nobody else in, nothing written: what every damaged or
 * unreadable case must look like. */
static void check_locked(uint32_t why, size_t writes_before, const char *what)
{
    const struct account_svc_entry *root = root_entry();
    CHECK(root != NULL && (root->flags & (ACCOUNT_ENTRY_STORE_DAMAGED |
                                          ACCOUNT_ENTRY_STORE_UNREADABLE)) == why,
          "%s: root is listed as locked (flags %x)", what, root != NULL ? root->flags : 0);
    CHECK(root == NULL || !(root->flags & (ACCOUNT_ENTRY_DEFAULT_PASSWORD |
                                           ACCOUNT_ENTRY_MUST_CHANGE)),
          "%s: no password flags on a locked root", what);
    CHECK(listed("ktcarol") == NULL, "%s: only root is listed", what);
    CHECK_EQ(check("root", "toor"), -EACCES);
    CHECK_EQ(check("ktcarol", "persist me"), -EACCES);
    CHECK_EQ(ask(ACCOUNT_REQ_CREATE, "ktdave", "x secret", NULL), -EROFS);
    CHECK_EQ(ask(ACCOUNT_REQ_SET, "root", "anything", NULL), -EROFS);
    CHECK_EQ(ask(ACCOUNT_REQ_CHANGE, "root", "toor", "new one secret"), -EACCES);
    CHECK(store_writes == writes_before, "%s: nothing written", what);
}

static void test_fail_closed(void)
{
    /* A good file with root and carol, then damaged on the disk. */
    start(0);
    CHECK_EQ(ask(ACCOUNT_REQ_CHANGE, "root", "toor", "root pw secret"), 0);
    CHECK_EQ(ask(ACCOUNT_REQ_CREATE, "ktcarol", "persist me", NULL), 0);
    CHECK_EQ(ask(ACCOUNT_REQ_CREATE, "ktdan", "dan pw secret", NULL), 0);
    /* Damage: a broken root line; carol's line whole, dan's twice. */
    char good[ACCOUNT_SVC_FILE_MAX];
    int64_t good_size = store_size;
    memcpy(good, store, (size_t)good_size);
    char *root_line = strstr(store, "root:0:0:");
    CHECK(root_line != NULL, "root's line is there");
    if (root_line == NULL)
        return;
    root_line[5] = 'X';                 /* "root:X:0:..." */
    char *dan = strstr(store, "ktdan:");
    char *dan_end = dan != NULL ? strchr(dan, '\n') : NULL;
    if (dan != NULL && dan_end != NULL && store_size + (dan_end - dan + 1) < (int64_t)sizeof store) {
        size_t n = (size_t)(dan_end - dan + 1);
        memcpy(store + store_size, dan, n);
        store_size += (int64_t)n;
    }
    size_t writes = store_writes, events_before = events;
    accounts_start(ACCOUNT_SVC_BOOT_TEST | ACCOUNT_SVC_BOOT_STORE);
    CHECK_EQ(asides, 1);
    CHECK(aside_size > 0 && memcmp(aside, good, 5) == 0, "the damaged bytes kept aside");
    CHECK(events > events_before && last_event_type == SECURITY_EVENT_RECOVERY,
          "the damage is in the security log");
    check_locked(ACCOUNT_ENTRY_STORE_DAMAGED, writes, "damaged");
    /* The boot option can't undo it either. */
    accounts_start(ACCOUNT_SVC_BOOT_TEST | ACCOUNT_SVC_BOOT_STORE | ACCOUNT_SVC_BOOT_RESET_ROOT);
    check_locked(ACCOUNT_ENTRY_STORE_DAMAGED, writes, "reset-root-password");
    /* A restart of accountk (or of the computer): the file is aside and
     * no new one exists (-ESTALE): still damaged, not a new disk. */
    CHECK_EQ(asides, 1);
    accounts_start(ACCOUNT_SVC_BOOT_TEST | ACCOUNT_SVC_BOOT_STORE);
    check_locked(ACCOUNT_ENTRY_STORE_DAMAGED, writes, "after a restart");
    accounts_reload(true);
    check_locked(ACCOUNT_ENTRY_STORE_DAMAGED, writes, "after a reload");
    /* The disk goes and comes: still locked. */
    accounts_reload(false);
    check_locked(ACCOUNT_ENTRY_STORE_DAMAGED, writes, "memory only");
    accounts_reload(true);

    /* Recovery: only RECOVER, only with an acceptable password. */
    CHECK_EQ(recover_as("toor", ACCOUNT_REQ_BY_RESCUE), -EINVAL);
    CHECK_EQ(recover_as("new root", 0), -EINVAL);
    /* K427: after those restarts the whole lines were read back from the
     * file aside: carol (whole) comes back with her password; dan (twice)
     * and the broken root line are not kept (3 lines); the next uid stays
     * past them. */
    CHECK(aside_reads > 0, "the file aside was read back after the restart");
    CHECK_EQ(recover_as("new root", ACCOUNT_REQ_BY_RESCUE), 0);
    CHECK(strstr(last_event_text, "1 kept, 3 not") != NULL,
          "the recovery says what was kept and what not: %s", last_event_text);
    CHECK_EQ(check("root", "new root"), 0);
    CHECK(store_has("root:0:0:"), "a new file is written");
    CHECK_EQ(check("ktcarol", "persist me"), 0);
    CHECK_EQ(check("ktdan", "dan pw secret"), -EACCES);
    CHECK(store_has("ktcarol:") && !store_has("ktdan:"), "carol kept, dan not");
    const struct account_svc_entry *carol = listed("ktcarol");
    CHECK_EQ(ask(ACCOUNT_REQ_CREATE, "ktlater", "x secret", NULL), 0);
    CHECK(carol != NULL && answer.uid > carol->uid + 1, "no uid given twice: %u", answer.uid);
    accounts_start(ACCOUNT_SVC_BOOT_TEST | ACCOUNT_SVC_BOOT_STORE);
    CHECK_EQ(check("root", "new root"), 0);
    CHECK_EQ(recover_as("again", ACCOUNT_REQ_BY_RESCUE), -EALREADY);

    /* Salvage within one run: damaged, then recovered - carol (whole)
     * comes back with her password, dan (twice) does not. */
    memcpy(store, good, (size_t)good_size);
    store_size = good_size;
    accounts_start(ACCOUNT_SVC_BOOT_TEST | ACCOUNT_SVC_BOOT_STORE);
    CHECK_EQ(check("ktcarol", "persist me"), 0);
    dan = strstr(store, "ktdan:");
    dan_end = dan != NULL ? strchr(dan, '\n') : NULL;
    if (dan != NULL && dan_end != NULL) {
        size_t n = (size_t)(dan_end - dan + 1);
        memcpy(store + store_size, dan, n);
        store_size += (int64_t)n;
    }
    asides = 0;
    accounts_reload(true);
    CHECK_EQ(asides, 1);
    CHECK_EQ(check("ktcarol", "persist me"), -EACCES);
    CHECK_EQ(recover_as("key-like recovery", ACCOUNT_REQ_BY_RECOVERY_KEY), 0);
    CHECK_EQ(check("ktcarol", "persist me"), 0);
    CHECK_EQ(check("ktdan", "dan pw secret"), -EACCES);
    CHECK(listed("ktdan") == NULL, "a line twice is kept neither time");
    CHECK(store_has("ktcarol:") && !store_has("ktdan:"), "the new file has carol, not dan");

    /* K427: the file aside can't be read back after a restart: a
     * recovery keeps root alone (and says so), never anything half-read. */
    memcpy(store, good, (size_t)good_size);
    store_size = good_size;
    accounts_start(ACCOUNT_SVC_BOOT_TEST | ACCOUNT_SVC_BOOT_STORE);
    root_line = strstr(store, "root:0:0:");
    if (root_line != NULL)
        root_line[5] = 'X';
    asides = 0;
    accounts_reload(true);              /* damaged: kept aside */
    CHECK_EQ(asides, 1);
    aside_read_error = -EIO;
    accounts_start(ACCOUNT_SVC_BOOT_TEST | ACCOUNT_SVC_BOOT_STORE);   /* -ESTALE */
    check_locked(ACCOUNT_ENTRY_STORE_DAMAGED, store_writes, "aside unreadable");
    CHECK_EQ(recover_as("only root", ACCOUNT_REQ_BY_RESCUE), 0);
    CHECK(strstr(last_event_text, "0 kept") != NULL, "says none kept: %s", last_event_text);
    CHECK_EQ(check("root", "only root"), 0);
    CHECK_EQ(check("ktcarol", "persist me"), -EACCES);
    aside_read_error = 0;

    /* Too big, or not a file: damaged too. */
    start(0);
    store_size = 0;
    read_errors = 1;
    read_error = -EFBIG;
    accounts_reload(true);
    CHECK_EQ(root_entry() != NULL ? root_entry()->flags : 0, ACCOUNT_ENTRY_STORE_DAMAGED);

    /* The aside fails: the file stays in place, never written over, and a
     * recovery holds in memory only. */
    start(0);
    strlcpy(store, "garbage\n", sizeof store);
    store_size = (int64_t)strlen(store);
    aside_answer = -EIO;
    writes = store_writes;
    accounts_reload(true);
    check_locked(ACCOUNT_ENTRY_STORE_DAMAGED, writes, "can't keep aside");
    CHECK_EQ(recover_as("rescued secret", ACCOUNT_REQ_BY_RESCUE), 0);
    CHECK_EQ(check("root", "rescued secret"), 0);
    CHECK(store_writes == writes && memcmp(store, "garbage\n", 8) == 0,
          "the damaged file is not written over");
    CHECK_EQ(ask(ACCOUNT_REQ_CREATE, "ktdave", "x secret", NULL), 0);   /* memory only */
    CHECK(store_writes == writes, "memory only after it");
}

/*
 * K426: the first save of the accounts cut before its rename leaves only
 * accounts.new, which may be short (a prefix of the file). The store reads
 * it in the file's place; accountk judges it. Short: kept aside, never
 * "damaged" - root is not locked, the store is as before that save (none:
 * a new system disk, and what is in memory is saved again). Whole: it
 * becomes the file. And a damaged accounts file itself stays damaged.
 */
static uint32_t account_flags_of_root(void)
{
    const struct account_svc_entry *root = listed("root");
    return root != NULL ? root->flags : 0xffffffffu;
}

static void test_an_unfinished_first_save(void)
{
    start(0);
    CHECK_EQ(ask(ACCOUNT_REQ_CREATE, "ktalice", "alice pw", NULL), 0);
    CHECK_EQ(ask(ACCOUNT_REQ_CREATE, "ktcarol", "persist me", NULL), 0);
    char whole[ACCOUNT_SVC_FILE_MAX];
    int64_t whole_size = store_size;
    memcpy(whole, store, (size_t)whole_size);

    /* Short: cut in the middle of carol's line. K498 (owner, 27 December
     * 2026: fail closed): damaged - kept aside, root LOCKED, never the
     * built-in password of a new disk. */
    const char *carol = strstr(store, "ktcarol:");
    CHECK(carol != NULL, "carol is in the file");
    int64_t cut = carol != NULL ? (int64_t)(carol - store) + 12 : 10;
    store_size = cut;
    store_unfinished = true;
    size_t writes = store_writes;
    asides = 0;
    settles = 0;
    accounts_start(ACCOUNT_SVC_BOOT_TEST | ACCOUNT_SVC_BOOT_STORE);
    CHECK_EQ(settles, 1);
    CHECK_EQ(unfinished_asides, 1);
    CHECK_EQ(asides, 1);                /* kept aside as damaged */
    check_locked(ACCOUNT_ENTRY_STORE_DAMAGED, writes, "a cut first save");
    CHECK(listed("ktalice") == NULL, "a cut first save: alice not listed while locked");
    /* A restart of accountk (or of the computer): still locked. */
    accounts_start(ACCOUNT_SVC_BOOT_TEST | ACCOUNT_SVC_BOOT_STORE);
    check_locked(ACCOUNT_ENTRY_STORE_DAMAGED, writes, "a cut first save, restarted");
    /* The recovery keeps the whole lines: alice, with her own password;
     * carol's line was cut. */
    CHECK_EQ(recover_as("new root", ACCOUNT_REQ_BY_RESCUE), 0);
    CHECK_EQ(check("root", "new root"), 0);
    CHECK_EQ(check("ktalice", "alice pw"), 0);
    CHECK(listed("ktcarol") == NULL, "the cut line is not taken");

    /* The same, with a damaged file kept aside earlier: still locked. */
    start(0);
    asides = 1;                         /* accounts.damaged-1 is there */
    memcpy(store, whole, (size_t)whole_size);
    store_size = cut;
    store_unfinished = true;
    writes = store_writes;
    accounts_start(ACCOUNT_SVC_BOOT_TEST | ACCOUNT_SVC_BOOT_STORE);
    CHECK_EQ(unfinished_asides, 1);
    check_locked(ACCOUNT_ENTRY_STORE_DAMAGED, writes, "unfinished save after a damaged one");

    /* Short, cut between two lines: it parses, as a shorter list - and is
     * still damaged (no end line), as an old build's lone accounts.new. */
    start(0);
    memcpy(store, whole, (size_t)whole_size);
    store_size = carol != NULL ? (int64_t)(carol - store) : 10;
    store_unfinished = true;
    writes = store_writes;
    accounts_start(ACCOUNT_SVC_BOOT_TEST | ACCOUNT_SVC_BOOT_STORE);
    CHECK_EQ(unfinished_asides, 1);
    check_locked(ACCOUNT_ENTRY_STORE_DAMAGED, writes, "a first save cut between two lines");

    /* Cut between two lines, and the settle fails (a read-only volume,
     * every .unfinished-N taken): never taken as the list - root locked as
     * for an unreadable file, nothing saved, carol not lost for good
     * (review of K426). */
    start(0);
    memcpy(store, whole, (size_t)whole_size);
    store_size = carol != NULL ? (int64_t)(carol - store) : 10;
    store_unfinished = true;
    settle_error = -EROFS;
    writes = store_writes;
    accounts_start(ACCOUNT_SVC_BOOT_TEST | ACCOUNT_SVC_BOOT_STORE);
    settle_error = 0;
    CHECK(store_writes == writes, "nothing saved over the cut file");
    CHECK(account_flags_of_root() & ACCOUNT_ENTRY_STORE_UNREADABLE,
          "root locked while it can't be settled (%x)", account_flags_of_root());
    CHECK(check("root", "toor") != 0, "no built-in password");
    store_unfinished = false;

    /* Whole (cut after its sync, before its rename): it is the file. */
    start(0);
    memcpy(store, whole, (size_t)whole_size);
    store_size = whole_size;
    store_unfinished = true;
    accounts_start(ACCOUNT_SVC_BOOT_TEST | ACCOUNT_SVC_BOOT_STORE);
    CHECK(!store_unfinished, "settled");
    CHECK_EQ(unfinished_asides, 0);
    CHECK_EQ(check("ktcarol", "persist me"), 0);

    /* The file itself (not unfinished) damaged: damaged, as before. */
    start(0);
    memcpy(store, whole, (size_t)whole_size);
    store_size = cut;
    asides = 0;
    writes = store_writes;
    accounts_start(ACCOUNT_SVC_BOOT_TEST | ACCOUNT_SVC_BOOT_STORE);
    CHECK_EQ(asides, 1);
    CHECK_EQ(unfinished_asides, 0);
    check_locked(ACCOUNT_ENTRY_STORE_DAMAGED, writes, "a short accounts file");
}

static void test_unreadable(void)
{
    /* A read error that passes: tried again, nothing locked. */
    start(0);
    CHECK_EQ(ask(ACCOUNT_REQ_CREATE, "ktcarol", "persist me", NULL), 0);
    read_errors = 2;
    read_error = -EBUSY;
    paused_ms = 0;
    accounts_start(ACCOUNT_SVC_BOOT_TEST | ACCOUNT_SVC_BOOT_STORE);
    CHECK_EQ(check("ktcarol", "persist me"), 0);
    CHECK(paused_ms > 0, "waited between the tries");
    /* A disk that can't be read: locked, not kept aside, not written. */
    size_t writes = store_writes;
    read_errors = 1000;
    read_error = -EIO;
    accounts_start(ACCOUNT_SVC_BOOT_TEST | ACCOUNT_SVC_BOOT_STORE);
    CHECK_EQ(asides, 0);
    check_locked(ACCOUNT_ENTRY_STORE_UNREADABLE, writes, "unreadable");
    /* It reads again: unlocked, at the next login try after the pause. */
    read_errors = 0;
    clock_ms += 6000;
    CHECK_EQ(check("ktcarol", "persist me"), 0);
    CHECK(root_entry() != NULL && !(root_entry()->flags & (ACCOUNT_ENTRY_STORE_DAMAGED |
                                                            ACCOUNT_ENTRY_STORE_UNREADABLE)),
          "unlocked once it reads");
    /* Unreadable, then recovered: the file is kept aside first. */
    read_errors = 1000;
    accounts_reload(true);
    read_errors = 0;
    CHECK_EQ(recover_as("after io", ACCOUNT_REQ_BY_RESCUE), 0);
    CHECK_EQ(asides, 1);
    CHECK_EQ(check("root", "after io"), 0);
    CHECK(store_has("root:0:0:"), "a new file");
    /* A new disk with no file at all is not damage. */
    start(0);
    CHECK_EQ(check("root", "toor"), 0);
}

static void test_salvage(void)
{
    static struct accountk_account list[ACCOUNT_LIST_MAX];
    static const char text[] =
        "# comment\n"
        "root:0:0:garbage\n"
        "alice:1000:1000:1:00000000000000000000000000000000:"
        "0000000000000000000000000000000000000000000000000000000000000000\n"
        "bad line\n"
        "bob:1001:1001:1:00000000000000000000000000000000:"
        "0000000000000000000000000000000000000000000000000000000000000000\n"
        "carl:1001:1001:1:00000000000000000000000000000000:"
        "0000000000000000000000000000000000000000000000000000000000000000\n";
    struct accounts_salvage_report report;
    CHECK_EQ(accounts_salvage(text, sizeof text - 1, list, &report), 1);
    CHECK_EQ(report.refused, 4u);       /* root's broken line, "bad line", bob, carl */
    /* bob and carl were refused, but 1001 was given: the next is past it. */
    CHECK_EQ(report.next_uid, 1002u);
    CHECK(strcmp(list[0].name, "alice") == 0, "alice kept; bob and carl share 1001");
    CHECK_EQ(accounts_salvage("", 0, list, NULL), 0);
    /* K499 review: the highest uid on a broken line, the next-uid line
     * lost - the next uid after the recovery is still past it. */
    static const char lost[] =
        "root:0:0:default::\n"
        "alice:1000:1000:1:00000000000000000000000000000000:"
        "0000000000000000000000000000000000000000000000000000000000000000\n"
        "dora:1007:1007:1:0000broken\n"
        "# next-uid 10x8\n";
    CHECK_EQ(accounts_salvage(lost, sizeof lost - 1, list, &report), 1);
    CHECK_EQ(report.refused, 1u);
    CHECK_EQ(report.next_uid, 1008u);
    /* A number past the people's range on a broken line counts for
     * nothing (it could never have been given). */
    static const char odd[] = "eve:4294967295:0:x\n";
    CHECK_EQ(accounts_salvage(odd, sizeof odd - 1, list, &report), 0);
    CHECK_EQ(report.next_uid, 0u);
}

int accountk_selftest(void)
{
    accountk_io = &test_io;
    accountk_quiet = true;
    test_names();
    test_root_and_the_directory();
    test_create_check_change_delete();
    test_the_store();
    test_a_disk_that_takes_no_writes();
    test_reset_root();
    test_the_file_is_read_strictly();
    test_old_hashes_are_made_stronger();
    test_a_disk_that_went_refuses_changes();
    test_root_set_to_the_built_in_password_must_change();
    test_new_passwords_follow_the_rule();
    test_uids_are_never_given_twice();
    test_requests_from_a_broken_kernel();
    test_fail_closed();
    test_unreadable();
    test_salvage();
    test_an_unfinished_first_save();
    test_not_ready_is_not_yet();
    test_waits_grow_up_to_30_s();
    test_the_check_keeps_the_wait();
    test_names_in_one_bucket_keep_separate_waits();
    test_a_restart_keeps_the_waits();
    test_a_flood_of_names_does_not_reset_a_wait();
    accountk_quiet = false;
    printf("accountk self-test: %d checks, %d failed\n", checks, failures);
    return failures == 0 ? 0 : 1;
}

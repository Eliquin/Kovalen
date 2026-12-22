/*
 * fuzz_accounts.c - the account service's accounts file and requests
 * (user/programs/accountk; tools/fuzz/net).
 *
 * The file is in the security store, which only the security service
 * writes - but it can be damaged (a crash, a full disk, the disk edited
 * on another computer), and accountk reads it at every start. A bad file
 * must be refused whole and leave the accounts in memory as they were.
 *
 * Input: the first byte chooses what the rest is.
 *   even  an accounts file. Checked:
 *         - accounts_parse accepts it or refuses it whole (-EINVAL);
 *         - what it accepts has root (uid 0, gid 0), people with valid
 *           names, numbers 1000-65533 and gid = uid, no name or number
 *           twice;
 *         - format then parse gives back exactly the same accounts and
 *           next uid (K499: past every uid in the file), and formatting
 *           again gives the same bytes;
 *         - accounts_salvage keeps only lines that keep every rule,
 *           never root's, never a name or number twice;
 *         - read through accountk's start, a refused file FAILS CLOSED
 *           (G8): it is kept aside, root is locked (not even the built-in
 *           password opens it) and listed as such, nothing is written.
 *   odd   a request as the kernel would copy it in (any bytes): accountk
 *         answers, never with an identity for a wrong password.
 */
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include "accountk.h"

const char *fuzz_target_name = "accounts";

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "accounts: broken promise: %s\n", #c); abort(); } } while (0)

/* ----------------------------------------------- accountk's world -- */

static const uint8_t *store_data;
static size_t store_size;
static struct account_svc_entry published[ACCOUNT_SVC_DIRECTORY_MAX];
static size_t published_count;
static uint64_t fake_now = 1000000;

static int f_asides, f_writes;

static int64_t f_store_read(void *out, size_t size)
{
    if (store_data == NULL)
        return -ENOENT;
    if (store_size > size)
        return -EFBIG;
    memcpy(out, store_data, store_size);
    return (int64_t)store_size;
}

static int f_store_replace(const void *data, size_t size)
{
    (void)data;
    (void)size;
    f_writes++;
    return 0;
}

static int f_store_set_aside(void)
{
    if (store_data == NULL)
        return -ENOENT;
    return ++f_asides;
}

/* K427: the damaged file kept aside, read back: the same bytes. */
static int64_t f_store_read_aside(void *out, size_t size)
{
    if (store_data == NULL || f_asides == 0)
        return -ENOENT;
    if (store_size > size)
        return -EFBIG;
    memcpy(out, store_data, store_size);
    return (int64_t)store_size;
}

static void f_pause_ms(uint64_t ms)
{
    fake_now += ms;
}

static int f_publish(const struct account_svc_entry *list, size_t count)
{
    CHECK(count <= ACCOUNT_SVC_DIRECTORY_MAX);
    memcpy(published, list, count * sizeof list[0]);
    published_count = count;
    return 0;
}

static void f_event(uint64_t request, uint32_t type, const char *who, const char *text)
{
    CHECK(strlen(who) < ACCOUNT_NAME_MAX);
    CHECK(strlen(text) < ACCOUNT_SVC_TEXT_MAX);
}

/* Always ready (K470's "not yet" is accountk.h's contract; the fuzzer's
 * generator never refuses). */
static int f_random(void *out, size_t size)
{
    memset(out, 0x5a, size);
    return 0;
}

static uint64_t f_now_ms(void)
{
    return fake_now;
}

/* The kernel's KEEP/RECALL: whatever was kept last comes back. */
static uint8_t f_kept[ACCOUNT_SVC_KEEP_MAX];
static size_t  f_kept_len;

static int f_keep(const void *data, size_t size)
{
    if (size > sizeof f_kept)
        return -EFBIG;
    memcpy(f_kept, data, size);
    f_kept_len = size;
    return 0;
}

static int64_t f_recall(void *out, size_t size)
{
    if (f_kept_len > size)
        return -EFBIG;
    memcpy(out, f_kept, f_kept_len);
    return (int64_t)f_kept_len;
}

/* K426's verdict on an unfinished first save: the fuzzer's store has no
 * accounts.new, so what was read is always the file itself. */
static int f_store_settle(bool whole)
{
    (void)whole;
    return 0;
}

static const struct accountk_io fuzz_io = {
    .store_read = f_store_read, .store_replace = f_store_replace,
    .store_set_aside = f_store_set_aside, .store_settle = f_store_settle,
    .store_read_aside = f_store_read_aside, .pause_ms = f_pause_ms, .publish = f_publish,
    .event = f_event, .random = f_random, .now_ms = f_now_ms,
    .keep = f_keep, .recall = f_recall,
};
const struct accountk_io *accountk_io = &fuzz_io;
bool accountk_quiet = true;

void accountk_log(const char *format, ...)
{
    (void)format;
}

/* ------------------------------------------------------------ checks -- */

static void check_accepted(const struct accountk_account *list)
{
    bool root = false;
    for (size_t i = 0; i < ACCOUNT_LIST_MAX; i++) {
        const struct accountk_account *a = &list[i];
        if (!a->used)
            continue;
        CHECK(strlen(a->name) < ACCOUNT_NAME_MAX);
        if (strcmp(a->name, "root") == 0) {
            CHECK(a->uid == 0 && a->gid == 0);
            root = true;
        } else {
            CHECK(accounts_name_valid(a->name));
            CHECK(a->uid >= ACCOUNT_SVC_PEOPLE_FIRST && a->uid <= ACCOUNT_SVC_PEOPLE_LAST);
            CHECK(a->gid == a->uid);
            CHECK(!a->default_password);
        }
        for (size_t k = 0; k < i; k++)
            if (list[k].used)
                CHECK(list[k].uid != a->uid && strcmp(list[k].name, a->name) != 0);
    }
    CHECK(root);
}

static int check_root_password(const char *password)
{
    struct account_svc_request r;
    memset(&r, 0, sizeof r);
    r.id = 1;
    r.kind = ACCOUNT_REQ_CHECK;
    strcpy(r.name, "root");
    strcpy(r.secret, password);
    struct account_svc_answer a;
    memset(&a, 0, sizeof a);
    accounts_handle(&r, &a);
    return (int)a.result;
}

static void fuzz_file(const uint8_t *data, size_t size)
{
    static struct accountk_account list[ACCOUNT_LIST_MAX], again[ACCOUNT_LIST_MAX];
    uint32_t next = 0, next2 = 0;
    int err = accounts_parse((const char *)data, size, list, &next);
    CHECK(err == 0 || err == -EINVAL);
    if (err == 0) {
        check_accepted(list);
        /* K499: the next uid is past every uid in the file. */
        CHECK(next >= ACCOUNT_SVC_PEOPLE_FIRST && next <= ACCOUNT_SVC_PEOPLE_LAST + 1);
        for (size_t i = 0; i < ACCOUNT_LIST_MAX; i++)
            CHECK(!list[i].used || list[i].uid < next);
        static char text[ACCOUNT_SVC_FILE_MAX * 2], text2[ACCOUNT_SVC_FILE_MAX * 2];
        size_t n = accounts_format(list, next, text, sizeof text);
        CHECK(n < sizeof text);
        CHECK(accounts_parse(text, n, again, &next2) == 0);
        CHECK(memcmp(list, again, sizeof list) == 0);
        CHECK(next2 == next);
        size_t n2 = accounts_format(again, next2, text2, sizeof text2);
        CHECK(n2 == n && memcmp(text, text2, n) == 0);
    }

    /* Its whole lines, as a recovery would keep them. */
    struct accounts_salvage_report report;
    size_t kept = accounts_salvage((const char *)data, size, list, &report);
    CHECK(kept <= ACCOUNT_LIST_MAX);
    CHECK(report.next_uid == 0 || (report.next_uid >= ACCOUNT_SVC_PEOPLE_FIRST &&
                                   report.next_uid <= ACCOUNT_SVC_PEOPLE_LAST + 1));
    for (size_t i = 0; i < ACCOUNT_LIST_MAX; i++) {
        CHECK(list[i].used == (i < kept));
        if (i >= kept)
            continue;
        CHECK(list[i].uid != 0 && accounts_name_valid(list[i].name));
        CHECK(list[i].uid >= ACCOUNT_SVC_PEOPLE_FIRST && list[i].uid <= ACCOUNT_SVC_PEOPLE_LAST);
        CHECK(list[i].gid == list[i].uid && !list[i].default_password);
        for (size_t k = 0; k < i; k++)
            CHECK(list[k].uid != list[i].uid && strcmp(list[k].name, list[i].name) != 0);
    }

    /* Through a start of accountk: a refused file fails closed. */
    store_data = data;
    store_size = size;
    published_count = 0;
    f_kept_len = 0;                     /* each input: a new boot */
    f_asides = f_writes = 0;
    accounts_start(ACCOUNT_SVC_BOOT_TEST | ACCOUNT_SVC_BOOT_STORE);
    CHECK(published_count >= 1);
    bool refused = err != 0 || size > ACCOUNT_SVC_FILE_MAX;
    if (refused) {
        CHECK(f_asides == 1 && f_writes == 0);
        CHECK(check_root_password("toor") == -EACCES);
        CHECK(strcmp(published[0].name, "root") == 0 &&
              published[0].flags == ACCOUNT_ENTRY_STORE_DAMAGED);
        for (size_t i = 0; i < published_count; i++)
            CHECK(strcmp(published[i].name, "root") == 0 ||
                  (published[i].flags & ACCOUNT_ENTRY_SERVICE));
    } else {
        CHECK(f_asides == 0);
    }
    CHECK(check_root_password("not the password, surely") != 0 || !refused);
    store_data = NULL;
}

static void fuzz_request(const uint8_t *data, size_t size)
{
    store_data = NULL;
    f_kept_len = 0;                     /* each input: a new boot */
    accounts_start(ACCOUNT_SVC_BOOT_TEST | ACCOUNT_SVC_BOOT_STORE);
    struct account_svc_request r;
    memset(&r, 0, sizeof r);
    memcpy(&r, data, size < sizeof r ? size : sizeof r);
    struct account_svc_answer a;
    memset(&a, 0, sizeof a);
    a.id = r.id;
    accounts_handle(&r, &a);
    CHECK(a.result <= 0);
    if (a.result == 0 && r.kind == ACCOUNT_REQ_CHECK) {
        /* Only root exists, with "toor": a yes is for exactly that. */
        CHECK(strcmp(r.name, "root") == 0 && strcmp(r.secret, "toor") == 0);
        CHECK(a.uid == 0 && a.gid == 0);
    }
    if (r.kind != ACCOUNT_REQ_CHECK && r.kind != ACCOUNT_REQ_CREATE)
        CHECK(a.uid == 0 || a.result != 0);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (size == 0)
        return 0;
    fake_now += 60 * 60 * 1000;         /* no wait carries over */
    if ((data[0] & 1) == 0)
        fuzz_file(data + 1, size - 1);
    else
        fuzz_request(data + 1, size - 1);
    return 0;
}

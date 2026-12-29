/*
 * settings_rules_test.c - host checks of the pure rules behind Settings'
 * Default apps and per-app Notifications pages:
 *
 *   user/fileops/default_apps_rules.c  the types, the stored choice read
 *                                      as hostile text, random bytes;
 *   user/lib/notify_rules.c            subjects and their keys, the record
 *                                      of senders (counting, the oldest
 *                                      going first when full, the file's
 *                                      entries checked), random subjects.
 *
 * Built with -Wall -Wextra -Werror and ASan/UBSan (make settings-rules-host-test).
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "fileops/default_apps_rules.h"
#include "notify_rules.h"

static int failures, checks;

#define CHECK(c)                                                              \
    do {                                                                      \
        checks++;                                                             \
        if (!(c)) {                                                           \
            failures++;                                                       \
            printf("FAILED %s:%d: %s\n", __FILE__, __LINE__, #c);             \
        }                                                                     \
    } while (0)

static uint64_t seed = 0x9e3779b97f4a7c15ull;
static uint64_t rnd(void)
{
    seed ^= seed << 13;
    seed ^= seed >> 7;
    seed ^= seed << 17;
    return seed;
}

/* ------------------------------------------------------- default apps -- */

static void default_apps(void)
{
    struct default_choice c;
    char text[DEFAULT_APP_PATH_MAX + 8];
    for (int t = 0; t < DT_COUNT; t++) {
        const struct default_type_info *i = default_type_info((enum default_type)t);
        CHECK(i != NULL && i->key != NULL && i->builtin != NULL);
        CHECK((int)default_type_by_key(i->key) == t);
        CHECK(default_name_ok(i->builtin));
    }
    CHECK(default_type_info(DT_COUNT) == NULL);
    CHECK(default_type_by_key("nothing") == DT_COUNT);
    CHECK(default_type_by_key(NULL) == DT_COUNT);
    CHECK(default_type_by_name("a.tar.gz") == DT_ARCHIVES);
    CHECK(default_type_by_name("A.PDF") == DT_PDF);
    CHECK(default_type_by_name("x.kapp") == DT_PACKAGES);
    CHECK(default_type_by_name("x.KAPP") == DT_COUNT);
    CHECK(default_type_by_name("") == DT_COUNT);

    CHECK(default_choice_parse("bin:paint", &c) == 0 && c.kind == DC_SYSTEM);
    CHECK(default_choice_parse("app:video-player", &c) == 0 && c.kind == DC_APP);
    CHECK(default_choice_parse("path:/home/a/my tool", &c) == 0 && c.kind == DC_PATH);
    static const char *const bad[] = {
        "bin:", "bin:../x", "bin:.x", "bin:-x", "bin:a/b", "app:", "path:a", "path:/a/..",
        "path:/a/", "path://", "path:/a\x7f", "path:/a\tb", "xyz:a", "bin:paint ",
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        CHECK(default_choice_parse(bad[i], &c) == -EINVAL);
        CHECK(c.kind == DC_BUILTIN && c.value[0] == '\0');
    }
    CHECK(default_path_problem("/a/b") == NULL);
    CHECK(default_path_problem("a/b") != NULL);
    CHECK(default_path_problem("/a/./b") != NULL);
    /* Kovalen's own programs and the installed apps: by name only */
    CHECK(default_path_problem("/bin/kosh") != NULL);
    CHECK(default_path_problem("/BIN/rm") != NULL);
    CHECK(default_path_problem("/bin") != NULL);
    CHECK(default_path_problem("/InstalledApps/game/game") != NULL);
    CHECK(default_path_problem("/installedapps/game/game") != NULL);
    CHECK(default_path_problem("/binaries/tool") == NULL);
    CHECK(default_path_problem("/home/a/bin/tool") == NULL);
    CHECK(default_choice_parse("path:/bin/sh", &c) == -EINVAL);
    /* a round trip of every good choice */
    c.kind = DC_PATH;
    strcpy(c.value, "/apps/x/run");
    CHECK(default_choice_format(&c, text, sizeof text) == 0);
    struct default_choice back;
    CHECK(default_choice_parse(text, &back) == 0 && back.kind == DC_PATH &&
          strcmp(back.value, c.value) == 0);
    /* random bytes: never past the buffer (ASan), always a clean answer */
    for (int n = 0; n < 200000; n++) {
        char junk[40];
        size_t len = rnd() % (sizeof junk - 1);
        for (size_t i = 0; i < len; i++)
            junk[i] = (char)(rnd() % 4 == 0 ? "binapth:/._-"[rnd() % 12] : (int)(rnd() % 256));
        junk[len] = '\0';
        int r = default_choice_parse(junk, &c);
        CHECK(r == 0 || r == -EINVAL);
        if (r == 0 && c.kind != DC_BUILTIN) {
            CHECK(default_choice_format(&c, text, sizeof text) == 0);
            CHECK(strcmp(text, junk) == 0);         /* what was read is what is stored */
        }
    }
}

/* ------------------------------------------------------ notifications -- */

static void notify_subjects(void)
{
    char key[NOTIFY_KEY_SIZE], key2[NOTIFY_KEY_SIZE];
    CHECK(notify_subject_ok("bin:files"));
    CHECK(notify_subject_ok("app:game"));
    CHECK(notify_subject_ok("path:/home/a/tool"));
    static const char *const bad[] = {
        "", "bin:", "app:", "path:", "path:rel", "bin:a/b", "app:a/b", "x:a", "files",
        "bin:a\nb", "path:/a\x7f", "BIN:files",
        "path:/aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",    /* 48 bytes: too long */
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        CHECK(!notify_subject_ok(bad[i]));
        CHECK(notify_key(bad[i], key) == -EINVAL && key[0] == '\0');
    }
    CHECK(!notify_subject_ok(NULL));
    CHECK(notify_key("bin:files", key) == 0 && notify_key_ok(key) && strlen(key) == 17);
    CHECK(notify_key("bin:files", key2) == 0 && strcmp(key, key2) == 0);  /* stable */
    /* FNV-1a 64 of "bin:files", worked out separately (Python): the key
     * is part of the stored file, so it must never change */
    CHECK(strcmp(key, "s55f4ba1b3d1ae04b") == 0);
    CHECK(notify_key("app:files", key2) == 0 && strcmp(key, key2) != 0);
    CHECK(!notify_key_ok("s55f4ba1b3d1ae04"));
    CHECK(!notify_key_ok("S55f4ba1b3d1ae04b"));
    CHECK(!notify_key_ok("s55F4ba1b3d1ae04b"));
    CHECK(!notify_key_ok("s55f4ba1b3d1ae04bb"));
    CHECK(!notify_key_ok(NULL));
    CHECK(strcmp(notify_subject_short("bin:files"), "files") == 0);
    CHECK(strcmp(notify_subject_short("path:/home/a/tool"), "tool") == 0);
    CHECK(strcmp(notify_subject_short("app:game"), "game") == 0);
}

static void notify_record(void)
{
    static struct notify_record r;
    memset(&r, 0, sizeof r);
    CHECK(notify_record_note(&r, "bin:files", true, 100) == 0);
    CHECK(notify_record_note(&r, "bin:files", false, 200) == 0);
    CHECK(notify_record_note(&r, "app:game", true, 150) == 0);
    CHECK(notify_record_note(&r, "nonsense", true, 300) == -EINVAL);
    CHECK(r.count == 2 && r.dirty);
    const struct notify_sender *f = notify_record_find(&r, "bin:files");
    CHECK(f != NULL && f->shown == 1 && f->dropped == 1 && f->last == 200);
    CHECK(notify_record_find(&r, "bin:none") == NULL);
    CHECK(notify_record_find(&r, NULL) == NULL);
    notify_record_sort(&r);
    CHECK(strcmp(r.senders[0].subject, "bin:files") == 0);       /* newest first */
    /* the clock unknown: the last time stays */
    CHECK(notify_record_note(&r, "app:game", true, 0) == 0);
    CHECK(notify_record_find(&r, "app:game")->last == 150);

    /* full: the one heard from longest ago goes */
    memset(&r, 0, sizeof r);
    char subject[NOTIFY_SUBJECT_MAX];
    for (int i = 0; i < NOTIFY_SENDERS_MAX; i++) {
        snprintf(subject, sizeof subject, "bin:p%d", i);
        CHECK(notify_record_note(&r, subject, true, 1000 + i) == 0);
    }
    CHECK(notify_record_note(&r, "bin:p0", true, 5000) == 0);   /* p0 heard again */
    CHECK(notify_record_note(&r, "bin:new", false, 5001) == 0);
    CHECK(r.count == NOTIFY_SENDERS_MAX);
    CHECK(notify_record_find(&r, "bin:p0") != NULL);
    CHECK(notify_record_find(&r, "bin:p1") == NULL);             /* the oldest went */
    const struct notify_sender *n = notify_record_find(&r, "bin:new");
    CHECK(n != NULL && n->shown == 0 && n->dropped == 1);

    /* the file's entries: a key that isn't the subject's is skipped */
    memset(&r, 0, sizeof r);
    char key[NOTIFY_KEY_SIZE];
    CHECK(notify_key("bin:files", key) == 0);
    CHECK(notify_record_put(&r, "bin:files", key, 3, 4, 77));
    CHECK(!notify_record_put(&r, "bin:other", key, 3, 4, 77));
    CHECK(!notify_record_put(&r, "nonsense", key, 3, 4, 77));
    CHECK(!notify_record_put(&r, "bin:files", NULL, 3, 4, 77));
    CHECK(notify_record_put(&r, "bin:files", key, 5, 6, -3));  /* replaced; a bad time 0 */
    CHECK(r.count == 1);
    f = notify_record_find(&r, "bin:files");
    CHECK(f->shown == 5 && f->dropped == 6 && f->last == 0);
    /* counts saturate */
    r.senders[0].shown = UINT64_MAX;
    CHECK(notify_record_note(&r, "bin:files", true, 1) == 0);
    CHECK(r.senders[0].shown == UINT64_MAX);

    /* random subjects: clean answers, the record never over its size */
    memset(&r, 0, sizeof r);
    for (int i = 0; i < 300000; i++) {
        char s[NOTIFY_SUBJECT_MAX + 8];
        static const char *const prefixes[] = { "bin:", "app:", "path:/", "", "x:" };
        const char *p = prefixes[rnd() % 5];
        size_t len = strlen(p);
        memcpy(s, p, len);
        size_t extra = rnd() % 50;
        for (size_t k = 0; k < extra && len < sizeof s - 1; k++)
            s[len++] = (char)(rnd() % 8 == 0 ? (int)(rnd() % 256) : 'a' + (int)(rnd() % 4));
        s[len] = '\0';
        int res = notify_record_note(&r, s, rnd() & 1, (int64_t)i);
        CHECK(res == 0 || res == -EINVAL);
        CHECK((res == 0) == notify_subject_ok(s));
        CHECK(r.count <= NOTIFY_SENDERS_MAX);
    }
    for (uint32_t i = 0; i < r.count; i++) {
        char k[NOTIFY_KEY_SIZE];
        CHECK(notify_key(r.senders[i].subject, k) == 0 && strcmp(k, r.senders[i].key) == 0);
    }
}

int main(void)
{
    default_apps();
    notify_subjects();
    notify_record();
    if (failures != 0) {
        printf("settings rules: %d of %d checks FAILED\n", failures, checks);
        return 1;
    }
    printf("settings rules: all %d checks passed\n", checks);
    return 0;
}

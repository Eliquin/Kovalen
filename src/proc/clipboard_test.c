/*
 * clipboard_test.c - tests for the system clipboard (proc/clipboard.h)
 * and, through the cliptest program, its system calls and the library
 * programs use (user/include/clipboard.h).
 */
#include "test/ktest.h"
#include "proc/clipboard.h"
#include "proc/process.h"
#include "proc/accounts.h"
#include "proc/cred.h"
#include "drivers/timer.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/errno.h"

static int64_t put_text(const char *text)
{
    struct clipboard_part p = { CLIPBOARD_TEXT, text, strlen(text) };
    return clipboard_set(&p, 1, 0, 7, 1000, false);
}

KTEST(clipboard_keeps_the_last_clip_in_every_format)
{
    char buffer[64];
    uint64_t seq = 0;
    int64_t s1 = put_text("hello");
    KCHECK(s1 > 0);
    KCHECK_EQ(clipboard_get(CLIPBOARD_TEXT, buffer, sizeof buffer, &seq, false), 5);
    KCHECK(memcmp(buffer, "hello", 5) == 0);
    KCHECK_EQ(seq, s1);
    KCHECK_EQ(clipboard_get(CLIPBOARD_FILES, buffer, sizeof buffer, NULL, false), -ENOENT);

    struct clipboard_info info;
    clipboard_info(&info);
    KCHECK_EQ(info.sequence, s1);
    KCHECK_EQ(info.formats, 1u << CLIPBOARD_TEXT);
    KCHECK_EQ(info.size[CLIPBOARD_TEXT], 5);
    KCHECK_EQ(info.owner_pid, 7);
    KCHECK_EQ(info.owner_uid, 1000);
    KCHECK_EQ(info.flags, 0);

    /* Two formats at once, replacing everything. */
    const char *paths = "/disk/a.txt\n/tmp/b";
    struct clipboard_part two[2] = {
        { CLIPBOARD_FILES, paths, strlen(paths) },
        { CLIPBOARD_TEXT,  paths, strlen(paths) },
    };
    int64_t s2 = clipboard_set(two, 2, CLIPBOARD_CUT, 9, 0, false);
    KCHECK(s2 > s1);
    clipboard_info(&info);
    KCHECK_EQ(info.formats, (1u << CLIPBOARD_TEXT) | (1u << CLIPBOARD_FILES));
    KCHECK_EQ(info.flags, CLIPBOARD_CUT);
    KCHECK_EQ(clipboard_get(CLIPBOARD_FILES, buffer, sizeof buffer, NULL, false),
              (int64_t)strlen(paths));
    KCHECK(memcmp(buffer, paths, strlen(paths)) == 0);

    /* A short buffer gets the start, and the full size. */
    memset(buffer, 'x', sizeof buffer);
    KCHECK_EQ(clipboard_get(CLIPBOARD_TEXT, buffer, 4, NULL, false), (int64_t)strlen(paths));
    KCHECK(memcmp(buffer, "/dis", 4) == 0 && buffer[4] == 'x');
    KCHECK_EQ(clipboard_get(CLIPBOARD_TEXT, NULL, 0, NULL, false), (int64_t)strlen(paths));

    /* Text only again: the files are gone with the old clip. */
    int64_t s3 = put_text("");
    KCHECK(s3 > s2);
    KCHECK_EQ(clipboard_get(CLIPBOARD_TEXT, buffer, sizeof buffer, NULL, false), 0);
    KCHECK_EQ(clipboard_get(CLIPBOARD_FILES, buffer, sizeof buffer, NULL, false), -ENOENT);
    clipboard_info(&info);
    KCHECK_EQ(info.flags, 0);
}

KTEST(clipboard_refuses_what_it_cannot_hold)
{
    struct clipboard_info before, after;
    KCHECK(put_text("keep me") > 0);
    clipboard_info(&before);

    char nul[3] = { 'a', '\0', 'b' };
    struct clipboard_part p = { CLIPBOARD_TEXT, nul, 3 };
    KCHECK_EQ(clipboard_set(&p, 1, 0, 0, 0, false), -EINVAL);       /* NUL in text */
    p = (struct clipboard_part){ 0, "x", 1 };
    KCHECK_EQ(clipboard_set(&p, 1, 0, 0, 0, false), -EINVAL);       /* format 0 */
    p = (struct clipboard_part){ CLIPBOARD_FORMATS + 1, "x", 1 };
    KCHECK_EQ(clipboard_set(&p, 1, 0, 0, 0, false), -EINVAL);
    p = (struct clipboard_part){ CLIPBOARD_TEXT, "x", 1 };
    KCHECK_EQ(clipboard_set(&p, 1, 0x80, 0, 0, false), -EINVAL);    /* unknown flag */
    KCHECK_EQ(clipboard_set(NULL, 0, CLIPBOARD_CUT, 0, 0, false), -EINVAL);
    struct clipboard_part twice[CLIPBOARD_FORMATS + 1] = {
        { CLIPBOARD_TEXT, "a", 1 }, { CLIPBOARD_TEXT, "b", 1 },
    };
    for (size_t i = 2; i <= CLIPBOARD_FORMATS; i++)
        twice[i] = (struct clipboard_part){ (uint32_t)i + 1, "x", 1 };
    KCHECK_EQ(clipboard_set(twice, 2, 0, 0, 0, false), -EINVAL);
    KCHECK_EQ(clipboard_set(twice, CLIPBOARD_FORMATS + 1, 0, 0, 0, false),
              -EINVAL);                                             /* too many parts */
    p = (struct clipboard_part){ CLIPBOARD_TEXT, NULL, 5 };
    KCHECK_EQ(clipboard_set(&p, 1, 0, 0, 0, false), -EINVAL);

    /* Images: a BMP file, at least its headers' start. */
    static const char *const bad_images[] = { "", "BM", "PNG.............. ", "MB................" };
    for (size_t i = 0; i < sizeof bad_images / sizeof bad_images[0]; i++) {
        p = (struct clipboard_part){ CLIPBOARD_IMAGE, bad_images[i], strlen(bad_images[i]) };
        KCHECK_EQ(clipboard_set(&p, 1, 0, 0, 0, false), -EINVAL);
    }

    /* Files: absolute paths, one per line, nothing empty. */
    static const char *const bad_files[] = {
        "", "relative.txt", "/a\n", "\n/a", "/a\n\n/b", "/a\nb",
    };
    for (size_t i = 0; i < sizeof bad_files / sizeof bad_files[0]; i++) {
        p = (struct clipboard_part){ CLIPBOARD_FILES, bad_files[i], strlen(bad_files[i]) };
        KCHECK_EQ(clipboard_set(&p, 1, 0, 0, 0, false), -EINVAL);
    }
    char long_path[FILE_PATH_MAX + 1];
    memset(long_path, 'a', sizeof long_path);
    long_path[0] = '/';
    p = (struct clipboard_part){ CLIPBOARD_FILES, long_path, FILE_PATH_MAX };
    KCHECK_EQ(clipboard_set(&p, 1, 0, 0, 0, false), -EINVAL);
    p.size = FILE_PATH_MAX - 1;
    struct clipboard_part ok = p;
    KCHECK(clipboard_set(&ok, 1, 0, 0, 0, false) > 0);              /* just fits */
    KCHECK(put_text("keep me") > 0);
    clipboard_info(&before);

    /* Too big: per format, and in all - refused before anything is
     * allocated or read (the data pointers here hold only a few bytes). */
    static const char few[] = "zzzz";
    p = (struct clipboard_part){ CLIPBOARD_TEXT, few, CLIPBOARD_ITEM_LIMIT + 1u };
    KCHECK_EQ(clipboard_set(&p, 1, 0, 0, 0, false), -EFBIG);
    struct clipboard_part three[3] = {
        { CLIPBOARD_TEXT, few, CLIPBOARD_ITEM_LIMIT },
        { CLIPBOARD_IMAGE, few, CLIPBOARD_ITEM_LIMIT },
        { CLIPBOARD_FILES, few, 1 },
    };
    KCHECK_EQ(clipboard_set(three, 3, 0, 0, 0, false), -EFBIG);
    clipboard_info(&after);
    KCHECK_EQ(after.sequence, before.sequence);

    /* Past version 1's 4 MB: 5 MB of text is kept whole. */
    size_t five = 5u << 20;
    char *big = kmalloc(five);
    KCHECK(big != NULL);
    int64_t biggest = -1, size = -1;
    if (big != NULL) {
        memset(big, 'z', five);
        p = (struct clipboard_part){ CLIPBOARD_TEXT, big, five };
        biggest = clipboard_set(&p, 1, 0, 0, 0, false);
        size = clipboard_get(CLIPBOARD_TEXT, NULL, 0, NULL, false);
        char start[4] = { 0 };
        KCHECK_EQ(clipboard_get(CLIPBOARD_TEXT, start, sizeof start, NULL, false), (int64_t)five);
        KCHECK(memcmp(start, "zzzz", 4) == 0);
    }
    KCHECK(biggest > 0);
    KCHECK_EQ(size, (int64_t)five);
    KCHECK_EQ(clipboard_held(), five);          /* only the clip is alive */

    /* The memory cap (THE MEMORY): with room for 6 MB in all, a second
     * 5 MB clip can't be made while the first is held - refused, the
     * first kept - and once the clip is small again it fits. */
    clipboard_test_held_cap(6u << 20);
    if (big != NULL) {
        clipboard_info(&before);
        p = (struct clipboard_part){ CLIPBOARD_TEXT, big, five };
        KCHECK_EQ(clipboard_set(&p, 1, 0, 0, 0, false), -ENOMEM);
        clipboard_info(&after);
        KCHECK_EQ(after.sequence, before.sequence);
        KCHECK_EQ(after.size[CLIPBOARD_TEXT], five);
        KCHECK_EQ(clipboard_held(), five);      /* the refused room given back */
        KCHECK(put_text("small") > 0);
        KCHECK_EQ(clipboard_held(), 5u);
        KCHECK(clipboard_set(&p, 1, 0, 0, 0, false) > 0);
        KCHECK_EQ(clipboard_held(), five);
    }
    clipboard_test_held_cap(0);
    kfree(big);

    /* A refused set leaves the clip as it was. */
    KCHECK(put_text("keep me") > 0);
    clipboard_info(&before);
    p = (struct clipboard_part){ CLIPBOARD_TEXT, nul, 3 };
    KCHECK_EQ(clipboard_set(&p, 1, 0, 0, 0, false), -EINVAL);
    clipboard_info(&after);
    KCHECK_EQ(after.sequence, before.sequence);
    char buffer[16];
    KCHECK_EQ(clipboard_get(CLIPBOARD_TEXT, buffer, sizeof buffer, NULL, false), 7);
    KCHECK(memcmp(buffer, "keep me", 7) == 0);
    KCHECK_EQ(clipboard_get(0, buffer, sizeof buffer, NULL, false), -EINVAL);
    KCHECK_EQ(clipboard_get(99, buffer, sizeof buffer, NULL, false), -EINVAL);
}

KTEST(clipboard_clear_only_clears_the_clip_it_expects)
{
    int64_t s = put_text("one");
    KCHECK(s > 0);
    KCHECK_EQ(clipboard_clear((uint64_t)s + 1), -EAGAIN);           /* not that clip */
    KCHECK_EQ(clipboard_get(CLIPBOARD_TEXT, NULL, 0, NULL, false), 3);
    KCHECK_EQ(clipboard_clear((uint64_t)s), 0);
    KCHECK_EQ(clipboard_get(CLIPBOARD_TEXT, NULL, 0, NULL, false), -ENOENT);
    struct clipboard_info info;
    clipboard_info(&info);
    KCHECK(info.sequence > (uint64_t)s);                            /* a change, too */
    KCHECK_EQ(info.formats, 0);
    KCHECK_EQ(info.owner_pid, 0);
    KCHECK_EQ(clipboard_clear(0), 0);                               /* empty: fine */
    KCHECK_EQ(clipboard_set(NULL, 0, 0, 0, 0, false) > 0, 1);       /* also empties */
}

/* The system calls and the library, from programs: bad pointers, a clip
 * copied by one program and pasted by another after the first exited,
 * files with Cut, several programs copying at once. */
KTEST(clipboard_works_between_programs)
{
    const char *argv[] = { "cliptest" };
    struct process *p;
    KCHECK_EQ(process_spawn("cliptest", argv, 1, NULL, &p), 0);
    int code = -1;
    KCHECK_EQ(process_wait(p, &code, false, timer_deadline_ms(30000)), 0);
    process_release(p);
    KCHECK_EQ(code, 0);
}

KTEST(clipboard_holds_a_picture_next_to_text)
{
    /* Paint copies a picture as a BMP file; it may carry NUL bytes. */
    static const char bmp[26] = { 'B', 'M', 26, 0, 0, 0, 0, 0, 0, 0, 26, 0, 0, 0, 12, 0, 0, 0,
                                  1, 0, 1, 0, 1, 0, 24, 0 };
    struct clipboard_part parts[2] = {
        { CLIPBOARD_IMAGE, bmp, sizeof bmp },
        { CLIPBOARD_TEXT, "picture", 7 },
    };
    int64_t seq = clipboard_set(parts, 2, 0, 0, 0, false);
    KCHECK(seq > 0);
    struct clipboard_info info;
    clipboard_info(&info);
    KCHECK_EQ(info.formats, (1u << CLIPBOARD_IMAGE) | (1u << CLIPBOARD_TEXT));
    KCHECK_EQ(info.size[CLIPBOARD_IMAGE], sizeof bmp);
    char buffer[32];
    KCHECK_EQ(clipboard_get(CLIPBOARD_IMAGE, buffer, sizeof buffer, NULL, false),
              (int64_t)sizeof bmp);
    KCHECK(memcmp(buffer, bmp, sizeof bmp) == 0);
    KCHECK_EQ(clipboard_clear(0), 0);
}

static int run_cliptest_as(struct cred who, const char *mode)
{
    const char *argv[] = { "cliptest", mode };
    struct process *p;
    int code = -1;
    if (process_spawn_as("cliptest", argv, mode != NULL ? 2 : 1, NULL, "/", 0, &who, &p) != 0)
        return -1;
    if (process_wait(p, &code, false, timer_deadline_ms(30000)) < 0)
        code = -1;
    process_release(p);
    return code;
}

/* The clipboard is the logged-in person's: another account's program
 * (a service, someone's background program) neither reads nor changes it. */
KTEST(clipboard_belongs_to_the_person_logged_in)
{
    KCHECK(put_text("secret") > 0);
    account_session_set(UID_USER);
    KCHECK(clipboard_may_use(UID_USER));
    KCHECK(!clipboard_may_use(UID_ROOT));
    KCHECK_EQ(run_cliptest_as(CRED_ROOT, "refused"), 0);
    KCHECK_EQ(run_cliptest_as((struct cred){ 1001, 1001, 0 }, "refused"), 0);
    KCHECK_EQ(run_cliptest_as(CRED_USER, NULL), 0);     /* theirs: all of it works */
    account_session_set(UID_ROOT);                      /* nobody logged in */
    KCHECK(clipboard_may_use(UID_ROOT));
    KCHECK(!clipboard_may_use(UID_USER));
    KCHECK_EQ(run_cliptest_as(CRED_USER, "refused"), 0);
    clipboard_clear(0);
}

/* ------------------------------------------------------------ history -- */

static int64_t put_text_as(const char *text, uint32_t uid, uint32_t flags)
{
    struct clipboard_part p = { CLIPBOARD_TEXT, text, strlen(text) };
    return clipboard_set(&p, 1, flags, 7, uid, false);
}

static int history_on(uint32_t uid, uint32_t max, bool clear_at_logout)
{
    struct clipboard_history_config c = { 1, max, clear_at_logout, 0 };
    return clipboard_history_config_set(&c, uid);
}

/* The history (abi/clipboard.h "THE HISTORY"): off by default; while on,
 * the newest `max_items` clips of the person, never a private one or a
 * too-big one; the same bytes as the clip (nothing copied); trimmed
 * oldest first; pins kept past the limit; turning it off forgets the
 * unpinned items; and the memory all comes back. */
KTEST(clipboard_history_keeps_the_last_clips_only_when_asked)
{
    struct clipboard_history_entry list[8];
    /* The clipboard emptied first: an earlier test's clip (a snip) is
     * not this test's to count back (audit 15: snip, then this, failed). */
    clipboard_clear(0);
    uint64_t held_before = clipboard_held();
    put_text_as("before", 1000, 0);
    KCHECK_EQ(clipboard_history_list(list, 8, 1000), 0);        /* off: nothing kept */
    struct clipboard_history_config c;
    KCHECK_EQ(clipboard_history_config_get(&c, 1000), 0);
    KCHECK(c.enabled == 0);

    /* bad configurations refused */
    struct clipboard_history_config bad[] = {
        { 2, 10, 1, 0 }, { 1, 0, 1, 0 }, { 1, CLIPBOARD_HISTORY_MAX + 1, 1, 0 },
        { 1, 10, 2, 0 }, { 1, 10, 1, 1 },
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++)
        KCHECK_EQ(clipboard_history_config_set(&bad[i], 1000), -EINVAL);

    KCHECK_EQ(history_on(1000, 3, true), 0);
    put_text_as("one", 1000, 0);
    put_text_as("two", 1000, 0);
    int64_t three = put_text_as("three\nlines\there", 1000, 0);
    put_text_as("four", 1000, 0);
    put_text_as("a password", 1000, CLIPBOARD_PRIVATE);         /* never kept */
    put_text_as("someone else's", 1001, 0);                     /* not theirs */
    KCHECK_EQ(clipboard_history_list(list, 8, 1000), 3);
    KCHECK(strcmp(list[0].preview, "four") == 0);
    KCHECK(strcmp(list[1].preview, "three lines here") == 0);  /* controls as spaces */
    KCHECK(strcmp(list[2].preview, "two") == 0);
    KCHECK_EQ(list[1].id, (uint64_t)three);
    KCHECK_EQ(list[1].formats, 1u << CLIPBOARD_TEXT);
    KCHECK_EQ(list[1].size[CLIPBOARD_TEXT], 16);
    KCHECK_EQ(clipboard_history_list(list, 8, 1001), 0);        /* another account */
    KCHECK_EQ(clipboard_history_list(NULL, 0, 1000), 3);        /* counting only */
    /* the private clip is on the clipboard all the same */
    char buffer[64];
    KCHECK_EQ(clipboard_get(CLIPBOARD_TEXT, buffer, sizeof buffer, NULL, false), 14);

    /* a pin outlives the limit; paste again makes an item the clip */
    uint64_t two = list[2].id;
    KCHECK_EQ(clipboard_history_pin(two, true, 1000), 0);
    KCHECK_EQ(clipboard_history_pin(two, true, 1001), -ENOENT);   /* not theirs */
    put_text_as("five", 1000, 0);
    put_text_as("six", 1000, 0);
    put_text_as("seven", 1000, 0);
    KCHECK_EQ(clipboard_history_list(list, 8, 1000), 4);        /* 3 + the pin */
    KCHECK(strcmp(list[3].preview, "two") == 0 && list[3].pinned == 1);
    int64_t again = clipboard_history_restore(two, 9, 1000);
    KCHECK(again > 0);
    KCHECK_EQ(clipboard_get(CLIPBOARD_TEXT, buffer, sizeof buffer, NULL, false), 3);
    KCHECK(memcmp(buffer, "two", 3) == 0);
    KCHECK_EQ(clipboard_history_list(list, 8, 1000), 4);        /* moved, not doubled */
    KCHECK(strcmp(list[0].preview, "two") == 0 && list[0].id == (uint64_t)again);
    KCHECK_EQ(clipboard_history_restore(12345678, 9, 1000), -ENOENT);
    KCHECK_EQ(clipboard_history_restore(again, 9, 1001), -ENOENT);

    /* delete one; clear leaves the pin; off forgets the rest */
    KCHECK_EQ(clipboard_history_delete(list[1].id, 1000), 0);
    KCHECK_EQ(clipboard_history_delete(list[1].id, 1000), -ENOENT);
    KCHECK_EQ(clipboard_history_list(list, 8, 1000), 3);
    KCHECK_EQ(clipboard_history_clear(1000, false), 2);
    KCHECK_EQ(clipboard_history_list(list, 8, 1000), 1);
    KCHECK(list[0].pinned == 1);
    struct clipboard_history_config off = { 0, 3, 1, 0 };
    KCHECK_EQ(clipboard_history_config_set(&off, 1000), 0);
    put_text_as("while off", 1000, 0);
    KCHECK_EQ(clipboard_history_list(list, 8, 1000), 1);        /* only the pin */
    KCHECK_EQ(clipboard_history_clear(1000, true), 1);
    KCHECK_EQ(clipboard_history_bytes(), 0);
    clipboard_clear(0);
    KCHECK_EQ(clipboard_held(), held_before);                   /* every byte back */
}

/* A clip bigger than CLIPBOARD_HISTORY_ITEM_MAX is copied as usual but not
 * kept; the preview never cuts a UTF-8 character; pins are capped. */
KTEST(clipboard_history_skips_big_clips_and_caps_pins)
{
    struct clipboard_history_entry *list = kmalloc(sizeof *list * 32);
    KCHECK(list != NULL);
    if (list == NULL)
        return;
    KCHECK_EQ(history_on(1000, CLIPBOARD_HISTORY_MAX, true), 0);
    size_t big = CLIPBOARD_HISTORY_ITEM_MAX + 1;
    char *text = kmalloc(big + 1);
    KCHECK(text != NULL);
    if (text != NULL) {
        memset(text, 'a', big);
        text[big] = '\0';
        KCHECK(put_text_as(text, 1000, 0) > 0);
        KCHECK_EQ(clipboard_history_list(list, 32, 1000), 0);
        /* 126 'a's then "é" (2 bytes): only 127 bytes fit with the '\0',
         * so the "é" is left out whole */
        memset(text, 'a', 126);
        memcpy(text + 126, "\xc3\xa9zz", 5);
        KCHECK(put_text_as(text, 1000, 0) > 0);
        KCHECK_EQ(clipboard_history_list(list, 32, 1000), 1);
        KCHECK_EQ(strlen(list[0].preview), 126);
        kfree(text);
    }
    for (int i = 0; i < 30; i++) {
        char t[16] = "item ";
        t[5] = (char)('a' + i % 26);
        t[6] = (char)('0' + i / 26);
        KCHECK(put_text_as(t, 1000, 0) > 0);
    }
    int64_t n = clipboard_history_list(list, 32, 1000);
    KCHECK_EQ(n, 31);
    int pinned = 0;
    for (int64_t i = 0; i < n; i++)
        if (clipboard_history_pin(list[i].id, true, 1000) == 0)
            pinned++;
    KCHECK_EQ(pinned, (int)CLIPBOARD_HISTORY_PINS_MAX);
    KCHECK_EQ(clipboard_history_clear(1000, true), 31);
    struct clipboard_history_config off = { 0, 25, 1, 0 };
    KCHECK_EQ(clipboard_history_config_set(&off, 1000), 0);
    clipboard_clear(0);
    kfree(list);
}

/* Log-out: the history is switched off; with clear_at_logout the items
 * not pinned are forgotten and pins stay for the same person; another
 * account starting to use it forgets the first one's items, pins too. */
KTEST(clipboard_history_ends_with_the_session)
{
    struct clipboard_history_entry list[8];
    KCHECK_EQ(history_on(1000, 10, true), 0);
    put_text_as("kept", 1000, 0);
    put_text_as("forgotten", 1000, 0);
    KCHECK_EQ(clipboard_history_list(list, 8, 1000), 2);
    KCHECK_EQ(clipboard_history_pin(list[1].id, true, 1000), 0);
    clipboard_history_logout(1000);
    struct clipboard_history_config c;
    clipboard_history_config_get(&c, 1000);
    KCHECK(c.enabled == 0);
    put_text_as("after", 1000, 0);                      /* off now: not kept */
    KCHECK_EQ(clipboard_history_list(list, 8, 1000), 1);
    KCHECK(strcmp(list[0].preview, "kept") == 0);
    /* without clear_at_logout the unpinned items stay too */
    KCHECK_EQ(history_on(1000, 10, false), 0);
    put_text_as("stays", 1000, 0);
    clipboard_history_logout(1000);
    KCHECK_EQ(clipboard_history_list(list, 8, 1000), 2);
    /* someone else logs in and turns it on: the first one's are gone */
    KCHECK_EQ(history_on(1001, 10, true), 0);
    KCHECK_EQ(clipboard_history_list(list, 8, 1000), 0);
    KCHECK_EQ(clipboard_history_bytes(), 0);
    clipboard_history_logout(1001);
    clipboard_clear(0);
}

/* A person who kept their history at log-out ("clear at log-out: no",
 * and a pin): the next person's login forgets it all, though they never
 * touch the history's settings (fresh review: CONFIG_GET shows them the
 * defaults, so their desktop never sends CONFIG_SET, and the first
 * person's clips stayed in memory). The same person back keeps theirs. */
KTEST(clipboard_history_is_forgotten_when_another_person_logs_in)
{
    struct clipboard_history_entry list[8];
    KCHECK_EQ(history_on(1000, 10, false), 0);
    put_text_as("pinned", 1000, 0);
    put_text_as("kept", 1000, 0);
    KCHECK_EQ(clipboard_history_list(list, 8, 1000), 2);
    KCHECK_EQ(clipboard_history_pin(list[1].id, true, 1000), 0);
    clipboard_history_logout(1000);
    clipboard_history_login(1000);                      /* the same one back */
    KCHECK_EQ(clipboard_history_list(list, 8, 1000), 2);
    clipboard_history_logout(1000);
    KCHECK(clipboard_history_bytes() > 0);
    clipboard_history_login(1001);                      /* someone else */
    KCHECK_EQ(clipboard_history_list(list, 8, 1000), 0);
    KCHECK_EQ(clipboard_history_bytes(), 0);
    clipboard_history_logout(1001);
    clipboard_clear(0);
}

/* Root is uid 0: before anyone configured the history (and after a
 * log-out), its CONFIG_GET reads the defaults - which CONFIG_SET takes
 * back - not a zeroed config (uid 0 once meant "nobody"). */
KTEST(clipboard_history_config_reads_back_for_root_too)
{
    clipboard_history_logout(1000);     /* nobody's config, as after a log-out */
    struct clipboard_history_config c;
    KCHECK_EQ(clipboard_history_config_get(&c, 0), 0);
    KCHECK(c.enabled == 0 && c.max_items == 25 && c.clear_at_logout == 1);
    KCHECK_EQ(clipboard_history_config_set(&c, 0), 0);
    struct clipboard_history_config back;
    KCHECK_EQ(clipboard_history_config_get(&back, 0), 0);
    KCHECK(back.max_items == 25 && back.enabled == 0);
    clipboard_history_logout(0);
    KCHECK_EQ(clipboard_history_config_get(&back, 0), 0);
    KCHECK(back.max_items == 25);       /* nobody's again: the defaults */
}

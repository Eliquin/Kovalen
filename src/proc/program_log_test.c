/*
 * program_log_test.c - tests for SYS_LOG (proc/program_log.c, K144): the
 * cleaning of a line and the rate limit on their own, then a real
 * program (`syscalltest log`, user/programs/syscalltest.c) writing into
 * the kernel log, read back from the log's stream: the kernel's tag,
 * control characters, the length cap, the rate limit's "N lines
 * dropped", and the uid of an ordinary account.
 */
#include "test/ktest.h"
#include "proc/program_log.h"
#include "proc/process.h"
#include "proc/cred.h"
#include "abi/log.h"
#include "drivers/timer.h"
#include "lib/klog.h"
#include "lib/kprintf.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "proc/syscall_process.h"

/* ------------------------------------------------------- on their own -- */

static size_t clean(char *buffer, size_t size, const char *text, size_t length)
{
    memset(buffer, 0, size);
    memcpy(buffer, text, length);
    size_t n = program_log_clean(buffer, length);
    buffer[n] = '\0';
    return n;
}

KTEST(a_program_log_line_is_one_safe_line)
{
    char b[64];
    KCHECK_EQ(clean(b, sizeof b, "plain text", 10), 10);
    KCHECK_STR_EQ(b, "plain text");
    /* A newline can't start a line with a forged tag; escapes and DEL go. */
    KCHECK_EQ(clean(b, sizeof b, "a\nfiles[1] uid 0: b", 19), 19);
    KCHECK_STR_EQ(b, "a?files[1] uid 0: b");
    KCHECK_EQ(clean(b, sizeof b, "\x1b[2J\r\t\x7f", 7), 7);
    KCHECK_STR_EQ(b, "?[2J???");
    /* A '\0' ends it. */
    KCHECK_EQ(clean(b, sizeof b, "ab\0cd", 5), 2);
    /* UTF-8 stays; C1 controls, bidi overrides, separators, malformed
     * and overlong sequences don't. */
    KCHECK_EQ(clean(b, sizeof b, "caf\xc3\xa9", 5), 5);
    KCHECK_STR_EQ(b, "caf\xc3\xa9");
    KCHECK_EQ(clean(b, sizeof b, "\xc2\x85x", 3), 3);
    KCHECK_STR_EQ(b, "??x");
    KCHECK_EQ(clean(b, sizeof b, "\xe2\x80\xae" "abc", 6), 6);         /* U+202E */
    KCHECK_STR_EQ(b, "???abc");
    KCHECK_EQ(clean(b, sizeof b, "\xe2\x80\xa8", 3), 3);               /* U+2028 */
    KCHECK_STR_EQ(b, "???");
    KCHECK_EQ(clean(b, sizeof b, "\x80\xff\xc0\xaf", 4), 4);           /* stray, invalid, overlong */
    KCHECK_STR_EQ(b, "????");
    KCHECK_EQ(clean(b, sizeof b, "x\xe2\x82", 3), 3);                 /* cut short */
    KCHECK_STR_EQ(b, "x??");
    KCHECK_EQ(clean(b, sizeof b, "\xed\xa0\x80", 3), 3);               /* a surrogate */
    KCHECK_STR_EQ(b, "???");
    KCHECK_EQ(clean(b, sizeof b, "\xf0\x9f\x98\x80", 4), 4);           /* an emoji stays */
    KCHECK_STR_EQ(b, "\xf0\x9f\x98\x80");
    /* What shows as nothing goes too: two names that look alike are
     * alike (U+200B, U+200C, U+200D, U+2060, U+2064, U+FEFF, U+180E,
     * U+00AD). Their neighbours stay. */
    KCHECK_EQ(clean(b, sizeof b, "a\xe2\x80\x8b" "b", 5), 5);
    KCHECK_STR_EQ(b, "a???b");
    KCHECK_EQ(clean(b, sizeof b, "\xe2\x80\x8c\xe2\x80\x8d", 6), 6);
    KCHECK_STR_EQ(b, "??????");
    KCHECK_EQ(clean(b, sizeof b, "\xe2\x81\xa0\xe2\x81\xa4", 6), 6);
    KCHECK_STR_EQ(b, "??????");
    KCHECK_EQ(clean(b, sizeof b, "\xef\xbb\xbf" "x", 4), 4);
    KCHECK_STR_EQ(b, "???x");
    KCHECK_EQ(clean(b, sizeof b, "\xe1\xa0\x8e\xc2\xad", 5), 5);
    KCHECK_STR_EQ(b, "?????");
    KCHECK_EQ(clean(b, sizeof b, "\xe2\x80\x8a\xe2\x81\xa5\xef\xbb\xbe", 9), 9);
    KCHECK_STR_EQ(b, "\xe2\x80\x8a\xe2\x81\xa5\xef\xbb\xbe"); /* U+200A, U+2065, U+FEFE */
}

/* K889: initk's INIT_LOG lines follow the same rule as every program's:
 * C1 controls (here CSI, 0x9b, a terminal's escape) and malformed UTF-8
 * become '?', a '\0' ends the line. */
KTEST(an_init_log_line_is_one_safe_line_too)
{
    char line[64] = "svc \xc2\x9b" "2J\x9b" "0m \xe2\x82\xac \xc0\xaf\n end";
    size_t n = init_log_text(line, strlen(line));
    KCHECK_STR_EQ(line, "svc ??2J?0m \xe2\x82\xac ??? end");
    KCHECK_EQ(n, strlen(line));
    char cut[16] = "ok\0hidden";
    KCHECK_EQ(init_log_text(cut, 9), 2);
    KCHECK_STR_EQ(cut, "ok");
}

KTEST(the_program_log_bucket_gives_a_burst_then_a_steady_rate)
{
    struct program_log_bucket b = { 0, 0, 0 };
    uint64_t t = 1000;
    for (unsigned i = 0; i < LOG_BURST; i++)
        KCHECK(program_log_take(&b, t));
    KCHECK(!program_log_take(&b, t));
    KCHECK(!program_log_take(&b, t + LOG_REFILL_MS - 1));
    KCHECK_EQ(b.dropped, 2);
    /* One token per LOG_REFILL_MS since the first was taken. */
    KCHECK(program_log_take(&b, t + LOG_REFILL_MS));
    KCHECK(!program_log_take(&b, t + LOG_REFILL_MS));
    KCHECK(program_log_take(&b, t + 2 * LOG_REFILL_MS + 10));
    KCHECK(!program_log_take(&b, t + 3 * LOG_REFILL_MS - 1));
    KCHECK(program_log_take(&b, t + 3 * LOG_REFILL_MS));
    KCHECK_EQ(b.dropped, 4);            /* counted; reporting is the caller's */
    /* A long quiet time fills it again, not beyond LOG_BURST. */
    t += 1000000;
    for (unsigned i = 0; i < LOG_BURST; i++)
        KCHECK(program_log_take(&b, t));
    KCHECK(!program_log_take(&b, t));
}

/* --------------------------------------------------- from a program -- */

static int run_as(const char *mode, struct cred cred, int64_t *pid)
{
    const char *argv[] = { "syscalltest", mode };
    struct process *p;
    int err = process_spawn_as(argv[0], argv, 2, NULL, "/", 0, &cred, &p);
    if (err < 0)
        return err;
    *pid = process_pid(p);
    int code = -99999;
    if (process_wait(p, &code, false, timer_deadline_ms(60000)) < 0) {
        process_kill(p);
        process_wait(p, &code, false, WAIT_FOREVER);
        code = -99999;
    }
    process_release(p);
    return code;
}

static char stream_text[48 * 1024];

/* Everything logged since `position`, '\0'-terminated. */
static size_t read_since(uint64_t position)
{
    uint64_t lost = 0;
    size_t n = klog_stream_read(&position, stream_text, sizeof stream_text - 1, &lost);
    stream_text[n] = '\0';
    return n;
}

static size_t count_of(const char *text, const char *what)
{
    size_t count = 0;
    for (const char *at = strstr(text, what); at != NULL; at = strstr(at + 1, what))
        count++;
    return count;
}

KTEST(a_program_logs_tagged_capped_and_rate_limited_lines)
{
    struct klog_counts before, after;
    klog_get_counts(&before);
    uint64_t position = klog_stream_position();
    struct klog_entries_info info;
    struct klog_entry none;
    klog_entries(UINT64_MAX, &none, 1, &info);
    uint64_t first = info.next;
    int64_t pid = 0;
    KCHECK_EQ(run_as("log", CRED_ROOT, &pid), 0);
    klog_get_counts(&after);
    read_since(position);
    const char *text = stream_text;

    char tag[64], want[512];
    ksnprintf(tag, sizeof tag, "syscalltest[%ld] uid 0: ", (long)pid);
    /* The kernel's tag, then the text. */
    ksnprintf(want, sizeof want, "[ INFO ] %sktest-log plain line\n", tag);
    KCHECK(strstr(text, want) != NULL);
    /* As records (K444): the tag is the source, given by the kernel, and
     * the text is the program's alone - its forged "initk[1] uid 0: "
     * stays in the text. */
    static struct klog_entry got[128];
    size_t n_entries = klog_entries(first, got, 128, &info);
    char source[64];
    ksnprintf(source, sizeof source, "syscalltest[%ld] uid 0", (long)pid);
    bool plain = false, forged = false;
    for (size_t i = 0; i < n_entries; i++) {
        if (strcmp(got[i].source, source) != 0)
            continue;
        plain |= strcmp(got[i].text, "ktest-log plain line") == 0;
        forged |= strncmp(got[i].text, "ktest-log forged?initk[1] uid 0: ", 33) == 0;
    }
    KCHECK(plain);
    KCHECK(forged);
    /* One line, whatever the program put in it. */
    ksnprintf(want, sizeof want, "[ WARN ] %sktest-log forged?initk[1] uid 0: fake?[2J???" "?!\n",
              tag);
    KCHECK(strstr(text, want) != NULL);
    KCHECK(strstr(text, "\ninitk[1]") == NULL);
    /* Cut at LOG_LINE_MAX. */
    int n = (int)ksnprintf(want, sizeof want, "%sktest-log long ", tag);
    for (unsigned i = 15; i < LOG_LINE_MAX; i++)
        want[n++] = 'L';
    want[n++] = '\n';
    want[n] = '\0';
    KCHECK(strstr(text, want) != NULL);
    ksnprintf(want, sizeof want, "%sktest-log nul\n", tag);
    KCHECK(strstr(text, want) != NULL);
    KCHECK(strstr(text, "hidden") == NULL);
    /* A problem is a [FAILED] line, counted as one. */
    ksnprintf(want, sizeof want, "[FAILED] %sktest-log problem 42\n", tag);
    KCHECK(strstr(text, want) != NULL);
    KCHECK(after.fail >= before.fail + 1);
    KCHECK(after.warn >= before.warn + 3);  /* forged, and the two "dropped" */

    /* The floods (40 lines, a pause, a line, 30 lines): what didn't get
     * through is said, each line counted once - in front of the next line
     * that got through, and at the program's end. (A slow console can let
     * a refill in during a flood: then a flood has two notes.) */
    size_t sent = count_of(text, "ktest-log flood ");
    size_t second = count_of(text, "ktest-log second flood ");
    KCHECK(sent >= LOG_BURST - 5 && sent < 40);
    KCHECK(second < 30);
    uint64_t said = 0;
    const char *first_note = NULL;
    size_t tag_length = strlen(tag);
    for (const char *at = strstr(text, tag); at != NULL; at = strstr(at + 1, tag)) {
        const char *p = at + tag_length;
        uint64_t value = 0;
        while (*p >= '0' && *p <= '9')
            value = value * 10 + (uint64_t)(*p++ - '0');
        if (p == at + tag_length || (strncmp(p, " lines dropped", 14) != 0 &&
                                     strncmp(p, " line dropped", 13) != 0))
            continue;
        if (first_note == NULL)
            first_note = at;
        said += value;
    }
    KCHECK_EQ(said, (40 - sent) + (30 - second));
    const char *after_flood = strstr(text, "ktest-log after the flood");
    KCHECK(first_note != NULL && after_flood != NULL && first_note < after_flood);
    KCHECK(strstr(text, "at once) before it ended\n") != NULL);
}

KTEST(a_program_log_line_carries_the_account_that_wrote_it)
{
    uint64_t position = klog_stream_position();
    int64_t pid = 0;
    KCHECK_EQ(run_as("log-user", CRED_USER, &pid), 0);
    read_since(position);
    char want[128];
    ksnprintf(want, sizeof want, "syscalltest[%ld] uid %u: ktest-log user line\n", (long)pid,
              UID_USER);
    KCHECK(strstr(stream_text, want) != NULL);
}

/*
 * capture_test.c - the microphone (docs/AUDIO.md): who may record
 * (mic_access.c: the rules, the questions, the store file's text) and the
 * capture streams (capture.c) on the real driver - QEMU's intel-hda with
 * hda-duplex, whose line in is what records there (tests/run-tests.sh;
 * with a tone fed in when the host can, else silence at the real rate).
 *
 * The tests that need a microphone print "SKIPPED" without one (a run
 * without intel-hda) - and FAIL when the run fed the line in a tone
 * (tests/run-tests.sh: Kovalen/mic-tone on the host disk), since then
 * a microphone is there to be found. The permission table is the
 * in-memory one (mic_test_reset(false)): nothing here touches the
 * security store's file, except the one test that checks it is written.
 */
#include "test/ktest.h"
#include "drivers/audio/capture.h"
#include "drivers/audio/mic_access.h"
#include "drivers/audio/audio.h"
#include "drivers/timer.h"
#include "proc/process.h"
#include "proc/object.h"
#include "proc/cred.h"
#include "proc/syscall_audio.h"
#include "session/session.h"
#include "net/netaccess.h"
#include "security/security.h"
#include "security/device_access.h"
#include "sched/thread.h"
#include "fs/vfs.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/kprintf.h"

/* ------------------------------------------------ the store's text -- */

KTEST(mic_store_text_round_trips)
{
    struct devaccess_entry in[3] = {
        { true, true, 1000, "app:recorder" },
        { true, false, 1001, "bin:sometool" },
        { true, true, 1000, "path:/home/ana/tools/rec" },
    };
    char text[512];
    size_t n = mic_format(in, 3, text, sizeof text);
    KCHECK(n > 0 && n < sizeof text);
    KCHECK_STR_EQ(text, "kovalen microphone v1\n"
                        "allow 1000 app:recorder\n"
                        "deny 1001 bin:sometool\n"
                        "allow 1000 path:/home/ana/tools/rec\n"
                        "end\n");
    struct devaccess_entry out[4];
    size_t count = 0;
    KCHECK_EQ(mic_parse(text, n, out, 4, &count), 0);
    KCHECK_EQ(count, 3);
    for (size_t i = 0; i < 3; i++) {
        KCHECK_EQ(out[i].allowed, in[i].allowed);
        KCHECK_EQ(out[i].uid, in[i].uid);
        KCHECK_STR_EQ(out[i].subject, in[i].subject);
    }
    /* An empty table is a header and the end line. */
    n = mic_format(in, 0, text, sizeof text);
    KCHECK_EQ(mic_parse(text, n, out, 4, &count), 0);
    KCHECK_EQ(count, 0);
}

KTEST(mic_store_refuses_every_damaged_file)
{
    static const char *const bad[] = {
        "",
        "kovalen microphone v1\n",                                  /* cut: no end */
        "kovalen microphone v1\nallow 1000 app:a\n",                /* cut */
        "kovalen microphone v2\nend\n",                             /* another version */
        "kovalen microphone v1\nallow 1000 app:a\nend\nallow 1000 app:b\n",   /* after end */
        "kovalen microphone v1\nmaybe 1000 app:a\nend\n",
        "kovalen microphone v1\nallow 01000 app:a\nend\n",          /* leading zero */
        "kovalen microphone v1\nallow -1 app:a\nend\n",
        "kovalen microphone v1\nallow 99999999999 app:a\nend\n",    /* > 32 bits */
        "kovalen microphone v1\nallow 1000 sys:a\nend\n",           /* no such kind */
        "kovalen microphone v1\nallow 1000 app:\nend\n",            /* empty name */
        "kovalen microphone v1\nallow 1000 app:a\tb\nend\n",        /* a control char */
        "kovalen microphone v1\nallow 1000 app:a\nallow 1000 app:a\nend\n",  /* twice */
        "kovalen microphone v1\nallow 1000 app:a\nend",             /* no last newline */
        "kovalen microphone v1\nallow  1000 app:a\nend\n",          /* two spaces */
        "kovalen microphone v1\nallow 1000\nend\n",
        "kovalen microphone v1\nallow 1000 app:abcdefghijabcdefghijabcdefghijabcdefghijabcdefgh\n"
        "end\n",                                                    /* too long */
    };
    struct devaccess_entry out[4];
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        size_t count = 99;
        int err = mic_parse(bad[i], strlen(bad[i]), out, 4, &count);
        if (err != -EINVAL)
            kprintf("  mic store: file %lu was taken: \"%s\"\n", (unsigned long)i, bad[i]);
        KCHECK_EQ(err, -EINVAL);
    }
    /* More lines than the table holds; a 0 byte inside. */
    const char *five = "kovalen microphone v1\nallow 1 app:a\nallow 1 app:b\nallow 1 app:c\n"
                       "allow 1 app:d\nallow 1 app:e\nend\n";
    size_t count;
    KCHECK_EQ(mic_parse(five, strlen(five), out, 4, &count), -EINVAL);
    const char nul[] = "kovalen microphone v1\nallow 1000 app:a\0b\nend\n";
    KCHECK_EQ(mic_parse(nul, sizeof nul - 1, out, 4, &count), -EINVAL);
    /* The subjects themselves. */
    KCHECK(mic_subject_valid("app:recorder"));
    KCHECK(mic_subject_valid("bin:recorder"));
    KCHECK(mic_subject_valid("path:/home/x/a b"));
    KCHECK(!mic_subject_valid("app:"));
    KCHECK(!mic_subject_valid("recorder"));
    KCHECK(!mic_subject_valid("path:relative"));
    KCHECK(!mic_subject_valid("app:a\x7f"));
    KCHECK(!mic_subject_valid("app:../x"));         /* a name, not a path */
    KCHECK(!mic_subject_valid("bin:a/b"));
}

/* ------------------------------------------------------- the rules -- */

static enum audio_mic_access access_of(uint32_t uid, const char *subject, char *rule)
{
    uint32_t quiet;
    return mic_access(uid, subject, &quiet, rule, 96);
}

static uint32_t question_for(uint32_t uid, const char *subject)
{
    struct audio_mic_question q[AUDIO_MIC_QUESTIONS_MAX];
    size_t n = mic_questions(0, q, AUDIO_MIC_QUESTIONS_MAX);
    for (size_t i = 0; i < n && i < AUDIO_MIC_QUESTIONS_MAX; i++)
        if (q[i].uid == uid && strcmp(q[i].subject, subject) == 0)
            return q[i].id;
    return 0;
}

KTEST(mic_rules_follow_the_persons_answers)
{
    mic_test_reset(false);
    char rule[96];
    KCHECK_EQ(access_of(0, "bin:anything", rule), AUDIO_MIC_ACCESS_ALLOWED);
    KCHECK(strstr(rule, "root") != NULL);
    KCHECK_EQ(access_of(5, "bin:netk", rule), AUDIO_MIC_ACCESS_REFUSED);
    KCHECK(strstr(rule, "service") != NULL);
    KCHECK_EQ(mic_ask(5, "bin:netk", 1, "netk"), -EPERM);
    KCHECK_EQ(mic_ask(0, "bin:x", 1, "x"), -EPERM);         /* root needs no question */
    KCHECK_EQ(access_of(1000, "app:recorder", rule), AUDIO_MIC_ACCESS_NOT_ASKED);
    KCHECK(!mic_allowed_now(1000, "app:recorder"));
    KCHECK_EQ(mic_ask(1000, "app:recorder", 42, "recorder"), 0);
    KCHECK_EQ(access_of(1000, "app:recorder", rule), AUDIO_MIC_ACCESS_ASKING);
    uint32_t id = question_for(1000, "app:recorder");
    KCHECK(id != 0);
    /* Another account sees no question of this one, and can't answer it. */
    struct audio_mic_question q[AUDIO_MIC_QUESTIONS_MAX];
    KCHECK_EQ(mic_questions(1001, q, AUDIO_MIC_QUESTIONS_MAX), 0);
    KCHECK_EQ(mic_questions(1000, q, AUDIO_MIC_QUESTIONS_MAX), 1);
    KCHECK_EQ(q[0].pid, 42);
    KCHECK_STR_EQ(q[0].program, "recorder");
    KCHECK_EQ(mic_answer(id, AUDIO_MIC_ALLOW, 1001, NULL), -EPERM);
    KCHECK_EQ(mic_answer(id, AUDIO_MIC_ALLOW, 1000, NULL), 0);
    KCHECK_EQ(mic_answer(id, AUDIO_MIC_ALLOW, 1000, NULL), -ENOENT);    /* answered */
    KCHECK_EQ(access_of(1000, "app:recorder", rule), AUDIO_MIC_ACCESS_ALLOWED);
    KCHECK(mic_allowed_now(1000, "app:recorder"));
    KCHECK_EQ(mic_ask(1000, "app:recorder", 42, "recorder"), -EALREADY);
    /* Per account: the same app of another account is not allowed. */
    KCHECK_EQ(access_of(1001, "app:recorder", rule), AUDIO_MIC_ACCESS_NOT_ASKED);
    /* Settings: deny, then forget. */
    KCHECK_EQ(mic_set(1000, "app:recorder", true, true), 0);
    KCHECK_EQ(access_of(1000, "app:recorder", rule), AUDIO_MIC_ACCESS_DENIED);
    KCHECK(strstr(rule, "Settings") != NULL);
    KCHECK(!mic_allowed_now(1000, "app:recorder"));
    KCHECK_EQ(mic_set(1000, "app:recorder", false, true), 0);
    KCHECK_EQ(access_of(1000, "app:recorder", rule), AUDIO_MIC_ACCESS_NOT_ASKED);
    KCHECK_EQ(mic_set(1000, "app:recorder", false, true), -ENOENT);
    KCHECK_EQ(mic_set(1000, "nonsense", true, true), -EINVAL);
    /* "Don't allow" is remembered too. */
    KCHECK_EQ(mic_ask(1000, "bin:tool", 43, "tool"), 0);
    KCHECK_EQ(mic_answer(question_for(1000, "bin:tool"), AUDIO_MIC_DENY, 0, NULL), 0);
    KCHECK_EQ(access_of(1000, "bin:tool", rule), AUDIO_MIC_ACCESS_DENIED);
    KCHECK_EQ(mic_ask(1000, "bin:tool", 43, "tool"), -EALREADY);
    /* The list: what this account may see, and which record now. */
    struct audio_mic_app apps[4];
    KCHECK_EQ(mic_apps(1000, apps, 4, NULL), 1);
    KCHECK_STR_EQ(apps[0].subject, "bin:tool");
    KCHECK_EQ(apps[0].flags & AUDIO_MIC_APP_ALLOWED, 0);
    KCHECK_EQ(mic_apps(1001, apps, 4, NULL), 0);
    KCHECK_EQ(mic_apps(0, apps, 4, NULL), 1);
    mic_test_reset(false);
}

KTEST(mic_questions_closed_unanswered_wait_and_are_limited)
{
    mic_test_reset(false);
    char rule[96];
    uint32_t quiet = 0;
    KCHECK_EQ(mic_ask(1000, "app:a", 1, "a"), 0);
    KCHECK_EQ(mic_answer(question_for(1000, "app:a"), AUDIO_MIC_NOT_NOW, 1000, NULL), 0);
    KCHECK_EQ(mic_access(1000, "app:a", &quiet, rule, sizeof rule), AUDIO_MIC_ACCESS_QUIET);
    KCHECK(quiet > 25000 && quiet <= AUDIO_MIC_ASK_QUIET_MS);
    KCHECK_EQ(mic_ask(1000, "app:a", 1, "a"), -EAGAIN);
    struct audio_mic_app apps[2];
    KCHECK_EQ(mic_apps(0, apps, 2, NULL), 0);                /* nothing remembered */
    /* AUDIO_MIC_QUESTIONS_MAX questions wait at most (of as many
     * accounts: each has its share, below). */
    char subject[16];
    for (unsigned i = 0; i < AUDIO_MIC_QUESTIONS_MAX; i++) {
        ksnprintf(subject, sizeof subject, "app:q%u", i);
        KCHECK_EQ(mic_ask(1100 + i, subject, 1, "q"), 0);
    }
    KCHECK_EQ(mic_ask(1200, "app:one-more", 1, "q"), -EBUSY);
    struct audio_mic_question q[AUDIO_MIC_QUESTIONS_MAX];
    KCHECK_EQ(mic_questions(0, q, 2), AUDIO_MIC_QUESTIONS_MAX);  /* the count, cut copy */
    mic_test_reset(false);
}

/* ------------------------------------------------- capture streams -- */

static bool have_mic(void)
{
    audio_wait_ready(5000);
    uint32_t flags, streams;
    char source[32];
    capture_mic_state(&flags, &streams, source, sizeof source);
    return (flags & AUDIO_MIC_PRESENT) != 0;
}

static bool tone_fed(void)
{
    struct file_info info;
    return vfs_stat("/disk/Kovalen/mic-tone", &info) == 0;
}

/* A test that needs a microphone: true if there is one; else it says
 * SKIPPED - and fails if the run fed a tone (a microphone was meant to
 * be there). */
static bool need_mic(struct ktest_context *ktest_ctx, const char *test)
{
    if (have_mic())
        return true;
    kprintf("  SKIPPED: %s: no microphone (QEMU: -device intel-hda -device hda-duplex)\n",
            test);
    if (tone_fed())
        ktest_fail(ktest_ctx, __FILE__, __LINE__,
                   "the run fed the line in a tone, but there is no microphone");
    return false;
}

#define NEED_MIC() do { if (!need_mic(ktest_ctx, __func__)) return; } while (0)

static struct capture_who kernel_who(int64_t pid)
{
    struct capture_who who;
    capture_who_of(NULL, &who);
    who.pid = pid;
    return who;
}

static struct capture_who user_who(int64_t pid, const char *subject)
{
    struct capture_who who;
    memset(&who, 0, sizeof who);
    who.pid = pid;
    who.uid = UID_USER;
    strlcpy(who.subject, subject, sizeof who.subject);
    strlcpy(who.name, "captest", sizeof who.name);
    return who;
}

static struct audio_capture_config config_of(uint32_t channels, uint32_t ms)
{
    struct audio_capture_config c;
    memset(&c, 0, sizeof c);
    c.channels = channels;
    c.buffer_ms = ms;
    return c;
}

/* Read `frames` frames with AUDIO_READ_WAIT; the bytes read or an error. */
static int64_t read_frames(struct kobject *s, int16_t *buffer, size_t frames, unsigned channels)
{
    size_t want = frames * channels * 2, got = 0;
    while (got < want) {
        int64_t n = capture_read(s, (uint8_t *)buffer + got, want - got, AUDIO_READ_WAIT, false);
        if (n <= 0)
            return got > 0 ? (int64_t)got : n;
        got += (size_t)n;
    }
    return (int64_t)got;
}

static bool wait_for(bool (*condition)(void), unsigned ms)
{
    for (unsigned i = 0; i < ms / 10; i++) {
        if (condition())
            return true;
        thread_sleep_ms(10);
    }
    return condition();
}

/* Is `pid` in the indicator's list? *streams: its live streams (0: it
 * ended lately). Programs that ended in earlier tests may be listed too. */
static bool listed(int64_t pid, uint32_t *streams)
{
    static struct audio_capture_entry list[AUDIO_CAPTURE_LIST_MAX];
    size_t n = capture_list(list, AUDIO_CAPTURE_LIST_MAX);
    for (size_t i = 0; i < n && i < AUDIO_CAPTURE_LIST_MAX; i++)
        if (list[i].pid == pid) {
            if (streams != NULL)
                *streams = list[i].streams;
            return true;
        }
    return false;
}

/* Live programs in the list (streams > 0). */
static size_t live_programs(const struct audio_capture_entry *list, size_t n)
{
    size_t live = 0;
    for (size_t i = 0; i < n && i < AUDIO_CAPTURE_LIST_MAX; i++)
        live += list[i].streams > 0;
    return live;
}

static bool no_streams(void) { return capture_test_streams() == 0; }
static bool one_stream(void) { return capture_test_streams() == 1; }
static bool input_stopped(void) { return !capture_test_running(); }

KTEST(capture_refuses_bad_configurations_and_no_device)
{
    struct capture_who who = kernel_who(1);
    struct kobject *s;
    struct audio_capture_config c = config_of(3, 0);
    KCHECK_EQ(capture_open(&who, &c, &s), -EINVAL);
    c = config_of(1, 50);
    KCHECK_EQ(capture_open(&who, &c, &s), -EINVAL);
    c = config_of(2, 5000);
    KCHECK_EQ(capture_open(&who, &c, &s), -EINVAL);
    c = config_of(1, 0);
    c.reserved[0] = 1;
    KCHECK_EQ(capture_open(&who, &c, &s), -EINVAL);
    /* K662: a rate from 8000 to 48000 (0: 48000); nothing else. */
    c = config_of(1, 0);
    c.rate = AUDIO_CAPTURE_RATE_MIN - 1;
    KCHECK_EQ(capture_open(&who, &c, &s), -EINVAL);
    c.rate = AUDIO_CAPTURE_RATE_MAX + 1;
    KCHECK_EQ(capture_open(&who, &c, &s), -EINVAL);
    c.rate = 0xffffffffu;
    KCHECK_EQ(capture_open(&who, &c, &s), -EINVAL);
    if (!have_mic()) {
        c = config_of(1, 0);
        KCHECK_EQ(capture_open(&who, &c, &s), -ENODEV);
        need_mic(ktest_ctx, __func__);          /* says so; fails if one was meant */
    }
}

KTEST(capture_records_reads_and_stops_the_input_when_closed)
{
    NEED_MIC();
    struct capture_who who = kernel_who(9001);
    struct audio_capture_config c = config_of(1, 0);
    struct kobject *s;
    KCHECK_EQ(capture_open(&who, &c, &s), 0);
    KCHECK_EQ(capture_test_streams(), 1);
    static int16_t buffer[48000 * 2];
    uint64_t start = timer_uptime_ms();
    /* A third of a second, mono; it takes about that long: the input
     * runs at the real rate. */
    KCHECK_EQ(read_frames(s, buffer, 16000, 1), 32000);
    uint64_t took = timer_uptime_ms() - start;
    if (took < 250 || took >= 3000)
        kprintf("  a third of a second of sound took %lu ms to record\n", (unsigned long)took);
    KCHECK(took >= 250 && took < 3000);
    KCHECK_EQ(capture_read(s, buffer, 3, 0, false), -EINVAL);  /* not a whole frame */
    struct audio_capture_status st;
    KCHECK_EQ(capture_status(s, &st), 0);
    KCHECK(st.flags & AUDIO_CAPTURE_FLAG_RUNNING);
    KCHECK_EQ(st.read_frames, 16000);
    KCHECK(st.captured_frames >= 16000);
    KCHECK_EQ(st.buffer_frames, 48000);         /* the default second */
    KCHECK_EQ(st.channels, 1);
    KCHECK(st.source[0] != '\0');
    /* The indicator's list: one program recording, the kernel - first. */
    struct audio_capture_entry list[AUDIO_CAPTURE_LIST_MAX];
    size_t listed_n = capture_list(list, AUDIO_CAPTURE_LIST_MAX);
    KCHECK_EQ(live_programs(list, listed_n), 1);
    KCHECK_EQ(list[0].pid, 9001);
    KCHECK_EQ(list[0].streams, 1);
    KCHECK_STR_EQ(list[0].subject, "kernel");
    uint32_t flags, streams;
    char source[32];
    capture_mic_state(&flags, &streams, source, sizeof source);
    KCHECK(flags & AUDIO_MIC_IN_USE);
    KCHECK_EQ(streams, 1);
    /* A reader that doesn't read loses only its own frames: a 100 ms
     * buffer left alone for 300 ms. */
    struct kobject *slow;
    struct audio_capture_config small = config_of(2, AUDIO_CAPTURE_BUFFER_MS_MIN);
    KCHECK_EQ(capture_open(&who, &small, &slow), 0);
    thread_sleep_ms(300);
    struct audio_capture_status slow_st;
    KCHECK_EQ(capture_status(slow, &slow_st), 0);
    KCHECK(slow_st.lost_frames > 0);
    KCHECK_EQ(slow_st.queued_frames, 4800);
    KCHECK_EQ(read_frames(s, buffer, 4800, 1), 9600);
    KCHECK_EQ(capture_status(s, &st), 0);
    KCHECK(st.lost_frames == 0 || st.lost_frames < slow_st.lost_frames);
    kobject_put(slow);
    kobject_put(s);
    KCHECK_EQ(capture_test_streams(), 0);
    KCHECK(wait_for(input_stopped, 1000));
    capture_mic_state(&flags, &streams, source, sizeof source);
    KCHECK_EQ(flags & AUDIO_MIC_IN_USE, 0);
}

/* K662: a stream at a lower rate gets that many frames a second (the
 * kernel resamples), its buffer is buffer_ms at its own rate, and a 48 kHz
 * stream beside it is unchanged. */
KTEST(capture_resamples_to_the_rate_asked)
{
    NEED_MIC();
    struct capture_who who = kernel_who(9003);
    struct audio_capture_config low = config_of(1, 0), full = config_of(2, 0);
    low.rate = 16000;
    struct kobject *s, *f;
    KCHECK_EQ(capture_open(&who, &low, &s), 0);
    KCHECK_EQ(capture_open(&who, &full, &f), 0);
    static int16_t buffer[48000 * 2];
    uint64_t start = timer_uptime_ms();
    /* Half a second at 16 kHz: 8000 frames, and it takes about that long. */
    KCHECK_EQ(read_frames(s, buffer, 8000, 1), 16000);
    uint64_t took = timer_uptime_ms() - start;
    if (took < 400 || took >= 3000)
        kprintf("  half a second at 16 kHz took %lu ms to record\n", (unsigned long)took);
    KCHECK(took >= 400 && took < 3000);
    struct audio_capture_status st, fst;
    KCHECK_EQ(capture_status(s, &st), 0);
    KCHECK_EQ(capture_status(f, &fst), 0);
    KCHECK_EQ(st.rate, 16000);
    KCHECK_EQ(st.buffer_frames, 16000);         /* the default second, at 16 kHz */
    KCHECK_EQ(fst.rate, AUDIO_SAMPLE_RATE);
    KCHECK_EQ(fst.buffer_frames, 48000);
    /* Both saw about the same input (opened a pump apart at most; the
     * 16 kHz one a few ms behind for its filter): the 48 kHz one has about
     * three times as many frames, within 100 ms. */
    uint64_t three = (st.captured_frames + st.lost_frames) * 3;
    uint64_t all = fst.captured_frames + fst.lost_frames;
    uint64_t apart = all > three ? all - three : three - all;
    if (apart > 4800)
        kprintf("  16 kHz: %lu frames, 48 kHz: %lu\n",
                (unsigned long)(st.captured_frames + st.lost_frames), (unsigned long)all);
    KCHECK(apart <= 4800);
    kobject_put(f);
    kobject_put(s);
    KCHECK(wait_for(no_streams, 1000));
}

KTEST(capture_checks_the_permission_and_a_revoke_ends_the_stream)
{
    NEED_MIC();
    mic_test_reset(false);
    struct capture_who who = user_who(9002, "app:captest");
    struct audio_capture_config c = config_of(2, 0);
    struct kobject *s;
    KCHECK_EQ(capture_open(&who, &c, &s), -EACCES);         /* never asked */
    KCHECK_EQ(mic_ask(UID_USER, "app:captest", 9002, "captest"), 0);
    KCHECK_EQ(capture_open(&who, &c, &s), -EACCES);         /* asked, not answered */
    KCHECK_EQ(mic_answer(question_for(UID_USER, "app:captest"), AUDIO_MIC_ALLOW, UID_USER, NULL), 0);
    KCHECK_EQ(capture_open(&who, &c, &s), 0);
    KCHECK(capture_in_use(UID_USER, "app:captest"));
    static int16_t buffer[4800 * 2];
    KCHECK_EQ(read_frames(s, buffer, 480, 2), 1920);
    /* Settings takes it back: the stream ends at once; what it had is
     * still read, then -ECANCELED. */
    KCHECK_EQ(mic_set(UID_USER, "app:captest", true, true), 0);
    KCHECK_EQ(capture_stop_subject(UID_USER, "app:captest"), 1);
    KCHECK(!capture_in_use(UID_USER, "app:captest"));
    int64_t n;
    do
        n = capture_read(s, buffer, sizeof buffer, AUDIO_READ_WAIT, false);
    while (n > 0);
    KCHECK_EQ(n, -ECANCELED);
    struct audio_capture_status st;
    KCHECK_EQ(capture_status(s, &st), 0);
    KCHECK(st.flags & AUDIO_CAPTURE_FLAG_STOPPED);
    KCHECK_EQ(st.flags & AUDIO_CAPTURE_FLAG_RUNNING, 0);
    uint32_t live = 99;
    KCHECK(listed(9002, &live));                    /* as ended, for the indicator */
    KCHECK_EQ(live, 0);
    struct kobject *again;
    KCHECK_EQ(capture_open(&who, &c, &again), -EACCES);   /* denied now */
    kobject_put(s);
    KCHECK(wait_for(no_streams, 1000));
    mic_test_reset(false);
}

KTEST(capture_limits_streams_per_program_and_in_all)
{
    NEED_MIC();
    struct audio_capture_config c = config_of(1, AUDIO_CAPTURE_BUFFER_MS_MIN);
    struct kobject *s[AUDIO_CAPTURE_STREAMS_MAX + 1];
    struct capture_who one = kernel_who(9100);
    KCHECK_EQ(capture_open(&one, &c, &s[0]), 0);
    KCHECK_EQ(capture_open(&one, &c, &s[1]), 0);
    struct kobject *extra;
    KCHECK_EQ(capture_open(&one, &c, &extra), -EMFILE);
    size_t opened = 2;
    for (int64_t pid = 9101; opened < AUDIO_CAPTURE_STREAMS_MAX; pid++) {
        struct capture_who who = kernel_who(pid);
        KCHECK_EQ(capture_open(&who, &c, &s[opened]), 0);
        opened++;
    }
    struct capture_who last = kernel_who(9200);
    KCHECK_EQ(capture_open(&last, &c, &extra), -ENFILE);
    struct audio_capture_entry list[AUDIO_CAPTURE_LIST_MAX];
    size_t programs = capture_list(list, AUDIO_CAPTURE_LIST_MAX);
    KCHECK_EQ(live_programs(list, programs), 1 + (AUDIO_CAPTURE_STREAMS_MAX - 2));
    KCHECK_EQ(list[0].streams, 2);
    KCHECK_EQ(capture_list(list, 1), programs);                 /* the count, cut copy */
    for (size_t i = 0; i < opened; i++)
        kobject_put(s[i]);
    KCHECK_EQ(capture_test_streams(), 0);
}

KTEST(capture_restarts_a_failed_input_once_then_gives_up)
{
    NEED_MIC();
    capture_test_restore();
    struct capture_who who = kernel_who(9300);
    struct audio_capture_config c = config_of(1, 0);
    struct kobject *s;
    KCHECK_EQ(capture_open(&who, &c, &s), 0);
    static int16_t buffer[4800];
    KCHECK_EQ(read_frames(s, buffer, 2400, 1), 4800);
    uint64_t before = capture_test_recoveries();
    capture_test_inject_errors(1);
    thread_sleep_ms(100);
    KCHECK_EQ(capture_test_recoveries(), before + 1);
    KCHECK(capture_test_running());
    KCHECK_EQ(read_frames(s, buffer, 2400, 1), 4800);       /* it records again */
    /* A second failure within the window: broken until the next boot.
     * Reads give what was there, then -EIO; opens -EIO. */
    capture_test_inject_errors(1);
    thread_sleep_ms(100);
    KCHECK(!capture_test_running());
    int64_t n;
    do
        n = capture_read(s, buffer, sizeof buffer, AUDIO_READ_WAIT, false);
    while (n > 0);
    KCHECK_EQ(n, -EIO);
    struct audio_capture_status st;
    KCHECK_EQ(capture_status(s, &st), 0);
    KCHECK(st.flags & AUDIO_CAPTURE_FLAG_BROKEN);
    struct kobject *other;
    KCHECK_EQ(capture_open(&who, &c, &other), -EIO);
    uint32_t flags, streams;
    char source[32];
    capture_mic_state(&flags, &streams, source, sizeof source);
    KCHECK(flags & AUDIO_MIC_BROKEN);
    kobject_put(s);
    capture_test_restore();
    KCHECK_EQ(capture_open(&who, &c, &other), 0);           /* the test's own repair */
    kobject_put(other);
}

KTEST(capture_mute_records_silence)
{
    NEED_MIC();
    struct capture_who who = kernel_who(9400);
    struct audio_capture_config c = config_of(2, 0);
    struct kobject *s;
    static int16_t buffer[9600 * 2];
    /* First, not muted: with the tone fed, the same reads carry sound -
     * so the silence below is the mute's, not a line in with nothing on
     * it. Without the tone there is nothing to compare: said so. */
    KCHECK_EQ(capture_set_mute(false), 0);
    KCHECK_EQ(capture_open(&who, &c, &s), 0);
    KCHECK_EQ(read_frames(s, buffer, 9600, 2), 9600 * 4);    /* settle */
    KCHECK_EQ(read_frames(s, buffer, 9600, 2), 9600 * 4);
    size_t loud = 0;
    for (size_t i = 0; i < 9600 * 2; i++)
        loud += buffer[i] > 1000 || buffer[i] < -1000;
    if (tone_fed())
        KCHECK(loud > 9600);                    /* most of a 1 kHz sine at 8000 */
    else
        kprintf("  note: no tone fed: the sound before the mute is not compared\n");
    kobject_put(s);
    KCHECK_EQ(capture_set_mute(true), 0);
    KCHECK_EQ(capture_open(&who, &c, &s), 0);
    KCHECK_EQ(read_frames(s, buffer, 9600, 2), 9600 * 4);
    bool silent = true;
    for (size_t i = 0; i < 9600 * 2; i++)
        silent &= buffer[i] == 0;
    KCHECK(silent);
    struct audio_capture_status st;
    KCHECK_EQ(capture_status(s, &st), 0);
    KCHECK(st.flags & AUDIO_CAPTURE_FLAG_MUTED);
    KCHECK_EQ(st.peak, 0);
    KCHECK_EQ(capture_set_mute(false), 0);
    kobject_put(s);
}

/* ----------------------------------------------------- the programs -- */

static int spawn(const char *const *argv, size_t argc, const struct cred *as, struct process **p)
{
    if (as == NULL)
        return process_spawn(argv[0], argv, argc, NULL, p);
    return process_spawn_as(argv[0], argv, argc, NULL, "/", 0, as, p);
}

static int run(const char *const *argv, size_t argc, const struct cred *as)
{
    struct process *p;
    int err = spawn(argv, argc, as, &p);
    if (err < 0)
        return err;
    int code = -1;
    if (process_wait(p, &code, false, timer_deadline_ms(30000)) < 0) {
        process_kill(p);
        process_wait(p, &code, false, WAIT_FOREVER);
        code = -ETIMEDOUT;
    }
    process_release(p);
    return code;
}

#define RUN(as, ...) ({                                                      \
    const char *run_argv_[] = { __VA_ARGS__ };                               \
    run(run_argv_, sizeof run_argv_ / sizeof run_argv_[0], (as));            \
})

KTEST(microphone_system_calls_check_every_argument)
{
    mic_test_reset(false);
    struct cred user = CRED_USER;
    KCHECK_EQ(RUN(NULL, "mictest", "args"), 0);
    KCHECK_EQ(RUN(&user, "mictest", "args"), 0);
    (void)capture_set_mute(false);              /* mictest muted it; only the kernel un-mutes */
    mic_test_reset(false);
}

/* A question can be shown: the person is logged in at a desktop (made
 * up here: a desktop pid nobody else checks in these calls). */
#define FAKE_DESKTOP_PID 0x7ffffff0

KTEST(microphone_refuses_a_program_never_asked_and_asks)
{
    mic_test_reset(false);
    struct cred user = CRED_USER;
    session_test_forget();
    session_test_login("ktuser", user);
    session_test_desktop_pid(FAKE_DESKTOP_PID);
    KCHECK_EQ(RUN(&user, "mictest", "refused"), 0);
    if (have_mic())
        KCHECK(question_for(UID_USER, "bin:mictest") != 0);
    session_test_forget();
    mic_test_reset(false);
}

/*
 * K663 (and the camera's K699, the same rule): a question nobody can see
 * is refused at once (-EHOSTDOWN) - nobody logged in, a text console
 * session (logged in, no desktop), or a desktop of another account - not
 * put up to run out after AUDIO_MIC_ASK_WAIT_MS with a quiet time on top.
 * Root and service accounts keep their fixed rules (no question either
 * way: devaccess_ask's -EPERM).
 */
KTEST(microphone_question_nobody_can_see_is_refused_at_once)
{
    char why[96];
    /* The rule itself, fact by fact. */
    KCHECK_EQ(devaccess_can_ask(1000, true, 1000, 40, why, sizeof why), 0);
    KCHECK_EQ(devaccess_can_ask(1000, false, 0, 40, why, sizeof why), -EHOSTDOWN);
    KCHECK(strstr(why, "nobody is logged in") != NULL);
    KCHECK_EQ(devaccess_can_ask(1000, true, 1000, 0, why, sizeof why), -EHOSTDOWN);
    KCHECK(strstr(why, "text console") != NULL);
    KCHECK_EQ(devaccess_can_ask(1001, true, 1000, 40, why, sizeof why), -EHOSTDOWN);
    KCHECK(strstr(why, "another account") != NULL);
    KCHECK_EQ(devaccess_can_ask(1000, false, 0, 0, NULL, 0), -EHOSTDOWN);
    KCHECK_EQ(devaccess_can_ask(0, false, 0, 0, NULL, 0), 0);      /* root: its rules */
    KCHECK_EQ(devaccess_can_ask(5, false, 0, 0, NULL, 0), 0);      /* a service: its rules */

    /* With the session's facts, as both system calls ask it. */
    struct cred user = CRED_USER, other = { UID_USER + 1, UID_USER + 1, 0 };
    session_test_forget();
    KCHECK_EQ(privacy_question_can_ask(UID_USER, NULL, 0), -EHOSTDOWN);
    session_test_login("ktuser", user);
    KCHECK_EQ(privacy_question_can_ask(UID_USER, NULL, 0), -EHOSTDOWN);   /* console */
    session_test_desktop_pid(FAKE_DESKTOP_PID);
    KCHECK_EQ(privacy_question_can_ask(UID_USER, NULL, 0), 0);
    KCHECK_EQ(privacy_question_can_ask(UID_USER + 1, NULL, 0), -EHOSTDOWN);
    KCHECK_EQ(privacy_question_can_ask(0, NULL, 0), 0);

    /* Through the system call, from a program, in each of the three. */
    for (int state = 0; state < 3; state++) {
        mic_test_reset(false);
        session_test_forget();
        if (state >= 1)
            session_test_login(state == 2 ? "ktother" : "ktuser", state == 2 ? other : user);
        if (state == 2)
            session_test_desktop_pid(FAKE_DESKTOP_PID);
        KCHECK_EQ(RUN(&user, "mictest", "nodesk"), 0);
        KCHECK_EQ(question_for(UID_USER, "bin:mictest"), 0);
        uint32_t quiet = 1;
        char rule[96];
        KCHECK_EQ(mic_access(UID_USER, "bin:mictest", &quiet, rule, sizeof rule),
                  AUDIO_MIC_ACCESS_NOT_ASKED);
        KCHECK_EQ(quiet, 0);                        /* no quiet time earned */
    }
    session_test_forget();
    mic_test_reset(false);
}

KTEST(microphone_records_for_an_allowed_program)
{
    NEED_MIC();
    mic_test_reset(false);
    struct cred user = CRED_USER;
    KCHECK_EQ(RUN(NULL, "mictest", "record", "200", "2"), 0);      /* root: allowed */
    KCHECK_EQ(RUN(&user, "mictest", "record", "200", "1"), 100);   /* not asked */
    KCHECK_EQ(mic_ask(UID_USER, "bin:mictest", 1, "mictest"), 0);
    KCHECK_EQ(mic_answer(question_for(UID_USER, "bin:mictest"), AUDIO_MIC_ALLOW, 0, NULL), 0);
    KCHECK_EQ(RUN(&user, "mictest", "record", "200", "1"), 0);
    KCHECK_EQ(capture_test_streams(), 0);
    mic_test_reset(false);
}

static int64_t held_pid;

static bool held_listed(void)
{
    uint32_t streams = 0;
    return listed(held_pid, &streams) && streams > 0;      /* recording */
}

KTEST(microphone_stream_of_a_killed_program_is_gone)
{
    NEED_MIC();
    const char *argv[] = { "mictest", "hold" };
    struct process *p;
    KCHECK_EQ(spawn(argv, 2, NULL, &p), 0);
    held_pid = process_pid(p);
    KCHECK(wait_for(held_listed, 5000));
    KCHECK(wait_for(one_stream, 1000));
    KCHECK_EQ(process_kill(p), 0);
    int code;
    KCHECK_EQ(process_wait(p, &code, false, timer_deadline_ms(5000)), 0);
    process_release(p);
    KCHECK(wait_for(no_streams, 2000));
    KCHECK(!held_listed());
    KCHECK(wait_for(input_stopped, 1000));
}

KTEST(microphone_stopped_by_the_person_mid_read)
{
    NEED_MIC();
    const char *argv[] = { "mictest", "hold" };
    struct process *p;
    KCHECK_EQ(spawn(argv, 2, NULL, &p), 0);
    held_pid = process_pid(p);
    KCHECK(wait_for(held_listed, 5000));
    thread_sleep_ms(50);                /* in its read, waiting */
    KCHECK_EQ(capture_stop_pid(held_pid), 1);
    KCHECK_EQ(capture_stop_pid(held_pid), -ESRCH);          /* already stopped */
    int code = -1;
    KCHECK_EQ(process_wait(p, &code, false, timer_deadline_ms(5000)), 0);
    KCHECK_EQ(code, 7);                 /* its read said -ECANCELED */
    process_release(p);
    KCHECK(wait_for(no_streams, 2000));
}

/* tests/run-tests.sh puts Kovalen/mic-tone on the host disk when it feeds
 * QEMU's line in a 1 kHz tone (ALSA's file plugin): then the recording
 * must be that tone, end to end through the codec, the DMA and the
 * stream. Without it, the line in records silence and this says so. */
KTEST(microphone_records_the_tone_fed_to_qemu)
{
    NEED_MIC();
    if (!tone_fed()) {
        kprintf("  SKIPPED: no tone fed to the line in (the host has no ALSA file input)\n");
        return;
    }
    KCHECK_EQ(RUN(NULL, "mictest", "tone"), 0);
}

/* --------------------------------------- the security review's points -- */

/* One account can't fill the answers another's person needs; denying a
 * subject never asked about spends no row. */
KTEST(mic_one_account_cannot_fill_the_answers_of_another)
{
    mic_test_reset(false);
    char subject[24];
    unsigned kept = 0;
    for (unsigned i = 0; i < AUDIO_MIC_APPS_MAX; i++) {
        ksnprintf(subject, sizeof subject, "path:/home/a/rec%u", i);
        /* Asked and answered one at a time (its share of the questions). */
        if (mic_ask(1000, subject, 1, "rec") != 0)
            break;
        int err = mic_answer(question_for(1000, subject), AUDIO_MIC_DENY, 0, NULL);
        if (err == -ENOSPC)
            break;
        KCHECK_EQ(err, 0);
        kept++;
    }
    KCHECK_EQ(kept, AUDIO_MIC_APPS_PER_ACCOUNT);
    /* The other account's person still answers. */
    KCHECK_EQ(mic_ask(1001, "app:recorder", 2, "recorder"), 0);
    KCHECK_EQ(mic_answer(question_for(1001, "app:recorder"), AUDIO_MIC_ALLOW, 0, NULL), 0);
    KCHECK(mic_allowed_now(1001, "app:recorder"));
    /* Denying what was never asked about: refused, no row. */
    KCHECK_EQ(mic_set(1002, "app:never", true, true), -ENOENT);
    struct audio_mic_app apps[2];
    KCHECK_EQ(mic_apps(1002, apps, 2, NULL), 0);
    /* Asked about (a question waits): it may be denied. */
    KCHECK_EQ(mic_ask(1002, "app:asking", 3, "asking"), 0);
    KCHECK_EQ(mic_set(1002, "app:asking", true, true), 0);
    KCHECK_EQ(mic_apps(1002, apps, 2, NULL), 1);
    mic_test_reset(false);
}

/* The ask budget: a program copied to many paths gets no fresh prompts;
 * cycling subjects doesn't push out the waiting; the question slots are
 * shared fairly between accounts. */
KTEST(mic_ask_budget_and_question_slots_are_per_account)
{
    mic_test_reset(false);
    char subject[32];
    /* AUDIO_MIC_ASK_BUDGET copies asked and ignored ("Not now")... */
    for (unsigned i = 0; i < AUDIO_MIC_ASK_BUDGET; i++) {
        ksnprintf(subject, sizeof subject, "path:/home/a/copy%u", i);
        KCHECK_EQ(mic_ask(1000, subject, 1, "copy"), 0);
        KCHECK_EQ(mic_answer(question_for(1000, subject), AUDIO_MIC_NOT_NOW, 1000, NULL), 0);
    }
    /* ... then the next copy, at a path never seen, must wait too. */
    KCHECK_EQ(mic_ask(1000, "path:/home/a/copy-new", 1, "copy"), -EAGAIN);
    char rule[96];
    uint32_t quiet = 0;
    KCHECK_EQ(mic_access(1000, "path:/home/a/copy-new", &quiet, rule, sizeof rule),
              AUDIO_MIC_ACCESS_QUIET);
    KCHECK(quiet > 25000 && quiet <= AUDIO_MIC_ASK_QUIET_MS);
    /* Another account is not held up by it. */
    KCHECK_EQ(mic_ask(1001, "path:/home/b/tool", 2, "tool"), 0);
    /* Many more subjects quieted can't push out the first's own wait: the
     * kernel table of quiet times is per account. */
    mic_test_reset(false);
    KCHECK_EQ(mic_ask(1000, "app:first", 1, "first"), 0);
    KCHECK_EQ(mic_answer(question_for(1000, "app:first"), AUDIO_MIC_NOT_NOW, 1000, NULL), 0);
    for (unsigned i = 0; i < 40; i++) {
        ksnprintf(subject, sizeof subject, "app:cycle%u", i);
        if (mic_ask(1001, subject, 2, "cycle") == 0)
            (void)mic_answer(question_for(1001, subject), AUDIO_MIC_NOT_NOW, 1001, NULL);
    }
    KCHECK_EQ(mic_ask(1000, "app:first", 1, "first"), -EAGAIN);
    /* The question slots: an account has its share, the next account
     * still gets a slot. */
    mic_test_reset(false);
    for (unsigned i = 0; i < AUDIO_MIC_QUESTIONS_PER_ACCOUNT; i++) {
        ksnprintf(subject, sizeof subject, "app:q%u", i);
        KCHECK_EQ(mic_ask(1000, subject, 1, "q"), 0);
    }
    KCHECK_EQ(mic_ask(1000, "app:one-more", 1, "q"), -EBUSY);
    KCHECK_EQ(mic_ask(1001, "app:other", 2, "other"), 0);
    /* An answer starts the budget over. */
    mic_test_reset(false);
    for (unsigned i = 0; i < AUDIO_MIC_ASK_BUDGET - 1; i++) {
        ksnprintf(subject, sizeof subject, "app:b%u", i);
        KCHECK_EQ(mic_ask(1000, subject, 1, "b"), 0);
        KCHECK_EQ(mic_answer(question_for(1000, subject), AUDIO_MIC_NOT_NOW, 1000, NULL), 0);
    }
    KCHECK_EQ(mic_ask(1000, "app:yes", 1, "yes"), 0);
    KCHECK_EQ(mic_answer(question_for(1000, "app:yes"), AUDIO_MIC_ALLOW, 1000, NULL), 0);
    KCHECK_EQ(mic_ask(1000, "app:after", 1, "after"), 0);
    KCHECK_EQ(mic_answer(question_for(1000, "app:after"), AUDIO_MIC_NOT_NOW, 1000, NULL), 0);
    KCHECK_EQ(mic_ask(1000, "app:after2", 1, "after"), 0);
    mic_test_reset(false);
}

/* The store's file as it is now: its rows into out, how many in *count. */
static bool mic_file_rows(struct devaccess_entry *out, size_t max, size_t *count)
{
    void *data = NULL;
    size_t size = 0;
    *count = 0;
    if (security_store_read(MIC_STORE_NAME, MIC_STORE_MAX, &data, &size) != 0)
        return false;
    bool ok = mic_parse(data, size, out, max, count) == 0;
    kfree(data);
    return ok;
}

/*
 * WHEN IT IS WRITTEN (device_access.c; K669, the owner's choice of 25
 * December 2026): the person's answer and the person's change in
 * Settings are in the file when the call returns; a program denying
 * itself again and again is paced (one change: at most one write, after
 * the gap); a change that changes nothing is never written.
 */
static bool save_done(void) { return !mic_test_save_pending(); }

KTEST(mic_store_writes_the_persons_changes_at_once_and_paces_a_programs)
{
    mic_test_reset(true);
    char path[FILE_PATH_MAX];
    if (!security_store_path(path)) {
        kprintf("  SKIPPED: no security store in this run\n");
        mic_test_reset(false);
        return;
    }
    struct devaccess_entry read[4];
    size_t count = 0;
    /* The person's answer: written in the call, nothing left waiting. */
    KCHECK_EQ(mic_ask(1000, "app:paced", 1, "paced"), 0);
    uint64_t before = mic_test_writes();
    KCHECK_EQ(mic_answer(question_for(1000, "app:paced"), AUDIO_MIC_ALLOW, 0, NULL), 0);
    KCHECK_EQ(mic_test_writes() - before, 1);
    KCHECK(!mic_test_save_pending());
    KCHECK(mic_file_rows(read, 4, &count));
    KCHECK_EQ(count, 1);
    KCHECK(count == 1 && read[0].allowed && strcmp(read[0].subject, "app:paced") == 0);

    /* The program denies itself, 20 times in a row, right after that
     * write: paced. One change, so one write at most, after the gap. */
    before = mic_test_writes();
    for (unsigned i = 0; i < 20; i++)
        KCHECK_EQ(mic_set(1000, "app:paced", true, false), 0);
    KCHECK(mic_test_writes() - before <= 1);
    KCHECK(wait_for(save_done, 5000));
    KCHECK_EQ(mic_test_writes() - before, 1);
    KCHECK(mic_file_rows(read, 4, &count));
    KCHECK(count == 1 && !read[0].allowed && strcmp(read[0].subject, "app:paced") == 0);

    /* Denied already: neither the person's deny nor the program's writes. */
    before = mic_test_writes();
    KCHECK_EQ(mic_set(1000, "app:paced", true, true), 0);
    KCHECK_EQ(mic_set(1000, "app:paced", true, false), 0);
    KCHECK(!mic_test_save_pending());
    thread_sleep_ms(1100);                      /* a paced write would be done now */
    KCHECK_EQ(mic_test_writes() - before, 0);

    /* The person forgets it in Settings: in the file at once. Leaves the
     * store's file as it was found: empty. */
    KCHECK_EQ(mic_set(1000, "app:paced", false, true), 0);
    KCHECK_EQ(mic_test_writes() - before, 1);
    KCHECK(!mic_test_save_pending());
    KCHECK(mic_file_rows(read, 4, &count));
    KCHECK_EQ(count, 0);
    mic_test_reset(false);
}

/* Only the window the desktop showed a question in answers it. */
KTEST(mic_answer_only_from_the_window_shown)
{
    mic_test_reset(false);
    KCHECK_EQ(mic_ask(1000, "app:recorder", 42, "Settings"), 0);
    uint32_t id = question_for(1000, "app:recorder");
    struct mic_window window = { 300, 200 };            /* portalk 300, desktop 200 */
    KCHECK_EQ(mic_answer(id, AUDIO_MIC_ALLOW, 1000, &window), -EPERM);    /* not shown */
    KCHECK_EQ(mic_show(id, 300, 200, 1001), -EPERM);    /* another account's person */
    KCHECK_EQ(mic_show(id, 0, 200, 1000), -EINVAL);
    KCHECK_EQ(mic_show(id + 100, 300, 200, 1000), -ENOENT);
    KCHECK_EQ(mic_show(id, 300, 200, 1000), 0);
    struct mic_window other = { 301, 200 }, gone = { 300, 201 };
    KCHECK_EQ(mic_answer(id, AUDIO_MIC_ALLOW, 1000, &other), -EPERM);   /* another portalk */
    KCHECK_EQ(mic_answer(id, AUDIO_MIC_ALLOW, 1000, &gone), -EPERM);    /* another desktop */
    KCHECK(!mic_allowed_now(1000, "app:recorder"));
    KCHECK_EQ(mic_answer(id, AUDIO_MIC_ALLOW, 1000, &window), 0);
    KCHECK(mic_allowed_now(1000, "app:recorder"));
    mic_test_reset(false);
}

/* A program an app started counts as itself, not as the app. */
KTEST(mic_subject_of_a_program_an_app_started_is_its_own)
{
    struct process *p = kzalloc(sizeof *p);
    KCHECK(p != NULL);
    if (p == NULL)
        return;
    char subject[AUDIO_MIC_SUBJECT_MAX];
    strlcpy(p->path, "/home/ana/rec", sizeof p->path);
    strlcpy(p->net_app, "tcc", sizeof p->net_app);
    /* What netaccess_spawn decides for a /home program the app started
     * (apps_network_of: -ENOENT, not in an app's folder). */
    netaccess_mark_own(p, -ENOENT, "");
    KCHECK(!p->net_app_own);
    KCHECK_EQ(mic_subject_of(p, subject), 0);
    KCHECK_STR_EQ(subject, "path:/home/ana/rec");
    /* A system program an app started: itself too. */
    p->system_program = true;
    strlcpy(p->path, "/bin/audio", sizeof p->path);
    KCHECK_EQ(mic_subject_of(p, subject), 0);
    KCHECK_STR_EQ(subject, "bin:audio");
    /* The app's own image: the app. */
    p->system_program = false;
    strlcpy(p->path, "/apps/tcc/tcc", sizeof p->path);
    netaccess_mark_own(p, 0, "tcc");
    KCHECK(p->net_app_own);
    KCHECK_EQ(mic_subject_of(p, subject), 0);
    KCHECK_STR_EQ(subject, "app:tcc");
    /* Another app started by a refused app keeps that app's name for the
     * network, but isn't it. */
    netaccess_mark_own(p, 0, "other");
    KCHECK(!p->net_app_own);
    KCHECK_EQ(mic_subject_of(p, subject), 0);
    KCHECK_STR_EQ(subject, "path:/apps/tcc/tcc");
    kfree(p);
}

/* Un-muting and forgetting are the person's own: Settings or portalk of
 * the boot image, the desktop's, as the person. */
KTEST(microphone_unmute_and_forget_are_the_persons_own)
{
    struct cred person = { 1000, 1000, 0 }, agent = { 1000, 1000, 7 }, other = { 1001, 1001, 0 };
    KCHECK_EQ(mic_person_program(true, "/bin/settings", 40, 40, &person, true, 1000), 0);
    KCHECK_EQ(mic_person_program(true, "/bin/portalk", 40, 40, &person, true, 1000), 0);
    KCHECK_EQ(mic_person_program(false, "/bin/settings", 40, 40, &person, true, 1000), -EPERM);
    KCHECK_EQ(mic_person_program(true, "/bin/mictest", 40, 40, &person, true, 1000), -EPERM);
    KCHECK_EQ(mic_person_program(true, "/bin/settings", 41, 40, &person, true, 1000), -EPERM);
    KCHECK_EQ(mic_person_program(true, "/bin/settings", 0, 0, &person, true, 1000), -EPERM);
    KCHECK_EQ(mic_person_program(true, "/bin/settings", 40, 40, &agent, true, 1000), -EPERM);
    KCHECK_EQ(mic_person_program(true, "/bin/settings", 40, 40, &other, true, 1000), -EPERM);
    KCHECK_EQ(mic_person_program(true, "/bin/settings", 40, 40, &person, false, 1000), -EPERM);
    /* From a program of the person's own account that is not one of the
     * two: refused, through the system call itself. */
    mic_test_reset(false);
    session_test_forget();
    struct cred user = CRED_USER;
    session_test_login("ktuser", user);
    KCHECK_EQ(mic_ask(UID_USER, "bin:mictest-other", 1, "x"), 0);
    KCHECK_EQ(mic_answer(question_for(UID_USER, "bin:mictest-other"), AUDIO_MIC_ALLOW, 0, NULL),
              0);
    KCHECK_EQ(mic_ask(UID_USER, "bin:mictest", 1, "mictest"), 0);
    KCHECK_EQ(mic_answer(question_for(UID_USER, "bin:mictest"), AUDIO_MIC_ALLOW, 0, NULL), 0);
    KCHECK_EQ(RUN(&user, "mictest", "person"), 0);
    KCHECK(mic_allowed_now(UID_USER, "bin:mictest-other"));    /* not forgotten */
    KCHECK(!mic_allowed_now(UID_USER, "bin:mictest"));         /* it denied itself */
    session_test_forget();
    (void)capture_set_mute(false);
    mic_test_reset(false);
}

/* A recording shorter than the indicator's look is still seen. */
KTEST(capture_a_short_recording_stays_in_the_list)
{
    NEED_MIC();
    struct capture_who who = kernel_who(9500);
    struct audio_capture_config c = config_of(1, 0);
    struct kobject *s;
    uint32_t opened_before, opened_after;
    uint64_t last_before, last_after;
    capture_mic_seen(&opened_before, &last_before);
    uint64_t start = timer_uptime_ms();
    KCHECK_EQ(capture_open(&who, &c, &s), 0);
    static int16_t buffer[2400];
    KCHECK_EQ(read_frames(s, buffer, 2400, 1), 4800);       /* 50 ms */
    kobject_put(s);
    KCHECK(timer_uptime_ms() - start < 1000);               /* under a second, all of it */
    uint32_t streams = 99;
    KCHECK(listed(9500, &streams));
    KCHECK_EQ(streams, 0);                                  /* ended, still listed */
    capture_mic_seen(&opened_after, &last_after);
    KCHECK_EQ(opened_after, opened_before + 1);
    KCHECK(last_after > last_before);
    thread_sleep_ms(AUDIO_CAPTURE_RECENT_MS + 200);
    KCHECK(!listed(9500, NULL));                            /* then it goes */
}

/* Stopped streams no longer count toward the limits. */
KTEST(capture_stopped_streams_free_their_places)
{
    NEED_MIC();
    struct audio_capture_config c = config_of(1, AUDIO_CAPTURE_BUFFER_MS_MIN);
    struct kobject *s[AUDIO_CAPTURE_STREAMS_MAX], *again[2];
    for (size_t i = 0; i < AUDIO_CAPTURE_STREAMS_MAX; i++) {
        struct capture_who who = kernel_who(9600 + (int64_t)(i / 2));
        KCHECK_EQ(capture_open(&who, &c, &s[i]), 0);
    }
    struct capture_who late = kernel_who(9700);
    KCHECK_EQ(capture_open(&late, &c, &again[0]), -ENFILE);
    /* The person stops them all; the programs keep their handles open. */
    for (int64_t pid = 9600; pid < 9600 + AUDIO_CAPTURE_STREAMS_MAX / 2; pid++)
        KCHECK_EQ(capture_stop_pid(pid), 2);
    KCHECK_EQ(capture_test_streams(), 0);
    KCHECK_EQ(capture_open(&late, &c, &again[0]), 0);       /* room again */
    struct capture_who first = kernel_who(9600);
    KCHECK_EQ(capture_open(&first, &c, &again[1]), 0);      /* its own share too */
    kobject_put(again[0]);
    kobject_put(again[1]);
    for (size_t i = 0; i < AUDIO_CAPTURE_STREAMS_MAX; i++)
        kobject_put(s[i]);
    KCHECK(wait_for(no_streams, 1000));
}

/* A reader never waits forever for a pump that doesn't come. */
static struct kobject *stuck_stream;
static volatile int64_t stuck_result;
static volatile bool stuck_done;

static int stuck_reader(void *argument)
{
    (void)argument;
    static int16_t buffer[480];
    int64_t n;
    do
        n = capture_read(stuck_stream, buffer, sizeof buffer, AUDIO_READ_WAIT, false);
    while (n > 0);
    stuck_result = n;
    __atomic_store_n(&stuck_done, true, __ATOMIC_RELEASE);
    return 0;
}

static bool stuck_finished(void) { return __atomic_load_n(&stuck_done, __ATOMIC_ACQUIRE); }

KTEST(capture_reader_does_not_wait_forever_without_the_pump)
{
    NEED_MIC();
    capture_test_restore();
    struct capture_who who = kernel_who(9800);
    struct audio_capture_config c = config_of(1, 0);
    KCHECK_EQ(capture_open(&who, &c, &stuck_stream), 0);
    static int16_t buffer[2400];
    KCHECK_EQ(read_frames(stuck_stream, buffer, 2400, 1), 4800);
    capture_test_hold_pump(true);
    stuck_done = false;
    stuck_result = 1;
    struct thread *t = thread_create("capture stuck reader", stuck_reader, NULL);
    KCHECK(t != NULL);
    /* No frames come: within two stalls (restart, then broken) plus the
     * checks it has said -EIO. */
    bool finished = t != NULL && wait_for(stuck_finished, 12000);
    capture_test_hold_pump(false);
    if (!finished)
        (void)capture_stop_pid(9800);           /* without the fix: frees the reader */
    if (t != NULL)
        (void)thread_join(t);
    if (!finished)
        ktest_fail(ktest_ctx, __FILE__, __LINE__, "the reader still waited after 12 s");
    else if (stuck_result != -EIO)
        ktest_fail(ktest_ctx, __FILE__, __LINE__, "the reader got %ld, not -EIO",
                   (long)stuck_result);
    kobject_put(stuck_stream);
    capture_test_restore();
    KCHECK(wait_for(no_streams, 1000));
}

/* Opens racing a revoke, on other CPUs: no stream outlives the revoke
 * (capture.c A RACE WITH A REVOKE). Each opener keeps its last two
 * streams (opening anew all the time); once the revoke is done, each kept
 * stream must be stopped. */
#define RACERS 2
static volatile bool race_stop;
static volatile unsigned race_opened;
static struct kobject *race_kept[RACERS][2];

static int race_opener(void *argument)
{
    int index = (int)(intptr_t)argument;
    struct capture_who who = user_who(9900 + index, "app:racer");
    struct audio_capture_config c = config_of(1, AUDIO_CAPTURE_BUFFER_MS_MIN);
    unsigned next = 0;
    while (!__atomic_load_n(&race_stop, __ATOMIC_ACQUIRE)) {
        struct kobject **slot = &race_kept[index][next % 2];
        if (*slot != NULL) {
            kobject_put(*slot);
            *slot = NULL;
        }
        if (capture_open(&who, &c, slot) == 0) {
            __atomic_add_fetch(&race_opened, 1, __ATOMIC_RELAXED);
            next++;
        } else {
            *slot = NULL;
        }
        thread_yield();
    }
    return 0;
}

KTEST(capture_open_racing_a_revoke_never_keeps_a_stream)
{
    NEED_MIC();
    mic_test_reset(false);
    race_opened = 0;
    unsigned survivors = 0;
    for (unsigned round = 0; round < 20; round++) {
        KCHECK_EQ(mic_ask(UID_USER, "app:racer", 1, "racer"), 0);
        KCHECK_EQ(mic_answer(question_for(UID_USER, "app:racer"), AUDIO_MIC_ALLOW, 0, NULL), 0);
        __atomic_store_n(&race_stop, false, __ATOMIC_RELEASE);
        struct thread *t[RACERS];
        for (int i = 0; i < RACERS; i++)
            t[i] = thread_create("capture racer", race_opener, (void *)(intptr_t)i);
        thread_sleep_ms(5 + round % 7);
        /* The revoke, as AUDIO_MIC_SET does it: the table, then the streams. */
        int revoked = mic_set(UID_USER, "app:racer", false, true);
        (void)capture_stop_subject(UID_USER, "app:racer");
        if (revoked != 0)
            ktest_fail(ktest_ctx, __FILE__, __LINE__, "the revoke said %d", revoked);
        thread_sleep_ms(10);                    /* opens after the revoke: refused */
        __atomic_store_n(&race_stop, true, __ATOMIC_RELEASE);
        for (int i = 0; i < RACERS; i++)
            if (t[i] != NULL)
                (void)thread_join(t[i]);
        for (int i = 0; i < RACERS; i++)
            for (int k = 0; k < 2; k++) {
                struct kobject *kept = race_kept[i][k];
                if (kept == NULL)
                    continue;
                struct audio_capture_status st;
                if (capture_status(kept, &st) != 0 || !(st.flags & AUDIO_CAPTURE_FLAG_STOPPED))
                    survivors++;
                kobject_put(kept);
                race_kept[i][k] = NULL;
            }
    }
    KCHECK(race_opened > 0);
    KCHECK_EQ(survivors, 0);
    KCHECK(wait_for(no_streams, 1000));
    mic_test_reset(false);
}

static bool input_running(void) { return capture_test_running(); }

/*
 * K1301 (the fresh review of K1193, F2): while recording, the mixer
 * thread asked the codec whether a microphone jack had a plug in it,
 * holding the audio lock - a slow codec answer held up the mixing (and
 * every program's sound), and its commands waited on hda.c's verb_lock
 * behind the headphone jack thread's. Now the jack thread asks, without
 * the lock. Here the answer takes 400 ms: the audio lock stays free, the
 * mixer keeps its 5 ms passes, and the answers still count.
 */
KTEST(a_slow_microphone_jack_answer_does_not_hold_the_mixer)
{
    NEED_MIC();
    struct capture_who who = kernel_who(9001);
    struct audio_capture_config c = config_of(1, 0);
    struct kobject *s;
    KCHECK_EQ(capture_open(&who, &c, &s), 0);
    KCHECK(wait_for(input_running, 2000));
    uint64_t looks = capture_test_jack_looks();
    uint64_t deadline = timer_deadline_ms(3000);
    while (capture_test_jack_looks() == looks && timer_ticks() < deadline)
        thread_sleep_ms(10);
    KCHECK(capture_test_jack_looks() > looks);          /* looked at while recording */

    capture_test_slow_mic_jack(400);
    looks = capture_test_jack_looks();
    uint64_t end = timer_uptime_ms() + 1300;            /* a whole slow answer inside */
    uint64_t worst_lock_ns = 0, worst_gap_ms = 0;
    uint64_t passes = audio_test_passes(), pass_at = timer_uptime_ms();
    while (timer_uptime_ms() < end) {
        uint64_t t0 = timer_uptime_ns();
        (void)audio_stream_recoveries();                /* takes the audio lock */
        uint64_t took = timer_uptime_ns() - t0;
        if (took > worst_lock_ns)
            worst_lock_ns = took;
        uint64_t now = timer_uptime_ms(), p = audio_test_passes();
        if (p != passes) {
            passes = p;
            pass_at = now;
        } else if (now - pass_at > worst_gap_ms) {
            worst_gap_ms = now - pass_at;
        }
        thread_sleep_ms(2);
    }
    capture_test_slow_mic_jack(0);
    deadline = timer_deadline_ms(3000);
    while (capture_test_jack_looks() == looks && timer_ticks() < deadline)
        thread_sleep_ms(10);
    uint64_t looks_after = capture_test_jack_looks();
    kobject_put(s);
    KCHECK(wait_for(input_stopped, 1000));
    kprintf("    (audio lock taken within %lu us at worst, mixer passes at most %lu ms apart)\n",
            (unsigned long)(worst_lock_ns / 1000), (unsigned long)worst_gap_ms);
    KCHECK(worst_lock_ns < 50000000ull);                /* < 50 ms, not 400 */
    KCHECK(worst_gap_ms < 150);
    KCHECK(looks_after > looks);                        /* the answer still counts */
}

/*
 * capture_test.c - the microphone (docs/AUDIO.md): who may record
 * (mic_access.c: the rules, the questions, the store file's text) and the
 * capture streams (capture.c) on the real driver - QEMU's intel-hda with
 * hda-duplex, whose line in is what records there (tests/run-tests.sh;
 * with a tone fed in when the host can, else silence at the real rate).
 *
 * The tests that need a microphone say so and only check the refusals
 * without one (a run without intel-hda). The permission table is the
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
#include "sched/thread.h"
#include "fs/vfs.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/kprintf.h"

/* ------------------------------------------------ the store's text -- */

KTEST(mic_store_text_round_trips)
{
    struct mic_entry in[3] = {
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
    struct mic_entry out[4];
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
    struct mic_entry out[4];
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
    KCHECK_EQ(mic_answer(id, AUDIO_MIC_ALLOW, 1001), -EPERM);
    KCHECK_EQ(mic_answer(id, AUDIO_MIC_ALLOW, 1000), 0);
    KCHECK_EQ(mic_answer(id, AUDIO_MIC_ALLOW, 1000), -ENOENT);    /* answered */
    KCHECK_EQ(access_of(1000, "app:recorder", rule), AUDIO_MIC_ACCESS_ALLOWED);
    KCHECK(mic_allowed_now(1000, "app:recorder"));
    KCHECK_EQ(mic_ask(1000, "app:recorder", 42, "recorder"), -EALREADY);
    /* Per account: the same app of another account is not allowed. */
    KCHECK_EQ(access_of(1001, "app:recorder", rule), AUDIO_MIC_ACCESS_NOT_ASKED);
    /* Settings: deny, then forget. */
    KCHECK_EQ(mic_set(1000, "app:recorder", true), 0);
    KCHECK_EQ(access_of(1000, "app:recorder", rule), AUDIO_MIC_ACCESS_DENIED);
    KCHECK(strstr(rule, "Settings") != NULL);
    KCHECK(!mic_allowed_now(1000, "app:recorder"));
    KCHECK_EQ(mic_set(1000, "app:recorder", false), 0);
    KCHECK_EQ(access_of(1000, "app:recorder", rule), AUDIO_MIC_ACCESS_NOT_ASKED);
    KCHECK_EQ(mic_set(1000, "app:recorder", false), -ENOENT);
    KCHECK_EQ(mic_set(1000, "nonsense", true), -EINVAL);
    /* "Don't allow" is remembered too. */
    KCHECK_EQ(mic_ask(1000, "bin:tool", 43, "tool"), 0);
    KCHECK_EQ(mic_answer(question_for(1000, "bin:tool"), AUDIO_MIC_DENY, 0), 0);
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
    KCHECK_EQ(mic_answer(question_for(1000, "app:a"), AUDIO_MIC_NOT_NOW, 1000), 0);
    KCHECK_EQ(mic_access(1000, "app:a", &quiet, rule, sizeof rule), AUDIO_MIC_ACCESS_QUIET);
    KCHECK(quiet > 25000 && quiet <= AUDIO_MIC_ASK_QUIET_MS);
    KCHECK_EQ(mic_ask(1000, "app:a", 1, "a"), -EAGAIN);
    struct audio_mic_app apps[2];
    KCHECK_EQ(mic_apps(0, apps, 2, NULL), 0);                /* nothing remembered */
    /* AUDIO_MIC_QUESTIONS_MAX questions wait at most. */
    char subject[16];
    for (unsigned i = 0; i < AUDIO_MIC_QUESTIONS_MAX; i++) {
        ksnprintf(subject, sizeof subject, "app:q%u", i);
        KCHECK_EQ(mic_ask(1000, subject, 1, "q"), 0);
    }
    KCHECK_EQ(mic_ask(1000, "app:one-more", 1, "q"), -EBUSY);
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
    if (!have_mic()) {
        c = config_of(1, 0);
        KCHECK_EQ(capture_open(&who, &c, &s), -ENODEV);
        /* Skipped: no microphone (QEMU: -device intel-hda -device hda-duplex). */
    }
}

KTEST(capture_records_reads_and_stops_the_input_when_closed)
{
    if (!have_mic())
        return;                         /* Skipped: no microphone. */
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
    /* The indicator's list: one program, the kernel. */
    struct audio_capture_entry list[AUDIO_CAPTURE_STREAMS_MAX];
    KCHECK_EQ(capture_list(list, AUDIO_CAPTURE_STREAMS_MAX), 1);
    KCHECK_EQ(list[0].pid, 9001);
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

KTEST(capture_checks_the_permission_and_a_revoke_ends_the_stream)
{
    if (!have_mic())
        return;                         /* Skipped: no microphone. */
    mic_test_reset(false);
    struct capture_who who = user_who(9002, "app:captest");
    struct audio_capture_config c = config_of(2, 0);
    struct kobject *s;
    KCHECK_EQ(capture_open(&who, &c, &s), -EACCES);         /* never asked */
    KCHECK_EQ(mic_ask(UID_USER, "app:captest", 9002, "captest"), 0);
    KCHECK_EQ(capture_open(&who, &c, &s), -EACCES);         /* asked, not answered */
    KCHECK_EQ(mic_answer(question_for(UID_USER, "app:captest"), AUDIO_MIC_ALLOW, UID_USER), 0);
    KCHECK_EQ(capture_open(&who, &c, &s), 0);
    KCHECK(capture_in_use(UID_USER, "app:captest"));
    static int16_t buffer[4800 * 2];
    KCHECK_EQ(read_frames(s, buffer, 480, 2), 1920);
    /* Settings takes it back: the stream ends at once; what it had is
     * still read, then -ECANCELED. */
    KCHECK_EQ(mic_set(UID_USER, "app:captest", true), 0);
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
    struct audio_capture_entry list[AUDIO_CAPTURE_STREAMS_MAX];
    KCHECK_EQ(capture_list(list, AUDIO_CAPTURE_STREAMS_MAX), 0);    /* not listed */
    struct kobject *again;
    KCHECK_EQ(capture_open(&who, &c, &again), -EACCES);   /* denied now */
    kobject_put(s);
    KCHECK(wait_for(no_streams, 1000));
    mic_test_reset(false);
}

KTEST(capture_limits_streams_per_program_and_in_all)
{
    if (!have_mic())
        return;                         /* Skipped: no microphone. */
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
    struct audio_capture_entry list[AUDIO_CAPTURE_STREAMS_MAX];
    size_t programs = capture_list(list, AUDIO_CAPTURE_STREAMS_MAX);
    KCHECK_EQ(programs, 1 + (AUDIO_CAPTURE_STREAMS_MAX - 2));
    KCHECK_EQ(list[0].streams, 2);
    KCHECK_EQ(capture_list(list, 1), programs);                 /* the count, cut copy */
    for (size_t i = 0; i < opened; i++)
        kobject_put(s[i]);
    KCHECK_EQ(capture_test_streams(), 0);
}

KTEST(capture_restarts_a_failed_input_once_then_gives_up)
{
    if (!have_mic())
        return;                         /* Skipped: no microphone. */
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
    if (!have_mic())
        return;                         /* Skipped: no microphone. */
    KCHECK_EQ(capture_set_mute(true), 0);
    struct capture_who who = kernel_who(9400);
    struct audio_capture_config c = config_of(2, 0);
    struct kobject *s;
    KCHECK_EQ(capture_open(&who, &c, &s), 0);
    static int16_t buffer[9600 * 2];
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
    mic_test_reset(false);
}

KTEST(microphone_refuses_a_program_never_asked_and_asks)
{
    mic_test_reset(false);
    struct cred user = CRED_USER;
    KCHECK_EQ(RUN(&user, "mictest", "refused"), 0);
    if (have_mic())
        KCHECK(question_for(UID_USER, "bin:mictest") != 0);
    mic_test_reset(false);
}

KTEST(microphone_records_for_an_allowed_program)
{
    if (!have_mic())
        return;                         /* Skipped: no microphone. */
    mic_test_reset(false);
    struct cred user = CRED_USER;
    KCHECK_EQ(RUN(NULL, "mictest", "record", "200", "2"), 0);      /* root: allowed */
    KCHECK_EQ(RUN(&user, "mictest", "record", "200", "1"), 100);   /* not asked */
    KCHECK_EQ(mic_ask(UID_USER, "bin:mictest", 1, "mictest"), 0);
    KCHECK_EQ(mic_answer(question_for(UID_USER, "bin:mictest"), AUDIO_MIC_ALLOW, 0), 0);
    KCHECK_EQ(RUN(&user, "mictest", "record", "200", "1"), 0);
    KCHECK_EQ(capture_test_streams(), 0);
    mic_test_reset(false);
}

static int64_t held_pid;

static bool held_listed(void)
{
    struct audio_capture_entry list[AUDIO_CAPTURE_STREAMS_MAX];
    size_t n = capture_list(list, AUDIO_CAPTURE_STREAMS_MAX);
    for (size_t i = 0; i < n && i < AUDIO_CAPTURE_STREAMS_MAX; i++)
        if (list[i].pid == held_pid)
            return true;
    return false;
}

KTEST(microphone_stream_of_a_killed_program_is_gone)
{
    if (!have_mic())
        return;                         /* Skipped: no microphone. */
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
    if (!have_mic())
        return;                         /* Skipped: no microphone. */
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
    if (!have_mic())
        return;                         /* Skipped: no microphone. */
    struct file_info info;
    if (vfs_stat("/disk/Kovalen/mic-tone", &info) < 0) {
        kprintf("  note: no tone fed to the line in (the host has no ALSA file input): skipped\n");
        return;
    }
    KCHECK_EQ(RUN(NULL, "mictest", "tone"), 0);
}

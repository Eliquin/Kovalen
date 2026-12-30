/*
 * mictest - checks the microphone's system calls from a program
 * (abi/audio.h THE MICROPHONE; drivers/audio/capture_test.c runs it).
 * Exit code: the number of failed checks (details printed), except where
 * a mode says otherwise.
 *
 *   mictest args          every bad argument of every microphone op is
 *                         refused, with or without a microphone; the
 *                         answer op is refused to anyone but the question
 *                         window, the report to anyone but root
 *   mictest person        run while someone is logged in, as that person,
 *                         by a program that is not Settings or portalk:
 *                         un-muting, forgetting and denying another
 *                         program are refused (the person's own); muting
 *                         and denying itself are not
 *   mictest refused       as an account that was never asked: the info
 *                         says "not asked" and why, opening is -EACCES,
 *                         asking puts a question up (its own account's
 *                         list shows it)
 *   mictest nodesk        as an account never asked, while no desktop of
 *                         its own can show a question (nobody logged in,
 *                         a text console session, another account's
 *                         desktop; K663): the info says "not asked, and
 *                         can't be" and why, asking is refused at once
 *                         (-EHOSTDOWN, every time: no quiet time) and no
 *                         question waits
 *   mictest record MS CH  records MS milliseconds of CH (1 or 2) channels
 *                         and checks the counts add up; prints the peak
 *   mictest hold          records until the stream is ended: exits 7 on
 *                         -ECANCELED (the person stopped it), 8 on -EIO;
 *                         or is killed meanwhile (the test's point)
 *   mictest tone          records a second and checks it is the 1 kHz tone
 *                         tests/run-tests.sh feeds QEMU's line in - at the
 *                         microphone's 48 kHz, then resampled by the kernel
 *                         to 16 kHz (mono) and 44.1 kHz (stereo) (K662)
 */
#include "kovalen.h"

static int failures;

#define EXPECT(call, expected)                                                 \
    do {                                                                       \
        int64_t got_ = (int64_t)(call);                                        \
        if (got_ != (int64_t)(expected)) {                                     \
            printf("mictest: FAILED line %d: %s = %ld, expected %ld\n",        \
                   __LINE__, #call, (long)got_, (long)(expected));             \
            failures++;                                                        \
        }                                                                      \
    } while (0)

#define CHECK(condition)                                                       \
    do {                                                                       \
        if (!(condition)) {                                                    \
            printf("mictest: FAILED line %d: %s\n", __LINE__, #condition);     \
            failures++;                                                        \
        }                                                                      \
    } while (0)

#define KERNEL_ADDRESS  0xffffffff80000000ull
#define END_OF_USER     0x0000800000000000ull

static int16_t samples[48000 * 2];      /* a second of stereo */

static int open_capture_at(uint32_t channels, uint32_t buffer_ms, uint32_t rate)
{
    struct audio_capture_config c;
    memset(&c, 0, sizeof c);
    c.channels = channels;
    c.buffer_ms = buffer_ms;
    c.rate = rate;
    return audio_capture_open(&c);
}

static int open_capture(uint32_t channels, uint32_t buffer_ms)
{
    return open_capture_at(channels, buffer_ms, 0);
}

static void test_arguments(void)
{
    struct account_entry me;
    bool root = identity(&me) == 0 && me.uid == 0;
    struct audio_capture_config c;
    memset(&c, 0, sizeof c);
    EXPECT(syscall3(SYS_AUDIO, AUDIO_OP_END, 0, 0), -EINVAL);
    /* Configurations: checked before anything else, device or not. */
    c.channels = 3;
    EXPECT(audio_capture_open(&c), -EINVAL);
    c.channels = 0;
    EXPECT(audio_capture_open(&c), -EINVAL);
    c.channels = 1;
    c.buffer_ms = AUDIO_CAPTURE_BUFFER_MS_MIN - 1;
    EXPECT(audio_capture_open(&c), -EINVAL);
    c.buffer_ms = AUDIO_CAPTURE_BUFFER_MS_MAX + 1;
    EXPECT(audio_capture_open(&c), -EINVAL);
    c.buffer_ms = 0;
    c.flags = 1;
    EXPECT(audio_capture_open(&c), -EINVAL);
    c.flags = 0;
    c.rate = AUDIO_CAPTURE_RATE_MIN - 1;            /* K662: 8000..48000 */
    EXPECT(audio_capture_open(&c), -EINVAL);
    c.rate = AUDIO_CAPTURE_RATE_MAX + 1;
    EXPECT(audio_capture_open(&c), -EINVAL);
    c.rate = 96000;
    EXPECT(audio_capture_open(&c), -EINVAL);
    c.rate = 0;
    c.reserved[3] = 1;
    EXPECT(audio_capture_open(&c), -EINVAL);
    EXPECT(audio_capture_open((void *)KERNEL_ADDRESS), -EFAULT);
    EXPECT(audio_capture_open(NULL), -EFAULT);
    EXPECT(syscall3(SYS_AUDIO, AUDIO_CAPTURE_OPEN, &c, 1), -EINVAL);
    /* Reads and status on what is no capture stream. */
    EXPECT(audio_capture_read(9999, samples, 4, 0), -EBADF);
    EXPECT(audio_capture_read(0, samples, 4, 2), -EINVAL);          /* unknown flag */
    EXPECT(audio_capture_read(0, (void *)KERNEL_ADDRESS, 4, 0), -EFAULT);
    EXPECT(audio_capture_read(0, (void *)(END_OF_USER - 2), 4, 0), -EFAULT);
    struct audio_capture_status st;
    EXPECT(audio_capture_status(9999, &st), -EBADF);
    EXPECT(audio_capture_status(0, (void *)KERNEL_ADDRESS), -EFAULT);
    EXPECT(syscall4(SYS_AUDIO, AUDIO_CAPTURE_STATUS, 0, &st, 1), -EINVAL);
    int pipe_handles[2];
    if (pipe_create(pipe_handles, 0) == 0) {
        EXPECT(audio_capture_read(pipe_handles[0], samples, 4, 0), -EBADF);    /* wrong kind */
        handle_close(pipe_handles[0]);
        handle_close(pipe_handles[1]);
    }
    /* Lists: a bad buffer, a count that is cut to the limit. */
    struct audio_capture_entry list[2];
    EXPECT(audio_capture_list((void *)KERNEL_ADDRESS, 1), -EFAULT);
    CHECK(audio_capture_list(list, 0) >= 0);
    CHECK(audio_capture_list(NULL, 0) >= 0);
    EXPECT(syscall4(SYS_AUDIO, AUDIO_CAPTURE_LIST, list, 2, 1), -EINVAL);
    EXPECT(audio_mic_questions((void *)KERNEL_ADDRESS, 1), -EFAULT);
    EXPECT(audio_mic_apps((void *)KERNEL_ADDRESS, 1), -EFAULT);
    EXPECT(syscall4(SYS_AUDIO, AUDIO_MIC_APPS, list, 2, 1), -EINVAL);
    /* Stop, mute, info, ask. */
    EXPECT(audio_capture_stop(-1), -EINVAL);
    EXPECT(syscall4(SYS_AUDIO, AUDIO_CAPTURE_STOP, 1, 1, 0), -EINVAL);
    EXPECT(syscall3(SYS_AUDIO, AUDIO_MIC_MUTE, 2, 0), -EINVAL);
    EXPECT(audio_mic_info((void *)KERNEL_ADDRESS), -EFAULT);
    EXPECT(audio_mic_info(NULL), -EFAULT);
    EXPECT(syscall3(SYS_AUDIO, AUDIO_MIC_ASK, 1, 0), -EINVAL);
    /* The answer: arguments first, then only the question window. */
    EXPECT(audio_mic_answer(0, AUDIO_MIC_ALLOW), -EINVAL);
    EXPECT(audio_mic_answer(1, 3), -EINVAL);
    EXPECT(syscall3(SYS_AUDIO, AUDIO_MIC_ANSWER, 1ull << 32, 1), -EINVAL);
    EXPECT(audio_mic_answer(1, AUDIO_MIC_ALLOW), -EPERM);  /* not /bin/portalk of the desktop */
    EXPECT(audio_mic_answer(1, AUDIO_MIC_NOT_NOW), -EPERM);
    /* Set: a subject that can't be one, a pointer that isn't, another
     * account (root only), an "allow" that doesn't exist. */
    EXPECT(audio_mic_set("nonsense", true, me.uid), -EINVAL);
    EXPECT(audio_mic_set("app:", true, me.uid), -EINVAL);
    EXPECT(audio_mic_set("app:a\tb", true, me.uid), -EINVAL);
    EXPECT(audio_mic_set((const char *)KERNEL_ADDRESS, true, me.uid), -EFAULT);
    EXPECT(syscall4(SYS_AUDIO, AUDIO_MIC_SET, "app:x", 2, me.uid), -EINVAL);
    EXPECT(syscall4(SYS_AUDIO, AUDIO_MIC_SET, "app:x", 0, 1ull << 32), -EINVAL);
    /* Forgetting, and denying another program, are the person's own
     * (Settings): refused here, root's programs too. */
    EXPECT(audio_mic_set("app:mictest-other", true, me.uid + 1), -EPERM);
    EXPECT(audio_mic_set("app:mictest-other", true, me.uid), -EPERM);
    EXPECT(audio_mic_set("app:mictest-never-asked", false, me.uid), -EPERM);
    /* Denying itself: allowed, but only what was asked about (-ENOENT:
     * never asked, so refused anyway). */
    EXPECT(audio_mic_set("bin:mictest", true, me.uid), -ENOENT);
    /* The desktop's naming of a question's window: arguments, then the
     * desktop only. */
    EXPECT(audio_mic_show(0, getpid()), -EINVAL);
    EXPECT(audio_mic_show(1, 0), -EINVAL);
    EXPECT(syscall3(SYS_AUDIO, AUDIO_MIC_SHOW, 1ull << 32, getpid()), -EINVAL);
    EXPECT(syscall3(SYS_AUDIO, AUDIO_MIC_SHOW, 1, -1), -EINVAL);
    EXPECT(syscall4(SYS_AUDIO, AUDIO_MIC_SHOW, 1, getpid(), 1), -EINVAL);
    EXPECT(audio_mic_show(1, getpid()), -EPERM);    /* not the session's desktop */
    /* The report. */
    static char report[256];
    if (root) {
        EXPECT(audio_report(report, 0), -EINVAL);
        EXPECT(audio_report(report, AUDIO_REPORT_MAX + 1), -EINVAL);
        EXPECT(audio_report((void *)KERNEL_ADDRESS, 64), -EFAULT);
        long n = audio_report(report, sizeof report);
        CHECK(n == -ERANGE || (n > 0 && (size_t)n < sizeof report));
        CHECK(strlen(report) < sizeof report);
    } else {
        EXPECT(audio_report(report, sizeof report), -EPERM);
    }
    /* Muting: anyone. Un-muting: the person's own (Settings, portalk) -
     * with nobody logged in, nobody's (the test un-mutes in the kernel).
     * Stop follows the volume rule: in the kernel's tests nobody is
     * logged in, so only root may (K976); an account's program is
     * refused before the pid is looked at. */
    EXPECT(audio_mic_mute(true), 0);
    EXPECT(audio_mic_mute(false), -EPERM);
    EXPECT(audio_capture_stop(1), root ? -ESRCH : -EPERM);     /* pid 1 records nothing */
}

/* As the person logged in, from a program that is not one of the two
 * that speak for the person (the test made "bin:mictest-other" and
 * "bin:mictest" allowed for this account first). */
static int person(void)
{
    struct account_entry me;
    EXPECT(identity(&me), 0);
    EXPECT(audio_mic_mute(true), 0);                    /* safer: anyone */
    EXPECT(audio_mic_mute(false), -EPERM);              /* the person's own */
    EXPECT(audio_mic_set("bin:mictest-other", false, me.uid), -EPERM);
    EXPECT(audio_mic_set("bin:mictest-other", true, me.uid), -EPERM);
    struct audio_mic_app apps[4];
    long n = audio_mic_apps(apps, 4);
    EXPECT(n, 2);                                       /* both still there */
    EXPECT(audio_mic_set("bin:mictest", false, me.uid), -EPERM);   /* forget itself: no */
    EXPECT(audio_mic_set("bin:mictest", true, me.uid), 0);        /* deny itself: yes */
    struct audio_mic_info info;
    EXPECT(audio_mic_info(&info), 0);
    EXPECT(info.access, AUDIO_MIC_ACCESS_DENIED);
    EXPECT(audio_mic_show(1, getpid()), -EPERM);
    return failures;
}

static int refused(void)
{
    struct audio_mic_info info;
    EXPECT(audio_mic_info(&info), 0);
    if (!(info.flags & AUDIO_MIC_PRESENT)) {
        EXPECT(open_capture(1, 0), -EACCES);    /* the permission before the device */
        EXPECT(audio_mic_ask(), -ENODEV);
        return failures;
    }
    EXPECT(info.access, AUDIO_MIC_ACCESS_NOT_ASKED);
    CHECK(strcmp(info.subject, "bin:mictest") == 0);
    CHECK(strstr(info.rule, "not asked") != NULL);
    EXPECT(open_capture(1, 0), -EACCES);
    EXPECT(audio_mic_ask(), 0);
    EXPECT(audio_mic_ask(), 0);                 /* the same question, still up */
    EXPECT(audio_mic_info(&info), 0);
    EXPECT(info.access, AUDIO_MIC_ACCESS_ASKING);
    EXPECT(open_capture(1, 0), -EACCES);
    struct account_entry me;
    EXPECT(identity(&me), 0);
    uint32_t me_uid = me.uid;
    struct audio_mic_question q[AUDIO_MIC_QUESTIONS_MAX];
    long n = audio_mic_questions(q, AUDIO_MIC_QUESTIONS_MAX);
    CHECK(n >= 1);
    bool mine = false;
    for (long i = 0; i < n && i < (long)AUDIO_MIC_QUESTIONS_MAX; i++) {
        CHECK(q[i].uid == me_uid);  /* only its own account's */
        mine |= strcmp(q[i].subject, "bin:mictest") == 0 && q[i].pid == getpid();
    }
    CHECK(mine);
    return failures;
}

static int nodesk(void)
{
    struct audio_mic_info info;
    EXPECT(audio_mic_info(&info), 0);
    if (!(info.flags & AUDIO_MIC_PRESENT)) {
        EXPECT(audio_mic_ask(), -ENODEV);       /* the device decides first */
        return failures;
    }
    EXPECT(info.access, AUDIO_MIC_ACCESS_NOT_ASKED);
    CHECK(strstr(info.rule, "not asked, and can't be") != NULL);
    EXPECT(audio_mic_ask(), -EHOSTDOWN);
    EXPECT(audio_mic_ask(), -EHOSTDOWN);        /* again: refused, not quiet */
    EXPECT(audio_mic_info(&info), 0);
    EXPECT(info.access, AUDIO_MIC_ACCESS_NOT_ASKED);
    EXPECT(info.quiet_ms, 0);
    struct audio_mic_question q[AUDIO_MIC_QUESTIONS_MAX];
    long n = audio_mic_questions(q, AUDIO_MIC_QUESTIONS_MAX);
    CHECK(n >= 0);
    for (long i = 0; i < n && i < (long)AUDIO_MIC_QUESTIONS_MAX; i++)
        CHECK(strcmp(q[i].subject, "bin:mictest") != 0);   /* nothing waits */
    return failures;
}

static int record(unsigned ms, unsigned channels)
{
    int s = open_capture(channels, 0);
    if (s < 0) {
        printf("mictest: can't record: %d\n", s);
        return 100;
    }
    size_t frame = channels * 2, want = (size_t)ms * 48 * frame, got = 0;
    if (want > sizeof samples)
        want = sizeof samples;
    EXPECT(audio_capture_read(s, samples, 3, 0), -EINVAL);  /* not whole frames */
    while (got < want) {
        long n = audio_capture_read(s, (uint8_t *)samples + got, want - got, AUDIO_READ_WAIT);
        if (n <= 0) {
            printf("mictest: read: %ld\n", n);
            failures++;
            break;
        }
        CHECK(n % (long)frame == 0);
        got += (size_t)n;
    }
    struct audio_capture_status st;
    EXPECT(audio_capture_status(s, &st), 0);
    EXPECT(st.channels, channels);
    EXPECT(st.rate, AUDIO_SAMPLE_RATE);
    CHECK(st.read_frames == got / frame);
    CHECK(st.captured_frames >= st.read_frames);
    CHECK(st.flags & AUDIO_CAPTURE_FLAG_RUNNING);
    CHECK(st.source[0] != '\0');
    int peak = 0;
    for (size_t i = 0; i < got / 2; i++) {
        int v = samples[i] < 0 ? -samples[i] : samples[i];
        if (v > peak)
            peak = v;
    }
    printf("mictest: recorded %lu frames, lost %lu, peak %d, from %s\n",
           (unsigned long)(got / frame), (unsigned long)st.lost_frames, peak, st.source);
    handle_close(s);
    return failures;
}

static int hold(void)
{
    int s = open_capture(2, 0);
    if (s < 0) {
        printf("mictest: can't record: %d\n", s);
        return 100;
    }
    printf("mictest: recording\n");
    for (;;) {
        long n = audio_capture_read(s, samples, sizeof samples, AUDIO_READ_WAIT);
        if (n == -ECANCELED)
            return 7;
        if (n == -EIO)
            return 8;
        if (n < 0) {
            printf("mictest: read: %ld\n", n);
            return 9;
        }
    }
}

/* tests/run-tests.sh feeds a 1 kHz sine, amplitude 8000, to the line in.
 * Recorded at `rate` (0: the microphone's own) with `channels`: a second,
 * the second half checked (the start may still be the input settling).
 * A resampled 1 kHz is still 1000 zero crossings in half a second, and
 * keeps its level (the filter passes it untouched). */
static int tone_at(uint32_t rate, uint32_t channels)
{
    int s = open_capture_at(channels, 0, rate);
    if (s < 0) {
        printf("mictest: can't record at %u: %d\n", rate, s);
        return 100;
    }
    uint32_t frames = rate != 0 ? rate : AUDIO_SAMPLE_RATE;
    size_t want = (size_t)frames * channels * 2, got = 0;
    while (got < want) {
        long n = audio_capture_read(s, (uint8_t *)samples + got, want - got, AUDIO_READ_WAIT);
        if (n <= 0) {
            printf("mictest: read: %ld\n", n);
            return 100;
        }
        got += (size_t)n;
    }
    struct audio_capture_status st;
    EXPECT(audio_capture_status(s, &st), 0);
    EXPECT(st.rate, frames);
    EXPECT(st.channels, channels);
    EXPECT(st.buffer_frames, frames);           /* the default second */
    handle_close(s);
    /* The second half, the left channel (stereo repeats a mono line in). */
    size_t half = frames / 2;
    unsigned crossings = 0;
    int peak = 0;
    for (size_t i = half + 1; i < frames; i++) {
        int16_t a = samples[(i - 1) * channels], b = samples[i * channels];
        if ((a < 0) != (b < 0))
            crossings++;
        int v = b < 0 ? -b : b;
        if (v > peak)
            peak = v;
    }
    printf("mictest: tone at %u Hz, %u channel(s): %u zero crossings in 0.5 s "
           "(1 kHz: 1000), peak %d\n", frames, channels, crossings, peak);
    CHECK(crossings >= 900 && crossings <= 1100);
    CHECK(peak >= 2000);
    return failures;
}

static int tone(void)
{
    if (tone_at(0, 1) == 100 || tone_at(16000, 1) == 100 || tone_at(44100, 2) == 100)
        return 100;
    return failures;
}

static unsigned number(const char *s)
{
    unsigned n = 0;
    while (*s >= '0' && *s <= '9' && n < 100000)
        n = n * 10 + (unsigned)(*s++ - '0');
    return n;
}

int main(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "args") == 0) {
        test_arguments();
        printf("mictest args: %s\n", failures == 0 ? "passed" : "FAILED");
        return failures;
    }
    if (argc == 2 && strcmp(argv[1], "person") == 0)
        return person();
    if (argc == 2 && strcmp(argv[1], "refused") == 0)
        return refused();
    if (argc == 2 && strcmp(argv[1], "nodesk") == 0)
        return nodesk();
    if (argc == 4 && strcmp(argv[1], "record") == 0)
        return record(number(argv[2]), number(argv[3]));
    if (argc == 2 && strcmp(argv[1], "hold") == 0)
        return hold();
    if (argc == 2 && strcmp(argv[1], "tone") == 0)
        return tone();
    printf("usage: mictest args | person | refused | nodesk | record MS CHANNELS | hold | tone\n");
    return 2;
}

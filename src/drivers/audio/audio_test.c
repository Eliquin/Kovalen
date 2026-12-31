/*
 * audio_test.c - tests for the mixer as the system runs it (audio.c):
 * streams through the real device (QEMU's intel-hda + hda-duplex in
 * `make test`) and through the null output, the playback clock against
 * the real clock, underruns, pause / flush / drain, several streams at
 * once, and a program that ends in the middle of its sound giving back
 * every byte. The exact sample arithmetic is checked in mixer_test.c.
 *
 * The streams here play at volume 0 (or quietly): the mixer works the
 * same, nobody near the test machine hears it.
 */
#include "test/ktest.h"
#include "drivers/audio/audio.h"
#include "drivers/audio/hda.h"
#include "drivers/timer.h"
#include "proc/object.h"
#include "proc/process.h"
#include "proc/cred.h"
#include "session/session.h"
#include "proc/syscall_audio.h"
#include "sched/thread.h"
#include "mm/kheap.h"
#include "mm/leakcheck.h"
#include "lib/string.h"
#include "lib/kprintf.h"
#include "lib/errno.h"

static struct kobject *open_stream(uint32_t format, uint32_t channels, uint32_t rate,
                                   uint32_t buffer_ms, uint32_t volume)
{
    struct audio_stream_config c = {
        .format = format, .channels = channels, .rate = rate,
        .buffer_ms = buffer_ms, .volume = volume,
    };
    struct kobject *s = NULL;
    return audio_stream_open(&c, &s) == 0 ? s : NULL;
}

static struct audio_stream_status status_of(struct kobject *s)
{
    struct audio_stream_status st;
    audio_stream_status(s, &st);
    return st;
}

/* Write what fits of `frames` frames of `data` (repeated as needed). */
static void top_up(struct kobject *s, const void *data, size_t bytes)
{
    while (audio_stream_write(s, data, bytes, 0, false) == (int64_t)bytes)
        ;
}

KTEST(audio_stream_configuration_is_checked)
{
    struct audio_stream_config good = {
        .format = AUDIO_FORMAT_S16, .channels = 2, .rate = 44100, .volume = 0,
    };
    struct kobject *s;
    struct audio_stream_config c;
#define BAD(field, value) \
    do { c = good; c.field = value; KCHECK_EQ(audio_stream_open(&c, &s), -EINVAL); } while (0)
    BAD(format, 0);
    BAD(format, 3);
    BAD(channels, 0);
    BAD(channels, 3);
    BAD(rate, 7999);
    BAD(rate, 48001);
    BAD(buffer_ms, 9);
    BAD(buffer_ms, 2001);
    BAD(volume, 101);
    BAD(flags, 4);
    BAD(reserved[1], 1);
#undef BAD
    KCHECK_EQ(audio_stream_open(&good, &s), 0);
    struct audio_stream_status st = status_of(s);
    KCHECK_EQ(st.rate, 44100);
    KCHECK_EQ(st.buffer_frames, 44100 * AUDIO_STREAM_BUFFER_MS_DEFAULT / 1000);
    KCHECK(st.flags & AUDIO_STREAM_FLAG_DRAINED);
    KCHECK_EQ(audio_stream_write(s, "abc", 3, 0, false), -EINVAL);   /* not a frame */
    KCHECK_EQ(audio_stream_write(s, "abcd", 4, 2, false), -EINVAL);  /* unknown flag */
    KCHECK_EQ(audio_stream_flush(s, AUDIO_FADE_MAX_MS + 1), -EINVAL);
    KCHECK_EQ(audio_stream_set_volume(s, 101, false), -EINVAL);
    kobject_put(s);
    /* The biggest buffer is cut to AUDIO_STREAM_BUFFER_BYTES_MAX. */
    c = good;
    c.format = AUDIO_FORMAT_F32;
    c.buffer_ms = AUDIO_STREAM_BUFFER_MS_MAX;
    KCHECK_EQ(audio_stream_open(&c, &s), 0);
    KCHECK_EQ(status_of(s).buffer_frames, AUDIO_STREAM_BUFFER_BYTES_MAX / 8);
    kobject_put(s);
}

/* Play 44.1 kHz silence for ~2.5 s on the current output and measure the
 * clock's rate against the monotonic clock. Returns it in frames per
 * second (0: something failed), counting frames an underrun skipped as
 * played (the clock rightly holds still there; the device did not). */
static uint64_t measured_clock_rate(bool *no_device)
{
    enum { RATE = 44100, PIECE = 4410 };
    struct kobject *s = open_stream(AUDIO_FORMAT_S16, 2, RATE, 1000, 0);
    int16_t *silence = kzalloc(PIECE * 4);
    uint64_t rate = 0;
    if (s == NULL || silence == NULL)
        goto done;
    top_up(s, silence, PIECE * 4);
    for (int i = 0; i < 8; i++) {                   /* let it settle */
        thread_sleep_ms(50);
        top_up(s, silence, PIECE * 4);
    }
    uint64_t skipped_a, skipped_b;
    audio_device_underruns(&skipped_a);
    struct audio_stream_status a = status_of(s);
    for (int i = 0; i < 40; i++) {
        thread_sleep_ms(50);
        top_up(s, silence, PIECE * 4);
    }
    struct audio_stream_status b = status_of(s);
    audio_device_underruns(&skipped_b);
    *no_device = (b.flags & AUDIO_STREAM_FLAG_NO_DEVICE) != 0;
    if (b.time_ns <= a.time_ns || b.played_frames <= a.played_frames || b.underruns != 0)
        goto done;
    uint64_t played = b.played_frames - a.played_frames + (skipped_b - skipped_a) * RATE / 48000;
    rate = played * 1000000000ull / (b.time_ns - a.time_ns);
done:
    if (s != NULL)
        kobject_put(s);
    kfree(silence);
    return rate;
}

KTEST(audio_stream_clock_runs_at_the_real_rate)
{
    /* The device (QEMU's HD Audio here), then the null output. Within
     * 10 %: QEMU moves the DMA position in steps of a few ms, and a busy
     * host makes both sides of the measurement late. */
    bool no_device = false;
    uint64_t rate = measured_clock_rate(&no_device);
    KCHECK(rate > 44100 * 9 / 10 && rate < 44100 * 11 / 10);
    if (rate == 0 || rate <= 44100 * 9 / 10 || rate >= 44100 * 11 / 10)
        KCHECK_EQ(rate, 44100);                     /* (shows the number) */
    KCHECK_EQ(no_device, audio_uses_null_output());

    audio_force_null_output(true);
    KCHECK(audio_uses_null_output());
    rate = measured_clock_rate(&no_device);
    audio_force_null_output(false);
    KCHECK(no_device);
    KCHECK(rate > 44100 * 9 / 10 && rate < 44100 * 11 / 10);
    if (rate == 0 || rate <= 44100 * 9 / 10 || rate >= 44100 * 11 / 10)
        KCHECK_EQ(rate, 44100);
}

KTEST(audio_streams_play_together_and_drain)
{
    enum { A_FRAMES = 48000 * 3 / 10, B_FRAMES = 22050 * 3 / 10 };
    struct kobject *a = open_stream(AUDIO_FORMAT_S16, 2, 48000, 500, 0);
    struct kobject *b = open_stream(AUDIO_FORMAT_S16, 1, 22050, 500, 0);
    int16_t *sa = kzalloc(A_FRAMES * 4), *sb = kzalloc(B_FRAMES * 2);
    KCHECK(a && b && sa && sb);
    if (!a || !b || !sa || !sb)
        goto done;
    KCHECK_EQ(audio_stream_write(a, sa, A_FRAMES * 4, AUDIO_WRITE_WAIT, false), A_FRAMES * 4);
    KCHECK_EQ(audio_stream_write(b, sb, B_FRAMES * 2, AUDIO_WRITE_WAIT, false), B_FRAMES * 2);
    /* Both at the same time (the old driver played one after the other). */
    bool together = false;
    uint64_t deadline = timer_deadline_ms(1000);
    while (!together && timer_ticks() < deadline) {
        struct audio_stream_status x = status_of(a), y = status_of(b);
        together = x.played_frames > 0 && y.played_frames > 0 &&
                   x.played_frames < A_FRAMES && y.played_frames < B_FRAMES;
        thread_sleep_ms(5);
    }
    KCHECK(together);
    /* Both are draining from now on (b ends while we wait for a): running
     * dry is their end, not an underrun. */
    KCHECK_EQ(audio_stream_drain(b, 0), -ETIMEDOUT);
    KCHECK_EQ(audio_stream_drain(a, 5000), 0);
    KCHECK_EQ(audio_stream_drain(b, 5000), 0);
    struct audio_stream_status x = status_of(a), y = status_of(b);
    /* Every frame written was heard, exactly. */
    KCHECK_EQ(x.played_frames, A_FRAMES);
    KCHECK_EQ(y.played_frames, B_FRAMES);
    KCHECK_EQ(x.written_frames, A_FRAMES);
    KCHECK_EQ(x.queued_frames, 0);
    KCHECK(x.flags & AUDIO_STREAM_FLAG_DRAINED);
    KCHECK(!(x.flags & AUDIO_STREAM_FLAG_PLAYING));
    KCHECK_EQ(x.underruns, 0);
    KCHECK_EQ(y.underruns, 0);
    KCHECK_EQ(audio_stream_drain(a, 0), 0);         /* (asking again) */
done:
    if (a) kobject_put(a);
    if (b) kobject_put(b);
    kfree(sa);
    kfree(sb);
}

KTEST(audio_stream_pause_flush_and_drain)
{
    struct kobject *s = open_stream(AUDIO_FORMAT_S16, 2, 48000, 1000, 0);
    int16_t *data = kzalloc(38400 * 4);
    KCHECK(s && data);
    if (!s || !data)
        goto done;
    KCHECK_EQ(audio_stream_write(s, data, 38400 * 4, 0, false), 38400 * 4);  /* 0.8 s */
    KCHECK(!(s->ops->poll(s, RIGHT_WRITE) & HANDLE_WRITABLE));    /* 80 % full */
    thread_sleep_ms(100);
    KCHECK_EQ(audio_stream_pause(s, true), 0);
    thread_sleep_ms(120);                           /* the fade and the lead play out */
    struct audio_stream_status p1 = status_of(s);
    KCHECK(p1.flags & AUDIO_STREAM_FLAG_PAUSED);
    KCHECK(!(p1.flags & AUDIO_STREAM_FLAG_PLAYING));
    thread_sleep_ms(150);
    struct audio_stream_status p2 = status_of(s);
    KCHECK_EQ(p2.played_frames, p1.played_frames);  /* the clock stands still */
    KCHECK(p2.played_frames > 0);
    KCHECK_EQ(audio_stream_drain(s, 0), -ETIMEDOUT);
    KCHECK_EQ(audio_stream_pause(s, false), 0);
    thread_sleep_ms(100);
    struct audio_stream_status p3 = status_of(s);
    KCHECK(p3.played_frames > p2.played_frames);
    KCHECK(p3.flags & AUDIO_STREAM_FLAG_PLAYING);
    /* Flush: most of it comes back; what stays is the fade and what the
     * device already has. */
    int64_t dropped = audio_stream_flush(s, 5);
    KCHECK(dropped > 0 && dropped % 4 == 0);
    struct audio_stream_status f = status_of(s);
    KCHECK(f.queued_frames <= (AUDIO_LEAD_MAX_MS + 40) * 48);
    KCHECK_EQ(f.dropped_frames, (uint64_t)dropped / 4);
    KCHECK(s->ops->poll(s, RIGHT_WRITE) & HANDLE_WRITABLE);
    KCHECK_EQ(audio_stream_drain(s, 3000), 0);
    f = status_of(s);
    KCHECK(f.flags & AUDIO_STREAM_FLAG_DRAINED);
    KCHECK_EQ(f.queued_frames, 0);
    /* written = heard + thrown away, to the frame. */
    KCHECK_EQ(f.played_frames + f.dropped_frames, f.written_frames);
    /* A short wait that ends before the sound does. */
    KCHECK_EQ(audio_stream_write(s, data, 14400 * 4, 0, false), 14400 * 4);
    KCHECK_EQ(audio_stream_drain(s, 20), -ETIMEDOUT);
    KCHECK_EQ(audio_stream_drain(s, 3000), 0);
done:
    if (s) kobject_put(s);
    kfree(data);
}

KTEST(audio_device_underrun_is_silence_and_counted)
{
    struct kobject *s = open_stream(AUDIO_FORMAT_S16, 1, 48000, 1000, 100);
    int16_t *tone = kmalloc(38400 * 2);
    KCHECK(s && tone);
    if (!s || !tone)
        goto done;
    for (int i = 0; i < 38400; i++)
        tone[i] = (i / 48) % 2 ? 200 : -200;        /* 500 Hz, very quiet */
    KCHECK_EQ(audio_stream_write(s, tone, 38400 * 2, 0, false), 38400 * 2);
    thread_sleep_ms(100);
    KCHECK(audio_buffer_is_clean());
    uint64_t before = audio_device_underruns(NULL);
    audio_hold_mixer_ms(AUDIO_LEAD_MAX_MS * 3);     /* late, on purpose */
    thread_sleep_ms(30);
    KCHECK(audio_device_underruns(NULL) > before);
    /* What the device played meanwhile, and will play if late again, is
     * silence - never the sound of a lap ago. */
    KCHECK(audio_buffer_is_clean());
    struct audio_stream_status st = status_of(s);
    KCHECK(st.flags & AUDIO_STREAM_FLAG_PLAYING);
    KCHECK_EQ(st.underruns, 0);                     /* the stream lost nothing */
    audio_stream_flush(s, 0);
done:
    if (s) kobject_put(s);
    kfree(tone);
}

static int run(const char *program, const char *const *argv, size_t argc)
{
    struct process *p;
    int err = process_spawn(program, argv, argc, NULL, &p);
    if (err < 0)
        return err;
    int code;
    process_wait(p, &code, false, timer_deadline_ms(30000));
    process_release(p);
    return code;
}

/* Wait until only `streams` streams and `programs` programs are left. */
static bool settled(unsigned streams, size_t programs)
{
    uint64_t deadline = timer_deadline_ms(5000);
    while (timer_ticks() < deadline) {
        if (audio_stream_count() == streams && audio_list_programs(NULL, 0) == programs)
            return true;
        thread_sleep_ms(10);
    }
    /* Say what is left, so a failure names it. */
    struct audio_program list[8];
    size_t n = audio_list_programs(list, 8);
    kprintf("    not settled: %u streams (want %u), %zu programs (want %zu)\n",
            audio_stream_count(), streams, n, programs);
    for (size_t i = 0; i < n && i < 8; i++)
        kprintf("      pid %ld %s: %u streams, flags %#x\n", (long)list[i].pid, list[i].name,
                list[i].streams, list[i].flags);
    return false;
}

/*
 * K1020: the counts at the start are taken once the sound of programs
 * that ended before the test has played out and their records are gone
 * (audio_test_settle). They used to be taken at once: right after a test
 * whose programs played the legacy sound, the starting count
 * held their fading records, which went away during the test - and every
 * later "settled" failed. A program that plays and ends just before (the
 * legacy sound, as root) makes that the case here, every run.
 */
KTEST(audio_program_ending_mid_stream_frees_everything)
{
    const char *argv[] = { "audiotest", "exit-playing" };
    const char *before_argv[] = { "audiotest", "legacy" };
    KCHECK_EQ(run("audiotest", before_argv, 2), 1);     /* root: played, not refused */
    audio_test_settle(5000);
    unsigned streams = audio_stream_count();
    size_t programs = audio_list_programs(NULL, 0);
    struct mem_snapshot idle, before, after;
    mem_snapshot_now(&idle);
    KCHECK_EQ(run("audiotest", argv, 2), 0);        /* warm-up */
    KCHECK(settled(streams, programs));
    KCHECK(mem_settle(idle.threads, 10000, &before));
    for (int round = 0; round < 2; round++) {
        KCHECK_EQ(run("audiotest", argv, 2), 0);
        KCHECK(settled(streams, programs));
    }
    audio_forget_volumes();             /* it ends at volume 0 (K116) */
    KCHECK(mem_settle_like(&before, 10000, &after));
    KCHECK_EQ(after.threads, before.threads);
    KCHECK_EQ(after.heap_allocations, before.heap_allocations);
    KCHECK_EQ(after.comparable_pages, before.comparable_pages);
    KCHECK_EQ(after.empty_kernel_tables, 0);
}

/*
 * WHEN THE STREAM FAILS (audio.c): one failure restarts the device's
 * stream and sound goes on from the hardware; a second one soon after
 * hands over to the null output (programs keep playing, their clocks
 * right). With QEMU's intel-hda the restart is the real one: the stream
 * reset and programmed again.
 */
KTEST(audio_failed_stream_is_restarted_once_then_null_output)
{
    if (!audio_wait_ready(5000)) {
        /* No sound device: nothing to restart (the null output plays). */
        KCHECK(audio_uses_null_output());
        return;
    }
    unsigned streams_before = audio_stream_count();
    struct kobject *s = open_stream(AUDIO_FORMAT_S16, 2, 48000, 500, 0);
    int16_t *quiet = kzalloc(9600 * 4);
    KCHECK(s && quiet);
    if (!s || !quiet)
        goto done;
    top_up(s, quiet, 9600 * 4);
    thread_sleep_ms(50);
    KCHECK(!audio_uses_null_output());

    uint64_t before = audio_stream_recoveries();
    audio_test_inject_stream_errors(1);
    uint64_t deadline = timer_deadline_ms(1000);
    while (audio_stream_recoveries() == before && timer_ticks() < deadline)
        thread_sleep_ms(5);
    KCHECK_EQ(audio_stream_recoveries(), before + 1);
    KCHECK(!audio_uses_null_output());              /* restarted on the device */
    /* The restarted stream moves: its clock goes on. */
    top_up(s, quiet, 9600 * 4);
    struct audio_stream_status a = status_of(s);
    thread_sleep_ms(100);
    struct audio_stream_status b = status_of(s);
    KCHECK(b.played_frames > a.played_frames);

    /* Fails again at once: the null output takes over. */
    audio_test_inject_stream_errors(1);
    deadline = timer_deadline_ms(1000);
    while (!audio_uses_null_output() && timer_ticks() < deadline)
        thread_sleep_ms(5);
    KCHECK(audio_uses_null_output());
    KCHECK_EQ(audio_stream_recoveries(), before + 1);
    top_up(s, quiet, 9600 * 4);
    a = status_of(s);
    thread_sleep_ms(100);
    b = status_of(s);
    KCHECK(b.played_frames > a.played_frames);  /* still playing, unheard */
done:
    if (s) {
        audio_stream_flush(s, 0);
        kobject_put(s);
    }
    kfree(quiet);
    KCHECK(audio_test_restore_hardware());          /* for the tests after this */
    KCHECK(!audio_uses_null_output());
    /* The mixer frees a closed stream on its next pass: wait for it, so the
     * next test's starting count is not ours (seen on 1 CPU). */
    deadline = timer_deadline_ms(2000);
    while (audio_stream_count() > streams_before && timer_ticks() < deadline)
        thread_sleep_ms(5);
    KCHECK(audio_stream_count() <= streams_before);
}

/* Audit 7, K969: the one shared legacy sound (AUDIO_PLAY, AUDIO_STOP,
 * AUDIO_FADE_OUT) follows the volume's rule - root and the logged-in
 * person; another account's program (one left over, say) can't cut the
 * person's sound or play over it. */
KTEST(another_accounts_program_cannot_stop_the_persons_sound)
{
    struct cred person = { UID_USER, GID_USERS, 0 };
    struct cred other = { UID_USER + 1, GID_USERS, 0 };
    session_test_login("ktsoundowner", person);
    const char *argv[] = { "audiotest", "legacy" };
    int codes[2] = { -1, -1 };
    const struct cred *who[2] = { &other, &person };
    for (int i = 0; i < 2; i++) {
        struct process *p = NULL;
        if (process_spawn_as("audiotest", argv, 2, NULL, "/", 0, who[i], &p) < 0)
            continue;
        process_wait(p, &codes[i], false, timer_deadline_ms(30000));
        process_release(p);
    }
    session_test_forget();
    KCHECK_EQ(codes[0], 0);             /* all refused */
    KCHECK_EQ(codes[1], 1);             /* none refused */
}

/* Run audiotest MODE as `who`; its exit code (-1 if it didn't run). With
 * `login_screen`, its pid becomes the session's login screen once it has
 * started (sessionk's record of it, as session_test_login_pid makes it). */
static int run_person_only(const char *mode, const struct cred *who, bool login_screen)
{
    const char *argv[] = { "audiotest", mode };
    struct process *p = NULL;
    if (process_spawn_as("audiotest", argv, 2, NULL, "/", 0, who, &p) < 0)
        return -1;
    if (login_screen)
        session_test_login_pid(process_pid(p));
    int code = -1;
    if (process_wait(p, &code, false, timer_deadline_ms(30000)) < 0) {
        process_kill(p);
        process_wait(p, &code, false, WAIT_FOREVER);
        code = -1;
    }
    process_release(p);
    if (login_screen)
        session_test_login_pid(0);
    return code;
}

/*
 * K976 (audit 7): with nobody logged in, the volume, the legacy sound,
 * stopping a microphone or camera stream and the power policy are root's
 * and the login screen's only - no longer every account's (a service, or
 * a program of the last person that ignored the logout's end). With a
 * person logged in: theirs and root's, never another account's.
 */
KTEST(nobody_logged_in_leaves_sound_and_power_to_root_and_the_login_screen)
{
    struct cred person = { UID_USER, GID_USERS, 0 };
    struct cred other = { UID_USER + 1, GID_USERS, 0 };
    struct cred service = { 5, 5, 0 };
    struct cred root = CRED_ROOT;
    session_test_forget();
    KCHECK(!audio_may_change_volume(&person));      /* (the test thread: no login screen) */
    KCHECK(audio_may_change_volume(&root));
    KCHECK_EQ(run_person_only("person-only", &person, false), 0);   /* all refused */
    KCHECK_EQ(run_person_only("person-only", &service, false), 0);
    KCHECK_EQ(run_person_only("person-only", &root, false), 1);     /* none refused */
    /* The login screen (sessionk's own program, its pid on record). */
    KCHECK_EQ(run_person_only("person-only-wait", &person, true), 1);
    /* Someone logged in: the person and root, not another account. */
    session_test_login("ktsoundowner", person);
    KCHECK_EQ(run_person_only("person-only", &person, false), 1);
    KCHECK_EQ(run_person_only("person-only", &other, false), 0);
    KCHECK_EQ(run_person_only("person-only", &root, false), 1);
    session_test_forget();
    audio_forget_volumes();             /* PROGRAM_VOLUME 100 forgets anyway (K116) */
    audio_test_settle(5000);            /* their legacy sound played out (K1020) */
}

/*
 * K1193 (audit 10 drivers): the headphone jack was asked of the codec by
 * the mixer thread with the audio lock held, so a slow codec answer held
 * up the mixing and every program's sound. Now the jack thread asks
 * without the lock. Here the answer takes 800 ms (a codec that slow):
 * meanwhile the audio lock stays free (taken within milliseconds) and the
 * mixer goes on making its passes (at least one per IDLE_WAKE_MS, 100 ms);
 * the answer is still applied afterwards.
 */
KTEST(a_slow_headphone_jack_answer_does_not_hold_the_mixer)
{
    if (!audio_wait_ready(3000)) {
        kprintf("      (skipped: no sound device)\n");
        return;
    }
    uint64_t checks = audio_test_jack_checks();
    uint64_t deadline = timer_deadline_ms(3000);
    while (audio_test_jack_checks() == checks && timer_ticks() < deadline)
        thread_sleep_ms(10);
    KCHECK(audio_test_jack_checks() > checks);          /* the thread runs */

    audio_test_slow_jack_sense(800);
    checks = audio_test_jack_checks();
    uint64_t end = timer_uptime_ms() + 1700;            /* a whole slow answer inside */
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
    audio_test_slow_jack_sense(0);
    deadline = timer_deadline_ms(3000);
    while (audio_test_jack_checks() == checks && timer_ticks() < deadline)
        thread_sleep_ms(10);
    kprintf("    (audio lock taken within %lu us at worst, mixer passes at most %lu ms apart)\n",
            (unsigned long)(worst_lock_ns / 1000), (unsigned long)worst_gap_ms);
    KCHECK(worst_lock_ns < 50000000ull);                /* < 50 ms, not 800 */
    KCHECK(worst_gap_ms < 300);
    KCHECK(audio_test_jack_checks() > checks);          /* the answer still counts */
}

/* K1193's verb_lock: the codec's commands from several threads at once. */
struct asking {
    struct audio_device *d;
    unsigned wrong;
};

static int asking_main(void *argument)
{
    struct asking *a = argument;
    for (int i = 0; i < 30; i++)
        if (!hda_test_ask_vendor(a->d))
            a->wrong++;
    return 0;
}

/*
 * K1193 (the fresh review, F3): the jacks are sensed without the audio
 * lock, so the codec's commands (one CORB/RIRB exchange at a time) have a
 * lock of their own, hda.c's verb_lock - and no test showed it. Here
 * three threads ask the codec at once while every command is made 3 ms
 * slow: never more than one inside the driver at a time, every answer
 * the right one.
 */
KTEST(codec_commands_from_several_threads_take_turns)
{
    struct audio_device *d = audio_test_hardware();
    if (d == NULL) {
        kprintf("      (skipped: no sound device)\n");
        return;
    }
    KCHECK(hda_test_ask_vendor(d));
    hda_test_slow_verbs(3, 0);
    static struct asking a[3];
    struct thread *t[2] = { NULL, NULL };
    for (int i = 0; i < 3; i++)
        a[i] = (struct asking){ .d = d, .wrong = 0 };
    t[0] = thread_create("asking 1", asking_main, &a[0]);
    t[1] = thread_create("asking 2", asking_main, &a[1]);
    asking_main(&a[2]);
    for (int i = 0; i < 2; i++)
        if (t[i] != NULL)
            thread_join(t[i]);
    (void)hda_test_slow_verbs_disarm();
    int most = hda_test_most_verbs_at_once();
    kprintf("    (at most %d command(s) in the driver at once)\n", most);
    KCHECK(t[0] != NULL && t[1] != NULL);
    KCHECK_EQ(most, 1);
    KCHECK_EQ(a[0].wrong + a[1].wrong + a[2].wrong, 0u);
}

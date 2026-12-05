/*
 * syscall_audio.c - SYS_AUDIO: sound for programs (abi/audio.h has the
 * operations, drivers/audio/audio.c does the work).
 *
 * As with every system call, each argument is checked before anything is
 * done: the op must exist, arguments an op doesn't use must be 0, the
 * volume 0..100, mute 0 or 1, a sample buffer whole frames and entirely in
 * the program's memory, a stream handle a handle of a stream (-EBADF).
 * The samples go straight from the program into the stream's buffer with
 * copy_from_user (a bad page there is -EFAULT, and nothing is queued).
 * Nothing waits but AUDIO_STREAM_DRAIN and a write with AUDIO_WRITE_WAIT,
 * and those can be interrupted (-EINTR) when the program is ended.
 *
 * Stream handles have RIGHT_WRITE only: they cannot be sent to another
 * program, because a stream counts as its program's (the per-program
 * volume, the list of programs that play).
 *
 * WHO MAY CHANGE THE VOLUME (audio_may_change_volume)
 * The volume belongs to the person at the computer, so: root, and every
 * program running as the logged-in account - the desktop's panel, a
 * terminal's `volume` command, a media player alike. A program of another
 * account cannot (-EPERM). With nobody logged in (the console before a
 * login, the kernel's tests) there is nobody to protect, and any program
 * may. Unlike SYS_POWER this is not tied to the foreground: the panel is
 * a background part of the desktop, and turning the sound down must work
 * whatever window is in front.
 */
#include "proc/syscall_audio.h"
#include "proc/process.h"
#include "proc/uaccess.h"
#include "proc/object.h"
#include "session/session.h"
#include "drivers/audio/audio.h"
#include "abi/audio.h"
#include "lib/errno.h"

bool audio_may_change_volume(const struct cred *who)
{
    if (cred_is_root(who))
        return true;
    struct cred session;
    if (!session_user(NULL, 0, &session))
        return true;                            /* nobody is logged in */
    return session.uid == who->uid;
}

/* The stream behind `handle` (a new reference), or -EBADF. */
static int get_stream(uint64_t handle, struct kobject **out)
{
    uint32_t rights;
    return handle_get(&process_current()->handles, handle_from_user(handle),
                      KOBJECT_AUDIO_STREAM, RIGHT_WRITE, out, &rights);
}

static int64_t stream_open(uint64_t config_user)
{
    struct audio_stream_config config;
    if (!user_range_ok(config_user, sizeof config) ||
        copy_from_user(&config, (const void *)config_user, sizeof config) < 0)
        return -EFAULT;
    struct kobject *stream;
    int err = audio_stream_open(&config, &stream);
    if (err < 0)
        return err;
    /* Not RIGHT_TRANSFER: a stream is its program's (its volume, its
     * place in the list of programs that play). */
    int handle = handle_install(&process_current()->handles, stream, RIGHT_WRITE);
    kobject_put(stream);                    /* the handle holds its own */
    return handle;
}

/* The stream operations: a = the handle. */
static int64_t stream_op(uint64_t op, uint64_t a, uint64_t b, uint64_t c, uint64_t d)
{
    /* Arguments first, the handle after: a bad argument is -EINVAL
     * whatever the handle. */
    switch (op) {
    case AUDIO_STREAM_WRITE:
        if (d & ~(uint64_t)AUDIO_WRITE_WAIT)
            return -EINVAL;
        if (c > 0 && !user_range_ok(b, c))
            return -EFAULT;
        break;
    case AUDIO_STREAM_PAUSE:
        if (b > 1 || c != 0 || d != 0)
            return -EINVAL;
        break;
    case AUDIO_STREAM_FLUSH:
        if (b > AUDIO_FADE_MAX_MS || c != 0 || d != 0)
            return -EINVAL;
        break;
    case AUDIO_STREAM_DRAIN:
        if (b > AUDIO_DRAIN_MAX_MS || c != 0 || d != 0)
            return -EINVAL;
        break;
    case AUDIO_STREAM_VOLUME:
        if (b > AUDIO_VOLUME_MAX || c > 1 || d != 0)
            return -EINVAL;
        break;
    case AUDIO_STREAM_STATUS:
        if (c != 0 || d != 0)
            return -EINVAL;
        if (!user_range_ok(b, sizeof(struct audio_stream_status)))
            return -EFAULT;
        break;
    default:
        return -EINVAL;
    }
    struct kobject *stream;
    int err = get_stream(a, &stream);
    if (err < 0)
        return err;
    int64_t result;
    switch (op) {
    case AUDIO_STREAM_WRITE:
        result = audio_stream_write(stream, (const void *)b, (size_t)c, (uint32_t)d, true);
        break;
    case AUDIO_STREAM_PAUSE:
        result = audio_stream_pause(stream, b == 1);
        break;
    case AUDIO_STREAM_FLUSH:
        result = audio_stream_flush(stream, (unsigned)b);
        break;
    case AUDIO_STREAM_DRAIN:
        result = audio_stream_drain(stream, b);
        break;
    case AUDIO_STREAM_VOLUME:
        result = audio_stream_set_volume(stream, (unsigned)b, c == 1);
        break;
    default: {                              /* AUDIO_STREAM_STATUS */
        struct audio_stream_status status;
        result = audio_stream_status(stream, &status);
        if (result == 0 && copy_to_user((void *)b, &status, sizeof status) < 0)
            result = -EFAULT;
        break;
    }
    }
    kobject_put(stream);
    return result;
}

static int64_t list_programs(uint64_t out, uint64_t max)
{
    if (max > AUDIO_PROGRAMS_MAX)
        max = AUDIO_PROGRAMS_MAX;           /* (there are never more) */
    if (max > 0 && !user_range_ok(out, max * sizeof(struct audio_program)))
        return -EFAULT;
    struct audio_program list[AUDIO_PROGRAMS_MAX];
    size_t count = audio_list_programs(list, (size_t)max);
    size_t filled = count < max ? count : (size_t)max;
    if (filled > 0 && copy_to_user((void *)out, list, filled * sizeof list[0]) < 0)
        return -EFAULT;
    return (int64_t)count;
}

int64_t sys_audio(uint64_t op, uint64_t a, uint64_t b, uint64_t c, uint64_t d)
{
    if (op >= AUDIO_STREAM_WRITE && op <= AUDIO_STREAM_STATUS)
        return stream_op(op, a, b, c, d);
    struct cred me = process_cred(process_current());
    switch (op) {
    case AUDIO_INFO: {
        if (b != 0 || c != 0 || d != 0)
            return -EINVAL;
        if (!user_range_ok(a, sizeof(struct audio_info)))
            return -EFAULT;
        /* Filled in even without a device (all zeros), so a bad pointer is
         * -EFAULT either way. */
        struct audio_info info;
        int err = audio_get_info(&info);
        if (copy_to_user((void *)a, &info, sizeof info) < 0)
            return -EFAULT;
        return err;
    }
    case AUDIO_SET_VOLUME:
        if (b != 0 || c != 0 || d != 0 || a > AUDIO_VOLUME_MAX)
            return -EINVAL;
        if (!audio_may_change_volume(&me))
            return -EPERM;
        return audio_set_volume((unsigned)a);
    case AUDIO_SET_MUTE:
        if (b != 0 || c != 0 || d != 0 || a > 1)
            return -EINVAL;
        if (!audio_may_change_volume(&me))
            return -EPERM;
        return audio_set_mute(a == 1);
    case AUDIO_PLAY:
        if (c != 0 || d != 0 || b % AUDIO_FRAME_BYTES != 0)
            return -EINVAL;
        if (b > 0 && !user_range_ok(a, b))
            return -EFAULT;
        return audio_play((const void *)a, (size_t)b, true);
    case AUDIO_STOP:
        if (a != 0 || b != 0 || c != 0 || d != 0)
            return -EINVAL;
        return audio_stop();
    case AUDIO_FADE_OUT:
        if (b != 0 || c != 0 || d != 0 || a > AUDIO_FADE_MAX_MS)
            return -EINVAL;
        return audio_fade_out((unsigned)a);
    case AUDIO_STREAM_OPEN:
        if (b != 0 || c != 0 || d != 0)
            return -EINVAL;
        return stream_open(a);
    case AUDIO_PROGRAMS:
        if (c != 0 || d != 0)
            return -EINVAL;
        return list_programs(a, b);
    case AUDIO_PROGRAM_VOLUME:
        if (b > AUDIO_VOLUME_MAX || c > 1 || d != 0 || (int64_t)a < 0)
            return -EINVAL;
        if (!audio_may_change_volume(&me))
            return -EPERM;
        return audio_set_program_volume((int64_t)a, (unsigned)b, c == 1);
    default:
        return -EINVAL;
    }
}

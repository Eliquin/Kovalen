/*
 * syscall_audio.c - SYS_AUDIO: sound for programs (abi/audio.h has the
 * operations, drivers/audio/audio.c does the work).
 *
 * As with every system call, each argument is checked before anything is
 * done: the op must exist, arguments an op doesn't use must be 0, the
 * volume 0..100, mute 0 or 1, a sample buffer whole frames and entirely in
 * the program's memory. The samples go straight from the program into the
 * driver's buffer with copy_from_user (a bad page there is -EFAULT, and
 * the buffer stays silent). Nothing waits: AUDIO_PLAY takes what fits.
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

int64_t sys_audio(uint64_t op, uint64_t a, uint64_t b, uint64_t a4, uint64_t a5)
{
    if (a4 != 0 || a5 != 0)
        return -EINVAL;
    struct cred me = process_cred(process_current());
    switch (op) {
    case AUDIO_INFO: {
        if (b != 0)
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
        if (b != 0 || a > AUDIO_VOLUME_MAX)
            return -EINVAL;
        if (!audio_may_change_volume(&me))
            return -EPERM;
        return audio_set_volume((unsigned)a);
    case AUDIO_SET_MUTE:
        if (b != 0 || a > 1)
            return -EINVAL;
        if (!audio_may_change_volume(&me))
            return -EPERM;
        return audio_set_mute(a == 1);
    case AUDIO_PLAY:
        if (b % AUDIO_FRAME_BYTES != 0)
            return -EINVAL;
        if (b > 0 && !user_range_ok(a, b))
            return -EFAULT;
        return audio_play((const void *)a, (size_t)b, true);
    case AUDIO_STOP:
        if (a != 0 || b != 0)
            return -EINVAL;
        return audio_stop();
    case AUDIO_FADE_OUT:
        if (b != 0 || a > AUDIO_FADE_MAX_MS)
            return -EINVAL;
        return audio_fade_out((unsigned)a);
    default:
        return -EINVAL;
    }
}

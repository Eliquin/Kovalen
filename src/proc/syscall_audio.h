/*
 * syscall_audio.h - SYS_AUDIO (abi/audio.h), implemented in
 * syscall_audio.c and called from syscall.c's table.
 */
#ifndef PROC_SYSCALL_AUDIO_H
#define PROC_SYSCALL_AUDIO_H

#include <stdint.h>
#include <stdbool.h>
#include "proc/cred.h"

int64_t sys_audio(uint64_t op, uint64_t a, uint64_t b, uint64_t a4, uint64_t a5);

/* May the calling program, running as `who`, change the volume or mute?
 * Root; the logged-in person's programs; with nobody logged in, only the
 * session's login screen (K976). (The rule is in abi/audio.h; here so the
 * tests check exactly what programs get.) */
bool audio_may_change_volume(const struct cred *who);

/* THE PERSON'S OWN programs (syscall_audio.c): un-muting the microphone
 * and forgetting or denying another program's answer are taken only from
 * /bin/settings or /bin/portalk of the boot image (`system_program`),
 * whose parent is the session's desktop, running as the person logged
 * in, not an agent. 0 or -EPERM. Pure, so the tests check each fact. */
int mic_person_program(bool system_program, const char *path, int64_t parent_pid,
                       int64_t desktop_pid, const struct cred *cred, bool logged_in,
                       uint32_t person_uid);

#endif

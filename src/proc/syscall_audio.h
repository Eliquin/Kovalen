/*
 * syscall_audio.h - SYS_AUDIO (abi/audio.h), implemented in
 * syscall_audio.c and called from syscall.c's table.
 */
#ifndef PROC_SYSCALL_AUDIO_H
#define PROC_SYSCALL_AUDIO_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "proc/cred.h"

int64_t sys_audio(uint64_t op, uint64_t a, uint64_t b, uint64_t a4, uint64_t a5);

/* May the calling program, running as `who`, change the volume or mute?
 * Root; the logged-in person's programs; with nobody logged in, only the
 * session's login screen (K976). (The rule is in abi/audio.h; here so the
 * tests check exactly what programs get.) */
bool audio_may_change_volume(const struct cred *who);

/* May a microphone or camera question for account `uid` be asked now
 * (K663, K699)? devaccess_can_ask with the session's facts: 0, or
 * -EHOSTDOWN with the rule in `why` (may be NULL). */
int privacy_question_can_ask(uint32_t uid, char *why, size_t why_size);
/* For a NOT_ASKED answer of AUDIO_MIC_INFO / CAMERA_INFO: where no
 * question can be asked, `rule` says so and why ("not asked, and can't
 * be: ..."); otherwise it is left as it is. */
void privacy_not_asked_rule(uint32_t uid, char *rule, size_t size);

/* THE PERSON'S OWN programs (syscall_audio.c): un-muting the microphone
 * and forgetting or denying another program's answer are taken only from
 * /bin/settings or /bin/portalk of the boot image (`system_program`),
 * whose parent is the session's desktop, running as the person logged
 * in, not an agent. 0 or -EPERM. Pure, so the tests check each fact. */
int mic_person_program(bool system_program, const char *path, int64_t parent_pid,
                       int64_t desktop_pid, const struct cred *cred, bool logged_in,
                       uint32_t person_uid);

#endif

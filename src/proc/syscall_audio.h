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

/* May a program running as `who` change the volume or mute? (The rule is
 * in abi/audio.h; here so the tests check exactly what programs get.) */
bool audio_may_change_volume(const struct cred *who);

#endif

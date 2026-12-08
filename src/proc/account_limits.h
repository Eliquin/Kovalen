/*
 * account_limits.h - what one account (uid) may hold of the things the
 * whole system has only so many of (K153).
 *
 * WHY
 * Shared memory, terminals and audio streams each have a system-wide cap
 * (so a program in a loop can't take all of RAM, or all the kernel threads
 * of the terminals). But one account's programs could take the whole cap,
 * and every other account got the "full" error. With one person on the
 * machine that is only denial of service against yourself; it matters
 * once programs from elsewhere run as accounts of their own.
 *
 * THE RULE
 * Each account other than root gets a SHARE of each cap, counted here
 * against the uid the thing was made by (cred_current() when made) and
 * given back when the thing is freed - however that happens: the handle
 * closed, the program ended or crashed (its handles are closed then).
 * Root (the system's own services, the administrator) is counted only in
 * the system-wide caps, and for terminals the others together leave
 * TERMINALS_ROOT_RESERVE free so root can always open one.
 * When a share is used up the error is the one the system-wide cap gives:
 *   shared memory   -ENOMEM   (shm_create: SYS_SHM_CREATE, shared mmap)
 *   terminals       -EAGAIN   (SYS_TERMINAL_OPEN)
 *   audio streams   -ENFILE   (AUDIO_STREAM_OPEN, and AUDIO_PLAY's stream)
 * Pipes have had theirs since K99 (abi/pipe.h, PIPE_MAX_PER_USER).
 *
 * THE NUMBERS - all here:
 */
#ifndef PROC_ACCOUNT_LIMITS_H
#define PROC_ACCOUNT_LIMITS_H

#include <stdint.h>
#include <stdbool.h>

/* Shared memory: all shared memory objects together may hold half of RAM
 * (proc/shm.c); one account a quarter - room for a busy desktop's windows
 * (a full-HD window is 8 MiB), and still another quarter for everyone
 * else. */
#define ACCOUNT_SHM_RAM_DIVISOR     4

/* Terminals: 16 at once in all (TERMINALS_MAX, proc/terminal.c); one
 * account half of them, and all accounts but root together all but one. */
#define TERMINALS_MAX               16
#define ACCOUNT_TERMINALS_MAX       8
#define TERMINALS_ROOT_RESERVE      1

/* Audio streams: AUDIO_STREAMS_MAX (32) in all and AUDIO_STREAMS_PER_PROGRAM
 * (8) per program (abi/audio.h); one account half of all - two programs'
 * worth, and the AUDIO_PLAY stream of each of its programs counts too. */
#define ACCOUNT_AUDIO_STREAMS_MAX   16

/* How many different accounts may hold something at once. One more is
 * refused (with the error above) until one of them has let go of all. */
#define ACCOUNT_LIMIT_SLOTS         32

enum account_resource {
    ACCOUNT_SHM_PAGES,
    ACCOUNT_TERMINALS,
    ACCOUNT_AUDIO_STREAMS,
    ACCOUNT_RESOURCES
};

/* What `uid` may hold of `r` (UINT64_MAX for root: no share of its own). */
uint64_t account_limit(uint32_t uid, enum account_resource r);

/* Count `amount` of `r` against `uid`. False (nothing counted) when that
 * would take it past its share, or when ACCOUNT_LIMIT_SLOTS other
 * accounts hold something already. Root: always true, nothing counted. */
bool account_charge(uint32_t uid, enum account_resource r, uint64_t amount);

/* Give back what account_charge counted, when the thing is freed. */
void account_release(uint32_t uid, enum account_resource r, uint64_t amount);

/* What `uid` holds of `r` now (0 for root) - for tests and a task manager. */
uint64_t account_usage(uint32_t uid, enum account_resource r);

#endif

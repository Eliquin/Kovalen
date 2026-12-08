/*
 * program_log.h - SYS_LOG (87): any program's lines in the kernel log,
 * tagged by the kernel with who wrote them and rate-limited per process
 * (K144; the contract is abi/log.h).
 */
#ifndef PROC_PROGRAM_LOG_H
#define PROC_PROGRAM_LOG_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

struct process;

/*
 * A token bucket that starts full: `debt` is how many of LOG_BURST
 * tokens are spent (0 in a zeroed process), paid back one per
 * LOG_REFILL_MS since `paid_ms`. Each process has one (struct process),
 * changed only under program_log.c's lock.
 */
struct program_log_bucket {
    uint32_t debt;
    uint32_t dropped;               /* lines dropped, not yet reported      */
    uint64_t paid_ms;
};

/* May one more line go out at `now_ms`? Takes a token if so; counts a
 * dropped line if not. For the tests: no lock taken. */
bool program_log_take(struct program_log_bucket *b, uint64_t now_ms);

/* Make text[0..length) one safe line, in place: stops at a '\0';
 * control characters (C0, DEL, the C1 controls U+0080-U+009F), the
 * line and paragraph separators, the bidirectional overrides and
 * malformed UTF-8 bytes become '?'. Returns the length kept. */
size_t program_log_clean(char *text, size_t length);

int64_t sys_log(uint64_t op, uint64_t a, uint64_t b, uint64_t c, uint64_t d);

/* The process is ending: report the lines it had dropped since its last
 * line that went out (process_exit). */
void program_log_process_ended(struct process *p);

#endif

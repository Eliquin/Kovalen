/*
 * log_chain.h - a running SHA-256 chain through the lines of a log, so
 * that erasing or editing a line is seen (G8c; docs/AI.md 3.1, docs/
 * AGENTS.md 3).
 *
 * WHAT A LINE LOOKS LIKE
 * Each line of the security store's logs (security.log, reports.log, each
 * agent's agent-UID-NAME.log) ends with its link:
 *
 *   2026-12-16 10:41:07 exec-refused uid=1000 pid=12 alice: /tmp/x chain=3fa1...9c
 *
 *   chain = SHA-256("kovalen-log-chain-v1" '\n' || previous chain (32
 *           bytes) || the line before " chain=")
 *
 * as 64 lowercase hex digits. The previous chain is the line before's -
 * across rotation too: the first line of a rotated log links to the last
 * line of the copy it replaced (security.log.old). The first line a log
 * ever had links to 32 zero bytes: "the chain starts here".
 *
 * WHO WRITES IT
 * The log's writer, as it appends: the security service (securityk) or,
 * when the service can't, the kernel itself (security/store.c). Both
 * read the end of the file first (log_chain_scan_tail) to learn the last
 * link, and seal the new lines (log_chain_seal) with this one code. The
 * kernel hands them the lines; it does not need to remember where each
 * log's chain ended across boots - the file says.
 *
 * WHAT IT PROVES, AND WHAT NOT
 *   - A line edited, removed, or put in between: the next line's link no
 *     longer matches. `security verify` (log_chain_verify_*) reports the
 *     first broken link, by file and line.
 *   - A whole rotated copy removed from the middle: the same.
 *   - A power cut while a line was written leaves a cut line (no link,
 *     maybe no '\n'). The next writer finds these stray bytes after the
 *     last linked line and ATTESTS them before its own lines: a '\n'
 *     (if the file ended mid-line), then a linked marker line
 *
 *       log-chain: 57 byte(s) after the line before were left by an
 *       interrupted write (sha256 4be2...)
 *
 *     So a cut line is reported as "left by an interrupted write", and an
 *     unchained line anywhere else - put in between linked lines by hand -
 *     breaks the chain. Strays of more than LOG_CHAIN_STRAY_LINES lines
 *     or LOG_CHAIN_STRAY_MAX bytes are no power cut's: they are not
 *     attested, and break the chain where they are.
 *   - Lines added by hand at the END, unchained, look exactly like a
 *     power cut's remains. The writer attests them only where a write
 *     can have been cut (security/store.c, K440: the first write after
 *     an unclean stop, or after a write to that log failed); otherwise
 *     they break the chain. Where they are attested, `security verify`
 *     names the place, so they are seen, but the chain alone can't tell
 *     them from a cut.
 *   - NOT: someone who can write the file and recomputes every link from
 *     the edit to the end. The chain has no secret key; it shows that the
 *     log is one unbroken sequence, not who wrote it. Tail lines cut off
 *     after the last one, or the oldest copies deleted, leave a chain
 *     that still checks. Within one start the kernel keeps each log's end
 *     where the disk's writer can't reach it (security/store.c, THE
 *     KERNEL'S ANCHOR, K439) and `security verify` compares; across
 *     starts, a TPM-sealed key is the next step (PLAN.md K439).
 *   - A chain that starts again mid-log (a writer that could not read
 *     where the log ended: a disk error) is reported as a restart, with
 *     its place: lines before and after it can't be checked against each
 *     other. A restart is also what a forger would make to hide a
 *     removal, so `security verify` calls such a log "restarted", not
 *     intact (exit code 1).
 *
 * Pure code - SHA-256 and strings, no allocation, no system calls - so
 * the kernel, the security service and the `security` program use the
 * same file (and a host fuzzer feeds the reader hostile files).
 */
#ifndef LIB_LOG_CHAIN_H
#define LIB_LOG_CHAIN_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "lib/sha256.h"

#define LOG_CHAIN_HASH      32
#define LOG_CHAIN_FIELD     " chain="
#define LOG_CHAIN_FIELD_LEN 7
#define LOG_CHAIN_HEX       64
#define LOG_CHAIN_SUFFIX    (LOG_CHAIN_FIELD_LEN + LOG_CHAIN_HEX)   /* bytes a link adds */
/* How much of a log's end the writer reads to find its last link: some
 * lines, whatever their length (a store line is a few hundred bytes). */
#define LOG_CHAIN_TAIL      4096
/* The longest line the reader checks; a longer one is not a line of
 * ours (reported as unchained). */
#define LOG_CHAIN_LINE_MAX  2048

/* Where a log's chain ended (its last link). */
struct log_chain {
    uint8_t head[LOG_CHAIN_HASH];
    bool    known;                      /* false: the next line starts a chain */
};

/* The link of a line: `body` is the line without " chain=..." and '\n'.
 * `previous` NULL: a chain's first line (32 zero bytes). */
void log_chain_link(const uint8_t *previous, const char *body, size_t length,
                    uint8_t out[LOG_CHAIN_HASH]);

/* If line[0..length) (no '\n') ends with a well-formed link, true with
 * the link in `chain` and the body's length in *body_length. */
bool log_chain_parse(const char *line, size_t length, uint8_t chain[LOG_CHAIN_HASH],
                     size_t *body_length);

/*
 * Where a log ends, read from its last bytes (`tail`, `size` of them;
 * `whole`: they are the whole file, so the first line is complete):
 *   chain        the last linked line's link (known false if none is in
 *                the bytes: then the next line starts the chain again)
 *   ends_cut     the file does not end with '\n' (cut mid-line)
 *   stray        the bytes after the last linked line (a power cut's
 *                remains), and their SHA-256; attestable when they are no
 *                more than LOG_CHAIN_STRAY_LINES lines and
 *                LOG_CHAIN_STRAY_MAX bytes
 * A linked line that lost only its final '\n' counts as linked (its link
 * is last: if that is all there, so is the line).
 */
#define LOG_CHAIN_STRAY_MAX   2048
#define LOG_CHAIN_STRAY_LINES 3
struct log_chain_end {
    struct log_chain chain;
    bool     ends_cut;
    size_t   stray;                     /* bytes after the last linked line */
    bool     attestable;
    uint8_t  stray_hash[LOG_CHAIN_HASH];
};
void log_chain_scan_tail(const char *tail, size_t size, bool whole, struct log_chain_end *end);

/*
 * Seal lines: in[0..in_size) - lines ended by '\n' (a last one without is
 * taken as a line too) - into out[0..capacity), each followed by its link,
 * the chain moved on. With `end` (may be NULL: a new file) the stray bytes
 * there are dealt with first: a '\n' when it ended mid-line, and the
 * marker line attesting them when they are attestable. Returns the bytes
 * written, or 0 (chain unchanged) if they don't fit: log_chain_sealed_size
 * says how many are needed.
 */
size_t log_chain_sealed_size(const char *in, size_t in_size, const struct log_chain_end *end);
size_t log_chain_seal(struct log_chain *chain, const struct log_chain_end *end, const char *in,
                      size_t in_size, char *out, size_t capacity);

/*
 * Checking a log: its files from the oldest copy to the newest, each
 * line in turn (without its '\n'; `terminated` false only for a last line
 * that had none). `file` names where a problem was found.
 */
#define LOG_CHAIN_PLACE 96
struct log_chain_place {
    char     file[LOG_CHAIN_PLACE];
    uint64_t line;                      /* 1, 2, ... within the file       */
};
struct log_chain_verify {
    struct log_chain chain;             /* the last link checked           */
    uint64_t lines;                     /* lines seen                      */
    uint64_t linked;                    /* lines whose link checked        */
    uint64_t before_chain;              /* unchained lines before the chain began
                                         * (written before G8c)            */
    uint64_t cut;                       /* lines left by interrupted writes,
                                         * attested by the next write      */
    uint64_t restarts;                  /* the chain started again mid-log */
    uint64_t broken;                    /* links that don't check, and
                                         * unchained lines no marker attests */
    bool     started_mid_chain;         /* the first line links to one rotated away */
    bool     cut_at_end;                /* unchained lines at the very end:
                                         * an interrupted write not yet
                                         * attested - or lines added by hand */
    struct log_chain_place first_broken, first_restart, first_cut;
    /* Unchained lines waiting for the next linked one to tell what they
     * were: their bytes ('\n' between them) hashed as they come. */
    uint64_t pending;                   /* lines                            */
    uint64_t pending_bytes;
    struct sha256 pending_hash;
    struct log_chain_place pending_at;  /* the first of them               */
};
void log_chain_verify_begin(struct log_chain_verify *v);
void log_chain_verify_line(struct log_chain_verify *v, const char *file, uint64_t line_number,
                           const char *line, size_t length, bool terminated);
void log_chain_verify_end(struct log_chain_verify *v);

#endif

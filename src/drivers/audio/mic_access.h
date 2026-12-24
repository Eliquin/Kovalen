/*
 * mic_access.h - who may record: the person's answers, app by app
 * (docs/AUDIO.md "Who may record"; abi/audio.h THE MICROPHONE).
 *
 * A program counts as a SUBJECT the kernel can tell and the program
 * can't choose: its installed app ("app:NAME", the identity the hash rule
 * checked at its start - security/apps.h, process->net_app; a program an
 * app started counts as that app), else a program of the boot image
 * ("bin:NAME"), else its path ("path:/home/x/tool"). The person's answer
 * is kept per account and subject: allowed or denied. The table lives in
 * memory and in the security store's `microphone` file (store.c: only
 * the security service and the kernel may write there - root's programs
 * included - so no program can allow itself by editing a file).
 *
 * LOCKS: mic_lock (a spinlock, a leaf) guards the table, the questions
 * and the quiet times; capture.c takes it under audio.lock to check a
 * stream again as it attaches (capture.c, "A RACE WITH A REVOKE"). Saving
 * and loading the file take save_mutex, never with mic_lock held.
 */
#ifndef DRIVERS_AUDIO_MIC_ACCESS_H
#define DRIVERS_AUDIO_MIC_ACCESS_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "abi/audio.h"

struct process;

/* The store file's name in the security store folder. */
#define MIC_STORE_NAME  "microphone"
#define MIC_STORE_MAX   (8u * 1024)     /* 64 lines of at most ~70 bytes     */

/* p's subject into out (AUDIO_MIC_SUBJECT_MAX bytes): 0, or -ENAMETOOLONG
 * (its path doesn't fit: it can't be remembered, so it can't be allowed)
 * or -EINVAL (a path with a control character). */
int  mic_subject_of(const struct process *p, char *out);

/* May `uid`'s program `subject` record? `rule` (at least 96 bytes) gets
 * the words; *quiet_ms how long until it may ask again (ACCESS_QUIET).
 * Loads the store first if it can (may sleep: not with a lock held). */
enum audio_mic_access mic_access(uint32_t uid, const char *subject, uint32_t *quiet_ms,
                                 char *rule, size_t rule_size);
/* The fast check (no load, no sleep; under mic_lock alone): allowed now? */
bool mic_allowed_now(uint32_t uid, const char *subject);

/* Ask the person (AUDIO_MIC_ASK): 0 (a question waits, maybe one asked
 * before), -EALREADY (answered: allowed or denied), -EAGAIN (quiet time),
 * -EBUSY (AUDIO_MIC_QUESTIONS_MAX are waiting), -EPERM (nobody can allow
 * it: root needs no question, a service account has no person). */
int  mic_ask(uint32_t uid, const char *subject, int64_t pid, const char *program);
/* The questions `viewer` may see (root: all; else its own account's):
 * fills up to max, returns how many there are. Runs out old ones first. */
size_t mic_questions(uint32_t viewer, struct audio_mic_question *out, size_t max);
/* Question `id`'s answer (AUDIO_MIC_ALLOW, _DENY or _NOT_NOW), by `answerer` (the question's account or root;
 * the caller checked it is the question window). 0, -ENOENT (no such
 * question: answered, run out), -EPERM (another account's), or the
 * table is full (-ENOSPC: nothing is remembered; the window says so). */
int  mic_answer(uint32_t id, unsigned answer, uint32_t answerer);
/* The remembered answers `viewer` may see; `in_use(uid, subject)` marks
 * those recording now (may be NULL). Returns how many there are. */
size_t mic_apps(uint32_t viewer, struct audio_mic_app *out, size_t max,
                bool (*in_use)(uint32_t uid, const char *subject));
/* Forget (deny false) or deny `uid`'s `subject`: 0, -ENOENT (forget: not
 * remembered), -ENOSPC (deny: the table is full). The caller ends the
 * subject's streams (capture_stop_subject). */
int  mic_set(uint32_t uid, const char *subject, bool deny);

/* The store's text (pure; tested): mic_format writes the table, mic_parse
 * reads one - every line checked, the whole refused (-EINVAL) if any line
 * is wrong or the end line is missing (a cut write). */
struct mic_entry {
    bool     used;
    bool     allowed;
    uint32_t uid;
    char     subject[AUDIO_MIC_SUBJECT_MAX];
};
size_t mic_format(const struct mic_entry *entries, size_t count, char *out, size_t size);
int    mic_parse(const char *text, size_t length, struct mic_entry *out, size_t max,
                 size_t *count);
/* Is this a subject the table may hold ("app:", "bin:" or "path:", then
 * 1..AUDIO_MIC_SUBJECT_MAX - 1 - prefix bytes of printable text)? */
bool   mic_subject_valid(const char *subject);

/* Tests: forget everything in memory; `persist` false keeps the store
 * file out of it (nothing loaded or saved) until it is set back. */
void mic_test_reset(bool persist);

#endif

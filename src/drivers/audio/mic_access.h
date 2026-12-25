/*
 * mic_access.h - who may record: the person's answers, app by app
 * (docs/AUDIO.md "Who may record"; abi/audio.h THE MICROPHONE).
 *
 * A program counts as a SUBJECT the kernel can tell and the program
 * can't choose: its installed app ("app:NAME", the identity the hash rule
 * checked at its start - security/apps.h, process->net_app, and only
 * for the app's own image: a program an app started counts as itself),
 * else a program of the boot image
 * ("bin:NAME"), else its path ("path:/home/x/tool"). The person's answer
 * is kept per account and subject: allowed or denied. The table lives in
 * memory and in the security store's `microphone` file (store.c: only
 * the security service and the kernel may write there - root's programs
 * included - so no program can allow itself by editing a file).
 *
 * The work is security/device_access.c's (one instance for the
 * microphone, one for the camera: the same rules, separate answers);
 * this file is the microphone's instance and its words.
 *
 * LOCKS: the instance's lock (a spinlock, a leaf) guards the table, the
 * questions and the quiet times; capture.c takes it under audio.lock to
 * check a stream again as it attaches (capture.c, "A RACE WITH A
 * REVOKE"). Saving and loading the file take the instance's save mutex,
 * never with the leaf lock held.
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
 * -EBUSY (AUDIO_MIC_QUESTIONS_MAX are waiting, or the account's
 * AUDIO_MIC_QUESTIONS_PER_ACCOUNT), -EPERM (nobody can allow
 * it: root needs no question, a service account has no person). */
int  mic_ask(uint32_t uid, const char *subject, int64_t pid, const char *program);
/* The questions `viewer` may see (root: all; else its own account's):
 * fills up to max, returns how many there are. Runs out old ones first. */
size_t mic_questions(uint32_t viewer, struct audio_mic_question *out, size_t max);
/* The desktop `desktop_pid` shows question `id` in its portalk
 * `portalk_pid` (AUDIO_MIC_SHOW; the caller checked both). 0, -ENOENT (no
 * such question), -EPERM (not `person_uid`'s question), -EINVAL. */
int  mic_show(uint32_t id, int64_t portalk_pid, int64_t desktop_pid, uint32_t person_uid);
/* The window that answers: its pid and the desktop of now. */
struct mic_window {
    int64_t pid;
    int64_t desktop;
};
/* Question `id`'s answer (AUDIO_MIC_ALLOW, _DENY or _NOT_NOW), by
 * `answerer` (the question's account or root) from `window` (the caller
 * checked it is the desktop's portalk; it must be the one mic_show named
 * for this question, by that same desktop; NULL: the kernel itself, for
 * tests). 0, -ENOENT (no such question: answered, run out), -EPERM
 * (another account's, or not the window shown for it), or the table or
 * the account's share is full (-ENOSPC: nothing is remembered; the
 * window says so). */
int  mic_answer(uint32_t id, unsigned answer, uint32_t answerer, const struct mic_window *window);
/* The remembered answers `viewer` may see; `in_use(uid, subject)` marks
 * those recording now (may be NULL). Returns how many there are. */
size_t mic_apps(uint32_t viewer, struct audio_mic_app *out, size_t max,
                bool (*in_use)(uint32_t uid, const char *subject));
/* Forget (deny false) or deny `uid`'s `subject`: 0, -ENOENT (forget: not
 * remembered; deny: neither remembered nor asked about - a subject never
 * asked about is refused anyway, and spends no row), -ENOSPC (deny: the
 * table or the account's share is full). The caller checked who may
 * (proc/syscall_audio.c) and ends the subject's streams
 * (capture_stop_subject). `by_person`: the person's change, on disk when
 * this returns; false: the program denying itself, written paced (K669,
 * security/device_access.c "WHEN IT IS WRITTEN"). */
int  mic_set(uint32_t uid, const char *subject, bool deny, bool by_person);

/* The store's text (pure; tested): mic_format writes the table, mic_parse
 * reads one - every line checked, the whole refused (-EINVAL) if any line
 * is wrong or the end line is missing (a cut write). The table's rows are
 * security/device_access.h's (the camera keeps the same rules). */
#include "security/device_access.h"
size_t mic_format(const struct devaccess_entry *entries, size_t count, char *out, size_t size);
int    mic_parse(const char *text, size_t length, struct devaccess_entry *out, size_t max,
                 size_t *count);
/* Is this a subject the table may hold ("app:", "bin:" or "path:", then
 * 1..AUDIO_MIC_SUBJECT_MAX - 1 - prefix bytes of printable text)? */
bool   mic_subject_valid(const char *subject);

/* Tests: forget everything in memory; `persist` false keeps the store
 * file out of it (nothing loaded or saved) until it is set back. */
void mic_test_reset(bool persist);
/* Tests: the store's writes since boot, and whether one is still due. */
uint64_t mic_test_writes(void);
bool     mic_test_save_pending(void);

#endif

/*
 * notify_rules.h - which programs may send notifications, and the record
 * of what each one sent: the rules the desktop (desktop/notify.c) and
 * Settings > Notifications both follow.
 *
 * WHO SENT IT. A notification from a program (WM_NOTIFY) is named by the
 * subject the kernel checked for its sender (STATS_SUBJECT: "app:NAME" an
 * installed app, "bin:NAME" a program of the system's own, "path:/..."
 * anything else). A program can't pass for an installed app by naming
 * its file so: the kernel decides from the image, by the manifest it
 * verified. A sender gone before it could be named is refused (no switch
 * can be asked about it); wm_notify waits for the desktop's word that it
 * was named (wm/protocol.h WM_NOTIFY). The desktop's own notifications (a drive plugged in, a
 * battery warning) come from no program and are never switched off here.
 *
 * THE SWITCHES: the "notifications" settings domain, section [apps], one
 * bool per subject, keyed by notify_key(subject) - "s" and 16 hex digits
 * of the subject's FNV-1a hash, because a settings key can't hold ':' or
 * '/'. Missing means allowed. Settings writes them (person-only); the
 * desktop reads them when a notification comes.
 *
 * BREAKING THROUGH (K1320): section [urgent], the same keys, true when
 * the person lets that app's URGENT live islands (WM_ISLAND_URGENT) pop
 * up during Do Not Disturb. Missing means no - the person's quiet wins.
 * Never for an agent's program (docs/AI.md 3.1: an agent doesn't decide
 * when to interrupt the person), never past "show pop-ups" off, and only
 * the urgent kind: an app's ordinary notifications stay quiet.
 *
 * THE RECORD: what each sender sent - how many shown, how many dropped
 * because the person switched it off, and when the last came - so the
 * page can list "every app that sends notifications" honestly, and an
 * agent or the person can see what was dropped (docs/AI.md 3.1: nothing
 * is dropped without a trace). The desktop alone writes it, to the
 * "notifyrecord" domain: [subject] KEY = "the subject", [shown] KEY = N,
 * [dropped] KEY = N, [last] KEY = unix time. At most NOTIFY_SENDERS_MAX
 * senders; the one heard from longest ago goes first. Written at most
 * every NOTIFY_RECORD_SAVE_MS (a program sending a thousand notifications
 * a second can't make the desktop write a thousand files).
 *
 * Everything here is pure: tested on the build machine
 * (tests/host/notify_rules_test.c).
 */
#ifndef NOTIFY_RULES_H
#define NOTIFY_RULES_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define NOTIFY_DOMAIN          "notifications"
#define NOTIFY_SECTION_APPS    "apps"
#define NOTIFY_SECTION_URGENT  "urgent"     /* K1320: may break through DND  */
#define NOTIFY_RECORD_DOMAIN   "notifyrecord"
#define NOTIFY_SUBJECT_MAX     48       /* with its '\0' (STATS_SUBJECT_MAX)  */
#define NOTIFY_KEY_SIZE        18       /* "s" + 16 hex + '\0'                */
#define NOTIFY_SENDERS_MAX     64
#define NOTIFY_RECORD_SAVE_MS  10000

/* Is `subject` a well-formed subject ("app:NAME", "bin:NAME" - NAME
 * without '/' - or "path:/..."), with no control characters, shorter than
 * NOTIFY_SUBJECT_MAX? */
bool notify_subject_ok(const char *subject);

/* The settings key of a subject. 0, or -EINVAL (out "" then). */
int notify_key(const char *subject, char out[NOTIFY_KEY_SIZE]);

/* Is `key` a key notify_key could have made? */
bool notify_key_ok(const char *key);

struct notify_sender {
    char     subject[NOTIFY_SUBJECT_MAX];
    char     key[NOTIFY_KEY_SIZE];
    uint64_t shown, dropped;
    int64_t  last;                      /* unix time; 0 not known             */
    uint64_t heard;                     /* order heard in (bigger: later)     */
};

struct notify_record {
    struct notify_sender senders[NOTIFY_SENDERS_MAX];
    uint32_t count;
    uint64_t clock;                     /* the next `heard`                   */
    bool     dirty;                     /* changed since it was last saved    */
};

/* Count one notification from `subject`: shown, or dropped. A sender not
 * yet in the record takes the place of the one heard from longest ago
 * when the record is full. 0; -EINVAL a bad subject (nothing counted). */
int notify_record_note(struct notify_record *r, const char *subject, bool shown, int64_t now);

/* The sender with this subject, or NULL. */
const struct notify_sender *notify_record_find(const struct notify_record *r,
                                               const char *subject);

/* Put one sender read from the file in (the desktop's load, Settings'
 * read): a bad subject or a key that isn't the subject's is skipped
 * (false). Counts are taken as they are; a sender already there is
 * replaced. */
bool notify_record_put(struct notify_record *r, const char *subject, const char *key,
                       uint64_t shown, uint64_t dropped, int64_t last);

/* Senders by the last one heard, newest first (stable on ties). */
void notify_record_sort(struct notify_record *r);

/* What a subject is called when no catalog name is known: "app:NAME" and
 * "bin:NAME" give NAME, "path:/a/b" gives "b". */
const char *notify_subject_short(const char *subject);

/* ---- On Kovalen (user/lib/notify_record.c: the settings files) ---- */
#ifndef NOTIFY_RULES_HOST
struct settings;
/* May `subject` send notifications? (The switches' file; NULL or a
 * missing key: yes.) */
bool notify_app_allowed(struct settings *switches, const char *subject);
/* May `subject`'s urgent islands break through Do Not Disturb (K1320)?
 * (NULL or a missing key: no.) */
bool notify_app_breaks_through(struct settings *switches, const char *subject);
/* The record as the file has it (entries checked: notify_record_put).
 * The record is emptied first. */
void notify_record_load(struct settings *file, struct notify_record *r);
/* Write the record into the file's settings (the caller saves): every
 * sender, and the entries of senders no longer in it removed. 0 or the
 * first error. */
int  notify_record_store(struct settings *file, const struct notify_record *r);
#endif

#endif

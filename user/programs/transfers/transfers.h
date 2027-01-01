/*
 * transfers.h - the Transfers window: every copy, move and delete the
 * person's transfer service (transferk) runs, and each file of the one
 * chosen, with a button per file (TR3; docs/TRANSFERS.md section 13; the
 * owner's design "B2", December 2026).
 *
 *   +--------------------+------------------------------------------------+
 *   | Transfers          | Copying 1,240 items           [Pause] [Cancel] |
 *   | > Running . 2      | From photos to /disk/usb0 . verify on          |
 *   |   Waiting for you 1| =======================--------------          |
 *   |   Queued . 1       | [Speed] [Time left] [Items]  [Size]            |
 *   |   History . 14     | 3 files have the same name there: [Keep both..]|
 *   |--------------------| Files           [All | Left to do | Set aside 2]|
 *   | photos      62%    | Name             Size  State          (buttons) |
 *   | music.zip   paused | IMG_2211.jpg   5.1 MB  Copying . 41%  Stop Skip |
 *   |                    | IMG_2212.jpg   4.0 MB  In the queue   Skip Last |
 *   |                    | Video.mp4      2.1 GB  Stopped by you Retry Skip|
 *   |                    | Old draft.txt    2 KB  Skipped by you Undo      |
 *   +--------------------+------------------------------------------------+
 *
 * THE SECTIONS. Running (the job working now), Waiting for you (done but
 * for files that need a decision), Queued (waiting for a disk another job
 * uses, or paused) and History (ended: finished, cancelled, failed). The
 * sidebar lists the chosen section's jobs under the sections; the main
 * part shows the chosen job.
 *
 * PER FILE (the owner: "skip or stop a file ... but leave the other one
 * continue"). Stop: the file being copied stops, its partial copy goes,
 * it waits as "Stopped by you" (Retry or Skip). Skip: never copied. Last:
 * to the end of the queue (until transferk restarts). Undo: takes back a
 * Skip. A file that waits for a decision has its decisions in its row,
 * and the same decision for every file with that reason in one go above
 * the list ("Keep both for all 12").
 *
 * THE PIECES
 *   model.c     the state, and talking to transferk through struct tw_io
 *               (the client library, or the self-test's fake service);
 *               no windows
 *   view.c      the window (kui): view and update
 *   selftest.c  `transfers --selftest`, with golden pictures
 *
 * UNDO AND CHECKSUMS (TR5; the owner's choices, 26 December 2026).
 * Cancel asks: Keep what is done, Remove what it made (cancel, then undo)
 * or Go on. An ended job that can be undone has Undo, which first says
 * what will happen (a copy's copies are deleted, the originals stay; a
 * file changed since is left) and waits for Undo or Keep. An ended undo
 * lists what it left as it was, and why. Save checksums writes the job's
 * checksums as a b2sum list through the system's Save dialog, which
 * opens in the job's destination with "<title>.b2sum" suggested.
 * Check a folder (in History's side bar: the approved Running look stays
 * as it was) asks for a b2sum list with the system's Open dialog and
 * checks the list's folder against it (TJ_CHECK, TR5 step 4); a check
 * that ended lists the files not as the list says, and why.
 *
 * AGENTS. Every control is named, and the state is honest in the meaning
 * tree (each job's state and numbers, each file's state in words). An
 * agent may look; every button that changes a job or a file is the
 * person's alone (KUI_PERSON_ONLY, and refused in update for anything but
 * the person) - and transferk refuses an agent such requests in any case
 * (protocol.h, TX_RULE_AGENT; an agent's own jobs wait for the person's
 * Allow, TR6).
 *
 * A PRESS NAMES ITS FILE, NOT ITS ROW (audit 17 M2). The rows are read
 * again every TW_TICK_MS while a job runs, and kui hands update every
 * queued message before the next view: a tick can move the list between
 * the press and its handling. So a file's button carries the file's item
 * number (and a "for all" button its reason), each is looked up again
 * when handled, and refused - "press again" - when the file is no longer
 * in sight or no longer offers that button. The job buttons act only on
 * the job the window last showed (viewed_job); Pause and Resume are two
 * messages, refused when the job is no longer in that state. The rows are
 * keyed by item, so the keyboard and an agent's ids follow the file.
 */
#ifndef TRANSFERS_H
#define TRANSFERS_H

#include "kovalen.h"
#include "kui/kui.h"
#include "transfer/protocol.h"

#define TW_ROWS_MAX       TX_FILES_PER_CALL /* file rows held: those in sight */
#define TW_TICK_MS        250               /* look again at most this often  */
#define TW_IDLE_MS        2000              /* nothing running: this often    */
#define TW_RECONNECT_MS   2000
#define TW_GROUP_PAGES    16                /* TX_ITEMS pages read for the groups */

#define TW_SECTIONS_MAX 4
/* The window's file filters: All, Left to do, Set aside (TX_FILTER_TOPS,
 * the job's own items, is for Files' Undo, not shown here). */
#define TW_FILTER_LAST  TX_FILTER_ASIDE

enum {
    MSG_PAUSE = 1,              /* pause the chosen job                         */
    MSG_CANCEL,
    MSG_FORGET,             /* remove an ended job from the history         */
    MSG_FILE_ACT,           /* .value: item << 4 | enum tx_file_action      */
    MSG_DECIDE,             /* .value: item << 4 | enum tj_decision         */
    MSG_DECIDE_ALL,         /* .value: reason << 4 | enum tj_decision       */
    MSG_ROWS,               /* the file list (a row chosen)                 */
    MSG_SERVICE,            /* transferk sent something (kui_watch)         */
    MSG_TICK,
    MSG_NOTICE_CLOSE,
    MSG_KEYS,
    MSG_CLOSE,
    MSG_ASK_CANCEL,         /* Cancel: ask how (TR5)                        */
    MSG_CANCEL_REMOVE,      /* cancel, then undo what it made               */
    MSG_ASK_UNDO,           /* Undo: say what happens first                 */
    MSG_UNDO,
    MSG_ASK_CLOSE,          /* Go on / Keep: nothing done                   */
    MSG_SAVE_SUMS,          /* Save checksums: the Save dialog              */
    MSG_CHOOSER,            /* its answers (KUI_WHAT_CHOSEN, _SAVED)        */
    MSG_CHECK,              /* Check a folder: the Open dialog for a list   */
    MSG_ALLOW,              /* an agent's job: the person's yes (TR6)       */
    MSG_DENY,               /* ... and no                                   */
    MSG_RESUME,             /* resume the chosen (paused) job (audit 17 L2) */
    /* A nav item or a segment sends 1, not its .value: each has a
     * message of its own. */
    MSG_SECTION_FIRST = 0x100,                       /* + enum tw_section */
    MSG_FILTER_FIRST = MSG_SECTION_FIRST + TW_SECTIONS_MAX,  /* + filter */
    MSG_JOB_FIRST = MSG_FILTER_FIRST + TW_FILTER_LAST + 1,   /* + index  */
    MSG_JOB_LAST = MSG_JOB_FIRST + TX_JOBS_MAX - 1,
};

/* An item number and 4 bits fit a button's int32 .value. */
#define TW_ITEM_VALUE_MAX ((uint32_t)INT32_MAX >> 4)
_Static_assert(TJ_ITEMS_MAX <= TW_ITEM_VALUE_MAX, "an item fits a button's value");
_Static_assert(TJ_DECIDE_MAX < 16 && TX_FILE_ACTION_MAX < 16 && TJ_REASON_MAX < (1 << 27),
               "a decision or action fits 4 bits");

enum tw_section { TW_RUNNING, TW_WAITING, TW_QUEUED, TW_HISTORY, TW_SECTIONS };
_Static_assert(TW_SECTIONS == TW_SECTIONS_MAX, "a message for each section");

/* transferk, or the self-test's fake: each as the client call it stands
 * for (client.h), 0 or a negative errno with *reply saying which rule. */
struct tw_io {
    int  (*connect)(void *user, int *watch_handle);   /* the handle to watch */
    void (*disconnect)(void *user);
    int  (*poll)(void *user);                           /* events taken: >= 0 */
    int  (*list)(void *user, struct tx_job_record **jobs, uint32_t *count,
                 struct tx_reply *reply);
    int  (*files)(void *user, uint64_t job, uint32_t from, uint8_t filter,
                  struct tx_files_head *head, struct tx_file_record **files, uint32_t *next,
                  struct tx_reply *reply);
    int  (*items)(void *user, uint64_t job, uint32_t from, struct tx_item_record **items,
                  uint32_t *count, uint32_t *next, struct tx_reply *reply);
    int  (*control)(void *user, uint16_t type, uint64_t job, struct tx_reply *reply);
    int  (*decide)(void *user, uint64_t job, uint32_t item, uint8_t decision,
                   struct tx_reply *reply);
    int  (*decide_all)(void *user, uint64_t job, uint8_t reason, uint8_t decision,
                       struct tx_reply *reply);
    int  (*file_act)(void *user, uint64_t job, uint32_t item, uint8_t action,
                     struct tx_reply *reply);
    int  (*sums)(void *user, uint64_t job, uint32_t from, struct tx_sum_record **sums,
                 uint32_t *count, uint32_t *next, struct tx_reply *reply);       /* TR5 */
    int  (*left)(void *user, uint64_t job, uint32_t from, struct tx_item_record **items,
                 uint32_t *count, uint32_t *next, struct tx_reply *reply);       /* TR5 */
    int  (*check)(void *user, const char *list, const char *folder, uint64_t *job,
                  struct tx_reply *reply);                                     /* TR5 */
    uint64_t (*now_ms)(void *user);
    void *user;
};

/* The files waiting for a decision, by reason. */
struct tw_group {
    uint8_t  reason;                        /* enum tj_reason                */
    uint8_t  allowed;                       /* bit d: decision d works for at
                                             * least one of them (K815: by its
                                             * kind and the kind at its
                                             * destination)                 */
    uint32_t count;
};

#define TW_LEFT_MAX 64                  /* an undo's left files shown       */

/* A question under the header, waiting for the person (TR5). */
enum tw_ask { TW_ASK_NONE, TW_ASK_CANCEL, TW_ASK_UNDO };

struct transfers {
    struct tw_io io;
    bool     connected;
    int      watch_handle;                  /* -1 none                       */
    uint64_t next_connect_ms, next_refresh_ms, last_refresh_ms;
    char     problem[160];                  /* not connected: why            */
    /* Every job (TX_LIST), and the chosen one. */
    struct tx_job_record jobs[TX_JOBS_MAX];
    uint32_t count;
    enum tw_section section;
    uint64_t chosen;                        /* job id; 0 none                */
    uint64_t viewed_job;                    /* the job the last view showed
                                             * (its buttons act on it only) */
    /* The chosen job's files in sight (TX_FILES from rows_first). */
    uint8_t  filter;                        /* enum tx_filter                */
    struct tx_files_head head;
    struct tx_file_record rows[TW_ROWS_MAX];
    uint32_t rows_first, rows_count;
    bool     rows_ended;                    /* "the job keeps only its summary" */
    uint32_t want_first, want_count;        /* the list's rows in sight (view) */
    struct tw_group groups[TJ_REASON_MAX + 1];
    uint32_t group_count;
    bool     groups_more;                   /* more than TW_GROUP_PAGES pages  */
    /* TR5: the question asked (about job ask_job), and what the chosen
     * ended undo left (read once per job: an ended job doesn't change). */
    enum tw_ask ask;
    uint64_t ask_job;
    struct tx_item_record left[TW_LEFT_MAX];
    uint32_t left_count;
    bool     left_more;
    uint64_t left_job;                      /* whose; 0 none read          */
    uint32_t save_request;                  /* the Save dialog's; 0 none   */
    uint64_t save_job;
    int      save_lines;                    /* written, until it is in place */
    char     save_path[TJ_PATH_MAX];
    uint32_t check_request;                 /* the Open dialog's; 0 none   */
    /* Notices: what a refusal said, word for word. */
    char     notice[200];
    bool     notice_error;
    kui_app *app;
    int      timer;
};

/* model.c */
void tw_init(struct transfers *t, const struct tw_io *io);
void tw_free(struct transfers *t);
/* Connect if not connected, take events, read the jobs and the chosen
 * job's files again when due (force: now). True if anything shown changed. */
bool tw_tick(struct transfers *t, bool force);
enum tw_section tw_section_of(const struct tx_job_record *job);
uint32_t tw_section_count(const struct transfers *t, enum tw_section s);
/* The section's `index`th job (in TX_LIST's order), or NULL. */
const struct tx_job_record *tw_section_job(const struct transfers *t, enum tw_section s,
                                           uint32_t index);
const struct tx_job_record *tw_chosen(const struct transfers *t);
void tw_choose_section(struct transfers *t, enum tw_section s);
void tw_choose_job(struct transfers *t, uint64_t id);
void tw_set_filter(struct transfers *t, uint8_t filter);
/* The buttons: each sends its request and reads again; a refusal becomes
 * the notice (its words and which rule). 0 or the request's error. */
/* Pause (resume false) or resume the chosen job; -ESTALE with a notice
 * when it is no longer in the state the button was for. */
int  tw_pause_resume(struct transfers *t, bool resume);
/* Whether a press on a job button (`action`, for the notice) may go to
 * the chosen job: it is the one the window last showed. If not, a
 * notice and false. */
bool tw_pressed_on_shown(struct transfers *t, const char *action);
int  tw_cancel(struct transfers *t);
/* An agent's job (TX_ASKING, TR6): the person's yes or no to the chosen
 * job. -EINVAL: the chosen job doesn't wait for one. */
int  tw_answer(struct transfers *t, bool allow);
/* TR5. tw_ask asks `what` about the chosen job (nothing sent); tw_cancel_
 * remove cancels it and undoes what it made; tw_undo undoes an ended job.
 * Each closes the question. */
void tw_ask(struct transfers *t, enum tw_ask what);
int  tw_cancel_remove(struct transfers *t);
int  tw_undo(struct transfers *t);
/* The question's words (what will happen), for the chosen job. */
void tw_ask_text(const struct transfers *t, char *out, size_t size);
/* Whether the chosen job offers Undo, and Save checksums. */
bool tw_can_undo(const struct tx_job_record *job);
bool tw_has_sums(const struct tx_job_record *job);
/* Job `job`'s checksums as a b2sum list, through `write` (0 or a negative
 * errno; called with up to 16 KiB at a time): how many lines, or a
 * negative errno (the refusal becomes the notice). */
int  tw_write_sums(struct transfers *t, uint64_t job,
                   int (*write)(void *ctx, const void *data, size_t size), void *ctx);
/* The name Save suggests: "<title>.b2sum", the title made a file name. */
void tw_sums_name(const struct tx_job_record *job, char *out, size_t size);
/* Check the folder list `path` is in against it (TJ_CHECK): 0 and the
 * notice says which job, or the refusal as the notice. */
int  tw_check(struct transfers *t, const char *path);
int  tw_forget(struct transfers *t);
/* A file's button, by the file's item number; a "for all" button by the
 * reason. -ESTALE (and a notice, nothing sent) when the file is no
 * longer in sight or no longer offers it (audit 17 M2). */
int  tw_file_act(struct transfers *t, uint32_t item, uint8_t action);
int  tw_decide(struct transfers *t, uint32_t item, uint8_t decision);
int  tw_decide_all(struct transfers *t, uint8_t reason, uint8_t decision);
/* The rows held, the one for `item`, or NULL. */
const struct tx_file_record *tw_row_of_item(const struct transfers *t, uint32_t item);
/* Whether file `f`'s row offers this button now: msg MSG_FILE_ACT with a
 * tx_file_action, or MSG_DECIDE with a decision (the view's rule). */
bool tw_row_offers(const struct tx_file_record *f, uint32_t msg, uint8_t what);
/* The row `row` of the list (index in the filtered list), if in sight. */
const struct tx_file_record *tw_row(const struct transfers *t, uint32_t row);
/* Words for people. */
void tw_size_text(uint64_t bytes, char *out, size_t size);          /* "4.2 MB" */
void tw_job_title(const struct tx_job_record *job, char *out, size_t size);
void tw_job_line(const struct tx_job_record *job, char *out, size_t size);
void tw_job_status(const struct tx_job_record *job, char *out, size_t size);
void tw_time_left(const struct tx_job_record *job, char *out, size_t size);
/* A file's state in words, and whether it is good (green) or needs the
 * person (warning). */
enum tw_tone { TW_TONE_PLAIN, TW_TONE_QUIET, TW_TONE_GOOD, TW_TONE_WARN };
enum tw_tone tw_file_state(const struct transfers *t, const struct tx_file_record *f,
                           char *out, size_t size);
/* Which decisions a waiting file's row offers (at most `max`, the most
 * useful first): how many. */
int  tw_row_decisions(const struct tx_file_record *f, uint8_t *out, int max);
const char *tw_decision_word(uint8_t decision);
/* The decisions in the order offered for a reason (TW_DECISIONS of them;
 * each still only if tp_decision_allowed says so). */
#define TW_DECISIONS 4
#define TW_ROW_DECISIONS 2              /* a row shows at most two           */
const uint8_t *tw_decision_order(uint8_t reason);
void tw_group_text(const struct tw_group *g, char *out, size_t size);
void tw_notice(struct transfers *t, bool error, const char *format, ...) PRINTF_FORMAT(3, 4);
/* transferk through the client library. */
extern const struct tw_io tw_real_io;

/* view.c */
void tw_view(kui_ui *ui, const void *state, void *user);
void tw_update(kui_app *app, void *state, const struct kui_msg *m, void *user);

/* selftest.c */
int  tw_selftest(void);

#endif

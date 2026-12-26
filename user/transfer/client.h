/*
 * client.h - talking to transferk, for programs (TR2; protocol.h is the
 * contract, docs/TRANSFERS.md section 11 the design).
 *
 *     struct tc_client c;
 *     tc_connect(&c);                     the desktop says where it is
 *     const char *src[] = { "/home/me/photos" };
 *     uint64_t job;
 *     tc_job_new(&c, TJ_COPY, TJ_ASK, 0, "/disk/backup", src, 1, &job, &r);
 *     ...  tc_wait(&c, ...)  for progress  ...
 *     tc_close(&c);
 *
 * SEVERAL CONNECTIONS. Each tc_client is a connection of its own
 * (tx_header.conn, numbered by this library), so one program may have
 * several - one per thread; a tc_client itself is for one thread at a
 * time.
 *
 * Every call waits for its answer (at most TC_ANSWER_MS) and returns 0 or
 * a negative errno; a refusal also fills *reply (its rule and words), so
 * a program can say which rule decided. Progress events that arrive
 * while waiting go to on_progress, if set.
 */
#ifndef TRANSFER_CLIENT_H
#define TRANSFER_CLIENT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "transfer/protocol.h"

#define TC_ANSWER_MS    5000

struct tc_client {
    int      service;                   /* SEND to transferk, -1           */
    int      port;                      /* ours: answers and progress      */
    uint32_t next_request;
    uint32_t conn;                      /* this connection's number        */
    void   (*on_progress)(void *arg, const struct tx_progress *p);
    void    *progress_arg;
};

/* Find transferk through the desktop (WM_TRANSFER_CONNECT) and say
 * hello. -EAGAIN while it is starting; -EPERM if it isn't ours. */
int  tc_connect(struct tc_client *c);
/* The same through a published test name (transferk --test-port). */
int  tc_connect_name(struct tc_client *c, const char *name);
void tc_close(struct tc_client *c);
/* Ask the desktop to open the Transfers window (or raise it). (TR4) */
int  tc_show_window(void);

/* A job: `dest` ("" or NULL for TJ_DELETE) and `count` sources. */
int  tc_job_new(struct tc_client *c, uint8_t op, uint8_t conflict, uint32_t flags,
                const char *dest, const char *const *sources, uint32_t count,
                uint64_t *job, struct tx_reply *reply);
/* The same, with `names`: each source's name at the destination ("" its
 * own; required with TJ_RESTORE; for a copy or move optional (NULL), an
 * Undo putting things back under their old names). Move to
 * Trash: TJ_MOVE, TJ_KEEP_BOTH, TJ_TRASH, `dest` NULL (the person's
 * Trash). Empty Trash: TJ_DELETE with TJ_TRASH (struct tx_paths). (TR4) */
int  tc_job_new_named(struct tc_client *c, uint8_t op, uint8_t conflict, uint32_t flags,
                      const char *dest, const char *const *sources,
                      const char *const *names, uint32_t count, uint64_t *job,
                      struct tx_reply *reply);
/* Every job; *records malloc'd (free it), *count of them. */
int  tc_list(struct tc_client *c, struct tx_job_record **records, uint32_t *count,
             struct tx_reply *reply);
/* Up to TX_ITEMS_PER_CALL waiting files from index `from`; *next is where
 * the next call starts (0: no more). */
int  tc_items(struct tc_client *c, uint64_t job, uint32_t from, struct tx_item_record **items,
              uint32_t *count, uint32_t *next, struct tx_reply *reply);
int  tc_decide(struct tc_client *c, uint64_t job, uint32_t item, uint8_t decision,
               struct tx_reply *reply);
/* Up to TX_FILES_PER_CALL of the job's items that pass `filter` (enum
 * tx_filter), from the `from`th of them; *head says how many pass each
 * filter; *files malloc'd (free it); *next is where the next call starts
 * (0: no more). (TR3) */
int  tc_files(struct tc_client *c, uint64_t job, uint32_t from, uint8_t filter,
              struct tx_files_head *head, struct tx_file_record **files, uint32_t *next,
              struct tx_reply *reply);
/* A per-file button (enum tx_file_action) for item `item`. (TR3) */
int  tc_file_act(struct tc_client *c, uint64_t job, uint32_t item, uint8_t action,
                 struct tx_reply *reply);
int  tc_decide_all(struct tc_client *c, uint64_t job, uint8_t reason, uint8_t decision,
                   struct tx_reply *reply);
/* An ended job's checksums (TR5): up to TX_SUMS_PER_CALL from item
 * `from` on (start at 0); *next is where the next call starts (0: no
 * more). Free *sums. */
int  tc_sums(struct tc_client *c, uint64_t job, uint32_t from, struct tx_sum_record **sums,
             uint32_t *count, uint32_t *next, struct tx_reply *reply);
/* What an ended undo left as it was (TR5): up to TX_ITEMS_PER_CALL from
 * item `from` on, each with where it is; *next as tc_sums. Free *items. */
int  tc_left(struct tc_client *c, uint64_t job, uint32_t from, struct tx_item_record **items,
             uint32_t *count, uint32_t *next, struct tx_reply *reply);
/* TX_PAUSE, TX_RESUME, TX_CANCEL, TX_FORGET, TX_UNDO (reply->job the
 * first undo job, reply->count how many) or TX_CANCEL_REMOVE (TR5). */
int  tc_control(struct tc_client *c, uint16_t type, uint64_t job, struct tx_reply *reply);
int  tc_watch(struct tc_client *c, bool on, struct tx_reply *reply);
/* Wait up to `ms` for progress events (to on_progress): 0 when one came,
 * -ETIMEDOUT when none, -EINTR when a signal came (look at its flag, e.g.
 * Ctrl+C, and wait again). The other calls wait through a signal: their
 * answer would be lost otherwise. */
int  tc_wait(struct tc_client *c, uint64_t ms);
/* Take what has come, without waiting (progress to on_progress): how
 * many messages, or a negative errno (the port is gone). (TR3: a window
 * watches the port and calls this when it is readable.) */
int  tc_poll(struct tc_client *c);

#endif

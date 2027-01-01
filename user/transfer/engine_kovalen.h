/*
 * engine_kovalen.h - the transfer engine's disk side on Kovalen
 * (engine_kovalen.c): the confined file calls, FILE_FROM_MEDIA, threads,
 * and the job's journal file.
 *
 *     struct te_kovalen k;
 *     te_kovalen_init(&k, "/home/me/.config/transfers/77.ktj", trash);
 *     te_open(&engine, &job, &k.fs);  ...  te_run(&engine);
 *     te_close(&engine);
 *     te_kovalen_free(&k);
 *
 * transferk also calls te_kovalen_seal (K814), so its journals open only
 * with its own key, for its own folder.
 *
 * `trash` is the person's Trash (fileops trash_folder) for Replace, or
 * NULL: then a replaced file is replaced in one step (SYS_FILE_REPLACE
 * with EXPECT) and is gone.
 */
#ifndef KOVALEN_TRANSFER_ENGINE_KOVALEN_H
#define KOVALEN_TRANSFER_ENGINE_KOVALEN_H

#include "transfer/engine.h"
#include "transfer/seal.h"

/* A journal file bigger than this is refused (-EFBIG): a hostile one. */
#define TE_JOURNAL_FILE_MAX (256u * 1024 * 1024)

/* What transferk knows of a job's journal file as its last write left it
 * (the review of K814): the file's last seal line. A sealed append goes
 * on only from a file whose last good seal is this one - a journal put
 * back to an older sealed copy, or a file at a new job's number, between
 * transferk reading or writing it and its next append, is refused. One
 * per job, kept by transferk; the te_kovalen writing the job updates it. */
struct te_seal_mark {
    bool known;                         /* the file is ours, `line` its last seal */
    char line[TS_SEAL_LINE_SIZE];
    /* K1457: a write that reported an error may still have reached the
     * disk whole (a USB or ext4 error after the bytes): its seal line is
     * kept here, and a file that ends with it is ours too - taken as the
     * mark at the next append, instead of refused (-EPROTO) for good. */
    bool pending;
    char pending_line[TS_SEAL_LINE_SIZE];
};

/* Where the program key comes from now (transferk: PROCESS_PROGRAM_KEY).
 * The key can change while transferk runs - a security store attached
 * that keeps a master of its own (the encrypted homes opened under a
 * session) - and a journal must be sealed with the key the next start
 * will have: asked again at most once a second, and on a change the
 * journal is sealed afresh with the new key. */
typedef int (*te_key_source)(uint8_t out[TS_SEAL_KEY_SIZE]);
#define TE_KEY_CHECK_MS 1000u

struct te_kovalen_base {
    int   handle;
    char *path;                         /* what it was opened by            */
};

struct te_kovalen {
    struct te_fs fs;                    /* give &fs to te_open              */
    mutex_t lock;                       /* the reader thread's ring         */
    cond_t  cond;
    int     journal;                    /* appended to; -1 until first write */
    char    journal_path[FILE_PATH_MAX];
    char    trash[FILE_PATH_MAX];       /* "" without one                   */
    struct te_kovalen_base *base;
    uint32_t bases, base_capacity;
    /* K814: the journal sealed (transfer/seal.h) with the program's key. */
    bool    sealing, seal_ready;        /* seal_ready: `seal` is the file's */
    uint8_t seal_key[TS_SEAL_KEY_SIZE];
    uint64_t seal_id;
    char    seal_scope[TS_SCOPE_MAX];
    struct ts_seal seal;
    struct te_seal_mark *mark;          /* transferk's, for this job       */
    te_key_source key_now;              /* NULL: the key never changes     */
    uint64_t key_checked_ms;            /* 0: ask at the next write        */
};

int  te_kovalen_init(struct te_kovalen *k, const char *journal_path, const char *trash);
void te_kovalen_free(struct te_kovalen *k);
/* K814: seal the journal of job `id` of folder `scope` (seal.h) with
 * `key` (transferk's program key, PROCESS_PROGRAM_KEY): every append ends
 * with its seal, a replace is sealed afresh, and nothing is appended to a
 * file that isn't the one `mark` describes (-EPROTO; a file where `mark`
 * knows none: -EEXIST). `key_now` (or NULL) is asked for the key again
 * (TE_KEY_CHECK_MS). `mark` stays transferk's and outlives `k`. Before
 * the first write. Without it the journal is plain (the engine's own
 * tests). */
int  te_kovalen_seal(struct te_kovalen *k, const uint8_t key[TS_SEAL_KEY_SIZE], const char *scope,
                     uint64_t id, struct te_seal_mark *mark, te_key_source key_now);
/* A sealed journal's records (transfer/seal.h ts_seal_open: what follows
 * its last good seal dropped): 0 and *records (malloc'd) and, if `mark`
 * isn't NULL, its last good seal in *mark; -EPROTO (not sealed with
 * `key` for job `id` of `scope`), -EFBIG, or the file's error. */
int  te_kovalen_read_sealed(const char *path, const uint8_t key[TS_SEAL_KEY_SIZE],
                            const char *scope, uint64_t id, char **records, size_t *size,
                            struct te_seal_mark *mark);

#endif

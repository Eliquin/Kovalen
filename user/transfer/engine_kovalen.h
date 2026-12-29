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
 * with its own key.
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
    struct ts_seal seal;
};

int  te_kovalen_init(struct te_kovalen *k, const char *journal_path, const char *trash);
void te_kovalen_free(struct te_kovalen *k);
/* K814: seal the journal of job `id` with `key` (transferk's program key,
 * PROCESS_PROGRAM_KEY): every append ends with its seal, a replace is
 * sealed afresh, and nothing is appended to a file that doesn't open with
 * the key (-EPROTO). Before the first write. Without it the journal is
 * plain (the engine's own tests). */
int  te_kovalen_seal(struct te_kovalen *k, const uint8_t key[TS_SEAL_KEY_SIZE], uint64_t id);
/* A sealed journal's records (transfer/seal.h ts_seal_open: what follows
 * its last seal dropped): 0 and *records (malloc'd), -EPROTO (not sealed
 * with `key` for job `id`), -EFBIG, or the file's error. */
int  te_kovalen_read_sealed(const char *path, const uint8_t key[TS_SEAL_KEY_SIZE], uint64_t id,
                            char **records, size_t *size);

#endif

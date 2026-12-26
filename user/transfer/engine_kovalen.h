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
 * `trash` is the person's Trash (fileops trash_folder) for Replace, or
 * NULL: then a replaced file is replaced in one step (SYS_FILE_REPLACE
 * with EXPECT) and is gone.
 */
#ifndef KOVALEN_TRANSFER_ENGINE_KOVALEN_H
#define KOVALEN_TRANSFER_ENGINE_KOVALEN_H

#include "transfer/engine.h"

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
};

int  te_kovalen_init(struct te_kovalen *k, const char *journal_path, const char *trash);
void te_kovalen_free(struct te_kovalen *k);

#endif

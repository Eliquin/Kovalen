/*
 * loader.c - reading a folder off the window's thread.
 *
 * Listing a folder on a slow disk (a USB stick, a folder of thousands of
 * entries, a FAT volume) can take seconds. Done in update it would freeze
 * the window: no painting, no Esc. So the read is the work of a kui task
 * (TK7; kui_task_start runs folder_read_work on a worker thread and sends
 * its end back to update as a message), and the window goes on: it says
 * how many entries were read so far (`progress`, read now and then by a
 * timer) and Esc stops the read (`cancel`, which fileops' listing_load_ex
 * looks at between entries).
 *
 * The struct folder_read is the program's (main.c): the worker touches
 * only it, never the window's state, and only until it returns - then the
 * task's message says the result is ready to be taken (the listing is
 * moved over, not copied).
 *
 * A RELOAD of a folder that is gone (deleted, its disk removed) climbs:
 * with `climb` set, the worker tries the folder's parents in turn until
 * one can be listed (the root always can), so the window shows the
 * nearest folder that still exists, and says why. A read stopped by Esc
 * stops the climb too.
 *
 * The folder's modification time is taken before its entries are read
 * (note_time): the window's watch compares with it, so a change made
 * while a long read ran is noticed.
 */
#include "files.h"

void folder_read_cancel(struct folder_read *read)
{
    __atomic_store_n(&read->cancel, 1, __ATOMIC_RELEASE);
}

/* The folder's time before its first entry is read (audit 18 F4): a
 * file made or deleted while the read runs changes it after this, so
 * the window's watch sees the change - taken after the read, it already
 * held it and the change was missed for good. */
static void note_time(struct folder_read *read)
{
    struct file_info info;
    read->time_valid = file_stat(read->shown, &info) == 0 && info.type == FILE_TYPE_DIR;
    read->modified = read->time_valid ? info.modified : 0;
    read->read_at = 0;
    unix_time(&read->read_at);
}

int64_t folder_read_work(void *data, const kui_task *task)
{
    struct folder_read *read = data;
    uint64_t start = uptime_ms();
    if (task != NULL && kui_task_cancelled(task))
        folder_read_cancel(read);
    strlcpy(read->shown, read->path, sizeof read->shown);
    read->first_error = 0;
    note_time(read);
    int err = listing_load_ex(&read->listing, read->shown, &read->cancel, &read->progress);
    if (err < 0 && err != -ECANCELED && err != -ENOMEM && read->climb) {
        read->first_error = err;
        while (err < 0 && err != -ECANCELED && !path_is_root(read->shown)) {
            if (task != NULL && kui_task_cancelled(task))
                folder_read_cancel(read);
            path_parent(read->shown, read->shown);
            __atomic_store_n(&read->progress, 0, __ATOMIC_RELAXED);
            note_time(read);
            err = listing_load_ex(&read->listing, read->shown, &read->cancel,
                                  &read->progress);
        }
    }
    if (err < 0)
        memset(&read->listing, 0, sizeof read->listing);
    read->result = err;
    read->took_ms = uptime_ms() - start;
    return err;
}

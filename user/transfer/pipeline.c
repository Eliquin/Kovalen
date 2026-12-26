/*
 * pipeline.c - a file's data from one handle to another, for the
 * transfer engine (engine.h, te_copy_data; docs/TRANSFERS.md section 4,
 * "Fast").
 *
 * With threads (the backend's thread_start): a reader thread fills
 * TE_PIPE_SLOTS buffers of TE_PIPE_CHUNK bytes in turn and hashes each,
 * while the caller's thread writes the ones it has already filled. So
 * reading the next piece overlaps writing the last, and hashing costs no
 * extra pass. One lock and one condition (the backend's) guard the ring;
 * at 1 MiB a slot, the lock is taken a few times per megabyte.
 *
 * Without threads, the same loop on one thread, one buffer at a time.
 *
 * Either way the file must be exactly `size` bytes while it is read: a
 * short read before the end, or a byte past it, is -EAGAIN - the file
 * changed while it was copied, and the engine tries it again later
 * (section 10, I7). A pause or cancel asked for stops it at the next
 * slot with -EINTR.
 */
#ifdef TRANSFER_HOST
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#else
#include "kovalen.h"
#endif
#include "lib/blake2b.h"
#include "transfer/engine.h"

static bool stop_asked(const struct te_engine *e)
{
    return __atomic_load_n(&e->pause_request, __ATOMIC_ACQUIRE) != 0 ||
           __atomic_load_n(&e->cancel_request, __ATOMIC_ACQUIRE) != 0;
}

/* Read exactly `want` bytes at `offset` (a read may return less than
 * asked without being at the end). The count read: less than `want` only
 * at the end of the file. */
static long read_full(const struct te_fs *fs, int in, uint64_t offset, uint8_t *buffer,
                      size_t want)
{
    size_t got = 0;
    while (got < want) {
        long n = fs->read(fs->ctx, in, offset + got, buffer + got, want - got);
        if (n < 0)
            return n;
        if (n == 0)
            break;
        got += (size_t)n;
    }
    return (long)got;
}

static int write_full(const struct te_fs *fs, int out, uint64_t offset, const uint8_t *data,
                      size_t size)
{
    size_t put = 0;
    while (put < size) {
        long n = fs->write(fs->ctx, out, offset + put, data + put, size - put);
        if (n < 0)
            return (int)n;
        if (n == 0)
            return -EIO;                /* a write that takes nothing never ends */
        put += (size_t)n;
    }
    return 0;
}

/* After `size` bytes: is there one more? (The file grew.) */
static int check_end(const struct te_fs *fs, int in, uint64_t size)
{
    uint8_t one;
    long n = fs->read(fs->ctx, in, size, &one, 1);
    return n < 0 ? (int)n : n > 0 ? -EAGAIN : 0;
}

static void progress(struct te_engine *e, size_t bytes)
{
    e->progress.bytes_done += bytes;
    if (e->on_progress != NULL)
        e->on_progress(e->progress_arg, &e->progress);
}

static int copy_one_thread(struct te_engine *e, int in, int out, uint64_t size,
                           struct blake2b *hash, bool *at_dest)
{
    const struct te_fs *fs = e->fs;
    uint8_t *buffer = e->buffers;
    for (uint64_t at = 0; at < size;) {
        if (stop_asked(e))
            return -EINTR;
        size_t want = size - at < TE_PIPE_CHUNK ? (size_t)(size - at) : TE_PIPE_CHUNK;
        long n = read_full(fs, in, at, buffer, want);
        if (n < 0)
            return (int)n;
        if ((size_t)n < want)
            return -EAGAIN;             /* it shrank while it was read */
        if (hash != NULL)
            blake2b_update(hash, buffer, want);
        int err = write_full(fs, out, at, buffer, want);
        if (err < 0) {
            *at_dest = true;
            return err;
        }
        at += want;
        progress(e, want);
    }
    return check_end(fs, in, size);
}

/* ------------------------------------------------------ with a reader -- */

struct ring {
    struct te_engine *e;
    int in;
    uint64_t size;
    struct blake2b *hash;
    /* Guarded by the backend's lock. */
    size_t length[TE_PIPE_SLOTS];       /* bytes in a filled slot          */
    uint64_t filled, emptied;           /* slots filled / written so far   */
    int read_error;                     /* the reader's error, or 0        */
    bool reader_done;                   /* the reader has stopped          */
    bool stop;                          /* the writer asks the reader to stop */
};

static int reader(void *arg)
{
    struct ring *r = arg;
    const struct te_fs *fs = r->e->fs;
    int err = 0;
    for (uint64_t at = 0, slot = 0; at < r->size; slot++) {
        fs->lock(fs->ctx);
        while (!r->stop && slot - r->emptied >= TE_PIPE_SLOTS)
            fs->wait(fs->ctx);
        bool stop = r->stop;
        fs->unlock(fs->ctx);
        if (stop)
            break;
        uint8_t *buffer = r->e->buffers + (slot % TE_PIPE_SLOTS) * (size_t)TE_PIPE_CHUNK;
        size_t want = r->size - at < TE_PIPE_CHUNK ? (size_t)(r->size - at) : TE_PIPE_CHUNK;
        long n = read_full(fs, r->in, at, buffer, want);
        if (n >= 0 && (size_t)n < want)
            n = -EAGAIN;
        if (n < 0) {
            err = (int)n;
            break;
        }
        if (r->hash != NULL)
            blake2b_update(r->hash, buffer, want);
        at += want;
        fs->lock(fs->ctx);
        r->length[slot % TE_PIPE_SLOTS] = want;
        r->filled = slot + 1;
        fs->wake_all(fs->ctx);
        fs->unlock(fs->ctx);
    }
    if (err == 0) {
        fs->lock(fs->ctx);
        bool stopped = r->stop;
        fs->unlock(fs->ctx);
        if (!stopped)
            err = check_end(fs, r->in, r->size);
    }
    fs->lock(fs->ctx);
    r->read_error = err;
    r->reader_done = true;
    fs->wake_all(fs->ctx);
    fs->unlock(fs->ctx);
    return 0;
}

static int copy_with_reader(struct te_engine *e, int in, int out, uint64_t size,
                            struct blake2b *hash, bool *at_dest)
{
    const struct te_fs *fs = e->fs;
    struct ring r = { .e = e, .in = in, .size = size, .hash = hash };
    void *thread = NULL;
    int err = fs->thread_start(fs->ctx, reader, &r, &thread);
    if (err < 0)
        return copy_one_thread(e, in, out, size, hash, at_dest);
    uint64_t at = 0;
    for (;;) {
        fs->lock(fs->ctx);
        while (r.filled == r.emptied && !r.reader_done)
            fs->wait(fs->ctx);
        bool have = r.filled > r.emptied;
        size_t length = have ? r.length[r.emptied % TE_PIPE_SLOTS] : 0;
        uint64_t slot = r.emptied;
        fs->unlock(fs->ctx);
        if (!have)
            break;                      /* the reader is done, all written */
        if (stop_asked(e)) {
            err = -EINTR;
            break;
        }
        err = write_full(fs, out, at, e->buffers + (slot % TE_PIPE_SLOTS) * (size_t)TE_PIPE_CHUNK,
                         length);
        if (err < 0) {
            *at_dest = true;
            break;
        }
        at += length;
        progress(e, length);
        fs->lock(fs->ctx);
        r.emptied = slot + 1;
        fs->wake_all(fs->ctx);
        fs->unlock(fs->ctx);
    }
    fs->lock(fs->ctx);
    r.stop = true;
    fs->wake_all(fs->ctx);
    fs->unlock(fs->ctx);
    fs->thread_join(fs->ctx, thread);
    if (err == 0 && r.read_error != 0)
        err = r.read_error;
    if (err == 0 && at != size)
        err = -EAGAIN;
    return err;
}

int te_copy_data(struct te_engine *e, int in, int out, uint64_t size, struct blake2b *hash,
                 bool *at_dest)
{
    *at_dest = false;
    /* A small file isn't worth a thread: one slot or less, one thread. */
    if (e->fs->thread_start == NULL || size <= TE_PIPE_CHUNK)
        return copy_one_thread(e, in, out, size, hash, at_dest);
    return copy_with_reader(e, in, out, size, hash, at_dest);
}

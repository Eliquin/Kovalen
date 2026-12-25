/*
 * clipboard.c - the system clipboard. See clipboard.h for the design.
 *
 * THE DATA
 * Each format of the clip is a `struct blob`: a reference count, a size
 * and the bytes, in one allocation, never changed after it is made. The
 * clipboard holds one reference to each blob of the current clip; a
 * reader takes another for the time it copies. So:
 *
 *   set:  make + check the new blobs (no lock) -> swap them in (lock)
 *         -> drop the old ones (no lock)
 *   get:  take a reference (lock) -> copy out (no lock) -> drop it
 *
 * The lock only ever covers a few pointer moves: nothing slow, nothing
 * that can fault, nothing that allocates. A program pasting into a
 * buffer that page-faults delays nobody.
 *
 * THE MEMORY
 * A clip may be 128 MB (CLIPBOARD_TOTAL_LIMIT), of kernel memory that
 * can't be paged out. Every blob alive is counted in `held` - the clip,
 * old blobs a reader still copies from, new ones a Copy is making - and
 * all of them together may hold a quarter of RAM (held_cap): so programs
 * copying at the same moment, or copying in a loop, can't take the
 * kernel's memory, and on a small machine a big clip is refused with
 * -ENOMEM before anything is allocated. Room is taken BEFORE kmalloc and
 * given back when the blob is freed. (On the Legion's 16 GB the cap is
 * 4 GB: never the limit. On a 256 MB test machine it is 64 MB.)
 */
#include "proc/clipboard.h"
#include "abi/file.h"
#include "sync/mutex.h"
#include "mm/kheap.h"
#include "proc/uaccess.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/panic.h"
#include "proc/accounts.h"
#include "mm/pmm.h"
#include "mm/memory.h"

struct blob {
    uint32_t references;            /* atomic */
    size_t   size;
    char     bytes[];
};

static struct mutex clip_lock = MUTEX_INIT(clip_lock, "clipboard");
static struct blob *clip[CLIPBOARD_FORMATS + 1];   /* by format; [0] unused */
static uint64_t     clip_sequence;
static uint32_t     clip_flags;
static int64_t      clip_pid;
static uint32_t     clip_uid;

static uint64_t held;               /* atomic: bytes of every live blob   */
static uint64_t held_cap_test;      /* atomic: the cap for a test; 0: RAM */

/* The most bytes all blobs together may hold: a quarter of RAM. */
static uint64_t held_cap(void)
{
    uint64_t test = __atomic_load_n(&held_cap_test, __ATOMIC_RELAXED);
    if (test != 0)
        return test;
    struct pmm_stats stats;
    pmm_get_stats(&stats);
    return stats.total_pages * PAGE_SIZE / 4;
}

/* Take room for `bytes` of a new blob; false: no room (-ENOMEM). */
static bool held_take(uint64_t bytes)
{
    uint64_t cap = held_cap();
    uint64_t now = __atomic_load_n(&held, __ATOMIC_RELAXED);
    do {
        if (bytes > cap || now > cap - bytes)
            return false;
    } while (!__atomic_compare_exchange_n(&held, &now, now + bytes, true,
                                          __ATOMIC_ACQ_REL, __ATOMIC_RELAXED));
    return true;
}

static void held_give(uint64_t bytes)
{
    uint64_t before = __atomic_fetch_sub(&held, bytes, __ATOMIC_ACQ_REL);
    KASSERT(before >= bytes);
}

static void blob_put(struct blob *b)
{
    if (b != NULL && __atomic_sub_fetch(&b->references, 1, __ATOMIC_ACQ_REL) == 0) {
        held_give(b->size);
        kfree(b);
    }
}

uint64_t clipboard_held(void)
{
    return __atomic_load_n(&held, __ATOMIC_ACQUIRE);
}

void clipboard_test_held_cap(uint64_t cap)
{
    __atomic_store_n(&held_cap_test, cap, __ATOMIC_RELEASE);
}

bool clipboard_may_use(uint32_t uid)
{
    return uid == account_session_uid();
}

/* ---------------------------------------------------------- checking -- */

/* Text: anything but NUL bytes - so a program may always treat it as a C
 * string. (Malformed UTF-8 is kept as it is: the clipboard passes text
 * on, it doesn't judge it; Notepad shows such bytes as it would from a
 * file.) */
static bool text_ok(const char *bytes, size_t size)
{
    return memchr(bytes, '\0', size) == NULL;
}

/* Files: one or more lines, each an absolute path of at most
 * FILE_PATH_MAX - 1 bytes; no empty lines, no NUL, no trailing '\n'. */
static bool files_ok(const char *bytes, size_t size)
{
    if (size == 0 || memchr(bytes, '\0', size) != NULL)
        return false;
    size_t start = 0;
    while (start < size) {
        const char *end = memchr(bytes + start, '\n', size - start);
        size_t length = end ? (size_t)(end - (bytes + start)) : size - start;
        if (length == 0 || bytes[start] != '/' || length >= FILE_PATH_MAX)
            return false;
        start += length + 1;
        if (end != NULL && start == size)
            return false;                   /* ends with '\n': an empty line */
    }
    return true;
}

/* An image: a BMP file - at least its 14-byte file header and the size
 * of the header after it, starting with "BM". Everything else is for
 * the program that decodes it to check (gfx/bmp.h treats it as hostile);
 * this only keeps obvious non-images out of the format. */
static bool image_ok(const char *bytes, size_t size)
{
    return size >= 18 && bytes[0] == 'B' && bytes[1] == 'M';
}

static bool format_ok(uint32_t format, const char *bytes, size_t size)
{
    switch (format) {
    case CLIPBOARD_TEXT:  return text_ok(bytes, size);
    case CLIPBOARD_FILES: return files_ok(bytes, size);
    default:              return image_ok(bytes, size);
    }
}

/* ---------------------------------------------------------------- set -- */

int64_t clipboard_set(const struct clipboard_part *parts, size_t count, uint32_t flags,
                      int64_t pid, uint32_t uid, bool from_user)
{
    if ((flags & ~CLIPBOARD_FLAGS) != 0 || count > CLIPBOARD_FORMATS)
        return -EINVAL;
    if (count == 0 && flags != 0)
        return -EINVAL;                     /* flags of nothing */

    /* The formats and sizes first: a clip over the limits is refused
     * before anything is allocated or read. */
    bool seen[CLIPBOARD_FORMATS + 1] = { false };
    size_t total = 0;
    for (size_t i = 0; i < count; i++) {
        uint32_t f = parts[i].format;
        size_t size = parts[i].size;
        if (f == 0 || f > CLIPBOARD_FORMATS || seen[f])
            return -EINVAL;
        seen[f] = true;
        if (size > 0 && parts[i].data == NULL)
            return -EINVAL;
        if (size > CLIPBOARD_ITEM_LIMIT || size > CLIPBOARD_TOTAL_LIMIT - total)
            return -EFBIG;
        total += size;
    }

    /* Make the new blobs, with no lock held. */
    struct blob *fresh[CLIPBOARD_FORMATS + 1] = { NULL };
    int err = 0;
    for (size_t i = 0; i < count && err == 0; i++) {
        uint32_t f = parts[i].format;
        size_t size = parts[i].size;
        if (!held_take(size))
            err = -ENOMEM;                  /* not with this much RAM (THE MEMORY) */
        if (err < 0)
            break;
        struct blob *b = kmalloc(sizeof *b + size + 1);
        if (b == NULL) {
            held_give(size);
            err = -ENOMEM;
            break;
        }
        b->references = 1;
        b->size = size;
        b->bytes[size] = '\0';              /* handy for the shell; not part of it */
        fresh[f] = b;
        /* Straight from the program into the blob: no second copy. */
        if (from_user) {
            if (copy_from_user(b->bytes, parts[i].data, size) < 0) {
                err = -EFAULT;
                break;
            }
        } else {
            memcpy(b->bytes, parts[i].data, size);
        }
        if (!format_ok(f, b->bytes, size))
            err = -EINVAL;
    }
    if (err < 0) {
        for (size_t f = 1; f <= CLIPBOARD_FORMATS; f++)
            blob_put(fresh[f]);
        return err;
    }

    /* Swap them in. */
    struct blob *old[CLIPBOARD_FORMATS + 1];
    mutex_lock(&clip_lock);
    for (size_t f = 1; f <= CLIPBOARD_FORMATS; f++) {
        old[f] = clip[f];
        clip[f] = fresh[f];
    }
    int64_t sequence = (int64_t)++clip_sequence;
    clip_flags = flags;
    clip_pid = count > 0 ? pid : 0;
    clip_uid = count > 0 ? uid : 0;
    mutex_unlock(&clip_lock);

    for (size_t f = 1; f <= CLIPBOARD_FORMATS; f++)
        blob_put(old[f]);
    return sequence;
}

int clipboard_clear(uint64_t expected)
{
    struct blob *old[CLIPBOARD_FORMATS + 1] = { NULL };
    int result = 0;
    mutex_lock(&clip_lock);
    if (expected != 0 && expected != clip_sequence) {
        result = -EAGAIN;
    } else {
        for (size_t f = 1; f <= CLIPBOARD_FORMATS; f++) {
            old[f] = clip[f];
            clip[f] = NULL;
        }
        clip_sequence++;
        clip_flags = 0;
        clip_pid = 0;
        clip_uid = 0;
    }
    mutex_unlock(&clip_lock);
    for (size_t f = 1; f <= CLIPBOARD_FORMATS; f++)
        blob_put(old[f]);
    return result;
}

/* ---------------------------------------------------------------- get -- */

int64_t clipboard_get(uint32_t format, void *buffer, size_t capacity, uint64_t *sequence_out,
                      bool to_user)
{
    if (format == 0 || format > CLIPBOARD_FORMATS)
        return -EINVAL;
    mutex_lock(&clip_lock);
    struct blob *b = clip[format];
    if (b != NULL)
        __atomic_add_fetch(&b->references, 1, __ATOMIC_RELAXED);
    uint64_t sequence = clip_sequence;
    mutex_unlock(&clip_lock);

    if (sequence_out != NULL)
        *sequence_out = sequence;
    if (b == NULL)
        return -ENOENT;
    size_t n = b->size < capacity ? b->size : capacity;
    int64_t result = (int64_t)b->size;
    if (n > 0) {
        if (to_user) {
            if (copy_to_user(buffer, b->bytes, n) < 0)
                result = -EFAULT;
        } else {
            memcpy(buffer, b->bytes, n);
        }
    }
    blob_put(b);
    return result;
}

void clipboard_info(struct clipboard_info *out)
{
    memset(out, 0, sizeof *out);
    mutex_lock(&clip_lock);
    out->sequence = clip_sequence;
    out->flags = clip_flags;
    out->owner_pid = clip_pid;
    out->owner_uid = clip_uid;
    for (uint32_t f = 1; f <= CLIPBOARD_FORMATS; f++) {
        if (clip[f] != NULL) {
            out->formats |= 1u << f;
            out->size[f] = clip[f]->size;
        }
    }
    mutex_unlock(&clip_lock);
}

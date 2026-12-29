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
 *
 * THE HISTORY (abi/clipboard.h)
 * The history keeps old clips by keeping a reference to their blobs: an
 * item costs nothing while it is also the clip, and its bytes are the very
 * ones that were copied (no second copy, never changed). It is a small
 * array, newest first, under the same lock: an insert, a pin or a
 * restore is a few pointer moves. Its bytes count in `held` like any
 * blob's, so the quarter of RAM still bounds everything, and the history
 * itself stays under CLIPBOARD_HISTORY_BYTES_MAX (the oldest unpinned
 * items go first). Items are freed outside the lock, one at a time, as
 * the clip's old blobs are.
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
#include "lib/time.h"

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

/* One item of the history: its clip's blobs (a reference each). */
struct hist_item {
    struct blob *parts[CLIPBOARD_FORMATS + 1];
    uint64_t     id;
    int64_t      copied;
    uint64_t     bytes;
    uint32_t     flags;
    uint32_t     uid;
    bool         pinned;
};
#define HIST_SLOTS (CLIPBOARD_HISTORY_MAX + CLIPBOARD_HISTORY_PINS_MAX + 1)
static struct hist_item hist[HIST_SLOTS];      /* newest first; under clip_lock */
static size_t           hist_count;
static uint64_t         hist_bytes;
/* No account: root is uid 0, so 0 can't mean "nobody" (it did, and root's
 * first CONFIG_GET then read the zeroed config of nobody, max_items 0,
 * which CONFIG_SET refuses). */
#define HIST_NOBODY UINT32_MAX
static struct clipboard_history_config hist_config;     /* off at boot */
static uint32_t         hist_uid = HIST_NOBODY;         /* whose config  */
static uint32_t         hist_owner = HIST_NOBODY;   /* whose items are kept: the
                                           last account to configure it
                                           (hist_uid is nobody again after its
                                           log-out; this stays)              */

static uint64_t held;               /* atomic: bytes of every live blob   */
static uint64_t held_cap_test;      /* atomic: the cap for a test; 0: RAM */

/* The most bytes all blobs together may hold: a quarter of RAM. */
static uint64_t held_cap(void)
{
    uint64_t test = __atomic_load_n(&held_cap_test, __ATOMIC_RELAXED);
    if (test != 0)
        return test;
    return pmm_total_pages() * PAGE_SIZE / 4;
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

static void hist_record_locked(struct blob *const fresh[CLIPBOARD_FORMATS + 1], size_t total,
                               uint64_t sequence, int64_t copied, uint32_t flags, uint32_t uid);
static void hist_trim(void);

/* ---------------------------------------------------------------- set -- */

int64_t clipboard_set(const struct clipboard_part *parts, size_t count, uint32_t flags,
                      int64_t pid, uint32_t uid, bool from_user)
{
    if ((flags & ~CLIPBOARD_FLAGS_KNOWN) != 0 || count > CLIPBOARD_FORMATS)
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

    /* Swap them in (and keep them in the history, when it is on). */
    struct blob *old[CLIPBOARD_FORMATS + 1];
    int64_t copied = 0;
    if (!time_now(&copied))
        copied = 0;
    mutex_lock(&clip_lock);
    for (size_t f = 1; f <= CLIPBOARD_FORMATS; f++) {
        old[f] = clip[f];
        clip[f] = fresh[f];
    }
    int64_t sequence = (int64_t)++clip_sequence;
    clip_flags = flags;
    clip_pid = count > 0 ? pid : 0;
    clip_uid = count > 0 ? uid : 0;
    if (count > 0)
        hist_record_locked(fresh, total, (uint64_t)sequence, copied, flags, uid);
    mutex_unlock(&clip_lock);

    for (size_t f = 1; f <= CLIPBOARD_FORMATS; f++)
        blob_put(old[f]);
    hist_trim();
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

/* ------------------------------------------------------------ history -- */

static size_t hist_pins_locked(uint64_t *bytes)
{
    size_t n = 0;
    *bytes = 0;
    for (size_t i = 0; i < hist_count; i++)
        if (hist[i].pinned) {
            n++;
            *bytes += hist[i].bytes;
        }
    return n;
}

/* Take item i out of the array (its blobs go to `out`, the caller puts
 * them once the lock is let go). */
static void hist_take_locked(size_t i, struct blob *out[CLIPBOARD_FORMATS + 1])
{
    KASSERT(i < hist_count);
    for (size_t f = 0; f <= CLIPBOARD_FORMATS; f++)
        out[f] = hist[i].parts[f];
    hist_bytes -= hist[i].bytes;
    memmove(&hist[i], &hist[i + 1], (hist_count - i - 1) * sizeof hist[0]);
    hist_count--;
    memset(&hist[hist_count], 0, sizeof hist[0]);
}

static void put_parts(struct blob *parts[CLIPBOARD_FORMATS + 1])
{
    for (size_t f = 1; f <= CLIPBOARD_FORMATS; f++)
        blob_put(parts[f]);
}

/* A new clip, just swapped in: keep it as the newest item if the history
 * is on for its account, it isn't private, and it isn't too big. Only
 * references are taken (the blobs are fresh: nobody else holds them).
 * The array never overflows: the oldest unpinned item makes room (the
 * rest of the trimming is hist_trim's, outside the lock). */
static void hist_record_locked(struct blob *const fresh[CLIPBOARD_FORMATS + 1], size_t total,
                               uint64_t sequence, int64_t copied, uint32_t flags, uint32_t uid)
{
    if (!hist_config.enabled || uid != hist_uid || (flags & CLIPBOARD_PRIVATE) != 0 ||
        total > CLIPBOARD_HISTORY_ITEM_MAX)
        return;
    /* Full only if clips are copied at the same instant on several
     * processors, each before the other's trim: this one is then not
     * kept (nothing is freed under the lock). */
    if (hist_count == HIST_SLOTS)
        return;
    memmove(&hist[1], &hist[0], hist_count * sizeof hist[0]);
    struct hist_item *it = &hist[0];
    memset(it, 0, sizeof *it);
    for (size_t f = 1; f <= CLIPBOARD_FORMATS; f++) {
        it->parts[f] = fresh[f];
        if (fresh[f] != NULL)
            __atomic_add_fetch(&fresh[f]->references, 1, __ATOMIC_RELAXED);
    }
    it->id = sequence;
    it->copied = copied;
    it->bytes = total;
    it->flags = flags & CLIPBOARD_CUT;
    it->uid = uid;
    hist_count++;
    hist_bytes += total;
}

/* Bring the history within its limits: unpinned items past max_items
 * and bytes past CLIPBOARD_HISTORY_BYTES_MAX -
 * oldest first, one at a time, each freed outside the lock. Pins are
 * never trimmed (PIN keeps their bytes to half the budget). */
static void hist_trim(void)
{
    for (;;) {
        struct blob *gone[CLIPBOARD_FORMATS + 1];
        bool took = false;
        mutex_lock(&clip_lock);
        size_t unpinned = 0, victim = SIZE_MAX;
        for (size_t i = 0; i < hist_count; i++)
            if (!hist[i].pinned)
                unpinned++;
        /* (Off between a log-out and the next login: what was kept on
         * purpose - clear_at_logout no - stays, within the usual limit.
         * Turning it off clears it: clipboard_history_config_set.) */
        uint32_t max = hist_config.enabled ? hist_config.max_items : CLIPBOARD_HISTORY_MAX;
        bool too_many = unpinned > max;
        bool too_big = hist_bytes > CLIPBOARD_HISTORY_BYTES_MAX;
        if (too_many || too_big)
            for (size_t i = hist_count; i > 0; i--)
                if (!hist[i - 1].pinned) {
                    victim = i - 1;
                    break;
                }
        if (victim != SIZE_MAX) {
            hist_take_locked(victim, gone);
            took = true;
        }
        mutex_unlock(&clip_lock);
        if (!took)
            return;
        put_parts(gone);
    }
}

static size_t hist_find_locked(uint64_t id, uint32_t uid)
{
    for (size_t i = 0; i < hist_count; i++)
        if (hist[i].id == id && hist[i].uid == uid)
            return i;
    return SIZE_MAX;
}

/* Every item that isn't `uid`'s, pinned or not. */
static void clear_others(uint32_t uid)
{
    for (;;) {
        struct blob *gone[CLIPBOARD_FORMATS + 1];
        bool took = false;
        mutex_lock(&clip_lock);
        for (size_t i = hist_count; i > 0; i--)
            if (hist[i - 1].uid != uid) {
                hist_take_locked(i - 1, gone);
                took = true;
                break;
            }
        mutex_unlock(&clip_lock);
        if (!took)
            return;
        put_parts(gone);
    }
}

int clipboard_history_config_get(struct clipboard_history_config *out, uint32_t uid)
{
    mutex_lock(&clip_lock);
    if (uid == hist_uid) {
        *out = hist_config;
    } else {
        memset(out, 0, sizeof *out);
        out->max_items = 25;            /* what Settings offers first */
        out->clear_at_logout = 1;
    }
    mutex_unlock(&clip_lock);
    return 0;
}

int clipboard_history_config_set(const struct clipboard_history_config *in, uint32_t uid)
{
    if (in->enabled > 1 || in->clear_at_logout > 1 || in->reserved != 0 ||
        in->max_items == 0 || in->max_items > CLIPBOARD_HISTORY_MAX)
        return -EINVAL;
    mutex_lock(&clip_lock);
    hist_config = *in;
    hist_uid = uid;
    uint32_t before = hist_owner;
    hist_owner = uid;
    mutex_unlock(&clip_lock);
    /* Another account's history - its pins too - is forgotten when this
     * one starts using it: one person's items are never kept in memory
     * through someone else's session. */
    if (before != uid)
        clear_others(uid);
    if (!in->enabled)
        (void)clipboard_history_clear(uid, false);  /* off: nothing unpinned kept */
    hist_trim();                                    /* a smaller max_items */
    return 0;
}

/* The start of a text (or file list) as one line: control characters as
 * spaces, never more than CLIPBOARD_HISTORY_PREVIEW - 1 bytes, and never
 * half a UTF-8 character at the end. */
static void preview_of(const struct blob *b, char *out)
{
    size_t n = b->size < CLIPBOARD_HISTORY_PREVIEW - 1 ? b->size : CLIPBOARD_HISTORY_PREVIEW - 1;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)b->bytes[i];
        out[i] = c < 0x20 || c == 0x7F ? ' ' : (char)c;
    }
    if (n < b->size) {
        /* cut short: step back over a character's continuation bytes and
         * its lead byte, unless the whole character fitted */
        size_t end = n;
        while (end > 0 && ((unsigned char)out[end - 1] & 0xC0) == 0x80)
            end--;
        if (end > 0 && ((unsigned char)out[end - 1] & 0xC0) == 0xC0) {
            unsigned char lead = (unsigned char)out[end - 1];
            size_t want = lead >= 0xF0 ? 4 : lead >= 0xE0 ? 3 : 2;
            if (n - (end - 1) < want)
                n = end - 1;
        }
    }
    out[n] = '\0';
}

int64_t clipboard_history_list(struct clipboard_history_entry *out, size_t max, uint32_t uid)
{
    size_t total = 0;
    mutex_lock(&clip_lock);
    for (size_t i = 0; i < hist_count; i++) {
        const struct hist_item *it = &hist[i];
        if (it->uid != uid)
            continue;
        if (total < max) {
            struct clipboard_history_entry *e = &out[total];
            memset(e, 0, sizeof *e);
            e->id = it->id;
            e->copied = it->copied;
            e->flags = it->flags;
            e->pinned = it->pinned;
            for (uint32_t f = 1; f <= CLIPBOARD_FORMATS; f++)
                if (it->parts[f] != NULL) {
                    e->formats |= 1u << f;
                    e->size[f] = it->parts[f]->size;
                }
            const struct blob *text = it->parts[CLIPBOARD_TEXT] != NULL
                                          ? it->parts[CLIPBOARD_TEXT]
                                          : it->parts[CLIPBOARD_FILES];
            if (text != NULL)
                preview_of(text, e->preview);
        }
        total++;
    }
    mutex_unlock(&clip_lock);
    return (int64_t)total;
}

int64_t clipboard_history_restore(uint64_t id, int64_t pid, uint32_t uid)
{
    struct blob *old[CLIPBOARD_FORMATS + 1];
    mutex_lock(&clip_lock);
    size_t i = hist_find_locked(id, uid);
    if (i == SIZE_MAX) {
        mutex_unlock(&clip_lock);
        return -ENOENT;
    }
    struct hist_item it = hist[i];
    for (size_t f = 1; f <= CLIPBOARD_FORMATS; f++) {
        old[f] = clip[f];
        clip[f] = it.parts[f];
        if (it.parts[f] != NULL)
            __atomic_add_fetch(&it.parts[f]->references, 1, __ATOMIC_RELAXED);
    }
    int64_t sequence = (int64_t)++clip_sequence;
    clip_flags = 0;                         /* a cut comes back as a copy */
    clip_pid = pid;
    clip_uid = uid;
    /* the newest item now, under its new number */
    memmove(&hist[1], &hist[0], i * sizeof hist[0]);
    hist[0] = it;
    hist[0].id = (uint64_t)sequence;
    hist[0].flags = 0;
    mutex_unlock(&clip_lock);
    for (size_t f = 1; f <= CLIPBOARD_FORMATS; f++)
        blob_put(old[f]);
    return sequence;
}

int clipboard_history_pin(uint64_t id, bool on, uint32_t uid)
{
    mutex_lock(&clip_lock);
    size_t i = hist_find_locked(id, uid);
    int err = 0;
    if (i == SIZE_MAX)
        err = -ENOENT;
    else if (on && !hist[i].pinned) {
        uint64_t pinned_bytes;
        size_t pins = hist_pins_locked(&pinned_bytes);
        /* at most 25, and half the budget: the rest stays for new items */
        if (pins >= CLIPBOARD_HISTORY_PINS_MAX ||
            pinned_bytes + hist[i].bytes > CLIPBOARD_HISTORY_BYTES_MAX / 2)
            err = -ENOSPC;
        else
            hist[i].pinned = true;
    }
    else if (!on)
        hist[i].pinned = false;
    mutex_unlock(&clip_lock);
    if (err == 0 && !on)
        hist_trim();                        /* unpinned: it counts again */
    return err;
}

int clipboard_history_delete(uint64_t id, uint32_t uid)
{
    struct blob *gone[CLIPBOARD_FORMATS + 1];
    mutex_lock(&clip_lock);
    size_t i = hist_find_locked(id, uid);
    if (i != SIZE_MAX)
        hist_take_locked(i, gone);
    mutex_unlock(&clip_lock);
    if (i == SIZE_MAX)
        return -ENOENT;
    put_parts(gone);
    return 0;
}

int64_t clipboard_history_clear(uint32_t uid, bool pinned_too)
{
    int64_t n = 0;
    for (;;) {
        struct blob *gone[CLIPBOARD_FORMATS + 1];
        bool took = false;
        mutex_lock(&clip_lock);
        for (size_t i = hist_count; i > 0; i--)
            if (hist[i - 1].uid == uid && (pinned_too || !hist[i - 1].pinned)) {
                hist_take_locked(i - 1, gone);
                took = true;
                break;
            }
        mutex_unlock(&clip_lock);
        if (!took)
            return n;
        put_parts(gone);
        n++;
    }
}

void clipboard_history_logout(uint32_t uid)
{
    mutex_lock(&clip_lock);
    /* forget the unpinned items if the person asked, or if the history
     * wasn't theirs to keep (never configured by them) */
    bool clear = hist_uid != uid || hist_config.clear_at_logout;
    memset(&hist_config, 0, sizeof hist_config);    /* off until the next  */
    hist_uid = HIST_NOBODY;                         /* login restores it   */
    mutex_unlock(&clip_lock);
    if (clear)
        (void)clipboard_history_clear(uid, false);
}

void clipboard_history_login(uint32_t uid)
{
    mutex_lock(&clip_lock);
    hist_owner = uid;
    mutex_unlock(&clip_lock);
    /* Another person's items - pinned, or kept because they said "don't
     * clear at log-out" - are forgotten now, not when (or if) this person
     * turns the history on: CONFIG_GET shows a newcomer the defaults, so
     * a desktop whose choice is the defaults never calls CONFIG_SET, and
     * the first person's clips stayed in memory through the whole session
     * (fresh review). The same person back keeps theirs. */
    clear_others(uid);
}

uint64_t clipboard_history_bytes(void)
{
    mutex_lock(&clip_lock);
    uint64_t b = hist_bytes;
    mutex_unlock(&clip_lock);
    return b;
}

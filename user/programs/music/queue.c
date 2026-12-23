/*
 * queue.c - what plays next: an ordered list of song ids and which one
 * is current.
 *
 * SHUFFLE reorders only what comes after the current song, so what you
 * have heard stays where it was and the list on screen is always the
 * real order. The order from before is kept in `original` (with every
 * change made since applied to it too), and switching shuffle off puts
 * it back with the current song still current.
 *
 * A song may be in the queue more than once (added twice); every
 * operation works on positions, not ids, except queue_forget().
 */
#include "core.h"

uint32_t rng_next(uint64_t *state)
{
    /* xorshift64*: tiny, fast, and plenty random for a shuffle. */
    uint64_t x = *state ? *state : 0x9E3779B97F4A7C15ull;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    *state = x;
    return (uint32_t)((x * 0x2545F4914F6CDD1Dull) >> 32);
}

void queue_init(struct play_queue *q, uint64_t seed)
{
    memset(q, 0, sizeof *q);
    q->current = -1;
    q->seed = seed ? seed : 1;
}

void queue_free(struct play_queue *q)
{
    free(q->items);
    free(q->original);
    memset(q, 0, sizeof *q);
    q->current = -1;
}

static bool grow(uint32_t **items, size_t *capacity, size_t need)
{
    if (need <= *capacity)
        return true;
    size_t cap = *capacity ? *capacity : 64;
    while (cap < need)
        cap *= 2;
    if (cap > (1u << 24))
        return false;
    uint32_t *p = realloc(*items, cap * sizeof *p);
    if (p == NULL)
        return false;
    *items = p;
    *capacity = cap;
    return true;
}

static bool insert_at(uint32_t **items, size_t *count, size_t *capacity, size_t at, uint32_t id)
{
    if (!grow(items, capacity, *count + 1))
        return false;
    memmove(*items + at + 1, *items + at, (*count - at) * sizeof **items);
    (*items)[at] = id;
    (*count)++;
    return true;
}

/* Shuffle positions [from, count) (Fisher-Yates). */
static void shuffle_range(struct play_queue *q, size_t from)
{
    for (size_t i = q->count; i > from + 1; i--) {
        size_t j = from + rng_next(&q->seed) % (i - from);
        uint32_t t = q->items[i - 1];
        q->items[i - 1] = q->items[j];
        q->items[j] = t;
    }
}

/* Where the current song is in the original order (-1: not there). */
static long original_current(const struct play_queue *q)
{
    if (q->current < 0 || q->original == NULL)
        return -1;
    uint32_t id = q->items[q->current];
    /* The how-many-th occurrence of id the current one is. */
    size_t nth = 0;
    for (long i = 0; i < q->current; i++)
        if (q->items[i] == id)
            nth++;
    for (size_t i = 0; i < q->original_count; i++)
        if (q->original[i] == id && nth-- == 0)
            return (long)i;
    return -1;
}

int queue_set(struct play_queue *q, const uint32_t *ids, size_t count, size_t start)
{
    if (!grow(&q->items, &q->capacity, count))
        return -ENOMEM;
    memcpy(q->items, ids, count * sizeof *ids);
    q->count = count;
    q->current = count == 0 ? -1 : (long)(start < count ? start : 0);
    free(q->original);
    q->original = NULL;
    q->original_count = 0;
    q->original_capacity = 0;
    if (q->shuffle && count > 0) {
        q->original = malloc(count * sizeof *ids);
        if (q->original != NULL) {
            memcpy(q->original, ids, count * sizeof *ids);
            q->original_count = count;
            q->original_capacity = count;
        }
        /* The chosen song first, the rest in random order after it. */
        uint32_t t = q->items[0];
        q->items[0] = q->items[q->current];
        q->items[q->current] = t;
        q->current = 0;
        shuffle_range(q, 1);
    }
    q->version++;
    return 0;
}

static void original_insert_after_current(struct play_queue *q, uint32_t id, bool at_end)
{
    if (q->original == NULL)
        return;
    long oc = original_current(q);
    size_t at = at_end || oc < 0 ? q->original_count : (size_t)oc + 1;
    if (!insert_at(&q->original, &q->original_count, &q->original_capacity, at, id)) {
        free(q->original);
        q->original = NULL;
        q->original_count = 0;
        q->original_capacity = 0;
    }
}

int queue_play_next(struct play_queue *q, uint32_t id)
{
    original_insert_after_current(q, id, false);
    size_t at = q->current < 0 ? q->count : (size_t)q->current + 1;
    if (!insert_at(&q->items, &q->count, &q->capacity, at, id))
        return -ENOMEM;
    if (q->current < 0)
        q->current = (long)at;
    q->version++;
    return 0;
}

int queue_append(struct play_queue *q, uint32_t id)
{
    original_insert_after_current(q, id, true);
    if (!insert_at(&q->items, &q->count, &q->capacity, q->count, id))
        return -ENOMEM;
    if (q->current < 0)
        q->current = (long)q->count - 1;
    q->version++;
    return 0;
}

/* Remove one occurrence of id from the original order. */
static void original_remove(struct play_queue *q, uint32_t id)
{
    for (size_t i = 0; q->original != NULL && i < q->original_count; i++) {
        if (q->original[i] == id) {
            memmove(q->original + i, q->original + i + 1, (q->original_count - i - 1) * sizeof *q->original);
            q->original_count--;
            return;
        }
    }
}

bool queue_remove(struct play_queue *q, size_t index)
{
    if (index >= q->count)
        return false;
    original_remove(q, q->items[index]);
    memmove(q->items + index, q->items + index + 1, (q->count - index - 1) * sizeof *q->items);
    q->count--;
    if ((long)index < q->current)
        q->current--;
    else if ((long)index == q->current && q->current >= (long)q->count)
        q->current = (long)q->count - 1;     /* the current one went: the next is */
    q->version++;
    return true;
}

bool queue_move(struct play_queue *q, size_t from, size_t to)
{
    if (from >= q->count || to >= q->count)
        return false;
    if (from == to)
        return true;
    uint32_t id = q->items[from];
    if (from < to)
        memmove(q->items + from, q->items + from + 1, (to - from) * sizeof *q->items);
    else
        memmove(q->items + to + 1, q->items + to, (from - to) * sizeof *q->items);
    q->items[to] = id;
    if (q->current == (long)from)
        q->current = (long)to;
    else if (from < (size_t)q->current && to >= (size_t)q->current)
        q->current--;
    else if (from > (size_t)q->current && to <= (size_t)q->current)
        q->current++;
    q->version++;
    return true;
}

void queue_clear(struct play_queue *q)
{
    q->count = 0;
    q->current = -1;
    free(q->original);
    q->original = NULL;
    q->original_count = 0;
    q->original_capacity = 0;
    q->version++;
}

int queue_copy(struct play_queue *to, const struct play_queue *from)
{
    struct play_queue c = *from;
    c.items = NULL;
    c.capacity = 0;
    c.original = NULL;
    c.original_capacity = 0;
    if (!grow(&c.items, &c.capacity, from->count ? from->count : 1))
        return -ENOMEM;
    memcpy(c.items, from->items, from->count * sizeof *c.items);
    if (from->original != NULL) {
        if (!grow(&c.original, &c.original_capacity,
                  from->original_count ? from->original_count : 1)) {
            free(c.items);
            return -ENOMEM;
        }
        memcpy(c.original, from->original, from->original_count * sizeof *c.original);
    }
    *to = c;
    return 0;
}

void queue_set_shuffle(struct play_queue *q, bool on)
{
    if (on == q->shuffle)
        return;
    q->shuffle = on;
    if (on) {
        free(q->original);
        q->original = NULL;
        q->original_count = 0;
        q->original_capacity = 0;
        if (q->count > 0 && grow(&q->original, &q->original_capacity, q->count)) {
            memcpy(q->original, q->items, q->count * sizeof *q->items);
            q->original_count = q->count;
        }
        shuffle_range(q, q->current < 0 ? 0 : (size_t)q->current + 1);
    } else if (q->original != NULL) {
        long oc = original_current(q);
        if (q->original_count == q->count) {
            memcpy(q->items, q->original, q->count * sizeof *q->items);
            if (oc >= 0)
                q->current = oc;
        }
        free(q->original);
        q->original = NULL;
        q->original_count = 0;
        q->original_capacity = 0;
    }
    q->version++;
}

long queue_after(const struct play_queue *q, long index, bool user)
{
    if (q->count == 0)
        return -1;
    if (q->repeat == REPEAT_ONE && !user && index >= 0 && index < (long)q->count)
        return index;
    long next = index + 1;
    if (next >= (long)q->count)
        return q->repeat != REPEAT_OFF ? 0 : -1;
    return next;
}

long queue_before(const struct play_queue *q, long index)
{
    if (q->count == 0)
        return -1;
    if (index > 0)
        return index - 1;
    return q->repeat != REPEAT_OFF ? (long)q->count - 1 : -1;
}

bool queue_current_id(const struct play_queue *q, uint32_t *id)
{
    if (q->current < 0 || q->current >= (long)q->count)
        return false;
    *id = q->items[q->current];
    return true;
}

void queue_forget(struct play_queue *q, uint32_t id)
{
    for (size_t i = q->count; i > 0; i--)
        if (q->items[i - 1] == id)
            queue_remove(q, i - 1);
}

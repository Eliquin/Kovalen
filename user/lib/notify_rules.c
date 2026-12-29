/*
 * notify_rules.c - who may send notifications, and the record of what
 * each sender sent (notify_rules.h has the rules). Pure: no system calls,
 * so the build machine tests it as it is (tests/host/notify_rules_test.c).
 */
#include "notify_rules.h"
#include <errno.h>
#include <string.h>

bool notify_subject_ok(const char *subject)
{
    if (subject == NULL)
        return false;
    size_t prefix;
    if (strncmp(subject, "app:", 4) == 0 || strncmp(subject, "bin:", 4) == 0)
        prefix = 4;
    else if (strncmp(subject, "path:", 5) == 0)
        prefix = 5;
    else
        return false;
    size_t len = strnlen(subject, NOTIFY_SUBJECT_MAX);
    if (len <= prefix || len >= NOTIFY_SUBJECT_MAX)
        return false;
    if (prefix == 5 && subject[5] != '/')
        return false;
    for (size_t i = prefix; i < len; i++) {
        unsigned char c = (unsigned char)subject[i];
        if (c < 0x20 || c == 0x7F)
            return false;
        if (prefix == 4 && c == '/')
            return false;
    }
    return true;
}

int notify_key(const char *subject, char out[NOTIFY_KEY_SIZE])
{
    out[0] = '\0';
    if (!notify_subject_ok(subject))
        return -EINVAL;
    uint64_t h = 0xcbf29ce484222325ull;            /* FNV-1a, 64 bits */
    for (const unsigned char *p = (const unsigned char *)subject; *p != '\0'; p++)
        h = (h ^ *p) * 0x100000001b3ull;
    static const char hex[] = "0123456789abcdef";
    out[0] = 's';
    for (int i = 0; i < 16; i++)
        out[1 + i] = hex[(h >> (60 - 4 * i)) & 0xF];
    out[17] = '\0';
    return 0;
}

bool notify_key_ok(const char *key)
{
    if (key == NULL || key[0] != 's' || strnlen(key, NOTIFY_KEY_SIZE) != NOTIFY_KEY_SIZE - 1)
        return false;
    for (int i = 1; i < 17; i++)
        if (!((key[i] >= '0' && key[i] <= '9') || (key[i] >= 'a' && key[i] <= 'f')))
            return false;
    return true;
}

static int find(const struct notify_record *r, const char *subject)
{
    for (uint32_t i = 0; i < r->count; i++)
        if (strcmp(r->senders[i].subject, subject) == 0)
            return (int)i;
    return -1;
}

const struct notify_sender *notify_record_find(const struct notify_record *r,
                                               const char *subject)
{
    int i = subject != NULL ? find(r, subject) : -1;
    return i >= 0 ? &r->senders[i] : NULL;
}

/* A place for a new sender: a free one, else the one heard longest ago. */
static struct notify_sender *place(struct notify_record *r)
{
    if (r->count < NOTIFY_SENDERS_MAX)
        return &r->senders[r->count++];
    uint32_t oldest = 0;
    for (uint32_t i = 1; i < r->count; i++)
        if (r->senders[i].heard < r->senders[oldest].heard)
            oldest = i;
    return &r->senders[oldest];
}

int notify_record_note(struct notify_record *r, const char *subject, bool shown, int64_t now)
{
    char key[NOTIFY_KEY_SIZE];
    if (notify_key(subject, key) < 0)
        return -EINVAL;
    int i = find(r, subject);
    struct notify_sender *s;
    if (i >= 0) {
        s = &r->senders[i];
    } else {
        s = place(r);
        memset(s, 0, sizeof *s);
        memcpy(s->subject, subject, strlen(subject) + 1);   /* checked: < NOTIFY_SUBJECT_MAX */
        memcpy(s->key, key, sizeof s->key);
    }
    if (shown) {
        if (s->shown < UINT64_MAX)
            s->shown++;
    } else if (s->dropped < UINT64_MAX) {
        s->dropped++;
    }
    s->last = now > 0 ? now : s->last;
    s->heard = ++r->clock;
    r->dirty = true;
    return 0;
}

bool notify_record_put(struct notify_record *r, const char *subject, const char *key,
                       uint64_t shown, uint64_t dropped, int64_t last)
{
    char want[NOTIFY_KEY_SIZE];
    if (notify_key(subject, want) < 0 || key == NULL || strcmp(want, key) != 0)
        return false;
    int i = find(r, subject);
    struct notify_sender *s = i >= 0 ? &r->senders[i] : place(r);
    memset(s, 0, sizeof *s);
    memcpy(s->subject, subject, strlen(subject) + 1);   /* checked: < NOTIFY_SUBJECT_MAX */
    memcpy(s->key, want, sizeof s->key);
    s->shown = shown;
    s->dropped = dropped;
    s->last = last > 0 ? last : 0;
    /* read in the file's order: an older `last` is heard earlier, so the
     * first evicted is the one longest silent */
    s->heard = ++r->clock;
    return true;
}

void notify_record_sort(struct notify_record *r)
{
    /* insertion sort: at most NOTIFY_SENDERS_MAX, and stable */
    for (uint32_t i = 1; i < r->count; i++) {
        struct notify_sender s = r->senders[i];
        uint32_t j = i;
        while (j > 0 && (r->senders[j - 1].last < s.last ||
                         (r->senders[j - 1].last == s.last && r->senders[j - 1].heard < s.heard))) {
            r->senders[j] = r->senders[j - 1];
            j--;
        }
        r->senders[j] = s;
    }
}

const char *notify_subject_short(const char *subject)
{
    if (subject == NULL)
        return "";
    if (strncmp(subject, "path:", 5) == 0) {
        const char *slash = strrchr(subject + 5, '/');
        return slash != NULL && slash[1] != '\0' ? slash + 1 : subject + 5;
    }
    const char *colon = strchr(subject, ':');
    return colon != NULL ? colon + 1 : subject;
}

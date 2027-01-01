/*
 * notify_record.c - the per-app notification switches and the record of
 * senders in their settings files (notify_rules.h has the rules): the
 * desktop reads the switches and writes the record; Settings writes the
 * switches and reads the record. The files are outside input: every entry
 * is checked (notify_record_put), and at most NOTIFY_SENDERS_MAX are kept.
 */
#include "notify_rules.h"
#include <stdint.h>
#include <string.h>
#include "settings.h"

bool notify_app_allowed(struct settings *switches, const char *subject)
{
    char key[NOTIFY_KEY_SIZE];
    if (notify_key(subject, key) < 0)
        return true;            /* no switch can name it (notify_rules.h) */
    return settings_get_bool(switches, NOTIFY_SECTION_APPS, key, true);
}

bool notify_app_breaks_through(struct settings *switches, const char *subject)
{
    char key[NOTIFY_KEY_SIZE];
    if (notify_key(subject, key) < 0)
        return false;           /* no switch can name it: the quiet wins */
    return settings_get_bool(switches, NOTIFY_SECTION_URGENT, key, false);
}

/* The keys of [subject], at most `max` (the file is hostile: no more are
 * looked at, however many it has). */
struct keys {
    char     key[NOTIFY_SENDERS_MAX * 2][NOTIFY_KEY_SIZE];
    uint32_t count;
};

static void collect(void *context, const char *section, const char *key, const char *text,
                    enum settings_type type, enum settings_source source)
{
    (void)text;
    (void)type;
    (void)source;
    struct keys *k = context;
    if (strcmp(section, "subject") != 0 || !notify_key_ok(key) ||
        k->count >= sizeof k->key / sizeof k->key[0])
        return;
    memcpy(k->key[k->count++], key, NOTIFY_KEY_SIZE);
}

static uint64_t count_of(int64_t v)
{
    return v > 0 ? (uint64_t)v : 0;
}

void notify_record_load(struct settings *file, struct notify_record *r)
{
    memset(r, 0, sizeof *r);
    static struct keys k;
    k.count = 0;
    settings_each(file, collect, &k);
    for (uint32_t i = 0; i < k.count; i++) {
        char subject[NOTIFY_SUBJECT_MAX];
        const char *text = settings_get_string(file, "subject", k.key[i], "");
        if (strlen(text) >= sizeof subject)
            continue;
        memcpy(subject, text, strlen(text) + 1);
        (void)notify_record_put(r, subject, k.key[i],
                                count_of(settings_get_int(file, "shown", k.key[i], 0)),
                                count_of(settings_get_int(file, "dropped", k.key[i], 0)),
                                settings_get_int(file, "last", k.key[i], 0));
    }
    r->dirty = false;
}

static int64_t stored(uint64_t v)
{
    return v > (uint64_t)INT64_MAX ? INT64_MAX : (int64_t)v;
}

int notify_record_store(struct settings *file, const struct notify_record *r)
{
    int first = 0, err;
#define KEEP(call) do { err = (call); if (err < 0 && first == 0) first = err; } while (0)
    for (uint32_t i = 0; i < r->count; i++) {
        const struct notify_sender *s = &r->senders[i];
        KEEP(settings_set_string(file, "subject", s->key, s->subject));
        KEEP(settings_set_int(file, "shown", s->key, stored(s->shown)));
        KEEP(settings_set_int(file, "dropped", s->key, stored(s->dropped)));
        KEEP(settings_set_int(file, "last", s->key, s->last));
    }
    static struct keys k;
    k.count = 0;
    settings_each(file, collect, &k);
    for (uint32_t i = 0; i < k.count; i++) {
        bool kept = false;
        for (uint32_t j = 0; j < r->count && !kept; j++)
            kept = strcmp(r->senders[j].key, k.key[i]) == 0;
        if (kept)
            continue;
        static const char *const sections[] = { "subject", "shown", "dropped", "last" };
        for (size_t s = 0; s < 4; s++)
            (void)settings_remove(file, sections[s], k.key[i]);
    }
#undef KEEP
    return first;
}

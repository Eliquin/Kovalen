/*
 * micpill.c - the microphone and camera indicator: whenever any program
 * records, or has the camera on, the PRIVACY ISLAND says who, and its
 * Stop buttons stop it (K1310: the pills became one island in the
 * notifications' style, docs/NOTIFICATIONS.md).
 *
 *     +=================================================+  red edge
 *     |  (o)  Recorder is using the microphone   [Stop] |  a row each,
 *     |  (o)  Camera is using the camera         [Stop] |  in use only
 *     +=================================================+
 *
 * It is the person's guarantee that nothing listens or looks unseen
 * (docs/AUDIO.md "The indicator", docs/CAMERA.md "The indicator"), so it
 * is not a panel item - those can be hidden or moved - nor a notification:
 * the desktop draws it over every window, in both layouts and full screen
 * too, always FIRST in the islands' stack (nearest the panel), and none of
 * the notifications' rules touch it - not Do Not Disturb, not "show
 * pop-ups", not their time, not an X (it has none). It takes one of the
 * three places in the stack (notify.c lays them out; only its look and
 * place come from there, through notify_privacy_rect). Root's programs
 * and the kernel's own streams show too. With both in use the island has
 * two rows, the microphone's first, each with its own Stop; each row is
 * the same code (struct pill), fed by its own kernel list.
 *
 * The kernel says who records (AUDIO_CAPTURE_LIST; abi/audio.h) and who
 * has the camera (CAMERA_LIST; abi/camera.h); the desktop asks every
 * second - a stream that starts shows within one. NOTHING IS TOO SHORT
 * TO SEE: the kernel keeps a program in each list for 3 s
 * (AUDIO_CAPTURE_RECENT_MS, CAMERA_RECENT_MS) after its streams end
 * (streams = 0), so one that opened, read and closed between two looks
 * is still there at the next; and a row, once shown, stays at least
 * HOLD_MS after the last look that found anyone ("... used the camera"
 * once nobody uses it any more). A click on Stop ends every listed
 * program's stream (AUDIO_CAPTURE_STOP, CAMERA_STOP: the person logged in
 * may, the volume's rule); the program's reads then say -ECANCELED, and
 * the camera's light goes off. A program that wants it again must open a
 * new stream - it is still allowed (Settings > Privacy takes the
 * permission back).
 */
#include "desktop.h"

#define POLL_MS     1000
#define HOLD_MS     3000                /* shown at least this long          */
#define ROW_H       40                  /* a row of the island               */
#define ISLAND_PAD  10                  /* above and below the rows          */
#define SIDE_PAD    14
#define BADGE       28                  /* the dark red square with the dot  */
#define STOP_W      58
#define STOP_H      28
#define WIDTH_MIN   320
#define WIDTH_MAX   520
#define DOT_R       5.0f

/* The two lists have one layout (checked): a camera entry is kept as a
 * capture entry, so the memory and drawing are shared. */
_Static_assert(sizeof(struct camera_entry) == sizeof(struct audio_capture_entry) &&
               offsetof(struct camera_entry, streams) ==
                   offsetof(struct audio_capture_entry, streams) &&
               offsetof(struct camera_entry, name) == offsetof(struct audio_capture_entry, name) &&
               offsetof(struct camera_entry, subject) ==
                   offsetof(struct audio_capture_entry, subject),
               "a camera entry reads as a capture entry");
#define PILL_LIST_MAX   (AUDIO_CAPTURE_LIST_MAX > CAMERA_LIST_MAX ? AUDIO_CAPTURE_LIST_MAX \
                                                                  : CAMERA_LIST_MAX)

struct pill {
    bool     camera;                    /* else the microphone             */
    struct audio_capture_entry who[PILL_LIST_MAX];
    size_t   count;                     /* programs shown                  */
    size_t   live;                      /* of them, using it now           */
    uint64_t hold_until;                /* shown at least until (HOLD_MS)  */
    bool     hover_stop, pressed_stop;
    bool     told;                      /* a failure logged once           */
    char     text[96];
};

static struct pill pills[2] = { { .camera = false }, { .camera = true } };
static uint64_t next_poll;
static bool scene_fixed;               /* micpill_scene: made-up users, held */

/* The name the pill shows: from the subject the kernel verified, as the
 * question window names it (app_catalog_subject_name: a system program's
 * title, an installed app's title unless it is a built-in app's or
 * another app's, else the installed name; the last part of a path; K670),
 * never the entry's `name` - argv[0], which whoever started the program
 * chose. The kernel's own streams (tests) say "kernel". */
static void shown_name(const struct audio_capture_entry *e, char *out, size_t size)
{
    app_catalog_subject_name(&apps_installed, e->subject, out, size);
}

static void describe(struct pill *p)
{
    if (p->count == 0) {
        p->text[0] = '\0';
        return;
    }
    char first[64];
    shown_name(&p->who[0], first, sizeof first);
    const char *what = p->camera ? "the camera" : "the microphone";
    /* In use now first (the kernel lists them first); then the ones that
     * just ended, said in the past tense. */
    if (p->live == 0 && p->count == 1)
        snprintf(p->text, sizeof p->text, "%s used %s", first, what);
    else if (p->live == 0)
        snprintf(p->text, sizeof p->text, "%s and %lu more used %s",
                 first, (unsigned long)(p->count - 1), what);
    else if (p->count == 1)
        snprintf(p->text, sizeof p->text, "%s is using %s", first, what);
    else
        snprintf(p->text, sizeof p->text, "%s and %lu more are using %s",
                 first, (unsigned long)(p->count - 1), what);
}

static int rows_up(void)
{
    return (pills[0].count > 0) + (pills[1].count > 0);
}

bool micpill_island_size(int32_t *w, int32_t *h)
{
    int rows = rows_up();
    if (rows == 0)
        return false;
    int32_t text = 0;
    for (int i = 0; i < 2; i++)
        if (pills[i].count > 0 && desktop.font_bold != NULL) {
            int32_t t = gfx_text_width(desktop.font_bold, pills[i].text);
            if (t > text)
                text = t;
        }
    int32_t width = SIDE_PAD + BADGE + 12 + text + 14 + STOP_W + SIDE_PAD;
    *w = width < WIDTH_MIN ? WIDTH_MIN : width > WIDTH_MAX ? WIDTH_MAX : width;
    *h = 2 * ISLAND_PAD + rows * ROW_H;
    return true;
}

/* A pill's row in the island (empty: not shown). */
static struct gfx_rect pill_rect(const struct pill *p)
{
    struct gfx_rect r = notify_privacy_rect();
    if (p->count == 0 || gfx_rect_empty(r))
        return gfx_rect_make(0, 0, 0, 0);
    int row = p == &pills[1] && pills[0].count > 0 ? 1 : 0;
    return gfx_rect_make(r.x, r.y + ISLAND_PAD + row * ROW_H, r.w, ROW_H);
}

/* What changes in one row can move the whole stack. */
static void damage_pills(void)
{
    struct gfx_rect r = notify_privacy_rect();
    if (!gfx_rect_empty(r))
        damage(gfx_rect_inset(r, -14));
    notify_islands_changed();
}

static struct gfx_rect stop_rect(struct gfx_rect r)
{
    return gfx_rect_make(r.x + r.w - SIDE_PAD - STOP_W, r.y + (r.h - STOP_H) / 2, STOP_W, STOP_H);
}

size_t micpill_hold(struct audio_capture_entry *shown, size_t shown_count, uint64_t *hold_until,
                    const struct audio_capture_entry *now, size_t now_count, uint64_t at)
{
    if (now_count > 0) {
        memcpy(shown, now, now_count * sizeof now[0]);
        *hold_until = at + HOLD_MS;
        return now_count;
    }
    if (shown_count > 0 && at < *hold_until) {
        for (size_t i = 0; i < shown_count; i++)
            shown[i].streams = 0;               /* ended: said in the past tense */
        return shown_count;
    }
    return 0;
}

/* The kernel's list for one pill: entries, or a negative error. */
static long ask_kernel(const struct pill *p, struct audio_capture_entry *who, size_t max)
{
    if (!p->camera)
        return audio_capture_list(who, max);
    return camera_list((struct camera_entry *)(void *)who, max);  /* the same layout */
}

static void refresh_one(struct pill *p)
{
    struct audio_capture_entry who[PILL_LIST_MAX];
    size_t max = p->camera ? CAMERA_LIST_MAX : AUDIO_CAPTURE_LIST_MAX;
    long n = ask_kernel(p, who, max);
    if (n < 0) {
        if (!p->told && n != -ENODEV)
            program_log(LOG_PROBLEM, "desktop: can't ask who %s: %s",
                        p->camera ? "has the camera" : "records", error_name((int)n));
        p->told = true;
        n = 0;
    }
    size_t count = (size_t)n < max ? (size_t)n : max;
    struct audio_capture_entry next[PILL_LIST_MAX];
    memcpy(next, p->who, p->count * sizeof next[0]);
    size_t shown = micpill_hold(next, p->count, &p->hold_until, who, count, desktop.now);
    if (shown == p->count && memcmp(next, p->who, shown * sizeof next[0]) == 0)
        return;
    damage_pills();                             /* where they were */
    memcpy(p->who, next, shown * sizeof next[0]);
    p->count = shown;
    p->live = 0;
    for (size_t i = 0; i < shown; i++) {
        p->who[i].name[sizeof p->who[i].name - 1] = '\0';
        p->who[i].subject[sizeof p->who[i].subject - 1] = '\0';
        p->live += p->who[i].streams > 0;
    }
    describe(p);
    damage_pills();                             /* where they are now */
}

uint64_t micpill_tick(void)
{
    if (scene_fixed)
        return UINT64_MAX;              /* the shell scene's, held */
    if (next_poll == 0)
        next_poll = desktop.now + 3000;         /* after the drivers started */
    if (desktop.now < next_poll)
        return next_poll - desktop.now;
    next_poll = desk_beat_after(POLL_MS);   /* on the desktop's beat */
    refresh_one(&pills[0]);
    refresh_one(&pills[1]);
    return POLL_MS;
}

static void draw_one(struct gfx_surface *s, const struct pill *p)
{
    struct gfx_rect r = pill_rect(p);
    if (gfx_rect_empty(r))
        return;
    /* the badge: a dark red square, the red dot (the microphone) or the
     * green lens ring (the camera, like a webcam's light) */
    struct gfx_rect badge = gfx_rect_make(r.x + SIDE_PAD, r.y + (r.h - BADGE) / 2, BADGE, BADGE);
    gfx_fill_round_rect(s, badge, 8, look.high_contrast ? look.island
                                                        : gfx_rgba(0xE5, 0x48, 0x4D, 0x30));
    if (look.high_contrast)
        gfx_draw_round_rect(s, badge, 8, 1, look.privacy_edge);
    float cx = (float)badge.x + (float)BADGE / 2.0f, cy = (float)badge.y + (float)BADGE / 2.0f;
    if (p->camera) {
        gfx_fill_circle(s, cx, cy, DOT_R, gfx_rgb(0x2E, 0xB8, 0x5C));
        gfx_fill_circle(s, cx, cy, DOT_R - 2.5f, gfx_rgb(0x10, 0x10, 0x10));
    } else {
        gfx_fill_circle(s, cx, cy, DOT_R, gfx_rgb(0xE8, 0x3B, 0x2E));   /* recording red */
    }
    struct gfx_rect stop = stop_rect(r);
    int32_t tx = badge.x + BADGE + 12;
    gfx_draw_text_in(s, desktop.font_bold, gfx_rect_make(tx, r.y, stop.x - 12 - tx, r.h), p->text,
                     GFX_ALIGN_LEFT, FLAT_TEXT);
    uint32_t fill = p->pressed_stop ? look.button_danger_pressed
                  : p->hover_stop   ? look.button_danger_hover : look.button_danger;
    gfx_fill_round_rect(s, stop, 7, fill);
    gfx_draw_text_in(s, desktop.font_bold, stop, "Stop", GFX_ALIGN_CENTER, look.on_accent);
}

void micpill_draw(struct gfx_surface *s)
{
    struct gfx_rect r = notify_privacy_rect();
    if (gfx_rect_empty(r) || gfx_rect_empty(gfx_rect_intersect(gfx_rect_inset(r, -14), s->clip)))
        return;
    draw_island_surface(s, r, look.privacy_edge, look.high_contrast ? 2 : 1);
    draw_one(s, &pills[0]);
    draw_one(s, &pills[1]);
}

static void stop_all(struct pill *p)
{
    const char *what = p->camera ? "camera" : "recording";
    for (size_t i = 0; i < p->count; i++) {
        if (p->who[i].streams == 0)
            continue;                           /* ended already */
        int err = p->camera ? camera_stop(p->who[i].pid) : audio_capture_stop(p->who[i].pid);
        if (err < 0 && err != -ESRCH)
            program_log(LOG_PROBLEM, "desktop: can't stop %s's %s: %s",
                        p->who[i].name, what, error_name(err));
        else
            program_log(LOG_INFO, "desktop: the person stopped %s's %s (pid %ld)",
                        p->who[i].name, what, (long)p->who[i].pid);
    }
    refresh_one(p);
}

static bool pointer_one(struct pill *p, const struct input_event *e)
{
    struct gfx_rect r = pill_rect(p);
    bool over = !gfx_rect_empty(r) && gfx_rect_contains(r, e->x, e->y);
    bool on_stop = over && gfx_rect_contains(stop_rect(r), e->x, e->y);
    if (on_stop != p->hover_stop) {
        p->hover_stop = on_stop;
        damage(r);
    }
    if (!over) {
        p->pressed_stop = false;
        return false;
    }
    if ((e->changed & BUTTON_LEFT) && (e->buttons & BUTTON_LEFT)) {
        p->pressed_stop = on_stop;
        damage(r);
    } else if ((e->changed & BUTTON_LEFT) && !(e->buttons & BUTTON_LEFT)) {
        bool was = p->pressed_stop;
        p->pressed_stop = false;
        damage(r);
        if (was && on_stop)
            stop_all(p);
    }
    return true;                        /* the pill is over whatever is below */
}

bool micpill_pointer(const struct input_event *e)
{
    bool mic = pointer_one(&pills[0], e);
    bool cam = pointer_one(&pills[1], e);       /* both: hover leaves the other */
    /* the island's edges too: it is over whatever is below */
    return mic || cam || gfx_rect_contains(notify_privacy_rect(), e->x, e->y);
}

size_t micpill_programs(void)
{
    return pills[0].count;
}

size_t campill_programs(void)
{
    return pills[1].count;
}

size_t micpill_describe(char *out, size_t size)
{
    if (size == 0)
        return 0;
    out[0] = '\0';
    if (rows_up() == 0)
        return 0;
    /* the rows' own words, quotes kept out (a name comes from the app
     * catalogue's naming of a checked subject, never from the program) */
    char line[2][100];
    for (int i = 0; i < 2; i++) {
        strlcpy(line[i], pills[i].text, sizeof line[i]);
        for (char *c = line[i]; *c != '\0'; c++)
            if (*c == '"' || *c == '\\')
                *c = '\'';
    }
    int n = snprintf(out, size, "name=\"%s\" microphone=%lu camera=%lu", 
                     pills[0].count > 0 ? line[0] : line[1], (unsigned long)pills[0].count,
                     (unsigned long)pills[1].count);
    if (pills[0].count > 0 && pills[1].count > 0 && n > 0 && (size_t)n < size)
        n += snprintf(out + n, size - (size_t)n, " also=\"%s\"", line[1]);
    return n < 0 ? 0 : (size_t)n < size ? (size_t)n : size - 1;
}

void micpill_scene(const struct audio_capture_entry *mic, size_t mic_count,
                   const struct audio_capture_entry *camera, size_t camera_count)
{
    scene_fixed = true;
    damage_pills();
    for (int k = 0; k < 2; k++) {
        struct pill *p = &pills[k];
        const struct audio_capture_entry *e = k == 0 ? mic : camera;
        size_t n = k == 0 ? mic_count : camera_count;
        if (e == NULL || n > PILL_LIST_MAX)
            n = 0;
        if (n > 0)
            memcpy(p->who, e, n * sizeof p->who[0]);
        p->count = n;
        p->live = 0;
        for (size_t i = 0; i < n; i++) {
            p->who[i].name[sizeof p->who[i].name - 1] = '\0';
            p->who[i].subject[sizeof p->who[i].subject - 1] = '\0';
            p->live += p->who[i].streams > 0;
        }
        p->hover_stop = p->pressed_stop = false;
        describe(p);
    }
    damage_pills();
}

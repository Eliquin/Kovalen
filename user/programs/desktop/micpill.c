/*
 * micpill.c - the microphone and camera indicators: whenever any program
 * records, or has the camera on, a pill at the top of the screen says
 * who, and its button stops it.
 *
 *     +-----------------------------------------------+
 *     |  (o)  recorder is using the microphone  [Stop] |
 *     +-----------------------------------------------+
 *     +--------------------------------------------+
 *     |  (o)  cameraapp is using the camera  [Stop] |
 *     +--------------------------------------------+
 *
 * It is the person's guarantee that nothing listens or looks unseen
 * (docs/AUDIO.md "The indicator", docs/CAMERA.md "The indicator"), so it
 * is not a panel item - those can be hidden or moved - but drawn by the
 * desktop over every window, in both layouts (under the panel's top edge
 * in Pantheon, above the taskbar in Classic). Root's programs and the
 * kernel's own streams show too. With both in use the two pills sit side
 * by side, the microphone's first; each is the same code (struct pill),
 * fed by its own kernel list.
 *
 * The kernel says who records (AUDIO_CAPTURE_LIST; abi/audio.h) and who
 * has the camera (CAMERA_LIST; abi/camera.h); the desktop asks every
 * second - a stream that starts shows within one. NOTHING IS TOO SHORT
 * TO SEE: the kernel keeps a program in each list for 3 s
 * (AUDIO_CAPTURE_RECENT_MS, CAMERA_RECENT_MS) after its streams end
 * (streams = 0), so one that opened, read and closed between two looks
 * is still there at the next; and a pill, once shown, stays at least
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
#define PILL_H      34
#define PILL_PAD    12
#define STOP_W      58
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

/* The name the pill shows: the subject the kernel verified ("app:NAME",
 * "bin:NAME", the last part of "path:/..."), never the entry's `name` -
 * argv[0], which whoever started the program chose. The kernel's own
 * streams (tests) say "kernel". */
static const char *shown_name(const struct audio_capture_entry *e)
{
    const char *s = e->subject;
    if (strncmp(s, "app:", 4) == 0 || strncmp(s, "bin:", 4) == 0)
        return s + 4;
    if (strncmp(s, "path:", 5) == 0) {
        const char *slash = strrchr(s + 5, '/');
        return slash != NULL && slash[1] != '\0' ? slash + 1 : s + 5;
    }
    return s[0] != '\0' ? s : "A program";
}

static void describe(struct pill *p)
{
    if (p->count == 0) {
        p->text[0] = '\0';
        return;
    }
    const char *first = shown_name(&p->who[0]);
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

static int32_t pill_width(const struct pill *p)
{
    if (p->count == 0)
        return 0;
    return 2 * PILL_PAD + 2 * (int32_t)DOT_R + 10 + gfx_text_width(desktop.font, p->text) + 14 +
           STOP_W;
}

/* Both pills in a row, centred; each at most half the work area when
 * both show. */
static struct gfx_rect pill_rect(const struct pill *p)
{
    if (p->count == 0)
        return gfx_rect_make(0, 0, 0, 0);
    const int32_t gap = 10;
    int32_t ws[2], total = 0, room = desktop.work.w - 24;
    int shown = 0;
    for (int i = 0; i < 2; i++) {
        ws[i] = pill_width(&pills[i]);
        shown += ws[i] > 0;
    }
    int32_t each = shown == 2 ? (room - gap) / 2 : room;
    for (int i = 0; i < 2; i++) {
        if (ws[i] > each)
            ws[i] = each;
        total += ws[i];
    }
    if (shown == 2)
        total += gap;
    int32_t x = desktop.work.x + (desktop.work.w - total) / 2;
    if (p == &pills[1] && ws[0] > 0)
        x += ws[0] + gap;
    int32_t y = desktop.layout == LAYOUT_CLASSIC ? desktop.work.y + desktop.work.h - PILL_H - 10
                                                 : desktop.work.y + 8;
    return gfx_rect_make(x, y, ws[p == &pills[1]], PILL_H);
}

/* Where both are: what changes in one can move the other. */
static void damage_pills(void)
{
    for (int i = 0; i < 2; i++)
        if (pills[i].count > 0)
            damage(gfx_rect_inset(pill_rect(&pills[i]), -12));
}

static struct gfx_rect stop_rect(struct gfx_rect r)
{
    return gfx_rect_make(r.x + r.w - PILL_PAD / 2 - STOP_W, r.y + 5, STOP_W, r.h - 10);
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
    if (next_poll == 0)
        next_poll = desktop.now + 3000;         /* after the drivers started */
    if (desktop.now < next_poll)
        return next_poll - desktop.now;
    next_poll = desktop.now + POLL_MS;
    refresh_one(&pills[0]);
    refresh_one(&pills[1]);
    return POLL_MS;
}

static void draw_one(struct gfx_surface *s, const struct pill *p)
{
    struct gfx_rect r = pill_rect(p);
    if (gfx_rect_empty(r) || gfx_rect_empty(gfx_rect_intersect(gfx_rect_inset(r, -12), s->clip)))
        return;
    draw_popup_shadow(s, r, PILL_H / 2);
    draw_flyout(s, r, PILL_H / 2);
    float cx = (float)(r.x + PILL_PAD) + DOT_R, cy = (float)r.y + (float)r.h / 2.0f;
    if (p->camera) {
        /* The camera: a green lens ring, like a webcam's light. */
        gfx_fill_circle(s, cx, cy, DOT_R, gfx_rgb(0x2E, 0xB8, 0x5C));
        gfx_fill_circle(s, cx, cy, DOT_R - 2.5f, gfx_rgb(0x10, 0x10, 0x10));
    } else {
        gfx_fill_circle(s, cx, cy, DOT_R, gfx_rgb(0xE8, 0x3B, 0x2E));   /* recording red */
    }
    struct gfx_rect stop = stop_rect(r);
    int32_t tx = r.x + PILL_PAD + 2 * (int32_t)DOT_R + 10;
    gfx_draw_text_in(s, desktop.font, gfx_rect_make(tx, r.y, stop.x - 8 - tx, r.h), p->text,
                     GFX_ALIGN_LEFT, FLAT_TEXT);
    uint32_t fill = p->pressed_stop ? shell_tint(0x60) : p->hover_stop ? shell_tint(0x40)
                                                                       : shell_tint(0x24);
    gfx_fill_round_rect(s, stop, stop.h / 2, fill);
    gfx_draw_text_in(s, desktop.font_bold, stop, "Stop", GFX_ALIGN_CENTER, FLAT_TEXT);
}

void micpill_draw(struct gfx_surface *s)
{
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
    return mic || cam;
}

size_t micpill_programs(void)
{
    return pills[0].count;
}

size_t campill_programs(void)
{
    return pills[1].count;
}

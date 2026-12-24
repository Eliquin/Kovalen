/*
 * micpill.c - the microphone indicator: whenever any program records,
 * a pill at the top of the screen says who, and its button stops it.
 *
 *            +-------------------------------------------+
 *            |  (o)  recorder is using the microphone  [Stop] |
 *            +-------------------------------------------+
 *
 * It is the person's guarantee that nothing listens unseen (docs/
 * AUDIO.md "The indicator"), so it is not a panel item - those can be
 * hidden or moved - but drawn by the desktop over every window, in both
 * layouts (under the panel's top edge in Pantheon, above the taskbar in
 * Classic). Root's programs and the kernel's own streams show too.
 *
 * The kernel says who records (AUDIO_CAPTURE_LIST; abi/audio.h); the
 * desktop asks every second - a stream that starts shows within one.
 * NO RECORDING IS TOO SHORT TO SEE: the kernel keeps a program in the
 * list for AUDIO_CAPTURE_RECENT_MS after its streams end (streams = 0),
 * so one that opened, read and closed between two looks is still there
 * at the next; and the pill, once shown, stays at least HOLD_MS after the
 * last look that found anyone ("... used the microphone" once nobody
 * records any more). A
 * click on Stop ends every listed program's recording (AUDIO_CAPTURE_STOP:
 * the person logged in may, the volume's rule); the program's reads then
 * say -ECANCELED. A program that wants to record again must open a new
 * stream - it is still allowed (Settings > Privacy > Microphone takes the
 * permission back).
 */
#include "desktop.h"

#define POLL_MS     1000
#define HOLD_MS     3000                /* shown at least this long          */
#define PILL_H      34
#define PILL_PAD    12
#define STOP_W      58
#define DOT_R       5.0f

static struct {
    struct audio_capture_entry who[AUDIO_CAPTURE_LIST_MAX];
    size_t   count;                     /* programs shown                  */
    size_t   live;                      /* of them, recording now          */
    uint64_t hold_until;                /* shown at least until (HOLD_MS)  */
    uint64_t next_poll;
    bool     hover_stop, pressed_stop;
    bool     told;                      /* a failure logged once           */
    char     text[96];
} pill;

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

static void describe(void)
{
    if (pill.count == 0) {
        pill.text[0] = '\0';
        return;
    }
    const char *first = shown_name(&pill.who[0]);
    /* Recording now first (the kernel lists them first); then the ones
     * that just ended, said in the past tense. */
    if (pill.live == 0 && pill.count == 1)
        snprintf(pill.text, sizeof pill.text, "%s used the microphone", first);
    else if (pill.live == 0)
        snprintf(pill.text, sizeof pill.text, "%s and %lu more used the microphone",
                 first, (unsigned long)(pill.count - 1));
    else if (pill.count == 1)
        snprintf(pill.text, sizeof pill.text, "%s is using the microphone", first);
    else
        snprintf(pill.text, sizeof pill.text, "%s and %lu more are using the microphone",
                 first, (unsigned long)(pill.count - 1));
}

static struct gfx_rect pill_rect(void)
{
    if (pill.count == 0)
        return gfx_rect_make(0, 0, 0, 0);
    int32_t w = 2 * PILL_PAD + 2 * (int32_t)DOT_R + 10 +
                gfx_text_width(desktop.font, pill.text) + 14 + STOP_W;
    if (w > desktop.work.w - 24)
        w = desktop.work.w - 24;
    int32_t x = desktop.work.x + (desktop.work.w - w) / 2;
    int32_t y = desktop.layout == LAYOUT_CLASSIC ? desktop.work.y + desktop.work.h - PILL_H - 10
                                                 : desktop.work.y + 8;
    return gfx_rect_make(x, y, w, PILL_H);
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

static void refresh(void)
{
    struct audio_capture_entry who[AUDIO_CAPTURE_LIST_MAX];
    long n = audio_capture_list(who, AUDIO_CAPTURE_LIST_MAX);
    if (n < 0) {
        if (!pill.told && n != -ENODEV)
            program_log(LOG_PROBLEM, "desktop: can't ask who records: %s", error_name((int)n));
        pill.told = true;
        n = 0;
    }
    size_t count = (size_t)n < AUDIO_CAPTURE_LIST_MAX ? (size_t)n : AUDIO_CAPTURE_LIST_MAX;
    struct audio_capture_entry next[AUDIO_CAPTURE_LIST_MAX];
    memcpy(next, pill.who, pill.count * sizeof next[0]);
    size_t shown = micpill_hold(next, pill.count, &pill.hold_until, who, count, desktop.now);
    if (shown == pill.count && memcmp(next, pill.who, shown * sizeof next[0]) == 0)
        return;
    damage(gfx_rect_inset(pill_rect(), -12));   /* where it was */
    memcpy(pill.who, next, shown * sizeof next[0]);
    pill.count = shown;
    pill.live = 0;
    for (size_t i = 0; i < shown; i++) {
        pill.who[i].name[sizeof pill.who[i].name - 1] = '\0';
        pill.who[i].subject[sizeof pill.who[i].subject - 1] = '\0';
        pill.live += pill.who[i].streams > 0;
    }
    describe();
    damage(gfx_rect_inset(pill_rect(), -12));   /* where it is now */
}

uint64_t micpill_tick(void)
{
    if (pill.next_poll == 0)
        pill.next_poll = desktop.now + 3000;     /* after the driver started */
    if (desktop.now < pill.next_poll)
        return pill.next_poll - desktop.now;
    pill.next_poll = desktop.now + POLL_MS;
    refresh();
    return POLL_MS;
}

void micpill_draw(struct gfx_surface *s)
{
    struct gfx_rect r = pill_rect();
    if (gfx_rect_empty(r) || gfx_rect_empty(gfx_rect_intersect(gfx_rect_inset(r, -12), s->clip)))
        return;
    draw_popup_shadow(s, r, PILL_H / 2);
    draw_flyout(s, r, PILL_H / 2);
    float cx = (float)(r.x + PILL_PAD) + DOT_R, cy = (float)r.y + (float)r.h / 2.0f;
    gfx_fill_circle(s, cx, cy, DOT_R, gfx_rgb(0xE8, 0x3B, 0x2E));       /* recording red */
    struct gfx_rect stop = stop_rect(r);
    int32_t tx = r.x + PILL_PAD + 2 * (int32_t)DOT_R + 10;
    gfx_draw_text_in(s, desktop.font, gfx_rect_make(tx, r.y, stop.x - 8 - tx, r.h), pill.text,
                     GFX_ALIGN_LEFT, FLAT_TEXT);
    uint32_t fill = pill.pressed_stop ? shell_tint(0x60) : pill.hover_stop ? shell_tint(0x40)
                                                                          : shell_tint(0x24);
    gfx_fill_round_rect(s, stop, stop.h / 2, fill);
    gfx_draw_text_in(s, desktop.font_bold, stop, "Stop", GFX_ALIGN_CENTER, FLAT_TEXT);
}

static void stop_all(void)
{
    for (size_t i = 0; i < pill.count; i++) {
        if (pill.who[i].streams == 0)
            continue;                           /* ended already */
        int err = audio_capture_stop(pill.who[i].pid);
        if (err < 0 && err != -ESRCH)
            program_log(LOG_PROBLEM, "desktop: can't stop %s's recording: %s",
                        pill.who[i].name, error_name(err));
        else
            program_log(LOG_INFO, "desktop: the person stopped %s's recording (pid %ld)",
                        pill.who[i].name, (long)pill.who[i].pid);
    }
    refresh();
}

bool micpill_pointer(const struct input_event *e)
{
    struct gfx_rect r = pill_rect();
    bool over = !gfx_rect_empty(r) && gfx_rect_contains(r, e->x, e->y);
    bool on_stop = over && gfx_rect_contains(stop_rect(r), e->x, e->y);
    if (on_stop != pill.hover_stop) {
        pill.hover_stop = on_stop;
        damage(r);
    }
    if (!over) {
        pill.pressed_stop = false;
        return false;
    }
    if ((e->changed & BUTTON_LEFT) && (e->buttons & BUTTON_LEFT)) {
        pill.pressed_stop = on_stop;
        damage(r);
    } else if ((e->changed & BUTTON_LEFT) && !(e->buttons & BUTTON_LEFT)) {
        bool was = pill.pressed_stop;
        pill.pressed_stop = false;
        damage(r);
        if (was && on_stop)
            stop_all();
    }
    return true;                        /* the pill is over whatever is below */
}

size_t micpill_programs(void)
{
    return pill.count;
}

/*
 * volume.c - the sound volume, on the panel.
 *
 *   +------------------------------------+
 *   |  Sound              Realtek ALC257 |
 *   |  (<) ======O---------        60 %  |   the master volume
 *   |  ----------------------------------|
 *   |  v Apps                  1 playing |   the apps' list; folds away
 *   |  [] Music                  playing |   a row for each program the
 *   |  (<) ==========O-----       80 %   |   kernel lists (it has sound
 *   |  [] Settings                paused |   streams, playing or paused);
 *   |  (x) ====O-------------    Muted   |   past four rows it scrolls
 *   |  Output: Speaker + Headphones      |
 *   +------------------------------------+
 *
 * A speaker on the panel shows the volume (no waves when muted, one to
 * three as it goes up). A click opens the flyout; the wheel over the icon
 * changes the volume by 5 %. In the flyout a click on a speaker mutes it -
 * the master, or that app alone: the speaker shows a cross, its slider
 * greys and the row says "Muted". The sliders set the volume. The wheel
 * over a slider moves it, over the apps' list scrolls the list, elsewhere
 * moves the master. The "Apps" line folds the list away and opens it
 * again (owner, 24 December 2026); the desktop's settings keep which it
 * was (sound.apps_open).
 *
 * Keys: Tab and Shift+Tab go from part to part (the master's speaker and
 * slider, the Apps line, then each app's speaker and slider) and a ring
 * shows where (the yellow focus colour in high contrast). On a slider the
 * arrows move it by 5 %, Page Up/Down by 10 %, Home and End to 0 and
 * 100 %. Space or Enter on a speaker mutes or unmutes it, on the Apps line
 * folds it. With no part chosen the arrows move the master, as before.
 * Esc closes. Every part has a name ("Mute Music", "Music volume"):
 * volume_flyout_describe lists them with their state, which the shell's
 * self-test reads (the shell has no meaning tree for agents yet, K680).
 *
 * The kernel keeps every volume (SYS_AUDIO: AUDIO_INFO, AUDIO_PROGRAMS,
 * AUDIO_PROGRAM_VOLUME); the desktop asks every two seconds what they are,
 * every half second while the flyout is open, so a program that starts
 * playing gets its row at once and an app that moves its own slider
 * (Music, the video player) is seen moving here. A program's volume
 * multiplies the master: at 50 % it is a quarter as loud as the master
 * allows. Without a sound card there is no icon at all. The flyout is
 * drawn at 100 % like the rest of the shell (K482).
 */
#include "desktop.h"

#define POLL_MS       2000
#define POLL_OPEN_MS  500
#define FLYOUT_W      316
#define PAD           16
#define MASTER_Y      52            /* the master slider's track           */
#define ROWS_TOP      82            /* the line below the master slider    */
#define APPS_Y        86            /* the Apps line ...                   */
#define APPS_H        28            /* ... and its height                  */
#define LIST_TOP      118           /* the apps' rows start here           */
#define ROW_H         52            /* an app's row: its name, its slider  */
#define NONE_H        30            /* "No apps are making sound"          */
#define ROWS_SHOWN    4             /* rows in sight; more scroll          */
#define FOOT_H        36            /* the output line                     */
#define MAX_ROWS      ((int)AUDIO_PROGRAMS_MAX)
#define MASTER        (-1)          /* the master's row number             */
#define NOWHERE       (-2)          /* no row                              */

/* The parts the keys go through, in order: the master's speaker and
 * slider, the Apps line, then each app's speaker and slider. */
#define PART_MASTER_MUTE   0
#define PART_MASTER_SLIDER 1
#define PART_APPS          2
#define PART_ROWS          3        /* row i: 3 + 2i speaker, 4 + 2i slider */

static struct {
    bool              known;            /* the kernel answered             */
    bool              present;          /* there is a sound device          */
    bool              fixed;            /* a self-test's made-up programs:
                                           not read from the kernel, and
                                           their volumes not sent to it     */
    struct audio_info info;
    struct audio_program programs[AUDIO_PROGRAMS_MAX];
    int               program_count;
    bool              open;             /* the apps' list is unfolded      */
    bool              open_read;        /* ... read from the settings      */
    int               first;            /* the first row in sight          */
    int               focus;            /* a part (PART_...), or -1: none  */
    uint64_t          next_poll;
    int               dragging;         /* row being dragged, or NOWHERE    */
    bool              bar_dragging;     /* the list's scroll bar is held    */
    int32_t           bar_grab;         /* ... this far into its thumb      */
    int               hover_knob, hover_mute;     /* rows, or NOWHERE       */
    bool              hover_apps;
} vol = { .dragging = NOWHERE, .hover_knob = NOWHERE, .hover_mute = NOWHERE, .focus = -1 };

static void toggle_mute(int row);

static bool muted(void)
{
    return (vol.info.flags & AUDIO_FLAG_MUTED) != 0 || vol.info.volume == 0;
}

static bool row_muted(int row)
{
    if (row == MASTER)
        return muted();
    const struct audio_program *p = &vol.programs[row];
    return (p->flags & AUDIO_PROGRAM_MUTED) != 0 || p->volume == 0;
}

static unsigned row_volume(int row)
{
    return row == MASTER ? vol.info.volume : vol.programs[row].volume;
}

bool volume_icon_shown(void)
{
    return vol.present;
}

/* The apps' list: unfolded or not, as the person left it (unfolded the
 * first time, so the apps are seen). */
static bool apps_open(void)
{
    if (!vol.open_read) {
        vol.open = desktop.settings == NULL ||
                   settings_get_bool(desktop.settings, "sound", "apps_open", true);
        vol.open_read = true;
    }
    return vol.open;
}

static int rows_shown(void)
{
    if (!apps_open())
        return 0;
    return vol.program_count < ROWS_SHOWN ? vol.program_count : ROWS_SHOWN;
}

static int32_t list_height(void)
{
    if (!apps_open())
        return 0;
    return vol.program_count == 0 ? NONE_H : rows_shown() * ROW_H;
}

static int32_t flyout_height(void)
{
    return LIST_TOP + list_height() + FOOT_H;
}

/* How many parts the keys go through now. */
static int part_count(void)
{
    return PART_ROWS + (apps_open() ? 2 * vol.program_count : 0);
}

/* Keep the first row in sight so that the rows in sight are all rows, and
 * the keys' part one that is there. */
static void clamp(void)
{
    int most = vol.program_count - ROWS_SHOWN;
    if (vol.first > most)
        vol.first = most;
    if (vol.first < 0)
        vol.first = 0;
    if (vol.focus >= part_count())
        vol.focus = part_count() - 1;   /* its row went: the last part */
}

/* The programs with sound streams, but not the kernel's own tests (pid 0). */
static bool read_programs(void)
{
    if (vol.fixed)
        return false;
    static struct audio_program all[AUDIO_PROGRAMS_MAX], now[AUDIO_PROGRAMS_MAX];
    long n = audio_programs(all, AUDIO_PROGRAMS_MAX);
    int count = 0;
    for (long i = 0; i < n && i < (long)AUDIO_PROGRAMS_MAX && count < MAX_ROWS; i++) {
        if (all[i].pid == 0)
            continue;
        now[count] = all[i];
        now[count].name[sizeof now[count].name - 1] = '\0';
        count++;
    }
    bool changed = count != vol.program_count ||
                   memcmp(now, vol.programs, (size_t)count * sizeof now[0]) != 0;
    memcpy(vol.programs, now, (size_t)count * sizeof now[0]);
    vol.program_count = count;
    clamp();
    return changed;
}

/* The flyout's height follows its rows; drawn again when it changed. */
static void reshape(bool changed)
{
    if (popup.kind != POPUP_VOLUME)
        return;
    if (popup.rect.h != flyout_height()) {
        struct gfx_rect r2 = popup.rect;
        r2.h = flyout_height();
        popup_resize(r2);
    } else if (changed) {
        damage(popup.rect);
    }
}

static void refresh(void)
{
    struct audio_info now;
    int r = audio_info(&now);
    bool present = r == 0;
    bool changed = present != vol.present ||
                   (present && (now.volume != vol.info.volume || now.flags != vol.info.flags ||
                                strcmp(now.output, vol.info.output) != 0));
    vol.known = true;
    vol.present = present;
    if (present)
        vol.info = now;
    bool programs_changed = present && read_programs();
    if (changed)
        damage(bar_rect());
    reshape(changed || programs_changed);
}

uint64_t volume_tick(void)
{
    /* The first question can wait while the driver starts (up to ~2.5 s
     * after the boot): not before the desktop is a few seconds old. */
    if (vol.next_poll == 0)
        vol.next_poll = desktop.now + 3000;
    if (desktop.now < vol.next_poll)
        return vol.next_poll - desktop.now;
    uint64_t every = popup.kind == POPUP_VOLUME ? POLL_OPEN_MS : POLL_MS;
    /* Closed: on the desktop's beat; open, its own quicker look. */
    vol.next_poll = popup.kind == POPUP_VOLUME ? desktop.now + every : desk_beat_after(every);
    if (vol.dragging == NOWHERE && !vol.bar_dragging && !vol.fixed)
        refresh();
    return every;
}

/* A speaker, with 0-3 waves for `volume` (or a cross when muted). */
void draw_speaker_for(struct gfx_surface *s, float cx, float cy, uint32_t color,
                             unsigned v, bool is_muted)
{
    float x = cx - 5.0f;
    gfx_fill_rect(s, gfx_rect_make((int32_t)(x - 4.0f), (int32_t)(cy - 2.5f), 4, 6), color);
    gfx_draw_line_smooth(s, x, cy - 2.5f, x + 4.0f, cy - 6.5f, 1.6f, color);
    gfx_draw_line_smooth(s, x + 4.0f, cy - 6.5f, x + 4.0f, cy + 6.5f, 1.6f, color);
    gfx_draw_line_smooth(s, x + 4.0f, cy + 6.5f, x, cy + 2.5f, 1.6f, color);
    if (is_muted) {
        gfx_draw_line_smooth(s, x + 7.5f, cy - 3.0f, x + 13.5f, cy + 3.0f, 1.6f, color);
        gfx_draw_line_smooth(s, x + 13.5f, cy - 3.0f, x + 7.5f, cy + 3.0f, 1.6f, color);
        return;
    }
    int waves = v < 34 ? 1 : v < 67 ? 2 : 3;
    for (int i = 0; i < waves; i++) {
        float r = 4.0f + (float)i * 3.5f;
        /* An arc as three short lines. */
        float a[4] = { -0.9f, -0.3f, 0.3f, 0.9f };
        for (int k = 0; k < 3; k++)
            gfx_draw_line_smooth(s, x + 5.0f + r * gfx_cos(a[k]), cy + r * gfx_sin(a[k]),
                                 x + 5.0f + r * gfx_cos(a[k + 1]), cy + r * gfx_sin(a[k + 1]),
                                 1.5f, color);
    }
}

void draw_speaker(struct gfx_surface *s, float cx, float cy, uint32_t color)
{
    draw_speaker_for(s, cx, cy, color, vol.info.volume, muted());
}

static void damage_flyout(void)
{
    damage(bar_rect());
    if (popup.kind == POPUP_VOLUME)
        damage(popup.rect);
}

static void set_volume(int v)
{
    if (v < 0) v = 0;
    if (v > 100) v = 100;
    if (vol.fixed || audio_set_volume((unsigned)v) == 0) {
        vol.info.volume = (uint32_t)v;
        if (v > 0 && (vol.info.flags & AUDIO_FLAG_MUTED)) {
            if (!vol.fixed)
                audio_set_mute(false);
            vol.info.flags &= ~AUDIO_FLAG_MUTED;
        }
    }
    damage_flyout();
}

static void set_row_volume(int row, int v, bool mute)
{
    if (row == MASTER) {
        set_volume(v);
        return;
    }
    if (row < 0 || row >= vol.program_count)
        return;
    if (v < 0) v = 0;
    if (v > 100) v = 100;
    struct audio_program *p = &vol.programs[row];
    /* A program gone since the last look (-ESRCH): its row goes at the
     * next look; nothing else to do. */
    if (vol.fixed || audio_program_volume(p->pid, (unsigned)v, mute) == 0) {
        p->volume = (uint32_t)v;
        p->flags = mute ? p->flags | AUDIO_PROGRAM_MUTED : p->flags & ~AUDIO_PROGRAM_MUTED;
    }
    damage_flyout();
}

/* The media island's slider (K1371): program pid's row, as the flyout's
 * Apps list has it (the kernel's AUDIO_PROGRAMS, asked every 2 s). */
static int row_of_pid(int64_t pid)
{
    for (int i = 0; i < vol.program_count; i++)
        if (vol.programs[i].pid == pid && pid > 0)
            return i;
    return NOWHERE;
}

bool volume_program_get(int64_t pid, unsigned *volume, bool *is_muted)
{
    int row = vol.present ? row_of_pid(pid) : NOWHERE;
    if (row == NOWHERE)
        return false;
    *volume = row_volume(row);
    *is_muted = row_muted(row);
    return true;
}

bool volume_program_set(int64_t pid, unsigned volume)
{
    int row = vol.present ? row_of_pid(pid) : NOWHERE;
    if (row == NOWHERE)
        return false;
    if (volume != row_volume(row) || row_muted(row))
        set_row_volume(row, (int)volume, false);    /* a move unmutes, as the flyout's */
    return true;
}

/* The wheel over the panel's icon. */
void volume_wheel(int steps)
{
    if (vol.present)
        set_volume((int)vol.info.volume + steps * 5);
}

/* The keyboard's media keys (K541; abi/input.h MEDIA KEYS): Volume Up and
 * Down move the master by 5 % a press (and as they repeat while held),
 * Mute mutes or unmutes it - what the panel's speaker does, as on
 * Windows; the person's own keys, never passed to a window. The track
 * keys (play/pause, next, previous, stop) wait for a media session that
 * says which app is playing (PLAN.md K541): false for them. */
bool volume_media_key(const struct input_event *e)
{
    bool press = e->action == KEY_ACTION_PRESS, again = e->action == KEY_ACTION_REPEAT;
    switch (e->key) {
    case KEY_VOLUME_UP:
    case KEY_VOLUME_DOWN:
        if ((press || again) && vol.present)
            volume_wheel(e->key == KEY_VOLUME_UP ? 1 : -1);
        return true;
    case KEY_VOLUME_MUTE:
        if (press && vol.present)                   /* a held key doesn't flicker */
            toggle_mute(MASTER);
        return true;
    default:
        return false;
    }
}

/* What the person calls program `row` and its icon: the Applications
 * entry that starts the same program ("Music"), else the program's own
 * name and an icon of that name (icon_get falls back to the generic one).
 * Settings > Sound names its rows with the same call (K681). */
static const char *row_name(int row, const char **icon)
{
    return app_catalog_program_name(&apps_installed, vol.programs[row].name, icon);
}

/* ------------------------------------------------------------- flyout -- */

static bool row_in_sight(int row)
{
    return row >= vol.first && row < vol.first + rows_shown();
}

/* An app's row's top, in the flyout. */
static int32_t row_top(int row)
{
    return popup.rect.y + LIST_TOP + (row - vol.first) * ROW_H;
}

/* Row MASTER is the master slider; rows 0.. the programs, each a name
 * above a slider. */
static int32_t row_y(int row)
{
    return row == MASTER ? popup.rect.y + MASTER_Y : row_top(row) + 32;
}

static struct gfx_rect track_rect(int row)
{
    struct gfx_rect p = popup.rect;
    return gfx_rect_make(p.x + PAD + 34, row_y(row), p.w - 2 * PAD - 34 - 56, 6);
}

static struct gfx_rect mute_rect(int row)
{
    struct gfx_rect t = track_rect(row);
    return gfx_rect_make(popup.rect.x + PAD - 4, t.y - 13, 32, 32);
}

static struct gfx_rect slider_hit(int row)
{
    struct gfx_rect t = track_rect(row);
    return gfx_rect_make(t.x - 10, t.y - 12, t.w + 20, t.h + 24);
}

static struct gfx_rect apps_rect(void)
{
    struct gfx_rect p = popup.rect;
    return gfx_rect_make(p.x + PAD - 6, p.y + APPS_Y, p.w - 2 * PAD + 12, APPS_H);
}

static struct gfx_rect list_rect(void)
{
    struct gfx_rect p = popup.rect;
    return gfx_rect_make(p.x, p.y + LIST_TOP, p.w, list_height());
}

/* The list's scroll bar along its right edge (empty while all rows are in
 * sight), and its thumb. */
static struct gfx_rect bar_room(void)
{
    if (!apps_open() || vol.program_count <= ROWS_SHOWN)
        return gfx_rect_make(0, 0, 0, 0);
    struct gfx_rect l = list_rect();
    return gfx_rect_make(l.x + l.w - 12, l.y + 2, 8, l.h - 4);
}

static struct gfx_rect bar_thumb(void)
{
    struct gfx_rect b = bar_room();
    if (gfx_rect_empty(b))
        return b;
    int32_t h = b.h * ROWS_SHOWN / vol.program_count;
    if (h < 24)
        h = 24;
    int most = vol.program_count - ROWS_SHOWN;
    int32_t y = b.y + (b.h - h) * vol.first / (most > 0 ? most : 1);
    return gfx_rect_make(b.x, y, b.w, h);
}

static uint32_t ring_color(void)
{
    return look.high_contrast ? look.link : FLAT_ACCENT;    /* yellow in contrast */
}

static int mute_part(int row)
{
    return row == MASTER ? PART_MASTER_MUTE : PART_ROWS + 2 * row;
}

static int slider_part(int row)
{
    return row == MASTER ? PART_MASTER_SLIDER : PART_ROWS + 2 * row + 1;
}

static void draw_row(struct gfx_surface *s, int row)
{
    bool is_muted = row_muted(row);
    unsigned v = row_volume(row);
    struct gfx_rect m = mute_rect(row);
    if (vol.hover_mute == row)
        draw_flat_hover(s, m, 16, false);
    draw_speaker_for(s, (float)m.x + 16.0f, (float)m.y + 16.0f, FLAT_TEXT, v, is_muted);
    if (vol.focus == mute_part(row))
        gfx_draw_round_rect(s, m, 16, 2, ring_color());

    struct gfx_rect t = track_rect(row);
    int shown = is_muted ? 0 : (int)v;
    int32_t fill = (int32_t)((int64_t)shown * t.w / 100);
    gfx_fill_round_rect(s, t, 3, shell_track(0x30));
    gfx_fill_round_rect(s, gfx_rect_make(t.x, t.y, fill > 6 ? fill : 6, t.h), 3,
                        is_muted ? shell_tint(0x60) : look.accent);
    float kx = (float)(t.x + fill), ky = (float)t.y + 3.0f;
    bool hot = vol.hover_knob == row || vol.dragging == row;
    gfx_fill_circle(s, kx, ky + 1.0f, hot ? 9.5f : 8.5f, look.knob_shadow);
    gfx_fill_circle(s, kx, ky, hot ? 9.0f : 8.0f, look.knob);
    if (vol.focus == slider_part(row))
        gfx_draw_circle(s, kx, ky, 12.0f, 2.0f, ring_color());
    char text[16];
    if (is_muted)
        strlcpy(text, "Muted", sizeof text);
    else
        snprintf(text, sizeof text, "%u %%", v);
    gfx_draw_text_in(s, desktop.font, gfx_rect_make(t.x + t.w + 8, t.y - 9, 48, 24), text,
                     GFX_ALIGN_RIGHT, FLAT_TEXT);
}

/* "1 playing", "2 paused", "none": the Apps line's right side. */
static void apps_status(char *out, size_t size)
{
    int playing = 0;
    for (int i = 0; i < vol.program_count; i++)
        playing += (vol.programs[i].flags & AUDIO_PROGRAM_PLAYING) != 0;
    if (vol.program_count == 0)
        strlcpy(out, "none", size);
    else if (playing > 0)
        snprintf(out, size, "%d playing", playing);
    else
        snprintf(out, size, "%d paused", vol.program_count);
}

/* The Apps line: a chevron (pointing down: unfolded), "Apps", and how
 * many play. */
static void draw_apps_line(struct gfx_surface *s)
{
    struct gfx_rect r = apps_rect();
    if (vol.hover_apps)
        draw_flat_hover(s, r, 8, false);
    if (vol.focus == PART_APPS)
        gfx_draw_round_rect(s, r, 8, 2, ring_color());
    float cx = (float)r.x + 14.0f, cy = (float)r.y + (float)r.h / 2.0f;
    if (apps_open()) {
        gfx_draw_line_smooth(s, cx - 4.0f, cy - 2.0f, cx, cy + 2.0f, 1.6f, FLAT_TEXT);
        gfx_draw_line_smooth(s, cx, cy + 2.0f, cx + 4.0f, cy - 2.0f, 1.6f, FLAT_TEXT);
    } else {
        gfx_draw_line_smooth(s, cx - 2.0f, cy - 4.0f, cx + 2.0f, cy, 1.6f, FLAT_TEXT);
        gfx_draw_line_smooth(s, cx + 2.0f, cy, cx - 2.0f, cy + 4.0f, 1.6f, FLAT_TEXT);
    }
    gfx_draw_text_in(s, desktop.font_bold, gfx_rect_make(r.x + 28, r.y + 4, 120, 20), "Apps",
                     GFX_ALIGN_LEFT, FLAT_TEXT);
    char status[32];
    apps_status(status, sizeof status);
    gfx_draw_text_in(s, desktop.font_small, gfx_rect_make(r.x + r.w - 140, r.y + 6, 128, 16),
                     status, GFX_ALIGN_RIGHT, FLAT_TEXT_DIM);
}

static void draw_app_row(struct gfx_surface *s, int row)
{
    struct gfx_rect p = popup.rect;
    int32_t y = row_top(row);
    const char *icon_name = NULL;
    const char *name = row_name(row, &icon_name);
    const struct app_icon *icon = icon_get(icon_name);
    gfx_blend(s, p.x + PAD, y + 4, &icon->small, gfx_surface_rect(&icon->small), 255);
    gfx_draw_text_in(s, desktop.font_small, gfx_rect_make(p.x + PAD + 22, y + 4, 170, 16), name,
                     GFX_ALIGN_LEFT, FLAT_TEXT);
    const struct audio_program *a = &vol.programs[row];
    gfx_draw_text_in(s, desktop.font_small,
                     gfx_rect_make(p.x + p.w - PAD - 100 - 8, y + 4, 100, 16),
                     (a->flags & AUDIO_PROGRAM_PLAYING) ? "playing" : "paused",
                     GFX_ALIGN_RIGHT, FLAT_TEXT_DIM);
    draw_row(s, row);
}

static void volume_draw(struct gfx_surface *s)
{
    struct gfx_rect p = popup.rect;
    draw_popup_shadow(s, p, 10);
    draw_flyout(s, p, 10);
    gfx_draw_text_in(s, desktop.font_bold, gfx_rect_make(p.x + PAD, p.y + 12, 100, 20), "Sound",
                     GFX_ALIGN_LEFT, FLAT_TEXT);
    gfx_draw_text_in(s, desktop.font_small, gfx_rect_make(p.x + 110, p.y + 14, p.w - 110 - PAD, 18),
                     vol.info.name, GFX_ALIGN_RIGHT, FLAT_TEXT_DIM);
    draw_row(s, MASTER);

    gfx_fill_rect(s, gfx_rect_make(p.x + PAD, p.y + ROWS_TOP, p.w - 2 * PAD, 1), shell_line(0x28));
    draw_apps_line(s);
    if (apps_open()) {
        struct gfx_rect l = list_rect();
        if (vol.program_count == 0) {
            gfx_draw_text_in(s, desktop.font_small,
                             gfx_rect_make(l.x + PAD + 8, l.y + 4, l.w - 2 * PAD - 8, 16),
                             "No apps are making sound", GFX_ALIGN_LEFT, FLAT_TEXT_DIM);
        } else {
            struct gfx_rect saved = s->clip;
            gfx_set_clip(s, gfx_rect_intersect(saved, l));
            for (int i = vol.first; i < vol.first + rows_shown(); i++)
                draw_app_row(s, i);
            struct gfx_rect thumb = bar_thumb();
            if (!gfx_rect_empty(thumb)) {
                int32_t w = vol.bar_dragging ? 6 : 4;
                gfx_fill_round_rect(s, gfx_rect_make(thumb.x + thumb.w - w - 1, thumb.y, w,
                                                     thumb.h),
                                    w / 2, shell_tint(vol.bar_dragging ? 0xA0 : 0x5C));
            }
            gfx_set_clip(s, saved);
        }
    }

    char out[48];
    snprintf(out, sizeof out, "Output: %s", vol.info.output[0] ? vol.info.output : "speakers");
    gfx_draw_text_in(s, desktop.font_small, gfx_rect_make(p.x + PAD, p.y + p.h - 28, p.w - 2 * PAD, 16),
                     out, GFX_ALIGN_LEFT, FLAT_TEXT_DIM);
}

static void slider_to(int row, int32_t x)
{
    struct gfx_rect t = track_rect(row);
    int32_t at = x - t.x;
    if (at < 0) at = 0;
    if (at > t.w) at = t.w;
    int v = (int)((int64_t)at * 100 / t.w);
    if (v != (int)row_volume(row) || row_muted(row))
        set_row_volume(row, v, false);
}

/* The row whose rect (from `rect_of`) holds the point, or NOWHERE: the
 * master, or an app's row in sight. */
static int row_at(struct gfx_rect (*rect_of)(int), int32_t x, int32_t y)
{
    if (gfx_rect_contains(rect_of(MASTER), x, y))
        return MASTER;
    if (!gfx_rect_contains(list_rect(), x, y))
        return NOWHERE;
    for (int row = vol.first; row < vol.first + rows_shown(); row++)
        if (gfx_rect_contains(rect_of(row), x, y))
            return row;
    return NOWHERE;
}

static void toggle_mute(int row)
{
    if (row == MASTER) {
        bool now = !(vol.info.flags & AUDIO_FLAG_MUTED);
        if (vol.fixed || audio_set_mute(now) == 0) {
            if (now)
                vol.info.flags |= AUDIO_FLAG_MUTED;
            else
                vol.info.flags &= ~AUDIO_FLAG_MUTED;
        }
        if (!now && vol.info.volume == 0)
            set_volume(30);
        damage_flyout();
        return;
    }
    if (row < 0 || row >= vol.program_count)
        return;
    const struct audio_program *p = &vol.programs[row];
    bool now = !(p->flags & AUDIO_PROGRAM_MUTED);
    int v = (int)p->volume;
    set_row_volume(row, !now && v == 0 ? 30 : v, now);
}

/* Fold or unfold the apps' list, and keep it so. */
static void toggle_apps(void)
{
    vol.open = !apps_open();
    /* (no settings file: kept until the desktop ends; a save that fails
     * is logged and tried again by saving.c) */
    if (desktop.settings != NULL) {
        if (settings_set_bool(desktop.settings, "sound", "apps_open", vol.open) != 0)
            printf("desktop: the apps' list stays %s, but it couldn't be kept\n",
                   vol.open ? "open" : "folded");
        else
            desk_save_soon();
    }
    clamp();
    reshape(true);
}

/* Bring row into sight (the keys went there). */
static void show_row(int row)
{
    if (row < vol.first)
        vol.first = row;
    else if (row >= vol.first + ROWS_SHOWN)
        vol.first = row - ROWS_SHOWN + 1;
    clamp();
}

static void scroll_rows(int by)
{
    int was = vol.first;
    vol.first += by;
    clamp();
    if (vol.first != was)
        damage(popup.rect);
}

static void bar_to(int32_t y)
{
    struct gfx_rect b = bar_room(), t = bar_thumb();
    int32_t free_h = b.h - t.h;
    int most = vol.program_count - ROWS_SHOWN;
    if (free_h <= 0 || most <= 0)
        return;
    int32_t at = y - vol.bar_grab - b.y;
    if (at < 0)
        at = 0;
    if (at > free_h)
        at = free_h;
    scroll_rows((int)(((int64_t)at * most + free_h / 2) / free_h) - vol.first);
}

static bool volume_pointer(const struct input_event *e)
{
    bool down = (e->changed & BUTTON_LEFT) && (e->buttons & BUTTON_LEFT);
    bool up = (e->changed & BUTTON_LEFT) && !(e->buttons & BUTTON_LEFT);
    if (vol.bar_dragging) {
        bar_to(e->y);
        if (up) {
            vol.bar_dragging = false;
            popup.grabbed = false;
            damage(popup.rect);
        }
        return true;
    }
    if (vol.dragging != NOWHERE) {
        if (vol.dragging < vol.program_count)
            slider_to(vol.dragging, e->x);
        if (up) {
            vol.dragging = NOWHERE;
            popup.grabbed = false;
            damage(popup.rect);
        }
        return true;
    }
    if (e->wheel != 0) {
        int row = row_at(slider_hit, e->x, e->y);
        if (row != NOWHERE)
            set_row_volume(row, (int)row_volume(row) + e->wheel * 5, false);
        else if (gfx_rect_contains(list_rect(), e->x, e->y))
            scroll_rows(-e->wheel);         /* + is up: the rows before */
        else
            volume_wheel(e->wheel);
        return true;
    }
    int knob = row_at(slider_hit, e->x, e->y);
    int mute = row_at(mute_rect, e->x, e->y);
    bool on_apps = gfx_rect_contains(apps_rect(), e->x, e->y);
    if (knob != vol.hover_knob || mute != vol.hover_mute || on_apps != vol.hover_apps) {
        vol.hover_knob = knob;
        vol.hover_mute = mute;
        vol.hover_apps = on_apps;
        damage(popup.rect);
    }
    if (down && vol.focus >= 0) {
        vol.focus = -1;                     /* the pointer took over: no ring */
        damage(popup.rect);
    }
    struct gfx_rect bar = bar_room();
    if (down && !gfx_rect_empty(bar) && gfx_rect_contains(gfx_rect_inset(bar, -3), e->x, e->y)) {
        struct gfx_rect t = bar_thumb();
        if (e->y >= t.y && e->y < t.y + t.h) {
            vol.bar_dragging = true;        /* the thumb: dragged */
            vol.bar_grab = e->y - t.y;
            popup.grabbed = true;
            damage(popup.rect);
        } else {
            scroll_rows(e->y < t.y ? -ROWS_SHOWN : ROWS_SHOWN);     /* a page */
        }
    } else if (down && knob != NOWHERE) {
        vol.dragging = knob;
        popup.grabbed = true;
        slider_to(knob, e->x);
    } else if (up && mute != NOWHERE) {
        toggle_mute(mute);
    } else if (up && on_apps) {
        toggle_apps();
    }
    return true;
}

/* The row a part belongs to (MASTER, an app's, or NOWHERE: the Apps line). */
static int part_row(int part)
{
    if (part == PART_MASTER_MUTE || part == PART_MASTER_SLIDER)
        return MASTER;
    if (part >= PART_ROWS)
        return (part - PART_ROWS) / 2;
    return NOWHERE;
}

static bool part_is_slider(int part)
{
    return part == PART_MASTER_SLIDER || (part >= PART_ROWS && (part - PART_ROWS) % 2 == 1);
}

static void focus_part(int part)
{
    int n = part_count();
    vol.focus = ((part % n) + n) % n;
    int row = part_row(vol.focus);
    if (row >= 0)
        show_row(row);
    damage(popup.rect);
}

static bool volume_key(const struct input_event *e)
{
    if (e->action == KEY_ACTION_RELEASE)
        return true;
    if (e->key == KEY_ESCAPE) {
        popup_close();
        return true;
    }
    if (e->key == KEY_TAB) {
        bool back = (e->modifiers & MOD_SHIFT) != 0;
        focus_part(vol.focus < 0 ? (back ? -1 : 0) : vol.focus + (back ? -1 : 1));
        return true;
    }
    int part = vol.focus < 0 ? PART_MASTER_SLIDER : vol.focus;
    int row = part_row(part);
    if (part_is_slider(part)) {
        int v = (int)row_volume(row);
        switch (e->key) {
        case KEY_RIGHT: case KEY_UP:   set_row_volume(row, v + 5, false); break;
        case KEY_LEFT:  case KEY_DOWN: set_row_volume(row, v - 5, false); break;
        case KEY_PAGE_UP:              set_row_volume(row, v + 10, false); break;
        case KEY_PAGE_DOWN:            set_row_volume(row, v - 10, false); break;
        case KEY_HOME:                 set_row_volume(row, 0, false); break;
        case KEY_END:                  set_row_volume(row, 100, false); break;
        default: break;
        }
        return true;
    }
    switch (e->key) {
    case KEY_SPACE: case KEY_ENTER: case KEY_KP_ENTER:
        if (part == PART_APPS)
            toggle_apps();
        else
            toggle_mute(row);
        break;
    case KEY_UP: case KEY_LEFT:    focus_part(part - 1); break;
    case KEY_DOWN: case KEY_RIGHT: focus_part(part + 1); break;
    default: break;
    }
    return true;
}

static void volume_closed(void)
{
    vol.dragging = NOWHERE;
    vol.bar_dragging = false;
    vol.hover_knob = vol.hover_mute = NOWHERE;
    vol.hover_apps = false;
    vol.focus = -1;
    damage(bar_rect());
}

void volume_flyout_toggle(struct gfx_rect anchor)
{
    if (popup.kind == POPUP_VOLUME) {
        popup_close();
        return;
    }
    if (!vol.fixed)
        refresh();
    if (!vol.present)
        return;
    int32_t x = anchor.x + anchor.w / 2 - FLYOUT_W / 2;
    if (x + FLYOUT_W > desktop.width - 4)
        x = desktop.width - 4 - FLYOUT_W;
    if (x < 4)
        x = 4;
    struct popup p = {
        .kind = POPUP_VOLUME,
        .rect = panel_flyout(anchor, x, FLYOUT_W, flyout_height()),
        .draw = volume_draw,
        .pointer = volume_pointer,
        .key = volume_key,
        .closed = volume_closed,
    };
    popup_open(&p);
    vol.focus = -1;
    vol.next_poll = desktop.now + POLL_OPEN_MS;
    damage(bar_rect());
}

/* ------------------------------------------------------- for the tests -- */

void volume_use_fixed(const struct audio_info *info, const struct audio_program *list,
                      int count)
{
    vol.fixed = info != NULL;
    if (info == NULL) {
        vol.program_count = 0;
        vol.next_poll = 0;              /* ask the kernel again soon */
        return;
    }
    if (count < 0)
        count = 0;
    if (count > MAX_ROWS)
        count = MAX_ROWS;
    vol.known = vol.present = true;
    vol.info = *info;
    memcpy(vol.programs, list, (size_t)count * sizeof list[0]);
    vol.program_count = count;
    vol.first = 0;
    vol.open_read = false;              /* read the setting again */
    clamp();
    reshape(true);
}

void volume_fixed_get(struct audio_info *info, struct audio_program *list, int *count)
{
    *info = vol.info;
    memcpy(list, vol.programs, (size_t)vol.program_count * sizeof list[0]);
    *count = vol.program_count;
}

size_t volume_flyout_describe(char *out, size_t size)
{
    size_t n = 0;
    if (size == 0)
        return 0;
    out[0] = '\0';
    if (popup.kind != POPUP_VOLUME)
        return 0;
#define ADD(...) do {                                                           \
        int w_ = snprintf(out + n, size - n, __VA_ARGS__);                      \
        if (w_ < 0 || (size_t)w_ >= size - n) return n;                         \
        n += (size_t)w_;                                                        \
    } while (0)
    char status[32];
    apps_status(status, sizeof status);
    ADD("flyout name=\"Sound\" apps=%s first=%d rows=%d status=\"%s\"\n",
        apps_open() ? "open" : "folded", vol.first, vol.program_count, status);
    for (int part = 0; part < part_count(); part++) {
        int row = part_row(part);
        const char *icon = NULL;
        const char *name = row >= 0 ? row_name(row, &icon) : "";
        const char *focused = vol.focus == part ? " focused" : "";
        const char *hidden = row >= 0 && !row_in_sight(row) ? " hidden" : "";
        if (part == PART_APPS)
            ADD("expander name=\"Apps\" state=%s%s\n", apps_open() ? "open" : "folded", focused);
        else if (part_is_slider(part))
            ADD("slider name=\"%s volume\" value=%u%s%s%s\n", row == MASTER ? "Master" : name,
                row_volume(row), row_muted(row) ? " muted" : "", focused, hidden);
        else
            ADD("button name=\"%s %s\" state=%s%s%s\n", row_muted(row) ? "Unmute" : "Mute",
                row == MASTER ? "all sound" : name, row_muted(row) ? "muted" : "sounding",
                focused, hidden);
    }
#undef ADD
    return n;
}

/*
 * volume.c - the sound volume, on the panel.
 *
 *   +------------------------------------+
 *   |  Sound              Realtek ALC257 |
 *   |  (<) ======O---------        60 %  |   the master volume
 *   |  ----------------------------------|
 *   |  Music                     playing |   one row for each program
 *   |  (<) ==========O-----       80 %   |   that has sound streams
 *   |  Output: Speaker + Headphones      |
 *   +------------------------------------+
 *
 * A speaker on the panel shows the volume (no waves when muted, one to
 * three as it goes up). A click opens the flyout; the wheel over the icon
 * changes the volume by 5 %, and a click on a speaker in the flyout mutes
 * (the master, or that program). The kernel keeps every volume (SYS_AUDIO:
 * AUDIO_INFO, AUDIO_PROGRAMS, AUDIO_PROGRAM_VOLUME); the desktop only
 * asks every two seconds what they are - every half second while the
 * flyout is open, so a program that starts playing gets its row at once.
 * A program's volume multiplies the master: at 50 % it is a quarter as
 * loud as the master allows. Without a sound card there is no icon at
 * all.
 */
#include "desktop.h"

#define POLL_MS       2000
#define POLL_OPEN_MS  500
#define FLYOUT_W      316
#define FLYOUT_H      104
#define PAD           16
#define ROW_H         50            /* a program's row                     */
#define ROWS_TOP      82            /* below the master slider             */
#define MAX_ROWS      6
#define MASTER        (-1)          /* the master's row number             */

static struct {
    bool              known;            /* the kernel answered             */
    bool              present;          /* there is a sound device          */
    struct audio_info info;
    struct audio_program programs[MAX_ROWS];
    int               program_count;
    uint64_t          next_poll;
    int               dragging;         /* row being dragged, or -2         */
    int               hover_knob, hover_mute;     /* rows, or -2            */
} vol = { .dragging = -2, .hover_knob = -2, .hover_mute = -2 };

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

static int32_t flyout_height(void)
{
    return FLYOUT_H + (vol.program_count > 0 ? vol.program_count * ROW_H + 6 : 0);
}

/* The programs that play, but not the kernel's own tests (pid 0). */
static bool read_programs(void)
{
    struct audio_program all[AUDIO_PROGRAMS_MAX];
    long n = audio_programs(all, AUDIO_PROGRAMS_MAX);
    struct audio_program now[MAX_ROWS];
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
    return changed;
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
    int rows_before = vol.program_count;
    bool programs_changed = present && read_programs();
    if (changed)
        damage(bar_rect());
    if (popup.kind == POPUP_VOLUME) {
        if (vol.program_count != rows_before) {
            struct gfx_rect r2 = popup.rect;
            r2.h = flyout_height();
            popup_resize(r2);
        } else if (changed || programs_changed) {
            damage(popup.rect);
        }
    }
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
    vol.next_poll = desktop.now + every;
    if (vol.dragging == -2)
        refresh();
    return every;
}

/* A speaker, with 0-3 waves for `volume` (or a cross when muted). */
static void draw_speaker_for(struct gfx_surface *s, float cx, float cy, uint32_t color,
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
    if (audio_set_volume((unsigned)v) == 0) {
        vol.info.volume = (uint32_t)v;
        if (v > 0 && (vol.info.flags & AUDIO_FLAG_MUTED)) {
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
    if (v < 0) v = 0;
    if (v > 100) v = 100;
    struct audio_program *p = &vol.programs[row];
    if (audio_program_volume(p->pid, (unsigned)v, mute) == 0) {
        p->volume = (uint32_t)v;
        p->flags = mute ? p->flags | AUDIO_PROGRAM_MUTED : p->flags & ~AUDIO_PROGRAM_MUTED;
    }
    damage_flyout();
}

/* The wheel over the panel's icon. */
void volume_wheel(int steps)
{
    if (vol.present)
        set_volume((int)vol.info.volume + steps * 5);
}

/* ------------------------------------------------------------- flyout -- */

/* Row MASTER is the master slider; rows 0.. the programs, each a name
 * above a slider. */
static int32_t row_y(int row)
{
    return popup.rect.y + (row == MASTER ? 52 : ROWS_TOP + 6 + row * ROW_H + 26);
}

static struct gfx_rect track_rect(int row)
{
    struct gfx_rect p = popup.rect;
    return gfx_rect_make(p.x + PAD + 34, row_y(row), p.w - 2 * PAD - 34 - 52, 6);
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

static void draw_row(struct gfx_surface *s, int row)
{
    bool is_muted = row_muted(row);
    unsigned v = row_volume(row);
    struct gfx_rect m = mute_rect(row);
    if (vol.hover_mute == row)
        draw_flat_hover(s, m, 16, false);
    draw_speaker_for(s, (float)m.x + 16.0f, (float)m.y + 16.0f, FLAT_TEXT, v, is_muted);

    struct gfx_rect t = track_rect(row);
    int shown = is_muted ? 0 : (int)v;
    int32_t fill = (int32_t)((int64_t)shown * t.w / 100);
    gfx_fill_round_rect(s, t, 3, gfx_rgba(255, 255, 255, 0x30));
    gfx_fill_round_rect(s, gfx_rect_make(t.x, t.y, fill > 6 ? fill : 6, t.h), 3,
                        is_muted ? gfx_rgba(255, 255, 255, 0x60) : ACCENT);
    float kx = (float)(t.x + fill), ky = (float)t.y + 3.0f;
    bool hot = vol.hover_knob == row || vol.dragging == row;
    gfx_fill_circle(s, kx, ky + 1.0f, hot ? 9.5f : 8.5f, gfx_rgba(0, 0, 0, 0x50));
    gfx_fill_circle(s, kx, ky, hot ? 9.0f : 8.0f, gfx_rgb(0xF4, 0xF4, 0xF4));
    char text[16];
    if (is_muted)
        strlcpy(text, "Muted", sizeof text);
    else
        snprintf(text, sizeof text, "%u %%", v);
    gfx_draw_text_in(s, desktop.font, gfx_rect_make(t.x + t.w + 10, t.y - 9, 48, 24), text,
                     GFX_ALIGN_RIGHT, FLAT_TEXT);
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

    if (vol.program_count > 0) {
        int32_t line = p.y + ROWS_TOP;
        gfx_fill_rect(s, gfx_rect_make(p.x + PAD, line, p.w - 2 * PAD, 1),
                      gfx_rgba(255, 255, 255, 0x28));
        for (int i = 0; i < vol.program_count; i++) {
            const struct audio_program *a = &vol.programs[i];
            int32_t y = line + 6 + i * ROW_H;
            gfx_draw_text_in(s, desktop.font_small, gfx_rect_make(p.x + PAD, y + 2, 180, 16),
                             a->name, GFX_ALIGN_LEFT, FLAT_TEXT);
            if (a->flags & AUDIO_PROGRAM_PLAYING)
                gfx_draw_text_in(s, desktop.font_small,
                                 gfx_rect_make(p.x + p.w - PAD - 100, y + 2, 100, 16), "playing",
                                 GFX_ALIGN_RIGHT, FLAT_TEXT_DIM);
            draw_row(s, i);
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

/* The row whose rect (from `rect_of`) holds the point, or -2. */
static int row_at(struct gfx_rect (*rect_of)(int), int32_t x, int32_t y)
{
    for (int row = MASTER; row < vol.program_count; row++)
        if (gfx_rect_contains(rect_of(row), x, y))
            return row;
    return -2;
}

static void toggle_mute(int row)
{
    if (row == MASTER) {
        bool now = !(vol.info.flags & AUDIO_FLAG_MUTED);
        if (audio_set_mute(now) == 0) {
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
    const struct audio_program *p = &vol.programs[row];
    bool now = !(p->flags & AUDIO_PROGRAM_MUTED);
    int v = (int)p->volume;
    set_row_volume(row, !now && v == 0 ? 30 : v, now);
}

static bool volume_pointer(const struct input_event *e)
{
    bool down = (e->changed & BUTTON_LEFT) && (e->buttons & BUTTON_LEFT);
    bool up = (e->changed & BUTTON_LEFT) && !(e->buttons & BUTTON_LEFT);
    if (vol.dragging != -2) {
        if (vol.dragging < vol.program_count)
            slider_to(vol.dragging, e->x);
        if (up) {
            vol.dragging = -2;
            popup.grabbed = false;
            damage(popup.rect);
        }
        return true;
    }
    if (e->wheel != 0) {
        int row = row_at(slider_hit, e->x, e->y);
        if (row >= 0)
            set_row_volume(row, (int)row_volume(row) + e->wheel * 5, false);
        else
            volume_wheel(e->wheel);
        return true;
    }
    int knob = row_at(slider_hit, e->x, e->y);
    int mute = row_at(mute_rect, e->x, e->y);
    if (knob != vol.hover_knob || mute != vol.hover_mute) {
        vol.hover_knob = knob;
        vol.hover_mute = mute;
        damage(popup.rect);
    }
    if (down && knob != -2) {
        vol.dragging = knob;
        popup.grabbed = true;
        slider_to(knob, e->x);
    } else if (up && mute != -2) {
        toggle_mute(mute);
    }
    return true;
}

static bool volume_key(const struct input_event *e)
{
    if (e->action == KEY_ACTION_RELEASE)
        return true;
    switch (e->key) {
    case KEY_RIGHT: case KEY_UP:   set_volume((int)vol.info.volume + 5); break;
    case KEY_LEFT:  case KEY_DOWN: set_volume((int)vol.info.volume - 5); break;
    case KEY_ESCAPE: popup_close(); break;
    default: break;
    }
    return true;
}

static void volume_closed(void)
{
    vol.dragging = -2;
    vol.hover_knob = vol.hover_mute = -2;
    damage(bar_rect());
}

void volume_flyout_toggle(struct gfx_rect anchor)
{
    if (popup.kind == POPUP_VOLUME) {
        popup_close();
        return;
    }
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
        .rect = gfx_rect_make(x, desktop.work.y + 4, FLYOUT_W, flyout_height()),
        .draw = volume_draw,
        .pointer = volume_pointer,
        .key = volume_key,
        .closed = volume_closed,
    };
    popup_open(&p);
    vol.next_poll = desktop.now + POLL_OPEN_MS;
    damage(bar_rect());
}

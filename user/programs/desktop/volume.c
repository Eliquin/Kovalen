/*
 * volume.c - the sound volume, on the panel.
 *
 *   +------------------------------------+
 *   |  Sound              Realtek ALC257 |
 *   |  (<) ======O---------        60 %  |
 *   |  Speaker + Headphones              |
 *   +------------------------------------+
 *
 * A speaker on the panel shows the volume (no waves when muted, one to
 * three as it goes up). A click opens the slider; the wheel over the icon
 * changes the volume by 5 %, and a click on the speaker in the flyout
 * mutes. The kernel keeps the volume (SYS_AUDIO); the desktop only asks
 * every two seconds what it is - `volume 30` in a terminal shows here.
 * Without a sound card there is no icon at all.
 */
#include "desktop.h"

#define POLL_MS   2000
#define FLYOUT_W  316
#define FLYOUT_H  104
#define PAD       16

static struct {
    bool              known;            /* the kernel answered             */
    bool              present;          /* there is a sound device          */
    struct audio_info info;
    uint64_t          next_poll;
    bool              dragging;
    bool              hover_knob, hover_mute;
} vol;

static bool muted(void)
{
    return (vol.info.flags & AUDIO_FLAG_MUTED) != 0 || vol.info.volume == 0;
}

bool volume_icon_shown(void)
{
    return vol.present;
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
    if (changed) {
        damage(bar_rect());
        if (popup.kind == POPUP_VOLUME)
            damage(popup.rect);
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
    vol.next_poll = desktop.now + POLL_MS;
    if (!vol.dragging)
        refresh();
    return POLL_MS;
}

/* A speaker, with 0-3 waves (or a cross when muted). */
void draw_speaker(struct gfx_surface *s, float cx, float cy, uint32_t color)
{
    float x = cx - 5.0f;
    gfx_fill_rect(s, gfx_rect_make((int32_t)(x - 4.0f), (int32_t)(cy - 2.5f), 4, 6), color);
    gfx_draw_line_smooth(s, x, cy - 2.5f, x + 4.0f, cy - 6.5f, 1.6f, color);
    gfx_draw_line_smooth(s, x + 4.0f, cy - 6.5f, x + 4.0f, cy + 6.5f, 1.6f, color);
    gfx_draw_line_smooth(s, x + 4.0f, cy + 6.5f, x, cy + 2.5f, 1.6f, color);
    if (muted()) {
        gfx_draw_line_smooth(s, x + 7.5f, cy - 3.0f, x + 13.5f, cy + 3.0f, 1.6f, color);
        gfx_draw_line_smooth(s, x + 13.5f, cy - 3.0f, x + 7.5f, cy + 3.0f, 1.6f, color);
        return;
    }
    unsigned v = vol.info.volume;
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
    damage(bar_rect());
    if (popup.kind == POPUP_VOLUME)
        damage(popup.rect);
}

/* The wheel over the panel's icon. */
void volume_wheel(int steps)
{
    if (vol.present)
        set_volume((int)vol.info.volume + steps * 5);
}

/* ------------------------------------------------------------- flyout -- */

static struct gfx_rect track_rect(void)
{
    struct gfx_rect p = popup.rect;
    return gfx_rect_make(p.x + PAD + 34, p.y + 52, p.w - 2 * PAD - 34 - 52, 6);
}

static struct gfx_rect mute_rect(void)
{
    struct gfx_rect t = track_rect();
    return gfx_rect_make(popup.rect.x + PAD - 4, t.y - 13, 32, 32);
}

static struct gfx_rect slider_hit(void)
{
    struct gfx_rect t = track_rect();
    return gfx_rect_make(t.x - 10, t.y - 12, t.w + 20, t.h + 24);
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

    struct gfx_rect m = mute_rect();
    if (vol.hover_mute)
        draw_flat_hover(s, m, 16, false);
    draw_speaker(s, (float)m.x + 16.0f, (float)m.y + 16.0f, FLAT_TEXT);

    struct gfx_rect t = track_rect();
    int v = muted() ? 0 : (int)vol.info.volume;
    int32_t fill = (int32_t)((int64_t)v * t.w / 100);
    gfx_fill_round_rect(s, t, 3, gfx_rgba(255, 255, 255, 0x30));
    gfx_fill_round_rect(s, gfx_rect_make(t.x, t.y, fill > 6 ? fill : 6, t.h), 3,
                        muted() ? gfx_rgba(255, 255, 255, 0x60) : ACCENT);
    float kx = (float)(t.x + fill), ky = (float)t.y + 3.0f;
    bool hot = vol.hover_knob || vol.dragging;
    gfx_fill_circle(s, kx, ky + 1.0f, hot ? 9.5f : 8.5f, gfx_rgba(0, 0, 0, 0x50));
    gfx_fill_circle(s, kx, ky, hot ? 9.0f : 8.0f, gfx_rgb(0xF4, 0xF4, 0xF4));
    char text[16];
    if (muted())
        strlcpy(text, "Muted", sizeof text);
    else
        snprintf(text, sizeof text, "%u %%", vol.info.volume);
    gfx_draw_text_in(s, desktop.font, gfx_rect_make(t.x + t.w + 10, t.y - 9, 48, 24), text,
                     GFX_ALIGN_RIGHT, FLAT_TEXT);

    char out[48];
    snprintf(out, sizeof out, "Output: %s", vol.info.output[0] ? vol.info.output : "speakers");
    gfx_draw_text_in(s, desktop.font_small, gfx_rect_make(p.x + PAD, p.y + p.h - 28, p.w - 2 * PAD, 16),
                     out, GFX_ALIGN_LEFT, FLAT_TEXT_DIM);
}

static void slider_to(int32_t x)
{
    struct gfx_rect t = track_rect();
    int32_t at = x - t.x;
    if (at < 0) at = 0;
    if (at > t.w) at = t.w;
    int v = (int)((int64_t)at * 100 / t.w);
    if (v != (int)vol.info.volume || muted())
        set_volume(v);
}

static bool volume_pointer(const struct input_event *e)
{
    bool down = (e->changed & BUTTON_LEFT) && (e->buttons & BUTTON_LEFT);
    bool up = (e->changed & BUTTON_LEFT) && !(e->buttons & BUTTON_LEFT);
    if (vol.dragging) {
        slider_to(e->x);
        if (up) {
            vol.dragging = false;
            popup.grabbed = false;
            damage(popup.rect);
        }
        return true;
    }
    if (e->wheel != 0) {
        volume_wheel(e->wheel);
        return true;
    }
    bool knob = gfx_rect_contains(slider_hit(), e->x, e->y);
    bool mute = gfx_rect_contains(mute_rect(), e->x, e->y);
    if (knob != vol.hover_knob || mute != vol.hover_mute) {
        vol.hover_knob = knob;
        vol.hover_mute = mute;
        damage(popup.rect);
    }
    if (down && knob) {
        vol.dragging = true;
        popup.grabbed = true;
        slider_to(e->x);
    } else if (up && mute) {
        bool now = !(vol.info.flags & AUDIO_FLAG_MUTED);
        if (audio_set_mute(now) == 0) {
            if (now)
                vol.info.flags |= AUDIO_FLAG_MUTED;
            else
                vol.info.flags &= ~AUDIO_FLAG_MUTED;
        }
        if (!now && vol.info.volume == 0)
            set_volume(30);
        damage(popup.rect);
        damage(bar_rect());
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
    vol.dragging = false;
    vol.hover_knob = vol.hover_mute = false;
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
        .rect = gfx_rect_make(x, desktop.work.y + 4, FLYOUT_W, FLYOUT_H),
        .draw = volume_draw,
        .pointer = volume_pointer,
        .key = volume_key,
        .closed = volume_closed,
    };
    popup_open(&p);
    damage(bar_rect());
}

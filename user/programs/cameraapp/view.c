/*
 * view.c - the Camera app's window on the toolkit (kui): what it shows
 * (camapp_view), what each control does (camapp_update) and the picture's
 * painter. cameraapp.h has the picture and the rules; model.c does the
 * work.
 *
 * Every control has a key, so its id is stable for agents and for the
 * self-test. The status line carries the state in words ("Off", "On -
 * Integrated Camera - 1280x720 YUY2, 30.0 fps", "Waiting for your
 * answer ..."); the picture element is named for what it is ("Camera
 * picture, 1280x720" or "No picture: the camera is off") and never gives
 * its pixels to the meaning tree. The big button says what it will do
 * ("Turn camera on" / "Turn camera off"); on is KUI_PERSON_ONLY.
 */
#include "cameraapp.h"
#include "gfx/font.h"

#define BAR_H       64
#define BUTTON_W    200
#define BUTTON_H    40

/* The picture, scaled to fit with its shape kept, on black; or, off, a
 * quiet camera outline and a line of text. */
static void paint_picture(void *user, struct gfx_surface *s, struct gfx_rect r,
                          const struct kui_theme *theme, uint32_t scale)
{
    const struct camapp *c = user;
    bool contrast = kui_theme_is_high_contrast(theme);
    gfx_fill_rect(s, r, contrast ? kui_theme_color(theme, KUI_C_WINDOW)
                                 : gfx_rgb(0x10, 0x10, 0x12));
    if (c->state == CAM_ON && c->have_picture && c->picture.pixels != NULL) {
        struct gfx_rect to = camapp_fit(c->picture.width, c->picture.height, r);
        /* Smooth only when shrinking a lot would sparkle; a webcam picture
         * shown near its size is drawn by the nearest pixel (fast). */
        unsigned flags = to.w * 2 < c->picture.width ? GFX_SCALE_SMOOTH : 0;
        gfx_blit_scaled(s, to, &c->picture, gfx_surface_rect(&c->picture), flags);
        return;
    }
    /* A camera's outline in the middle, in the text's third grey. */
    uint32_t ink = contrast ? kui_theme_color(theme, KUI_C_TEXT)
                            : gfx_rgb(0x6A, 0x6A, 0x70);
    int32_t u = kui_scaled(10, scale);
    int32_t cx = r.x + r.w / 2, cy = r.y + r.h / 2 - 2 * u;
    gfx_draw_round_rect(s, gfx_rect_make(cx - 4 * u, cy - 3 * u, 8 * u, 6 * u), u, 2, ink);
    gfx_draw_circle(s, (float)cx, (float)cy, (float)(18 * u / 10), 2.0f, ink);
    gfx_fill_round_rect(s, gfx_rect_make(cx - 3 * u / 2, cy - 4 * u, 3 * u, u), u / 3, ink);
    if (c->state == CAM_OFF) {
        /* Off: a line through it. */
        for (int t = -1; t <= 1; t++)
            gfx_draw_line(s, cx - 5 * u, cy + 4 * u + t, cx + 5 * u, cy - 4 * u + t, ink);
    }
    const char *words = c->state == CAM_ASKING ? "Waiting for your answer"
                        : c->state == CAM_ON   ? "Starting the camera..."
                                               : "The camera is off";
    const struct gfx_font *font = kui_theme_font(theme, KUI_F_BODY, scale);
    gfx_draw_text_in(s, font, gfx_rect_make(r.x, cy + 5 * u, r.w, 3 * u), words,
                     GFX_ALIGN_CENTER, ink);
}

void camapp_view(kui_ui *ui, const void *state, void *user)
{
    (void)user;
    const struct camapp *c = state;
    static struct kui_painter painter;
    painter.paint = paint_picture;
    painter.user = (void *)c;
    painter.version = c->picture_version * 4 + (uint64_t)c->state;
    char status[200], name[80];
    camapp_status_text(c, status, sizeof status);
    if (c->state == CAM_ON && c->have_picture)
        snprintf(name, sizeof name, "Camera picture, %dx%d", c->picture.width,
                 c->picture.height);
    else
        snprintf(name, sizeof name, "No picture: %s",
                 c->state == CAM_ASKING ? "waiting for your answer"
                 : c->state == CAM_ON   ? "the camera is starting" : "the camera is off");
    bool on = c->state != CAM_OFF;
    kui_column(ui, KUI_KEY("camera"), .width = KUI_GROW, .height = KUI_GROW) {
        if (c->notice[0])
            kui_infobar(ui, kui_key("notice"), c->notice_error ? KUI_C_WARNING : KUI_C_ACCENT,
                        c->notice, MSG_NOTICE_CLOSE);
        kui_custom(ui, KUI_KEY("picture"), .width = KUI_GROW, .height = KUI_GROW,
                   .painter = &painter, .name = name);
        kui_separator(ui);
        kui_row(ui, KUI_KEY("bar"), .width = KUI_GROW, .height = KUI_FIXED(BAR_H), .gap = 16,
                .pad = KUI_EDGES_XY(16, 12), .align_y = KUI_CENTER,
                .background = KUI_TOKEN(KUI_C_TOOLBAR)) {
            kui_button(ui, on ? "Turn camera off" : "Turn camera on", KUI_KEY("toggle"),
                       .msg = MSG_TOGGLE, .variant = on ? KUI_BUTTON_NORMAL : KUI_BUTTON_PRIMARY,
                       .width = KUI_FIXED(BUTTON_W), .height = KUI_FIXED(BUTTON_H),
                       .flags = on ? 0 : KUI_PERSON_ONLY,
                       .tooltip = on ? "Turn the camera off: its light goes off too (Space)"
                                     : "Turn the camera on and see its picture (Space)",
                       .shortcut = KUI_SHORTCUT(0, ' '));
            kui_text(ui, status, KUI_KEY("status"), .width = KUI_GROW, .height = KUI_GROW,
                     .color = KUI_TOKEN(c->state == CAM_ON ? KUI_C_TEXT : KUI_C_TEXT_2));
        }
    }
}

void camapp_update(kui_app *app, void *state, const struct kui_msg *m, void *user)
{
    (void)user;
    struct camapp *c = state;
    switch (m->msg) {
    case MSG_TOGGLE:
        /* On is the person's (the button is KUI_PERSON_ONLY, and checked
         * here again); off is anyone's. */
        if (c->state == CAM_OFF) {
            if (m->source == KUI_SOURCE_PERSON)
                (void)camapp_on(c);
        } else {
            camapp_off(c);
            c->notice[0] = '\0';
        }
        break;
    case MSG_TICK:
        if (m->source == KUI_SOURCE_PROGRAM)
            camapp_tick(c);
        break;
    case MSG_NOTICE_CLOSE:
        c->notice[0] = '\0';
        break;
    case MSG_CLOSE:
        camapp_off(c);
        kui_quit(app, 0);
        break;
    default:
        break;
    }
}

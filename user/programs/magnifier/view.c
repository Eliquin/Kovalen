/*
 * view.c - the Magnifier's window on the toolkit (kui): what it shows
 * (mag_view) and what each control does (mag_update). magnifier.h has
 * the picture and the rules; model.c the state.
 *
 * Every control has a key, so its id is stable for agents and for the
 * self-test, and a name with its value in words ("Zoom, 4x"). Turning
 * the lens on is KUI_PERSON_ONLY, and checked again in mag_update.
 */
#include "magnifier.h"
#include "wm/wm.h"

/* One slider with its label and value above it. */
static void slider(kui_ui *ui, const char *key, const char *label, const char *value,
                   const char *name, int32_t at, int32_t min, int32_t max, int32_t step,
                   uint32_t msg)
{
    kui_column(ui, .key = kui_key(key), .width = KUI_GROW, .gap = 8) {
        kui_row(ui, KUI_KEY("head"), .width = KUI_GROW, .align_y = KUI_CENTER) {
            kui_text(ui, label, KUI_KEY("label"), .width = KUI_GROW);
            kui_text(ui, value, KUI_KEY("value"), .font = KUI_FONT(KUI_F_STRONG));
        }
        kui_slider(ui, .key = kui_key("ctl"), .name = name, .value = at, .min = min, .max = max,
                   .step = step, .msg = msg, .width = KUI_GROW);
    }
}

void mag_view(kui_ui *ui, const void *state, void *user)
{
    (void)user;
    const struct mag *m = state;
    char w[24], h[24], z[16], wn[48], hn[48], zn[32];
    snprintf(w, sizeof w, "%d px", (int)m->width);
    snprintf(h, sizeof h, "%d px", (int)m->height);
    mag_zoom_words(m->zoom_pct, z, sizeof z);
    snprintf(wn, sizeof wn, "Lens width, %d pixels", (int)m->width);
    snprintf(hn, sizeof hn, "Lens height, %d pixels", (int)m->height);
    snprintf(zn, sizeof zn, "Zoom, %s", z);
    bool on = m->want_on;
    kui_column(ui, KUI_KEY("magnifier"), .width = KUI_GROW, .height = KUI_GROW,
               .pad = KUI_EDGES_XY(20, 18), .gap = 16) {
        kui_row(ui, KUI_KEY("top"), .width = KUI_GROW, .align_y = KUI_CENTER) {
            kui_text(ui, mag_title(m), KUI_KEY("title"), .width = KUI_GROW,
                     .font = KUI_FONT(KUI_F_SUBTITLE));
            kui_switch(ui, "", .key = kui_key("switch"), .name = "Magnifier", .checked = on,
                       .msg = MSG_SWITCH, .flags = on ? 0 : KUI_PERSON_ONLY,
                       .tooltip = on ? "Take the lens away (Super+Esc, anywhere)"
                                     : "Show the lens around the pointer");
        }
        kui_separator(ui);
        slider(ui, "width", "Width", w, wn, m->width, KUI_MAG_WIDTH_MIN, KUI_MAG_WIDTH_MAX,
               MAG_SIZE_STEP, MSG_WIDTH);
        slider(ui, "height", "Height", h, hn, m->height, KUI_MAG_HEIGHT_MIN,
               KUI_MAG_HEIGHT_MAX, MAG_SIZE_STEP, MSG_HEIGHT);
        slider(ui, "zoom", "Zoom", z, zn, mag_zoom_index(m->zoom_pct), 0, MAG_ZOOM_STEPS - 1,
               1, MSG_ZOOM);
        /* A refusal or a change takes the hint's place (the window keeps
         * its size; the next change of the switch clears it). */
        if (m->notice[0])
            kui_text(ui, m->notice, KUI_KEY("notice"), .width = KUI_GROW,
                     .font = KUI_FONT(KUI_F_CAPTION), .color = KUI_TOKEN(KUI_C_WARNING),
                     .flags = KUI_WRAP);
        else
            kui_text(ui, "Zoom from 1x to 32x. Anywhere: Super+Plus and Super+Minus zoom, "
                     "Super+Alt+arrows size the lens, Super+Esc turns it off.", KUI_KEY("hint"),
                     .width = KUI_GROW, .font = KUI_FONT(KUI_F_CAPTION),
                     .color = KUI_TOKEN(KUI_C_TEXT_3), .flags = KUI_WRAP);
    }
}

void mag_update(kui_app *app, void *state, const struct kui_msg *msg, void *user)
{
    (void)user;
    struct mag *m = state;
    switch (msg->msg) {
    case MSG_SWITCH:
        /* On is the person's (the switch is KUI_PERSON_ONLY while off,
         * and checked here again); off is anyone's. */
        if (msg->value != 0 && msg->source != KUI_SOURCE_PERSON)
            break;
        mag_set_on(m, msg->value != 0);
        break;
    case MSG_WIDTH:
        mag_set_width(m, msg->value);
        break;
    case MSG_HEIGHT:
        mag_set_height(m, msg->value);
        break;
    case MSG_ZOOM:
        mag_set_zoom_index(m, msg->value);
        break;
    case MSG_LENS:
        if (msg->source == KUI_SOURCE_PROGRAM && msg->what == KUI_WHAT_MAGNIFIER &&
            msg->raw != NULL && msg->raw_size == sizeof(struct wm_magnifier_info)) {
            const struct wm_magnifier_info *i = msg->raw;
            if (i->reason == WM_MAG_PERSON_KEYS)
                mag_person_keys(m, i->on != 0, i->width, i->height, i->zoom_pct);
            else
                mag_answer(m, i->on != 0, i->reason, i->text);
        }
        break;
    case MSG_SAVE:
        if (msg->source == KUI_SOURCE_PERSON)
            break;                      /* the timer's, never a control's */
        m->save_timer = 0;
        mag_keep(m);
        break;
    case MSG_CLOSE:
        kui_quit(app, 0);
        break;
    default:
        break;
    }
    /* Audit 17 L15: changed sizes are kept a moment after the last change
     * (one save for a slider's drag), so a killed Magnifier loses nothing. */
    if (m->dirty && !m->save_failed && m->prefs != NULL && m->save_timer <= 0 &&
        msg->msg != MSG_CLOSE) {
        int id = kui_timer_start(app, MSG_SAVE, MAG_SAVE_DELAY_MS, false);
        if (id > 0)
            m->save_timer = id;
        else
            mag_keep(m);                /* no timer to spare: keep them now */
    }
}

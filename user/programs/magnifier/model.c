/*
 * model.c - the Magnifier's state (magnifier.h): the zoom steps, the
 * settings, what is asked of the desktop and what it answered. No window
 * here: selftest.c drives every function directly.
 */
#include "magnifier.h"
#include "wm/protocol.h"

const uint32_t mag_zoom_steps[MAG_ZOOM_STEPS] = MAG_ZOOM_STEP_LIST;

_Static_assert(KUI_MAG_ZOOM_MIN == 100u && KUI_MAG_ZOOM_MAX == 3200u, "the steps' ends");

static int32_t held(int64_t v, int32_t lo, int32_t hi)
{
    return v < lo ? lo : v > hi ? hi : (int32_t)v;
}

/* To the sliders' step, so a value read back sits on the slider. */
static int32_t stepped(int64_t v, int32_t lo, int32_t hi)
{
    int32_t h = held(v, lo, hi);
    int32_t s = lo + (h - lo + MAG_SIZE_STEP / 2) / MAG_SIZE_STEP * MAG_SIZE_STEP;
    return s > hi ? hi : s;
}

int mag_zoom_index(uint32_t zoom_pct)
{
    int best = 0;
    uint32_t gap = UINT32_MAX;
    for (int i = 0; i < MAG_ZOOM_STEPS; i++) {
        uint32_t d = mag_zoom_steps[i] > zoom_pct ? mag_zoom_steps[i] - zoom_pct
                                                  : zoom_pct - mag_zoom_steps[i];
        if (d < gap) {
            gap = d;
            best = i;
        }
    }
    return best;
}

void mag_zoom_words(uint32_t zoom_pct, char *out, size_t size)
{
    uint32_t whole = zoom_pct / 100, part = zoom_pct % 100;
    if (part == 0)
        snprintf(out, size, "%ux", (unsigned)whole);
    else if (part % 10 == 0)
        snprintf(out, size, "%u.%ux", (unsigned)whole, (unsigned)(part / 10));
    else
        snprintf(out, size, "%u.%02ux", (unsigned)whole, (unsigned)part);
}

void mag_init(struct mag *m, struct settings *prefs)
{
    memset(m, 0, sizeof *m);
    m->width = stepped(settings_get_int(prefs, "lens", "width", MAG_DEFAULT_W),
                       KUI_MAG_WIDTH_MIN, KUI_MAG_WIDTH_MAX);
    m->height = stepped(settings_get_int(prefs, "lens", "height", MAG_DEFAULT_H),
                        KUI_MAG_HEIGHT_MIN, KUI_MAG_HEIGHT_MAX);
    int64_t zoom = settings_get_int(prefs, "lens", "zoom", MAG_DEFAULT_ZOOM);
    m->zoom_pct = mag_zoom_steps[mag_zoom_index(
        (uint32_t)held(zoom, (int32_t)KUI_MAG_ZOOM_MIN, (int32_t)KUI_MAG_ZOOM_MAX))];
    m->want_on = true;                  /* what the app was opened for */
    m->prefs = prefs;
}

int mag_save(struct mag *m, struct settings *prefs)
{
    if (!m->dirty)
        return 0;
    int err = settings_set_int(prefs, "lens", "width", m->width);
    if (err == 0)
        err = settings_set_int(prefs, "lens", "height", m->height);
    if (err == 0)
        err = settings_set_int(prefs, "lens", "zoom", m->zoom_pct);
    if (err == 0)
        err = settings_save(prefs);
    if (err == 0)
        m->dirty = false;
    return err;
}

void mag_keep(struct mag *m)
{
    int err = mag_save(m, m->prefs);
    m->save_failed = err < 0;
    if (err == 0)
        return;
    /* Said once: no new try until the sizes change again (audit 17 review
     * L-2, K1695: a full or read-only /config woke the Magnifier every
     * 1.5 s). A refusal of the lens already said stays first. */
    if (m->notice[0] == '\0') {
        snprintf(m->notice, sizeof m->notice, "The lens's size wasn't kept: %s.",
                 error_name(err));
    } else {
        char both[MAG_NOTICE_MAX];
        int n = snprintf(both, sizeof both, "%s The size wasn't kept: %s.", m->notice,
                         error_name(err));
        if (n > 0 && (size_t)n < sizeof both)
            strlcpy(m->notice, both, sizeof m->notice);
    }
}

const char *mag_title(const struct mag *m)
{
    if (m->want_on && !m->shown && !m->answered)
        return "Turning the lens on...";
    return m->shown ? "Magnifier is on" : "Magnifier is off";
}

void mag_ask(struct mag *m)
{
    if (m->app == NULL)
        return;
    int err = kui_magnify(m->app, m->want_on, m->width, m->height, m->zoom_pct);
    if (err < 0) {
        /* Audit 17 L15: the ask never left, so no answer will come: the
         * switch shows what is true and the reason is said, rather than
         * "Turning the lens on..." for ever. */
        m->answered = true;
        m->want_on = m->shown;
        snprintf(m->notice, sizeof m->notice, "Can't ask for the lens: %s.",
                 error_name(err));
    }
}

void mag_set_on(struct mag *m, bool on)
{
    m->want_on = on;
    m->answered = false;
    m->notice[0] = '\0';
    mag_ask(m);
}

void mag_set_width(struct mag *m, int64_t width)
{
    int32_t w = stepped(width, KUI_MAG_WIDTH_MIN, KUI_MAG_WIDTH_MAX);
    if (w != m->width) {
        m->width = w;
        m->dirty = true;
        m->save_failed = false;         /* a new change: a new try */
        mag_ask(m);
    }
}

void mag_set_height(struct mag *m, int64_t height)
{
    int32_t h = stepped(height, KUI_MAG_HEIGHT_MIN, KUI_MAG_HEIGHT_MAX);
    if (h != m->height) {
        m->height = h;
        m->dirty = true;
        m->save_failed = false;         /* a new change: a new try */
        mag_ask(m);
    }
}

void mag_set_zoom_index(struct mag *m, int64_t index)
{
    uint32_t z = mag_zoom_steps[held(index, 0, MAG_ZOOM_STEPS - 1)];
    if (z != m->zoom_pct) {
        m->zoom_pct = z;
        m->dirty = true;
        m->save_failed = false;         /* a new change: a new try */
        mag_ask(m);
    }
}

void mag_answer(struct mag *m, bool on, uint32_t reason, const char *text)
{
    m->answered = true;
    m->shown = on;
    if (reason == WM_MAG_OK) {
        m->notice[0] = '\0';
        return;
    }
    /* Refused, or taken away: the switch shows what is true, and the
     * reason says why, in the desktop's words. */
    m->want_on = on;
    if (reason == WM_MAG_PERSON_OFF)
        strlcpy(m->notice, "Turned off with Super+Esc.", sizeof m->notice);
    else
        snprintf(m->notice, sizeof m->notice, "Can't show the lens: %s.",
                 text != NULL && text[0] != '\0' ? text : "no reason given");
}

void mag_person_keys(struct mag *m, bool on, int32_t width, int32_t height, uint32_t zoom_pct)
{
    m->answered = true;
    m->shown = on;
    m->notice[0] = '\0';
    int32_t w = stepped(width, KUI_MAG_WIDTH_MIN, KUI_MAG_WIDTH_MAX);
    int32_t h = stepped(height, KUI_MAG_HEIGHT_MIN, KUI_MAG_HEIGHT_MAX);
    uint32_t z = mag_zoom_steps[mag_zoom_index(zoom_pct)];
    if (w != m->width || h != m->height || z != m->zoom_pct) {
        m->width = w;
        m->height = h;
        m->zoom_pct = z;
        m->dirty = true;
        m->save_failed = false;         /* a new change: a new try */
    }
}

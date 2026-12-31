/*
 * battery.c - the battery, the charger, the lid and the power button, as
 * the desktop shows them.
 *
 * The kernel decides; the desktop only shows. Once a second it asks the
 * kernel's power service how things are (SYS_HWINFO's HWINFO_POWER, see
 * abi/hwinfo.h "power"); `generation` tells at a glance whether anything
 * changed, as with the network icon. The kernel makes every decision
 * itself - warn at 10 % and 5 %, shut down at 2 %, the lid, the power
 * button's minute - so killing the desktop stops none of them.
 *
 * THE PANEL (AND THE TASKBAR)
 * With a battery, an icon left of the network (in the Classic layout,
 * left of the taskbar's clock, its flyout above the taskbar): an outline
 * filled to the charge (red at 10 % and below), with a lightning bolt
 * while the charger
 * is plugged in. No battery (a desktop PC, QEMU without the test tables):
 * no icon. A click opens a flyout: the charge, the state and the time
 * left, the charger, the battery's health (wear, cycles), what closing
 * the lid does, and "Power settings..." (Settings > Power).
 *
 * LOW BATTERY
 * `warning_sequence` rises each time the kernel warns or takes a warning
 * back (the charger plugged in). Then:
 *   LOW       a notification "Battery low (10%)" - "Plug in the charger."
 *   VERY_LOW  a notification and a message box that stays until the
 *             charger is plugged in: "Battery very low. Kovalen will shut
 *             down at 2%."
 *   EMPTY     a notification (the kernel is already shutting down; its
 *             shutdown screen says "Battery empty: shutting down...").
 *   NONE      the message box goes.
 *
 * THE POWER BUTTON
 * When the button was pressed the kernel says ASKING and counts down
 * (`button_seconds`). The desktop tells it the question is on the screen
 * (POWER_POLICY_BUTTON_SHOWN) - without that it shuts down after 3 s,
 * which is what happens on the console, at the login screen, or here
 * while the screen is locked (the person at a locked screen can't answer:
 * the button means "off" then). The dialog offers Shut down, Restart and
 * Cancel; Cancel tells the kernel (POWER_POLICY_BUTTON_CANCEL).
 *
 * THE LID
 * [power] lid in desktop.conf: shutdown (the default) or nothing. The
 * desktop hands it to the kernel at the start and whenever it changes
 * (POWER_POLICY_LID); the kernel forgets it when this person logs out.
 *
 * THE POWER MODE
 * [power] profile (saver, balanced - the default -, performance) and
 * [power] saver_on_battery (true by default) are handed to the kernel the
 * same way (POWER_POLICY_CPU_PROFILE, POWER_POLICY_SAVER_ON_BATTERY); it
 * sets the processor's Speed Shift range and energy preference, and
 * switches to Power saver itself when the charger is unplugged. The
 * flyout shows the mode in force with the three to pick from (saved in
 * desktop.conf, as Settings > Power does).
 */
#include "desktop.h"

#define POLL_MS         1000
#define FLYOUT_W        300
#define ROW             22

static struct {
    bool                known;
    struct hwinfo_power p;
    uint64_t            next_poll;
    uint64_t            seen_warning;   /* warning_sequence handled        */
    uint64_t            seen_button;    /* button_sequence answered        */
    uint32_t            kept_box;       /* the "very low" message box      */
    uint32_t            lid_sent;       /* HWINFO_LID_* handed over, +1    */
    uint32_t            profile_sent;   /* HWINFO_PROFILE_* handed over, +1 */
    uint32_t            saver_sent;     /* saver_on_battery handed over, +1 */
    struct gfx_rect     settings_link;  /* in the flyout                   */
    struct gfx_rect     modes[HWINFO_PROFILE_COUNT];    /* in the flyout   */
    int                 mode_hover;     /* -1: none                        */
    bool                link_hover;
} bt;

static struct gfx_rect P;               /* the flyout                      */
static struct gfx_rect anchor_icon;     /* the icon it opened from         */

static bool percent_known(uint32_t tenths)
{
    return tenths != HWINFO_POWER_UNKNOWN && tenths <= 1000;
}

static bool on_ac(void)
{
    return (bt.p.flags & HWINFO_POWER_AC_ONLINE) != 0;
}

bool battery_icon_shown(void)
{
    if (!bt.known || !(bt.p.flags & HWINFO_POWER_SERVICE))
        return false;
    for (uint32_t i = 0; i < bt.p.battery_count && i < HWINFO_BATTERIES_MAX; i++)
        if (bt.p.batteries[i].flags & HWINFO_BAT_PRESENT)
            return true;
    return false;
}

static void format_minutes(char *out, size_t size, uint32_t minutes)
{
    if (minutes == HWINFO_POWER_UNKNOWN)
        strlcpy(out, "", size);
    else if (minutes < 60)
        snprintf(out, size, "%u min", minutes);
    else
        snprintf(out, size, "%u h %02u min", minutes / 60, minutes % 60);
}

static const char *state_name(uint32_t state)
{
    switch (state) {
    case HWINFO_POWER_STATE_DISCHARGING: return "On battery";
    case HWINFO_POWER_STATE_CHARGING:    return "Charging";
    case HWINFO_POWER_STATE_FULL:        return "Fully charged";
    case HWINFO_POWER_STATE_IDLE:        return "Plugged in, not charging";
    default:                             return "No battery";
    }
}

/* "80% - 2 h 05 min left" and the like. */
void battery_summary(char *out, size_t size)
{
    char time[24];
    format_minutes(time, sizeof time, bt.p.minutes);
    if (!percent_known(bt.p.percent)) {
        strlcpy(out, state_name(bt.p.state), size);
        return;
    }
    unsigned pc = (bt.p.percent + 5) / 10;
    if (bt.p.state == HWINFO_POWER_STATE_DISCHARGING && time[0])
        snprintf(out, size, "%u%% - %s left", pc, time);
    else if (bt.p.state == HWINFO_POWER_STATE_CHARGING && time[0])
        snprintf(out, size, "%u%% - full in %s", pc, time);
    else
        snprintf(out, size, "%u%% - %s", pc, state_name(bt.p.state));
}

/* A battery lying down, filled to the charge; a bolt on AC. */
void draw_battery_glyph(struct gfx_surface *s, float cx, float cy, uint32_t color)
{
    int32_t x = (int32_t)cx - 10, y = (int32_t)cy - 6;
    gfx_draw_round_rect(s, gfx_rect_make(x, y, 19, 12), 2, 1, color);
    gfx_fill_rect(s, gfx_rect_make(x + 19, y + 4, 2, 4), color);
    uint32_t pc = percent_known(bt.p.percent) ? bt.p.percent : 0;
    bool low = percent_known(bt.p.percent) && pc <= 100 && !on_ac();
    int32_t fill = (int32_t)((pc * 15u + 999u) / 1000u);
    if (fill < 1 && percent_known(bt.p.percent))
        fill = 1;
    if (fill > 15)
        fill = 15;
    if (fill > 0)
        gfx_fill_rect(s, gfx_rect_make(x + 2, y + 2, fill, 8),
                      low ? gfx_rgb(0xFF, 0x5A, 0x4A) : color);
    if (on_ac()) {
        /* A small bolt over the right end, outlined in the panel's dark. */
        uint32_t dark = gfx_rgb(0x20, 0x20, 0x20);
        float bx = cx + 1.0f, by = cy;
        gfx_draw_line_smooth(s, bx + 2.0f, by - 7.0f, bx - 2.0f, by + 0.5f, 3.2f, dark);
        gfx_draw_line_smooth(s, bx - 2.0f, by + 0.5f, bx + 2.0f, by - 0.5f, 3.2f, dark);
        gfx_draw_line_smooth(s, bx + 2.0f, by - 0.5f, bx - 2.0f, by + 7.0f, 3.2f, dark);
        uint32_t bolt = gfx_rgb(0xFF, 0xD4, 0x4A);
        gfx_draw_line_smooth(s, bx + 2.0f, by - 7.0f, bx - 2.0f, by + 0.5f, 1.6f, bolt);
        gfx_draw_line_smooth(s, bx - 2.0f, by + 0.5f, bx + 2.0f, by - 0.5f, 1.6f, bolt);
        gfx_draw_line_smooth(s, bx + 2.0f, by - 0.5f, bx - 2.0f, by + 7.0f, 1.6f, bolt);
    }
}

/* --------------------------------------------------------- the flyout -- */

static void separator(struct gfx_surface *s, int32_t *y)
{
    if (s != NULL)
        gfx_draw_hline(s, P.x + 14, *y + 4, P.w - 28, look.separator);
    *y += 10;
}

static void row(struct gfx_surface *s, int32_t *y, const char *label, const char *value)
{
    if (s != NULL) {
        gfx_draw_text_in(s, desktop.font, gfx_rect_make(P.x + 18, *y, 110, ROW), label,
                         GFX_ALIGN_LEFT, FLAT_TEXT_DIM);
        gfx_draw_text_in(s, desktop.font, gfx_rect_make(P.x + 128, *y, P.w - 146, ROW), value,
                         GFX_ALIGN_LEFT, FLAT_TEXT);
    }
    *y += ROW;
}

static const char *const mode_names[HWINFO_PROFILE_COUNT] = { "Saver", "Balanced",
                                                               "Performance" };
static const char *const mode_keys[HWINFO_PROFILE_COUNT] = { "saver", "balanced",
                                                              "performance" };

static uint32_t chosen_profile(void)
{
    const char *v = settings_get_string(desktop.settings, "power", "profile", "balanced");
    for (uint32_t i = 0; i < HWINFO_PROFILE_COUNT; i++)
        if (strcmp(v, mode_keys[i]) == 0)
            return i;
    return HWINFO_PROFILE_BALANCED;
}

/* "Power mode: Power saver (on battery)" and the three to pick from. */
static int32_t power_mode_row(struct gfx_surface *s, int32_t y)
{
    bool known = bt.p.h.size >= sizeof bt.p && bt.p.h.version >= 2;
    const struct hwinfo_cpu_power *c = &bt.p.cpu;
    char text[64];
    if (known)
        snprintf(text, sizeof text, "%s%s",
                 c->profile == HWINFO_PROFILE_SAVER ? "Power saver"
                 : c->profile == HWINFO_PROFILE_PERFORMANCE ? "Performance" : "Balanced",
                 c->profile != c->profile_chosen ? " (on battery)" : "");
    else
        strlcpy(text, "unknown", sizeof text);
    row(s, &y, "Power mode", text);
    int32_t x = P.x + 18, w = (P.w - 36 - 8) / HWINFO_PROFILE_COUNT;
    uint32_t chosen = chosen_profile();
    for (uint32_t i = 0; i < HWINFO_PROFILE_COUNT; i++) {
        struct gfx_rect r = gfx_rect_make(x + (int32_t)i * (w + 4), y + 2, w, ROW);
        bt.modes[i] = r;
        if (s == NULL)
            continue;
        bool on = i == chosen;
        uint32_t fill = on ? FLAT_ACCENT : bt.mode_hover == (int)i
                                               ? look.separator
                                               : gfx_rgba(0x80, 0x80, 0x80, 0x28);
        gfx_fill_round_rect(s, r, 6, fill);
        gfx_draw_text_in(s, desktop.font_small, r, mode_names[i], GFX_ALIGN_CENTER,
                         on ? look.on_accent : FLAT_TEXT);
    }
    y += ROW + 8;
    separator(s, &y);
    return y;
}

static int32_t layout(struct gfx_surface *s)
{
    char text[64];
    if (s != NULL) {
        draw_popup_shadow(s, P, 10);
        draw_flyout(s, P, 10);
        draw_battery_glyph(s, (float)P.x + 28.0f, (float)P.y + 26.0f, FLAT_TEXT);
        gfx_draw_text_in(s, desktop.font_bold, gfx_rect_make(P.x + 48, P.y + 10, 220, 20),
                         "Battery", GFX_ALIGN_LEFT, FLAT_TEXT);
        battery_summary(text, sizeof text);
        bool low = percent_known(bt.p.percent) && bt.p.percent <= 100 && !on_ac();
        gfx_draw_text_in(s, desktop.font_small, gfx_rect_make(P.x + 48, P.y + 28, 240, 16), text,
                         GFX_ALIGN_LEFT, low ? (look.dark ? gfx_rgb(0xFF, 0x7A, 0x6A) : look.danger) : FLAT_TEXT_DIM);
    }
    int32_t y = P.y + 52;
    row(s, &y, "State", state_name(bt.p.state));
    if (bt.p.flags & HWINFO_POWER_AC_PRESENT)
        row(s, &y, "Charger", on_ac() ? "Plugged in" : "Not plugged in");
    char time[24];
    format_minutes(time, sizeof time, bt.p.minutes);
    if (time[0])
        row(s, &y, bt.p.state == HWINFO_POWER_STATE_CHARGING ? "Full in" : "Time left", time);
    for (uint32_t i = 0; i < bt.p.battery_count && i < HWINFO_BATTERIES_MAX; i++) {
        const struct hwinfo_battery *b = &bt.p.batteries[i];
        if (!(b->flags & HWINFO_BAT_PRESENT))
            continue;
        separator(s, &y);
        if (bt.p.battery_count > 1) {
            char label[16];
            snprintf(label, sizeof label, "Battery %u", i + 1);
            if (percent_known(b->percent))
                snprintf(text, sizeof text, "%u%%", (b->percent + 5) / 10);
            else
                strlcpy(text, "-", sizeof text);
            row(s, &y, label, text);
        }
        if (b->wear != HWINFO_POWER_UNKNOWN) {
            unsigned health = b->wear >= 1000 ? 0 : (1000 - b->wear + 5) / 10;
            snprintf(text, sizeof text, "%u%% of new%s", health,
                     b->wear > 400 ? " (worn)" : "");
            row(s, &y, "Health", text);
        }
        if (b->full_mwh != HWINFO_POWER_UNKNOWN && b->design_mwh != HWINFO_POWER_UNKNOWN) {
            snprintf(text, sizeof text, "%u.%u / %u.%u Wh", b->full_mwh / 1000,
                     (b->full_mwh % 1000) / 100, b->design_mwh / 1000,
                     (b->design_mwh % 1000) / 100);
            row(s, &y, "Capacity", text);
        }
        if (b->cycles != HWINFO_POWER_UNKNOWN && b->cycles != 0) {
            snprintf(text, sizeof text, "%u", b->cycles);
            row(s, &y, "Cycles", text);
        }
        if (b->model[0]) {
            snprintf(text, sizeof text, "%s%s%s", b->manufacturer,
                     b->manufacturer[0] ? " " : "", b->model);
            row(s, &y, "Model", text);
        }
        if (b->flags & HWINFO_BAT_CRITICAL)
            row(s, &y, "Warning", "The firmware says: critical");
    }
    separator(s, &y);
    y = power_mode_row(s, y);
    if (bt.p.flags & HWINFO_POWER_LID_PRESENT)
        row(s, &y, "Closing the lid",
            bt.p.lid_action == HWINFO_LID_NOTHING ? "Does nothing" : "Shuts down");
    bt.settings_link = gfx_rect_make(P.x + 18, y + 2, 140, ROW);
    if (s != NULL)
        gfx_draw_text_in(s, desktop.font, bt.settings_link, "Power settings...",
                         GFX_ALIGN_LEFT, bt.link_hover ? FLAT_TEXT : FLAT_ACCENT);
    y += ROW + 4;
    return y - P.y + 8;
}

static void battery_flyout_draw(struct gfx_surface *s)
{
    P = popup.rect;
    layout(s);
}

static void flyout_refresh(void)
{
    if (popup.kind != POPUP_BATTERY)
        return;
    damage(popup.rect);
    P = popup.rect;
    int32_t h = layout(NULL);
    if (h != popup.rect.h) {
        popup_resize(bar_flyout_rect(anchor_icon, popup.rect.w, h));
        P = popup.rect;
        layout(NULL);
    }
    damage(popup.rect);
}

static void choose_mode(uint32_t profile)
{
    if (profile >= HWINFO_PROFILE_COUNT || profile == chosen_profile())
        return;
    settings_set_string(desktop.settings, "power", "profile", mode_keys[profile]);
    desk_save_soon();                   /* saving.c: off the screen's path */
    bt.profile_sent = 0;
    battery_settings_changed();         /* to the kernel, now */
    bt.next_poll = 0;
    battery_tick();
    flyout_refresh();
}

static bool battery_flyout_pointer(const struct input_event *e)
{
    bool up = (e->changed & BUTTON_LEFT) && !(e->buttons & BUTTON_LEFT);
    int hover = -1;
    for (uint32_t i = 0; i < HWINFO_PROFILE_COUNT; i++)
        if (gfx_rect_contains(bt.modes[i], e->x, e->y))
            hover = (int)i;
    if (hover != bt.mode_hover) {
        bt.mode_hover = hover;
        damage(popup.rect);
    }
    if (up && hover >= 0) {
        choose_mode((uint32_t)hover);
        return true;
    }
    bool over = gfx_rect_contains(bt.settings_link, e->x, e->y);
    if (over != bt.link_hover) {
        bt.link_hover = over;
        damage(popup.rect);
    }
    if (up && over) {
        popup_close();
        if (program_launch("settings power") < 0)
            notify("Can't open Settings", "Settings didn't start.", "info");
    }
    return true;
}

static bool battery_flyout_key(const struct input_event *e)
{
    if (e->action != KEY_ACTION_RELEASE && e->key == KEY_ESCAPE)
        popup_close();
    return true;
}

static void battery_flyout_closed(void)
{
    bt.link_hover = false;
    bt.mode_hover = -1;
    damage(bar_rect());
}

void battery_flyout_toggle(struct gfx_rect anchor)
{
    if (popup.kind == POPUP_BATTERY) {
        popup_close();
        return;
    }
    bt.next_poll = 0;
    bt.mode_hover = -1;
    anchor_icon = anchor;
    P = bar_flyout_rect(anchor, FLYOUT_W, 100);
    P = bar_flyout_rect(anchor, FLYOUT_W, layout(NULL));    /* now its height is known */
    layout(NULL);                       /* the buttons and the link, where it is */
    struct popup p = {
        .kind = POPUP_BATTERY,
        .rect = P,
        .draw = battery_flyout_draw,
        .pointer = battery_flyout_pointer,
        .key = battery_flyout_key,
        .closed = battery_flyout_closed,
    };
    popup_open(&p);
    damage(bar_rect());
}

/* ------------------------------------------------- warnings, the button -- */

static void warning_changed(void)
{
    char body[96];
    switch (bt.p.warning) {
    case HWINFO_POWER_WARN_LOW:
        snprintf(body, sizeof body, "Battery low (%u%%). Plug in the charger.", bt.p.warn_low);
        notify_open("Battery low", body, "battery", NOTIFY_OPEN_COMMAND, "settings power");
        break;
    case HWINFO_POWER_WARN_VERY_LOW:
        snprintf(body, sizeof body, "Kovalen will shut down at %u%%. Plug in the charger now.",
                 bt.p.shutdown_at);
        notify_open("Battery very low", body, "battery", NOTIFY_OPEN_COMMAND,
                    "settings power");
        if (bt.kept_box != 0 && window_find(bt.kept_box) == NULL)
            bt.kept_box = 0;            /* closed with OK meanwhile */
        if (bt.kept_box == 0) {
            snprintf(body, sizeof body,
                     "Battery very low. Kovalen will shut down at %u%%. Plug in the charger.",
                     bt.p.shutdown_at);
            bt.kept_box = message_box_kept("Battery very low", body, "battery");
        }
        break;
    case HWINFO_POWER_WARN_EMPTY:
        notify("Battery empty", "Shutting down...", "battery");
        break;
    default:                            /* taken back: the charger */
        dialog_close_id(bt.kept_box);
        bt.kept_box = 0;
        break;
    }
}

static void button_tick(void)
{
    if (bt.p.button != HWINFO_POWER_BUTTON_ASKING) {
        if (power_question_open())
            power_question_close();
        return;
    }
    /* A locked screen can't answer: say nothing, and the kernel shuts
     * down after a few seconds, as the button asked. */
    if (lock_requested())
        return;
    if (bt.p.button_sequence != bt.seen_button) {
        /* A new press: show the question, and tell the kernel it is up. */
        bt.seen_button = bt.p.button_sequence;
        power_question_show(bt.p.button_seconds);
        power_policy(POWER_POLICY_BUTTON_SHOWN, 0);
    } else if (power_question_open()) {
        power_question_show(bt.p.button_seconds);   /* the countdown */
    }
}

void battery_settings_changed(void)
{
    const char *lid = settings_get_string(desktop.settings, "power", "lid", "shutdown");
    uint32_t want = strcmp(lid, "nothing") == 0 ? HWINFO_LID_NOTHING : HWINFO_LID_SHUT_DOWN;
    if (bt.lid_sent != want + 1) {
        int err = power_policy(POWER_POLICY_LID, want);
        if (err == 0 || err == -ENODEV || err == -ENOSYS || err == -EINVAL)
            bt.lid_sent = want + 1;     /* done, or nothing to tell */
        else
            printf("desktop: can't hand over the lid setting: %s\n", error_name(err));
    }
    /* The power mode (no AML needed: the kernel takes it on any machine). */
    uint32_t profile = chosen_profile();
    if (bt.profile_sent != profile + 1) {
        int err = power_policy(POWER_POLICY_CPU_PROFILE, profile);
        if (err == 0 || err == -ENOSYS || err == -EINVAL)
            bt.profile_sent = profile + 1;
        else
            printf("desktop: can't hand over the power mode: %s\n", error_name(err));
    }
    uint32_t saver = settings_get_bool(desktop.settings, "power", "saver_on_battery", true) ? 1
                                                                                         : 0;
    if (bt.saver_sent != saver + 1) {
        int err = power_policy(POWER_POLICY_SAVER_ON_BATTERY, saver);
        if (err == 0 || err == -ENOSYS || err == -EINVAL)
            bt.saver_sent = saver + 1;
        else
            printf("desktop: can't hand over saver_on_battery: %s\n", error_name(err));
    }
}

uint64_t battery_tick(void)
{
    if (desktop.now < bt.next_poll)
        return bt.next_poll - desktop.now;
    bt.next_poll = desk_beat_after(POLL_MS);    /* on the desktop's beat */
    if (bt.lid_sent == 0 || bt.profile_sent == 0 || bt.saver_sent == 0)
        battery_settings_changed();
    struct hwinfo_power now;
    if (power_status(&now) < 0)
        return POLL_MS;                 /* an old kernel */
    bool first = !bt.known;
    bool changed = first || now.generation != bt.p.generation;
    bool shown_before = battery_icon_shown();
    bt.p = now;
    bt.known = true;
    if (changed) {
        if (battery_icon_shown() != shown_before)
            panel_settings_changed();   /* the icons move */
        damage(bar_rect());
        flyout_refresh();
    }
    if (first) {
        bt.seen_button = now.button_sequence;
        bt.seen_warning = now.warning_sequence;
        /* Logged in at 4 %: say so now. */
        if (now.warning == HWINFO_POWER_WARN_LOW || now.warning == HWINFO_POWER_WARN_VERY_LOW)
            warning_changed();
        /* A press older than this desktop still waiting: answer it. */
        if (now.button == HWINFO_POWER_BUTTON_ASKING)
            bt.seen_button = now.button_sequence - 1;
    } else if (now.warning_sequence != bt.seen_warning) {
        bt.seen_warning = now.warning_sequence;
        warning_changed();
    }
    button_tick();
    return POLL_MS;
}

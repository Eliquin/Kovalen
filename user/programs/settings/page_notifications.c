/*
 * page_notifications.c - Notifications: Do Not Disturb, how long a toast
 * stays, and a test.
 *
 * A notification (a drive plugged in, `notify` in a terminal, any
 * program's wm_notify) pops up as a TOAST in the corner for a few
 * seconds and is kept in the panel bell's list. The desktop shows them
 * (desktop/notify.c); two of its settings decide how, and this page
 * writes them ([notifications] in desktop.conf; desktop_prefs.h has the
 * rules both programs follow):
 *
 *   do_not_disturb   no toasts: each notification goes quietly into the
 *                    bell's list, whose dot says something came
 *   toast_seconds    how long a toast stays up (4, 6 or 10 seconds here;
 *                    any 4-30 works from `config set`)
 *
 * The desktop reads them again within two seconds, and uses them for
 * the next notification. "Send Test Notification" sends one through the
 * window protocol (wm_notify) - the same way every program does - so it
 * shows exactly what the settings do.
 */
#include "settingsapp.h"
#include "desktop_prefs.h"

enum { ID_DND = 1, ID_DURATION, ID_TEST };

static uint32_t sent;               /* test notifications sent, to number them */

static bool dnd(void)
{
    return settings_get_bool(app.desktop, "notifications", "do_not_disturb", false);
}

static uint32_t toast_seconds(void)
{
    return prefs_toast_seconds(settings_get_int(app.desktop, "notifications", "toast_seconds",
                                                PREFS_TOAST_SECONDS_DEFAULT));
}

static void enter(void)
{
}

static int32_t draw(struct gfx_surface *s, struct gfx_rect area)
{
    int32_t x = area.x, w = area.w, y = area.y;
    bool quiet = dnd();
    bool can_save = app.desktop != NULL;

    y = draw_hero(s, x, y, w, ICON_NOTIFICATIONS,
                  quiet ? "Do Not Disturb is on" : "Notifications are on",
                  quiet ? "New notifications go only into the bell's list on the panel"
                        : "New notifications pop up in the corner of the screen",
                  quiet ? COLOR_WARNING : COLOR_GOOD);
    y += GAP_SECTION - GAP_AFTER_CARD;

    y = draw_heading(s, x, y, w, "Behaviour");
    struct gfx_rect card = gfx_rect_make(x, y, w, 2 * 56);
    draw_card(s, card);
    struct gfx_rect row = gfx_rect_make(x, y, w, 56);
    draw_row(s, gfx_rect_make(x, y, w - 60, 56), "Do Not Disturb",
             "Don't show toasts; keep every notification in the bell's list", NULL);
    anchor_add("Do Not Disturb", row);
    ui_switch(s, x + w - CARD_PAD, y + 28, ID_DND, quiet, can_save);
    y += 56;
    draw_separator(s, x + CARD_PAD, y, w - 2 * CARD_PAD);

    static const char *const labels[PREFS_TOAST_CHOICE_COUNT] = { "4 s", "6 s", "10 s" };
    int choice = choice_index(prefs_toast_choices, PREFS_TOAST_CHOICE_COUNT, toast_seconds());
    int32_t seg_w = segmented_width(labels, PREFS_TOAST_CHOICE_COUNT);
    char detail[64];
    if (choice < 0)
        snprintf(detail, sizeof detail, "Now %u seconds (set elsewhere)", toast_seconds());
    else
        strlcpy(detail, "How long a toast stays in the corner", sizeof detail);
    draw_row(s, gfx_rect_make(x, y, w - seg_w - 20, 56), "Show toasts for", detail, NULL);
    anchor_add("Show toasts for", gfx_rect_make(x, y, w, 56));
    ui_segmented(s, x + w - CARD_PAD, y + 28, ID_DURATION, labels, PREFS_TOAST_CHOICE_COUNT,
                 choice, can_save);
    y += 56 + GAP_AFTER_CARD;
    y = draw_note(s, x, y, w,
                  "A click on a toast sends it away sooner. Opening the bell shows every "
                  "notification, newest first; clicking one there forgets it.") + GAP_SECTION;

    y = draw_heading(s, x, y, w, "Try it");
    int32_t bw = button_width("Send Test Notification");
    ui_button(s, gfx_rect_make(x, y, bw, LOOK_BUTTON_H), ID_TEST, 0, "Send Test Notification",
              BUTTON_NORMAL, !wm_standalone());
    anchor_add("Send Test Notification", gfx_rect_make(x, y, bw, LOOK_BUTTON_H));
    y += LOOK_BUTTON_H + GAP_AFTER_CARD;
    y = draw_note(s, x, y, w,
                  wm_standalone()
                      ? "The desktop is not running, so nothing can show a notification now."
                      : "It is sent the way any program sends one - in a terminal, 'notify' "
                        "does the same. The desktop picks up a changed setting within two "
                        "seconds.");
    return y - area.y;
}

static void send_test(void)
{
    char title[48], body[160];
    sent++;
    snprintf(title, sizeof title, "Test notification %u", sent);
    snprintf(body, sizeof body, "%s Sent from Settings.",
             dnd() ? "Do Not Disturb is on: this one is only in the bell's list."
                   : "It stays for the time you chose.");
    int err = wm_notify(title, body, "settings");
    if (err < 0)
        app_toast(true, "The notification could not be sent: %s.", error_name(err));
    else if (dnd())
        app_toast(false, "Sent. Do Not Disturb is on: look in the bell's list.");
    else
        app_toast(false, "Sent: it shows in the corner of the screen.");
}

static void activate(int id, int value)
{
    switch (id) {
    case ID_DND:
        settings_set_bool(app.desktop, "notifications", "do_not_disturb", !dnd());
        app_save_desktop();
        break;
    case ID_DURATION:
        if (value >= 0 && value < PREFS_TOAST_CHOICE_COUNT &&
            prefs_toast_choices[value] != toast_seconds()) {
            settings_set_int(app.desktop, "notifications", "toast_seconds",
                             prefs_toast_choices[value]);
            app_save_desktop();
        }
        break;
    case ID_TEST:
        send_test();
        break;
    default:
        break;
    }
    app_redraw();
}

const struct page page_notifications = {
    .name = "Notifications",
    .key = "notifications",
    .keywords = "Do Not Disturb|DND=Do Not Disturb|Quiet=Do Not Disturb|"
                "Toasts=Show toasts for|Show toasts for|How long=Show toasts for|"
                "Send Test Notification|Test notification=Send Test Notification|"
                "Bell=Behaviour|Alerts=Behaviour",
    .icon = ICON_NOTIFICATIONS,
    .group_end = true,
    .enter = enter,
    .draw = draw,
    .activate = activate,
};

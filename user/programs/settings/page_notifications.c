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

static void view(kui_ui *ui)
{
    bool quiet = dnd();
    bool can_save = app.desktop != NULL;

    part_hero(ui, ICON_NOTIFICATIONS, quiet ? "Do Not Disturb is on" : "Notifications are on",
              quiet ? "New notifications go only into the bell's list on the panel"
                    : "New notifications pop up in the corner of the screen",
              quiet ? DOT_WARNING : DOT_GOOD);

    part_heading(ui, "Behaviour");
    part_card_open(ui, "behaviour");
    part_switch(ui, "Do Not Disturb",
                "Don't show toasts; keep every notification in the bell's list", ID_DND, quiet,
                can_save);
    part_line(ui);
    static const char *const labels[PREFS_TOAST_CHOICE_COUNT] = { "4 s", "6 s", "10 s" };
    int choice = choice_index(prefs_toast_choices, PREFS_TOAST_CHOICE_COUNT, toast_seconds());
    char detail[64];
    if (choice < 0)
        snprintf(detail, sizeof detail, "Now %u seconds (set elsewhere)", toast_seconds());
    else
        strlcpy(detail, "How long a toast stays in the corner", sizeof detail);
    part_choices(ui, "Show toasts for", detail, ID_DURATION, labels, PREFS_TOAST_CHOICE_COUNT,
                 choice, can_save);
    part_close(ui);
    part_note(ui, "A click on a toast sends it away sooner. Opening the bell shows every "
                  "notification, newest first; clicking one there forgets it.");

    part_heading(ui, "Try it");
    part_card_open(ui, "try");
    part_action(ui, "Send Test Notification",
                wm_standalone() ? "The desktop is not running, so nothing can show one now"
                                : "Sent the way any program sends one ('notify' in a terminal)",
                "Send", ID_TEST, 0, PART_NORMAL, !wm_standalone());
    part_close(ui);
    part_note(ui, "The desktop picks up a changed setting within two seconds.");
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

static void update(int id, int choice, const struct kui_msg *m)
{
    switch (id) {
    case ID_DND:
        if ((m->value != 0) != dnd()) {
            settings_set_bool(app.desktop, "notifications", "do_not_disturb", m->value != 0);
            app_save_desktop();
        }
        break;
    case ID_DURATION:
        if (choice >= 0 && choice < PREFS_TOAST_CHOICE_COUNT &&
            prefs_toast_choices[choice] != toast_seconds()) {
            settings_set_int(app.desktop, "notifications", "toast_seconds",
                             prefs_toast_choices[choice]);
            app_save_desktop();
        }
        break;
    case ID_TEST:
        send_test();
        break;
    default:
        break;
    }
}

const struct page page_notifications = {
    .name = "Notifications",
    .key = "notifications",
    .keywords = "Do Not Disturb|DND=Do Not Disturb|Quiet=Do Not Disturb|"
                "Toasts=Show toasts for|Show toasts for|How long=Show toasts for|"
                "Send Test Notification|Test notification=Send Test Notification|"
                "Bell=Behaviour|Alerts=Behaviour",
    .icon = ICON_NOTIFICATIONS,
    .view = view,
    .update = update,
};

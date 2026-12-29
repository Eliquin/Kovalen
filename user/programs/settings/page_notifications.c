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
 *
 * APPS (notify_rules.h). Every program that has sent a notification is
 * listed - from the desktop's record, newest first, with how many were
 * shown and how many dropped - each with a switch: off, the desktop drops
 * its notifications (and counts them). A program is named by the subject
 * the kernel checked (an installed app by its manifest), through the app
 * catalog's naming rules, so a program can't pass for another here
 * either. An app appears after its first notification, as in Windows'
 * list; one switched off stays listed even if the record let it go. The
 * switches are the person's (KUI_PERSON_ONLY): an agent could otherwise
 * silence the very app that would tell the person what it is doing
 * (docs/AI.md 3.1).
 */
#include "settingsapp.h"
#include "desktop_prefs.h"
#include "app_catalog.h"
#include "notify_rules.h"

enum { ID_DND = 1, ID_DURATION, ID_TEST, ID_APP };

#define REFRESH_MS 2000

static struct {
    struct settings     *switches;      /* NOTIFY_DOMAIN: ours to write       */
    struct settings     *record;        /* NOTIFY_RECORD_DOMAIN: the desktop's */
    bool                 opened;
    struct notify_record rec;           /* the senders shown, newest first    */
    struct app_catalog   catalog;
    uint64_t             read_at;
    char                 folder[FILE_PATH_MAX];   /* the self-test's; "" /config */
} na;

static void open_files(void)
{
    if (na.opened)
        return;
    na.opened = true;
    if (na.folder[0] != '\0') {
        na.switches = settings_open_in(na.folder, NOTIFY_DOMAIN);
        na.record = settings_open_in(na.folder, NOTIFY_RECORD_DOMAIN);
    } else if (app_headless()) {
        /* a reference picture: the same whatever this machine recorded */
    } else {
        na.switches = settings_open(NOTIFY_DOMAIN);
        na.record = settings_open(NOTIFY_RECORD_DOMAIN);
    }
    app_catalog_init(&na.catalog);
}

/* The record again, and the switches: a sender switched off that the
 * record has let go is put back (no counts), so it can be switched on
 * again - Settings keeps each switched-off subject's name beside its
 * switch ([names] KEY = "the subject"; the desktop reads only [apps]). */
struct off_keys {
    char     key[NOTIFY_SENDERS_MAX][NOTIFY_KEY_SIZE];
    uint32_t count;
};

static void collect_off(void *context, const char *section, const char *key, const char *text,
                        enum settings_type type, enum settings_source source)
{
    (void)text;
    (void)type;
    (void)source;
    struct off_keys *k = context;
    if (strcmp(section, "names") == 0 && notify_key_ok(key) && k->count < NOTIFY_SENDERS_MAX)
        memcpy(k->key[k->count++], key, NOTIFY_KEY_SIZE);
}

static void put_back_off(void)
{
    static struct off_keys k;
    k.count = 0;
    settings_each(na.switches, collect_off, &k);
    for (uint32_t i = 0; i < k.count; i++) {
        if (settings_get_bool(na.switches, NOTIFY_SECTION_APPS, k.key[i], true))
            continue;                   /* on: nothing to keep in view */
        const char *subject = settings_get_string(na.switches, "names", k.key[i], "");
        if (notify_record_find(&na.rec, subject) == NULL &&
            na.rec.count < NOTIFY_SENDERS_MAX)
            (void)notify_record_put(&na.rec, subject, k.key[i], 0, 0, 0);  /* checked there */
    }
}

static void read_senders(void)
{
    open_files();
    if (na.record != NULL)
        (void)settings_refresh(na.record);
    if (na.switches != NULL)
        (void)settings_refresh(na.switches);
    notify_record_load(na.record, &na.rec);
    if (na.switches != NULL)
        put_back_off();
    notify_record_sort(&na.rec);
    (void)app_catalog_refresh(&na.catalog);
    na.read_at = uptime_ms();
}

static void enter(void)
{
    read_senders();
}

static bool tick(void)
{
    if (uptime_ms() - na.read_at < REFRESH_MS)
        return false;
    uint32_t before = na.rec.count;
    uint64_t sum = 0;
    for (uint32_t i = 0; i < na.rec.count; i++)
        sum += na.rec.senders[i].shown * 3 + na.rec.senders[i].dropped + (uint64_t)na.rec.senders[i].last;
    read_senders();
    uint64_t now = 0;
    for (uint32_t i = 0; i < na.rec.count; i++)
        now += na.rec.senders[i].shown * 3 + na.rec.senders[i].dropped + (uint64_t)na.rec.senders[i].last;
    return before != na.rec.count || sum != now;
}

void notifications_page_use(const char *folder)
{
    settings_close(na.switches);
    settings_close(na.record);
    memset(&na, 0, sizeof na);
    if (folder != NULL)
        strlcpy(na.folder, folder, sizeof na.folder);
}

int notifications_page_senders(void)
{
    return (int)na.rec.count;
}

static void view_apps(kui_ui *ui)
{
    part_heading(ui, "Apps");
    part_card_open_flags(ui, "apps", KUI_PERSON_ONLY);
    if (na.rec.count == 0)
        part_value(ui, "No app has sent a notification yet",
                   "An app appears here after its first one", NULL);
    for (uint32_t i = 0; i < na.rec.count; i++) {
        const struct notify_sender *s = &na.rec.senders[i];
        char name[64], detail[160], counts[64] = "";
        app_catalog_subject_name(&na.catalog, s->subject, name, sizeof name);
        if (s->shown > 0 || s->dropped > 0)
            snprintf(counts, sizeof counts, "%llu shown, %llu blocked. ",
                     (unsigned long long)s->shown, (unsigned long long)s->dropped);
        const char *kind = strncmp(s->subject, "app:", 4) == 0   ? "An installed app"
                         : strncmp(s->subject, "bin:", 4) == 0 ? "Part of Kovalen"
                                                                 : s->subject + 5;
        snprintf(detail, sizeof detail, "%s%s", counts, kind);
        if (i > 0)
            part_line(ui);
        part_switch(ui, name, detail, ID_APP + (int)i,
                    notify_app_allowed(na.switches, s->subject), na.switches != NULL);
    }
    part_close(ui);
    part_note(ui, "Off: the app's notifications are not shown or kept in the bell's list; "
                  "they are counted as blocked. Kovalen's own (drives, the battery) always show.");
}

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
    view_apps(ui);
}

static void switch_app(int i, bool on)
{
    if (i < 0 || (uint32_t)i >= na.rec.count || na.switches == NULL)
        return;
    const struct notify_sender *s = &na.rec.senders[i];
    if (notify_app_allowed(na.switches, s->subject) == on)
        return;
    /* on is the default: a switch back on removes the line */
    int err;
    if (on) {
        err = settings_remove(na.switches, NOTIFY_SECTION_APPS, s->key);
        if (err == 0)
            err = settings_remove(na.switches, "names", s->key);
    } else {
        err = settings_set_bool(na.switches, NOTIFY_SECTION_APPS, s->key, false);
        if (err == 0)
            err = settings_set_string(na.switches, "names", s->key, s->subject);
    }
    if (err == 0)
        err = settings_save(na.switches);
    if (err < 0) {
        settings_refresh(na.switches);
        app_toast(true, "The setting could not be saved: %s.", error_name(err));
    }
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
        if (id >= ID_APP && id < ID_APP + NOTIFY_SENDERS_MAX)
            switch_app(id - ID_APP, m != NULL ? m->value != 0 : choice != 0);
        break;
    }
}

const struct page page_notifications = {
    .name = "Notifications",
    .key = "notifications",
    .keywords = "Do Not Disturb|DND=Do Not Disturb|Quiet=Do Not Disturb|"
                "Toasts=Show toasts for|Show toasts for|How long=Show toasts for|"
                "Send Test Notification|Test notification=Send Test Notification|"
                "Bell=Behaviour|Alerts=Behaviour|Apps|Block an app=Apps|"
                "Per app=Apps",
    .icon = ICON_NOTIFICATIONS,
    .enter = enter,
    .view = view,
    .update = update,
    .tick = tick,
};

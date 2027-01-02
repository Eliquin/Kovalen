/*
 * page_notifications.c - Notifications: Do Not Disturb, the pop-ups
 * (K1310: on or off, where, how far from the panel, how long), and a test.
 *
 * A notification (the battery, Transfers, `notify` in a terminal, any
 * program's wm_notify) pops up as an ISLAND (docs/NOTIFICATIONS.md) and is
 * kept in the panel bell's list. The desktop shows them (desktop/
 * notify.c); its settings decide how, and this page writes them
 * ([notifications] in desktop.conf; desktop_prefs.h has the rules both
 * programs follow):
 *
 *   do_not_disturb      no pop-ups: each notification goes quietly into
 *                       the bell's list, whose dot says something came
 *   popups              pop-ups at all (off: the bell's list only)
 *   popup_position      follow the panel (or the taskbar), or the top or
 *                       the bottom at the left, centre or right: two rows
 *                       here, "Position" and "Alignment" (the second only
 *                       for top or bottom)
 *   popup_distance      0-48 px from the panel
 *   toast_seconds       how long a pop-up stays (4, 6, 10 or 30 seconds
 *                       here; any 4-30 works from `config set`)
 *   toast_until_closed  "Until I close it" instead of the seconds
 *   media_island        "Show what is playing" (K1310 step 3): the media
 *                       island while music plays (on by default; the
 *                       media keys work either way)
 *
 * The privacy island (who uses the microphone or the camera) is not a
 * notification: none of these hide it, and the page says so.
 *
 * The desktop reads them again within two seconds; the place and the
 * pop-up switch count at once, the time and Do Not Disturb from the next
 * notification. "Send Test Notification" sends one through the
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
 * (docs/AI.md 3.1). So are Do Not Disturb and the Pop-ups card (audit
 * 17, M2): they silence every app at once. An agent reads them all in
 * the meaning tree; only "Send Test Notification" is open to it.
 *
 * BREAKING THROUGH (K1320). Under each app that may notify, a second
 * switch, off by default: "Urgent ones during Do Not Disturb" - its urgent
 * live islands (a call, an alarm) pop up even then ([urgent] KEY = true in
 * the same file; notify_rules.h). Never an agent's program, never with
 * pop-ups off, never an ordinary notification. An app let through stays
 * listed, like one switched off, after the record let it go, so no grant
 * is ever out of the person's sight. The person's alone, too.
 */
#include "settingsapp.h"
#include "desktop_prefs.h"
#include "app_catalog.h"
#include "notify_rules.h"

enum { ID_DND = 1, ID_DURATION, ID_TEST, ID_APP };
/* each app's "urgent ones break through" switch (K1320), past the apps' */
enum { ID_URGENT = ID_APP + NOTIFY_SENDERS_MAX };
/* the pop-ups' rows, past the apps' range (ID_URGENT + NOTIFY_SENDERS_MAX) */
enum { ID_POPUPS = 200, ID_EDGE, ID_ALIGN, ID_DISTANCE, ID_MEDIA };
_Static_assert(ID_URGENT + NOTIFY_SENDERS_MAX < ID_POPUPS && ID_MEDIA <= PAGE_ID_MAX,
               "the pop-ups' ids are their own");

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
        if (settings_get_bool(na.switches, NOTIFY_SECTION_APPS, k.key[i], true) &&
            !settings_get_bool(na.switches, NOTIFY_SECTION_URGENT, k.key[i], false))
            continue;                   /* the defaults: nothing to keep in view */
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
        bool allowed = notify_app_allowed(na.switches, s->subject);
        part_switch(ui, name, detail, ID_APP + (int)i, allowed, na.switches != NULL);
        if (allowed) {                  /* K1320 */
            char urgent[112];
            snprintf(urgent, sizeof urgent, "Urgent ones from %s during Do Not Disturb", name);
            part_switch(ui, urgent, "Its calls and alarms still pop up (an agent's never do)",
                        ID_URGENT + (int)i,
                        notify_app_breaks_through(na.switches, s->subject),
                        na.switches != NULL);
        }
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

static bool popups(void)
{
    return settings_get_bool(app.desktop, "notifications", "popups", true);
}

static bool media_island(void)
{
    return settings_get_bool(app.desktop, "notifications", "media_island", true);
}

static bool until_closed(void)
{
    return settings_get_bool(app.desktop, "notifications", "toast_until_closed", false);
}

static enum prefs_popup_position position(void)
{
    return prefs_popup_position(
        settings_get_string(app.desktop, "notifications", "popup_position", "taskbar"));
}

static uint32_t distance(void)
{
    return prefs_popup_distance(settings_get_int(app.desktop, "notifications", "popup_distance",
                                                 PREFS_POPUP_DISTANCE_DEFAULT));
}

/* The position as the two rows show it: the edge (0 follow, 1 top,
 * 2 bottom) and the alignment (0 left, 1 centre, 2 right). */
static void position_rows(enum prefs_popup_position p, int *edge, int *align)
{
    static const int8_t e[PREFS_POPUP_POSITIONS] = { 0, 1, 1, 1, 2, 2, 2 };
    static const int8_t a[PREFS_POPUP_POSITIONS] = { 1, 1, 0, 2, 1, 0, 2 };
    *edge = e[p];
    *align = a[p];
}

static enum prefs_popup_position position_of(int edge, int align)
{
    static const enum prefs_popup_position top[3] = { PREFS_POPUP_TOP_LEFT, PREFS_POPUP_TOP_CENTER,
                                                      PREFS_POPUP_TOP_RIGHT };
    static const enum prefs_popup_position bottom[3] = {
        PREFS_POPUP_BOTTOM_LEFT, PREFS_POPUP_BOTTOM_CENTER, PREFS_POPUP_BOTTOM_RIGHT };
    if (align < 0 || align > 2)
        align = 1;
    return edge == 1 ? top[align] : edge == 2 ? bottom[align] : PREFS_POPUP_FOLLOW;
}

static void set_position(enum prefs_popup_position p)
{
    if (p == position())
        return;
    settings_set_string(app.desktop, "notifications", "popup_position",
                        prefs_popup_position_names[p]);
    app_save_desktop();
}

static void view_popups(kui_ui *ui, bool can_save)
{
    bool on = popups();
    part_heading(ui, "Pop-ups");
    part_card_open_flags(ui, "popups", KUI_PERSON_ONLY);
    part_switch(ui, "Show pop-up notifications",
                "Off: notifications go only into the bell's list", ID_POPUPS, on, can_save);
    part_line(ui);
    int edge, align;
    position_rows(position(), &edge, &align);
    static const char *const edges[3] = { "Follow the panel", "Top", "Bottom" };
    part_choices(ui, "Position",
                 edge == 0 ? "Where the panel or the taskbar is: from under it, or beside it"
                           : "From this edge of the screen", ID_EDGE, edges, 3, edge,
                 can_save && on);
    part_line(ui);
    static const char *const aligns[3] = { "Left", "Centre", "Right" };
    part_choices(ui, "Alignment", edge == 0 ? "Centred (beside a side panel: at its top)"
                                            : "Along that edge", ID_ALIGN, aligns, 3,
                 edge == 0 ? 1 : align, can_save && on && edge != 0);
    part_line(ui);
    char detail[64];
    snprintf(detail, sizeof detail, "%u px from the panel or the screen's edge", distance());
    part_slider(ui, "Distance from the panel", detail, ID_DISTANCE, (int32_t)distance(), 0,
                (int32_t)PREFS_POPUP_DISTANCE_MAX, 1, can_save && on);
    part_line(ui);
    static const char *const labels[PREFS_TOAST_CHOICE_COUNT + 1] = { "4 s", "6 s", "10 s",
                                                                      "30 s", "Until I close it" };
    int choice = until_closed() ? PREFS_TOAST_CHOICE_COUNT
                                : choice_index(prefs_toast_choices, PREFS_TOAST_CHOICE_COUNT,
                                               toast_seconds());
    if (choice < 0)
        snprintf(detail, sizeof detail, "Now %u seconds (set elsewhere)", toast_seconds());
    else
        strlcpy(detail, "The pointer over a pop-up holds it", sizeof detail);
    part_choices(ui, "How long a pop-up stays", detail, ID_DURATION, labels,
                 PREFS_TOAST_CHOICE_COUNT + 1, choice, can_save && on);
    part_line(ui);
    /* not a pop-up: its own switch, whatever the one above says */
    part_switch(ui, "Show what is playing",
                "An island while music plays: the pointer over it opens its controls",
                ID_MEDIA, media_island(), can_save);
    part_close(ui);
    part_note(ui, "X closes a pop-up; a double-click opens the app that sent it. The bell "
                  "keeps every notification, newest first; clicking one there forgets it. "
                  "The microphone and camera island always shows, whatever is chosen here.");
}

static void view(kui_ui *ui)
{
    bool quiet = dnd();
    bool can_save = app.desktop != NULL;
    bool shown = popups() && !quiet;

    part_hero(ui, ICON_NOTIFICATIONS, quiet ? "Do Not Disturb is on" : "Notifications are on",
              shown ? "New notifications pop up, and stay in the bell's list on the panel"
                    : "New notifications go only into the bell's list on the panel",
              quiet ? DOT_WARNING : DOT_GOOD);

    part_heading(ui, "Behaviour");
    part_card_open_flags(ui, "behaviour", KUI_PERSON_ONLY);
    part_switch(ui, "Do Not Disturb",
                "Don't pop up; keep every notification in the bell's list", ID_DND, quiet,
                can_save);
    part_close(ui);
    view_popups(ui, can_save);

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
        if (err == 0 && !notify_app_breaks_through(na.switches, s->subject))
            err = settings_remove(na.switches, "names", s->key);
    } else {
        err = settings_set_bool(na.switches, NOTIFY_SECTION_APPS, s->key, false);
        if (err == 0)
            err = settings_set_string(na.switches, "names", s->key, s->subject);
    }
    if (err == 0)
        err = settings_save(na.switches);
    if (err < 0) {
        (void)settings_discard(na.switches);    /* the file's, not the lost change */
        app_toast(true, "The setting could not be saved: %s.", error_name(err));
    }
}

/* K1320: app i's urgent islands through Do Not Disturb, or not. The
 * subject's name is kept beside it ([names]) while either switch differs
 * from its default, so the app stays listed. */
static void switch_urgent(int i, bool on)
{
    if (i < 0 || (uint32_t)i >= na.rec.count || na.switches == NULL)
        return;
    const struct notify_sender *s = &na.rec.senders[i];
    if (notify_app_breaks_through(na.switches, s->subject) == on)
        return;
    int err;
    if (on) {
        err = settings_set_bool(na.switches, NOTIFY_SECTION_URGENT, s->key, true);
        if (err == 0)
            err = settings_set_string(na.switches, "names", s->key, s->subject);
    } else {
        err = settings_remove(na.switches, NOTIFY_SECTION_URGENT, s->key);
        if (err == 0 && notify_app_allowed(na.switches, s->subject))
            err = settings_remove(na.switches, "names", s->key);
    }
    if (err == 0)
        err = settings_save(na.switches);
    if (err < 0) {
        (void)settings_discard(na.switches);    /* the file's, not the lost change */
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
             : !popups() ? "Pop-ups are off: this one is only in the bell's list."
                         : "It stays for the time you chose.");
    int err = wm_notify(title, body, "settings");
    if (err < 0)
        app_toast(true, "The notification could not be sent: %s.", error_name(err));
    else if (dnd())
        app_toast(false, "Sent. Do Not Disturb is on: look in the bell's list.");
    else if (!popups())
        app_toast(false, "Sent. Pop-ups are off: look in the bell's list.");
    else
        app_toast(false, "Sent: it pops up as the others do.");
}

static void update(int id, int choice, const struct kui_msg *m)
{
    /* Everything but the test is the person's (audit 17, M2): kui
     * refuses an agent's press first; this is the second lock. */
    if (id != ID_TEST && app_refuse_agent(m, "how notifications reach you"))
        return;
    switch (id) {
    case ID_DND:
        if ((m->value != 0) != dnd()) {
            settings_set_bool(app.desktop, "notifications", "do_not_disturb", m->value != 0);
            app_save_desktop();
        }
        break;
    case ID_DURATION:
        if (choice == PREFS_TOAST_CHOICE_COUNT && !until_closed()) {
            settings_set_bool(app.desktop, "notifications", "toast_until_closed", true);
            app_save_desktop();
        } else if (choice >= 0 && choice < PREFS_TOAST_CHOICE_COUNT &&
                   (prefs_toast_choices[choice] != toast_seconds() || until_closed())) {
            settings_set_int(app.desktop, "notifications", "toast_seconds",
                             prefs_toast_choices[choice]);
            settings_set_bool(app.desktop, "notifications", "toast_until_closed", false);
            app_save_desktop();
        }
        break;
    case ID_POPUPS:
        if (m != NULL && (m->value != 0) != popups()) {
            settings_set_bool(app.desktop, "notifications", "popups", m->value != 0);
            app_save_desktop();
        }
        break;
    case ID_MEDIA:
        if (m != NULL && (m->value != 0) != media_island()) {
            settings_set_bool(app.desktop, "notifications", "media_island", m->value != 0);
            app_save_desktop();
        }
        break;
    case ID_EDGE: {
        int edge, align;
        position_rows(position(), &edge, &align);
        if (choice >= 0 && choice <= 2)
            set_position(position_of(choice, align));
        break;
    }
    case ID_ALIGN: {
        int edge, align;
        position_rows(position(), &edge, &align);
        if (edge != 0 && choice >= 0 && choice <= 2)
            set_position(position_of(edge, choice));
        break;
    }
    case ID_DISTANCE:
        if (m != NULL && m->value >= 0 && m->value <= (int32_t)PREFS_POPUP_DISTANCE_MAX &&
            (uint32_t)m->value != distance()) {
            settings_set_int(app.desktop, "notifications", "popup_distance", m->value);
            app_save_desktop();
        }
        break;
    case ID_TEST:
        send_test();
        break;
    default:
        if (id >= ID_APP && id < ID_APP + NOTIFY_SENDERS_MAX)
            switch_app(id - ID_APP, m != NULL ? m->value != 0 : choice != 0);
        else if (id >= ID_URGENT && id < ID_URGENT + NOTIFY_SENDERS_MAX)
            switch_urgent(id - ID_URGENT, m != NULL ? m->value != 0 : choice != 0);
        break;
    }
}

const struct page page_notifications = {
    .name = "Notifications",
    .key = "notifications",
    .keywords = "Do Not Disturb|DND=Do Not Disturb|Quiet=Do Not Disturb|"
                "Pop-ups|Popups=Pop-ups|Toasts=Pop-ups|Islands=Pop-ups|"
                "Show pop-up notifications|Position|Alignment|Distance from the panel|"
                "How long a pop-up stays|How long=How long a pop-up stays|"
                "Show what is playing|Now playing=Show what is playing|"
                "Music island=Show what is playing|Media=Show what is playing|"
                "Until I close it=How long a pop-up stays|"
                "Send Test Notification|Test notification=Send Test Notification|"
                "Bell=Behaviour|Alerts=Behaviour|Apps|Block an app=Apps|"
                "Per app=Apps|Break through=Apps|Urgent=Apps",
    .icon = ICON_NOTIFICATIONS,
    .enter = enter,
    .view = view,
    .update = update,
    .tick = tick,
};

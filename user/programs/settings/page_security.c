/*
 * page_security.c - Security: where programs may start from, the
 * protected security service, and (for root) the security log.
 *
 * WHERE IT COMES FROM (SYS_SECURITY, abi/security.h; user/include/security.h)
 *   SECURITY_STATUS     the service (running, restarts, given up), whether
 *                       execution control is on (execpolicy=off turns it
 *                       off), where the account store is kept, how many
 *                       programs were refused, whether root still has the
 *                       built-in password
 *   SECURITY_PLACES     the places root allowed besides /bin, each with the
 *                       disk (and the volume's serial number) it is on
 *   SECURITY_DISALLOW   root's "Remove" on a place
 *   SECURITY_EVENTS     root: the newest lines of the security log
 * Allowing a NEW place stays with the `security` tool in the Terminal
 * ("security allow /disk/apps"): it is rare, and a path typed by hand is
 * what the command line is for. The page says so.
 *
 * Everyone may look at the status and the places; the kernel answers
 * -EPERM to anyone but root for DISALLOW and EVENTS, and the page greys
 * those out for others.
 */
#include "settingsapp.h"
#include "security.h"

enum { ID_REMOVE = 1 };

#define EVENTS_SHOWN 8

static struct security_status status;
static bool have_status;
static struct security_place places[SECURITY_PLACES_MAX];
static int place_count;
static struct security_event events[EVENTS_SHOWN];
static int event_count;
static bool root;
static char error[120];

static void read_all(void)
{
    struct account_entry me;
    root = identity(&me) == 0 && me.uid == 0;
    have_status = security_status(&status) == 0;
    if (!have_status)
        memset(&status, 0, sizeof status);
    status.store[sizeof status.store - 1] = '\0';
    long n = security_places(places, SECURITY_PLACES_MAX);
    place_count = n < 0 ? 0 : n > SECURITY_PLACES_MAX ? SECURITY_PLACES_MAX : (int)n;
    for (int i = 0; i < place_count; i++) {
        places[i].path[sizeof places[i].path - 1] = '\0';
        places[i].device[sizeof places[i].device - 1] = '\0';
    }
    event_count = 0;
    if (root && status.last_event > 0) {
        /* The newest EVENTS_SHOWN: ask from just before them. */
        uint64_t after = status.last_event > EVENTS_SHOWN ? status.last_event - EVENTS_SHOWN : 0;
        long e = security_events(events, EVENTS_SHOWN, after);
        event_count = e < 0 ? 0 : e > EVENTS_SHOWN ? EVENTS_SHOWN : (int)e;
        for (int i = 0; i < event_count; i++) {
            events[i].subject[sizeof events[i].subject - 1] = '\0';
            events[i].detail[sizeof events[i].detail - 1] = '\0';
        }
    }
}

static void enter(void)
{
    error[0] = '\0';
    read_all();
}

static bool tick(void)
{
    struct security_status before = status;
    int before_places = place_count;
    read_all();
    return before.flags != status.flags || before.places != status.places ||
           before.last_event != status.last_event || before.service_pid != status.service_pid ||
           before_places != place_count;
}

static const char *event_name(uint32_t kind)
{
    switch (kind) {
    case SECURITY_EVENT_LOGIN_OK:         return "Logged in";
    case SECURITY_EVENT_LOGIN_FAILED:     return "Wrong password";
    case SECURITY_EVENT_LOGIN_DELAYED:    return "Tried too soon";
    case SECURITY_EVENT_PASSWORD_CHANGED: return "Password changed";
    case SECURITY_EVENT_EXEC_REFUSED:     return "Program refused";
    case SECURITY_EVENT_POLICY_CHANGED:   return "Places changed";
    case SECURITY_EVENT_STORE_REFUSED:    return "Change refused";
    case SECURITY_EVENT_SERVICE:          return "Security service";
    case SECURITY_EVENT_RECOVERY:         return "Recovery start";
    case SECURITY_EVENT_REPORTED:         return "Reported";
    case SECURITY_EVENT_AGENT:            return "Agent";
    case SECURITY_EVENT_ACCOUNT:          return "Account";
    case SECURITY_EVENT_NETWORK_REFUSED:  return "Network refused";
    case SECURITY_EVENT_NETWORK_BLOCKED:  return "Network blocked";
    case SECURITY_EVENT_NETWORK_CAPPED:   return "Network cap";
    case SECURITY_EVENT_FIREWALL:         return "Firewall";
    case SECURITY_EVENT_FIREWALL_REFUSED: return "Firewall refused";
    default:                              return "Event";
    }
}

static int32_t draw(struct gfx_surface *s, struct gfx_rect area)
{
    int32_t x = area.x, w = area.w, y = area.y;
    bool open = (status.flags & SECURITY_STATUS_EXEC_OPEN) != 0;
    bool running = (status.flags & SECURITY_STATUS_SERVICE_RUNNING) != 0;
    bool failed = (status.flags & SECURITY_STATUS_SERVICE_FAILED) != 0;
    bool default_root = (status.flags & SECURITY_STATUS_DEFAULT_ROOT) != 0;
    bool good = have_status && !open && !failed && !default_root;
    const char *line = !have_status   ? "The kernel didn't answer"
                     : open           ? "Execution control is OFF for this start (execpolicy=off)"
                     : failed         ? "The security service failed; the kernel does its work"
                     : default_root   ? "root still has the built-in password"
                                      : "Programs start only from trusted places";
    y = draw_hero(s, x, y, w, ICON_SECURITY, "Security", line, good ? COLOR_GOOD : COLOR_WARNING);
    y += GAP_SECTION - GAP_AFTER_CARD;

    /* Where programs may start from. */
    y = draw_heading(s, x, y, w, "Programs may start from");
    int rows = 1 + place_count;
    struct gfx_rect card = gfx_rect_make(x, y, w, rows * ROW_H);
    draw_card(s, card);
    anchor_add("Trusted places", card);
    draw_row(s, gfx_rect_make(x, y, w, ROW_H), "/bin",
             "The system's own programs, on the read-only boot image - always", NULL);
    y += ROW_H;
    for (int i = 0; i < place_count; i++) {
        draw_separator(s, x + CARD_PAD, y, w - 2 * CARD_PAD);
        char detail[96];
        const struct security_place *p = &places[i];
        if (p->device[0] == '\0')
            strlcpy(detail, "In memory", sizeof detail);
        else if (p->volume != 0)
            snprintf(detail, sizeof detail, "On %s, volume %08X%s", p->device, p->volume,
                     (p->flags & SECURITY_ALLOW_REMOVABLE) ? " (a USB stick)" : "");
        else
            snprintf(detail, sizeof detail, "On %s%s", p->device,
                     (p->flags & SECURITY_ALLOW_REMOVABLE) ? " (a USB stick)" : "");
        int32_t bw = button_width("Remove");
        draw_row(s, gfx_rect_make(x, y, w - bw - 20, ROW_H), p->path, detail, NULL);
        ui_button(s, gfx_rect_make(x + w - CARD_PAD - bw, y + (ROW_H - LOOK_BUTTON_H) / 2, bw,
                                   LOOK_BUTTON_H),
                  ID_REMOVE, i, "Remove", BUTTON_NORMAL, root);
        y += ROW_H;
    }
    y += GAP_AFTER_CARD;
    if (error[0])
        y = draw_note(s, x, y, w, error) + 8;
    char text[300];
    snprintf(text, sizeof text,
             "Anything else - /tmp, home folders, other disks, USB sticks - is refused "
             "(%u time%s since startup). %s",
             status.exec_refused, status.exec_refused == 1 ? "" : "s",
             root ? "To allow a new place, type 'security allow PATH' in the Terminal."
                  : "Only root can change this ('security allow PATH' in the Terminal).");
    y = draw_note(s, x, y, w, text) + GAP_SECTION;

    /* The service and the store. */
    y = draw_heading(s, x, y, w, "Security service");
    char service[96], store[FILE_PATH_MAX + 32], restarts[32];
    if (running)
        snprintf(service, sizeof service, "Running (process %ld)", (long)status.service_pid);
    else
        strlcpy(service, failed ? "Stopped: it failed 3 times in a minute" : "Not running",
                sizeof service);
    snprintf(restarts, sizeof restarts, "%u since startup", status.service_restarts);
    if (status.flags & SECURITY_STATUS_STORE)
        snprintf(store, sizeof store, "%s", status.store);
    else
        strlcpy(store, "Memory only (no system disk): forgotten at restart", sizeof store);
    const char *labels[] = { "Service", "Restarts", "Accounts and policy kept in",
                             "Execution control", "root's password" };
    const char *values[] = { service, restarts, store,
                             open ? "Off for this start (execpolicy=off)" : "On",
                             default_root ? "The built-in one - change it on the Users page"
                                          : "Changed" };
    anchor_add("Security service", gfx_rect_make(x, y, w, 40));
    y = draw_table(s, x, y, w, labels, values, 5) + GAP_SECTION;

    /* The log. */
    y = draw_heading(s, x, y, w, "Security log");
    anchor_add("Security log", gfx_rect_make(x, y, w, 40));
    if (!root) {
        y = draw_note(s, x, y, w, "Only root can read the security log.") + 8;
    } else if (event_count == 0) {
        y = draw_note(s, x, y, w, "Nothing has happened yet.") + 8;
    } else {
        card = gfx_rect_make(x, y, w, event_count * ROW_H);
        draw_card(s, card);
        for (int i = event_count - 1; i >= 0; i--) {    /* newest first */
            const struct security_event *e = &events[i];
            char title[96], when[32] = "";
            if (e->time > 0) {
                struct date_time dt;
                time_from_unix(e->time, &dt);
                snprintf(when, sizeof when, "%04d-%02d-%02d %02d:%02d", (int)dt.year, dt.month,
                         dt.day, dt.hour, dt.minute);
            }
            snprintf(title, sizeof title, "%s%s%s", event_name(e->kind),
                     e->subject[0] ? " - " : "", e->subject);
            if (i != event_count - 1)
                draw_separator(s, x + CARD_PAD, y, w - 2 * CARD_PAD);
            char detail[140];
            snprintf(detail, sizeof detail, "%s%s%s", when, when[0] ? "  " : "", e->detail);
            draw_row(s, gfx_rect_make(x, y, w, ROW_H), title, detail, NULL);
            y += ROW_H;
        }
        y += GAP_AFTER_CARD;
        y = draw_note(s, x, y, w, "The newest lines. All of it: 'security log' in the "
                      "Terminal.") + 8;
    }
    return y - area.y;
}

static void activate(int id, int value)
{
    if (id == ID_REMOVE && value >= 0 && value < place_count) {
        int err = security_disallow(places[value].path);
        if (err == 0)
            error[0] = '\0';
        else if (err == -EPERM)
            strlcpy(error, "Only root may change where programs start from.", sizeof error);
        else
            snprintf(error, sizeof error, "That didn't work: %s.", error_name(err));
        read_all();
    }
    app_redraw();
}

const struct page page_security = {
    .name = "Security",
    .key = "security",
    .keywords = "Trusted places|Execution control=Trusted places|Allowed places=Trusted places|"
                "Security service|Account store=Security service|Security log|"
                "Events=Security log|Refused programs=Trusted places",
    .icon = ICON_SECURITY,
    .enter = enter,
    .draw = draw,
    .activate = activate,
    .tick = tick,
};

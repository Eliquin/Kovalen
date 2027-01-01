/*
 * notify.c - notifications: the islands that pop up, and the bell's list
 * of past ones (K1310; docs/NOTIFICATIONS.md).
 *
 *                    panel
 *   ==============================================
 *                      | distance (Settings, 0-48 px, 10)
 *      +--------------------------------------------+
 *      | (o) Recorder is using the microphone [Stop] |  the privacy island
 *      +--------------------------------------------+  (micpill.c): first
 *      +--------------------------------------------+
 *      | [icon] Transfers done                    X  |  the newest
 *      |        3 files copied to STICK              |
 *      +--------------------------------------------+
 *
 * A notification comes from the desktop itself (the battery, Transfers,
 * a Calendar reminder...) or from any program of the session: WM_NOTIFY
 * in the window protocol, wm_notify() in the window library, the
 * `notify` command. It always goes into the bell's list (the panel's
 * bell, which carries a dot while there are unseen ones) until cleared,
 * and - unless pop-ups are off or Do Not Disturb is on - pops up as an
 * ISLAND: a rounded surface (the theme's island tokens) with the app's
 * icon, the title in bold, one line of the body cut with "…", and an X.
 *
 * WHAT THE PERSON CAN DO WITH ONE
 *   pointer over it   its timer stops while the pointer is there, and
 *                     nothing in the stack moves under the pointer
 *   X                 closes the island (it stays in the bell's list)
 *   double-click      opens what sent it: the sender's window brought
 *                     forward, or its app started (a program's, named by
 *                     the subject the kernel checked: "app:NAME" or
 *                     "bin:NAME" -> that catalogue entry, never anything
 *                     the message says); the desktop's own open their
 *                     place (Transfers, Settings > Power, Calendar...).
 *                     Then the island goes. A single click does nothing
 *                     else (the owner: double-click opens).
 *
 * THE STACK. At most ISLANDS_SHOWN (3) are up, the privacy island counted
 * among them (it is micpill.c's, always nearest the anchor). The newest
 * notification shows nearest the anchor; when the stack is full the
 * oldest one up goes back to wait, keeping its time left, and comes back
 * when there is room - so what just happened is always the first thing
 * seen, and nothing is lost before it was shown its full time. While the
 * pointer is over any island the stack doesn't change (no arrival pushes
 * what the person is reading or aiming at). At most ISLANDS_MAX wait;
 * past that the oldest waiting one is let go (still in the bell's list).
 *
 * WHERE (islands.h does the arithmetic): from the panel's edge - top
 * centre under a top panel, bottom centre above a bottom one or the
 * Classic taskbar, from the side (top-aligned) of a left or right panel -
 * or the edge or corner the person chose. They slide in from that edge
 * over the theme's long motion (none with "reduce motion"), clipped to the
 * work area so they come out from under the panel; the others glide to
 * their new places.
 *
 * SETTINGS (desktop.conf, [notifications]; desktop_prefs.h has the rules,
 * Settings > Notifications changes them):
 *   do_not_disturb      no pop-ups: each notification only goes into the
 *                       bell's list (and lights its dot)
 *   popups              pop-ups at all (off: the bell only)
 *   toast_seconds       how long an island stays up (4-30, normally 6)
 *   toast_until_closed  until the person closes it instead
 *   popup_position      follow the panel, or an edge or corner
 *   popup_distance      px from the panel (0-48, normally 10)
 * Position, distance and the pop-up switch are followed at once (the
 * main loop's settings look); duration and Do Not Disturb count from the
 * next notification. The privacy island follows position and distance
 * but none of the rest: it shows whatever they say.
 *
 * WHAT AN AGENT SEES (docs/AI.md 3.1): notify_islands_describe names each
 * island - kind, sender, title, body, time left, its actions - as
 * volume_flyout_describe does for the sound flyout; the shell has no
 * meaning tree for agents yet (K680), so today only the desktop's
 * self-test reads it, and no agent can press X, Open or Stop: those stay
 * the person's.
 *
 * PER APP (notify_rules.h; Settings > Notifications, "Apps"). A program's
 * notification is named by the subject the kernel checked for its sender
 * (process_subject: "app:NAME", "bin:NAME", "path:/..."), so an app can't
 * pass for another by its file's name. If the person switched that
 * subject off ("notifications" domain), the notification is dropped -
 * not shown, not in the bell's list - and counted, with every one shown,
 * in the record ("notifyrecord", written by the desktop alone, at most
 * every NOTIFY_RECORD_SAVE_MS): Settings lists every sender from it, and
 * nothing is dropped without a trace. A path too long for a subject is
 * named by its end ("path:/…/build/tool"). A sender that ended before it
 * could be asked about can't be named, and its notification is refused
 * and counted apart (fresh review: shown, it let a switched-off app's
 * child slip past the switch); wm_notify waits for the desktop's word
 * that it was named (protocol.h, WM_NOTIFY), so a program that ends at
 * once, like the `notify` command, is named all the same (K897). The
 * desktop's own notifications (drives, the battery) come from no program
 * and are never switched off.
 */
#include "desktop.h"
#include "desktop_prefs.h"
#include "gates.h"
#include "islands.h"
#include "notify_rules.h"
#include "lib/time.h"
#include "security.h"
#include <stdarg.h>

#define HISTORY        20
#define CENTER_W       360
#define ROW_H          70
#define HEADER_H       44

#define ISLANDS_MAX     16              /* up and waiting                   */
#define ISLAND_H        60
#define ISLAND_W_MIN    320
#define ISLAND_W_MAX    480
#define ISLAND_PAD      14
#define ISLAND_ICON     32
#define ISLAND_X        28              /* the close button's circle        */
#define ISLAND_PILL_H   28              /* a live island's button (kui pill) */
#define ISLAND_PILL_MIN 64
#define ISLAND_PILL_MAX 124             /* two of them leave the title room  */
#define ISLAND_PILL_PAD 14
#define ISLAND_PILL_GAP 8
/* The title's room on the widest island with two of the widest buttons
 * (a program's labels are its own: they never push the title away) */
#define ISLAND_TITLE_MIN (ISLAND_W_MAX - 2 * ISLAND_PAD - ISLAND_ICON - 24 - ISLAND_X - \
                          (2 * (ISLAND_PILL_MAX + ISLAND_PILL_GAP) + 2))
_Static_assert(ISLAND_TITLE_MIN >= 100, "an island's buttons leave its title room");
#define ISLAND_RING_R   15.0f           /* a progress island's ring          */
#define ISLAND_BUSY_MS  1200            /* the busy ring's turn              */
#define ISLAND_BUSY_FRAME_MS 33         /* ... drawn at 30 a second          */
#define ISLAND_REDRAW_MS (1000 / WM_ISLAND_REDRAW_HZ)   /* updates at most   */
#define LIVE_MAX        48              /* live islands, all programs and ours */
#define ISLAND_FOREVER  UINT64_MAX      /* "until I close it"               */
#define DOUBLE_CLICK_MS 500             /* as the desktop's icons (icons.c) */
#define FRAME_MS        16              /* a slide's steps                   */

struct note {
    char     title[WM_NOTIFY_TITLE_MAX];
    char     body[WM_NOTIFY_BODY_MAX];
    char     icon[WM_ICON_MAX];
    char     when[8];                   /* "17:53"                          */
    char     subject[NOTIFY_SUBJECT_MAX];   /* a program's ("" the desktop's) */
    int64_t  pid;                       /* that program (0: none)           */
    uint8_t  open;                      /* enum notify_open                 */
    char     command[NOTIFY_COMMAND_MAX];   /* NOTIFY_OPEN_COMMAND's        */
    uint32_t seq;                       /* which notification (islands)     */
    /* K1310 step 2: a live island's (a plain one: MESSAGE, no flags, no
     * progress, no buttons) */
    uint8_t  kind;                      /* WM_ISLAND_MESSAGE / PROGRESS / REMINDER */
    uint8_t  flags;                     /* WM_ISLAND_ONGOING | URGENT       */
    uint16_t progress;                  /* per mille, BUSY, or NO_PROGRESS  */
    uint32_t seconds_left;              /* or WM_ISLAND_NO_TIME             */
    char     buttons[WM_ISLAND_BUTTONS][WM_ISLAND_BUTTON_MAX];
    bool     agent;                     /* sent by an agent's program       */
    char     agent_name[AGENT_NAME_MAX];    /* which ("" if we may not see it) */
    bool     live;                      /* kept and changed in place        */
};

static void notify_note(const char *title, const char *body, const char *icon,
                        const char *subject, int64_t pid, enum notify_open open,
                        const char *command, const char *agent_name);
static const char *agent_name_of(uint32_t id, char out[AGENT_NAME_MAX]);
static void live_flush(void);
static void copy_text(char *out, size_t size, const char *text);
static void live_row_clicked(uint32_t seq);
static struct live *live_by_seq(uint32_t seq);

static struct {
    struct note history[HISTORY];       /* [0] the newest                   */
    int         count;
    int         unseen;
    int         hover;                  /* the list: row under the pointer  */
    bool        clear_hover;
    uint32_t    seq;
} nt;

int notify_unseen(void)
{
    return nt.unseen;
}

/* A field kept as given, but with no newlines or control codes: the
 * icon's name and the command a double-click runs (changing them would
 * run or show something else). */
static void copy_clean(char *dst, const char *src, size_t size)
{
    strlcpy(dst, src != NULL ? src : "", size);
    for (char *p = dst; *p != '\0'; p++)
        if ((unsigned char)*p < 0x20)
            *p = ' ';                   /* no newlines or control codes */
}

/* A text the person reads (title, body, a button, an agent's name):
 * cleaned as window titles and tray texts are (gates_clean_text: controls
 * as spaces, invisible and direction-changing characters and bad UTF-8 as
 * U+FFFD), so a notification can't carry a right-to-left override or
 * zero-width characters that make it read as another program's (K1350). */
static void copy_shown(char *dst, const char *src, size_t size)
{
    (void)gates_clean_text(src, src != NULL ? strlen(src) : 0, dst, size);
}

/* -------------------------------------------------------------- islands -- */

struct island {
    struct note n;
    bool        up;                     /* shown (else waiting)             */
    uint64_t    left;                   /* ms left while not counting       */
    uint64_t    deadline;               /* counting: it goes then; else 0   */
    bool        hover, x_hover, x_down;
    int8_t      button_hover, button_down;  /* a live island's button, -1   */
    uint8_t     rank;                   /* island_rank: its place in the stack */
    int32_t     width;                  /* the widest it was while up: an
                                           update never shrinks it (no jump) */
    bool        placed;                 /* target is where it is going      */
    struct gfx_rect target, from;       /* the slide: from -> target        */
    uint64_t    moved_at;
};

static struct {
    struct island q[ISLANDS_MAX];       /* [0] the newest                   */
    int         count;
    struct gfx_rect privacy;            /* where micpill draws (empty: none) */
    struct gfx_rect media;              /* where media.c draws (empty: none) */
    struct gfx_rect drawn;              /* what the last layout covered     */
    bool        over;                   /* the pointer is over an island    */
    uint32_t    click_seq;              /* the last click's island, and when */
    uint64_t    click_at;
    bool        read;                   /* the settings below were read     */
    bool        popups;
    enum prefs_popup_position position;
    uint32_t    distance;
} is;

static void islands_settings(void)
{
    is.read = true;
    is.popups = settings_get_bool(desktop.settings, "notifications", "popups", true);
    is.position = prefs_popup_position(
        settings_get_string(desktop.settings, "notifications", "popup_position", "taskbar"));
    is.distance = prefs_popup_distance(settings_get_int(
        desktop.settings, "notifications", "popup_distance", PREFS_POPUP_DISTANCE_DEFAULT));
}

/* The edge the panel (Pantheon) or the taskbar (Classic: the bottom) is on. */
static enum island_edge follow_edge(void)
{
    if (desktop.layout == LAYOUT_CLASSIC)
        return ISLAND_EDGE_BOTTOM;
    const struct panel_shape *sh = panel_shape_now();
    switch (sh != NULL ? sh->edge : PANEL_EDGE_TOP) {
    case PANEL_EDGE_BOTTOM: return ISLAND_EDGE_BOTTOM;
    case PANEL_EDGE_LEFT:   return ISLAND_EDGE_LEFT;
    case PANEL_EDGE_RIGHT:  return ISLAND_EDGE_RIGHT;
    default:                return ISLAND_EDGE_TOP;
    }
}

static struct island_spot spot_now(void)
{
    if (!is.read)
        islands_settings();
    return island_spot_for(is.position, follow_edge());
}

static struct island_box box_of(struct gfx_rect r)
{
    return (struct island_box){ r.x, r.y, r.w, r.h };
}

static struct gfx_rect rect_of(struct island_box b)
{
    return gfx_rect_make(b.x, b.y, b.w, b.h);
}

/* Where island i is drawn now (mid-slide or settled). */
static struct gfx_rect shown_rect(const struct island *i)
{
    if (!i->up || !i->placed)
        return gfx_rect_make(0, 0, 0, 0);
    uint64_t t = desktop.now >= i->moved_at ? desktop.now - i->moved_at : 0;
    return rect_of(island_moving(box_of(i->from), box_of(i->target), t, look.motion_long));
}

static bool moving(const struct island *i)
{
    return i->up && i->placed && look.motion_long != 0 &&
           desktop.now - i->moved_at < look.motion_long;
}

static struct gfx_rect close_rect(struct gfx_rect r)
{
    return gfx_rect_make(r.x + r.w - ISLAND_PAD - ISLAND_X, r.y + (r.h - ISLAND_X) / 2,
                         ISLAND_X, ISLAND_X);
}

/* The line under the title: the body, or a progress island's
 * "64% · 3 min left · body" (islands.h). */
static void note_line(const struct note *n, char *out, size_t size)
{
    if (n->kind == WM_ISLAND_PROGRESS)
        island_progress_line(n->progress, n->seconds_left, n->body, out, size);
    else
        strlcpy(out, n->body, size);
}

/* A button's pill: the label and ISLAND_PILL_PAD each side, at least
 * ISLAND_PILL_MIN wide. */
static int32_t pill_width(const char *label)
{
    int32_t w = (desktop.font != NULL ? gfx_text_width(desktop.font, label) : 0) +
                2 * ISLAND_PILL_PAD;
    /* at most ISLAND_PILL_MAX: two buttons and X still leave the title
     * ISLAND_TITLE_MIN on the widest island (a longer label is cut) */
    return w < ISLAND_PILL_MIN ? ISLAND_PILL_MIN : w > ISLAND_PILL_MAX ? ISLAND_PILL_MAX : w;
}

/* The buttons' room at the right, before the X (0: none). */
static int32_t buttons_width(const struct note *n)
{
    int32_t w = 0;
    for (int b = 0; b < WM_ISLAND_BUTTONS; b++)
        if (n->buttons[b][0] != '\0')
            w += pill_width(n->buttons[b]) + ISLAND_PILL_GAP;
    return w > 0 ? w + 2 : 0;
}

/* The agent's tag beside the title: "Agent helper" (or "Agent"). */
static void agent_tag(const struct note *n, char *out, size_t size)
{
    snprintf(out, size, "Agent%s%s", n->agent_name[0] != '\0' ? " " : "", n->agent_name);
}

static int32_t agent_tag_width(const struct note *n)
{
    char tag[AGENT_NAME_MAX + 8];
    agent_tag(n, tag, sizeof tag);
    return desktop.font_small != NULL ? gfx_text_width(desktop.font_small, tag) + 12 : 0;
}

static int app_of_subject(const char *subject);

/* A program's island names its sender after the title, small and muted
 * ("· Notes"): the kernel-checked subject's app (the catalogue's name),
 * else the name in the subject ("bin:tool" -> "tool", a path's last
 * part). The desktop's own (Transfers, Calendar, the battery...) have
 * none, so a program's island can't pass for one of them. "" for ours. */
static void sender_words(const struct note *n, char *out, size_t size)
{
    out[0] = '\0';
    if (n->subject[0] == '\0')
        return;
    char name[NOTIFY_SUBJECT_MAX];
    int app = app_of_subject(n->subject);
    if (app >= 0) {
        copy_text(name, sizeof name, apps[app].name);
    } else {
        const char *at = strchr(n->subject, ':');
        at = at != NULL ? at + 1 : n->subject;
        const char *slash = strrchr(at, '/');
        copy_text(name, sizeof name, slash != NULL && slash[1] != '\0' ? slash + 1 : at);
    }
    /* The subject is kept as the kernel named it (it finds the app), but
     * a file's name in it is shown cleaned, as any text (K1350). */
    char shown[NOTIFY_SUBJECT_MAX];
    copy_shown(shown, name, sizeof shown);
    snprintf(out, size, "\xC2\xB7 %s", shown);
}

static int32_t sender_width(const struct note *n)
{
    char words[NOTIFY_SUBJECT_MAX + 4];
    sender_words(n, words, sizeof words);
    return words[0] != '\0' && desktop.font_small != NULL
               ? gfx_text_width(desktop.font_small, words) + 6 : 0;
}

static int32_t island_width(const struct note *n)
{
    if (desktop.font == NULL || desktop.font_bold == NULL)
        return ISLAND_W_MIN;            /* no screen (the icons' self-test) */
    char line[WM_NOTIFY_BODY_MAX + 64];
    note_line(n, line, sizeof line);
    int32_t text = gfx_text_width(desktop.font_bold, n->title) + sender_width(n) +
                   (n->agent ? 6 + agent_tag_width(n) : 0);
    int32_t body = gfx_text_width(desktop.font, line);
    if (body > text)
        text = body;
    int32_t w = ISLAND_PAD + ISLAND_ICON + 12 + text + 12 + buttons_width(n) + ISLAND_X +
                ISLAND_PAD;
    return w < ISLAND_W_MIN ? ISLAND_W_MIN : w > ISLAND_W_MAX ? ISLAND_W_MAX : w;
}

/* An island's width now: an update never makes it narrower while it is
 * up (the islands beside it would move at every percent). */
static int32_t island_width_now(struct island *i)
{
    int32_t w = island_width(&i->n);
    if (w < i->width)
        w = i->width;
    i->width = w;
    return w;
}

/* Its time counts only while it is up and the pointer is not on it. */
static void set_counting(struct island *i, bool counting)
{
    if (i->left == ISLAND_FOREVER)
        counting = false;
    if (counting && i->deadline == 0)
        i->deadline = desktop.now + i->left;
    else if (!counting && i->deadline != 0) {
        i->left = i->deadline > desktop.now ? i->deadline - desktop.now : 0;
        i->deadline = 0;
    }
}

static void island_remove(int k)
{
    if (k < 0 || k >= is.count)
        return;
    memmove(&is.q[k], &is.q[k + 1], (size_t)(is.count - k - 1) * sizeof is.q[0]);
    is.count--;
}

/* Why an island left the screen: what its live owner is told (LIVE
 * ISLANDS, below). */
enum gone_why {
    GONE_TIME,                          /* its pop-up time ran out          */
    GONE_X,                             /* the person's X                   */
    GONE_OPENED,                        /* a double-click opened its sender */
    GONE_BUTTON,                        /* a button of a message/reminder   */
    GONE_BELL,                          /* the bell opened, cleared, a row  */
    GONE_OFF,                           /* pop-ups switched off             */
    GONE_LET_GO,                        /* past ISLANDS_MAX waiting         */
};
static void live_island_gone(uint32_t seq, enum gone_why why);
static void live_button(uint32_t seq, uint32_t button);

/* Island k leaves the screen; a live one's owner hears why. */
static void island_gone(int k, enum gone_why why)
{
    if (k < 0 || k >= is.count)
        return;
    uint32_t seq = is.q[k].n.seq;
    bool live = is.q[k].n.live;
    island_remove(k);
    if (live)
        live_island_gone(seq, why);
}

/*
 * Lay the stack out again: who is up (the newest that fit beside the
 * privacy island, unless the pointer is on the stack), whose time counts,
 * where each goes (a slide starts where its place changed), and the
 * repaint of what moved. Cheap (at most ISLANDS_SHOWN boxes): run on every
 * change and every pass of the main loop, so a moved panel, a changed
 * setting or the privacy island coming and going are followed at once.
 */
static void islands_layout_at(int32_t px, int32_t py)
{
    struct island_spot spot = spot_now();
    int32_t pw = 0, ph = 0, mw = 0, mh = 0;
    bool privacy = micpill_island_size(&pw, &ph);
    /* the media island (media.c, K1310 step 3): after the privacy island,
     * before the rest, counted in the three */
    bool media = media_island_size(&mw, &mh);
    int room = ISLANDS_SHOWN - (privacy ? 1 : 0) - (media ? 1 : 0);

    /* the pointer: over which (as drawn now) */
    bool on_media = media && gfx_rect_contains(is.media, px, py);
    media_hover(on_media);
    bool over = (privacy && gfx_rect_contains(is.privacy, px, py)) || on_media;
    for (int k = 0; k < is.count; k++) {
        struct island *i = &is.q[k];
        i->hover = i->up && gfx_rect_contains(shown_rect(i), px, py);
        over = over || i->hover;
    }
    is.over = over;

    /* who is up: the newest `room`; under the pointer only fewer (the
     * privacy island came: the limit holds even then) */
    int up = 0;
    for (int k = 0; k < is.count; k++) {
        struct island *i = &is.q[k];
        bool want = over ? i->up && up < room : up < room;
        if (want)
            up++;
        if (i->up != want) {
            i->up = want;
            i->placed = false;
            if (!want)
                i->width = 0;           /* back down: its width afresh */
        }
        set_counting(i, i->up && !over);   /* the pointer on the stack holds it all */
    }

    /* where: the privacy island first, then the ones up, newest first */
    int32_t w[ISLANDS_SHOWN], h[ISLANDS_SHOWN];
    struct island *who[ISLANDS_SHOWN];
    static struct island media_mark;    /* who[] for the media island */
    int n = 0;
    if (privacy) {
        w[n] = pw;
        h[n] = ph;
        who[n++] = NULL;
    }
    if (media && n < ISLANDS_SHOWN) {
        w[n] = mw;
        h[n] = mh;
        who[n++] = &media_mark;
    }
    for (int k = 0; k < is.count && n < ISLANDS_SHOWN; k++)
        if (is.q[k].up) {
            w[n] = island_width_now(&is.q[k]);
            h[n] = ISLAND_H;
            who[n++] = &is.q[k];
        }
    struct island_box boxes[ISLANDS_SHOWN];
    int laid = n > 0 ? island_layout(box_of(desktop.work), spot, (int32_t)is.distance, w, h, n,
                                     boxes) : 0;
    struct gfx_rect covered = gfx_rect_make(0, 0, 0, 0);
    is.privacy = gfx_rect_make(0, 0, 0, 0);
    is.media = gfx_rect_make(0, 0, 0, 0);
    for (int k = 0; k < laid; k++) {
        struct gfx_rect to = rect_of(boxes[k]);
        if (who[k] == NULL) {
            is.privacy = to;            /* never slides: it shows at once */
            covered = gfx_rect_union(covered, to);
            continue;
        }
        if (who[k] == &media_mark) {
            is.media = to;              /* in place; it grows and shrinks itself */
            covered = gfx_rect_union(covered, to);
            continue;
        }
        struct island *i = who[k];
        if (!i->placed || i->target.x != to.x || i->target.y != to.y ||
            i->target.w != to.w || i->target.h != to.h) {
            i->from = i->placed ? shown_rect(i)
                                : rect_of(island_entry(boxes[k], spot.edge,
                                                       (int32_t)is.distance));
            i->target = to;
            i->moved_at = desktop.now;
            i->placed = true;
        }
        covered = gfx_rect_union(covered, gfx_rect_union(shown_rect(i), i->target));
        if (moving(i))
            covered = gfx_rect_union(covered, i->from);
    }
    for (int k = 0; k < is.count; k++)
        if (!is.q[k].up)
            is.q[k].placed = false;
    /* repaint what the islands covered and cover now (shadows included);
     * damage is merged per frame, so an unchanged area costs nothing more
     * than the rectangle */
    media_placed(is.media);
    covered = island_reach(covered);
    struct gfx_rect was = is.drawn;
    bool same = was.x == covered.x && was.y == covered.y && was.w == covered.w &&
                was.h == covered.h;
    is.drawn = covered;
    if (!same) {
        damage(was);
        damage(covered);
    }
}

/* As above, with the pointer where the desktop last put it. */
static void islands_layout(void)
{
    islands_layout_at(desktop.pointer_x, desktop.pointer_y);
}

/* Something in the islands changed: lay out and repaint them all. */
static void islands_changed(void)
{
    struct gfx_rect was = is.drawn;
    islands_layout();
    damage(was);
    damage(is.drawn);
}

void notify_islands_changed(void)
{
    islands_changed();
}

struct gfx_rect notify_privacy_rect(void)
{
    return is.privacy;
}

static void lives_return(void);

static void settings_changed_do(void)
{
    bool was = is.popups;
    islands_settings();
    if (was && !is.popups)
        while (is.count > 0)            /* off: the bell's list only, now */
            island_gone(is.count - 1, GONE_OFF);
    lives_return();                     /* back on (or Do Not Disturb off) */
    media_settings_changed();           /* "Show what is playing" */
    islands_changed();
}

static void draw_x(struct gfx_surface *s, struct gfx_rect r, bool hot, bool down)
{
    float cx = (float)r.x + (float)r.w / 2.0f, cy = (float)r.y + (float)r.h / 2.0f;
    if (hot || down)
        shell_circle_state(s, cx, cy, (float)r.w / 2.0f, shell_state_of(hot, down), 0x26, false);
    uint32_t c = hot ? FLAT_TEXT : FLAT_TEXT_DIM;
    gfx_draw_line_smooth(s, cx - 4.5f, cy - 4.5f, cx + 4.5f, cy + 4.5f, 1.6f, c);
    gfx_draw_line_smooth(s, cx - 4.5f, cy + 4.5f, cx + 4.5f, cy - 4.5f, 1.6f, c);
}

/* The surface every island is drawn on (micpill.c's too). */
void draw_island_surface(struct gfx_surface *s, struct gfx_rect r, uint32_t edge, int32_t width)
{
    int32_t radius = look.radius_island > 0 ? look.radius_island : 18;
    if (radius > r.h / 2)
        radius = r.h / 2;
    draw_popup_shadow(s, r, radius);
    gfx_fill_round_rect(s, r, radius, look.island);
    gfx_draw_round_rect(s, r, radius, width, edge);
}

/* A live island's button pills, right-aligned before the X: rects of
 * its buttons (empty where it has none). */
static void button_rects(struct gfx_rect r, const struct note *n,
                         struct gfx_rect out[WM_ISLAND_BUTTONS])
{
    int32_t end = close_rect(r).x - 2;
    for (int b = WM_ISLAND_BUTTONS - 1; b >= 0; b--) {
        out[b] = gfx_rect_make(0, 0, 0, 0);
        if (n->buttons[b][0] == '\0')
            continue;
        int32_t w = pill_width(n->buttons[b]);
        end -= ISLAND_PILL_GAP;
        out[b] = gfx_rect_make(end - w, r.y + (r.h - ISLAND_PILL_H) / 2, w, ISLAND_PILL_H);
        end -= w;
    }
}

/* The ring of a progress island (the icon box): the track, and the done
 * part from the top, clockwise; busy: a quarter turning once every
 * ISLAND_BUSY_MS - standing at the top with reduce motion. */
static struct gfx_rect ring_box(struct gfx_rect r)
{
    return gfx_rect_make(r.x + ISLAND_PAD, r.y + (r.h - ISLAND_ICON) / 2, ISLAND_ICON,
                         ISLAND_ICON);
}

static void draw_arc(struct gfx_surface *s, float cx, float cy, float radius, float a0, float a1,
                     uint32_t color)
{
    const float step = 0.2f;            /* radians a piece: smooth at this size */
    float px = cx + radius * gfx_cos(a0), py = cy + radius * gfx_sin(a0);
    for (float a = a0 + step;; a += step) {
        if (a > a1)
            a = a1;
        float nx = cx + radius * gfx_cos(a), ny = cy + radius * gfx_sin(a);
        gfx_draw_line_smooth(s, px, py, nx, ny, 3.0f, color);
        px = nx;
        py = ny;
        if (a >= a1)
            break;
    }
}

static void draw_ring(struct gfx_surface *s, struct gfx_rect box, const struct note *n)
{
    const float pi = 3.14159265f;
    float cx = (float)box.x + (float)box.w / 2.0f, cy = (float)box.y + (float)box.h / 2.0f;
    gfx_draw_circle(s, cx, cy, ISLAND_RING_R, 3.0f, shell_track(0x40));
    uint32_t done = look.high_contrast ? look.text : look.accent;
    if (n->progress == WM_ISLAND_BUSY) {
        float turn = 0.0f;
        if (look.motion_long != 0)
            turn = 2.0f * pi * (float)(desktop.now % ISLAND_BUSY_MS) / (float)ISLAND_BUSY_MS;
        draw_arc(s, cx, cy, ISLAND_RING_R, -pi / 2.0f + turn, turn, done);
    } else if (island_ring_sweep(n->progress) > 0) {
        float sweep = 2.0f * pi * (float)island_ring_sweep(n->progress) / 1000.0f;
        draw_arc(s, cx, cy, ISLAND_RING_R, -pi / 2.0f, -pi / 2.0f + sweep, done);
    }
    const struct app_icon *icon = icon_get(n->icon[0] != '\0' ? n->icon : "info");
    gfx_blit_scaled(s, gfx_rect_make((int32_t)cx - 9, (int32_t)cy - 9, 18, 18), &icon->medium,
                    gfx_surface_rect(&icon->medium), GFX_SCALE_SMOOTH | GFX_SCALE_BLEND);
}

static void draw_island(struct gfx_surface *s, const struct island *i, struct gfx_rect r)
{
    draw_island_surface(s, r, look.island_edge, 1);
    const struct note *n = &i->n;
    if (n->kind == WM_ISLAND_PROGRESS) {
        draw_ring(s, ring_box(r), n);
    } else {
        const struct app_icon *icon = icon_get(n->icon[0] != '\0' ? n->icon : "info");
        gfx_blit_scaled(s, ring_box(r), &icon->medium, gfx_surface_rect(&icon->medium),
                        GFX_SCALE_SMOOTH | GFX_SCALE_BLEND);
    }
    struct gfx_rect x = close_rect(r);
    struct gfx_rect pills[WM_ISLAND_BUTTONS];
    button_rects(r, n, pills);
    int32_t text_end = x.x;
    for (int b = 0; b < WM_ISLAND_BUTTONS; b++)
        if (!gfx_rect_empty(pills[b]) && pills[b].x < text_end)
            text_end = pills[b].x;
    int32_t tx = r.x + ISLAND_PAD + ISLAND_ICON + 12, tw = text_end - 12 - tx;
    int32_t title_w = tw;
    int32_t from_w = sender_width(n), tag_w = n->agent ? agent_tag_width(n) + 6 : 0;
    if (from_w > 0 || tag_w > 0) {
        /* after the title, small: who sent it ("· Notes"), and "Agent"
         * if an agent's program did (docs/AI.md 3.1); the title gives way
         * first, down to a third of the room */
        int32_t want = gfx_text_width(desktop.font_bold, n->title);
        int32_t room = tw - from_w - tag_w;
        if (room < tw / 3)
            room = tw / 3;
        title_w = want < room ? want : room;
        int32_t x0 = tx + title_w;
        if (from_w > 0) {
            char words[NOTIFY_SUBJECT_MAX + 4];
            sender_words(n, words, sizeof words);
            int32_t w = from_w < tx + tw - x0 ? from_w : tx + tw - x0;
            gfx_draw_text_in(s, desktop.font_small, gfx_rect_make(x0 + 6, r.y + 10, w - 6, 20),
                             words, GFX_ALIGN_LEFT, FLAT_TEXT_DIM);
            x0 += w;
        }
        if (tag_w > 0 && x0 + tag_w <= tx + tw) {
            char words[AGENT_NAME_MAX + 8];
            agent_tag(n, words, sizeof words);
            struct gfx_rect tag = gfx_rect_make(x0 + 6, r.y + 11, tag_w - 6, 18);
            shell_round_state(s, tag, 9, SHELL_REST, 0x26, true);
            gfx_draw_text_in(s, desktop.font_small, tag, words, GFX_ALIGN_CENTER, FLAT_TEXT_DIM);
        }
    }
    gfx_draw_text_in(s, desktop.font_bold, gfx_rect_make(tx, r.y + 10, title_w, 20), n->title,
                     GFX_ALIGN_LEFT, FLAT_TEXT);
    char line[WM_NOTIFY_BODY_MAX + 64];
    note_line(n, line, sizeof line);
    gfx_draw_text_in(s, desktop.font, gfx_rect_make(tx, r.y + 30, tw, 20), line,
                     GFX_ALIGN_LEFT, FLAT_TEXT_DIM);
    for (int b = 0; b < WM_ISLAND_BUTTONS; b++) {
        if (gfx_rect_empty(pills[b]))
            continue;
        /* a kui pill: a soft face (an edge in high contrast), the state's */
        enum shell_state st = shell_state_of(i->button_hover == b, i->button_down == b);
        shell_round_state(s, pills[b], ISLAND_PILL_H / 2, st,
                          st == SHELL_PRESSED ? 0x40 : st == SHELL_HOVER ? 0x30 : 0x1A, true);
        /* a label too long for ISLAND_PILL_MAX: from its start, cut at
         * the pill's padding (never drawn outside it) */
        struct gfx_rect inner = gfx_rect_make(pills[b].x + ISLAND_PILL_PAD, pills[b].y,
                                              pills[b].w - 2 * ISLAND_PILL_PAD, pills[b].h);
        bool fits = gfx_text_width(desktop.font, n->buttons[b]) <= inner.w;
        gfx_draw_text_in(s, desktop.font, fits ? pills[b] : inner, n->buttons[b],
                         fits ? GFX_ALIGN_CENTER : GFX_ALIGN_LEFT, shell_state_ink(st, FLAT_TEXT));
    }
    draw_x(s, x, i->x_hover, i->x_down);
}

void notify_draw(struct gfx_surface *s)
{
    if (gfx_rect_empty(gfx_rect_intersect(is.drawn, s->clip)))
        return;
    /* within the work area: an arriving island comes out from under the
     * panel, never over it */
    struct gfx_rect clip = s->clip;
    s->clip = gfx_rect_intersect(clip, desktop.work);
    media_draw(s);                      /* (empty when it is not up) */
    for (int k = is.count - 1; k >= 0; k--) {        /* the newest on top */
        const struct island *i = &is.q[k];
        struct gfx_rect r = shown_rect(i);
        if (gfx_rect_empty(r) || gfx_rect_empty(gfx_rect_intersect(island_reach(r),
                                                                   s->clip)))
            continue;
        draw_island(s, i, r);
    }
    s->clip = clip;
}

/* ---------------------------------------------------- opening the sender -- */

/* The catalogue entry a checked subject names: "app:NAME" (an installed
 * app) or "bin:NAME" (a program of Kovalen's); -1 for a path or nothing. */
static int app_of_subject(const char *subject)
{
    if (strncmp(subject, "app:", 4) != 0 && strncmp(subject, "bin:", 4) != 0)
        return -1;
    return app_index_of(subject + 4);
}

/* Bring forward the sender's window, or one of its app's, or start the
 * app. False: nothing to open. Pids are never reused (the kernel's
 * next_pid only grows), so a window of that pid is the sender's. */
static bool open_sender(const struct note *n)
{
    struct window *mine = NULL, *app_window = NULL;
    int app = app_of_subject(n->subject);
    for (int k = stack_count - 1; k >= 0; k--) {
        struct window *w = stack[k];
        if (mine == NULL && n->pid > 0 && w->client != NULL && w->client->pid == n->pid)
            mine = w;
        if (app_window == NULL && app >= 0 && w->app == app)
            app_window = w;
    }
    if (mine != NULL || app_window != NULL) {
        window_activate(mine != NULL ? mine : app_window);
        return true;
    }
    if (app < 0)
        return false;
    app_launch(app, NULL);              /* says so itself if it can't */
    return true;
}

static bool island_open(const struct note *n)
{
    switch (n->open) {
    case NOTIFY_OPEN_SENDER:
        return open_sender(n);
    case NOTIFY_OPEN_TRANSFERS:
        transfers_open_window();
        return true;
    case NOTIFY_OPEN_COMMAND: {
        int err = program_launch(n->command);
        if (err < 0)
            program_log(LOG_PROBLEM, "desktop: a notification's \"%s\" didn't start: %s",
                        n->command, error_name(err));
        return err == 0;
    }
    default:
        return false;
    }
}

/* What a double-click opens, in words ("" none): for the description. */
static void open_words(const struct note *n, char *out, size_t size)
{
    out[0] = '\0';
    if (n->open == NOTIFY_OPEN_TRANSFERS) {
        strlcpy(out, "Transfers", size);
    } else if (n->open == NOTIFY_OPEN_COMMAND) {
        strlcpy(out, n->command, size);
    } else if (n->open == NOTIFY_OPEN_SENDER) {
        int app = app_of_subject(n->subject);
        if (app >= 0)
            strlcpy(out, apps[app].name, size);
        else if (n->pid > 0 && client_of(n->pid) != NULL)
            strlcpy(out, "its window", size);
    }
}

/* For media.c (K1310 step 3): a program's subject as its app (the
 * catalogue's index, -1 none), in words ("Music"; "" for none), and
 * opening it as a double-click on its island does. */
int notify_subject_app(const char *subject)
{
    return subject != NULL ? app_of_subject(subject) : -1;
}

void notify_subject_words(const char *subject, char *out, size_t size)
{
    struct note n;
    memset(&n, 0, sizeof n);
    copy_clean(n.subject, subject, sizeof n.subject);
    char words[NOTIFY_SUBJECT_MAX + 4];
    sender_words(&n, words, sizeof words);
    /* sender_words says "· NAME": the name alone */
    strlcpy(out, words[0] != '\0' ? words + 3 : "", size);
}

bool notify_open_program(const char *subject, int64_t pid)
{
    struct note n;
    memset(&n, 0, sizeof n);
    copy_clean(n.subject, subject, sizeof n.subject);
    n.pid = pid;
    n.open = NOTIFY_OPEN_SENDER;
    return open_sender(&n);
}

const char *notify_agent_name(uint32_t id, char *out)
{
    return agent_name_of(id, out);
}

/* ------------------------------------------------------------- the stack -- */

static int island_find(uint32_t seq)
{
    for (int k = 0; k < is.count; k++)
        if (is.q[k].n.seq == seq)
            return k;
    return -1;
}

/* A new notification's island, nearest the anchor - after the urgent
 * ones, unless it is urgent itself (protocol.h: urgent is first after the
 * privacy island, never before it); `ms` its time (0: until closed). */
/*
 * An island's rank in the stack (higher first; the newest first within a
 * rank): the desktop's own live islands (Transfers, Calendar) 2; a
 * program's urgent one 1 - but only one of a program's at a time (its
 * second urgent island waits its turn as any other), so no program can
 * hold the stack by calling everything urgent; the rest 0. Asked with
 * the island not in the stack (new, or taken out to be ranked again).
 */
static uint8_t island_rank(const struct note *n)
{
    if (n->live && n->subject[0] == '\0')
        return 2;
    if (!(n->flags & WM_ISLAND_URGENT) || n->subject[0] == '\0')
        return 0;
    for (int k = 0; k < is.count; k++)
        if (is.q[k].rank == 1 && is.q[k].n.pid == n->pid &&
            strcmp(is.q[k].n.subject, n->subject) == 0)
            return 0;                   /* that program has its urgent one */
    return 1;
}

/* Where an island of `rank` goes: before the first of a rank no higher. */
static int rank_place(uint8_t rank)
{
    int at = 0;
    while (at < is.count && is.q[at].rank > rank)
        at++;
    return at;
}

static void island_push(const struct note *n, uint64_t ms)
{
    if (is.count == ISLANDS_MAX) {
        /* Full: the oldest waiting one that is over by itself goes (it is
         * in the bell's list); an ongoing one (a reminder, a copy) only if
         * nothing else waits - it is hidden then, and comes back. */
        int victim = is.count - 1;
        for (int k = is.count - 1; k >= 0; k--)
            if (!is.q[k].up && !(is.q[k].n.flags & WM_ISLAND_ONGOING)) {
                victim = k;
                break;
            }
        island_gone(victim, GONE_LET_GO);
    }
    uint8_t rank = island_rank(n);
    int at = rank_place(rank);
    memmove(&is.q[at + 1], &is.q[at], (size_t)(is.count - at) * sizeof is.q[0]);
    is.count++;
    struct island *i = &is.q[at];
    memset(i, 0, sizeof *i);
    i->n = *n;
    i->rank = rank;
    i->left = ms == 0 ? ISLAND_FOREVER : ms;
    i->button_hover = i->button_down = -1;
    islands_changed();
}

/* Island k's urgency changed (live_apply): to its new rank's place, kept
 * as it is otherwise (it glides there). */
static void island_rank_again(int k)
{
    if (k < 0 || k >= is.count)
        return;
    struct island moved = is.q[k];
    island_remove(k);
    moved.rank = island_rank(&moved.n);
    int at = rank_place(moved.rank);
    memmove(&is.q[at + 1], &is.q[at], (size_t)(is.count - at) * sizeof is.q[0]);
    is.q[at] = moved;
    is.count++;
}

/* The bell opened or was cleared: every island goes but the ongoing ones
 * (a copy still running, a reminder waiting for an answer: still
 * happening, and a reminder's buttons are only on its island). */
static void islands_clear(void)
{
    for (int k = is.count - 1; k >= 0; k--)
        if (!(is.q[k].n.flags & WM_ISLAND_ONGOING))
            island_gone(k, GONE_BELL);
    islands_changed();
}

/* A click on X closes one; a double-click opens what sent it. The
 * pointer over the stack holds it (islands_layout reads where it is). */
static bool pointer_do(const struct input_event *e)
{
    if (is.count == 0 && gfx_rect_empty(is.media))
        return false;
    islands_layout_at(e->x, e->y);      /* hover as of this event */
    /* the media island's own controls (media.c: the person's pointer is
     * the only way they are pressed); islands never overlap it */
    bool on_media = media_pointer(e);
    int k = -1;
    for (int j = 0; j < is.count; j++)
        if (is.q[j].up && gfx_rect_contains(shown_rect(&is.q[j]), e->x, e->y))
            k = j;
    for (int j = 0; j < is.count; j++) {
        struct island *i = &is.q[j];
        bool on_x = j == k && gfx_rect_contains(close_rect(shown_rect(i)), e->x, e->y);
        if (on_x != i->x_hover) {
            i->x_hover = on_x;
            damage(shown_rect(i));
        }
        int8_t on_button = -1;
        if (j == k && i->n.live) {
            struct gfx_rect pills[WM_ISLAND_BUTTONS];
            button_rects(shown_rect(i), &i->n, pills);
            for (int b = 0; b < WM_ISLAND_BUTTONS; b++)
                if (!gfx_rect_empty(pills[b]) && gfx_rect_contains(pills[b], e->x, e->y))
                    on_button = (int8_t)b;
        }
        if (on_button != i->button_hover) {
            i->button_hover = on_button;
            damage(shown_rect(i));
        }
        if (j != k) {
            i->x_down = false;
            i->button_down = -1;
        }
    }
    if (k < 0 || on_media)
        return on_media;
    struct island *i = &is.q[k];
    bool press = (e->changed & BUTTON_LEFT) && (e->buttons & BUTTON_LEFT);
    bool release = (e->changed & BUTTON_LEFT) && !(e->buttons & BUTTON_LEFT);
    if (press && i->button_hover >= 0) {
        i->button_down = i->button_hover;
        damage(shown_rect(i));
    } else if (release && i->button_down >= 0) {
        /* Only here - the person's own pointer on the button - is a
         * program's button ever pressed (K680: no agent, no other
         * program, no keys sent by another program). */
        int b = i->button_down;
        bool pressed = i->button_hover == b;
        i->button_down = -1;
        damage(shown_rect(i));
        if (pressed)
            live_button(i->n.seq, (uint32_t)b);
    } else if (press && i->x_hover) {
        i->x_down = true;
        damage(shown_rect(i));
    } else if (release && i->x_down) {
        bool close = i->x_hover;
        i->x_down = false;
        damage(shown_rect(i));
        if (close) {
            island_gone(k, GONE_X);     /* kept in the bell's list */
            islands_changed();
        }
    } else if (release && !i->x_hover && i->button_hover < 0) {
        uint32_t seq = i->n.seq;
        if (is.click_seq == seq && desktop.now - is.click_at < DOUBLE_CLICK_MS) {
            is.click_seq = 0;
            if (island_open(&i->n)) {
                k = island_find(seq);   /* opening may have notified */
                island_gone(k, GONE_OPENED);
                islands_changed();
            }
        } else {
            is.click_seq = seq;
            is.click_at = desktop.now;
        }
    }
    return true;                        /* the island is over what is below */
}

/* --------------------------------------------------------- description -- */

/* `text` into out at *at, quotes and backslashes escaped. */
static void put_quoted(char *out, size_t size, size_t *at, const char *text)
{
    for (const char *p = text; *p != '\0' && *at + 3 < size; p++) {
        if (*p == '"' || *p == '\\')
            out[(*at)++] = '\\';
        out[(*at)++] = *p;
    }
    out[*at] = '\0';
}

static void put(char *out, size_t size, size_t *at, const char *format, ...)
{
    if (*at >= size)
        return;
    va_list args;
    va_start(args, format);
    int n = vsnprintf(out + *at, size - *at, format, args);
    va_end(args);
    if (n > 0)
        *at = (size_t)n < size - *at ? *at + (size_t)n : size - 1;
}

static const char *kind_word(const struct note *n)
{
    return n->kind == WM_ISLAND_PROGRESS ? "progress"
         : n->kind == WM_ISLAND_REMINDER ? "reminder" : "message";
}

/* One island's words after its head ("island slot=N", "waiting",
 * "hidden"): what an agent or a test reads (docs/NOTIFICATIONS.md 7). */
static void describe_note(char *out, size_t size, size_t *at, const struct note *n,
                          const struct island *i)
{
    put(out, size, at, " kind=%s", kind_word(n));
    if (n->live)
        put(out, size, at, " live=yes");
    put(out, size, at, " sender=\"");
    put_quoted(out, size, at, n->subject[0] != '\0' ? n->subject : "kovalen");
    put(out, size, at, "\"");
    if (n->agent) {
        put(out, size, at, " agent=\"");
        put_quoted(out, size, at, n->agent_name[0] != '\0' ? n->agent_name : "yes");
        put(out, size, at, "\"");
    }
    put(out, size, at, " title=\"");
    put_quoted(out, size, at, n->title);
    put(out, size, at, "\" body=\"");
    put_quoted(out, size, at, n->body);
    put(out, size, at, "\"");
    if (n->kind == WM_ISLAND_PROGRESS) {
        if (n->progress == WM_ISLAND_BUSY)
            put(out, size, at, " progress=busy");
        else
            put(out, size, at, " progress=%u/1000", (unsigned)n->progress);
        if (n->seconds_left != WM_ISLAND_NO_TIME)
            put(out, size, at, " seconds_left=%u", (unsigned)n->seconds_left);
    }
    if (n->flags & WM_ISLAND_ONGOING)
        put(out, size, at, " ongoing=yes");
    if (n->flags & WM_ISLAND_URGENT)
        put(out, size, at, " urgent=yes");
    if (i != NULL) {
        if (i->left == ISLAND_FOREVER)
            put(out, size, at, " time_left=until-closed");
        else
            put(out, size, at, " time_left=%llums%s",
                (unsigned long long)(i->deadline != 0 ? i->deadline - desktop.now : i->left),
                i->deadline != 0 ? "" : " paused");
    }
    char what[64];
    open_words(n, what, sizeof what);
    /* The actions: X, the double-click, and a live island's buttons -
     * all the person's alone (K680): listed so an agent can say what is
     * there and ask the person, never press. */
    put(out, size, at, " actions=\"%s", i != NULL ? "Close" : "");
    if (i != NULL && what[0] != '\0') {
        put(out, size, at, ", Open ");
        put_quoted(out, size, at, what);
    }
    for (int b = 0; i != NULL && b < WM_ISLAND_BUTTONS; b++)
        if (n->buttons[b][0] != '\0') {
            put(out, size, at, ", ");
            put_quoted(out, size, at, n->buttons[b]);
        }
    put(out, size, at, "\"\n");
}

static void describe_hidden(char *out, size_t size, size_t *at);

size_t notify_islands_describe(char *out, size_t size)
{
    if (size == 0)
        return 0;
    size_t at = 0;
    out[0] = '\0';
    int slot = 1;
    char privacy[256];
    if (micpill_describe(privacy, sizeof privacy) > 0)
        put(out, size, &at, "island slot=%d kind=privacy %s actions=\"Stop\"\n", slot++,
            privacy);
    /* the media island (shown), then each session not shown, "media ..." */
    (void)media_describe(out, size, &at, &slot, !gfx_rect_empty(is.media));
    for (int pass = 0; pass < 2; pass++)
        for (int k = 0; k < is.count; k++) {
            const struct island *i = &is.q[k];
            if (i->up != (pass == 0))
                continue;
            if (pass == 0)
                put(out, size, &at, "island slot=%d", slot++);
            else
                put(out, size, &at, "waiting");
            describe_note(out, size, &at, &i->n, i);
        }
    describe_hidden(out, size, &at);
    return at;
}
/* ------------------------------------------------------------- per app -- */

static struct {
    struct settings     *switches;      /* NOTIFY_DOMAIN: Settings writes it  */
    struct settings     *file;          /* NOTIFY_RECORD_DOMAIN: ours alone   */
    struct notify_record rec;
    bool                 opened;
    uint64_t             saved_at;
    uint64_t             unnamed;       /* refused: sender gone before naming */
} pa;

static void per_app_open(void)
{
    if (pa.opened)
        return;
    pa.opened = true;
    pa.switches = settings_open(NOTIFY_DOMAIN);      /* NULL: all allowed  */
    pa.file = settings_open(NOTIFY_RECORD_DOMAIN);   /* NULL: kept in memory */
    notify_record_load(pa.file, &pa.rec);
}

static bool breaks_through(const char *subject)
{
    per_app_open();
    if (pa.switches != NULL)
        (void)settings_refresh(pa.switches);   /* a switch counts at once */
    return notify_app_breaks_through(pa.switches, subject);
}

bool notify_subject_allowed(const char *subject)
{
    per_app_open();
    if (pa.switches != NULL)
        (void)settings_refresh(pa.switches);   /* a switch counts at once */
    return notify_app_allowed(pa.switches, subject);
}

/* Name the sender: its checked subject, or a path cut to its end. */
int notify_sender_subject(int64_t pid, char out[NOTIFY_SUBJECT_MAX])
{
    char subject[STATS_SUBJECT_MAX];
    int err = process_subject(pid, subject);
    if (err == 0) {
        strlcpy(out, subject, NOTIFY_SUBJECT_MAX);
        return notify_subject_ok(out) ? 0 : -EINVAL;
    }
    if (err != -ENAMETOOLONG)
        return err;
    static struct process_details d;
    err = process_details(pid, &d);
    if (err < 0)
        return err;
    /* "path:/…" + the path's last bytes from a '/', to fit */
    static const char head[] = "path:/\xE2\x80\xA6";
    size_t room = NOTIFY_SUBJECT_MAX - 1 - (sizeof head - 1);
    size_t len = strnlen(d.path, sizeof d.path);
    const char *tail = d.path + (len > room ? len - room : 0);
    while (*tail != '\0' && *tail != '/')
        tail++;
    if (*tail == '\0')
        return -ENAMETOOLONG;          /* one part longer than the room */
    snprintf(out, NOTIFY_SUBJECT_MAX, "%s%s", head, tail);
    return notify_subject_ok(out) ? 0 : -EINVAL;
}

/* A program's (pid: its process, for a double-click to find its window;
 * 0 for the self-test's made-up senders). */
static bool from_subject(int64_t pid, const char *subject, const char *title, const char *body,
                         const char *icon, const char *agent_name)
{
    per_app_open();
    int64_t now = 0;
    desktop_unix_time(&now);
    if (subject == NULL) {
        /* No switch can be asked about a sender nobody can name: refused,
         * and counted, so nothing is dropped without a trace. */
        pa.unnamed++;
        (void)title;
        (void)body;
        (void)icon;
        return false;
    }
    if (pa.switches != NULL)
        (void)settings_refresh(pa.switches);   /* a switch counts at once */
    bool allowed = notify_app_allowed(pa.switches, subject);
    (void)notify_record_note(&pa.rec, subject, allowed, now);
    if (allowed)
        notify_note(title, body, icon, subject, pid, NOTIFY_OPEN_SENDER, "", agent_name);
    return allowed;
}

bool notify_from_subject(const char *subject, const char *title, const char *body,
                         const char *icon)
{
    return from_subject(0, subject, title, body, icon, NULL);
}

void notify_from(int64_t pid, const char *title, const char *body, const char *icon)
{
    char subject[NOTIFY_SUBJECT_MAX];
    /* K1310 step 2: an agent's notification is labelled with the agent
     * (the kernel's sender_agent of this message; main.c sets it) */
    char agent[AGENT_NAME_MAX];
    const char *agent_name = desktop.sender_agent != 0
                                 ? agent_name_of(desktop.sender_agent, agent) : NULL;
    (void)from_subject(pid, notify_sender_subject(pid, subject) == 0 ? subject : NULL, title,
                       body, icon, agent_name);
}

/* The record to its file, at most every NOTIFY_RECORD_SAVE_MS (from
 * notify_tick); `now` forces it (the self-test, the desktop's end). */
static void record_save(bool now)
{
    if (!pa.rec.dirty || pa.file == NULL)
        return;
    if (!now && pa.saved_at != 0 && desktop.now - pa.saved_at < NOTIFY_RECORD_SAVE_MS)
        return;
    pa.saved_at = desktop.now != 0 ? desktop.now : 1;
    int err = notify_record_store(pa.file, &pa.rec);
    if (err == 0)
        err = settings_save(pa.file);
    if (err < 0) {
        /* kept in memory and tried again later; said once per failure run */
        static bool said;
        if (!said)
            program_log(LOG_PROBLEM, "desktop: the notifications' record can't be saved: %s",
                        error_name(err));
        said = true;
        return;
    }
    pa.rec.dirty = false;
}

void notify_record_flush(void)
{
    record_save(true);
}

/* --------------------------------------------------------- live islands -- */

/*
 * LIVE ISLANDS (K1310 step 2; protocol.h "LIVE ISLANDS"). A live island
 * is a notification its owner keeps and changes in place: a program's
 * (WM_ISLAND_SET, named by its own small id) or the desktop's own
 * (Transfers' progress, Calendar's reminders; named by their handler and
 * an id). Each has ONE entry in the bell's list (its seq), changed in
 * place, its last state kept there; and at most one island.
 *
 * AN UPDATE is stored at once (the bell's entry and the description are
 * the newest), and drawn at most every ISLAND_REDRAW_MS (WM_ISLAND_REDRAW
 * _HZ a second; the newest wins, notify_tick draws one left waiting): a
 * copy loop sending a message per block costs a memcpy each, never a
 * frame. It never re-slides the island, and its width only grows while
 * it is up; a change of ONGOING or URGENT waits for the same limit, then
 * moves it to its rank (island_rank).
 *
 * ITS END pops up again: an ongoing island set without ONGOING is "done";
 * if the person had hidden it (X) or it never showed, it comes back as a
 * timed island - unless pop-ups are off or Do Not Disturb is on, then it
 * is only in the bell's list.
 *
 * THE INVARIANT: a live island that is not ongoing always has its island
 * in the stack; when that island goes, the live island goes too and its
 * owner hears ENDED or CLOSED (the id is free). An ongoing one may be
 * without an island (hidden: X on a progress island, pop-ups off, let go
 * past ISLANDS_MAX, or Do Not Disturb when it came): its owner hears
 * HIDDEN, and its updates go to the bell's list only. One hidden by the
 * rules (pop-ups off, DND, let go) comes back as soon as pop-ups may
 * show (lives_return); one hidden by the person's X only by its bell row
 * or its end.
 *
 * LIMITS ON A PROGRAM (protocol.h): WM_ISLAND_NEW_MAX new islands in
 * WM_ISLAND_NEW_WINDOW_MS; bell-only for WM_ISLAND_QUIET_MS after an X;
 * its per-app switch looked at again every LIVE_SWEEP_MS; a SET that
 * crossed its id's end (the generation it ended with) dropped.
 *
 * OUR OWN OWNERS (Transfers, Calendar) are called after a change is
 * complete: live_tell queues, every way into this file ends with
 * live_flush - never in the middle of island_push or a loop over the
 * stack, where a handler setting an island would break it.
 *
 * Programs may hold LIVE_PROGRAMS_MAX in all (4 each, by the id's range);
 * the rest of LIVE_MAX is kept for the desktop's own, so no program can
 * take Transfers' or Calendar's room.
 */
#define LIVE_PROGRAMS_MAX 24

struct live {
    bool            used;
    bool            hidden;             /* ongoing, without its island      */
    bool            by_person;          /* hidden by the person's X (or bell-
                                           only after one): stays hidden
                                           until its row is clicked or its
                                           end; else it comes back by itself */
    bool            pending;            /* an update waits to be drawn      */
    struct client  *client;             /* a program's (NULL: ours)         */
    notify_live_fn  owner;              /* ours: the handler                */
    uint64_t        id;
    uint32_t        generation;         /* a program's: its events carry it */
    uint64_t        drawn_at;           /* the last update drawn            */
    struct note     n;                  /* the newest state                 */
};

/* Our own owners' calls, made after the change that caused them is
 * complete (a handler may set or clear islands again: never in the
 * middle of island_push or a loop over the stack). */
#define LIVE_DUE_MAX 64

static struct {
    struct live lives[LIVE_MAX];
    uint64_t    applied;                /* updates drawn (the rate limit's check) */
    void      (*hook)(const struct wm_ev_island *e);    /* the scene's      */
    struct { notify_live_fn owner; uint64_t id; uint32_t what, button; } due[LIVE_DUE_MAX];
    int         due_count;
    bool        flushing;
    uint64_t    swept_at;               /* the per-app switches looked at   */
} lv;

uint64_t notify_live_applied(void)
{
    return lv.applied;
}

void notify_scene_events(void (*hook)(const struct wm_ev_island *e), struct settings *switches)
{
    lv.hook = hook;
    /* The per-app rules on the scene's own switches, the record in memory
     * only (the scene writes nothing of the real session's). */
    if (hook != NULL) {
        settings_close(pa.switches);
        settings_close(pa.file);
        memset(&pa, 0, sizeof pa);
        pa.opened = true;
        pa.switches = switches;
    } else {
        pa.switches = NULL;             /* (the scene's: it closes it) */
        memset(&pa, 0, sizeof pa);
    }
}

static struct live *live_by_seq(uint32_t seq)
{
    for (int k = 0; k < LIVE_MAX; k++)
        if (lv.lives[k].used && lv.lives[k].n.seq == seq)
            return &lv.lives[k];
    return NULL;
}

static struct live *live_find(struct client *c, notify_live_fn owner, uint64_t id)
{
    for (int k = 0; k < LIVE_MAX; k++) {
        struct live *l = &lv.lives[k];
        if (l->used && l->client == c && l->owner == owner && l->id == id)
            return l;
    }
    return NULL;
}

/* A program's island `id` of `generation` ended: a SET still carrying
 * that generation was sent before the program heard, and is dropped. */
static void live_ended(struct client *c, uint64_t id, uint32_t generation)
{
    if (id >= WM_ISLANDS_PER_PROGRAM)
        return;
    c->islands_ended |= (uint8_t)(1u << id);
    c->islands_ended_gen[id] = generation;
}

/* Tell the owner. A program: WM_EV_ISLAND on its event port at once
 * (never waited on: a full port loses it, as any event), with the
 * island's generation. Ours: the handler, queued for live_flush. */
static void live_tell(struct client *c, notify_live_fn owner, uint64_t id, uint32_t generation,
                      uint32_t what, uint32_t button, int32_t error, uint32_t rule)
{
    if (c != NULL) {
        if ((what == WM_ISLAND_EV_CLOSED || what == WM_ISLAND_EV_ENDED) && generation != 0)
            live_ended(c, id, generation);
        struct wm_ev_island e = {
            .header = { WM_EV_ISLAND, 0 },
            .id = (uint32_t)id, .what = what, .button = button, .error = error, .rule = rule,
            .generation = generation,
        };
        if (lv.hook != NULL)
            lv.hook(&e);
        else
            client_send(c, &e, sizeof e, -1);
    } else if (owner != NULL) {
        if (lv.due_count == LIVE_DUE_MAX) {
            /* (never with the desktop's few owners: an assertion that
             * speaks rather than calling a handler mid-change) */
            program_log(LOG_PROBLEM, "desktop: an island's answer to its owner lost (queue full)");
            return;
        }
        lv.due[lv.due_count].owner = owner;
        lv.due[lv.due_count].id = id;
        lv.due[lv.due_count].what = what;
        lv.due[lv.due_count].button = button;
        lv.due_count++;
    }
}

/* Our owners' queued calls, in order (one may queue more: those too).
 * Every way in from outside ends with it. */
static void live_flush(void)
{
    if (lv.flushing)
        return;                         /* (a handler's own call: the loop goes on) */
    lv.flushing = true;
    for (int k = 0; k < lv.due_count; k++)
        lv.due[k].owner(lv.due[k].id, lv.due[k].what, lv.due[k].button);
    lv.due_count = 0;
    lv.flushing = false;
}

static void live_free(struct live *l)
{
    memset(l, 0, sizeof *l);
}

/* Its island left the screen (island_gone). */
static void live_island_gone(uint32_t seq, enum gone_why why)
{
    struct live *l = live_by_seq(seq);
    if (l == NULL)
        return;
    struct client *c = l->client;
    notify_live_fn owner = l->owner;
    uint64_t id = l->id;
    uint32_t gen = l->generation;
    bool ongoing = (l->n.flags & WM_ISLAND_ONGOING) != 0;
    bool by_hand = why == GONE_X || why == GONE_OPENED;
    /* X on an ongoing PROGRESS island only hides it (the copy goes on);
     * X on anything else, and every other end of a non-ongoing one, ends
     * it. An ongoing one taken away by the rest (pop-ups off, let go) is
     * hidden, and comes back when it may (lives_return). */
    if (ongoing && why != GONE_BUTTON && (!by_hand || l->n.kind == WM_ISLAND_PROGRESS)) {
        l->hidden = true;
        l->by_person = by_hand;
        l->pending = false;
        live_tell(c, owner, id, gen, WM_ISLAND_EV_HIDDEN, 0, 0, 0);
        return;
    }
    live_free(l);
    /* Closed by the person's X: that program's next new islands go to the
     * bell only for a while - an island closed can't come straight back
     * as a new one (protocol.h LIMITS ON A PROGRAM). */
    if (why == GONE_X && c != NULL)
        c->islands_quiet_until = desktop.now + WM_ISLAND_QUIET_MS;
    live_tell(c, owner, id, gen, by_hand ? WM_ISLAND_EV_CLOSED : WM_ISLAND_EV_ENDED, 0, 0, 0);
}

/* The person pressed button `button` of the live island `seq` (only from
 * notify_pointer). A message or reminder goes with the press (and its
 * owner hears ENDED after BUTTON); a progress island stays - its owner
 * answers with an update (Stop -> "Stopped"). */
static void live_button(uint32_t seq, uint32_t button)
{
    struct live *l = live_by_seq(seq);
    if (l == NULL || button >= WM_ISLAND_BUTTONS || l->n.buttons[button][0] == '\0')
        return;
    struct client *c = l->client;
    notify_live_fn owner = l->owner;
    uint64_t id = l->id;
    uint32_t gen = l->generation;
    bool goes = l->n.kind != WM_ISLAND_PROGRESS;
    if (goes) {
        int k = island_find(seq);
        if (k >= 0)
            island_remove(k);
        live_free(l);
        islands_changed();
    }
    live_tell(c, owner, id, gen, WM_ISLAND_EV_BUTTON, button, 0, 0);
    if (goes)
        live_tell(c, owner, id, gen, WM_ISLAND_EV_ENDED, 0, 0, 0);
}

/* The bell's entry of `seq`, changed in place to `n` (if it is still in
 * the list: the 20 newest are kept). */
static void bell_update(const struct note *n)
{
    for (int k = 0; k < nt.count; k++)
        if (nt.history[k].seq == n->seq) {
            nt.history[k] = *n;
            if (popup.kind == POPUP_NOTIFY)
                damage(popup.rect);
            return;
        }
}

static uint64_t popup_ms(const struct note *n);

/* Draw the newest state: into its island, repainted. A change of
 * ONGOING or URGENT is drawn here too (never before the redraw limit
 * allows): its time starts again (the person's pop-up time from now, or
 * until it is over) and its place in the stack follows its new rank. */
static void live_apply(struct live *l)
{
    l->pending = false;
    l->drawn_at = desktop.now != 0 ? desktop.now : 1;
    lv.applied++;
    int k = island_find(l->n.seq);
    if (k < 0)
        return;
    struct island *i = &is.q[k];
    damage(island_reach(shown_rect(i)));
    uint8_t changed = (uint8_t)((i->n.flags ^ l->n.flags) & (WM_ISLAND_ONGOING | WM_ISLAND_URGENT));
    i->n = l->n;
    if (i->button_hover >= 0 && l->n.buttons[i->button_hover][0] == '\0')
        i->button_hover = -1;           /* that button is gone */
    if (i->button_down >= 0 && l->n.buttons[i->button_down][0] == '\0')
        i->button_down = -1;
    if (changed) {
        i->deadline = 0;
        uint64_t ms = popup_ms(&l->n);
        i->left = ms == 0 ? ISLAND_FOREVER : ms;
        if (changed & WM_ISLAND_URGENT)
            island_rank_again(k);
    }
    islands_changed();                  /* its width may have grown */
    k = island_find(l->n.seq);
    if (k >= 0)
        damage(island_reach(shown_rect(&is.q[k])));
}

/* Pop-ups now? And for how long (0: until closed). */
static bool popup_allowed(void)
{
    if (!is.read)
        islands_settings();
    bool dnd = settings_get_bool(desktop.settings, "notifications", "do_not_disturb", false);
    return prefs_popup_shown(is.popups, dnd);
}

static bool breaks_through(const char *subject);

/* ... and for this island: also an urgent live island of a program the
 * person lets through Do Not Disturb (K1320; Settings > Notifications >
 * Apps) - never an agent's, never with pop-ups off, never another kind. */
static bool popup_allowed_for(const struct note *n)
{
    if (popup_allowed())
        return true;
    if (!n->live || !(n->flags & WM_ISLAND_URGENT) || n->agent || n->subject[0] == '\0' ||
        !is.popups)
        return false;
    return breaks_through(n->subject);
}

static uint64_t popup_ms(const struct note *n)
{
    if (n->flags & (WM_ISLAND_ONGOING | WM_ISLAND_URGENT))
        return 0;                       /* until it is over, or closed */
    return prefs_popup_ms(
        settings_get_int(desktop.settings, "notifications", "toast_seconds",
                         PREFS_TOAST_SECONDS_DEFAULT),
        settings_get_bool(desktop.settings, "notifications", "toast_until_closed", false));
}

static struct note *note_insert(const struct note *tmpl);

/* The message's state into n (the rest of n kept). */
static void note_from_set(struct note *n, const struct wm_island_set *m)
{
    copy_shown(n->title, m->title, sizeof n->title);
    copy_shown(n->body, m->body, sizeof n->body);
    copy_clean(n->icon, m->icon, sizeof n->icon);
    n->kind = m->kind;
    n->flags = m->flags;
    n->progress = m->progress;
    n->seconds_left = m->seconds_left;
    for (int b = 0; b < WM_ISLAND_BUTTONS; b++)
        copy_shown(n->buttons[b], m->buttons[b], sizeof n->buttons[b]);
    n->live = true;
}

/* Make or change a live island (m checked already). New ones need the
 * sender's name, agent mark and what a double-click opens; `quiet`: the
 * sender is in its bell-only time (after an X), so a new one doesn't pop
 * up. 0, or -ENOSPC (*rule WM_ISLAND_RULE_LIMIT). */
static int live_set(struct client *c, notify_live_fn owner, uint64_t id,
                    const struct wm_island_set *m, const char *subject, int64_t pid, bool agent,
                    const char *agent_name, enum notify_open open, const char *command,
                    bool quiet, uint32_t *rule)
{
    *rule = WM_ISLAND_RULE_NONE;
    struct live *l = live_find(c, owner, id);
    if (l == NULL) {
        int programs = 0;
        for (int k = 0; k < LIVE_MAX; k++) {
            if (!lv.lives[k].used && l == NULL)
                l = &lv.lives[k];
            programs += lv.lives[k].used && lv.lives[k].client != NULL;
        }
        if (l == NULL || (c != NULL && programs >= LIVE_PROGRAMS_MAX)) {
            *rule = WM_ISLAND_RULE_LIMIT;
            return -ENOSPC;
        }
        struct note n;
        memset(&n, 0, sizeof n);
        note_from_set(&n, m);
        copy_clean(n.subject, subject, sizeof n.subject);
        n.pid = pid;
        n.agent = agent;
        copy_shown(n.agent_name, agent_name, sizeof n.agent_name);
        n.open = (uint8_t)open;
        copy_clean(n.command, command, sizeof n.command);
        memset(l, 0, sizeof *l);
        l->used = true;
        l->client = c;
        l->owner = owner;
        l->id = id;
        l->generation = m->generation;
        l->n = *note_insert(&n);        /* the bell's entry: its seq and time */
        l->drawn_at = desktop.now;
        if (popup_allowed_for(&l->n) && !quiet) {
            island_push(&l->n, popup_ms(&l->n));
        } else if (l->n.flags & WM_ISLAND_ONGOING) {
            l->hidden = true;           /* the bell's list; back when it may */
            l->by_person = quiet;       /* (after an X: only by its row) */
        } else {
            uint32_t gen = l->generation;
            live_free(l);               /* the bell only: over at once */
            live_tell(c, owner, id, gen, WM_ISLAND_EV_ENDED, 0, 0, 0);
        }
        return 0;
    }
    struct note was = l->n;
    note_from_set(&l->n, m);
    bell_update(&l->n);
    bool was_ongoing = (was.flags & WM_ISLAND_ONGOING) != 0;
    bool ongoing = (l->n.flags & WM_ISLAND_ONGOING) != 0;
    int k = island_find(l->n.seq);
    if (k >= 0) {
        /* every change waits for the redraw limit, its end and a change
         * of urgency too (live_apply restarts its time and ranks it) */
        if (desktop.now - l->drawn_at >= ISLAND_REDRAW_MS)
            live_apply(l);
        else
            l->pending = true;          /* notify_tick draws the newest */
        return 0;
    }
    if (was_ongoing && !ongoing) {
        /* Its end, while hidden or never shown: pops up, if pop-ups may */
        l->hidden = false;
        l->by_person = false;
        l->pending = false;
        if (popup_allowed_for(&l->n)) {
            island_push(&l->n, popup_ms(&l->n));
        } else {
            uint32_t gen = l->generation;
            live_free(l);
            live_tell(c, owner, id, gen, WM_ISLAND_EV_ENDED, 0, 0, 0);
        }
    }
    return 0;
}

/* Take it away: off the screen now, its last state in the bell's list. */
static void live_clear(struct live *l)
{
    if (l == NULL)
        return;
    int k = island_find(l->n.seq);
    live_free(l);
    if (k >= 0) {
        island_remove(k);
        islands_changed();
    }
}

/* A hidden ongoing island that went by the rules, not by the person
 * (pop-ups off or Do Not Disturb when it came or later, pushed out of a
 * full stack) comes back as soon as pop-ups may show and there is room:
 * a reminder must not be lost in the bell's list for the session. */
static void lives_return(void)
{
    if (!is.read)
        islands_settings();
    if (!is.popups)
        return;                         /* (nothing breaks through that) */
    bool all = popup_allowed();
    for (int k = 0; k < LIVE_MAX && is.count < ISLANDS_MAX; k++) {
        struct live *l = &lv.lives[k];
        if (!l->used || !l->hidden || l->by_person || island_find(l->n.seq) >= 0 ||
            (!all && !popup_allowed_for(&l->n)))
            continue;
        l->hidden = false;
        island_push(&l->n, popup_ms(&l->n));
    }
}

/* The person clicked a live island's row in the bell's list: a hidden
 * one comes back (its buttons are only on its island). */
static void live_row_clicked(uint32_t seq)
{
    struct live *l = live_by_seq(seq);
    if (l == NULL || !l->hidden || island_find(seq) >= 0)
        return;
    l->hidden = false;
    l->by_person = false;
    island_push(&l->n, popup_ms(&l->n));
}

/* An app the person switched off loses its live islands (within a
 * couple of seconds of the switch: looked at every LIVE_SWEEP_MS). */
#define LIVE_SWEEP_MS 2000
static void lives_switch_sweep(void)
{
    bool any = false;
    for (int k = 0; k < LIVE_MAX && !any; k++)
        any = lv.lives[k].used && lv.lives[k].client != NULL;
    if (!any)
        return;
    per_app_open();
    if (pa.switches != NULL)
        (void)settings_refresh(pa.switches);
    bool gone = false;
    for (int k = 0; k < LIVE_MAX; k++) {
        struct live *l = &lv.lives[k];
        if (!l->used || l->client == NULL || notify_app_allowed(pa.switches, l->n.subject))
            continue;
        struct client *c = l->client;
        uint64_t id = l->id;
        uint32_t gen = l->generation;
        int q = island_find(l->n.seq);
        if (q >= 0)
            island_remove(q);
        live_free(l);
        gone = true;
        if (gen != 0)
            live_ended(c, id, gen);
        live_tell(c, NULL, id, gen, WM_ISLAND_EV_REFUSED, 0, -EPERM, WM_ISLAND_RULE_SWITCHED_OFF);
    }
    if (gone)
        islands_changed();
}

/* Updates waiting for their redraw whose time has come, hidden ones that
 * may come back, the switches; the time until the next look (UINT64_MAX:
 * none). */
static uint64_t lives_tick(void)
{
    uint64_t next = UINT64_MAX;
    for (int k = 0; k < LIVE_MAX; k++) {
        struct live *l = &lv.lives[k];
        if (!l->used || !l->pending)
            continue;
        uint64_t due = l->drawn_at + ISLAND_REDRAW_MS;
        if (desktop.now >= due)
            live_apply(l);
        else if (due - desktop.now < next)
            next = due - desktop.now;
    }
    lives_return();
    bool programs = false, waiting = false;
    for (int k = 0; k < LIVE_MAX; k++) {
        const struct live *l = &lv.lives[k];
        programs |= l->used && l->client != NULL;
        waiting |= l->used && l->hidden && !l->by_person;
    }
    if (programs && desktop.now - lv.swept_at >= LIVE_SWEEP_MS) {
        lv.swept_at = desktop.now;
        lives_switch_sweep();
    }
    if (programs && next > LIVE_SWEEP_MS)
        next = LIVE_SWEEP_MS;
    if (waiting && next > 1000)
        next = 1000;                    /* Do Not Disturb may end: look again */
    return next;
}

static void describe_hidden(char *out, size_t size, size_t *at)
{
    for (int k = 0; k < LIVE_MAX; k++) {
        const struct live *l = &lv.lives[k];
        if (l->used && island_find(l->n.seq) < 0) {
            put(out, size, at, "hidden");
            describe_note(out, size, at, &l->n, NULL);
        }
    }
}

/* Copy `text` into a field of `size` bytes as clean UTF-8: a byte that
 * isn't part of a whole, valid letter becomes '?' (a letter cut short at
 * the very end is dropped), a control (C0, DEL, C1) a space, and the
 * copy is cut on a whole letter. What a file's name
 * or an event's title holds is not ours to trust, and an island refused
 * for it would be no island at all. */
static void copy_text(char *out, size_t size, const char *text)
{
    size_t o = 0;
    const unsigned char *p = (const unsigned char *)(text != NULL ? text : "");
    while (*p != '\0') {
        unsigned char c = *p;
        size_t n = c < 0x80 ? 1 : c >= 0xC2 && c <= 0xDF ? 2 : c >= 0xE0 && c <= 0xEF ? 3
                 : c >= 0xF0 && c <= 0xF4 ? 4 : 0;
        uint32_t code = n == 1 ? c : n == 2 ? c & 0x1Fu : n == 3 ? c & 0x0Fu : c & 0x07u;
        bool ok = n > 0, cut = false;
        for (size_t k = 1; ok && k < n; k++) {
            if ((p[k] & 0xC0) != 0x80) {
                ok = false;
                cut = p[k] == '\0';    /* a letter cut off at the end */
            } else {
                code = code << 6 | (p[k] & 0x3Fu);
            }
        }
        if (cut)
            break;                      /* (someone's cut text: dropped) */
        if (ok && ((n == 3 && code < 0x800) || (n == 4 && code < 0x10000) || code > 0x10FFFF ||
                   (code >= 0xD800 && code <= 0xDFFF)))
            ok = false;
        char repl = 0;
        if (!ok) {
            repl = '?';
            n = 1;
        } else if (code < 0x20 || code == 0x7F || (code >= 0x80 && code <= 0x9F)) {
            repl = ' ';
        }
        size_t put_n = repl != 0 ? 1 : n;
        if (o + put_n >= size)
            break;                      /* only whole letters */
        if (repl != 0)
            out[o++] = repl;
        else
            for (size_t k = 0; k < n; k++)
                out[o++] = (char)p[k];
        p += n;
    }
    if (size > 0)
        out[o] = '\0';
}

void notify_live_fill(struct wm_island_set *m, uint8_t kind, uint8_t flags, uint16_t progress,
                      uint32_t seconds_left, const char *title, const char *body,
                      const char *icon, const char *button0, const char *button1)
{
    memset(m, 0, sizeof *m);
    m->header.type = WM_ISLAND_SET;
    m->kind = kind;
    m->flags = flags;
    m->progress = kind == WM_ISLAND_PROGRESS ? progress : WM_ISLAND_NO_PROGRESS;
    /* zero-friendly as the library's wm_island_build: 0 seconds is none */
    m->seconds_left = kind == WM_ISLAND_PROGRESS && seconds_left != 0 ? seconds_left
                                                                      : WM_ISLAND_NO_TIME;
    copy_text(m->title, sizeof m->title, title);
    if (m->title[0] == '\0')
        strlcpy(m->title, "?", sizeof m->title);    /* a title is required */
    copy_text(m->body, sizeof m->body, body);
    copy_text(m->buttons[0], sizeof m->buttons[0], button0);
    copy_text(m->buttons[1], sizeof m->buttons[1], button1);
    if (m->buttons[0][0] == '\0' && m->buttons[1][0] != '\0') {
        memcpy(m->buttons[0], m->buttons[1], sizeof m->buttons[0]);
        memset(m->buttons[1], 0, sizeof m->buttons[1]);
    }
    /* an icon's name: a-z 0-9 - _ or none (the information icon) */
    size_t o = 0;
    for (const char *p = icon != NULL ? icon : ""; *p != '\0' && o + 1 < sizeof m->icon; p++) {
        char c = *p;
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_')) {
            o = 0;
            break;
        }
        m->icon[o++] = c;
    }
    memset(m->icon + o, 0, sizeof m->icon - o);
}

int notify_live_set(notify_live_fn owner, uint64_t id, const struct wm_island_set *m,
                    enum notify_open open, const char *command)
{
    if (owner == NULL || m == NULL)
        return -EINVAL;
    /* the wire's id range is a program's; ours are the handler's own */
    struct wm_island_set checked = *m;
    checked.id = 0;
    uint32_t why = wm_island_check(&checked, sizeof checked);
    if (why != WM_ISLAND_RULE_NONE) {
        program_log(LOG_PROBLEM, "desktop: an island of its own refused: %s",
                    wm_island_rule_text(why));
        return -EINVAL;
    }
    if (open == NOTIFY_OPEN_SENDER)
        open = NOTIFY_OPEN_NONE;        /* ours have no sender */
    uint32_t rule;
    int err = live_set(NULL, owner, id, &checked, "", 0, false, "", open,
                       open == NOTIFY_OPEN_COMMAND && command != NULL ? command : "", false,
                       &rule);
    live_flush();
    return err;
}

void notify_live_clear(notify_live_fn owner, uint64_t id)
{
    if (owner != NULL)
        live_clear(live_find(NULL, owner, id));
    live_flush();
}

/* The name of agent `id` among those the desktop (the person) may see;
 * "" if it isn't one of them. Asked when an agent's island is new only. */
static const char *agent_name_of(uint32_t id, char out[AGENT_NAME_MAX])
{
    static struct agent_info list[AGENTS_MAX];
    out[0] = '\0';
    long n = agent_list(list, AGENTS_MAX);
    for (long k = 0; k < n && k < AGENTS_MAX; k++)
        if (list[k].id == id) {
            copy_shown(out, list[k].name, AGENT_NAME_MAX);
            break;
        }
    return out;
}

/* A program's SET or CLEAR. `subject` NULL: name it here (the scene
 * gives one). Refusals come back on its port (WM_ISLAND_EV_REFUSED, with
 * the refused message's generation). */
static void island_message(struct client *c, const char *subject, const char *agent_name,
                           bool agent, bool named, const void *data, size_t size)
{
    const struct wm_header *h = data;
    if (h->type == WM_ISLAND_CLEAR) {
        const struct wm_island_clear *m = data;
        if (size == sizeof *m && m->reserved == 0 && m->id < WM_ISLANDS_PER_PROGRAM)
            live_clear(live_find(c, NULL, m->id));
        return;
    }
    const struct wm_island_set *m = data;
    uint32_t id = size >= offsetof(struct wm_island_set, kind) ? m->id : 0;
    uint32_t gen = size >= offsetof(struct wm_island_set, title) ? m->generation : 0;
    uint32_t rule = wm_island_check(m, size);
    if (rule != WM_ISLAND_RULE_NONE) {
        live_tell(c, NULL, id < WM_ISLANDS_PER_PROGRAM ? id : 0, gen, WM_ISLAND_EV_REFUSED, 0,
                  -EINVAL, rule);
        return;
    }
    char name[NOTIFY_SUBJECT_MAX];
    char agent_buf[AGENT_NAME_MAX];
    bool quiet = false;
    struct live *l = live_find(c, NULL, id);
    if (l == NULL && gen != 0 && (c->islands_ended & (1u << id)) &&
        c->islands_ended_gen[id] == gen)
        return;     /* an update of an island that has ended: the end is on its way */
    if (l == NULL) {
        c->islands_ended &= (uint8_t)~(1u << id);
        /* New: at most WM_ISLAND_NEW_MAX in WM_ISLAND_NEW_WINDOW_MS a
         * program (updates are free), before anything is looked up */
        if (c->islands_window_at == 0 ||
            desktop.now - c->islands_window_at >= WM_ISLAND_NEW_WINDOW_MS) {
            c->islands_window_at = desktop.now != 0 ? desktop.now : 1;
            c->islands_new = 0;
        }
        if (c->islands_new >= WM_ISLAND_NEW_MAX) {
            live_tell(c, NULL, id, gen, WM_ISLAND_EV_REFUSED, 0, -EAGAIN, WM_ISLAND_RULE_RATE);
            return;
        }
        c->islands_new++;
        /* Named by the kernel's checked subject, and the person's
         * per-app switch asked (as WM_NOTIFY: notify.c "PER APP"). */
        per_app_open();
        if (!named) {
            if (notify_sender_subject(c->pid, name) < 0) {
                pa.unnamed++;
                live_tell(c, NULL, id, gen, WM_ISLAND_EV_REFUSED, 0, -ESRCH,
                          WM_ISLAND_RULE_UNNAMED);
                return;
            }
            subject = name;
            /* An agent's program is labelled as one: the kernel says which
             * agent sent this message (port_message_info.sender_agent),
             * and its name is looked up among the person's agents (one
             * the desktop may not see is labelled "Agent" alone). */
            agent = desktop.sender_agent != 0;
            agent_name = agent ? agent_name_of(desktop.sender_agent, agent_buf) : "";
        }
        if (pa.switches != NULL)
            (void)settings_refresh(pa.switches);
        int64_t now = 0;
        desktop_unix_time(&now);
        bool allowed = notify_app_allowed(pa.switches, subject);
        (void)notify_record_note(&pa.rec, subject, allowed, now);
        if (!allowed) {
            live_tell(c, NULL, id, gen, WM_ISLAND_EV_REFUSED, 0, -EPERM,
                      WM_ISLAND_RULE_SWITCHED_OFF);
            return;
        }
        quiet = c->islands_quiet_until > desktop.now;
    } else if (l->generation != gen) {
        l->generation = gen;            /* (the program's count moved on: follow it) */
    }
    int err = live_set(c, NULL, id, m, subject != NULL ? subject : "", c->pid, agent,
                       agent_name != NULL ? agent_name : "", NOTIFY_OPEN_SENDER, "", quiet,
                       &rule);
    if (err < 0)
        live_tell(c, NULL, id, gen, WM_ISLAND_EV_REFUSED, 0, err, rule);
}

void notify_island_message(struct client *c, const void *data, size_t size)
{
    if (c != NULL && size >= sizeof(struct wm_header))
        island_message(c, NULL, NULL, false, false, data, size);
    live_flush();
}

void notify_scene_island(struct client *c, const char *subject, const char *agent_name,
                         const void *data, size_t size)
{
    if (c != NULL && size >= sizeof(struct wm_header))
        island_message(c, subject, agent_name, agent_name != NULL, true, data, size);
    live_flush();
}

/* A program closed its connection or died: its islands go at once (no
 * one to tell); the bell's list keeps their last states. */
void notify_client_gone(struct client *c)
{
    bool any = false;
    for (int k = 0; k < LIVE_MAX; k++) {
        struct live *l = &lv.lives[k];
        if (!l->used || l->client != c)
            continue;
        int q = island_find(l->n.seq);
        if (q >= 0)
            island_remove(q);
        live_free(l);
        any = true;
    }
    if (any)
        islands_changed();
}

/* ------------------------------------------------------------ self-test -- */

#define CHECK SELFTEST_CHECK

/* The per-app rules in `root` (`desktop --selftest`): a switched-off
 * sender's notifications dropped and counted, others shown; the switch
 * read again at once; the record saved, read back, and its limit; a real
 * sender (ourselves) named by the kernel; a hostile record file. */
static void k1320_owner(uint64_t id, uint32_t what, uint32_t button)
{
    (void)id;
    (void)what;
    (void)button;
}

void notify_selftest(const char *root)
{
    char dir[FILE_PATH_MAX];
    snprintf(dir, sizeof dir, "%s/notify-config", root);
    CHECK(dir_create(dir) == 0, "made %s", dir);
    settings_close(pa.switches);
    settings_close(pa.file);
    memset(&pa, 0, sizeof pa);
    pa.opened = true;
    pa.switches = settings_open_in(dir, NOTIFY_DOMAIN);
    pa.file = settings_open_in(dir, NOTIFY_RECORD_DOMAIN);
    CHECK(pa.switches != NULL && pa.file != NULL, "the test's settings opened");
    if (pa.switches == NULL || pa.file == NULL)
        return;
    int before = nt.count;

    /* who we are, by the kernel: this program is /bin/desktop */
    char subject[NOTIFY_SUBJECT_MAX];
    CHECK(notify_sender_subject(getpid(), subject) == 0 && strcmp(subject, "bin:desktop") == 0,
          "named %s", subject);
    CHECK(notify_sender_subject(999999, subject) == -ESRCH, "no such sender");

    /* Settings switches "app:chatty" off (another settings object, as
     * the Settings app would) */
    struct settings *other = settings_open_in(dir, NOTIFY_DOMAIN);
    char key[NOTIFY_KEY_SIZE];
    CHECK(notify_key("app:chatty", key) == 0, "a key");
    CHECK(other != NULL && settings_set_bool(other, NOTIFY_SECTION_APPS, key, false) == 0 &&
              settings_save(other) == 0, "switched off");
    CHECK(!notify_from_subject("app:chatty", "Buy now", "50% off", "info"), "dropped");
    CHECK(nt.count == before, "not in the bell's list");
    CHECK(notify_from_subject("bin:files", "Copied", "3 files", "files"), "shown");
    CHECK(nt.count == before + 1 && strcmp(nt.history[0].title, "Copied") == 0, "in the list");
    /* K1350: a right-to-left override (U+202E) and a zero-width space
     * (U+200B) never reach the screen - a title, a body, a live island's
     * title and button, and a file's name in the sender - each shown as
     * U+FFFD; plain text and other languages unchanged */
    CHECK(notify_from_subject("bin:files", "Pay\xE2\x80\xAEnow", "a\xE2\x80\x8B" "b caf\xC3\xA9",
                              "files"), "shown");
    CHECK(strcmp(nt.history[0].title, "Pay\xEF\xBF\xBDnow") == 0 &&
              strcmp(nt.history[0].body, "a\xEF\xBF\xBD" "b caf\xC3\xA9") == 0,
          "the override and the zero-width space shown as U+FFFD: %s / %s",
          nt.history[0].title, nt.history[0].body);
    {
        struct wm_island_set m;
        memset(&m, 0, sizeof m);
        strlcpy(m.title, "Files\xE2\x80\xAE", sizeof m.title);
        strlcpy(m.body, "ok", sizeof m.body);
        strlcpy(m.buttons[0], "\xE2\x80\x8BOpen", sizeof m.buttons[0]);
        struct note ln;
        memset(&ln, 0, sizeof ln);
        note_from_set(&ln, &m);
        CHECK(strcmp(ln.title, "Files\xEF\xBF\xBD") == 0 &&
                  strcmp(ln.buttons[0], "\xEF\xBF\xBDOpen") == 0 && strcmp(ln.body, "ok") == 0,
              "a live island's texts cleaned: %s / %s", ln.title, ln.buttons[0]);
        struct note sn;
        memset(&sn, 0, sizeof sn);
        strlcpy(sn.subject, "bin:evil\xE2\x80\xAEtxt", sizeof sn.subject);
        char words[NOTIFY_SUBJECT_MAX + 4];
        sender_words(&sn, words, sizeof words);
        CHECK(strcmp(words, "\xC2\xB7 evil\xEF\xBF\xBDtxt") == 0, "the sender cleaned: %s", words);
    }
    /* a sender nobody can name (gone already): refused, counted apart
     * (the fresh review: shown, it slipped past its parent's switch) */
    CHECK(!notify_from_subject(NULL, "Ended", "x", "info"), "an unnamed sender refused");
    CHECK(pa.unnamed == 1, "and counted apart");
    notify_from(999999, "Gone", "y", "info");
    CHECK(pa.unnamed == 2 && nt.count == before + 2, "a gone sender's: refused too");
    /* switched back on: counts at once */
    CHECK(settings_set_bool(other, NOTIFY_SECTION_APPS, key, true) == 0 &&
              settings_save(other) == 0, "switched on");
    CHECK(notify_from_subject("app:chatty", "Hello", "again", "info"), "shown now");
    settings_close(other);
    const struct notify_sender *c = notify_record_find(&pa.rec, "app:chatty");
    CHECK(c != NULL && c->shown == 1 && c->dropped == 1, "counted both ways");

    /* the record: not saved twice within NOTIFY_RECORD_SAVE_MS; read back */
    uint64_t was_now = desktop.now;
    desktop.now = 50000;
    pa.saved_at = 0;
    record_save(false);
    CHECK(!pa.rec.dirty, "saved");
    CHECK(notify_from_subject("bin:files", "Again", "", "files"), "shown");
    desktop.now = 50000 + NOTIFY_RECORD_SAVE_MS - 1;
    record_save(false);
    CHECK(pa.rec.dirty, "not saved again so soon");
    desktop.now = 50000 + NOTIFY_RECORD_SAVE_MS;
    record_save(false);
    CHECK(!pa.rec.dirty, "saved after the wait");
    desktop.now = was_now;
    struct settings *again = settings_open_in(dir, NOTIFY_RECORD_DOMAIN);
    static struct notify_record back;
    notify_record_load(again, &back);
    const struct notify_sender *f = notify_record_find(&back, "bin:files");
    c = notify_record_find(&back, "app:chatty");
    CHECK(back.count == 2 && f != NULL && f->shown == 3 && c != NULL && c->dropped == 1,
          "read back: %u senders", back.count);
    /* a hostile file: a key not the subject's, a bad subject, junk counts */
    char k2[NOTIFY_KEY_SIZE];
    CHECK(notify_key("bin:other", k2) == 0, "a key");
    settings_set_string(again, "subject", k2, "bin:pretender");
    settings_set_string(again, "subject", "s0000000000000000", "nonsense");
    settings_set_int(again, "shown", f->key, -5);
    notify_record_load(again, &back);
    f = notify_record_find(&back, "bin:files");
    CHECK(back.count == 2 && notify_record_find(&back, "bin:pretender") == NULL &&
              f != NULL && f->shown == 0, "hostile entries skipped or read as 0");
    settings_close(again);

    /* the limit: senders past NOTIFY_SENDERS_MAX push the oldest out of
     * the file too */
    for (int i = 0; i < NOTIFY_SENDERS_MAX + 3; i++) {
        snprintf(subject, sizeof subject, "bin:p%d", i);
        (void)notify_from_subject(subject, "n", "", "info");
    }
    record_save(true);
    again = settings_open_in(dir, NOTIFY_RECORD_DOMAIN);
    notify_record_load(again, &back);
    CHECK(back.count == NOTIFY_SENDERS_MAX && notify_record_find(&back, "app:chatty") == NULL &&
              notify_record_find(&back, "bin:p66") != NULL, "kept %u", back.count);
    settings_close(again);

    /* K1320: during Do Not Disturb an urgent live island pops up only
     * from an app the person lets through - not an agent's program, not
     * an ordinary island, not with pop-ups off */
    {
        struct settings *was_settings = desktop.settings;
        desktop.settings = settings_open_in(dir, "desktop");
        CHECK(desktop.settings != NULL, "a desktop.conf of the test's");
        settings_set_bool(desktop.settings, "notifications", "do_not_disturb", true);
        islands_settings();
        is.count = 0;                   /* the limit's pop-ups above filled it */
        int base = is.count;
        struct wm_island_set m;
        memset(&m, 0, sizeof m);
        strlcpy(m.title, "Call", sizeof m.title);
        m.kind = WM_ISLAND_MESSAGE;
        m.flags = WM_ISLAND_URGENT | WM_ISLAND_ONGOING;
        m.progress = WM_ISLAND_NO_PROGRESS;
        m.seconds_left = WM_ISLAND_NO_TIME;
        uint32_t rule;
        CHECK(live_set(NULL, k1320_owner, 1, &m, "app:phone", 0, false, NULL,
                       NOTIFY_OPEN_SENDER, "", false, &rule) == 0 && is.count == base,
              "DND: an app not let through stays in the bell's list (%d up)", is.count - base);
        char pk[NOTIFY_KEY_SIZE];
        CHECK(notify_key("app:phone", pk) == 0 &&
                  settings_set_bool(pa.switches, NOTIFY_SECTION_URGENT, pk, true) == 0 &&
                  settings_save(pa.switches) == 0, "let through");
        int set2 = live_set(NULL, k1320_owner, 2, &m, "app:phone", 0, false, NULL,
                            NOTIFY_OPEN_SENDER, "", false, &rule);
        CHECK(set2 == 0 && is.count == base + 1,
              "its urgent island breaks through (%d, %d up, let through %d, pop-ups %d)", set2,
              is.count - base, breaks_through("app:phone"), is.popups);
        CHECK(live_set(NULL, k1320_owner, 3, &m, "app:phone", 0, true, "helper",
                       NOTIFY_OPEN_SENDER, "", false, &rule) == 0 && is.count == base + 1,
              "an agent's program never does (%d up)", is.count - base);
        m.flags = WM_ISLAND_ONGOING;
        CHECK(live_set(NULL, k1320_owner, 4, &m, "app:phone", 0, false, NULL,
                       NOTIFY_OPEN_SENDER, "", false, &rule) == 0 && is.count == base + 1,
              "nor its ordinary one (%d up)", is.count - base);
        CHECK(live_set(NULL, k1320_owner, 5, &m, "app:other", 0, false, NULL,
                       NOTIFY_OPEN_SENDER, "", false, &rule) == 0 && is.count == base + 1,
              "nor another app's");
        m.flags = WM_ISLAND_URGENT | WM_ISLAND_ONGOING;
        settings_set_bool(desktop.settings, "notifications", "popups", false);
        islands_settings();
        CHECK(live_set(NULL, k1320_owner, 6, &m, "app:phone", 0, false, NULL,
                       NOTIFY_OPEN_SENDER, "", false, &rule) == 0 && is.count == base + 1,
              "nor past pop-ups off");
        settings_close(desktop.settings);
        desktop.settings = was_settings;
        islands_settings();
    }

    /* leave the list, the islands and the record as they were */
    nt.count = before;
    is.count = 0;
    memset(lv.lives, 0, sizeof lv.lives);
    settings_close(pa.switches);
    settings_close(pa.file);
    memset(&pa, 0, sizeof pa);
}
#undef CHECK

const struct notify_record *notify_record_now(uint64_t *unnamed)
{
    per_app_open();
    if (unnamed != NULL)
        *unnamed = pa.unnamed;
    return &pa.rec;
}

static uint64_t tick_do(void)
{
    uint64_t next = UINT64_MAX;
    if (pa.rec.dirty) {
        record_save(false);
        if (pa.rec.dirty && pa.file != NULL)
            next = pa.saved_at + NOTIFY_RECORD_SAVE_MS > desktop.now
                       ? pa.saved_at + NOTIFY_RECORD_SAVE_MS - desktop.now : 1;
    }
    uint64_t live_next = lives_tick();  /* updates waiting for their redraw */
    if (live_next < next)
        next = live_next;
    uint64_t media_next = media_tick(); /* the media island: its grow, its times */
    if (media_next < next)
        next = media_next;
    bool gone = false;
    for (int k = is.count - 1; k >= 0; k--)
        if (is.q[k].deadline != 0 && desktop.now >= is.q[k].deadline) {
            island_gone(k, GONE_TIME);
            gone = true;
        }
    if (gone)
        islands_changed();
    else
        islands_layout();
    for (int k = 0; k < is.count; k++) {
        const struct island *i = &is.q[k];
        if (i->deadline != 0 && i->deadline - desktop.now < next)
            next = i->deadline - desktop.now;
        if (moving(i)) {
            damage(island_reach(gfx_rect_union(i->from, i->target)));
            if (next > FRAME_MS)
                next = FRAME_MS;
        }
        /* a busy ring turns (only its box is drawn again); with reduce
         * motion it stands still and costs nothing */
        if (i->up && i->placed && i->n.kind == WM_ISLAND_PROGRESS &&
            i->n.progress == WM_ISLAND_BUSY && look.motion_long != 0) {
            damage(ring_box(shown_rect(i)));
            if (next > ISLAND_BUSY_FRAME_MS)
                next = ISLAND_BUSY_FRAME_MS;
        }
    }
    return next;
}


/* ------------------------------------------------------- a notification -- */

/* Into the bell's list, newest first: a copy of tmpl with its own seq
 * and time. The new entry (the bell's [0]). */
static struct note *note_insert(const struct note *tmpl)
{
    if (nt.count == HISTORY)
        nt.count--;                     /* the oldest goes */
    memmove(&nt.history[1], &nt.history[0], (size_t)nt.count * sizeof nt.history[0]);
    nt.count++;
    struct note *n = &nt.history[0];
    *n = *tmpl;
    if (++nt.seq == 0)
        nt.seq = 1;                     /* 0 is "no island" */
    n->seq = nt.seq;
    int64_t seconds = 0;
    desktop_unix_time(&seconds);
    struct date_time dt;
    time_from_unix(seconds, &dt);
    snprintf(n->when, sizeof n->when, "%02u:%02u", dt.hour, dt.minute);
    if (nt.unseen < 99)
        nt.unseen++;
    if (popup.kind == POPUP_NOTIFY)
        damage(popup.rect);
    damage(bar_rect());
    return n;
}

/* Into the bell's list, and up as an island unless pop-ups are off or Do
 * Not Disturb is on. */
static void notify_note(const char *title, const char *body, const char *icon,
                        const char *subject, int64_t pid, enum notify_open open,
                        const char *command, const char *agent_name)
{
    struct note t;
    memset(&t, 0, sizeof t);
    copy_shown(t.title, title, sizeof t.title);
    copy_shown(t.body, body, sizeof t.body);
    copy_clean(t.icon, icon, sizeof t.icon);
    copy_clean(t.subject, subject, sizeof t.subject);
    t.pid = pid;
    t.open = (uint8_t)open;
    copy_clean(t.command, command, sizeof t.command);
    t.kind = WM_ISLAND_MESSAGE;
    t.progress = WM_ISLAND_NO_PROGRESS;
    t.seconds_left = WM_ISLAND_NO_TIME;
    t.agent = agent_name != NULL;
    copy_shown(t.agent_name, agent_name, sizeof t.agent_name);
    struct note *n = note_insert(&t);
    if (popup_allowed())
        island_push(n, popup_ms(n));
    live_flush();                       /* (one it pushed out: its owner hears) */
}

void notify(const char *title, const char *body, const char *icon)
{
    notify_note(title, body, icon, "", 0, NOTIFY_OPEN_NONE, "", NULL);
}

void notify_open(const char *title, const char *body, const char *icon, enum notify_open open,
                 const char *command)
{
    if (open == NOTIFY_OPEN_SENDER)
        open = NOTIFY_OPEN_NONE;        /* the desktop's own have no sender */
    if (open == NOTIFY_OPEN_COMMAND && (command == NULL || command[0] == '\0'))
        open = NOTIFY_OPEN_NONE;
    notify_note(title, body, icon, "", 0, open, open == NOTIFY_OPEN_COMMAND ? command : "",
                NULL);
}

/* ------------------------------------------------------------ the list -- */

static struct gfx_rect clear_rect(void)
{
    struct gfx_rect p = popup.rect;
    int32_t w = gfx_text_width(desktop.font, "Clear all") + 16;
    return gfx_rect_make(p.x + p.w - 12 - w, p.y + 10, w, 24);
}

static struct gfx_rect row_rect(int i)
{
    struct gfx_rect p = popup.rect;
    return gfx_rect_make(p.x + 6, p.y + HEADER_H + i * ROW_H, p.w - 12, ROW_H);
}

static int rows_fit(void)
{
    return (popup.rect.h - HEADER_H - 6) / ROW_H;
}

void draw_bell(struct gfx_surface *s, float cx, float cy, uint32_t color)
{
    /* The dome, the rim and the clapper. */
    gfx_draw_line_smooth(s, cx - 5.0f, cy + 3.0f, cx - 5.0f, cy - 2.0f, 1.6f, color);
    gfx_draw_line_smooth(s, cx + 5.0f, cy + 3.0f, cx + 5.0f, cy - 2.0f, 1.6f, color);
    gfx_draw_line_smooth(s, cx - 5.0f, cy - 2.0f, cx - 2.5f, cy - 5.5f, 1.6f, color);
    gfx_draw_line_smooth(s, cx + 5.0f, cy - 2.0f, cx + 2.5f, cy - 5.5f, 1.6f, color);
    gfx_draw_line_smooth(s, cx - 2.5f, cy - 5.5f, cx + 2.5f, cy - 5.5f, 1.6f, color);
    gfx_draw_line_smooth(s, cx - 7.0f, cy + 3.5f, cx + 7.0f, cy + 3.5f, 1.6f, color);
    gfx_fill_circle(s, cx, cy + 6.0f, 1.8f, color);
    gfx_fill_circle(s, cx, cy - 6.8f, 1.1f, color);
}

/* A row of the bell's list: as before the islands (unchanged, K1310). */
static void draw_note(struct gfx_surface *s, const struct note *n, struct gfx_rect r)
{
    const struct app_icon *icon = icon_get(n->icon[0] != '\0' ? n->icon : "info");
    gfx_blit_scaled(s, gfx_rect_make(r.x + 14, r.y + 14, 32, 32), &icon->medium,
                    gfx_surface_rect(&icon->medium), GFX_SCALE_SMOOTH | GFX_SCALE_BLEND);
    int32_t tx = r.x + 58, tw = r.w - 58 - 12;
    /* K1310 step 2: an agent's is marked as such beside its time; a
     * progress island's line is its state ("64% · 3 min left") */
    char when[24];
    snprintf(when, sizeof when, "%s%s", n->agent ? "Agent \xC2\xB7 " : "", n->when);
    int32_t when_w = gfx_text_width(desktop.font_small, when) + 4;
    gfx_draw_text_in(s, desktop.font_bold, gfx_rect_make(tx, r.y + 10, tw - when_w - 6, 20),
                     n->title, GFX_ALIGN_LEFT, FLAT_TEXT);
    gfx_draw_text_in(s, desktop.font_small, gfx_rect_make(tx + tw - when_w, r.y + 10, when_w, 20),
                     when, GFX_ALIGN_RIGHT, FLAT_TEXT_DIM);
    char line[WM_NOTIFY_BODY_MAX + 64];
    note_line(n, line, sizeof line);
    gfx_draw_text_wrapped(s, desktop.font, gfx_rect_make(tx, r.y + 30, tw, r.h - 34), line,
                          GFX_ALIGN_LEFT, FLAT_TEXT_DIM);
}

static void center_draw(struct gfx_surface *s)
{
    struct gfx_rect p = popup.rect;
    draw_popup_shadow(s, p, 10);
    draw_flyout(s, p, 10);
    gfx_draw_text_in(s, desktop.font_bold, gfx_rect_make(p.x + 16, p.y + 10, 200, 24),
                     "Notifications", GFX_ALIGN_LEFT, FLAT_TEXT);
    if (nt.count == 0) {
        draw_bell(s, (float)p.x + (float)p.w / 2.0f, (float)p.y + 74.0f, FLAT_TEXT_DIM);
        gfx_draw_text_in(s, desktop.font, gfx_rect_make(p.x, p.y + 92, p.w, 22),
                         "No notifications", GFX_ALIGN_CENTER, FLAT_TEXT_DIM);
        return;
    }
    struct gfx_rect c = clear_rect();
    if (nt.clear_hover)
        draw_flat_hover(s, c, 6, false);
    gfx_draw_text_in(s, desktop.font, c, "Clear all", GFX_ALIGN_CENTER, FLAT_ACCENT);
    gfx_draw_hline(s, p.x + 12, p.y + HEADER_H - 4, p.w - 24, look.separator);
    int fit = rows_fit();
    for (int i = 0; i < nt.count && i < fit; i++) {
        struct gfx_rect r = row_rect(i);
        if (i == nt.hover)
            draw_flat_hover(s, r, 8, false);
        draw_note(s, &nt.history[i], r);
    }
}

static bool center_pointer_do(const struct input_event *e)
{
    int hover = -1;
    for (int i = 0; i < nt.count && i < rows_fit(); i++)
        if (gfx_rect_contains(row_rect(i), e->x, e->y))
            hover = i;
    bool on_clear = nt.count > 0 && gfx_rect_contains(clear_rect(), e->x, e->y);
    if (hover != nt.hover || on_clear != nt.clear_hover) {
        nt.hover = hover;
        nt.clear_hover = on_clear;
        damage(popup.rect);
    }
    bool up = (e->changed & BUTTON_LEFT) && !(e->buttons & BUTTON_LEFT);
    if (up && on_clear) {
        /* Clear all forgets what is over; a live island still going (an
         * ongoing one) keeps its row, as a running copy is not "read" */
        int kept = 0;
        for (int k = 0; k < nt.count; k++) {
            const struct live *l = live_by_seq(nt.history[k].seq);
            if (l != NULL && (l->n.flags & WM_ISLAND_ONGOING))
                nt.history[kept++] = nt.history[k];
        }
        nt.count = kept;
        nt.hover = -1;
        islands_clear();                /* nothing left to pop up either */
        popup_close();
    } else if (up && hover >= 0) {
        /* A click on one forgets it, and its island if it is waiting -
         * but not a live one still going (its row is its state): a hidden
         * one's island comes back instead, buttons and X with it (a
         * reminder hidden while Do Not Disturb was on can be snoozed or
         * dismissed from there). */
        const struct live *l = live_by_seq(nt.history[hover].seq);
        if (l != NULL && (l->n.flags & WM_ISLAND_ONGOING)) {
            if (l->hidden) {
                live_row_clicked(l->n.seq);
                popup_close();
            }
        } else {
            island_gone(island_find(nt.history[hover].seq), GONE_BELL);
            memmove(&nt.history[hover], &nt.history[hover + 1],
                    (size_t)(nt.count - hover - 1) * sizeof nt.history[0]);
            nt.count--;
            nt.hover = -1;
            islands_changed();
            damage(popup.rect);
        }
    }
    return true;
}

/* (the popup's pointer: owners hear after the list's change, live_flush) */
static bool center_pointer(const struct input_event *e)
{
    bool taken = center_pointer_do(e);
    live_flush();
    return taken;
}

static bool center_key(const struct input_event *e)
{
    if (e->action != KEY_ACTION_RELEASE && e->key == KEY_ESCAPE)
        popup_close();
    return true;
}

static void center_closed(void)
{
    damage(bar_rect());
}

static void center_toggle_do(struct gfx_rect anchor)
{
    if (popup.kind == POPUP_NOTIFY) {
        popup_close();
        return;
    }
    /* Opening the list: everything in it has been seen, and the islands
     * would only repeat it (the privacy island is not in the list, and
     * stays). */
    nt.unseen = 0;
    islands_clear();
    int shown = nt.count < 7 ? nt.count : 7;
    int32_t h = nt.count == 0 ? 136 : HEADER_H + shown * ROW_H + 6;
    int32_t x = anchor.x + anchor.w / 2 - CENTER_W / 2;
    if (x + CENTER_W > desktop.width - 4)
        x = desktop.width - 4 - CENTER_W;
    if (x < 4)
        x = 4;
    struct gfx_rect place = desktop.layout == LAYOUT_CLASSIC
        ? gfx_rect_make(x, desktop.work.y + desktop.work.h - 4 - h, CENTER_W, h)
        : panel_flyout(anchor, x, CENTER_W, h);
    nt.hover = -1;
    nt.clear_hover = false;
    struct popup p = {
        .kind = POPUP_NOTIFY,
        .rect = place,
        .draw = center_draw,
        .pointer = center_pointer,
        .key = center_key,
        .closed = center_closed,
    };
    popup_open(&p);
    damage(bar_rect());
}

/* ------------------------------------------------------ the shell scene -- */

void notify_scene_from(const char *subject, int64_t pid, const char *title, const char *body,
                       const char *icon)
{
    notify_note(title, body, icon, subject, pid, NOTIFY_OPEN_SENDER, "", NULL);
}

int notify_bell_count(void)
{
    return nt.count;
}

/* The shell scene's: where the island titled `title` is drawn now, and
 * its button `button` (empty: no such island, or no such button). */
struct gfx_rect notify_scene_island_rect(const char *title, int button)
{
    for (int k = 0; k < is.count; k++) {
        const struct island *i = &is.q[k];
        if (!i->up || strcmp(i->n.title, title) != 0)
            continue;
        struct gfx_rect r = shown_rect(i);
        if (button < 0)
            return r;
        if (button >= WM_ISLAND_BUTTONS)
            break;
        struct gfx_rect pills[WM_ISLAND_BUTTONS];
        button_rects(r, &i->n, pills);
        return pills[button];
    }
    return gfx_rect_make(0, 0, 0, 0);
}

struct gfx_rect notify_scene_row_rect(int row)
{
    if (popup.kind != POPUP_NOTIFY || row < 0 || row >= nt.count || row >= rows_fit())
        return gfx_rect_make(0, 0, 0, 0);
    return row_rect(row);
}

void notify_scene_reset(void)
{
    nt.count = 0;
    nt.unseen = 0;
    is.count = 0;
    memset(lv.lives, 0, sizeof lv.lives);   /* (the scene's made-up owners) */
    lv.due_count = 0;
    lv.swept_at = 0;
    is.click_seq = 0;
    islands_settings();
    islands_changed();
}

/* ------------------------------------------------------ the ways in -- */
/* Each ends with live_flush: our own owners (Transfers, Calendar) hear of
 * their islands only after the change is complete (live_tell). */

bool notify_pointer(const struct input_event *e)
{
    bool taken = pointer_do(e);
    live_flush();
    return taken;
}

uint64_t notify_tick(void)
{
    uint64_t next = tick_do();
    live_flush();
    return next;
}

void notify_settings_changed(void)
{
    settings_changed_do();
    live_flush();
}

void notify_center_toggle(struct gfx_rect anchor)
{
    center_toggle_do(anchor);
    live_flush();
}

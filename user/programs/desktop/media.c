/*
 * media.c - media sessions and the media island (K1310 step 3; wm/protocol.h
 * "MEDIA SESSIONS", docs/NOTIFICATIONS.md section 10).
 *
 * A program that plays sound (Music) tells the desktop what it plays:
 * WM_MEDIA_SET (title, artist, album, playing or paused, where it is, how
 * long, which controls it answers), WM_MEDIA_ART (a cover of at most
 * 128 x 128 in shared memory) and WM_MEDIA_CLEAR. One session per
 * program; it goes when the program does. The desktop shows ONE of them -
 * the one that last started playing - as the media island, the first
 * island after the privacy one, counted in notify.c's three:
 *
 *   compact (while it plays)               opened (the pointer over it)
 *   +-----------------------------------+  +------------------------------------------+
 *   | [art] Northern Lights · The Q… (>) (X) |  | +------+  Northern Lights           (X) |
 *   +-----------------------------------+  | | art  |  The Quiet Hours · Music          |
 *                                          | |      |  ======o-----------------------    |
 *                                          | +------+  1:23                     3:34     |
 *                                          |           |<< (||) >>|   <) ===o----       |
 *                                          +------------------------------------------+
 *
 * It grows when the pointer comes over it (over the theme's long motion,
 * at once with reduce motion) and shrinks back COLLAPSE_MS after the
 * pointer left. Its buttons are previous, play/pause and next, each only
 * if the session offers it; the progress line takes a press and a drag
 * (WM_MEDIA_CAN_SEEK with a known length) and says where on release. The
 * volume slider beside them (K1371; the owner's mock-up had one) is the
 * program's own volume - AUDIO_PROGRAM_VOLUME, the very value of its row
 * in the sound flyout's Apps list (volume.c: volume_program_get/set) - set
 * by a press and a drag, as the flyout's; greyed without a knob while the
 * kernel lists no sound stream of the program (nothing to set). Only the
 * person's pointer moves it (below); an agent reads it (media_describe:
 * volume=, and "Volume" among the person's actions). A
 * double-click on the island (not on a control) opens the sender - its
 * window, or its app started - from the kernel-checked subject, never from
 * what the message says; the island stays (it is the app's view, not a
 * notification). X hides the program's island until its next track or
 * until the person presses play on it (a media key) - kept with the
 * program (struct client), so a CLEAR and a new SET, or the program's own
 * PLAYING, never undo it. The compact island names the sender ("· Music",
 * muted, as a program's islands do) and says "Agent NAME" for an agent's
 * program (docs/AI.md 3.1).
 *
 * WHEN IT SHOWS (decided with the owner's "all the time while music
 * plays"): while the session plays; for WM_MEDIA_PAUSED_KEEP_MS (2
 * minutes) after it paused - long enough to answer the door and press
 * play on the island, short enough that a forgotten pause leaves the
 * screen - and not while stopped. The pointer on it holds it (it never
 * leaves under the person's hand). It is not a notification: Do Not
 * Disturb and "show pop-ups" leave it alone (the person started the
 * music); its own switch, Settings > Notifications > "Show what is
 * playing" ([notifications] media_island), turns it off. While a window
 * is full screen (a film, a game) it stays away, and comes for
 * KEY_SHOW_MS when a media key is pressed.
 *
 * THE KEYS. Play/pause, next, previous and stop on the person's keyboard
 * (abi/input.h MEDIA KEYS, K541) go to the session shown - or, with the
 * island hidden (X, off, full screen), to the one that last started
 * playing - and only for controls it offers (Stop falls back to a pause
 * for a player that has no stop). A press reaches no program but that
 * one. AGENTS: an agent's program may publish a session, but it is never
 * shown over a person's program's session and never gets the keys (a
 * press on its own island's buttons is the person's own, and goes).
 *
 * WHO PRESSES (docs/AI.md 3.1, K680): only the person - this file's
 * pointer handling (media_pointer, from the desktop's own input) and the
 * person's own keyboard (media_key, from the input hub). No message can
 * press a control; an agent reads the session in media_describe (through
 * notify_islands_describe) and asks the person.
 *
 * HOSTILE INPUT. Every SET is checked whole (wm_media_check, user/wm/
 * island.c: sizes, states, times, strict UTF-8 texts, the icon's name);
 * an ART's numbers likewise, and its memory is checked to be shared
 * memory big enough before it is mapped, copied row by row into the
 * desktop's own buffer (the program can't change what was checked) and
 * drawn opaque (memory past the picture's pages is refused: never mapped
 * whole). SETs are applied at most WM_MEDIA_REDRAW_HZ times a second per
 * program (the newest wins; counted from its last, whichever session -
 * a CLEAR starts nothing afresh) and an ART copied at most as often (a
 * newer one replaces one that waits); at most WM_MEDIA_SESSIONS_MAX
 * sessions, a program's new sessions (and its starts that take the
 * island from another program) at most WM_MEDIA_NEW_MAX in
 * WM_MEDIA_NEW_WINDOW_MS, and none for an app the person switched off
 * (the per-app switch, looked at again every MEDIA_SWEEP_MS). Only a
 * change to the session shown (or about to be) redraws anything. The
 * position moves on here between SETs while playing, so a program never
 * needs to send it as a clock.
 */
#include "desktop.h"
#include "islands.h"
#include "notify_rules.h"
#include "security.h"
#include <stdarg.h>

#define COMPACT_H        52
#define COMPACT_W_MIN    260
#define COMPACT_W_MAX    420
#define COMPACT_ART      36
#define OPEN_W           440
#define OPEN_H           148
#define OPEN_ART         116
#define PAD              8              /* compact: around the art          */
#define OPEN_PAD         16
#define BUTTON           28             /* the X and the compact play/pause */
#define PLAY_BIG         40             /* the opened play/pause             */
#define SKIP             32             /* previous, next                   */
#define CONTROL_GAP      52             /* the opened controls' centres apart */
#define VOLUME_SPEAKER   160            /* the speaker's centre, from the column */
#define VOLUME_TRACK     176            /* the volume track's start, from it    */
#define LINE_H           4              /* the progress line                */
#define KNOB_R           6.0f
#define COLLAPSE_MS      400            /* the pointer gone: shrink after   */
#define OPEN_DELAY_MS    300            /* the pointer resting on it: open  */
#define KEY_SHOW_MS      3000           /* full screen: a key shows it      */
#define APPLY_MS         (1000 / WM_MEDIA_REDRAW_HZ)
#define DOUBLE_CLICK_MS  500
#define FRAME_MS         16
#define MEDIA_SWEEP_MS   2000           /* the per-app switches looked at  */
#define ART_PAGE         4096u          /* shared memory comes in pages     */

enum part { MP_NONE, MP_X, MP_PLAY, MP_PREV, MP_NEXT, MP_LINE, MP_VOLUME, MP_BODY };

struct session {
    bool                used;
    struct client      *client;
    char                subject[NOTIFY_SUBJECT_MAX];    /* the kernel's check */
    int64_t             pid;
    bool                agent;
    char                agent_name[AGENT_NAME_MAX];
    struct wm_media_set now;            /* as drawn                          */
    struct wm_media_set next;           /* the newest, waiting for APPLY_MS  */
    bool                pending;
    bool                started;        /* `now` holds a SET                 */
    uint64_t            applied_at;
    uint64_t            position_at;    /* when now.position_ms was true     */
    uint64_t            made_at;
    uint64_t            played_at;      /* it last started playing (0 never) */
    uint64_t            stopped_at;     /* it last stopped playing          */
    int32_t             compact_w;      /* measured at apply (0: not yet)    */
    /* the cover: the desktop's own copy, shown while its track plays */
    uint32_t           *art;            /* WM_MEDIA_ART_MAX squared, or NULL */
    uint16_t            art_w, art_h;
    uint32_t            art_track;
    bool                has_art;
    int                 art_handle;     /* one waiting to be copied (-1)     */
    struct wm_media_art art_msg;
    uint64_t            art_at;         /* the last copy                     */
};

static struct {
    struct session s[WM_MEDIA_SESSIONS_MAX];
    bool           read, on;            /* the switch ("Show what is playing") */
    struct session *shown;              /* the island's session (or NULL)   */
    bool           hover;               /* the pointer is on the island     */
    uint64_t       left_at;             /* ... it left then (0: on it)      */
    bool           open;                /* growing open, or open            */
    uint64_t       turned_at;           /* the last turn of `open`          */
    struct island_box turn_from;        /* the size it turned from          */
    enum part      hot, down;
    bool           seeking;
    uint32_t       seek_ms;             /* where the drag is                */
    bool           volume_drag;         /* the volume slider is held (K1371) */
    int            volume_drawn;        /* the volume as last drawn: 0-100,
                                           +1000 muted, -1 none (no stream) */
    uint64_t       click_at;
    uint64_t       key_until;           /* full screen: shown till then      */
    struct gfx_rect placed;             /* where notify.c's layout put it    */
    uint64_t       hover_since;         /* the pointer came on it then       */
    uint32_t       down_track;          /* the track a press began on        */
    uint64_t       swept_at;            /* the per-app switches last looked at */
    void         (*hook)(struct client *c, const struct wm_ev_media *e);  /* the scene's */
} md;

/* ----------------------------------------------------------- sessions -- */

static void art_drop_pending(struct session *s)
{
    if (s->art_handle >= 0)
        handle_close(s->art_handle);
    s->art_handle = -1;
}

static void session_free(struct session *s)
{
    art_drop_pending(s);
    free(s->art);
    if (md.shown == s)
        md.shown = NULL;
    memset(s, 0, sizeof *s);
    s->art_handle = -1;
}

static struct session *session_of(struct client *c)
{
    for (int k = 0; k < WM_MEDIA_SESSIONS_MAX; k++)
        if (md.s[k].used && md.s[k].client == c)
            return &md.s[k];
    return NULL;
}

static void tell(struct client *c, uint32_t what, uint32_t origin, uint32_t position, int32_t error,
                 uint32_t rule)
{
    struct wm_ev_media e = { .header = { WM_EV_MEDIA, 0 }, .what = what, .origin = origin,
                             .position_ms = position, .error = error, .rule = rule };
    if (md.hook != NULL)
        md.hook(c, &e);
    else if (c != NULL)
        client_send(c, &e, sizeof e, -1);
}

static uint32_t position_now(const struct session *s)
{
    return island_media_position(s->now.position_ms, s->now.length_ms,
                                 s->now.state == WM_MEDIA_PLAYING,
                                 desktop.now - s->position_at);
}

static uint64_t stamp(void)
{
    return desktop.now != 0 ? desktop.now : 1;
}

/* The person's X on the program's island (kept with the program). */
static bool x_hidden(const struct session *s)
{
    return s->client != NULL && s->client->media_x_hidden;
}

/* The session the island is about: a person's program's before any
 * agent's (an agent's is never shown over one), then the one that last
 * started playing, else the newest. With `keys`, the one the media keys go
 * to: never an agent's (NULL if only agents' are left). */
static struct session *pick(bool keys)
{
    struct session *best = NULL;
    for (int k = 0; k < WM_MEDIA_SESSIONS_MAX; k++) {
        struct session *s = &md.s[k];
        if (!s->used || !s->started || (keys && s->agent))
            continue;
        if (best == NULL || (best->agent && !s->agent) ||
            (best->agent == s->agent &&
             (s->played_at > best->played_at ||
              (s->played_at == best->played_at && s->made_at > best->made_at))))
            best = s;
    }
    return best;
}

static struct session *active(void)
{
    return pick(false);
}

/* One more new session, or taking of the island, for program c (false:
 * it had WM_MEDIA_NEW_MAX in the current WM_MEDIA_NEW_WINDOW_MS). */
static bool budget(struct client *c)
{
    if (c->media_window_at == 0 || desktop.now - c->media_window_at >= WM_MEDIA_NEW_WINDOW_MS) {
        c->media_window_at = stamp();
        c->media_new = 0;
    }
    if (c->media_new >= WM_MEDIA_NEW_MAX)
        return false;
    c->media_new++;
    return true;
}

static void settings_read(void)
{
    md.read = true;
    md.on = settings_get_bool(desktop.settings, "notifications", "media_island", true);
}

static bool fullscreen_in_front(void)
{
    return stack_count > 0 && stack[stack_count - 1]->fullscreen;
}

/* Should the island show s now (notify.c lays it out when it should)? */
static bool wanted(const struct session *s)
{
    if (s == NULL || !s->started || x_hidden(s))
        return false;
    if (!md.read)
        settings_read();
    if (!md.on)
        return false;
    if (fullscreen_in_front() && desktop.now >= md.key_until)
        return false;
    if (md.hover || md.down != MP_NONE)
        return true;                    /* never away under the person's hand */
    return island_media_wanted(s->now.state, desktop.now - s->stopped_at,
                               WM_MEDIA_PAUSED_KEEP_MS);
}

/* Does a change to s show? It is the island's session, or would be at the
 * next layout (the others are drawn by nobody: no redraw for them). */
static bool shows(const struct session *s)
{
    return s == md.shown || s == active();
}

/* The newest SET of s drawn: its play times kept. A start takes the
 * island only within the program's budget when another program's session
 * has it (past it, it plays on behind); the X lets go only at a new
 * track (or the person's own play, press()). */
static void apply(struct session *s)
{
    const struct wm_media_set *m = &s->next;
    bool was_playing = s->started && s->now.state == WM_MEDIA_PLAYING;
    bool playing = m->state == WM_MEDIA_PLAYING;
    bool showed = shows(s);
    if (playing && !was_playing) {
        struct session *holder = active();
        bool taking = s->started && holder != NULL && holder != s && holder->client != s->client;
        if (!taking || budget(s->client))
            s->played_at = stamp();     /* (a new session paid at its making) */
    }
    if (!playing && (was_playing || !s->started))
        s->stopped_at = desktop.now;
    struct client *c = s->client;
    if (c->media_x_hidden && m->track != c->media_x_track)
        c->media_x_hidden = false;      /* the next track */
    s->now = *m;
    s->started = true;
    s->pending = false;
    s->compact_w = 0;                   /* measured again */
    s->applied_at = stamp();
    c->media_applied_at = s->applied_at;
    s->position_at = desktop.now;
    if (!md.seeking || md.shown != s)
        md.seek_ms = 0;
    if (showed || shows(s)) {
        damage(island_reach(md.placed));
        notify_islands_changed();
    }
}

/* The waiting cover copied: from the program's shared memory (checked
 * there and then: shared memory, big enough), row by row into ours,
 * drawn opaque. */
static void art_copy(struct session *s)
{
    int handle = s->art_handle;
    s->art_handle = -1;
    s->art_at = stamp();
    const struct wm_media_art *a = &s->art_msg;
    size_t bytes = (size_t)a->stride * a->height * sizeof(uint32_t);
    long size = shm_size(handle);
    int err = 0;
    const uint32_t *shared = NULL;
    /* big enough, and no bigger than the picture's whole pages: shared
     * memory of any size would be mapped whole only to read 64 KiB */
    size_t most = (bytes + ART_PAGE - 1) / ART_PAGE * ART_PAGE;
    if (size < 0 || (unsigned long)size < bytes || (unsigned long)size > most)
        err = -EINVAL;
    else if ((shared = shm_map(handle, MAP_READ, &err)) == NULL)
        err = err == -ENOMEM ? -ENOMEM : -EINVAL;
    if (err == 0 && s->art == NULL &&
        (s->art = malloc((size_t)WM_MEDIA_ART_MAX * WM_MEDIA_ART_MAX * sizeof(uint32_t))) == NULL)
        err = -ENOMEM;
    if (err == 0) {
        for (uint32_t y = 0; y < a->height; y++)
            for (uint32_t x = 0; x < a->width; x++)
                s->art[y * a->width + x] = shared[(size_t)y * a->stride + x] | 0xFF000000u;
        s->art_w = a->width;
        s->art_h = a->height;
        s->art_track = a->track;
        s->has_art = true;
    }
    if (shared != NULL)
        memory_unmap((void *)shared);
    handle_close(handle);
    if (err < 0)
        tell(s->client, WM_MEDIA_EV_REFUSED, 0, 0, err, WM_MEDIA_RULE_ART);
    if (shows(s))
        damage(island_reach(md.placed));
}

static void set_message(struct client *c, const char *subject, const char *agent_name,
                        bool named, const struct wm_media_set *m, size_t size)
{
    uint32_t rule = wm_media_check(m, size);
    if (rule != WM_MEDIA_RULE_NONE) {
        tell(c, WM_MEDIA_EV_REFUSED, 0, 0, -EINVAL, rule);
        return;
    }
    struct session *s = session_of(c);
    if (s == NULL) {
        for (int k = 0; k < WM_MEDIA_SESSIONS_MAX && s == NULL; k++)
            if (!md.s[k].used)
                s = &md.s[k];
        if (s == NULL) {
            tell(c, WM_MEDIA_EV_REFUSED, 0, 0, -ENOSPC, WM_MEDIA_RULE_LIMIT);
            return;
        }
        char name[NOTIFY_SUBJECT_MAX];
        char agent_buf[AGENT_NAME_MAX];
        bool agent = agent_name != NULL;
        if (!named) {
            /* named by the subject the kernel checked (as notifications) */
            if (notify_sender_subject(c->pid, name) < 0) {
                tell(c, WM_MEDIA_EV_REFUSED, 0, 0, -ESRCH, WM_MEDIA_RULE_UNNAMED);
                return;
            }
            subject = name;
            agent = desktop.sender_agent != 0;
            agent_name = agent ? notify_agent_name(desktop.sender_agent, agent_buf) : "";
        }
        /* the person's per-app switch (as for its notifications), then
         * the program's budget of new sessions (a CLEAR and a SET in a
         * loop make no island, no redraw, no taking) */
        if (!notify_subject_allowed(subject != NULL ? subject : "")) {
            tell(c, WM_MEDIA_EV_REFUSED, 0, 0, -EPERM, WM_MEDIA_RULE_SWITCHED_OFF);
            return;
        }
        if (!budget(c)) {
            tell(c, WM_MEDIA_EV_REFUSED, 0, 0, -EAGAIN, WM_MEDIA_RULE_RATE);
            return;
        }
        memset(s, 0, sizeof *s);
        s->used = true;
        s->client = c;
        s->pid = c->pid;
        s->art_handle = -1;
        strlcpy(s->subject, subject != NULL ? subject : "", sizeof s->subject);
        s->agent = agent;
        strlcpy(s->agent_name, agent_name != NULL ? agent_name : "", sizeof s->agent_name);
        s->made_at = stamp();
        s->applied_at = c->media_applied_at;    /* the rate is the program's */
    }
    s->next = *m;
    s->pending = true;
    /* the rate: at most WM_MEDIA_REDRAW_HZ drawn a second, the newest -
     * counted from the program's last, whichever session it was */
    if (c->media_applied_at == 0 || desktop.now - c->media_applied_at >= APPLY_MS)
        apply(s);
}

static void art_message(struct client *c, const struct wm_media_art *m, size_t size, int handle)
{
    uint32_t rule = wm_media_art_check(m, size);
    bool none = rule == WM_MEDIA_RULE_NONE && m->width == 0;
    if (rule == WM_MEDIA_RULE_NONE && (none ? handle >= 0 : handle < 0))
        rule = WM_MEDIA_RULE_ART;       /* memory without a picture, or none */
    if (rule != WM_MEDIA_RULE_NONE) {
        if (handle >= 0)
            handle_close(handle);
        tell(c, WM_MEDIA_EV_REFUSED, 0, 0, -EINVAL, rule);
        return;
    }
    struct session *s = session_of(c);
    if (s == NULL) {
        if (handle >= 0)
            handle_close(handle);
        tell(c, WM_MEDIA_EV_REFUSED, 0, 0, -ENOENT, WM_MEDIA_RULE_NO_SESSION);
        return;
    }
    art_drop_pending(s);                /* a newer one replaces one waiting */
    if (none) {
        s->has_art = false;
        if (shows(s))
            damage(island_reach(md.placed));
        return;
    }
    s->art_msg = *m;
    s->art_handle = handle;
    if (desktop.now - s->art_at >= APPLY_MS || s->art_at == 0)
        art_copy(s);
}

static void media_message_do(struct client *c, const char *subject, const char *agent_name,
                             bool named, const void *data, size_t size, int handle)
{
    const struct wm_header *h = data;
    if (h->type == WM_MEDIA_ART) {
        art_message(c, data, size, handle);
        return;
    }
    if (handle >= 0)
        handle_close(handle);           /* (only an ART carries memory) */
    if (h->type == WM_MEDIA_CLEAR) {
        const struct wm_media_clear *m = data;
        struct session *s = session_of(c);
        if (size == sizeof *m && m->reserved[0] == 0 && m->reserved[1] == 0 && s != NULL) {
            bool showed = shows(s);
            session_free(s);
            if (showed)
                notify_islands_changed();
        }
        return;
    }
    set_message(c, subject, agent_name, named, data, size);
}

void media_message(struct client *c, const void *data, size_t size, int handle)
{
    if (c == NULL || size < sizeof(struct wm_header)) {
        if (handle >= 0)
            handle_close(handle);
        return;
    }
    media_message_do(c, NULL, NULL, false, data, size, handle);
}

void media_scene_message(struct client *c, const char *subject, const char *agent_name,
                         const void *data, size_t size, int handle)
{
    if (c != NULL && size >= sizeof(struct wm_header))
        media_message_do(c, subject, agent_name, true, data, size, handle);
}

void media_client_gone(struct client *c)
{
    struct session *s = session_of(c);
    if (s == NULL)
        return;
    session_free(s);
    notify_islands_changed();
}

/* An app the person switched off loses its session (within
 * MEDIA_SWEEP_MS of the switch, as its live islands do). */
static void switch_sweep(void)
{
    bool gone = false;
    for (int k = 0; k < WM_MEDIA_SESSIONS_MAX; k++) {
        struct session *s = &md.s[k];
        if (!s->used || notify_subject_allowed(s->subject))
            continue;
        struct client *c = s->client;
        gone |= shows(s);
        session_free(s);
        tell(c, WM_MEDIA_EV_REFUSED, 0, 0, -EPERM, WM_MEDIA_RULE_SWITCHED_OFF);
    }
    if (gone)
        notify_islands_changed();
}

void media_settings_changed(void)
{
    bool was = md.on;
    settings_read();
    for (int k = 0; k < WM_MEDIA_SESSIONS_MAX; k++)
        md.s[k].compact_w = 0;          /* (the fonts may have changed) */
    if (was != md.on)
        notify_islands_changed();
}

/* ------------------------------------------------------------- the size -- */

/* The sender's app in words, "Music" (the subject the kernel checked). */
static void sender_name(const struct session *s, char *out, size_t size)
{
    notify_subject_words(s->subject, out, size);
}

/* The compact island's sender, small and muted after the words ("· Music",
 * as a program's islands say it) and "Agent NAME" for an agent's program
 * (docs/AI.md 3.1): who this is, without opening it. */
static void sender_words(const struct session *s, char *out, size_t size)
{
    char name[NOTIFY_SUBJECT_MAX];
    sender_name(s, name, sizeof name);
    if (name[0] == '\0')
        out[0] = '\0';
    else
        snprintf(out, size, "\xC2\xB7 %s", name);
}

static void agent_words(const struct session *s, char *out, size_t size)
{
    snprintf(out, size, "Agent%s%s", s->agent_name[0] != '\0' ? " " : "", s->agent_name);
}

static int32_t sender_width(const struct session *s)
{
    char words[NOTIFY_SUBJECT_MAX + 4];
    sender_words(s, words, sizeof words);
    return words[0] != '\0' && desktop.font_small != NULL
               ? gfx_text_width(desktop.font_small, words) + 6 : 0;
}

static int32_t agent_width(const struct session *s)
{
    if (!s->agent || desktop.font_small == NULL)
        return 0;
    char words[AGENT_NAME_MAX + 8];
    agent_words(s, words, sizeof words);
    return gfx_text_width(desktop.font_small, words) + 12 + 6;
}

/* Measured once per SET (and after a settings change), not per layout. */
static int32_t compact_width(struct session *s)
{
    if (desktop.font_bold == NULL || desktop.font == NULL || desktop.font_small == NULL)
        return COMPACT_W_MIN;
    if (s->compact_w != 0)
        return s->compact_w;
    int32_t text = gfx_text_width(desktop.font_bold, s->now.title);
    if (s->now.artist[0] != '\0') {
        char rest[WM_MEDIA_ARTIST_MAX + 8];
        snprintf(rest, sizeof rest, " \xC2\xB7 %s", s->now.artist);
        text += gfx_text_width(desktop.font, rest);
    }
    text += sender_width(s) + agent_width(s);
    int32_t w = PAD + COMPACT_ART + 10 + text + 10 + BUTTON + 4 + BUTTON + 12;
    s->compact_w = w < COMPACT_W_MIN ? COMPACT_W_MIN : w > COMPACT_W_MAX ? COMPACT_W_MAX : w;
    return s->compact_w;
}

/* The island's size now: compact, open, or between (the grow's ease). */
static struct island_box size_now(struct session *s)
{
    struct island_box compact = { 0, 0, compact_width(s), COMPACT_H };
    struct island_box open = { 0, 0, OPEN_W, OPEN_H };
    struct island_box to = md.open ? open : compact;
    if (md.turned_at == 0)
        return to;
    return island_moving(md.turn_from, to, desktop.now - md.turned_at, look.motion_long);
}

static bool growing(void)
{
    return md.turned_at != 0 && look.motion_long != 0 &&
           desktop.now - md.turned_at < look.motion_long;
}

static void turn(bool open)
{
    if (md.open == open || md.shown == NULL)
        return;
    md.turn_from = size_now(md.shown);
    md.open = open;
    md.turned_at = desktop.now != 0 ? desktop.now : 1;
    md.hot = MP_NONE;
}

bool media_island_size(int32_t *w, int32_t *h)
{
    struct session *s = active();
    if (s != md.shown) {
        /* another session: nothing of the last one's hover or clicks
         * carries over (a double-click spans one island) */
        md.shown = s;
        md.open = false;
        md.turned_at = 0;
        md.hot = md.down = MP_NONE;
        md.seeking = md.volume_drag = false;
        md.click_at = 0;
        md.hover_since = stamp();
    }
    if (!wanted(s))
        return false;
    struct island_box b = size_now(s);
    *w = b.w;
    *h = b.h;
    return true;
}

/* The pointer is on the island (or not), as notify.c's layout sees it. */
void media_hover(bool on)
{
    if (on) {
        md.left_at = 0;
        if (!md.hover) {
            /* it opens once the pointer rests on it OPEN_DELAY_MS (a
             * pointer passing by, or going straight for the compact
             * play/pause, leaves it as it is) - or at once if it was
             * still open */
            md.hover = true;
            md.hover_since = desktop.now != 0 ? desktop.now : 1;
        }
    } else if (md.hover) {
        md.hover = false;
        md.left_at = desktop.now != 0 ? desktop.now : 1;
    }
}

/* ------------------------------------------------------------ the parts -- */

static bool fully_open(struct gfx_rect r)
{
    return md.open && r.w == OPEN_W && r.h == OPEN_H;
}

static bool fully_compact(struct gfx_rect r)
{
    return !md.open && r.h == COMPACT_H;
}

static struct gfx_rect x_rect(struct gfx_rect r)
{
    if (fully_open(r))
        return gfx_rect_make(r.x + r.w - 12 - BUTTON, r.y + 12, BUTTON, BUTTON);
    return gfx_rect_make(r.x + r.w - 12 - BUTTON, r.y + (r.h - BUTTON) / 2, BUTTON, BUTTON);
}

static struct gfx_rect art_rect(struct gfx_rect r)
{
    /* the art grows with the island: from the compact place to the open */
    int32_t side = r.h - 2 * PAD;
    if (side > OPEN_ART)
        side = OPEN_ART;
    int32_t pad = side <= COMPACT_ART ? PAD : PAD + (OPEN_PAD - PAD) * (side - COMPACT_ART) /
                                                    (OPEN_ART - COMPACT_ART);
    return gfx_rect_make(r.x + pad, r.y + (r.h - side) / 2, side, side);
}

/* The opened island's column right of the art. */
static int32_t column_x(struct gfx_rect r)
{
    return r.x + OPEN_PAD + OPEN_ART + 18;
}

static struct gfx_rect line_rect(struct gfx_rect r)
{
    int32_t x0 = column_x(r);
    return gfx_rect_make(x0, r.y + 72, r.x + r.w - OPEN_PAD - x0, 14);  /* the hit band */
}

static struct gfx_rect control_rect(struct gfx_rect r, enum part p)
{
    if (fully_compact(r)) {
        if (p != MP_PLAY)
            return gfx_rect_make(0, 0, 0, 0);
        struct gfx_rect x = x_rect(r);
        return gfx_rect_make(x.x - 4 - BUTTON, x.y, BUTTON, BUTTON);
    }
    if (!fully_open(r))
        return gfx_rect_make(0, 0, 0, 0);
    /* previous, play/pause, next at the column's left, the volume
     * slider after them (K1371) */
    int32_t cx = column_x(r) + SKIP / 2 + 4 + CONTROL_GAP, cy = r.y + 120;
    switch (p) {
    case MP_PLAY: return gfx_rect_make(cx - PLAY_BIG / 2, cy - PLAY_BIG / 2, PLAY_BIG, PLAY_BIG);
    case MP_PREV: return gfx_rect_make(cx - CONTROL_GAP - SKIP / 2, cy - SKIP / 2, SKIP, SKIP);
    case MP_NEXT: return gfx_rect_make(cx + CONTROL_GAP - SKIP / 2, cy - SKIP / 2, SKIP, SKIP);
    default:        return gfx_rect_make(0, 0, 0, 0);
    }
}

/* The opened island's volume track (K1371), and the band a press takes
 * (the knob's reach past both ends). */
static struct gfx_rect volume_track(struct gfx_rect r)
{
    int32_t x0 = column_x(r) + VOLUME_TRACK, x1 = r.x + r.w - OPEN_PAD - (int32_t)KNOB_R;
    return gfx_rect_make(x0, r.y + 120 - LINE_H / 2, x1 - x0, LINE_H);
}

static struct gfx_rect volume_hit(struct gfx_rect r)
{
    struct gfx_rect t = volume_track(r);
    int32_t reach = (int32_t)KNOB_R + 2;
    return gfx_rect_make(t.x - reach, t.y - 10, t.w + 2 * reach, t.h + 20);
}

/* The program's own volume now (K1371): 0-100, +1000 when muted, -1 when
 * the kernel lists no sound stream of it. */
static int volume_now(const struct session *s)
{
    unsigned v = 0;
    bool muted = false;
    if (s == NULL || !volume_program_get(s->pid, &v, &muted))
        return -1;
    return (int)(v > 100 ? 100 : v) + (muted ? 1000 : 0);
}

/* The person's press or drag on the slider: the volume at x. */
static void volume_to(struct session *s, struct gfx_rect r, int32_t x)
{
    struct gfx_rect t = volume_track(r);
    int32_t at = x - t.x;
    if (at < 0)
        at = 0;
    if (at > t.w)
        at = t.w;
    unsigned v = t.w > 0 ? (unsigned)((int64_t)at * 100 / t.w) : 0;
    if (volume_program_set(s->pid, v))
        damage(volume_hit(r));
}

static bool offers(const struct session *s, enum part p)
{
    uint8_t c = s->now.controls;
    switch (p) {
    case MP_PLAY: return (c & WM_MEDIA_CAN_PLAY_PAUSE) != 0;
    case MP_PREV: return (c & WM_MEDIA_CAN_PREVIOUS) != 0;
    case MP_NEXT: return (c & WM_MEDIA_CAN_NEXT) != 0;
    case MP_LINE: return (c & WM_MEDIA_CAN_SEEK) != 0 && s->now.length_ms != 0;
    default:        return true;
    }
}

static enum part part_at(const struct session *s, struct gfx_rect r, int32_t x, int32_t y)
{
    if (!gfx_rect_contains(r, x, y))
        return MP_NONE;
    if (gfx_rect_contains(x_rect(r), x, y))
        return MP_X;
    static const enum part controls[] = { MP_PLAY, MP_PREV, MP_NEXT };
    for (size_t k = 0; k < sizeof controls / sizeof controls[0]; k++) {
        struct gfx_rect c = control_rect(r, controls[k]);
        if (!gfx_rect_empty(c) && gfx_rect_contains(c, x, y))
            return offers(s, controls[k]) ? controls[k] : MP_BODY;
    }
    if (fully_open(r) && gfx_rect_contains(line_rect(r), x, y) && offers(s, MP_LINE))
        return MP_LINE;
    if (fully_open(r) && gfx_rect_contains(volume_hit(r), x, y) && volume_now(s) >= 0)
        return MP_VOLUME;
    return MP_BODY;
}

/* ------------------------------------------------------------ drawing -- */

/* A filled triangle (a play mark, the skip marks): a coverage mask made
 * at 4 x 4 samples a pixel, in `color`. */
static void triangle(struct gfx_surface *s, float ax, float ay, float bx, float by, float cx,
                     float cy, uint32_t color)
{
    float minx = ax < bx ? (ax < cx ? ax : cx) : (bx < cx ? bx : cx);
    float miny = ay < by ? (ay < cy ? ay : cy) : (by < cy ? by : cy);
    int32_t x0 = (int32_t)minx - 1, y0 = (int32_t)miny - 1;
    enum { M = 32 };
    uint8_t mask[M * M];
    memset(mask, 0, sizeof mask);
    float area = (bx - ax) * (cy - ay) - (by - ay) * (cx - ax);
    if (area == 0.0f)
        return;
    for (int py = 0; py < M; py++)
        for (int px = 0; px < M; px++) {
            int hits = 0;
            for (int sy = 0; sy < 4; sy++)
                for (int sx = 0; sx < 4; sx++) {
                    float x = (float)(x0 + px) + ((float)sx + 0.5f) / 4.0f;
                    float y = (float)(y0 + py) + ((float)sy + 0.5f) / 4.0f;
                    float w0 = (bx - ax) * (y - ay) - (by - ay) * (x - ax);
                    float w1 = (cx - bx) * (y - by) - (cy - by) * (x - bx);
                    float w2 = (ax - cx) * (y - cy) - (ay - cy) * (x - cx);
                    if (area > 0 ? (w0 >= 0 && w1 >= 0 && w2 >= 0)
                                 : (w0 <= 0 && w1 <= 0 && w2 <= 0))
                        hits++;
                }
            mask[py * M + px] = (uint8_t)(hits * 255 / 16);
        }
    gfx_fill_mask(s, x0, y0, mask, M, M, M, color);
}

static void mark_play(struct gfx_surface *s, float cx, float cy, float size, uint32_t color)
{
    float h = size, w = size * 0.86f;
    triangle(s, cx - w * 0.4f, cy - h / 2, cx - w * 0.4f, cy + h / 2, cx + w * 0.6f, cy, color);
}

static void mark_pause(struct gfx_surface *s, float cx, float cy, float size, uint32_t color)
{
    int32_t bw = (int32_t)(size * 0.3f + 0.5f), h = (int32_t)(size + 0.5f);
    int32_t gap = (int32_t)(size * 0.24f + 0.5f);
    int32_t top = (int32_t)(cy - size / 2 + 0.5f);
    gfx_fill_round_rect(s, gfx_rect_make((int32_t)cx - gap / 2 - bw, top, bw, h), 1, color);
    gfx_fill_round_rect(s, gfx_rect_make((int32_t)cx + (gap + 1) / 2, top, bw, h), 1, color);
}

/* |<< or >>|: a bar and a triangle. */
static void mark_skip(struct gfx_surface *s, float cx, float cy, float size, bool next,
                      uint32_t color)
{
    float h = size, w = size * 0.75f;
    int32_t bar = (int32_t)(size * 0.18f + 0.5f);
    if (bar < 2)
        bar = 2;
    if (next) {
        triangle(s, cx - w / 2, cy - h / 2, cx - w / 2, cy + h / 2, cx + w / 2 - bar, cy, color);
        gfx_fill_rect(s, gfx_rect_make((int32_t)(cx + w / 2) - bar, (int32_t)(cy - h / 2), bar,
                                       (int32_t)h), color);
    } else {
        triangle(s, cx + w / 2, cy - h / 2, cx + w / 2, cy + h / 2, cx - w / 2 + bar, cy, color);
        gfx_fill_rect(s, gfx_rect_make((int32_t)(cx - w / 2), (int32_t)(cy - h / 2), bar,
                                       (int32_t)h), color);
    }
}

/* The cover, or the session's icon (else its app's), in box r with
 * rounded corners (the island's colour painted over the corners' outside). */
static void draw_art(struct gfx_surface *s, const struct session *se, struct gfx_rect r)
{
    int32_t radius = r.w >= 80 ? 12 : 8;
    if (se->has_art && se->art != NULL && se->art_track == se->now.track) {
        struct gfx_surface art;
        if (gfx_surface_init(&art, se->art, se->art_w, se->art_h, se->art_w))
            gfx_blit_scaled(s, r, &art, gfx_surface_rect(&art), GFX_SCALE_SMOOTH);
        /* the corners: what lies outside a quarter circle, the island's colour */
        for (int corner = 0; corner < 4; corner++) {
            enum { MAXR = 12 };
            uint8_t mask[MAXR * MAXR];
            for (int y = 0; y < radius; y++)
                for (int x = 0; x < radius; x++) {
                    int hits = 0;
                    for (int sy = 0; sy < 4; sy++)
                        for (int sx = 0; sx < 4; sx++) {
                            float dx = (float)radius - ((float)x + ((float)sx + 0.5f) / 4.0f);
                            float dy = (float)radius - ((float)y + ((float)sy + 0.5f) / 4.0f);
                            hits += dx * dx + dy * dy > (float)(radius * radius);
                        }
                    int mx = corner & 1 ? radius - 1 - x : x;
                    int my = corner & 2 ? radius - 1 - y : y;
                    mask[my * MAXR + mx] = (uint8_t)(hits * 255 / 16);
                }
            int32_t cx = corner & 1 ? r.x + r.w - radius : r.x;
            int32_t cy = corner & 2 ? r.y + r.h - radius : r.y;
            gfx_fill_mask(s, cx, cy, mask, radius, radius, MAXR, look.island);
        }
        return;
    }
    /* no cover: a soft tile with the icon in it */
    gfx_fill_round_rect(s, r, radius, shell_tint(0x1A));
    const char *icon = se->now.icon;
    if (icon[0] == '\0') {
        int app = notify_subject_app(se->subject);
        icon = app >= 0 && apps[app].icon != NULL ? apps[app].icon : "music";
    }
    const struct app_icon *ic = icon_get(icon);
    int32_t side = r.w * 2 / 3;
    const struct gfx_surface *src = side > 32 ? &ic->large : &ic->medium;
    gfx_blit_scaled(s, gfx_rect_make(r.x + (r.w - side) / 2, r.y + (r.h - side) / 2, side, side),
                    src, gfx_surface_rect(src), GFX_SCALE_SMOOTH | GFX_SCALE_BLEND);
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

/* A round control: its face by state (play/pause the strong one). */
static void draw_control(struct gfx_surface *s, const struct session *se, struct gfx_rect r,
                         enum part p)
{
    if (gfx_rect_empty(r))
        return;
    bool can = offers(se, p);
    bool hot = can && md.hot == p, down = can && md.down == p && md.hot == p;
    float cx = (float)r.x + (float)r.w / 2.0f, cy = (float)r.y + (float)r.h / 2.0f;
    uint32_t ink = can ? FLAT_TEXT : look.disabled;
    if (p == MP_PLAY && r.w == PLAY_BIG) {
        /* the strong one: a filled disc (the text colour), its mark in
         * the island's colour; in high contrast a white disc, black mark */
        uint32_t face = can ? FLAT_TEXT : look.disabled;
        if (down)
            face = gfx_mix(face, look.island, 70);
        else if (hot)
            face = gfx_mix(face, look.island, 85);
        gfx_fill_circle(s, cx, cy, (float)r.w / 2.0f, face);
        ink = look.island;
    } else if (hot || down) {
        shell_circle_state(s, cx, cy, (float)r.w / 2.0f, shell_state_of(hot, down), 0x26, false);
        ink = shell_state_ink(shell_state_of(hot, down), FLAT_TEXT);
    }
    float size = r.w >= PLAY_BIG ? 14.0f : r.w >= SKIP ? 12.0f : 10.0f;
    switch (p) {
    case MP_PLAY:
        if (se->now.state == WM_MEDIA_PLAYING)
            mark_pause(s, cx, cy, size, ink);
        else
            mark_play(s, cx + 1.0f, cy, size, ink);
        break;
    case MP_PREV: mark_skip(s, cx, cy, size, false, ink); break;
    case MP_NEXT: mark_skip(s, cx, cy, size, true, ink); break;
    default: break;
    }
}

static void draw_compact(struct gfx_surface *s, const struct session *se, struct gfx_rect r)
{
    struct gfx_rect play = control_rect(r, MP_PLAY);
    int32_t tx = r.x + PAD + COMPACT_ART + 10, end = play.x - 8;
    /* who sent it comes first: the sender and the agent tag keep their
     * room at the right of the words (the title down to a third first) */
    int32_t from_w = sender_width(se), tag_w = agent_width(se);
    int32_t words_end = end - from_w - tag_w;
    if (words_end < tx + (end - tx) / 3)
        words_end = tx + (end - tx) / 3;
    int32_t room = words_end - tx;
    int32_t want = gfx_text_width(desktop.font_bold, se->now.title);
    int32_t title_w = want < room ? want : room;
    if (se->now.artist[0] != '\0' && title_w > room * 2 / 3 && want > room * 2 / 3)
        title_w = room * 2 / 3;         /* the artist keeps a third */
    gfx_draw_text_in(s, desktop.font_bold, gfx_rect_make(tx, r.y, title_w, r.h), se->now.title,
                     GFX_ALIGN_LEFT, FLAT_TEXT);
    int32_t x0 = tx + title_w;
    if (se->now.artist[0] != '\0' && x0 < words_end) {
        char rest[WM_MEDIA_ARTIST_MAX + 8];
        snprintf(rest, sizeof rest, " \xC2\xB7 %s", se->now.artist);
        int32_t w = gfx_text_width(desktop.font, rest);
        if (w > words_end - x0)
            w = words_end - x0;
        gfx_draw_text_in(s, desktop.font, gfx_rect_make(x0, r.y, w, r.h), rest, GFX_ALIGN_LEFT,
                         FLAT_TEXT_DIM);
        x0 += w;
    }
    if (from_w > 0 && x0 + 6 < end) {
        char words[NOTIFY_SUBJECT_MAX + 4];
        sender_words(se, words, sizeof words);
        int32_t w = from_w < end - x0 ? from_w : end - x0;
        gfx_draw_text_in(s, desktop.font_small, gfx_rect_make(x0 + 6, r.y, w - 6, r.h), words,
                         GFX_ALIGN_LEFT, FLAT_TEXT_DIM);
        x0 += w;
    }
    if (tag_w > 0 && x0 + tag_w <= end) {
        char words[AGENT_NAME_MAX + 8];
        agent_words(se, words, sizeof words);
        struct gfx_rect tag = gfx_rect_make(x0 + 6, r.y + (r.h - 18) / 2, tag_w - 6, 18);
        shell_round_state(s, tag, 9, SHELL_REST, 0x26, true);
        gfx_draw_text_in(s, desktop.font_small, tag, words, GFX_ALIGN_CENTER, FLAT_TEXT_DIM);
    }
    draw_control(s, se, play, MP_PLAY);
}

static void draw_open(struct gfx_surface *s, const struct session *se, struct gfx_rect r)
{
    int32_t x0 = column_x(r), x1 = r.x + r.w - OPEN_PAD;
    struct gfx_rect x = x_rect(r);
    gfx_draw_text_in(s, desktop.font_bold, gfx_rect_make(x0, r.y + 16, x.x - 6 - x0, 22),
                     se->now.title, GFX_ALIGN_LEFT, FLAT_TEXT);
    /* "artist · album · Music" (the sender's app: who this is) */
    char line[WM_MEDIA_ARTIST_MAX + WM_MEDIA_ALBUM_MAX + NOTIFY_SUBJECT_MAX + AGENT_NAME_MAX + 32];
    char from[NOTIFY_SUBJECT_MAX];
    sender_name(se, from, sizeof from);
    size_t at = 0;
    line[0] = '\0';
    const char *parts[3] = { se->now.artist, se->now.album, from };
    for (int k = 0; k < 3; k++)
        if (parts[k][0] != '\0') {
            int n = snprintf(line + at, sizeof line - at, "%s%s", at > 0 ? " \xC2\xB7 " : "",
                             parts[k]);
            if (n > 0 && (size_t)n < sizeof line - at)
                at += (size_t)n;
        }
    if (se->agent) {
        char tag[AGENT_NAME_MAX + 8];
        agent_words(se, tag, sizeof tag);
        int n = snprintf(line + at, sizeof line - at, " \xC2\xB7 %s", tag);
        if (n > 0 && (size_t)n < sizeof line - at)
            at += (size_t)n;
    }
    gfx_draw_text_in(s, desktop.font, gfx_rect_make(x0, r.y + 38, x.x - 6 - x0, 20), line,
                     GFX_ALIGN_LEFT, FLAT_TEXT_DIM);

    /* the line: the track, the part played (accent; the text colour in
     * high contrast), the knob where the session takes a seek */
    uint32_t length = se->now.length_ms;
    uint32_t pos = md.seeking && md.shown == se ? md.seek_ms : position_now(se);
    struct gfx_rect band = line_rect(r);
    int32_t ly = band.y + (band.h - LINE_H) / 2;
    char left[16], right[16];
    island_media_time(pos, left, sizeof left);
    if (length != 0) {
        gfx_fill_round_rect(s, gfx_rect_make(x0, ly, x1 - x0, LINE_H), LINE_H / 2,
                            shell_track(0x40));
        int32_t done = (int32_t)((uint64_t)(x1 - x0) * pos / length);
        uint32_t fill = look.high_contrast ? look.text : look.accent;
        if (done > 0)
            gfx_fill_round_rect(s, gfx_rect_make(x0, ly, done, LINE_H), LINE_H / 2, fill);
        if (offers(se, MP_LINE) && (md.hot == MP_LINE || md.seeking || look.high_contrast))
            gfx_fill_circle(s, (float)(x0 + done), (float)ly + LINE_H / 2.0f, KNOB_R, look.knob);
        island_media_time(length, right, sizeof right);
        gfx_draw_text_in(s, desktop.font_small, gfx_rect_make(x1 - 60, ly + 8, 60, 16), right,
                         GFX_ALIGN_RIGHT, FLAT_TEXT_DIM);
    }
    gfx_draw_text_in(s, desktop.font_small, gfx_rect_make(x0, ly + 8, 60, 16), left,
                     GFX_ALIGN_LEFT, FLAT_TEXT_DIM);
    draw_control(s, se, control_rect(r, MP_PREV), MP_PREV);
    draw_control(s, se, control_rect(r, MP_PLAY), MP_PLAY);
    draw_control(s, se, control_rect(r, MP_NEXT), MP_NEXT);

    /* the program's own volume (K1371): the speaker as the flyout draws
     * it, the track as the progress line (the part up to the knob in the
     * accent; the text colour in high contrast; greyed while muted), the
     * knob always there; all greyed, no knob, without a sound stream */
    int v = volume_now(se);
    md.volume_drawn = v;
    bool known = v >= 0, muted = v >= 1000;
    unsigned level = known ? (unsigned)(v % 1000) : 0;
    struct gfx_rect t = volume_track(r);
    float cy = (float)t.y + LINE_H / 2.0f;
    draw_speaker_for(s, (float)(x0 + VOLUME_SPEAKER), cy, known ? FLAT_TEXT_DIM : look.disabled,
                     level, muted || !known);
    gfx_fill_round_rect(s, t, LINE_H / 2, shell_track(0x40));
    if (known) {
        int32_t done = (int32_t)((int64_t)t.w * (muted ? 0 : level) / 100);
        uint32_t fill = muted ? shell_tint(0x60) : look.high_contrast ? look.text : look.accent;
        if (done > 0)
            gfx_fill_round_rect(s, gfx_rect_make(t.x, t.y, done, LINE_H), LINE_H / 2, fill);
        gfx_fill_circle(s, (float)(t.x + done), cy, KNOB_R, look.knob);
    }
}

/* Where notify.c's layout put the island (empty: not shown). */
void media_placed(struct gfx_rect r)
{
    md.placed = r;
}

void media_draw(struct gfx_surface *s)
{
    struct gfx_rect r = md.placed;
    struct session *se = md.shown;
    if (se == NULL || gfx_rect_empty(r) ||
        gfx_rect_empty(gfx_rect_intersect(island_reach(r), s->clip)))
        return;
    draw_island_surface(s, r, look.island_edge, look.high_contrast ? 2 : 1);
    draw_art(s, se, art_rect(r));
    if (fully_open(r))
        draw_open(s, se, r);
    else if (fully_compact(r))
        draw_compact(s, se, r);
    /* (mid-grow only the surface and the art: the words come when it is there) */
    draw_x(s, x_rect(r), md.hot == MP_X, md.down == MP_X && md.hot == MP_X);
}

/* ------------------------------------------------- the person's presses -- */

static void press(struct session *s, enum part p, uint32_t origin)
{
    if (s == NULL || !offers(s, p))
        return;
    uint32_t what = p == MP_PLAY ? WM_MEDIA_EV_PLAY_PAUSE
                  : p == MP_PREV ? WM_MEDIA_EV_PREVIOUS : WM_MEDIA_EV_NEXT;
    if (p == MP_PLAY && s->now.state != WM_MEDIA_PLAYING && s->client->media_x_hidden) {
        /* the person asked it to play: its island may come back (the
         * only way but a new track; the program's own PLAYING is not) */
        s->client->media_x_hidden = false;
        notify_islands_changed();
    }
    tell(s->client, what, origin, 0, 0, 0);
}

/* The seek's redraw: the line with the knob's reach past both ends and
 * the time words under it (the left one says where the drag is). */
static struct gfx_rect seek_damage(struct gfx_rect r)
{
    struct gfx_rect band = line_rect(r);
    int32_t reach = (int32_t)KNOB_R + 2;
    return gfx_rect_make(band.x - reach, band.y - 2, band.w + 2 * reach, 104 - (band.y - r.y) + 2);
}

/* Only from the desktop's pointer handling (notify_pointer): the person's
 * own hand. True: the event was the island's. */
bool media_pointer(const struct input_event *e)
{
    struct gfx_rect r = md.placed;
    struct session *s = md.shown;
    if (s == NULL || gfx_rect_empty(r)) {
        md.hot = md.down = MP_NONE;
        md.seeking = md.volume_drag = false;
        return false;
    }
    bool press_now = (e->changed & BUTTON_LEFT) && (e->buttons & BUTTON_LEFT);
    bool release = (e->changed & BUTTON_LEFT) && !(e->buttons & BUTTON_LEFT);
    int32_t x0 = column_x(r), x1 = r.x + r.w - OPEN_PAD;
    if (md.volume_drag) {
        /* a drag on the volume slider is the island's wherever the
         * pointer goes, and sets as it moves (as the flyout's) */
        if (fully_open(r))
            volume_to(s, r, e->x);
        if (release) {
            md.volume_drag = false;
            md.down = MP_NONE;
            damage(r);
        }
        return true;
    }
    if (md.seeking) {
        /* a drag on the line is the island's wherever the pointer goes */
        md.seek_ms = island_media_seek_at(e->x, x0, x1 - x0, s->now.length_ms);
        damage(seek_damage(r));
        if (release) {
            md.seeking = false;
            md.down = MP_NONE;
            /* only for the track it began on (a new one came: its own
             * length, never a place on the last one's line) */
            if (offers(s, MP_LINE) && s->now.track == md.down_track)
                tell(s->client, WM_MEDIA_EV_SEEK, WM_MEDIA_FROM_ISLAND, md.seek_ms, 0, 0);
            md.seek_ms = 0;
            damage(r);                  /* (its controls are inside it) */
        }
        return true;
    }
    enum part p = part_at(s, r, e->x, e->y);
    if (p != md.hot) {
        md.hot = p;
        damage(r);                  /* (its controls are inside it) */
    }
    if (p == MP_NONE) {
        if (release)
            md.down = MP_NONE;
        return md.down != MP_NONE;    /* a press that began on it */
    }
    if (press_now) {
        md.down = p;
        md.down_track = s->now.track;
        if (p == MP_LINE) {
            md.seeking = true;
            md.seek_ms = island_media_seek_at(e->x, x0, x1 - x0, s->now.length_ms);
        } else if (p == MP_VOLUME) {
            md.volume_drag = true;
            volume_to(s, r, e->x);
        }
        damage(r);                  /* (its controls are inside it) */
    } else if (release) {
        enum part was = md.down;
        md.down = MP_NONE;
        damage(r);                  /* (its controls are inside it) */
        if (was != p)
            return true;
        if (s->now.track != md.down_track && p != MP_X)
            return true;                /* a new track came between: not for it */
        if (p == MP_X) {
            /* the program's, until its next track or the person's play */
            s->client->media_x_hidden = true;
            s->client->media_x_track = s->now.track;
            md.hover = false;
            md.open = false;
            md.turned_at = 0;
            notify_islands_changed();
        } else if (p == MP_PLAY || p == MP_PREV || p == MP_NEXT) {
            press(s, p, WM_MEDIA_FROM_ISLAND);
        } else if (p == MP_BODY) {
            if (md.click_at != 0 && desktop.now - md.click_at < DOUBLE_CLICK_MS) {
                md.click_at = 0;
                (void)notify_open_program(s->subject, s->pid);
            } else {
                md.click_at = stamp();
            }
        }
    }
    return true;
}

/* A media key of the person's keyboard (only from the desktop's input;
 * abi/input.h MEDIA KEYS). True for the track keys, used or not: they
 * never go to a window. */
bool media_key(const struct input_event *e)
{
    if (e->key != KEY_MEDIA_PLAY_PAUSE && e->key != KEY_MEDIA_NEXT &&
        e->key != KEY_MEDIA_PREVIOUS && e->key != KEY_MEDIA_STOP)
        return false;
    if (e->action != KEY_ACTION_PRESS)
        return true;                    /* a held key presses once */
    struct session *s = pick(true);     /* never an agent's program */
    if (s == NULL)
        return true;
    if (fullscreen_in_front()) {
        md.key_until = desktop.now + KEY_SHOW_MS;   /* shown a moment over it */
        notify_islands_changed();
    }
    switch (e->key) {
    case KEY_MEDIA_PLAY_PAUSE: press(s, MP_PLAY, WM_MEDIA_FROM_KEY); break;
    case KEY_MEDIA_NEXT:       press(s, MP_NEXT, WM_MEDIA_FROM_KEY); break;
    case KEY_MEDIA_PREVIOUS:   press(s, MP_PREV, WM_MEDIA_FROM_KEY); break;
    default:
        /* Stop: the player's stop, else a pause (never a start) */
        if (s->now.controls & WM_MEDIA_CAN_STOP)
            tell(s->client, WM_MEDIA_EV_STOP, WM_MEDIA_FROM_KEY, 0, 0, 0);
        else if (s->now.state == WM_MEDIA_PLAYING)
            press(s, MP_PLAY, WM_MEDIA_FROM_KEY);
        break;
    }
    return true;
}

/* ------------------------------------------------------------- the clock -- */

uint64_t media_tick(void)
{
    uint64_t next = UINT64_MAX;
    bool any = false;
    for (int k = 0; k < WM_MEDIA_SESSIONS_MAX; k++)
        any |= md.s[k].used;
    if (any) {
        if (desktop.now - md.swept_at >= MEDIA_SWEEP_MS) {
            md.swept_at = desktop.now;
            switch_sweep();
        }
        next = md.swept_at + MEDIA_SWEEP_MS - desktop.now;
    }
    for (int k = 0; k < WM_MEDIA_SESSIONS_MAX; k++) {
        struct session *s = &md.s[k];
        if (!s->used)
            continue;
        if (s->pending) {
            if (desktop.now - s->applied_at >= APPLY_MS)
                apply(s);
            else if (s->applied_at + APPLY_MS - desktop.now < next)
                next = s->applied_at + APPLY_MS - desktop.now;
        }
        if (s->art_handle >= 0) {
            if (desktop.now - s->art_at >= APPLY_MS)
                art_copy(s);
            else if (s->art_at + APPLY_MS - desktop.now < next)
                next = s->art_at + APPLY_MS - desktop.now;
        }
    }
    struct session *s = md.shown;
    if (s == NULL)
        return next;
    /* the pointer resting on it: open */
    if (md.hover && !md.open && md.down == MP_NONE) {
        if (desktop.now - md.hover_since >= OPEN_DELAY_MS) {
            turn(true);
            notify_islands_changed();
        } else if (md.hover_since + OPEN_DELAY_MS - desktop.now < next) {
            next = md.hover_since + OPEN_DELAY_MS - desktop.now;
        }
    }
    /* the pointer gone a while: back to compact */
    if (md.open && !md.hover && md.left_at != 0 && md.down == MP_NONE) {
        if (desktop.now - md.left_at >= COLLAPSE_MS) {
            turn(false);
            md.left_at = 0;
            notify_islands_changed();
        } else if (md.left_at + COLLAPSE_MS - desktop.now < next) {
            next = md.left_at + COLLAPSE_MS - desktop.now;
        }
    }
    if (growing()) {
        notify_islands_changed();
        if (next > FRAME_MS)
            next = FRAME_MS;
    } else if (md.turned_at != 0 && !growing()) {
        md.turned_at = 0;               /* there: the words drawn */
        notify_islands_changed();
    }
    /* a paused session's grace, a full screen's moment */
    if (s->started && s->now.state == WM_MEDIA_PAUSED && !x_hidden(s)) {
        uint64_t end = s->stopped_at + WM_MEDIA_PAUSED_KEEP_MS;
        if (end > desktop.now) {
            if (end - desktop.now < next)
                next = end - desktop.now;
        } else if (!gfx_rect_empty(md.placed) && !md.hover) {
            notify_islands_changed();
        }
    }
    if (md.key_until > desktop.now) {
        if (md.key_until - desktop.now < next)
            next = md.key_until - desktop.now;
    } else if (md.key_until != 0) {
        md.key_until = 0;
        notify_islands_changed();
    }
    /* open: the program's volume moved elsewhere (the flyout, the app's
     * own slider; volume.c asks the kernel every 2 s) is drawn here too -
     * looked at twice a second, only while open */
    if (md.open && !gfx_rect_empty(md.placed) && !growing()) {
        if (volume_now(s) != md.volume_drawn)
            damage(volume_hit(md.placed));
        if (next > 500)
            next = 500;
    }
    /* open and playing: its time words each second (compact: nothing) */
    if (md.open && !gfx_rect_empty(md.placed) && s->now.state == WM_MEDIA_PLAYING) {
        uint32_t into = position_now(s) % 1000;
        uint64_t wait = 1000 - into;
        damage(seek_damage(md.placed));
        if (wait < next)
            next = wait;
    }
    return next;
}

/* ------------------------------------------------------- the description -- */

static const char *state_word(uint8_t state)
{
    return state == WM_MEDIA_PLAYING ? "playing" : state == WM_MEDIA_PAUSED ? "paused"
                                                                           : "stopped";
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

static void put_quoted(char *out, size_t size, size_t *at, const char *text)
{
    for (const char *p = text; *p != '\0' && *at + 3 < size; p++) {
        if (*p == '"' || *p == '\\')
            out[(*at)++] = '\\';
        out[(*at)++] = *p;
    }
    out[*at] = '\0';
}

static void describe_one(char *out, size_t size, size_t *at, const struct session *s,
                         bool shown)
{
    put(out, size, at, " kind=media sender=\"");
    put_quoted(out, size, at, s->subject);
    put(out, size, at, "\"");
    if (s->agent) {
        put(out, size, at, " agent=\"");
        put_quoted(out, size, at, s->agent_name[0] != '\0' ? s->agent_name : "yes");
        put(out, size, at, "\"");
    }
    put(out, size, at, " title=\"");
    put_quoted(out, size, at, s->now.title);
    put(out, size, at, "\" artist=\"");
    put_quoted(out, size, at, s->now.artist);
    put(out, size, at, "\" album=\"");
    put_quoted(out, size, at, s->now.album);
    put(out, size, at, "\" state=%s position=%ums length=%ums artwork=%s", state_word(s->now.state),
        (unsigned)position_now(s), (unsigned)s->now.length_ms,
        s->has_art && s->art_track == s->now.track ? "yes" : "no");
    int v = volume_now(s);
    if (v < 0)
        put(out, size, at, " volume=none");
    else
        put(out, size, at, " volume=%d%s", v % 1000, v >= 1000 ? " muted=yes" : "");
    if (shown)
        put(out, size, at, " form=%s", md.open ? "open" : "compact");
    else
        put(out, size, at, " hidden=%s", x_hidden(s) ? "closed" : !md.on ? "switched-off"
                                         : s->now.state == WM_MEDIA_STOPPED ? "stopped"
                                         : s != md.shown ? "another-shown"
                                         : fullscreen_in_front() ? "full-screen" : "paused");
    /* the actions: the person's alone (K680) - listed so an agent can say
     * what is there and ask, never press */
    char open[64] = "";
    int app = notify_subject_app(s->subject);
    if (app >= 0)
        strlcpy(open, apps[app].name, sizeof open);
    put(out, size, at, " actions=\"%s", shown ? "Close" : "");
    bool first = !shown;
    if (shown && open[0] != '\0') {
        put(out, size, at, ", Open ");
        put_quoted(out, size, at, open);
    }
    static const struct { uint8_t bit; const char *word; } words[] = {
        { WM_MEDIA_CAN_PREVIOUS, "Previous" }, { WM_MEDIA_CAN_PLAY_PAUSE, NULL },
        { WM_MEDIA_CAN_NEXT, "Next" }, { WM_MEDIA_CAN_SEEK, "Seek" }, { WM_MEDIA_CAN_STOP, "Stop" },
    };
    for (size_t k = 0; k < sizeof words / sizeof words[0]; k++)
        if (s->now.controls & words[k].bit) {
            if (words[k].bit == WM_MEDIA_CAN_SEEK && s->now.length_ms == 0)
                continue;
            const char *w = words[k].word != NULL ? words[k].word
                          : s->now.state == WM_MEDIA_PLAYING ? "Pause" : "Play";
            put(out, size, at, "%s%s", first ? "" : ", ", w);
            first = false;
        }
    if (shown && md.open && v >= 0)
        put(out, size, at, ", Volume");     /* the slider: the opened island's only */
    put(out, size, at, "\"\n");
}

size_t media_describe(char *out, size_t size, size_t *at, int *slot, bool shown_now)
{
    size_t start = *at;
    struct session *a = md.shown;
    if (a != NULL && shown_now) {
        put(out, size, at, "island slot=%d", (*slot)++);
        describe_one(out, size, at, a, true);
    }
    for (int k = 0; k < WM_MEDIA_SESSIONS_MAX; k++) {
        const struct session *s = &md.s[k];
        if (!s->used || !s->started || (s == a && shown_now))
            continue;
        put(out, size, at, "media");
        describe_one(out, size, at, s, false);
    }
    return *at - start;
}

/* --------------------------------------------------------- for the scene -- */

void media_scene_events(void (*hook)(struct client *c, const struct wm_ev_media *e))
{
    md.hook = hook;
}

void media_scene_reset(void)
{
    for (int k = 0; k < WM_MEDIA_SESSIONS_MAX; k++)
        if (md.s[k].used)
            session_free(&md.s[k]);
    void (*hook)(struct client *, const struct wm_ev_media *) = md.hook;
    memset(&md, 0, sizeof md);
    for (int k = 0; k < WM_MEDIA_SESSIONS_MAX; k++)
        md.s[k].art_handle = -1;
    md.hook = hook;
    notify_islands_changed();
}

struct gfx_rect media_scene_part(int which)
{
    struct gfx_rect r = md.placed;
    if (md.shown == NULL || gfx_rect_empty(r))
        return gfx_rect_make(0, 0, 0, 0);
    switch (which) {
    case 0:  return r;
    case 1:  return x_rect(r);
    case 2:  return control_rect(r, MP_PLAY);
    case 3:  return control_rect(r, MP_PREV);
    case 4:  return control_rect(r, MP_NEXT);
    case 5:  return line_rect(r);
    case 7:  return volume_track(r);
    default: return art_rect(r);
    }
}

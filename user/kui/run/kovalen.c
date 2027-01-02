/*
 * run/kovalen.c - kui_run on Kovalen: the declarative app (app.c) in a
 * window of the desktop (user/wm), or on the whole screen when no desktop
 * runs. This is the toolkit's only platform file for Kovalen's own
 * programs; the host build leaves it out (tests drive app.c directly).
 *
 * The loop, one turn at a time:
 *   1. time: timers, messages posted from other threads, the caret and
 *      spinners (kui_app_tick says how long it may sleep after);
 *   2. a frame when something changed (kui_app_frame), and only its
 *      damage painted into the window and presented;
 *   3. the pointer's shape, when it changed;
 *   4. sleep until a window event, a post (a byte in a pipe the loop
 *      watches - kui_post's wake), or the time from step 1.
 *
 * Window events become kui_events: keys (with the character they type,
 * in the person's keyboard layout), the pointer, the wheel, the window's
 * focus. The clipboard is the session's (clipboard.h). Standalone (no
 * desktop) the pipe can't be watched, so the loop sleeps at most 50 ms
 * while it waits - a post then waits that long at most.
 *
 * THE PERSON'S CHOICES (K481): dark or light, the accent, the scale, the
 * text size, reduced motion, the focus ring, the week and dates. The
 * desktop sends them when the program connects and when they change
 * (WM_EVENT_SETTINGS); kui_app_follow restyles the app, and the window
 * is asked for its new size in pixels when the scale changed, so it
 * keeps its size in points. Standalone, they are read from the settings
 * file once (system_choices_load).
 *
 * SEVERAL WINDOWS (1.1): each turn the desktop's windows are made to
 * match the app's (kui_window_open / _close, kui_app_show): a new one is
 * opened at its size in points, a closed one closed, the hidden main
 * window closed (its size kept) and opened again when shown. Each event
 * goes to the window it came for; each window is framed, painted and
 * given its pointer shape on its own.
 */
#include "kui/internal.h"
#include "wm/wm.h"
#include "wm/cursor.h"
#include "clipboard.h"
#include "system_prefs.h"
#include "gfx/system.h"
#ifdef KOVALEN_MUSL
#include <signal.h>                     /* 1.15: sigaction (musl's signals) */
#endif

#define STANDALONE_NAP_MS 50
#define LIGHT_THEME_PATH  "/res/themes/light.theme"

struct runner {
    kui_app *app;
    struct wm_window *window;
    int wake_pipe[2];                   /* [0] watched, [1] written by posts  */
    uint32_t cursor;
    bool alt_alone;                     /* left Alt is down, nothing else yet  */
    uint32_t serial;                    /* the choices followed (K481)         */
    uint32_t scale;                     /* ... and the scale they gave         */
    /* The file chooser's open requests (kui_choose): their messages. */
    struct { uint32_t request, msg; bool saving; } choosing[WM_CHOOSE_OPEN_MAX];
    uint32_t next_request;
    /* K486 (kui_app_def.shown_msg): in front of the person = the desktop
     * composed a frame after our first present (a frame callback asked
     * for once, right after it), the window is shown and it is active. */
    uint32_t shown_msg;
    bool frame_asked, on_screen, visible, active, in_front;
    /* 1.2: kui_frames (the desktop sends a frame callback per refresh
     * while animating) and kui_full_screen, as last told to the desktop */
    bool animating, full_screen;
    /* 1.8: the on-screen keyboard's dock and size, as last told */
    uint32_t dock_serial, size_serial;
    uint32_t move_serial;               /* 1.13: kui_begin_move, as last sent */
    /* 1.9: the Magnifier's lens, as last told */
    uint32_t mag_serial;
    uint32_t snip_serial;
    /* 1.1: what the app asked for, carried out (asks()). */
    uint32_t title_serial;
    uint32_t tray_serial[KUI_TRAY_MAX];
    bool     tray_shown[KUI_TRAY_MAX];
    /* the main window's size (pixels; points while hidden, to open again) */
    int32_t  w, h, hidden_w, hidden_h;
    bool     all;                       /* the next paint: all of it          */
    /* 1.1: the other windows, by the app's number */
    struct extra {
        uint32_t id;                    /* 0: none                            */
        struct wm_window *window;
        int32_t  w, h;
        bool     all;
        uint32_t cursor, title_serial;
    } extra[KUI_WINDOWS_MAX];
};

/* The one kui_run of this program (kui_choose needs its window). */
static struct runner *running;

/* 1.1: who hears drags over the main window (kui_accept_drops; may be
 * set in setup, before the runner exists). */
static kui_app *drops_app;
static uint32_t drops_msg;

/* ------------------------------------------------------------- the platform -- */

static long clip_get(void *user, char *buffer, size_t size)
{
    (void)user;
    size_t length = 0;
    int error = 0;
    char *text = clipboard_get_text(&length, &error);
    if (text == NULL)
        return error == -ENOENT ? 0 : error;
    size_t n = length < size ? length : size;
    memcpy(buffer, text, n);
    free(text);
    return (long)n;
}

static int clip_put(void *user, const char *text, size_t length)
{
    (void)user;
    return clipboard_put_text(text, length);
}

/* kui_post's wake, from any thread: one byte (a full pipe already wakes). */
static void wake(void *user)
{
    struct runner *r = user;
    char byte = 1;
    (void)file_write(r->wake_pipe[1], &byte, 1);
}

/*
 * 1.15: ENDED FROM OUTSIDE (kui_on_terminate; audit 18 H1). The shutdown
 * (docs/POWER.md) and Task Manager's End send SIGTERM, whose default ends
 * the program at once - unsaved work lost. For an app that asked, the
 * handler only notes it and writes a byte to the posts' pipe (a raw
 * system call: safe in a handler, on whichever thread it runs; the pipe
 * never blocks, and a full one already wakes the loop). The byte closes
 * the gap where the signal comes after the loop looked at the flag and
 * before it sleeps; a wait the signal interrupts (-EINTR) goes round too.
 * The loop then hands the app its message, on its own thread, and ends it
 * (kui_app_terminate).
 */
static volatile int terminate_signalled;        /* set by the handler only */
static volatile int terminate_wake = -1;        /* the posts' pipe, write end */

static void terminate_noted(void)
{
    terminate_signalled = 1;
    int fd = terminate_wake;
    if (fd >= 0) {
        char byte = 1;
        (void)file_write(fd, &byte, 1);
    }
}

#ifdef KOVALEN_MUSL
/* The musl bridge (C#, Rust, Lua programs): musl owns the signals. */
static void on_terminate(int sig)
{
    (void)sig;
    terminate_noted();
}

static int terminate_install(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_terminate;       /* no SA_RESTART: the wait ends */
    sigemptyset(&sa.sa_mask);
    return sigaction(SIGTERM, &sa, NULL) == 0 ? 0 : -EINVAL;
}

static void terminate_uninstall(void)
{
    (void)signal(SIGTERM, SIG_DFL);
}
#else
static void on_terminate(int sig, struct signal_info *info, struct signal_context *context)
{
    (void)sig;
    (void)info;
    (void)context;
    terminate_noted();
}

static int terminate_install(void)
{
    return signal_handle(SIGTERM, on_terminate, 0);    /* no SIGNAL_RESTART */
}

static void terminate_uninstall(void)
{
    (void)signal_default(SIGTERM);
}
#endif

static void drain_wakes(struct runner *r)
{
    char bytes[64];
    while (file_read(r->wake_pipe[0], bytes, sizeof bytes) > 0)
        ;
}

/* The toolkit's modifiers. Alt is the LEFT Alt only: the right one is
 * AltGr on most European layouts, which types characters ('@' is AltGr+Q
 * or AltGr+2 there), so it must reach the text, not make a shortcut. */
static uint32_t kui_modifiers(uint32_t mods)
{
    return ((mods & MOD_SHIFT) ? KUI_MOD_SHIFT : 0) | ((mods & MOD_CTRL) ? KUI_MOD_CTRL : 0) |
           ((mods & MOD_LEFT_ALT) ? KUI_MOD_ALT : 0);
}

/* A key code's kui_key, or 0 (not one the toolkit has a meaning for). */
static uint32_t kui_key_of(uint32_t key)
{
    switch (key) {
    case KEY_TAB:       return KUI_KEY_TAB;
    case KEY_ENTER:     return KUI_KEY_ENTER;
    case KEY_SPACE:     return KUI_KEY_SPACE;
    case KEY_ESCAPE:    return KUI_KEY_ESCAPE;
    case KEY_UP:        return KUI_KEY_UP;
    case KEY_DOWN:      return KUI_KEY_DOWN;
    case KEY_LEFT:      return KUI_KEY_LEFT;
    case KEY_RIGHT:     return KUI_KEY_RIGHT;
    case KEY_PAGE_UP:   return KUI_KEY_PAGE_UP;
    case KEY_PAGE_DOWN: return KUI_KEY_PAGE_DOWN;
    case KEY_HOME:      return KUI_KEY_HOME;
    case KEY_END:       return KUI_KEY_END;
    case KEY_BACKSPACE: return KUI_KEY_BACKSPACE;
    case KEY_DELETE:    return KUI_KEY_DELETE;
    case KEY_F1:        return KUI_KEY_F1;
    case KEY_F2:        return KUI_KEY_F2;
    case KEY_F3:        return KUI_KEY_F3;
    case KEY_F4:        return KUI_KEY_F4;
    case KEY_F5:        return KUI_KEY_F5;
    case KEY_F6:        return KUI_KEY_F6;
    case KEY_F7:        return KUI_KEY_F7;
    case KEY_F8:        return KUI_KEY_F8;
    case KEY_F9:        return KUI_KEY_F9;
    case KEY_F10:       return KUI_KEY_F10;
    case KEY_F11:       return KUI_KEY_F11;
    case KEY_F12:       return KUI_KEY_F12;
    case KEY_MENU:      return KUI_KEY_MENU;
    case KEY_INSERT:    return KUI_KEY_INSERT;
    default:            return 0;
    }
}

uint32_t kui_key_of_event(const void *event, size_t size, uint32_t *modifiers)
{
    if (modifiers != NULL)
        *modifiers = 0;
    if (event == NULL || size != sizeof(struct input_event))
        return 0;
    const struct input_event *in = event;
    uint32_t mods = kui_modifiers(in->modifiers);
    if (modifiers != NULL)
        *modifiers = mods;
    uint32_t key = kui_key_of(in->key);
    if (key != 0 || !(mods & (KUI_MOD_CTRL | KUI_MOD_ALT)))
        return key;
    /* Ctrl (or Alt) with a letter: a shortcut, by the key's plain letter */
    if (in->codepoint >= 'a' && in->codepoint <= 'z')
        return in->codepoint;
    if (in->codepoint >= 'A' && in->codepoint <= 'Z')
        return in->codepoint - 'A' + 'a';
    /* 1.1: ... or a digit or = - + , (Terminal's Ctrl+1..9, Ctrl+=), by
     * the key (Shift or the layout may change the character) */
    if (in->key >= KEY_1 && in->key <= KEY_9)
        return '1' + (in->key - KEY_1);
    switch (in->key) {
    case KEY_0:        return '0';
    case KEY_EQUAL:    return '=';
    case KEY_KP_PLUS:  return '+';
    case KEY_MINUS:
    case KEY_KP_MINUS: return '-';
    case KEY_COMMA:    return ',';
    default:           return 0;
    }
}

static size_t utf8_put(uint32_t c, char out[4])
{
    if (c < 0x80) {
        out[0] = (char)c;
        return 1;
    }
    if (c < 0x800) {
        out[0] = (char)(0xC0 | c >> 6);
        out[1] = (char)(0x80 | (c & 0x3F));
        return 2;
    }
    if (c >= 0xD800 && c < 0xE000)
        return 0;                       /* not a character */
    if (c < 0x10000) {
        out[0] = (char)(0xE0 | c >> 12);
        out[1] = (char)(0x80 | (c >> 6 & 0x3F));
        out[2] = (char)(0x80 | (c & 0x3F));
        return 3;
    }
    if (c > 0x10FFFF)
        return 0;
    out[0] = (char)(0xF0 | c >> 18);
    out[1] = (char)(0x80 | (c >> 12 & 0x3F));
    out[2] = (char)(0x80 | (c >> 6 & 0x3F));
    out[3] = (char)(0x80 | (c & 0x3F));
    return 4;
}

/* An event for window `win` (0 the main one). */
static void send(kui_app *app, uint32_t win, const struct kui_event *e)
{
    if (win == 0)
        kui_app_event(app, e);
    else
        kui_window_event(app, win, e);
}

static void type_char(kui_app *app, uint32_t win, uint32_t c, uint64_t time)
{
    char text[4];
    size_t n = utf8_put(c, text);
    if (n == 0)
        return;
    struct kui_event e = { .size = sizeof e, .kind = KUI_EV_TEXT, .text = text,
                           .text_len = (uint32_t)n, .time_ms = time };
    send(app, win, &e);
}

/* Shift, Ctrl or Alt itself (TK3c): the toolkit hears the modifiers
 * change (Alt held underlines the menus' access keys), and left Alt
 * pressed and let go with nothing between is KUI_KEY_ALT (the menu bar;
 * right Alt is AltGr on many layouts, for typing). */
static bool modifier_event(struct runner *r, uint32_t win, const struct input_event *in)
{
    uint32_t bit;
    switch (in->key) {
    case KEY_LEFT_SHIFT: case KEY_RIGHT_SHIFT: bit = KUI_MOD_SHIFT; break;
    case KEY_LEFT_CTRL:  case KEY_RIGHT_CTRL:  bit = KUI_MOD_CTRL; break;
    case KEY_LEFT_ALT:                         bit = KUI_MOD_ALT; break;
    case KEY_RIGHT_ALT:                        bit = 0; break;     /* AltGr types */
    default:             return false;
    }
    bool down = in->action != KEY_ACTION_RELEASE;
    uint32_t mods = kui_modifiers(in->modifiers);
    mods = down ? (mods | bit) : (mods & ~bit);
    uint64_t time = in->time_ms != 0 ? in->time_ms : uptime_ms();
    struct kui_event e = { .size = sizeof e, .kind = KUI_EV_MODIFIERS, .modifiers = mods,
                           .time_ms = time };
    send(r->app, win, &e);
    if (in->key == KEY_LEFT_ALT && down && in->action != KEY_ACTION_REPEAT)
        r->alt_alone = mods == KUI_MOD_ALT;
    else if (in->key == KEY_LEFT_ALT && !down && r->alt_alone) {
        r->alt_alone = false;
        struct kui_event tap = { .size = sizeof tap, .kind = KUI_EV_KEY_DOWN, .key = KUI_KEY_ALT,
                                 .time_ms = time };
        send(r->app, win, &tap);
    } else if (in->key != KEY_LEFT_ALT) {
        r->alt_alone = false;
    }
    return true;
}

static void key_event(struct runner *r, uint32_t win, const struct input_event *in)
{
    /* 1.1: an element that takes the keyboard raw (a terminal) gets the
     * event untouched, releases and modifiers included (the main window) */
    if (win == 0 && kui_app_raw_key(r->app, in, sizeof *in)) {
        r->alt_alone = false;
        return;
    }
    if (modifier_event(r, win, in))
        return;
    if (in->action == KEY_ACTION_RELEASE)
        return;
    r->alt_alone = false;               /* Alt with another key: not alone */
    uint32_t mods;
    uint32_t key = kui_key_of_event(in, sizeof *in, &mods);
    uint64_t time = in->time_ms != 0 ? in->time_ms : uptime_ms();
    if (key != 0) {
        struct kui_event e = { .size = sizeof e, .kind = KUI_EV_KEY_DOWN, .key = key,
                               .modifiers = mods, .time_ms = time };
        send(r->app, win, &e);
        return;
    }
    if (mods & (KUI_MOD_CTRL | KUI_MOD_ALT))
        return;                         /* no character is typed with them */
    if (in->accent >= 0x20)
        type_char(r->app, win, in->accent, time);
    if (in->codepoint >= 0x20 && in->codepoint != 0x7F)
        type_char(r->app, win, in->codepoint, time);
}

static void pointer_event(struct runner *r, uint32_t win, const struct input_event *in)
{
    uint64_t time = in->time_ms != 0 ? in->time_ms : uptime_ms();
    struct kui_event e = { .size = sizeof e, .x = in->x, .y = in->y,
                           .modifiers = kui_modifiers(in->modifiers), .time_ms = time };
    if (in->dx != 0 || in->dy != 0 || in->changed == 0) {
        e.kind = KUI_EV_POINTER_MOVE;
        send(r->app, win, &e);
    }
    static const struct { uint32_t bit, button; } buttons[] = {
        { BUTTON_LEFT, 1 }, { BUTTON_MIDDLE, 2 }, { BUTTON_RIGHT, 3 },
    };
    if (in->changed != 0)
        r->alt_alone = false;           /* Alt+click: not the menu bar */
    for (size_t b = 0; b < sizeof buttons / sizeof buttons[0]; b++) {
        if (!(in->changed & buttons[b].bit))
            continue;
        e.kind = (in->buttons & buttons[b].bit) ? KUI_EV_POINTER_DOWN : KUI_EV_POINTER_UP;
        e.button = buttons[b].button;
        send(r->app, win, &e);
    }
    /* 1.1: the side buttons are keys (Back, Forward): they act on the
     * window, not on what is under the pointer, as in a browser */
    static const struct { uint32_t bit, key; } sides[] = {
        { BUTTON_BACK, KUI_KEY_BACK }, { BUTTON_FORWARD, KUI_KEY_FORWARD },
    };
    for (size_t b = 0; b < sizeof sides / sizeof sides[0]; b++)
        if ((in->changed & sides[b].bit) && (in->buttons & sides[b].bit)) {
            struct kui_event k = { .size = sizeof k, .kind = KUI_EV_KEY_DOWN,
                                   .key = sides[b].key, .modifiers = e.modifiers,
                                   .time_ms = time };
            send(r->app, win, &k);
        }
    if (in->wheel != 0) {
        e.kind = KUI_EV_WHEEL;
        e.button = 0;                   /* (not a button's: up and down) */
        e.delta = -in->wheel;           /* the toolkit's + is down */
        send(r->app, win, &e);
    }
    if (in->hwheel != 0) {              /* 1.1: a sideways wheel, + right */
        e.kind = KUI_EV_WHEEL;
        e.button = KUI_WHEEL_SIDEWAYS;
        e.delta = in->hwheel;
        send(r->app, win, &e);
    }
}

/* Paint what changed and present those rectangles (all of it after a
 * resize). */
static int paint(struct wm_window *window, kui_ui *ui, bool all)
{
    struct gfx_surface *s = wm_window_surface(window);
    const struct gfx_damage *d = kui_damage(ui);
    if (!all && gfx_damage_empty(d))
        return 0;
    struct gfx_rect rects[GFX_DAMAGE_MAX];
    size_t count = 0;
    if (!all)
        for (uint32_t i = 0; i < d->count && count < GFX_DAMAGE_MAX; i++)
            rects[count++] = d->rects[i];
    kui_paint(ui, s, all);
    return wm_window_present(window, all ? NULL : rects, count);
}

static void set_cursor(struct wm_window *window, kui_ui *ui, uint32_t *now)
{
    static const uint32_t shapes[] = {
        [KUI_CURSOR_ARROW] = WM_CURSOR_ARROW, [KUI_CURSOR_TEXT] = WM_CURSOR_TEXT,
        [KUI_CURSOR_RESIZE_LR] = WM_CURSOR_RESIZE_LR, [KUI_CURSOR_RESIZE_UD] = WM_CURSOR_RESIZE_UD,
        [KUI_CURSOR_NONE] = WM_CURSOR_NONE,
    };
    enum kui_cursor c = kui_cursor(ui);
    uint32_t shape = (unsigned)c < sizeof shapes / sizeof shapes[0] ? shapes[c] : WM_CURSOR_ARROW;
    if (shape != *now && wm_window_set_cursor(window, shape) == 0)
        *now = shape;
}

/* ------------------------------------------------- the person's choices -- */

/* The system theme for dark or light. The dark one is compiled in; the
 * light one is read from /res once. If that fails - a broken image - the
 * dark one is used and the reason said once, rather than no window. */
const struct kui_theme *kui_system_theme(bool dark)
{
    static struct kui_theme light;
    static int light_state;             /* 0 not read yet, 1 read, -1 failed */
    if (dark)
        return kui_theme_builtin();
    if (light_state == 0) {
        uint8_t *data = NULL;
        size_t size = 0;
        int e = gfx_file_read_all(LIGHT_THEME_PATH, KUI_THEME_FILE_MAX, &data, &size);
        struct kui_theme_error err = { 0 };
        if (e == 0) {
            e = kui_theme_parse((const char *)data, size, kui_theme_builtin(), &light, &err);
            memory_unmap(data);         /* gfx_file_read_all's memory */
        }
        light_state = e == 0 ? 1 : -1;
        if (e < 0)
            printf("kui: %s: %s (error %d, line %u): the dark theme is used\n",
                   LIGHT_THEME_PATH, err.message[0] != '\0' ? err.message : "not read", e,
                   (unsigned)err.line);
    }
    return light_state > 0 ? &light : kui_theme_builtin();
}

static void to_kui(const struct system_choices *s, struct kui_choices *k)
{
    *k = (struct kui_choices){
        .size = sizeof *k, .dark = s->dark != 0, .accent = s->accent, .scale = s->scale,
        .text_size = s->text_size, .reduce_motion = s->reduce_motion != 0,
        .focus_always = s->focus_always != 0, .week_start = s->week_start,
        .date_format = s->date_format, .temperature = s->temperature,
        .high_contrast = s->high_contrast != 0,
    };
}

/* Follow the choices if they are new. True if the app was restyled. */
static bool follow(struct runner *r, bool first)
{
    struct system_choices c;
    if (!wm_system_choices(&c)) {
        if (!first)
            return false;               /* standalone: read once, at the start */
        system_choices_load(&c);
    }
    if (!first && c.serial == r->serial)
        return false;
    struct kui_choices k;
    to_kui(&c, &k);
    int scale = kui_app_follow(r->app, &k, kui_system_theme(k.dark));
    if (scale < 0)
        return false;                   /* the desktop's are checked: not reached */
    r->serial = c.serial;
    if (!first && r->window != NULL && (uint32_t)scale != r->scale && r->scale != 0) {
        /* Keep the size in points: the contents grow or shrink with it. */
        struct gfx_surface *s = wm_window_surface(r->window);
        int64_t w = (int64_t)s->width * scale / r->scale;
        int64_t h = (int64_t)s->height * scale / r->scale;
        if (w < WM_WINDOW_MIN_SIDE) w = WM_WINDOW_MIN_SIDE;
        if (h < WM_WINDOW_MIN_SIDE) h = WM_WINDOW_MIN_SIDE;
        if (w > WM_WINDOW_MAX_SIDE) w = WM_WINDOW_MAX_SIDE;
        if (h > WM_WINDOW_MAX_SIDE) h = WM_WINDOW_MAX_SIDE;
        (void)wm_window_set_size(r->window, (int32_t)w, (int32_t)h);  /* a hint: the
                                           layout fits whatever size comes */
    }
    r->scale = (uint32_t)scale;
    return true;
}

/* ------------------------------------------------- the file chooser -- */

int kui_choose(kui_app *app, uint32_t msg, unsigned mode, const char *start, const char *name,
               const char *types)
{
    struct runner *r = running;
    if (r == NULL || app != r->app || msg == 0)
        return -EINVAL;
    if (r->window == NULL)
        return -ENOENT;                 /* the main window is hidden */
    int slot = -1;
    for (int i = 0; i < WM_CHOOSE_OPEN_MAX; i++)
        if (r->choosing[i].request == 0 && slot < 0)
            slot = i;
    if (slot < 0)
        return -EBUSY;
    uint32_t request = ++r->next_request;
    if (request == 0)
        request = ++r->next_request;
    int e = wm_choose(r->window, request, mode, start != NULL ? start : "",
                      name != NULL ? name : "", types != NULL ? types : "");
    if (e < 0)
        return e;
    r->choosing[slot].request = request;
    r->choosing[slot].msg = msg;
    r->choosing[slot].saving = false;
    return (int)request;
}

/* ----------------------------------------------------- drag and drop -- */

int kui_accept_drops(kui_app *app, uint32_t msg)
{
    if (app == NULL)
        return -EINVAL;
    drops_app = msg != 0 ? app : NULL;
    drops_msg = msg;
    return 0;
}

int kui_drag_start(kui_app *app, const char *const *paths, size_t count, uint32_t actions,
                   uint32_t *id)
{
    struct runner *r = running;
    if (id != NULL)
        *id = 0;
    if (app == NULL || paths == NULL || count == 0 || id == NULL ||
        (actions & ~(uint32_t)(WM_DRAG_COPY | WM_DRAG_MOVE)) != 0 || actions == 0)
        return -EINVAL;
    if (r == NULL || app != r->app)
        return -ENOSYS;
    if (r->window == NULL)
        return -ENOENT;
    return wm_drag_start(r->window, paths, count, actions, id);
}

int kui_drag_answer(kui_app *app, uint32_t id, uint32_t action)
{
    struct runner *r = running;
    if (app == NULL || (action & ~(uint32_t)(WM_DRAG_COPY | WM_DRAG_MOVE)) != 0)
        return -EINVAL;
    if (r == NULL || app != r->app)
        return -ENOSYS;
    if (r->window == NULL)
        return -ENOENT;
    return wm_drag_answer(r->window, id, action);
}

/* A drag event of the main window, to the app that asked for them; a
 * drag over an app that didn't is refused (answered 0) at once. */
static void drag_event(struct runner *r, const struct wm_event *ev)
{
    static const uint32_t phases[] = {
        [WM_EVENT_DRAG_ENTER] = KUI_DROP_ENTER, [WM_EVENT_DRAG_OVER] = KUI_DROP_OVER,
        [WM_EVENT_DRAG_LEAVE] = KUI_DROP_LEAVE, [WM_EVENT_DROP] = KUI_DROP_DROP,
        [WM_EVENT_DRAG_DONE] = KUI_DROP_DONE,
    };
    bool asks = ev->type == WM_EVENT_DRAG_ENTER || ev->type == WM_EVENT_DRAG_OVER;
    const struct wm_drag_info *d = &ev->drag;
    struct kui_msg m = { .size = sizeof m, .msg = drops_msg, .source = KUI_SOURCE_PERSON,
                         .what = KUI_WHAT_DROP, .value = d->id, .last = phases[ev->type],
                         .x = ev->type == WM_EVENT_DRAG_DONE ? (int32_t)d->result : d->x,
                         .y = ev->type == WM_EVENT_DRAG_DONE ? 0 : d->y,
                         .modifiers = kui_modifiers(d->modifiers), .raw = d,
                         .raw_size = sizeof *d };
    bool taken = drops_app == r->app && drops_msg != 0 && kui_app_deliver(r->app, &m);
    if (!taken && asks && r->window != NULL)
        (void)wm_drag_answer(r->window, d->id, 0);
}

int kui_ask_root(kui_app *app, uint32_t msg, unsigned action, const char *argument, bool option)
{
    struct runner *r = running;
    if (r == NULL || app != r->app || msg == 0 || argument == NULL)
        return -EINVAL;
    if (r->window == NULL)
        return -ENOENT;                 /* the main window is hidden */
    int slot = -1;
    for (int i = 0; i < WM_CHOOSE_OPEN_MAX; i++)
        if (r->choosing[i].request == 0 && slot < 0)
            slot = i;
    if (slot < 0)
        return -EBUSY;
    uint32_t request = ++r->next_request;
    if (request == 0)
        request = ++r->next_request;
    int e = wm_ask_root(r->window, request, action, argument, option);
    if (e < 0)
        return e;
    r->choosing[slot].request = request;
    r->choosing[slot].msg = msg;
    r->choosing[slot].saving = false;
    return (int)request;
}

int kui_save_finish(kui_app *app, uint32_t request, bool commit)
{
    struct runner *r = running;
    if (r == NULL || app != r->app || request == 0)
        return -EINVAL;
    for (int i = 0; i < WM_CHOOSE_OPEN_MAX; i++)
        if (r->choosing[i].request == request && r->choosing[i].saving)
            return wm_save_finish(request, commit);
    return -EINVAL;
}

/* An answer from the chooser: to update as the message it asked for. */
static void chosen(struct runner *r, const struct wm_event *ev)
{
    const struct wm_choose_info *c = &ev->choose;
    int slot = -1;
    for (int i = 0; i < WM_CHOOSE_OPEN_MAX; i++)
        if (r->choosing[i].request != 0 && r->choosing[i].request == c->request)
            slot = i;
    if (slot < 0) {
        if (c->handle >= 0)
            handle_close(c->handle);    /* not ours (can't be): not kept */
        return;
    }
    bool saved = ev->type == WM_EVENT_SAVED;
    struct kui_msg m = { .size = sizeof m, .msg = r->choosing[slot].msg,
                         .source = KUI_SOURCE_PROGRAM, .last = c->request,
                         .what = saved ? KUI_WHAT_SAVED : KUI_WHAT_CHOSEN,
                         .x = (int32_t)c->mode };
    if (saved || c->mode == WM_CHOOSE_ROOT) {
        m.value = c->status;            /* root work: a status only, no file */
    } else {
        m.value = c->status == 0 ? c->handle : c->status;
        m.text = c->status == 0 ? c->path : "";
        m.text_len = (uint32_t)strlen(m.text);
    }
    /* A Save answered with a file stays open until it is finished. */
    if (!saved && c->status == 0 && c->mode == WM_CHOOSE_SAVE)
        r->choosing[slot].saving = true;
    else
        r->choosing[slot].request = 0;
    if (!kui_app_deliver(r->app, &m) && !saved && c->status == 0 && c->mode != WM_CHOOSE_ROOT) {
        /* The app is done: nobody takes the file. A Save is dropped. */
        handle_close(c->handle);
        if (c->mode == WM_CHOOSE_SAVE)
            (void)wm_save_finish(c->request, false);
        r->choosing[slot].request = 0;
    }
}

/* ------------------------------------------------- asking the window -- */

/* 1.1: carry out what the app asked of its window since the last turn
 * (app.c keeps the asks; each has a serial, so only changes are sent).
 * A refusal from the desktop changes nothing in the app: the title stays
 * the program's, an icon not shown is tried again on its next change. */
static int32_t pixels(int32_t points, uint32_t scale);

/* 1.8: the on-screen keyboard's keys, dock and size, carried out. A key
 * the desktop can't take now (its queue full) stays for the next turn;
 * keys asked while the window is closed are dropped (nothing to type
 * through). */
static void keyboard_asks(struct runner *r)
{
    if (kui_app_keyboard_window(r->app) == 0)
        return;
    struct kui_key_sent keys[KUI_KEYS_QUEUED];
    size_t n = kui_app_keys_take(r->app, keys, KUI_KEYS_QUEUED);
    for (size_t i = 0; i < n && r->window != NULL; i++)
        (void)wm_key_send(r->window, keys[i].key, keys[i].action);
    uint32_t serial;
    int32_t dock = kui_app_dock(r->app, &serial);
    if (serial != r->dock_serial && r->window != NULL) {
        int32_t px = dock > 0 ? pixels(dock, r->scale) : 0;
        if (wm_window_dock(r->window, px) == 0)
            r->dock_serial = serial;
    }
    int32_t w, h;
    serial = kui_app_resize_asked(r->app, &w, &h);
    if (serial != r->size_serial && r->window != NULL) {
        if (wm_window_set_size(r->window, pixels(w, r->scale), pixels(h, r->scale)) == 0)
            r->size_serial = serial;
    }
}

/* 1.9: the Magnifier's lens, carried out. Sent again on the next turn
 * when the desktop's queue was full. */
_Static_assert(KUI_MAG_ZOOM_MIN == WM_MAG_ZOOM_MIN && KUI_MAG_ZOOM_MAX == WM_MAG_ZOOM_MAX &&
               KUI_MAG_WIDTH_MIN == WM_MAG_WIDTH_MIN && KUI_MAG_WIDTH_MAX == WM_MAG_WIDTH_MAX &&
               KUI_MAG_HEIGHT_MIN == WM_MAG_HEIGHT_MIN &&
               KUI_MAG_HEIGHT_MAX == WM_MAG_HEIGHT_MAX, "kui's lens limits are the desktop's");
static void magnifier_asks(struct runner *r)
{
    if (kui_app_magnifier(r->app) == 0)
        return;
    bool on;
    int32_t w, h;
    uint32_t zoom;
    uint32_t serial = kui_app_magnify_asked(r->app, &on, &w, &h, &zoom);
    if (serial == r->mag_serial)
        return;
    int err = wm_magnify(on ? 1u : 0u, w, h, zoom);
    if (err != -EAGAIN)
        r->mag_serial = serial;         /* sent, or never will be (-ENOSYS) */
}

/* 1.9: a snip asked for, carried out (again next turn if the desktop's
 * queue was full). */
_Static_assert(KUI_SNIP_RECTANGLE == WM_SNIP_RECTANGLE && KUI_SNIP_WINDOW == WM_SNIP_WINDOW &&
               KUI_SNIP_SCREEN == WM_SNIP_SCREEN && KUI_SNIP_DELAY_MAX == WM_SNIP_DELAY_MAX,
               "kui's snip values are the desktop's");
static void snip_asks(struct runner *r)
{
    if (kui_app_snipper(r->app) == 0)
        return;
    uint32_t mode, delay;
    uint32_t serial = kui_app_snip_asked(r->app, &mode, &delay);
    if (serial == r->snip_serial)
        return;
    int err = wm_snip(mode, delay);
    if (err == -EAGAIN)
        return;                         /* the queue was full: next turn */
    r->snip_serial = serial;
    if (err < 0) {
        /* Audit 17 L3: the ask never reached the desktop (it is gone or
         * restarting, or refused the send), so no answer will come: the
         * app hears why at once - .raw NULL, .value the error - rather
         * than waiting for an answer that never comes. */
        struct kui_msg m = { .size = sizeof m, .msg = kui_app_snipper(r->app),
                             .source = KUI_SOURCE_PROGRAM, .what = KUI_WHAT_SNIP,
                             .value = err };
        (void)kui_app_deliver(r->app, &m);
    }
}

/* 1.13: moving a window by its body (K786), carried out at once - the
 * press is still held, or it is too late anyway: never sent twice. */
static void move_asks(struct runner *r)
{
    uint32_t window;
    uint32_t serial = kui_app_move_asked(r->app, &window);
    if (serial == r->move_serial)
        return;
    r->move_serial = serial;
    struct wm_window *win = window == 0 ? r->window : NULL;
    for (int i = 0; i < KUI_WINDOWS_MAX && window != 0 && win == NULL; i++)
        if (r->extra[i].id == window)
            win = r->extra[i].window;
    if (win != NULL)
        (void)wm_window_move_start(win);
}

static void asks(struct runner *r)
{
    move_asks(r);
    keyboard_asks(r);
    magnifier_asks(r);
    snip_asks(r);
    uint32_t serial = kui__app_title_serial(r->app);
    if (serial != r->title_serial && r->window != NULL) {
        (void)wm_window_set_title(r->window, kui_app_title(r->app));
        r->title_serial = serial;
    }
    if (kui__app_take_front(r->app) && r->window != NULL)
        (void)wm_window_control(wm_window_id(r->window), WM_ACTION_ACTIVATE);
    /* 1.2: frames per refresh while the app wants them; full screen. A
     * refused full screen is taken back in the app, so it can say so. */
    bool animate = kui_app_frames(r->app) != 0 && r->window != NULL;
    if (animate != r->animating && r->window != NULL &&
        wm_window_animate(r->window, animate) == 0)
        r->animating = animate;         /* refused: tried again next turn */
    bool full = kui_app_full_screen(r->app);
    if (full != r->full_screen && r->window != NULL) {
        if (wm_window_set_fullscreen(r->window, full) == 0)
            r->full_screen = full;
        else
            (void)kui_full_screen(r->app, r->full_screen);
    }
    for (int i = 0; i < KUI_WINDOWS_MAX; i++) {
        struct extra *x = &r->extra[i];
        struct kui__window_info info;
        if (x->id == 0 || !kui__app_window_info(r->app, (uint32_t)i, &info) || info.id != x->id)
            continue;
        if (info.title_serial != x->title_serial) {
            (void)wm_window_set_title(x->window, info.title);
            x->title_serial = info.title_serial;
        }
        if (kui__app_window_take_front(r->app, x->id))
            (void)wm_window_control(wm_window_id(x->window), WM_ACTION_ACTIVATE);
    }
    for (uint32_t id = 0; id < KUI_TRAY_MAX; id++) {
        const struct kui__tray *t = kui__app_tray_of(r->app, id);
        if (t->serial == r->tray_serial[id])
            continue;
        r->tray_serial[id] = t->serial;
        if (t->msg == 0) {
            if (r->tray_shown[id])
                (void)wm_tray_remove(id);
            r->tray_shown[id] = false;
            continue;
        }
        r->tray_shown[id] = wm_tray_set(id, t->icon, t->tip) == 0;
        if (!r->tray_shown[id])
            continue;
        struct wm_tray_menu_item items[WM_TRAY_MENU_ITEMS];
        _Static_assert(KUI_TRAY_ITEMS_MAX <= WM_TRAY_MENU_ITEMS, "the desktop's menu holds ours");
        _Static_assert(KUI_TRAY_LABEL_MAX == WM_TRAY_LABEL_MAX, "a label is the desktop's");
        _Static_assert(KUI_TRAY_TIP_MAX == WM_TRAY_TIP_MAX, "a tooltip is the desktop's");
        _Static_assert(KUI_TRAY_ICON_MAX == WM_ICON_MAX, "an icon name is the desktop's");
        _Static_assert(KUI_TITLE_MAX == WM_TITLE_MAX, "a title is the desktop's");
        _Static_assert(KUI_TRAY_MAX == WM_TRAY_PER_PROGRAM, "the desktop's tray count");
        for (uint32_t i = 0; i < t->item_count; i++) {
            items[i].flags = (uint8_t)t->items[i].flags;    /* the same bits */
            memcpy(items[i].label, t->items[i].label, sizeof items[i].label);
        }
        (void)wm_tray_menu(id, items, t->item_count);
    }
}

static int32_t button_number(uint32_t button)
{
    return button == BUTTON_RIGHT ? 2 : button == BUTTON_MIDDLE ? 3 : 1;
}

/* Wait for a window event, a post, or one of the app's watched handles
 * (kui_watch). Returns wm_wait_event_any's 0, 1 or a negative error; 2
 * after the handles that were ready went to the app (and the posts'
 * pipe was drained), which needs nothing more of the caller. */
static int wait_for(struct runner *r, struct wm_event *ev, uint64_t timeout)
{
    int handles[1 + KUI_WATCH_MAX];
    uint32_t ready[1 + KUI_WATCH_MAX] = { 0 };
    handles[0] = r->wake_pipe[0];
    size_t n = 1 + kui__app_watches(r->app, handles + 1, KUI_WATCH_MAX);
    if (wm_standalone() && n > 1) {
        /* Standalone the window can't watch handles: look at them first. */
        struct handle_wait items[KUI_WATCH_MAX];
        for (size_t i = 1; i < n; i++)
            items[i - 1] = (struct handle_wait){ .handle = handles[i],
                                                 .wanted = HANDLE_READABLE };
        if (handle_wait(items, n - 1, 0) > 0) {
            for (size_t i = 1; i < n; i++)
                if (items[i - 1].ready != 0)
                    (void)kui__app_ready(r->app, handles[i], items[i - 1].ready);
            return 2;
        }
    }
    _Static_assert(1 + KUI_WATCH_MAX <= WM_WAIT_EXTRA_MAX, "the wake pipe and the watches fit");
    int got = wm_wait_event_any(ev, timeout, handles, n, ready);
    if (got != 2)
        return got;
    if (ready[0] != 0)
        drain_wakes(r);
    for (size_t i = 1; i < n; i++)
        if (ready[i] != 0)
            (void)kui__app_ready(r->app, handles[i], ready[i]);
    return 2;
}

/* ------------------------------------------------------------- the loop -- */

/* K486: tell the app when the window comes in front of the person, or
 * stops being there (kui_app_def.shown_msg). kui_post: in order with the
 * rest, on the UI thread; source PROGRAM, which no element and no agent
 * action can send. If the queue is full, the next change tries again. */
static void in_front_changed(struct runner *r)
{
    bool now = r->window != NULL && r->on_screen && r->visible && r->active;
    if (r->shown_msg == 0 || now == r->in_front)
        return;
    if (kui_post(r->app, r->shown_msg, now ? 1 : 0) == 0)
        r->in_front = now;
}

static const struct kui_clipboard clipboard = { sizeof clipboard, clip_get, clip_put, NULL };

/* A window of w x h points at the app's scale: its size in pixels. */
static int32_t pixels(int32_t points, uint32_t scale)
{
    int64_t p = (int64_t)points * (scale != 0 ? scale : 100) / 100;
    return p < WM_WINDOW_MIN_SIDE ? WM_WINDOW_MIN_SIDE
         : p > WM_WINDOW_MAX_SIDE ? WM_WINDOW_MAX_SIDE : (int32_t)p;
}

/* The main window's flags: resizable if the app is; 1.8: never taking
 * the keys for an on-screen keyboard (kui_keyboard_window). */
static uint32_t main_flags(const struct runner *r, const struct kui_app_def *def)
{
    return (def->resizable ? WM_FLAG_RESIZABLE : 0) |
           (kui_app_keyboard_window(r->app) != 0 ? WM_FLAG_NO_FOCUS : 0);
}

static void main_sized(struct runner *r)
{
    struct gfx_surface *s = wm_window_surface(r->window);
    r->w = s->width;
    r->h = s->height;
    r->all = true;
}

/* 1.1: make the desktop's windows what the app has: the main one hidden
 * or shown, the others opened and closed. A window the desktop refuses
 * is tried again on the next turn (the app keeps it open meanwhile). */
static void match_windows(struct runner *r, const struct kui_app_def *def)
{
    bool shown = kui_app_shown(r->app);
    if (!shown && r->window != NULL) {
        uint32_t scale = r->scale != 0 ? r->scale : 100;
        r->hidden_w = (int32_t)((int64_t)r->w * 100 / scale);
        r->hidden_h = (int32_t)((int64_t)r->h * 100 / scale);
        wm_window_close(r->window);
        r->window = NULL;
        r->on_screen = r->frame_asked = r->active = false;
    } else if (shown && r->window == NULL) {
        int e = 0;
        r->window = wm_window_open(kui_app_title(r->app), pixels(r->hidden_w, r->scale),
                                   pixels(r->hidden_h, r->scale),
                                   main_flags(r, def), def->icon, &e);
        if (r->window != NULL) {
            r->title_serial = kui__app_title_serial(r->app);
            r->cursor = WM_CURSOR_ARROW;
            r->visible = true;
            main_sized(r);
        }
    }
    for (int i = 0; i < KUI_WINDOWS_MAX; i++) {
        struct extra *x = &r->extra[i];
        struct kui__window_info info;
        bool open = kui__app_window_info(r->app, (uint32_t)i, &info);
        if (x->id != 0 && (!open || info.id != x->id)) {
            wm_window_close(x->window);
            memset(x, 0, sizeof *x);
        }
        if (open && x->id == 0) {
            int e = 0;
            struct wm_window *win = wm_window_open(info.title, pixels(info.width, r->scale),
                                                   pixels(info.height, r->scale),
                                                   info.resizable ? WM_FLAG_RESIZABLE : 0,
                                                   info.icon[0] != '\0' ? info.icon : def->icon,
                                                   &e);
            if (win == NULL)
                continue;
            struct gfx_surface *s = wm_window_surface(win);
            *x = (struct extra){ .id = info.id, .window = win, .w = s->width, .h = s->height,
                                 .all = true, .cursor = WM_CURSOR_ARROW,
                                 .title_serial = info.title_serial };
            kui_set_clipboard(kui_window_ui(r->app, info.id), &clipboard);
        }
    }
}

/* Which window an event is for: 0 the main one, n another, -1 none. */
static int64_t window_of(const struct runner *r, const struct wm_window *w)
{
    if (w == NULL)
        return -1;
    if (w == r->window)
        return 0;
    for (int i = 0; i < KUI_WINDOWS_MAX; i++)
        if (r->extra[i].id != 0 && r->extra[i].window == w)
            return r->extra[i].id;
    return -1;
}

static struct extra *extra_of(struct runner *r, uint32_t id)
{
    for (int i = 0; i < KUI_WINDOWS_MAX; i++)
        if (r->extra[i].id == id && id != 0)
            return &r->extra[i];
    return NULL;
}

/* Frame and paint every window that is open. False: stop (an error the
 * frame can't be drawn after, or the desktop is gone). */
/* Kovalen Look (K570): tell the desktop the menu bar's titles, so the
 * panel can show them while the window is maximized. Sent by the library
 * only when they changed (a cheap compare each frame). */
_Static_assert(KUI__BAR_MAX == WM_MENUBAR_MAX, "the panel's titles are kui's");

static void publish_menubar(struct wm_window *window, const kui_ui *ui)
{
    struct kui__bar_title t[KUI__BAR_MAX];
    struct wm_menu_title out[WM_MENUBAR_MAX];
    uint32_t count = kui__menubar(ui, t);
    memset(out, 0, sizeof out);
    for (uint32_t i = 0; i < count; i++) {
        size_t len = t[i].len < WM_MENU_TEXT_MAX - 1 ? t[i].len : WM_MENU_TEXT_MAX - 1;
        memcpy(out[i].text, t[i].text, len);
        out[i].flags = (uint8_t)((t[i].enabled ? WM_MENU_ENABLED : 0) |
                                 (t[i].open ? WM_MENU_OPEN : 0) |
                                 (t[i].focused ? WM_MENU_FOCUSED : 0));
        out[i].access_at = t[i].access_at < len ? (uint8_t)t[i].access_at : WM_MENU_NO_ACCESS;
    }
    (void)wm_window_set_menubar(window, out, count);    /* lost: sent again next change */
}

static bool draw_all(struct runner *r)
{
    if (r->window != NULL) {
        int e = kui_app_frame(r->app, r->w, r->h);
        if (e < 0 && e != -E2BIG && e != -ENOSPC && e != -EEXIST && e != -EINVAL &&
            e != -ENOENT)
            return false;               /* kui_end's errors leave a usable frame */
    }
    for (int i = 0; i < KUI_WINDOWS_MAX; i++) {
        struct extra *x = &r->extra[i];
        if (x->id != 0 && kui_window_is_open(r->app, x->id))
            (void)kui_window_frame(r->app, x->id, x->w, x->h);
    }
    if (kui_app_done(r->app, NULL))
        return true;
    if (r->window != NULL) {
        if (paint(r->window, kui_app_ui(r->app), r->all) == -EPIPE)
            return false;               /* the desktop is gone */
        r->all = false;
        publish_menubar(r->window, kui_app_ui(r->app));
        /* K486: our first frame is presented; the next frame the desktop
         * composes holds it. One callback says when (only if asked for). */
        if (r->shown_msg != 0 && !r->on_screen && !r->frame_asked &&
            wm_window_request_frame(r->window) == 0)
            r->frame_asked = true;
        set_cursor(r->window, kui_app_ui(r->app), &r->cursor);
    }
    for (int i = 0; i < KUI_WINDOWS_MAX; i++) {
        struct extra *x = &r->extra[i];
        kui_ui *ui = x->id != 0 ? kui_window_ui(r->app, x->id) : NULL;
        if (ui == NULL)
            continue;
        if (paint(x->window, ui, x->all) == -EPIPE)
            return false;
        x->all = false;
        publish_menubar(x->window, ui);
        set_cursor(x->window, ui, &x->cursor);
    }
    return true;
}

/* An event for one of the windows (`win` 0 the main one). */
static void window_event(struct runner *r, uint32_t win, const struct wm_event *ev)
{
    struct extra *x = win != 0 ? extra_of(r, win) : NULL;
    switch (ev->type) {
    case WM_EVENT_KEY:
        key_event(r, win, &ev->input);
        break;
    case WM_EVENT_POINTER:
        pointer_event(r, win, &ev->input);
        break;
    case WM_EVENT_FOCUS:
        if (win == 0)
            r->active = ev->on;
        if (!ev->on) {
            struct kui_event f = { .size = sizeof f, .kind = KUI_EV_FOCUS_LOST,
                                   .time_ms = uptime_ms() };
            send(r->app, win, &f);
        }
        break;
    case WM_EVENT_VISIBLE:
        if (win == 0) {
            r->visible = ev->on;
            if (!ev->on)
                (void)kui__app_minimized(r->app);
        }
        break;
    case WM_EVENT_FRAME:
        if (win == 0 && r->frame_asked) {
            r->frame_asked = false;
            r->on_screen = true;
        }
        if (win == 0 && r->animating && kui_app_frames(r->app) != 0) {
            /* 1.2: the picture due at this refresh; drawn right after */
            struct kui_msg m = { .size = sizeof m, .msg = kui_app_frames(r->app),
                                 .source = KUI_SOURCE_PROGRAM, .what = KUI_WHAT_FRAME,
                                 .value = (int64_t)ev->frame.next_ns };
            (void)kui_app_deliver(r->app, &m);
        }
        break;
    case WM_EVENT_RESIZE:
        if (win == 0) {
            main_sized(r);
        } else if (x != NULL) {
            struct gfx_surface *s = wm_window_surface(x->window);
            x->w = s->width;
            x->h = s->height;
            x->all = true;
        }
        break;
    case WM_EVENT_DRAG_ENTER:
    case WM_EVENT_DRAG_OVER:
    case WM_EVENT_DRAG_LEAVE:
    case WM_EVENT_DROP:
    case WM_EVENT_DRAG_DONE:
        if (win == 0)
            drag_event(r, ev);
        break;
    case WM_EVENT_MENUBAR:
        /* in the look (or out): the bar goes to the panel (or comes back) */
        kui__app_menubar_host(r->app, win, ev->menubar.count, ev->menubar.x, ev->menubar.top);
        if (win == 0)
            r->all = true;
        else if (x != NULL)
            x->all = true;
        break;
    case WM_EVENT_MENU_OPEN:
        (void)kui__app_menu_open(r->app, win, ev->menubar.index);
        break;
    case WM_EVENT_KEY_TARGET:
        if (win == 0 && kui_app_keyboard_window(r->app) != 0) {
            /* 1.8: where its keys go, or why not */
            struct kui_msg m = { .size = sizeof m, .msg = kui_app_keyboard_window(r->app),
                                 .source = KUI_SOURCE_PROGRAM, .what = KUI_WHAT_KEY_TARGET,
                                 .value = ev->keys.reason, .raw = &ev->keys,
                                 .raw_size = sizeof ev->keys };
            (void)kui_app_deliver(r->app, &m);
        }
        break;
    case WM_EVENT_CLOSE:
        if (win == 0)
            kui_app_close(r->app);
        else
            kui_window_closed_by_person(r->app, win);
        break;
    default:
        break;
    }
}

int kui_run_app(const struct kui_app_def *def)
{
    if (def == NULL || def->size < sizeof *def)
        return -EINVAL;
    struct runner r = { .wake_pipe = { -1, -1 }, .cursor = WM_CURSOR_ARROW,
                        .shown_msg = def->shown_msg, .visible = true };
    int e = kui_app_create(def, &r.app);
    if (e < 0)
        return e;
    kui__app_on_screen(r.app);          /* K539: a root program's windows refuse agents */
    /* Connect first (wm_connect), so the person's choices are known
     * before the window's size is worked out. */
    e = wm_connect();
    if (e < 0) {
        kui_app_destroy(r.app);
        return e;
    }
    follow(&r, true);
    r.hidden_w = def->width > 0 ? def->width : 640;
    r.hidden_h = def->height > 0 ? def->height : 400;
    /* An app that starts hidden (Search at login, in the tray) opens no
     * window until it is shown. */
    if (kui_app_shown(r.app)) {
        /* The app's title now, not def's: init may have set one (the
         * Video Player names the film it was started with), and the
         * serial below counts it as the window's. */
        r.window = wm_window_open(kui_app_title(r.app),
                                  pixels(r.hidden_w, r.scale), pixels(r.hidden_h, r.scale),
                                  main_flags(&r, def), def->icon, &e);
        if (r.window == NULL) {
            kui_app_destroy(r.app);
            return e < 0 ? e : -EIO;
        }
        main_sized(&r);
    }
    e = pipe_create(r.wake_pipe, PIPE_NONBLOCK);
    if (e < 0) {
        if (r.window != NULL)
            wm_window_close(r.window);
        kui_app_destroy(r.app);
        return e;
    }
    kui_app_set_wake(r.app, wake, &r);
    r.title_serial = kui__app_title_serial(r.app);  /* the window has it */
    running = &r;
    kui_set_clipboard(kui_app_ui(r.app), &clipboard);
    int code = 0;
    bool terminate_handled = false;     /* 1.15: our SIGTERM handler is in */
    for (;;) {
        /* 1.15: the app asked to hear SIGTERM (in setup or since): from
         * now on it does. One that came: the app's last update, then done. */
        if (!terminate_handled && kui_app_on_terminate(r.app) != 0) {
            terminate_wake = r.wake_pipe[1];
            if (terminate_install() == 0)
                terminate_handled = true;
        }
        if (terminate_handled && terminate_signalled)
            (void)kui_app_terminate(r.app);
        /* Each round, before the app's messages are handled: a change the
         * last event made (or a post the full queue refused) goes now. */
        in_front_changed(&r);
        uint32_t wait = kui_app_tick(r.app, uptime_ms());
        if (kui_app_done(r.app, &code))
            break;
        match_windows(&r, def);
        if (!draw_all(&r) || kui_app_done(r.app, &code))
            break;
        asks(&r);
        uint64_t timeout = wait == UINT32_MAX ? TIMEOUT_FOREVER : wait;
        if (wm_standalone() && timeout > STANDALONE_NAP_MS)
            timeout = STANDALONE_NAP_MS;    /* posts can't wake it: look often */
        struct wm_event ev;
        int got = wait_for(&r, &ev, timeout);
        if (got == -EINTR && terminate_handled && terminate_signalled)
            continue;                   /* 1.15: SIGTERM woke it: see above */
        if (got < 0)
            break;
        if (wm_standalone())
            drain_wakes(&r);            /* never watched there: keep it empty */
        if (got == 2 || got == 0)
            continue;
        switch (ev.type) {
        case WM_EVENT_GONE:
            kui_quit(r.app, 0);
            break;
        case WM_EVENT_SETTINGS:
            if (follow(&r, false)) {
                r.all = true;
                for (int i = 0; i < KUI_WINDOWS_MAX; i++)
                    r.extra[i].all = true;
            }
            break;
        case WM_EVENT_CHOSEN:
        case WM_EVENT_SAVED:
            chosen(&r, &ev);
            break;
        case WM_EVENT_TRAY:
            (void)kui__app_tray_event(r.app, ev.tray_id, KUI_WHAT_TRAY, button_number(ev.button));
            break;
        case WM_EVENT_TRAY_MENU:
            (void)kui__app_tray_event(r.app, ev.tray_id, KUI_WHAT_TRAY_MENU, ev.item);
            break;
        case WM_EVENT_MAGNIFIER:
            if (ev.magnifier.reason == WM_MAG_PERSON_KEYS)  /* K792: as the person made it */
                kui__app_magnify_now(r.app, ev.magnifier.width, ev.magnifier.height,
                                     ev.magnifier.zoom_pct);
            if (kui_app_magnifier(r.app) != 0) {
                /* 1.9: the lens as the desktop shows it, or why not */
                struct kui_msg m = { .size = sizeof m, .msg = kui_app_magnifier(r.app),
                                     .source = KUI_SOURCE_PROGRAM, .what = KUI_WHAT_MAGNIFIER,
                                     .value = ev.magnifier.reason, .raw = &ev.magnifier,
                                     .raw_size = sizeof ev.magnifier };
                (void)kui_app_deliver(r.app, &m);
            }
            break;
        case WM_EVENT_SNIP:
            if (kui_app_snipper(r.app) != 0) {
                /* 1.9: the person's snip, or why none; its pixels are
                 * the app's to copy during update */
                struct kui_msg m = { .size = sizeof m, .msg = kui_app_snipper(r.app),
                                     .source = KUI_SOURCE_PROGRAM, .what = KUI_WHAT_SNIP,
                                     .value = ev.snip.result, .raw = &ev.snip,
                                     .raw_size = sizeof ev.snip };
                (void)kui_app_deliver(r.app, &m);
            }
            wm_snip_release();
            break;
        case WM_EVENT_MEDIA:
            if (kui_app_media_listener(r.app) != 0) {
                /* 1.14: the person's press on the media island or a media
                 * key (the desktop sends only those), or a refusal */
                struct kui_msg m = {
                    .size = sizeof m, .msg = kui_app_media_listener(r.app),
                    .source = ev.media.what == WM_MEDIA_EV_REFUSED ? KUI_SOURCE_PROGRAM
                                                                   : KUI_SOURCE_PERSON,
                    .what = KUI_WHAT_MEDIA, .value = ev.media.what, .raw = &ev.media,
                    .raw_size = sizeof ev.media };
                (void)kui_app_deliver(r.app, &m);
            }
            break;
        case WM_EVENT_SUMMON:
            if (!kui__app_summon(r.app) && r.window != NULL)
                (void)wm_window_control(wm_window_id(r.window), WM_ACTION_ACTIVATE);
            break;
        default: {
            int64_t win = window_of(&r, ev.window);
            if (win >= 0)
                window_event(&r, (uint32_t)win, &ev);
            break;
        }
        }
    }
    /* The app is over. Its tasks are asked to stop, and its windows, tray
     * icons and unfinished saves go first (audit 15, X14): a worker stuck
     * in I/O then keeps no frozen window on the screen while we wait for it.
     * Saves left unfinished are thrown away (the old files stay). */
    kui__app_cancel_tasks(r.app);
    for (int i = 0; i < WM_CHOOSE_OPEN_MAX; i++)
        if (r.choosing[i].request != 0 && r.choosing[i].saving)
            (void)wm_save_finish(r.choosing[i].request, false);
    for (uint32_t id = 0; id < KUI_TRAY_MAX; id++)
        if (r.tray_shown[id])
            (void)wm_tray_remove(id);   /* the app is over: so are its icons */
    for (int i = 0; i < KUI_WINDOWS_MAX; i++)
        if (r.extra[i].id != 0)
            wm_window_close(r.extra[i].window);
    if (r.window != NULL)
        wm_window_close(r.window);
    /* K1341: a task whose work never returns (blocked in I/O, never asking
     * kui_task_cancelled) must not keep the process alive with no window.
     * Waited for at most KUI__TASK_END_MS; then the process ends here, as
     * the program asked, with the stuck task named in the log. Not a
     * return: its worker may still use the program's data (and the app's),
     * so nothing is freed under it and no exit handler runs beside it. */
    uint64_t until = uptime_ms() + KUI__TASK_END_MS;
    uint32_t stuck_msg = 0;
    int stuck;
    while ((stuck = kui__app_task_stuck(r.app, &stuck_msg)) != 0 && uptime_ms() < until)
        sleep_ms(10);
    if (stuck != 0) {
        (void)program_log(LOG_PROBLEM, "kui: task %d (message %u) did not stop within %u ms "
                          "of the app's end; the program ends without it",
                          stuck, stuck_msg, KUI__TASK_END_MS);
        syscall1(SYS_EXIT, code);       /* the whole process, at once */
        for (;;)
            __asm__ volatile ("ud2");   /* SYS_EXIT never returns */
    }
    kui__app_end_tasks(r.app);          /* no worker wakes a closed pipe */
    kui_app_set_wake(r.app, NULL, NULL);
    if (terminate_handled) {
        /* 1.15: the pipe closes now; a SIGTERM that came stays noted (the
         * program is ending as asked: a second one must not cut its last
         * steps short, the shutdown's kill is the backstop); else the
         * default is back for the rest of the program. */
        terminate_wake = -1;
        if (!terminate_signalled)
            terminate_uninstall();
    }
    running = NULL;
    handle_close(r.wake_pipe[0]);
    handle_close(r.wake_pipe[1]);
    kui_app_destroy(r.app);
    return code;
}

int kui_run(const char *title, void *state, size_t state_size, kui_view_fn view,
            kui_update_fn update)
{
    struct kui_app_def def = { .size = sizeof def, .title = title, .state = state,
                               .state_size = state_size, .view = view, .update = update,
                               .resizable = true };
    return kui_run_app(&def);
}

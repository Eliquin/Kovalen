/*
 * app.c - Kovalen UI's declarative app (kui.h "the declarative app";
 * TOOLKIT.md section 5): the state, the view and the update, and what
 * runs around them - timers, messages posted from other threads, and the
 * undo history (C3, docs/AI.md "undo and recovery").
 *
 * Nothing here knows about windows: the platform layer (run/kovalen.c,
 * kui_run) opens the window and feeds this file's kui_app_* calls, and a
 * test or an app's --selftest feeds the same calls without a screen.
 *
 * THE LOOP. Each message - from an element, a timer or kui_post - goes to
 * update; afterwards the view is described again (kui_app_frame), and the
 * core's diff redraws only what changed. A frame is described only when
 * something asked for one (a message, a size change, a list that
 * scrolled), so an idle app costs nothing.
 *
 * UNDO. Before each update the state is copied (state_size bytes: a
 * plain-data state); if update calls kui_undoable, that copy becomes an
 * undo step, with the message's source and agent. Undo swaps the state
 * with the step (the present goes to the redo list); a new step clears
 * the redo list. Typing in one text box is one step: a change message
 * from the same element as the newest step, with nothing taken back in
 * between, adds no new step. At most KUI_UNDO_STEPS steps and
 * KUI_UNDO_BYTES bytes are kept; the oldest go first.
 *
 * THREADS. Everything runs on the UI thread except kui_post, which takes
 * a short spin lock around a ring of KUI_POSTS messages and then calls
 * the platform's wake function (kui_run writes a byte into a pipe its
 * loop watches). A tick takes at most KUI_POSTS_PER_TICK of them, so
 * a busy poster can't keep timers and input waiting.
 */
#include "kui/internal.h"
#include "gfx/font.h"              /* gfx_utf8_next: the asks' text checks */

#define KUI_POSTS       256
#define KUI_POSTS_PER_TICK 64          /* K524: the rest on the next tick    */
/* KUI_UNDO_STEPS (100) is in kui.h */
#define KUI_UNDO_BYTES  (32u * 1024u * 1024u)
#define TIMER_MAX_MS    (24u * 60u * 60u * 1000u)

struct timer {
    int      id;                        /* 0: free                            */
    uint32_t msg;
    uint32_t period;                    /* ms; 0: once                        */
    uint64_t due;
    uint32_t source, agent;             /* whose update started it (audit 15) */
};

/* A task (kui_task_start): a slot is taken until its message is
 * delivered, so the worker's pointer to it stays good while it runs. */
struct kui_task {
    int      id;                        /* 0: free                            */
    uint32_t msg;
    kui_task_fn work;
    void    *data;
    struct kui_app *app;
    uint32_t source, agent;             /* who acted when it was started       */
    uint64_t self;                      /* atomic: its worker (kui__thread_me)
                                           while the work runs; 0 after       */
    bool     cancel;                    /* atomic: asked to stop              */
    bool     done;                      /* atomic: the work returned          */
    int64_t  result;                    /* written before done                */
    kui__thread thread;
};

/* 1.1: a window besides the main one (kui_window_open). A closed one
 * keeps its slot (id 0 at once, so it isn't open) until reap_windows
 * frees its elements outside any update. */
struct window {
    uint32_t    id;                     /* 0: free, or closed                  */
    kui_ui     *ui;                     /* NULL: the slot is free              */
    kui_view_fn view;
    uint32_t    close_msg;
    char       *title;
    char        icon[KUI_TRAY_ICON_MAX];
    int32_t     width, height;          /* points (the def's)                  */
    bool        resizable, dirty, front;
    int32_t     frame_w, frame_h;       /* the last frame's pixels             */
    uint32_t    title_serial;
};

struct step {                           /* an undo (or redo) step             */
    void    *state;                     /* state_size bytes                   */
    struct kui_undo_info info;
};

struct kui_app {
    kui_ui *ui;
    struct kui_app_def def;
    char   *title;
    void   *before;                     /* the state before this update       */
    bool    in_update, undoable, dirty, done;
    bool    swapped;                    /* this update took a step back or on */
    int     code;
    int32_t width, height;
    uint64_t now;
    struct timer timers[KUI_MAX_TIMERS];
    int     next_timer_id;
    /* undo and redo: stacks, the newest last */
    struct step undo[KUI_UNDO_STEPS], redo[KUI_UNDO_STEPS];
    uint32_t undo_count, redo_count;
    bool    typing;                     /* the newest step is still being typed */
    /* posts: a ring under a spin lock */
    uint32_t lock;
    struct { uint32_t msg; int64_t value; uint32_t source, agent; } posts[KUI_POSTS];
    uint32_t post_head, post_count;
    void  (*wake)(void *user);
    void   *wake_user;
    /* tasks: started and joined on the UI thread; a worker only sets its
     * slot's result and done */
    struct kui_task tasks[KUI_MAX_TASKS];
    int     next_task_id;
    const struct kui_msg *current;      /* the message update is handling     */
    /* audit 15 (docs/AI.md 3.1): what an agent's update starts is the
     * agent's doing. agent_live counts what can post for an agent - an
     * agent's update running, an agent's task - so kui_post asks which
     * thread it is on only then; update_thread is the UI thread's number
     * while an update runs (0 between them). Both atomic. */
    uint32_t agent_live;
    uint64_t update_thread;
    /* 1.1: what the app asked of its window (kui_run looks each turn) */
    uint32_t title_serial;
    bool     front;
    uint32_t frames_msg;                /* 1.2: kui_frames                    */
    bool     full_screen;               /* 1.2: kui_full_screen, as asked     */
    /* 1.8: the on-screen keyboard's calls (kui_keyboard_window ...): keys
     * waiting for kui_run's next turn (a ring), the dock and a new size
     * asked for, each with a serial the runner compares. */
    uint32_t keyboard_msg;
    struct kui_key_sent keys[KUI_KEYS_QUEUED];
    uint32_t key_head, key_count;
    int32_t  dock_points;
    uint32_t dock_serial;
    int32_t  size_w, size_h;
    uint32_t size_serial;
    /* 1.13: kui_begin_move, as last asked (K786) */
    uint32_t move_window, move_serial;
    /* 1.9: the Magnifier's lens, as last asked, with its serial */
    uint32_t magnifier_msg;
    bool     mag_on;
    bool     mag_answered;          /* audit 17 F1: the platform answered
                                       since the last ask (Super+Esc, a
                                       refusal, the lock): the next ask is
                                       sent even if it matches the last */
    int32_t  mag_w, mag_h;
    uint32_t mag_zoom, mag_serial;
    uint32_t snip_msg;
    uint32_t media_msg;                 /* 1.14: kui_media_listener */
    uint32_t terminate_msg;             /* 1.15: kui_on_terminate */
    uint32_t snip_mode, snip_delay, snip_serial;
    struct { int handle; uint32_t msg; } watches[KUI_WATCH_MAX];
    uint32_t watch_count;
    struct kui__tray tray[KUI_TRAY_MAX];
    /* 1.1: several windows; the main one hidden (kui_app_show) */
    struct window windows[KUI_WINDOWS_MAX];
    bool    on_screen;                  /* K539: run by kui_run (kui__app_on_screen) */
    uint32_t next_window;
    bool     hidden;
};

static void lock(struct kui_app *app)
{
    while (__atomic_exchange_n(&app->lock, 1, __ATOMIC_ACQUIRE) != 0)
        __builtin_ia32_pause();         /* held for a few instructions only */
}

static void unlock(struct kui_app *app)
{
    __atomic_store_n(&app->lock, 0, __ATOMIC_RELEASE);
}

/* -------------------------------------------------------------- making -- */

/* K539: the runner shows this app on the screen: its windows, now and
 * later, refuse agents when the program runs as root (core.c). */
void kui__app_on_screen(kui_app *app)
{
    if (app == NULL)
        return;
    app->on_screen = true;
    kui__on_screen(app->ui);
    for (int i = 0; i < KUI_WINDOWS_MAX; i++)
        if (app->windows[i].ui != NULL)
            kui__on_screen(app->windows[i].ui);
}

int kui_app_create(const struct kui_app_def *def, kui_app **out)
{
    if (out == NULL)
        return -EINVAL;
    *out = NULL;
    if (def == NULL || def->size < sizeof *def || def->view == NULL || def->update == NULL ||
        (def->state_size > 0 && def->state == NULL) || def->state_size > KUI_UNDO_BYTES)
        return -EINVAL;
    struct kui_app *app = calloc(1, sizeof *app);
    if (app == NULL)
        return -ENOMEM;
    app->def = *def;
    if (def->title != NULL) {
        size_t n = strlen(def->title);
        app->title = malloc(n + 1);
        if (app->title == NULL) {
            free(app);
            return -ENOMEM;
        }
        memcpy(app->title, def->title, n + 1);
    }
    app->def.title = app->title;
    if (def->state_size > 0) {
        app->before = malloc(def->state_size);
        if (app->before == NULL) {
            free(app->title);
            free(app);
            return -ENOMEM;
        }
    }
    struct kui_config config = { .size = sizeof config, .max_elements = def->max_elements,
                                 .text_bytes = def->text_bytes };
    int e = kui_create(&config, &app->ui);
    if (e < 0) {
        free(app->before);
        free(app->title);
        free(app);
        return e;
    }
    if (def->theme != NULL)
        kui_set_theme(app->ui, def->theme);
    kui_set_scale(app->ui, def->scale != 0 ? def->scale : 100);
    app->next_timer_id = 1;
    app->next_task_id = 1;
    app->next_window = 1;
    app->dirty = true;
    if (def->setup != NULL) {           /* the app's classes and templates */
        int r = def->setup(app, def->user);
        if (r < 0) {
            kui_app_destroy(app);
            return r;
        }
    }
    *out = app;
    return 0;
}

static void drop_steps(struct step *steps, uint32_t *count)
{
    for (uint32_t i = 0; i < *count; i++)
        free(steps[i].state);
    *count = 0;
}

static void free_window(struct window *w)
{
    kui_destroy(w->ui);
    free(w->title);
    memset(w, 0, sizeof *w);
}

void kui_app_destroy(kui_app *app)
{
    if (app == NULL)
        return;
    kui__app_end_tasks(app);
    for (int i = 0; i < KUI_WINDOWS_MAX; i++)
        if (app->windows[i].ui != NULL)
            free_window(&app->windows[i]);
    drop_steps(app->undo, &app->undo_count);
    drop_steps(app->redo, &app->redo_count);
    kui_destroy(app->ui);
    free(app->before);
    free(app->title);
    free(app);
}

kui_ui *kui_app_ui(kui_app *app)
{
    return app->ui;
}

void kui_app_set_wake(kui_app *app, void (*wake)(void *user), void *user)
{
    lock(app);
    app->wake = wake;
    app->wake_user = user;
    unlock(app);
}

/* ----------------------------------------------------------- the loop -- */

static void take_messages(struct kui_app *app);

int kui_app_frame(kui_app *app, int32_t width, int32_t height)
{
    if (!app->dirty && width == app->width && height == app->height)
        return 0;
    app->dirty = false;
    app->width = width;
    app->height = height;
    kui_begin(app->ui, width, height);
    app->def.view(app->ui, app->def.state, app->def.user);
    int r = kui_end(app->ui);
    /* 1.1: a custom element was told its new size (KUI_WHAT_SIZE): let
     * the app take it now and describe the frame again, once, so what is
     * drawn already fits (Terminal's grid). */
    if (r == 0 && (app->ui->revealed || app->ui->list_short))
        app->dirty = true;              /* 1.1: kui_list_reveal scrolled; or a
                                           list's new size shows other items */
    if (r == 0 && (app->ui->sized || app->ui->revealed || app->ui->list_short) &&
        !app->in_update) {
        take_messages(app);
        if (app->dirty && !app->done) {
            app->dirty = false;
            kui_begin(app->ui, width, height);
            app->def.view(app->ui, app->def.state, app->def.user);
            r = kui_end(app->ui);
        }
    }
    return r;
}

/* Keep a step: the state before this update, made by message m. */
static void push_step(struct kui_app *app, const struct kui_msg *m)
{
    /* typing goes on in the same box: the step from its first change stays */
    bool typing = m->what == KUI_WHAT_PRESS && m->text != NULL && m->value == KUI_EDIT_CHANGED;
    /* ... by the same hand only (audit 15): an agent's change to the box
     * the person types in is a step of its own, shown as the agent's and
     * taken back alone (docs/AI.md 3.1), and so is the person's typing after
     * it */
    const struct kui_undo_info *last = app->undo_count > 0 ? &app->undo[app->undo_count - 1].info
                                                           : NULL;
    if (typing && app->typing && last != NULL && app->redo_count == 0 &&
        last->element == m->element && last->source == m->source && last->agent == m->agent)
        return;
    void *copy = malloc(app->def.state_size);
    if (copy == NULL) {
        kui__fail(app->ui, -ENOMEM);    /* the change stays; it can't be undone */
        app->typing = false;
        return;
    }
    memcpy(copy, app->before, app->def.state_size);
    /* within the limits: the oldest steps go */
    uint64_t limit = KUI_UNDO_BYTES / app->def.state_size;
    if (limit > KUI_UNDO_STEPS)
        limit = KUI_UNDO_STEPS;
    if (limit == 0)
        limit = 1;
    while (app->undo_count >= limit) {
        free(app->undo[0].state);
        memmove(&app->undo[0], &app->undo[1], (app->undo_count - 1) * sizeof app->undo[0]);
        app->undo_count--;
    }
    app->undo[app->undo_count++] = (struct step){
        .state = copy,
        .info = { .size = sizeof(struct kui_undo_info), .msg = m->msg, .element = m->element,
                  .source = m->source, .agent = m->agent },
    };
    drop_steps(app->redo, &app->redo_count);
    app->typing = typing;
}

static void run_update(struct kui_app *app, const struct kui_msg *m)
{
    if (app->def.state_size > 0)
        memcpy(app->before, app->def.state, app->def.state_size);
    app->in_update = true;
    app->undoable = false;
    app->swapped = false;
    app->current = m;                   /* who acted, for kui_task_start */
    bool agent = m->source == KUI_SOURCE_AGENT;
    uint64_t outer = __atomic_load_n(&app->update_thread, __ATOMIC_RELAXED);
    if (agent) {                        /* its posts are the agent's too */
        __atomic_store_n(&app->update_thread, kui__thread_me(), __ATOMIC_RELAXED);
        __atomic_add_fetch(&app->agent_live, 1, __ATOMIC_SEQ_CST);
    }
    app->def.update(app, app->def.state, m, app->def.user);
    if (agent) {
        __atomic_sub_fetch(&app->agent_live, 1, __ATOMIC_SEQ_CST);
        __atomic_store_n(&app->update_thread, outer, __ATOMIC_RELAXED);
    }
    app->current = NULL;
    app->in_update = false;
    if (app->undoable)
        push_step(app, m);
    else if (m->element != 0)
        app->typing = false;            /* something else was done meanwhile */
    app->dirty = true;
    for (int i = 0; i < KUI_WINDOWS_MAX; i++)
        app->windows[i].dirty = true;   /* the state is every window's */
}

/* Every message the frames' elements queued, to update: the main
 * window's, then each other window's (with its number). An update may
 * close a window: its elements stay until reap_windows, but it gives
 * nothing more once closed. */
static void take_messages(struct kui_app *app)
{
    struct kui_msg m;
    while (!app->done && kui_message(app->ui, &m))
        run_update(app, &m);
    for (int i = 0; i < KUI_WINDOWS_MAX; i++) {
        struct window *w = &app->windows[i];
        while (!app->done && w->id != 0 && kui_message(w->ui, &m)) {
            m.window = w->id;
            run_update(app, &m);
        }
    }
}

/* Free the windows closed since the last tick (never inside an update:
 * the message being handled may point into a closed window's text). */
static void reap_windows(struct kui_app *app)
{
    if (app->in_update)
        return;
    for (int i = 0; i < KUI_WINDOWS_MAX; i++)
        if (app->windows[i].id == 0 && app->windows[i].ui != NULL)
            free_window(&app->windows[i]);
}

/* Undo (or redo): swap the state with the newest step of `from`, keeping
 * the present on `to`. */
static int swap_step(struct kui_app *app, struct step *from, uint32_t *from_count,
                     struct step *to, uint32_t *to_count)
{
    if (*from_count == 0 || app->def.state_size == 0)
        return -ENOENT;
    struct step s = from[--*from_count];
    if (app->in_update) {               /* an Undo button's update: its own */
        app->swapped = true;            /* copy is spent, so it can't be a */
        app->undoable = false;          /* step itself                     */
    }
    /* the present goes where the step was taken from's counterpart; the
     * step's memory holds it (a swap: no allocation can fail here) */
    memcpy(app->before, app->def.state, app->def.state_size);
    memcpy(app->def.state, s.state, app->def.state_size);
    memcpy(s.state, app->before, app->def.state_size);
    to[(*to_count)++] = s;
    app->typing = false;
    app->dirty = true;
    return 0;
}

int kui_undo(kui_app *app)
{
    return swap_step(app, app->undo, &app->undo_count, app->redo, &app->redo_count);
}

int kui_redo(kui_app *app)
{
    return swap_step(app, app->redo, &app->redo_count, app->undo, &app->undo_count);
}

bool kui_undo_peek(const kui_app *app, bool redo, struct kui_undo_info *out)
{
    uint32_t count = redo ? app->redo_count : app->undo_count;
    if (count == 0 || out == NULL)
        return false;
    *out = (redo ? app->redo : app->undo)[count - 1].info;
    return true;
}

uint32_t kui_undo_states(const kui_app *app, const void **out, uint32_t max)
{
    uint32_t n = 0;
    for (uint32_t i = 0; i < app->undo_count; i++, n++)
        if (out != NULL && n < max)
            out[n] = app->undo[i].state;
    for (uint32_t i = 0; i < app->redo_count; i++, n++)
        if (out != NULL && n < max)
            out[n] = app->redo[i].state;
    return n;
}

int kui_undoable(kui_app *app)
{
    if (!app->in_update || app->def.state_size == 0 || app->swapped)
        return -EINVAL;
    app->undoable = true;
    return 0;
}

/* Ctrl+Z, Ctrl+Y and Ctrl+Shift+Z no element used: the app's undo and
 * redo, in any of its windows. */
static uint32_t undo_keys(kui_app *app, const struct kui_event *e, uint32_t r)
{
    if (!(r & KUI_HANDLED) && e != NULL && e->size >= sizeof *e &&
        e->kind == KUI_EV_KEY_DOWN && (e->modifiers & KUI_MOD_CTRL) &&
        !(e->modifiers & KUI_MOD_ALT)) {
        bool shift = (e->modifiers & KUI_MOD_SHIFT) != 0;
        if ((e->key == 'z' && !shift && kui_undo(app) == 0) ||
            ((e->key == 'y' || (e->key == 'z' && shift)) && kui_redo(app) == 0))
            r |= KUI_HANDLED;
    }
    return r;
}

/* TK4: a key or typing no element used, to an app that wants it (a
 * calculator takes digits wherever the keyboard is); 1.1: from another
 * window too, with .window its number. */
static uint32_t unused_key(kui_app *app, const struct kui_event *e, uint32_t r, uint32_t window)
{
    if (!(r & KUI_HANDLED) && app->def.keys_msg != 0 && e != NULL && e->size >= sizeof *e &&
        !app->done && (e->kind == KUI_EV_KEY_DOWN || (e->kind == KUI_EV_TEXT && e->text != NULL &&
                                                      e->text_len > 0))) {
        struct kui_msg m = { .size = sizeof m, .msg = app->def.keys_msg,
                             .source = KUI_SOURCE_PERSON, .window = window };
        if (e->kind == KUI_EV_KEY_DOWN) {
            m.what = KUI_WHAT_KEY;
            m.value = e->key;
            m.last = e->modifiers;
        } else {
            m.what = KUI_WHAT_TEXT;
            m.text = e->text;
            m.text_len = e->text_len;
        }
        run_update(app, &m);
        r |= KUI_HANDLED;
    }
    return r;
}

uint32_t kui_app_event(kui_app *app, const struct kui_event *e)
{
    /* the app's clock only moves forward (K525): an old or out-of-order
     * event must not move timers' deadlines back, as kui_app_tick's rule */
    if (e != NULL && e->size >= sizeof *e && e->time_ms > app->now)
        app->now = e->time_ms;
    uint32_t r = kui_event(app->ui, e);
    if (r & KUI_REBUILD)
        app->dirty = true;
    r = undo_keys(app, e, r);
    take_messages(app);
    return unused_key(app, e, r, 0);
}

bool kui_app_raw_key(kui_app *app, const void *event, size_t size)
{
    if (app == NULL || event == NULL || size == 0 || size > UINT32_MAX || app->done ||
        app->in_update)
        return false;
    int32_t i = kui__raw_keys_node(app->ui);
    if (i == KUI_NONE)
        return false;
    const struct kui_node *n = &app->ui->nodes[i];
    struct kui_msg m = { .size = sizeof m, .msg = n->p.msg, .element = n->id,
                         .source = KUI_SOURCE_PERSON, .what = KUI_WHAT_RAW_KEY, .raw = event,
                         .raw_size = (uint32_t)size };
    run_update(app, &m);
    return true;
}

bool kui_app_deliver(kui_app *app, const struct kui_msg *m)
{
    if (app == NULL || m == NULL || m->size < sizeof *m || app->done || app->in_update)
        return false;
    /* Audit 17 F1: the platform said what the lens shows now (it may have
     * taken it away by itself: Super+Esc, a refusal, the lock). What kui
     * last asked is no longer what is true, so the app's next ask goes
     * out even if it equals the last one - else "on" again after
     * Super+Esc would be dropped as "asked already" and never answered. */
    if (m->what == KUI_WHAT_MAGNIFIER && m->source == KUI_SOURCE_PROGRAM &&
        app->magnifier_msg != 0 && m->msg == app->magnifier_msg)
        app->mag_answered = true;
    run_update(app, m);
    return true;
}

void kui_app_close(kui_app *app)
{
    if (app->def.close_msg == 0) {
        kui_quit(app, 0);
        return;
    }
    struct kui_msg m = { .size = sizeof m, .msg = app->def.close_msg,
                         .source = KUI_SOURCE_PERSON, .what = KUI_WHAT_CLOSE };
    run_update(app, &m);
}

int kui_app_follow(kui_app *app, const struct kui_choices *c, const struct kui_theme *system_theme)
{
    if (app == NULL || app->in_update)
        return -EINVAL;
    int e = kui_set_choices(app->ui, c);
    if (e < 0)
        return e;
    c = kui_get_choices(app->ui);       /* checked, and whole (a 1.0 program's
                                           shorter struct has no high_contrast) */
    struct kui_theme t;
    if (c->high_contrast) {
        /* the person's need wins over every look: the app's own theme, the
         * dark or light choice and the accent (TOOLKIT.md 6b) */
        t = *kui_theme_builtin_high_contrast();
    } else if (app->def.theme != NULL) {
        t = *app->def.theme;            /* the app's own look stays its own */
    } else {
        t = system_theme != NULL ? *system_theme : *kui_theme_builtin();
        kui_theme_set_accent(&t, c->accent, c->dark);
    }
    kui_theme_set_text_size(&t, c->text_size);   /* help with reading wins */
    if (c->reduce_motion)
        kui_theme_reduce_motion(&t);
    kui_set_theme(app->ui, &t);
    uint32_t scale = app->def.scale != 0 ? app->def.scale : c->scale;
    kui_set_scale(app->ui, scale);
    app->dirty = true;
    for (int i = 0; i < KUI_WINDOWS_MAX; i++) {
        struct window *w = &app->windows[i];
        if (w->id == 0)
            continue;
        (void)kui_set_choices(w->ui, c);    /* checked above */
        kui_set_theme(w->ui, &t);
        kui_set_scale(w->ui, scale);
        w->dirty = true;
    }
    if (app->def.choices_msg != 0) {
        struct kui_msg m = { .size = sizeof m, .msg = app->def.choices_msg,
                             .source = KUI_SOURCE_PROGRAM };
        run_update(app, &m);
    }
    return (int)kui_scale(app->ui);
}

void kui_quit(kui_app *app, int code)
{
    if (!app->done) {
        app->done = true;
        app->code = code;
    }
}

bool kui_app_done(const kui_app *app, int *code)
{
    if (app->done && code != NULL)
        *code = app->code;
    return app->done;
}

/* -------------------------------------------------------- timers, posts -- */

/* Who a timer or task started now acts for (audit 15, docs/AI.md 3.1):
 * started while update handles an agent's message, the agent; else the
 * program. */
static void cause_of(const struct kui_app *app, uint32_t *source, uint32_t *agent)
{
    const struct kui_msg *cause = app->in_update ? app->current : NULL;
    bool by_agent = cause != NULL && cause->source == KUI_SOURCE_AGENT;
    *source = by_agent ? KUI_SOURCE_AGENT : KUI_SOURCE_PROGRAM;
    *agent = by_agent ? cause->agent : 0;
}

int kui_timer_start(kui_app *app, uint32_t msg, uint32_t ms, bool repeat)
{
    if (msg == 0 || ms == 0 || ms > TIMER_MAX_MS)
        return -EINVAL;
    for (int i = 0; i < KUI_MAX_TIMERS; i++) {
        struct timer *t = &app->timers[i];
        if (t->id != 0)
            continue;
        t->id = app->next_timer_id;
        /* ids go up and never repeat while the app runs (2^31 of them) */
        app->next_timer_id = app->next_timer_id == INT32_MAX ? 1 : app->next_timer_id + 1;
        t->msg = msg;
        t->period = repeat ? ms : 0;
        t->due = app->now + ms;
        cause_of(app, &t->source, &t->agent);
        return t->id;
    }
    return -E2BIG;
}

bool kui_timer_stop(kui_app *app, int id)
{
    for (int i = 0; i < KUI_MAX_TIMERS; i++)
        if (id > 0 && app->timers[i].id == id) {
            app->timers[i].id = 0;
            return true;
        }
    return false;
}

/* Whose doing a kui_post is (audit 15): on the UI thread inside an
 * agent's update, or on the worker of a task an agent's update started,
 * the agent's; else the program's. Any thread may call it: the UI thread's
 * number and each worker's are atomic, and only a worker sets its own. */
static void post_cause(struct kui_app *app, uint32_t *source, uint32_t *agent)
{
    *source = KUI_SOURCE_PROGRAM;
    *agent = 0;
    if (__atomic_load_n(&app->agent_live, __ATOMIC_SEQ_CST) == 0)
        return;                         /* no agent at work: no need to ask */
    uint64_t me = kui__thread_me();
    if (__atomic_load_n(&app->update_thread, __ATOMIC_RELAXED) == me) {
        cause_of(app, source, agent);   /* the UI thread, in update */
        return;
    }
    for (int i = 0; i < KUI_MAX_TASKS; i++) {
        struct kui_task *t = &app->tasks[i];
        if (__atomic_load_n(&t->self, __ATOMIC_ACQUIRE) == me) {
            *source = t->source;        /* written before its worker began */
            *agent = t->agent;
            return;
        }
    }
}

int kui_post(kui_app *app, uint32_t msg, int64_t value)
{
    if (msg == 0)
        return -EINVAL;
    uint32_t source, agent;
    post_cause(app, &source, &agent);
    lock(app);
    if (app->post_count == KUI_POSTS) {
        unlock(app);
        return -ENOSPC;
    }
    uint32_t at = (app->post_head + app->post_count) % KUI_POSTS;
    app->posts[at].msg = msg;
    app->posts[at].value = value;
    app->posts[at].source = source;
    app->posts[at].agent = agent;
    app->post_count++;
    void (*wake)(void *) = app->wake;
    void *user = app->wake_user;
    unlock(app);
    if (wake != NULL)
        wake(user);
    return 0;
}

/* ---------------------------------------------------------------- tasks -- */

static int task_main(void *p)
{
    struct kui_task *t = p;
    __atomic_store_n(&t->self, kui__thread_me(), __ATOMIC_RELEASE);
    int64_t result = t->work(t->data, t);
    __atomic_store_n(&t->self, 0, __ATOMIC_RELEASE);   /* its posts end here */
    t->result = result;
    __atomic_store_n(&t->done, true, __ATOMIC_RELEASE);
    /* wake the loop as kui_post does (the wake function is set before
     * kui_run's loop starts and cleared only after the tasks are joined) */
    struct kui_app *app = t->app;
    lock(app);
    void (*wake)(void *) = app->wake;
    void *user = app->wake_user;
    unlock(app);
    if (wake != NULL)
        wake(user);
    return 0;
}

/* A task's slot given back (its worker joined, or never started). */
static void task_free(struct kui_app *app, struct kui_task *t)
{
    if (t->source == KUI_SOURCE_AGENT)
        __atomic_sub_fetch(&app->agent_live, 1, __ATOMIC_SEQ_CST);
    t->id = 0;
}

int kui_task_start(kui_app *app, uint32_t msg, kui_task_fn work, void *data)
{
    if (app == NULL || msg == 0 || work == NULL || app->done)
        return -EINVAL;
    struct kui_task *t = NULL;
    for (int i = 0; i < KUI_MAX_TASKS && t == NULL; i++)
        if (app->tasks[i].id == 0)
            t = &app->tasks[i];
    if (t == NULL)
        return -E2BIG;
    int id = app->next_task_id;
    app->next_task_id = id == INT32_MAX ? 1 : id + 1;
    /* started while update handles an agent's message: the result is the
     * agent's doing too (its message says so, and so does its undo step) */
    uint32_t source, agent;
    cause_of(app, &source, &agent);
    t->id = id;
    t->msg = msg;
    t->work = work;
    t->data = data;
    t->app = app;
    t->source = source;
    t->agent = agent;
    t->result = 0;
    __atomic_store_n(&t->self, 0, __ATOMIC_RELAXED);    /* kui_post reads it */
    __atomic_store_n(&t->cancel, false, __ATOMIC_RELAXED);
    __atomic_store_n(&t->done, false, __ATOMIC_RELAXED);
    if (source == KUI_SOURCE_AGENT)     /* its posts are the agent's */
        __atomic_add_fetch(&app->agent_live, 1, __ATOMIC_SEQ_CST);
    int e = kui__thread_start(&t->thread, task_main, t);
    if (e < 0) {
        task_free(app, t);
        return e;
    }
    return id;
}

int kui_task_cancel(kui_app *app, int id)
{
    if (app == NULL || id <= 0)
        return -ENOENT;
    for (int i = 0; i < KUI_MAX_TASKS; i++) {
        struct kui_task *t = &app->tasks[i];
        if (t->id == id) {
            if (__atomic_load_n(&t->done, __ATOMIC_ACQUIRE))
                return -ENOENT;         /* returned: its message is on the way */
            __atomic_store_n(&t->cancel, true, __ATOMIC_RELEASE);
            return 0;
        }
    }
    return -ENOENT;
}

bool kui_task_cancelled(const kui_task *task)
{
    return task != NULL && __atomic_load_n(&task->cancel, __ATOMIC_ACQUIRE);
}

uint32_t kui_tasks_running(const kui_app *app)
{
    uint32_t n = 0;
    for (int i = 0; app != NULL && i < KUI_MAX_TASKS; i++)
        n += app->tasks[i].id != 0;
    return n;
}

/* Every task asked to stop, then waited for; their messages are dropped
 * (internal.h: kui_app_destroy, and kui_run before it closes the pipe a
 * worker's wake writes to). Their data is the program's: no worker may
 * run on once the app is gone. */
void kui__app_cancel_tasks(kui_app *app)
{
    for (int i = 0; i < KUI_MAX_TASKS; i++)
        if (app->tasks[i].id != 0)
            __atomic_store_n(&app->tasks[i].cancel, true, __ATOMIC_RELEASE);
}

int kui__app_task_stuck(const kui_app *app, uint32_t *msg)
{
    for (int i = 0; i < KUI_MAX_TASKS; i++)
        if (app->tasks[i].id != 0 && !__atomic_load_n(&app->tasks[i].done, __ATOMIC_ACQUIRE)) {
            if (msg != NULL)
                *msg = app->tasks[i].msg;
            return app->tasks[i].id;
        }
    return 0;
}

void kui__app_end_tasks(kui_app *app)
{
    kui__app_cancel_tasks(app);
    for (int i = 0; i < KUI_MAX_TASKS; i++)
        if (app->tasks[i].id != 0) {
            kui__thread_join(app->tasks[i].thread);
            task_free(app, &app->tasks[i]);
        }
}

/* The tasks whose work returned: each joined, its slot freed, then its
 * message to update (in the order of their slots). */
static void deliver_tasks(struct kui_app *app)
{
    for (int i = 0; i < KUI_MAX_TASKS && !app->done; i++) {
        struct kui_task *t = &app->tasks[i];
        if (t->id == 0 || !__atomic_load_n(&t->done, __ATOMIC_ACQUIRE))
            continue;
        kui__thread_join(t->thread);
        struct kui_msg m = { .size = sizeof m, .msg = t->msg, .value = t->result,
                             .what = KUI_WHAT_TASK, .last = t->id,
                             .source = t->source, .agent = t->agent };
        task_free(app, t);              /* free before update: it may start another */
        run_update(app, &m);
    }
}

uint32_t kui_app_tick(kui_app *app, uint64_t now_ms)
{
    reap_windows(app);
    deliver_tasks(app);
    if (now_ms > app->now)
        app->now = now_ms;
    /* posts, in order, at most KUI_POSTS_PER_TICK (K524): a thread that
     * keeps posting must not hold the app here while timers and input
     * wait; the rest go on the next tick, which comes at once (wait 0) */
    bool posts_left = false;
    for (uint32_t taken = 0;; taken++) {
        lock(app);
        if (taken == KUI_POSTS_PER_TICK) {
            posts_left = app->post_count > 0 && !app->done;
            unlock(app);
            break;
        }
        if (app->post_count == 0 || app->done) {
            unlock(app);
            break;
        }
        uint32_t msg = app->posts[app->post_head].msg;
        int64_t value = app->posts[app->post_head].value;
        uint32_t source = app->posts[app->post_head].source;
        uint32_t agent = app->posts[app->post_head].agent;
        app->post_head = (app->post_head + 1) % KUI_POSTS;
        app->post_count--;
        unlock(app);
        struct kui_msg m = { .size = sizeof m, .msg = msg, .value = value,
                             .source = source, .agent = agent };
        run_update(app, &m);
    }
    /* timers that are due, the earliest first (one each per tick, so a
     * repeating timer that fell behind doesn't flood the app) */
    for (;;) {
        struct timer *due = NULL;
        for (int i = 0; i < KUI_MAX_TIMERS; i++) {
            struct timer *t = &app->timers[i];
            if (t->id != 0 && t->due <= app->now && (due == NULL || t->due < due->due))
                due = t;
        }
        if (due == NULL || app->done)
            break;
        struct kui_msg m = { .size = sizeof m, .msg = due->msg, .value = due->id,
                             .source = due->source, .agent = due->agent };
        if (due->period != 0)
            due->due = app->now + due->period;
        else
            due->id = 0;
        run_update(app, &m);
    }
    uint32_t wait = kui_tick(app->ui, app->now);
    /* a tooltip appeared or went (describe the frame again: the toolkit
     * adds it), or a menu opened under the resting pointer (TK3c) */
    uint32_t did = kui_tick_did(app->ui);
    if (did & KUI_REBUILD)
        app->dirty = true;
    for (int i = 0; i < KUI_WINDOWS_MAX; i++) {
        struct window *w = &app->windows[i];
        if (w->id == 0)
            continue;
        uint32_t left = kui_tick(w->ui, app->now);
        if (left < wait)
            wait = left;
        if (kui_tick_did(w->ui) & KUI_REBUILD)
            w->dirty = true;
    }
    /* the tick's own messages, and any kui_act queued between events (an
     * agent's or a test's: they mustn't wait for the person's next key) */
    take_messages(app);
    for (int i = 0; i < KUI_MAX_TIMERS; i++) {
        const struct timer *t = &app->timers[i];
        if (t->id == 0)
            continue;
        uint64_t left = t->due > app->now ? t->due - app->now : 0;
        if (left < wait)
            wait = (uint32_t)left;
    }
    return posts_left ? 0 : wait;
}

/* ------------------------------------------------- asking the window -- */

/* Text for the desktop: UTF-8 with no control character (a title, a
 * tooltip, a menu label is one line). */
static bool clean_line(const char *text, size_t length)
{
    const char *p = text, *end = text + length;
    while (p < end) {
        const char *start = p;
        uint32_t ch = gfx_utf8_next(&p, end);
        if ((ch == 0xFFFD && (p - start != 3 || (uint8_t)*start != 0xEF)) || ch < 0x20 ||
            ch == 0x7F)
            return false;
    }
    return true;
}

/* Check and copy a NUL-ended line into out[max]: 0, -EINVAL or
 * -ENAMETOOLONG. NULL is "". */
static int take_line(char *out, size_t max, const char *text)
{
    size_t n = text != NULL ? strnlen(text, max) : 0;
    if (n >= max)
        return -ENAMETOOLONG;
    if (!clean_line(text != NULL ? text : "", n))
        return -EINVAL;
    memcpy(out, text != NULL ? text : "", n);
    out[n] = '\0';
    return 0;
}

int kui_set_title(kui_app *app, const char *title)
{
    if (app == NULL || title == NULL)
        return -EINVAL;
    char line[KUI_TITLE_MAX];
    int e = take_line(line, sizeof line, title);
    if (e < 0)
        return e;
    size_t n = strlen(line);
    char *copy = malloc(n + 1);
    if (copy == NULL)
        return -ENOMEM;
    memcpy(copy, line, n + 1);
    free(app->title);
    app->title = copy;
    app->def.title = copy;
    app->title_serial++;
    return 0;
}

const char *kui_app_title(const kui_app *app)
{
    return app != NULL && app->title != NULL ? app->title : "";
}

uint32_t kui__app_title_serial(const kui_app *app)
{
    return app->title_serial;
}

int kui_bring_to_front(kui_app *app)
{
    if (app == NULL)
        return -EINVAL;
    app->front = true;
    return 0;
}

bool kui__app_take_front(kui_app *app)
{
    bool front = app->front;
    app->front = false;
    return front;
}

int kui_frames(kui_app *app, uint32_t msg)
{
    if (app == NULL)
        return -EINVAL;
    app->frames_msg = msg;
    return 0;
}

uint32_t kui_app_frames(const kui_app *app)
{
    return app != NULL ? app->frames_msg : 0;
}

/* ------------------------------------------- 1.8: the on-screen keyboard -- */

int kui_keyboard_window(kui_app *app, uint32_t msg)
{
    if (app == NULL || msg == 0)
        return -EINVAL;
    app->keyboard_msg = msg;
    return 0;
}

uint32_t kui_app_keyboard_window(const kui_app *app)
{
    return app != NULL ? app->keyboard_msg : 0;
}

int kui_key_send(kui_app *app, uint32_t key, uint32_t action)
{
    if (app == NULL || key == 0 || key > UINT16_MAX || action > 2)
        return -EINVAL;
    if (app->keyboard_msg == 0)
        return -EPERM;                  /* not an on-screen keyboard's app */
    if (app->key_count == KUI_KEYS_QUEUED)
        return -EAGAIN;
    uint32_t at = (app->key_head + app->key_count) % KUI_KEYS_QUEUED;
    app->keys[at] = (struct kui_key_sent){ .key = key, .action = action };
    app->key_count++;
    return 0;
}

size_t kui_app_keys_take(kui_app *app, struct kui_key_sent *out, size_t max)
{
    size_t n = 0;
    while (app != NULL && out != NULL && n < max && app->key_count > 0) {
        out[n++] = app->keys[app->key_head];
        app->key_head = (app->key_head + 1) % KUI_KEYS_QUEUED;
        app->key_count--;
    }
    return n;
}

static struct window *window_of(const kui_app *app, uint32_t id);

int kui_begin_move(kui_app *app, uint32_t window)
{
    if (app == NULL || (window != 0 && window_of(app, window) == NULL))
        return -EINVAL;
    /* Only during the person's own left button on an element of that
     * window: what the desktop needs anyway, said here plainly. */
    const struct kui_msg *m = app->current;
    if (m == NULL || m->source != KUI_SOURCE_PERSON || m->button != 1 || m->window != window ||
        (m->what != KUI_WHAT_DOWN && m->what != KUI_WHAT_DRAG))
        return -EPERM;
    app->move_window = window;
    app->move_serial++;
    if (app->move_serial == 0)
        app->move_serial = 1;
    return 0;
}

uint32_t kui_app_move_asked(const kui_app *app, uint32_t *window)
{
    if (window != NULL)
        *window = app != NULL ? app->move_window : 0;
    return app != NULL ? app->move_serial : 0;
}

int kui_dock(kui_app *app, int32_t height_points)
{
    if (app == NULL || height_points < 0 || height_points > KUI_DOCK_MAX_POINTS)
        return -EINVAL;
    if (app->keyboard_msg == 0)
        return -EPERM;
    if (height_points != app->dock_points) {
        app->dock_points = height_points;
        app->dock_serial++;
    }
    return 0;
}

int32_t kui_app_dock(const kui_app *app, uint32_t *serial)
{
    if (serial != NULL)
        *serial = app != NULL ? app->dock_serial : 0;
    return app != NULL ? app->dock_points : 0;
}

int kui_resize(kui_app *app, int32_t width_points, int32_t height_points)
{
    if (app == NULL || width_points < 1 || height_points < 1 ||
        width_points > KUI_SIZE_MAX_POINTS || height_points > KUI_SIZE_MAX_POINTS)
        return -EINVAL;
    app->size_w = width_points;
    app->size_h = height_points;
    app->size_serial++;
    return 0;
}

uint32_t kui_app_resize_asked(const kui_app *app, int32_t *width_points, int32_t *height_points)
{
    if (width_points != NULL)
        *width_points = app != NULL ? app->size_w : 0;
    if (height_points != NULL)
        *height_points = app != NULL ? app->size_h : 0;
    return app != NULL ? app->size_serial : 0;
}

/* ------------------------------------------ 1.9: the Magnifier's lens -- */

int kui_magnifier(kui_app *app, uint32_t msg)
{
    if (app == NULL || msg == 0)
        return -EINVAL;
    app->magnifier_msg = msg;
    return 0;
}

uint32_t kui_app_magnifier(const kui_app *app)
{
    return app != NULL ? app->magnifier_msg : 0;
}

int kui_magnify(kui_app *app, bool on, int32_t width, int32_t height, uint32_t zoom_pct)
{
    if (app == NULL || width < KUI_MAG_WIDTH_MIN || width > KUI_MAG_WIDTH_MAX ||
        height < KUI_MAG_HEIGHT_MIN || height > KUI_MAG_HEIGHT_MAX ||
        zoom_pct < KUI_MAG_ZOOM_MIN || zoom_pct > KUI_MAG_ZOOM_MAX)
        return -EINVAL;
    if (app->magnifier_msg == 0)
        return -EPERM;
    if (app->mag_serial != 0 && !app->mag_answered && on == app->mag_on &&
        width == app->mag_w && height == app->mag_h && zoom_pct == app->mag_zoom)
        return 0;                       /* as asked already, no answer since */
    app->mag_answered = false;
    app->mag_on = on;
    app->mag_w = width;
    app->mag_h = height;
    app->mag_zoom = zoom_pct;
    app->mag_serial++;
    return 0;
}

void kui__app_magnify_now(kui_app *app, int32_t width, int32_t height, uint32_t zoom_pct)
{
    if (app == NULL || app->mag_serial == 0 || !app->mag_on || width < KUI_MAG_WIDTH_MIN ||
        width > KUI_MAG_WIDTH_MAX || height < KUI_MAG_HEIGHT_MIN ||
        height > KUI_MAG_HEIGHT_MAX || zoom_pct < KUI_MAG_ZOOM_MIN ||
        zoom_pct > KUI_MAG_ZOOM_MAX)
        return;
    app->mag_w = width;
    app->mag_h = height;
    app->mag_zoom = zoom_pct;
}

uint32_t kui_app_magnify_asked(const kui_app *app, bool *on, int32_t *width, int32_t *height,
                               uint32_t *zoom_pct)
{
    if (on != NULL)
        *on = app != NULL && app->mag_on;
    if (width != NULL)
        *width = app != NULL ? app->mag_w : 0;
    if (height != NULL)
        *height = app != NULL ? app->mag_h : 0;
    if (zoom_pct != NULL)
        *zoom_pct = app != NULL ? app->mag_zoom : 0;
    return app != NULL ? app->mag_serial : 0;
}

/* --------------------------------------------------- 1.9: Snip ------- */

int kui_snipper(kui_app *app, uint32_t msg)
{
    if (app == NULL || msg == 0)
        return -EINVAL;
    app->snip_msg = msg;
    return 0;
}

uint32_t kui_app_snipper(const kui_app *app)
{
    return app != NULL ? app->snip_msg : 0;
}

/* --------------------------------------- 1.14: media sessions ------- */

int kui_media_listener(kui_app *app, uint32_t msg)
{
    if (app == NULL || msg == 0)
        return -EINVAL;
    app->media_msg = msg;
    return 0;
}

uint32_t kui_app_media_listener(const kui_app *app)
{
    return app != NULL ? app->media_msg : 0;
}

/* ------------------------------------ 1.15: ended from outside ------- */

int kui_on_terminate(kui_app *app, uint32_t msg)
{
    if (app == NULL || msg == 0)
        return -EINVAL;
    app->terminate_msg = msg;
    return 0;
}

uint32_t kui_app_on_terminate(const kui_app *app)
{
    return app != NULL ? app->terminate_msg : 0;
}

/* The program is asked to end (audit 18 H1): the app's last update, then
 * done. Nothing can be asked of the person any more, so it is not the
 * close question (close_msg): the app keeps what it must and ends. */
bool kui_app_terminate(kui_app *app)
{
    if (app == NULL || app->done || app->in_update)
        return false;
    if (app->terminate_msg != 0) {
        struct kui_msg m = { .size = sizeof m, .msg = app->terminate_msg,
                             .source = KUI_SOURCE_PROGRAM, .what = KUI_WHAT_TERMINATE };
        run_update(app, &m);
    }
    kui_quit(app, 0);                   /* (a code update gave stays) */
    return true;
}

int kui_snip(kui_app *app, uint32_t mode, uint32_t delay_s)
{
    if (app == NULL || mode > KUI_SNIP_SCREEN || delay_s > KUI_SNIP_DELAY_MAX)
        return -EINVAL;
    if (app->snip_msg == 0)
        return -EPERM;
    app->snip_mode = mode;
    app->snip_delay = delay_s;
    app->snip_serial++;                 /* every ask is a new capture */
    return 0;
}

uint32_t kui_app_snip_asked(const kui_app *app, uint32_t *mode, uint32_t *delay_s)
{
    if (mode != NULL)
        *mode = app != NULL ? app->snip_mode : 0;
    if (delay_s != NULL)
        *delay_s = app != NULL ? app->snip_delay : 0;
    return app != NULL ? app->snip_serial : 0;
}

int kui_full_screen(kui_app *app, bool on)
{
    if (app == NULL)
        return -EINVAL;
    app->full_screen = on;
    return 0;
}

bool kui_app_full_screen(const kui_app *app)
{
    return app != NULL && app->full_screen;
}

int kui_watch(kui_app *app, int handle, uint32_t msg)
{
    if (app == NULL || handle < 0 || msg == 0)
        return -EINVAL;
    for (uint32_t i = 0; i < app->watch_count; i++)
        if (app->watches[i].handle == handle) {
            app->watches[i].msg = msg;
            return 0;
        }
    if (app->watch_count == KUI_WATCH_MAX)
        return -ENOSPC;
    app->watches[app->watch_count].handle = handle;
    app->watches[app->watch_count].msg = msg;
    app->watch_count++;
    return 0;
}

static int32_t watch_index(const kui_app *app, int handle)
{
    for (uint32_t i = 0; i < app->watch_count; i++)
        if (app->watches[i].handle == handle)
            return (int32_t)i;
    return -1;
}

static void drop_watch(kui_app *app, uint32_t i)
{
    memmove(&app->watches[i], &app->watches[i + 1],
            (app->watch_count - i - 1) * sizeof app->watches[0]);
    app->watch_count--;
}

int kui_unwatch(kui_app *app, int handle)
{
    if (app == NULL)
        return -EINVAL;
    int32_t i = watch_index(app, handle);
    if (i < 0)
        return -ENOENT;
    drop_watch(app, (uint32_t)i);
    return 0;
}

uint32_t kui_app_watching(const kui_app *app, int handle)
{
    if (app == NULL)
        return 0;
    int32_t i = watch_index(app, handle);
    return i < 0 ? 0 : app->watches[i].msg;
}

size_t kui__app_watches(const kui_app *app, int *handles, size_t max)
{
    size_t n = app->watch_count < max ? app->watch_count : max;
    for (size_t i = 0; i < n; i++)
        handles[i] = app->watches[i].handle;
    return n;
}

bool kui__app_ready(kui_app *app, int handle, uint32_t ready)
{
    int32_t i = watch_index(app, handle);
    if (i < 0 || app->done || app->in_update)
        return false;
    uint32_t msg = app->watches[i].msg;
    drop_watch(app, (uint32_t)i);       /* once: kui_watch again to wait again */
    struct kui_msg m = { .size = sizeof m, .msg = msg, .source = KUI_SOURCE_PROGRAM,
                         .what = KUI_WHAT_READY, .value = handle, .last = ready };
    run_update(app, &m);
    return true;
}

int kui_tray_set(kui_app *app, uint32_t id, const char *icon, const char *tooltip,
                 uint32_t msg)
{
    if (app == NULL || id >= KUI_TRAY_MAX || msg == 0)
        return -EINVAL;
    struct kui__tray t = app->tray[id];
    int e = take_line(t.icon, sizeof t.icon, icon);
    if (e == 0)
        e = take_line(t.tip, sizeof t.tip, tooltip);
    if (e < 0)
        return e;
    if (t.msg == 0)
        t.item_count = 0;               /* a new icon starts with no menu */
    t.msg = msg;
    t.serial++;
    app->tray[id] = t;
    return 0;
}

int kui_tray_menu(kui_app *app, uint32_t id, const struct kui_tray_item *items, size_t count)
{
    if (app == NULL || id >= KUI_TRAY_MAX || count > KUI_TRAY_ITEMS_MAX ||
        (count > 0 && items == NULL))
        return -EINVAL;
    if (app->tray[id].msg == 0)
        return -ENOENT;
    struct kui__tray t = app->tray[id];
    const uint32_t known = KUI_TRAY_ITEM_DISABLED | KUI_TRAY_ITEM_BOLD | KUI_TRAY_ITEM_SEPARATOR;
    for (size_t i = 0; i < count; i++) {
        if (items[i].size < sizeof items[i] || (items[i].flags & ~known) != 0 ||
            (items[i].label == NULL && !(items[i].flags & KUI_TRAY_ITEM_SEPARATOR)))
            return -EINVAL;
        int e = take_line(t.items[i].label, sizeof t.items[i].label, items[i].label);
        if (e < 0)
            return e;
        t.items[i].flags = items[i].flags;
    }
    t.item_count = (uint32_t)count;
    t.serial++;
    app->tray[id] = t;
    return 0;
}

int kui_tray_remove(kui_app *app, uint32_t id)
{
    if (app == NULL || id >= KUI_TRAY_MAX)
        return -EINVAL;
    if (app->tray[id].msg == 0)
        return -ENOENT;
    uint32_t serial = app->tray[id].serial + 1;
    memset(&app->tray[id], 0, sizeof app->tray[id]);
    app->tray[id].serial = serial;
    return 0;
}

uint32_t kui_app_tray(const kui_app *app, uint32_t id)
{
    return app != NULL && id < KUI_TRAY_MAX ? app->tray[id].msg : 0;
}

const struct kui__tray *kui__app_tray_of(const kui_app *app, uint32_t id)
{
    return id < KUI_TRAY_MAX ? &app->tray[id] : NULL;
}

bool kui__app_tray_event(kui_app *app, uint32_t id, uint32_t what, int64_t value)
{
    if (id >= KUI_TRAY_MAX || app->tray[id].msg == 0 || app->done || app->in_update ||
        (what != KUI_WHAT_TRAY && what != KUI_WHAT_TRAY_MENU))
        return false;
    if (what == KUI_WHAT_TRAY_MENU && (value < 0 || value >= app->tray[id].item_count))
        return false;                   /* not an item of the menu we set */
    struct kui_msg m = { .size = sizeof m, .msg = app->tray[id].msg, .source = KUI_SOURCE_PERSON,
                         .what = what, .value = id };
    if (what == KUI_WHAT_TRAY)
        m.x = (int32_t)value;
    else
        m.last = value;
    run_update(app, &m);
    return true;
}

static struct window *window_of(const kui_app *app, uint32_t id);

/* Kovalen Look (K570): the window's ui, 0 the main one. */
static kui_ui *look_ui(kui_app *app, uint32_t window)
{
    if (window == 0)
        return app->ui;
    struct window *w = window_of(app, window);
    return w != NULL ? w->ui : NULL;
}

static void look_dirty(kui_app *app, uint32_t window)
{
    if (window == 0) {
        app->dirty = true;
        return;
    }
    struct window *w = window_of(app, window);
    if (w != NULL)
        w->dirty = true;
}

void kui__app_menubar_host(kui_app *app, uint32_t window, uint32_t count, const int32_t *x,
                           int32_t y)
{
    kui_ui *ui = look_ui(app, window);
    if (ui == NULL)
        return;
    kui__menubar_host(ui, count, x, y);
    look_dirty(app, window);
}

bool kui__app_menu_open(kui_app *app, uint32_t window, int32_t index)
{
    kui_ui *ui = look_ui(app, window);
    if (ui == NULL || app->done || app->in_update || !kui__menubar_open(ui, index))
        return false;
    take_messages(app);                 /* the app opens (or closes) its menu now */
    look_dirty(app, window);
    return true;
}

bool kui__app_summon(kui_app *app)
{
    if (app->def.summon_msg == 0 || app->done || app->in_update)
        return false;
    struct kui_msg m = { .size = sizeof m, .msg = app->def.summon_msg,
                         .source = KUI_SOURCE_PERSON, .what = KUI_WHAT_SUMMON };
    run_update(app, &m);
    return true;
}

/* ------------------------------------------------------ several windows -- */

static struct window *window_of(const kui_app *app, uint32_t id)
{
    if (app == NULL || id == 0)
        return NULL;
    for (int i = 0; i < KUI_WINDOWS_MAX; i++)
        if (app->windows[i].id == id)
            return (struct window *)&app->windows[i];
    return NULL;
}

int kui_window_open(kui_app *app, const struct kui_window_def *def)
{
    if (app == NULL || def == NULL || def->size < sizeof *def || def->view == NULL ||
        def->width < 0 || def->height < 0)
        return -EINVAL;
    struct window *w = NULL;
    for (int i = 0; i < KUI_WINDOWS_MAX && w == NULL; i++)
        if (app->windows[i].ui == NULL)
            w = &app->windows[i];
    if (w == NULL)
        return -ENOSPC;                 /* (a closed one's slot frees next tick) */
    char line[KUI_TITLE_MAX], icon[KUI_TRAY_ICON_MAX];
    int e = take_line(line, sizeof line, def->title);
    if (e == 0)
        e = take_line(icon, sizeof icon, def->icon);
    if (e < 0)
        return e;
    size_t n = strlen(line);
    char *title = malloc(n + 1);
    if (title == NULL)
        return -ENOMEM;
    memcpy(title, line, n + 1);
    struct kui_config config = { .size = sizeof config, .max_elements = app->def.max_elements,
                                 .text_bytes = app->def.text_bytes };
    kui_ui *ui = NULL;
    e = kui_create(&config, &ui);
    if (e < 0) {
        free(title);
        return e;
    }
    if (app->on_screen)
        kui__on_screen(ui);             /* K539: as the main window */
    /* the main window's look and the person's choices, as they are now */
    kui_set_theme(ui, &app->ui->theme);
    kui_set_scale(ui, app->ui->scale);
    if (app->ui->choices.size != 0)
        (void)kui_set_choices(ui, &app->ui->choices);   /* checked when set */
    if (app->ui->clipboard.size != 0)
        kui_set_clipboard(ui, &app->ui->clipboard);
    /* a number never given before while the app runs (2^32 of them) */
    uint32_t id = app->next_window;
    while (id == 0 || window_of(app, id) != NULL)
        id++;
    app->next_window = id + 1;
    *w = (struct window){ .id = id, .ui = ui, .view = def->view, .close_msg = def->close_msg,
                          .title = title, .width = def->width > 0 ? def->width : 480,
                          .height = def->height > 0 ? def->height : 360,
                          .resizable = def->resizable, .dirty = true, .title_serial = 1 };
    memcpy(w->icon, icon, sizeof w->icon);
    return (int)id;
}

int kui_window_close(kui_app *app, uint32_t window)
{
    struct window *w = window_of(app, window);
    if (w == NULL)
        return -ENOENT;
    w->id = 0;                          /* closed now; its memory goes on the next tick */
    reap_windows(app);
    return 0;
}

bool kui_window_is_open(const kui_app *app, uint32_t window)
{
    return window_of(app, window) != NULL;
}

kui_ui *kui_window_ui(kui_app *app, uint32_t window)
{
    if (app == NULL)
        return NULL;
    if (window == 0)
        return app->ui;
    struct window *w = window_of(app, window);
    return w != NULL ? w->ui : NULL;
}

int kui_window_set_title(kui_app *app, uint32_t window, const char *title)
{
    if (window == 0)
        return kui_set_title(app, title);
    struct window *w = window_of(app, window);
    if (w == NULL)
        return -ENOENT;
    if (title == NULL)
        return -EINVAL;
    char line[KUI_TITLE_MAX];
    int e = take_line(line, sizeof line, title);
    if (e < 0)
        return e;
    size_t n = strlen(line);
    char *copy = malloc(n + 1);
    if (copy == NULL)
        return -ENOMEM;
    memcpy(copy, line, n + 1);
    free(w->title);
    w->title = copy;
    w->title_serial++;
    return 0;
}

int kui_window_to_front(kui_app *app, uint32_t window)
{
    if (window == 0)
        return kui_bring_to_front(app);
    struct window *w = window_of(app, window);
    if (w == NULL)
        return -ENOENT;
    w->front = true;
    return 0;
}

int kui_app_show(kui_app *app, bool shown)
{
    if (app == NULL)
        return -EINVAL;
    if (app->hidden == shown)
        app->dirty = true;              /* shown again: a fresh frame */
    app->hidden = !shown;
    return 0;
}

bool kui_app_shown(const kui_app *app)
{
    return app != NULL && !app->hidden;
}

int kui_window_frame(kui_app *app, uint32_t window, int32_t width, int32_t height)
{
    struct window *w = window_of(app, window);
    if (w == NULL)
        return -ENOENT;
    if (!w->dirty && width == w->frame_w && height == w->frame_h)
        return 0;
    w->dirty = false;
    w->frame_w = width;
    w->frame_h = height;
    kui_begin(w->ui, width, height);
    w->view(w->ui, app->def.state, app->def.user);
    int r = kui_end(w->ui);
    if (r == 0 && w->ui->sized && !app->in_update) {     /* as kui_app_frame */
        take_messages(app);
        w = window_of(app, window);
        if (w != NULL && w->dirty && !app->done) {
            w->dirty = false;
            kui_begin(w->ui, width, height);
            w->view(w->ui, app->def.state, app->def.user);
            r = kui_end(w->ui);
        }
    }
    return r;
}

uint32_t kui_window_event(kui_app *app, uint32_t window, const struct kui_event *e)
{
    struct window *w = window_of(app, window);
    if (w == NULL)
        return 0;
    if (e != NULL && e->size >= sizeof *e && e->time_ms > app->now)
        app->now = e->time_ms;
    uint32_t r = kui_event(w->ui, e);
    if (r & KUI_REBUILD)
        w->dirty = true;
    r = undo_keys(app, e, r);
    take_messages(app);
    return unused_key(app, e, r, window);
}

void kui_window_closed_by_person(kui_app *app, uint32_t window)
{
    struct window *w = window_of(app, window);
    if (w == NULL || app->done || app->in_update)
        return;
    if (w->close_msg == 0) {
        kui_window_close(app, window);
        return;
    }
    struct kui_msg m = { .size = sizeof m, .msg = w->close_msg, .source = KUI_SOURCE_PERSON,
                         .what = KUI_WHAT_CLOSE, .window = window };
    run_update(app, &m);
}

bool kui__app_window_info(const kui_app *app, uint32_t slot, struct kui__window_info *out)
{
    if (slot >= KUI_WINDOWS_MAX || app->windows[slot].id == 0)
        return false;
    const struct window *w = &app->windows[slot];
    *out = (struct kui__window_info){ .id = w->id, .title = w->title, .icon = w->icon,
                                      .width = w->width, .height = w->height,
                                      .resizable = w->resizable,
                                      .title_serial = w->title_serial };
    return true;
}

bool kui__app_window_take_front(kui_app *app, uint32_t window)
{
    struct window *w = window_of(app, window);
    if (w == NULL || !w->front)
        return false;
    w->front = false;
    return true;
}

bool kui__app_minimized(kui_app *app)
{
    if (app->def.minimize_msg == 0 || app->done || app->in_update)
        return false;
    struct kui_msg m = { .size = sizeof m, .msg = app->def.minimize_msg,
                         .source = KUI_SOURCE_PERSON, .what = KUI_WHAT_MINIMIZE };
    run_update(app, &m);
    return true;
}

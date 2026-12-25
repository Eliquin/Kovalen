/*
 * dnd.c - drag and drop between windows: the desktop's half of the
 * protocol in wm/protocol.h ("DRAG AND DROP").
 *
 * A drag carries a list of file paths from a SOURCE (a program's window,
 * or the desktop's own icons, icons.c) to a TARGET: the window under the
 * pointer, or the desktop's background (icons.c again: ~/Desktop, or a
 * folder icon on it). The desktop never touches the files: the target
 * copies or moves them itself, with its own rights.
 *
 * THE STATES
 *   idle          nothing is dragged
 *   collecting    a program sent WM_DRAG_START; its WM_DRAG_DATA pieces
 *                 are arriving. The pointer still goes to its window.
 *                 (A WM_DRAG_START_SHARED brings the whole list at once,
 *                 in shared memory: straight to dragging.)
 *   dragging      the list is complete and checked: every pointer event
 *                 and key comes here until the drag ends
 *
 * WHAT IS CHECKED, AND WHY
 *   - The START must name a window of the sender, and that window must be
 *     the one the left button went down in, with the button still held
 *     (windows_content_press): a program can't start a drag nobody made,
 *     nor steal the press of another program's window.
 *   - Pieces are taken only from the client and window that started, in
 *     order, never past the announced size; anything else is ignored or
 *     ends the collection with an error.
 *   - A list in shared memory (K263) is read only after the kernel said
 *     the memory holds at least the announced size (MEMORY_SHM_SIZE),
 *     and copied out before it is checked: the source keeps its handle
 *     and could change it under us.
 *   - The complete list is checked by wm_drag_paths_check (wm/drag.c):
 *     limits, absolute canonical paths, no control characters, exactly
 *     the announced count and size.
 *   - A window sees the paths only if its program runs as the source's
 *     user (wm_drag_may_see): one user's file names are never shown to
 *     another user's program, and a person's drag never reaches a window
 *     run as root (K539 final review: no confused deputy). Each target
 *     gets its own READ-only copy.
 *   - Answers count only from the program of the window the drag is over,
 *     for the current drag; a cancel only from the source.
 */
#include "desktop.h"
#include "fileops/fileops.h"

_Static_assert(WM_DRAG_COPY == DROP_COPY && WM_DRAG_MOVE == DROP_MOVE,
               "the protocol's actions are fileops' drop actions");

enum dnd_state { DND_IDLE, DND_COLLECTING, DND_DRAGGING };
enum target_kind { TARGET_NONE, TARGET_WINDOW, TARGET_BACKGROUND };

static struct {
    enum dnd_state   state;
    uint32_t         id;                /* the current drag                 */
    /* The source: a program's window, or the desktop itself (icons). */
    struct client   *client;            /* NULL: the desktop's own drag     */
    int64_t          client_pid;
    uint32_t         window;            /* the source window's id           */
    uint32_t         uid;               /* who the source runs as           */
    uint32_t         request;           /* WM_DRAG_START's, for the answer   */
    uint32_t         actions;           /* what the source allows           */
    uint32_t         count, bytes;      /* announced                        */
    uint32_t         received;          /* bytes of pieces so far           */
    char            *data;              /* the paths, `bytes` of them       */
    const char     **paths;             /* into data, once checked          */
    /* The target. */
    enum target_kind target;
    uint32_t         target_window;     /* TARGET_WINDOW: its id            */
    uint32_t         action;            /* its last answer (0: refused / none) */
    int32_t          x, y;              /* the pointer, last seen           */
    uint32_t         modifiers;
    /* What is drawn under the pointer. */
    struct gfx_rect  shown;             /* where the drag image was drawn   */
    const struct app_icon *icon;            /* of the first path's kind         */
} dnd;

static uint32_t next_drag_id = 1;

/* ------------------------------------------------------------ helpers -- */

static void forget(void)
{
    free(dnd.data);
    free(dnd.paths);
    if (!gfx_rect_empty(dnd.shown))
        damage(dnd.shown);
    memset(&dnd, 0, sizeof dnd);
}

static void send_started(struct client *c, uint32_t window, uint32_t request, int error,
                         uint32_t drag)
{
    struct wm_ev_drag_started m;
    memset(&m, 0, sizeof m);
    m.header.type = WM_EV_DRAG_STARTED;
    m.header.window = window;
    m.request = request;
    m.error = error;
    m.drag = drag;
    client_send(c, &m, sizeof m, -1);
}

/* The client of the source, if it is still connected. */
static struct client *source_client(void)
{
    if (dnd.client == NULL || !dnd.client->used || dnd.client->pid != dnd.client_pid)
        return NULL;
    return dnd.client;
}

/* May the program of window w see the paths of this drag? (protocol.h,
 * WHO SEES THE PATHS.) The desktop's background is the desktop's user. */
static bool may_see(uint32_t target_uid)
{
    return wm_drag_may_see(dnd.uid, target_uid);    /* the same account only */
}

/* The icon the drag shows: the first path's kind, as Files shows it. */
static const struct app_icon *icon_for_path(const char *path)
{
    struct file_info info;
    uint32_t type = file_stat(path, &info) == 0 ? info.type : FILE_TYPE_FILE;
    char folder[FILE_PATH_MAX];
    path_parent(path, folder);
    return icon_get(kind_icon_name(kind_for(folder, path_name(path), type)));
}

/* ----------------------------------------------------------- drawing -- */

#define IMAGE_DX    10                  /* the image, right of the pointer */
#define IMAGE_DY    14
#define IMAGE_W     120
#define IMAGE_H     40

static struct gfx_rect image_rect(void)
{
    return gfx_rect_make(dnd.x + IMAGE_DX, dnd.y + IMAGE_DY, IMAGE_W, IMAGE_H);
}

static void redraw_image(void)
{
    if (!gfx_rect_empty(dnd.shown))
        damage(dnd.shown);
    dnd.shown = image_rect();
    damage(dnd.shown);
}

/*
 * Under the pointer: the first item's icon, how many there are, and what
 * a drop here would do - "Copy" with a plus, "Move" with an arrow, or a
 * struck-out circle where nothing may be dropped.
 */
void dnd_draw(struct gfx_surface *s)
{
    if (dnd.state != DND_DRAGGING)
        return;
    struct gfx_rect r = image_rect();
    if (!gfx_rect_overlaps(r, s->clip))
        return;
    const struct gfx_surface *picture = &dnd.icon->medium;
    gfx_blend(s, r.x, r.y, picture, gfx_surface_rect(picture), 0xC0);
    if (dnd.count > 1) {
        char number[12];
        snprintf(number, sizeof number, "%u", dnd.count);
        int32_t w = gfx_text_width(desktop.font_small, number) + 8;
        struct gfx_rect badge = gfx_rect_make(r.x + 22, r.y - 4, w < 16 ? 16 : w, 16);
        gfx_fill_round_rect(s, badge, 8, ACCENT);
        gfx_draw_text_in(s, desktop.font_small, badge, number, GFX_ALIGN_CENTER, TEXT_LIGHT);
    }
    const char *label = dnd.action == WM_DRAG_COPY ? "+ Copy"
                      : dnd.action == WM_DRAG_MOVE ? "Move" : NULL;
    struct gfx_rect pill = gfx_rect_make(r.x + 36, r.y + 12, 0, 20);
    if (label != NULL) {
        pill.w = gfx_text_width(desktop.font_small, label) + 14;
        gfx_fill_round_rect(s, pill, 10, gfx_rgba(0x20, 0x20, 0x20, 0xD8));
        gfx_draw_text_in(s, desktop.font_small, pill, label, GFX_ALIGN_CENTER, TEXT_LIGHT);
    } else {
        /* "No": a red ring with a bar through it. */
        float cx = (float)r.x + 46, cy = (float)r.y + 22;
        gfx_fill_circle(s, cx, cy, 8, gfx_rgb(0xD8, 0x3B, 0x3B));
        gfx_fill_circle(s, cx, cy, 5.5f, gfx_rgb(0xFF, 0xFF, 0xFF));
        gfx_draw_line_smooth(s, cx - 4, cy + 4, cx + 4, cy - 4, 2.2f, gfx_rgb(0xD8, 0x3B, 0x3B));
    }
}

/* ------------------------------------------------------ the targets -- */

/* What is under (x, y) for a drop. */
static enum target_kind target_at(int32_t x, int32_t y, struct window **out)
{
    *out = NULL;
    if (gfx_rect_contains(bar_rect(), x, y))
        return TARGET_NONE;
    if (popup.kind != POPUP_NONE && gfx_rect_contains(popup.rect, x, y))
        return TARGET_NONE;
    struct window *w = window_at(x, y);
    if (w != NULL) {
        if (w->client == NULL || window_part_at(w, x, y) != PART_CONTENT ||
            !may_see(w->client->uid))
            return TARGET_NONE;         /* a frame, a dialog, another user */
        *out = w;
        return TARGET_WINDOW;
    }
    return may_see(desktop.uid) ? TARGET_BACKGROUND : TARGET_NONE;
}

/* Send ENTER / OVER / LEAVE / DROP to the target window. ENTER carries a
 * READ-only copy of the paths made for this window alone. */
static void send_to_target(struct window *w, uint32_t type)
{
    if (w == NULL || w->client == NULL)
        return;
    struct gfx_rect c = window_content(w);
    struct wm_ev_drag m;
    memset(&m, 0, sizeof m);
    m.header.type = type;
    m.header.window = w->id;
    m.drag = dnd.id;
    m.x = dnd.x - c.x;
    m.y = dnd.y - c.y;
    m.modifiers = dnd.modifiers;
    m.actions = dnd.actions;
    m.action = type == WM_EV_DROP ? dnd.action : 0;
    int handle = -1;
    if (type == WM_EV_DRAG_ENTER) {
        handle = shm_create(dnd.bytes);
        if (handle < 0)
            return;                     /* no memory: it never hears of it */
        int err;
        void *copy = shm_map(handle, MAP_READ | MAP_WRITE, &err);
        if (copy == NULL) {
            handle_close(handle);
            return;
        }
        memcpy(copy, dnd.data, dnd.bytes);
        memory_unmap(copy);
        m.count = dnd.count;
        m.bytes = dnd.bytes;
    }
    client_send_rights(w->client, &m, sizeof m, handle, RIGHT_READ);
}

/* Leave whatever the drag is over (it gets LEAVE unless `quiet`). */
static void leave_target(bool quiet)
{
    if (dnd.target == TARGET_WINDOW && !quiet)
        send_to_target(window_find(dnd.target_window), WM_EV_DRAG_LEAVE);
    else if (dnd.target == TARGET_BACKGROUND)
        icons_drag_leave();
    dnd.target = TARGET_NONE;
    dnd.target_window = 0;
    dnd.action = 0;
}

/* The pointer is at (x, y), the keys are `modifiers`: find the target,
 * tell it (ENTER, or OVER), and ask the background ourselves. */
static void track(int32_t x, int32_t y, uint32_t modifiers, bool force)
{
    bool moved = x != dnd.x || y != dnd.y || modifiers != dnd.modifiers;
    dnd.x = x;
    dnd.y = y;
    dnd.modifiers = modifiers;
    struct window *w;
    enum target_kind kind = target_at(x, y, &w);
    uint32_t id = w != NULL ? w->id : 0;
    if (kind != dnd.target || id != dnd.target_window) {
        leave_target(false);
        dnd.target = kind;
        dnd.target_window = id;
        dnd.action = 0;                 /* until the new target answers */
        if (kind == TARGET_WINDOW)
            send_to_target(w, WM_EV_DRAG_ENTER);
    } else if ((moved || force) && kind == TARGET_WINDOW) {
        send_to_target(w, WM_EV_DRAG_OVER);
    }
    if (kind == TARGET_BACKGROUND)
        dnd.action = icons_drag_over(dnd.paths, dnd.count, x, y, modifiers, dnd.actions);
    redraw_image();
}

/* ------------------------------------------------------- the ending -- */

static void tell_source(uint32_t result, uint32_t action)
{
    if (dnd.client == NULL) {
        icons_drag_done(result == WM_DRAG_DROPPED, action);
        return;
    }
    struct client *c = source_client();
    if (c == NULL)
        return;
    struct wm_ev_drag_done m;
    memset(&m, 0, sizeof m);
    m.header.type = WM_EV_DRAG_DONE;
    m.header.window = dnd.window;
    m.drag = dnd.id;
    m.result = result;
    m.action = action;
    client_send(c, &m, sizeof m, -1);
}

/* Call the drag off: the target hears LEAVE, the source DONE (cancelled). */
static void cancel(void)
{
    if (dnd.state == DND_COLLECTING) {
        struct client *c = source_client();
        if (c != NULL)
            send_started(c, dnd.window, dnd.request, -ECANCELED, 0);
    } else if (dnd.state == DND_DRAGGING) {
        leave_target(false);
        tell_source(WM_DRAG_CANCELLED, 0);
    }
    forget();
    cursor_refresh();
}

/* The button went up: drop where the last answer said yes, else cancel. */
static void drop(void)
{
    if (dnd.action == 0 || dnd.target == TARGET_NONE) {
        cancel();
        return;
    }
    uint32_t action = dnd.action;
    if (dnd.target == TARGET_WINDOW) {
        send_to_target(window_find(dnd.target_window), WM_EV_DROP);
    } else {
        /* The background takes it: icons.c starts the copy or move (on a
         * thread of its own) after the drag's state is gone. */
        icons_drop(dnd.paths, dnd.count, dnd.x, dnd.y, action);
        icons_drag_leave();
    }
    dnd.target = TARGET_NONE;
    tell_source(WM_DRAG_DROPPED, action);
    forget();
    cursor_refresh();
}

/* ------------------------------------------------------ starting one -- */

/* The list is complete (dnd.data, dnd.bytes, dnd.count): check it and
 * start dragging. 0 or the error. */
static int begin(void)
{
    dnd.paths = malloc(dnd.count * sizeof *dnd.paths);
    if (dnd.paths == NULL)
        return -ENOMEM;
    int err = wm_drag_paths_check(dnd.data, dnd.bytes, dnd.count, dnd.paths);
    if (err < 0)
        return err;
    dnd.id = next_drag_id++;
    if (next_drag_id == 0)
        next_drag_id = 1;
    dnd.state = DND_DRAGGING;
    dnd.icon = icon_for_path(dnd.paths[0]);
    /* The source window's press is the drag's now: its pointer input
     * stops until the drag is over. */
    windows_content_press_end();
    dnd.x = desktop.pointer_x;
    dnd.y = desktop.pointer_y;
    dnd.modifiers = desktop.modifiers;
    track(desktop.pointer_x, desktop.pointer_y, desktop.modifiers, true);
    return 0;
}

/* What is wrong with a START from c, with at most `paths_max` paths of
 * `bytes_max` bytes: 0, or the error. *window: the source window. */
static int start_error(struct client *c, const struct wm_drag_start *m, uint32_t paths_max,
                       uint32_t bytes_max, struct window **window)
{
    struct window *w = *window = window_find(m->header.window);
    if (w == NULL || w->client != c)
        return -ENOENT;                 /* not one of its windows */
    if (dnd.state != DND_IDLE)
        return -EBUSY;
    if (!(desktop.buttons & BUTTON_LEFT) || windows_content_press() != w)
        return -EPERM;                  /* no press of the person's in it */
    if (m->count == 0 || m->bytes == 0 || (m->actions & ~(WM_DRAG_COPY | WM_DRAG_MOVE)) ||
        (m->actions & (WM_DRAG_COPY | WM_DRAG_MOVE)) == 0)
        return -EINVAL;
    if (m->count > paths_max || m->bytes > bytes_max)
        return -E2BIG;
    return 0;
}

/* The drag's source is c's window w, as m announced it. */
static void take_source(struct client *c, struct window *w, const struct wm_drag_start *m)
{
    dnd.state = DND_COLLECTING;
    dnd.client = c;
    dnd.client_pid = c->pid;
    dnd.window = w->id;
    dnd.uid = c->uid;
    dnd.request = m->request;
    dnd.actions = m->actions;
    dnd.count = m->count;
    dnd.bytes = m->bytes;
    dnd.received = 0;
}

void dnd_start(struct client *c, const struct wm_drag_start *m)
{
    struct window *w;
    int error = start_error(c, m, WM_DRAG_PATHS_MAX, WM_DRAG_BYTES_MAX, &w);
    char *data = NULL;
    if (error == 0 && (data = malloc(m->bytes)) == NULL)
        error = -ENOMEM;
    if (error < 0) {
        send_started(c, m->header.window, m->request, error, 0);
        return;
    }
    take_source(c, w, m);
    dnd.data = data;
}

/*
 * The first `bytes` of the source's shared memory `handle` into `out`.
 * The kernel says how big the memory really is BEFORE it is mapped: a
 * sender announcing more than it gave would otherwise have the desktop
 * read past the end of the mapping, and crash. Copied out at once - the
 * source can still write to it, so only the copy is checked and used.
 * 0, -EINVAL (nothing attached, not shared memory, too short) or -ENOMEM.
 */
static int copy_shared_list(int handle, uint32_t bytes, char *out)
{
    if (handle < 0)
        return -EINVAL;
    long size = shm_size(handle);
    if (size < 0 || (unsigned long)size < bytes)
        return -EINVAL;
    int err;
    const void *shared = shm_map(handle, MAP_READ, &err);
    if (shared == NULL)
        return err == -ENOMEM ? -ENOMEM : -EINVAL;
    memcpy(out, shared, bytes);
    memory_unmap((void *)shared);
    return 0;
}

void dnd_start_shared(struct client *c, const struct wm_drag_start *m, int handle)
{
    struct window *w;
    int error = start_error(c, m, WM_DRAG_SHARED_PATHS_MAX, WM_DRAG_SHARED_BYTES_MAX, &w);
    char *data = NULL;
    if (error == 0 && (data = malloc(m->bytes)) == NULL)
        error = -ENOMEM;
    if (error == 0)
        error = copy_shared_list(handle, m->bytes, data);
    if (handle >= 0)
        handle_close(handle);
    if (error < 0) {
        free(data);
        send_started(c, m->header.window, m->request, error, 0);
        return;
    }
    take_source(c, w, m);
    dnd.data = data;
    dnd.received = m->bytes;
    error = begin();                    /* checks every path of the copy */
    if (error < 0) {
        send_started(c, dnd.window, dnd.request, error, 0);
        forget();
        return;
    }
    send_started(c, dnd.window, dnd.request, 0, dnd.id);
}

void dnd_data(struct client *c, const struct wm_drag_data *m, size_t size)
{
    /* Only the source's pieces, of its window and request: a piece from
     * anyone else is ignored (it can't spoil someone else's drag). */
    if (dnd.state != DND_COLLECTING || c != dnd.client || m->header.window != dnd.window ||
        m->request != dnd.request)
        return;
    size_t fixed = sizeof *m - sizeof m->data;
    int error = 0;
    if (size < fixed || m->length == 0 || m->length > WM_DRAG_PIECE_MAX ||
        size < fixed + m->length || m->offset != dnd.received ||
        m->length > dnd.bytes - dnd.received)
        error = -EINVAL;                /* out of order, or too much */
    if (error == 0) {
        memcpy(dnd.data + dnd.received, m->data, m->length);
        dnd.received += m->length;
        if (dnd.received < dnd.bytes)
            return;                     /* more to come */
        if (!(desktop.buttons & BUTTON_LEFT))
            error = -ECANCELED;         /* let go before it was all here */
        else
            error = begin();
    }
    if (error < 0) {
        send_started(c, dnd.window, dnd.request, error, 0);
        forget();
        return;
    }
    send_started(c, dnd.window, dnd.request, 0, dnd.id);
}

bool dnd_start_internal(const char *const *paths, size_t count, uint32_t actions)
{
    if (dnd.state != DND_IDLE || count == 0 || count > WM_DRAG_SHARED_PATHS_MAX)
        return false;
    size_t bytes = 0;
    for (size_t i = 0; i < count; i++)
        bytes += strlen(paths[i]) + 1;
    if (bytes > WM_DRAG_SHARED_BYTES_MAX || (dnd.data = malloc(bytes)) == NULL)
        return false;
    size_t at = 0;
    for (size_t i = 0; i < count; i++) {
        size_t n = strlen(paths[i]) + 1;
        memcpy(dnd.data + at, paths[i], n);
        at += n;
    }
    dnd.client = NULL;
    dnd.uid = desktop.uid;
    dnd.actions = actions;
    dnd.count = (uint32_t)count;
    dnd.bytes = (uint32_t)bytes;
    dnd.received = (uint32_t)bytes;
    if (begin() < 0) {
        forget();
        return false;
    }
    return true;
}

/* --------------------------------------------- answers and cancels -- */

void dnd_answer(struct client *c, const struct wm_drag_answer *m)
{
    if (dnd.state != DND_DRAGGING || dnd.target != TARGET_WINDOW || m->drag != dnd.id ||
        m->header.window != dnd.target_window)
        return;
    struct window *w = window_find(dnd.target_window);
    if (w == NULL || w->client != c)
        return;                         /* only the program it is over */
    uint32_t action = m->action == WM_DRAG_COPY || m->action == WM_DRAG_MOVE ? m->action : 0;
    if ((action & dnd.actions) == 0)
        action = 0;                     /* not what the source allows */
    if (action != dnd.action) {
        dnd.action = action;
        redraw_image();
    }
}

void dnd_cancel_request(struct client *c, const struct wm_drag_cancel *m)
{
    if (dnd.state == DND_IDLE || c != dnd.client || m->header.window != dnd.window)
        return;                         /* only the source may */
    if (dnd.state == DND_DRAGGING && m->drag != dnd.id)
        return;
    cancel();
}

/* ------------------------------------------------------------ input -- */

bool dnd_active(void)
{
    return dnd.state == DND_DRAGGING;
}

bool dnd_collecting(void)
{
    return dnd.state == DND_COLLECTING;
}

void dnd_pointer(const struct input_event *e)
{
    if (dnd.state == DND_COLLECTING) {
        /* The source is still sending the list; the press is still its
         * window's. Letting go first ends it (dnd_data says -ECANCELED). */
        return;
    }
    if (dnd.state != DND_DRAGGING)
        return;
    track(e->x, e->y, desktop.modifiers, false);
    if ((e->changed & BUTTON_LEFT) && !(e->buttons & BUTTON_LEFT))
        drop();
    else if ((e->changed & BUTTON_RIGHT) && (e->buttons & BUTTON_RIGHT))
        cancel();                       /* the other button: never mind */
}

bool dnd_key(const struct input_event *e)
{
    if (dnd.state != DND_DRAGGING)
        return false;
    if (e->key == KEY_ESCAPE && e->action == KEY_ACTION_PRESS) {
        cancel();
        return true;
    }
    /* Ctrl and Shift change what a drop would do: ask again. */
    if (e->modifiers != dnd.modifiers)
        track(dnd.x, dnd.y, e->modifiers, true);
    return true;                        /* keys don't reach windows meanwhile */
}

/* ------------------------------------------------- things going away -- */

void dnd_window_gone(struct window *w)
{
    if (dnd.state == DND_IDLE || w->client == NULL)
        return;
    if (w->id == dnd.window && w->client == dnd.client) {
        cancel();                       /* the source window closed */
        return;
    }
    if (dnd.target == TARGET_WINDOW && w->id == dnd.target_window) {
        dnd.target = TARGET_NONE;       /* nobody to tell */
        dnd.target_window = 0;
        dnd.action = 0;
        redraw_image();
    }
}

void dnd_client_gone(struct client *c)
{
    if (dnd.state != DND_IDLE && c == dnd.client) {
        dnd.client = NULL;              /* nobody to tell either */
        leave_target(false);
        forget();
        cursor_refresh();
    }
}

void dnd_check_press(void)
{
    /* The button went up while the list was still coming: the drag is
     * off as soon as we know (the last piece would say so too). */
    if (dnd.state == DND_COLLECTING && !(desktop.buttons & BUTTON_LEFT))
        cancel();
}

/*
 * wm_flat.c - the window client as a flat interface for other languages
 * (wm_flat.h has the why; docs/RUST.md section 8 the Rust side).
 *
 * A thin layer over wm.h: a table of the windows opened through it (their
 * numbers and wm.h's pointers), the event translated field by field into
 * struct kvw_event, and pixels copied into the window at present time.
 * It holds no state of wm.h's own beyond a copy of the last event's
 * paths (until the next kvw_wait); it compiles into libkovalen.a and the musl bridge
 * alike (C library calls: memcpy, memset, strlen, malloc and free only -
 * the clipboard's memory - and Kovalen's own calls).
 */
#include "kovalen.h"
#include "clipboard.h"
#include "system_prefs.h"
#include "wm/wm.h"
#include "wm/wm_flat.h"
#include "wm/cursor.h"
#include "golden.h"

/* The flat numbers are wm.h's and the kernel's, so a binding may use
 * either; checked here so they can't drift. */
_Static_assert(KVW_DRAG_COPY == WM_DRAG_COPY && KVW_DRAG_MOVE == WM_DRAG_MOVE, "drag actions");
_Static_assert(KVW_DRAG_DROPPED == WM_DRAG_DROPPED && KVW_DRAG_CANCELLED == WM_DRAG_CANCELLED,
               "drag results");
_Static_assert(KVW_CHOOSE_OPEN == WM_CHOOSE_OPEN && KVW_CHOOSE_SAVE == WM_CHOOSE_SAVE &&
               KVW_CHOOSE_FOLDER == WM_CHOOSE_FOLDER, "chooser modes");
_Static_assert(KVW_CLIP_TEXT == CLIPBOARD_TEXT && KVW_CLIP_FILES == CLIPBOARD_FILES &&
               KVW_CLIP_IMAGE == CLIPBOARD_IMAGE && KVW_CLIP_ITEM_MAX == CLIPBOARD_ITEM_MAX &&
                   KVW_CLIP_ITEM_LIMIT == CLIPBOARD_ITEM_LIMIT,
               "clipboard formats");

#ifdef KOVALEN_MUSL
/* Kovalen's musl (user/musl/overlay/src/kovalen/file.c): a descriptor
 * that owns a Kovalen handle the program was given. */
int __kovalen_fd_adopt(int handle, int access, const char *path);
#define ADOPT_READ  0                   /* O_RDONLY */
#define ADOPT_WRITE 1                   /* O_WRONLY */
#endif

#define WAKE_DRAIN_MAX 64       /* bytes taken per read of the wake pipe    */

/* The windows opened here. A number is never reused while the program
 * runs (32 bits of them: 4 billion opens), so an old number can't name a
 * new window. */
static struct {
    struct wm_window *window;   /* NULL: the slot is free                   */
    uint32_t          number;
} windows[WM_WINDOWS_PER_PROGRAM];
static uint32_t next_number = 1;

/* The paths of the event kvw_wait gave last (kvw_event_path), COPIED
 * here: wm.h's own slots (its drags[] and choose_paths[]) are reused
 * when newer messages arrive, and they can arrive inside any call that
 * waits for an answer (kvw_open, kvw_choose, ...), so a pointer into
 * them could be freed memory by the time the caller asks. One block for
 * a drag's paths, freed at the next kvw_wait; the chosen path in place. */
static struct {
    size_t  count;
    char  **paths;                      /* DRAG_ENTER, OVER, DROP (malloc)  */
    bool    lost;                       /* no memory for the copy: -ENOMEM  */
    bool    has_chosen;                 /* CHOSEN                           */
    char    chosen[FILE_PATH_MAX];
} last;

static void last_forget(void)
{
    free(last.paths);                   /* pointers and text: one block */
    last.paths = NULL;
    last.count = 0;
    last.lost = false;
    last.has_chosen = false;
    last.chosen[0] = '\0';
}

/* A drag's paths copied into one block: the pointers, then the text. */
static void last_keep_paths(const char *const *paths, size_t count)
{
    last_forget();
    size_t total = count * sizeof(char *);
    for (size_t i = 0; i < count; i++) {
        size_t length = strlen(paths[i]) + 1;
        if (total + length < total) {   /* can't happen with wm.h's limits */
            last.lost = true;
            return;
        }
        total += length;
    }
    char **block = malloc(total > 0 ? total : 1);
    if (block == NULL) {
        last.lost = true;
        return;
    }
    char *text = (char *)(block + count);
    for (size_t i = 0; i < count; i++) {
        size_t length = strlen(paths[i]) + 1;
        memcpy(text, paths[i], length);
        block[i] = text;
        text += length;
    }
    last.paths = block;
    last.count = count;
}

/* Chooser requests asked here and not yet answered (or Saves not yet
 * finished): wm.h stays connected for them, and kvw_wait must listen to
 * the desktop for their answers even with no window open. */
static uint32_t choices_open;

static struct wm_window *find(uint32_t number)
{
    if (number == 0)
        return NULL;
    for (size_t i = 0; i < WM_WINDOWS_PER_PROGRAM; i++)
        if (windows[i].window != NULL && windows[i].number == number)
            return windows[i].window;
    return NULL;
}

static uint32_t number_of(const struct wm_window *w)
{
    if (w == NULL)
        return 0;
    for (size_t i = 0; i < WM_WINDOWS_PER_PROGRAM; i++)
        if (windows[i].window == w)
            return windows[i].number;
    return 0;
}

uint32_t kvw_abi(uint32_t *event_size)
{
    if (event_size != NULL)
        *event_size = (uint32_t)sizeof(struct kvw_event);
    return KVW_ABI_VERSION;
}

uint32_t kvw_key_count(void)
{
    return KEY_COUNT;
}

const char *kvw_error_name(int code)
{
    return error_name(code < 0 ? -code : code);
}

int kvw_connect(void)
{
    return wm_connect();
}

int kvw_standalone(void)
{
    return wm_standalone() ? 1 : 0;
}

int kvw_open(const char *title, int32_t width, int32_t height, uint32_t flags,
             uint32_t *window)
{
    if (title == NULL || window == NULL || (flags & ~KVW_RESIZABLE) != 0)
        return -EINVAL;
    *window = 0;
    if (width > WM_WINDOW_MAX_SIDE || height > WM_WINDOW_MAX_SIDE)
        return -EINVAL;
    if (width < WM_WINDOW_MIN_SIDE)
        width = WM_WINDOW_MIN_SIDE;
    if (height < WM_WINDOW_MIN_SIDE)
        height = WM_WINDOW_MIN_SIDE;
    size_t slot = WM_WINDOWS_PER_PROGRAM;
    for (size_t i = 0; i < WM_WINDOWS_PER_PROGRAM && slot == WM_WINDOWS_PER_PROGRAM; i++)
        if (windows[i].window == NULL)
            slot = i;
    if (slot == WM_WINDOWS_PER_PROGRAM)
        return -EMFILE;
    if (next_number == 0)
        return -EMFILE;                 /* every number was used once */
    int err = 0;
    struct wm_window *w = wm_window_open(title, width, height,
                                         (flags & KVW_RESIZABLE) ? WM_FLAG_RESIZABLE : 0,
                                         NULL, &err);
    if (w == NULL)
        return err < 0 ? err : -EIO;
    windows[slot].window = w;
    windows[slot].number = next_number++;
    *window = windows[slot].number;
    return 0;
}

void kvw_close(uint32_t number)
{
    for (size_t i = 0; i < WM_WINDOWS_PER_PROGRAM; i++) {
        if (windows[i].window != NULL && windows[i].number == number) {
            wm_window_close(windows[i].window);
            windows[i].window = NULL;
            windows[i].number = 0;
            return;
        }
    }
}

int kvw_size(uint32_t number, int32_t *width, int32_t *height)
{
    struct wm_window *w = find(number);
    if (w == NULL)
        return -ENOENT;
    const struct gfx_surface *s = wm_window_surface(w);
    if (width != NULL)
        *width = s->width;
    if (height != NULL)
        *height = s->height;
    return 0;
}

/* Copy rectangle r (already inside both) from the picture into s, with
 * the alpha the screen wants (255). */
static void copy_rect(struct gfx_surface *s, const uint32_t *pixels, int32_t stride,
                      struct gfx_rect r)
{
    for (int32_t y = r.y; y < r.y + r.h; y++) {
        const uint32_t *from = pixels + (size_t)y * (size_t)stride + (size_t)r.x;
        uint32_t *to = s->pixels + (size_t)y * (size_t)s->stride + (size_t)r.x;
        for (int32_t x = 0; x < r.w; x++)
            to[x] = from[x] | 0xFF000000u;
    }
}

int kvw_present(uint32_t number, const uint32_t *pixels, int32_t width, int32_t height,
                int32_t stride, const struct kvw_rect *rects, size_t count)
{
    struct wm_window *w = find(number);
    if (w == NULL)
        return -ENOENT;
    if (pixels == NULL || width < 1 || height < 1 || stride < width ||
        width > WM_WINDOW_MAX_SIDE || height > WM_WINDOW_MAX_SIDE ||
        stride > WM_WINDOW_MAX_SIDE || (rects == NULL && count != 0))
        return -EINVAL;
    struct gfx_surface *s = wm_window_surface(w);
    /* What both have: the picture is cut to the window, never stretched. */
    struct gfx_rect common = gfx_rect_make(0, 0, width < s->width ? width : s->width,
                                           height < s->height ? height : s->height);
    if (rects == NULL || count == 0) {
        copy_rect(s, pixels, stride, common);
        return wm_window_present(w, NULL, 0);
    }
    /* Each changed piece, cut to what both have; the present lists them
     * (wm.h merges a long list into the box around it). */
    enum { PIECES = 32 };
    struct gfx_rect pieces[PIECES];
    size_t n = 0;
    struct gfx_rect around = gfx_rect_make(0, 0, 0, 0);
    for (size_t i = 0; i < count; i++) {
        if (rects[i].width <= 0 || rects[i].height <= 0)
            continue;
        struct gfx_rect r = gfx_rect_intersect(
            gfx_rect_make(rects[i].x, rects[i].y, rects[i].width, rects[i].height), common);
        if (gfx_rect_empty(r))
            continue;
        copy_rect(s, pixels, stride, r);
        around = n == 0 ? r : gfx_rect_union(around, r);
        if (n < PIECES)
            pieces[n] = r;
        n++;
    }
    if (n == 0)
        return 0;                       /* nothing of it is in the window */
    if (n > PIECES) {
        pieces[0] = around;             /* too many: the box around them */
        n = 1;
    }
    return wm_window_present(w, pieces, n);
}

int kvw_set_title(uint32_t number, const char *title)
{
    struct wm_window *w = find(number);
    if (w == NULL)
        return -ENOENT;
    if (title == NULL)
        return -EINVAL;
    return wm_window_set_title(w, title);
}

int kvw_set_size(uint32_t number, int32_t width, int32_t height)
{
    struct wm_window *w = find(number);
    if (w == NULL)
        return -ENOENT;
    if (width > WM_WINDOW_MAX_SIDE || height > WM_WINDOW_MAX_SIDE)
        return -EINVAL;
    if (width < WM_WINDOW_MIN_SIDE)
        width = WM_WINDOW_MIN_SIDE;
    if (height < WM_WINDOW_MIN_SIDE)
        height = WM_WINDOW_MIN_SIDE;
    return wm_window_set_size(w, width, height);
}

int kvw_set_fullscreen(uint32_t number, int on)
{
    struct wm_window *w = find(number);
    return w == NULL ? -ENOENT : wm_window_set_fullscreen(w, on != 0);
}

int kvw_set_cursor(uint32_t number, uint32_t cursor)
{
    struct wm_window *w = find(number);
    if (w == NULL)
        return -ENOENT;
    if (cursor >= WM_CURSOR_COUNT)
        return -EINVAL;
    return wm_window_set_cursor(w, cursor);
}

int kvw_request_frame(uint32_t number)
{
    struct wm_window *w = find(number);
    return w == NULL ? -ENOENT : wm_window_request_frame(w);
}

int kvw_screen(int32_t *width, int32_t *height, int32_t *work_height)
{
    int32_t w = 0, h = 0, work = 0;
    wm_screen_size(&w, &h, &work);
    if (width != NULL)
        *width = w;
    if (height != NULL)
        *height = h;
    if (work_height != NULL)
        *work_height = work;
    return w > 0 && h > 0 ? 0 : -ENOENT;
}

uint32_t kvw_scale(void)
{
    struct system_choices c;
    if (!wm_system_choices(&c) || c.scale < 100 || c.scale > 200)
        return 100;
    return c.scale;
}

int kvw_dark(void)
{
    struct system_choices c;
    if (!wm_system_choices(&c))
        return 1;                       /* Kovalen's default look is dark */
    return c.dark ? 1 : 0;
}

uint64_t kvw_frame_period_ns(void)
{
    return wm_frame_period_ns();
}

int kvw_choices(struct kvw_choices *out, size_t size)
{
    if (out == NULL || size == 0 || size % sizeof(uint32_t) != 0)
        return -EINVAL;
    struct system_choices c;
    if (!wm_system_choices(&c))
        system_choices_load(&c);        /* no desktop: as saved */
    struct kvw_choices all = {
        .serial = c.serial,
        .dark = c.dark ? 1 : 0,
        .accent = c.accent <= 7 ? c.accent : 0,
        .scale = c.scale >= 100 && c.scale <= 200 ? c.scale : 100,
        .text_size = c.text_size == 125 || c.text_size == 150 ? c.text_size : 100,
        .high_contrast = c.high_contrast ? 1 : 0,
        .reduce_motion = c.reduce_motion ? 1 : 0,
        .focus_always = c.focus_always ? 1 : 0,
        .week_start = c.week_start == 6 || c.week_start == 7 ? c.week_start : 1,
        .date_format = c.date_format <= 2 ? c.date_format : 0,
        .temperature = c.temperature ? 1 : 0,
    };
    memcpy(out, &all, size < sizeof all ? size : sizeof all);
    if (size > sizeof all)
        memset((char *)out + sizeof all, 0, size - sizeof all);
    return 0;
}

int kvw_event_path(size_t index, char *out, size_t size, size_t *needed)
{
    if (needed != NULL)
        *needed = 0;
    if (last.lost)
        return -ENOMEM;
    const char *path = NULL;
    if (last.has_chosen && index == 0)
        path = last.chosen;
    else if (last.paths != NULL && index < last.count)
        path = last.paths[index];
    if (path == NULL)
        return -ENOENT;
    size_t length = strlen(path);
    if (needed != NULL)
        *needed = length + 1;
    if (out == NULL || size < length + 1)
        return -ERANGE;
    memcpy(out, path, length + 1);
    return (int)length;
}

int kvw_drag_answer(uint32_t number, uint32_t drag, uint32_t action)
{
    struct wm_window *w = find(number);
    if (w == NULL)
        return -ENOENT;
    if (action != 0 && action != KVW_DRAG_COPY && action != KVW_DRAG_MOVE)
        return -EINVAL;
    return wm_drag_answer(w, drag, action);
}

int kvw_drag_start(uint32_t number, const char *const *paths, size_t count, uint32_t actions,
                   uint32_t *drag)
{
    struct wm_window *w = find(number);
    if (w == NULL)
        return -ENOENT;
    if (paths == NULL || count == 0 || drag == NULL || actions == 0 ||
        (actions & ~(KVW_DRAG_COPY | KVW_DRAG_MOVE)) != 0)
        return -EINVAL;
    for (size_t i = 0; i < count; i++)
        if (paths[i] == NULL)
            return -EINVAL;
    *drag = 0;
    return wm_drag_start(w, paths, count, actions, drag);
}

int kvw_drag_cancel(uint32_t number, uint32_t drag)
{
    struct wm_window *w = find(number);
    return w == NULL ? -ENOENT : wm_drag_cancel(w, drag);
}

int kvw_choose(uint32_t number, uint32_t request, uint32_t mode, const char *start,
               const char *name, const char *types)
{
    struct wm_window *w = NULL;
    if (number != 0 && (w = find(number)) == NULL)
        return -ENOENT;
    if (request == 0 ||
        (mode != KVW_CHOOSE_OPEN && mode != KVW_CHOOSE_SAVE && mode != KVW_CHOOSE_FOLDER))
        return -EINVAL;                 /* (root work is not offered here) */
    int err = wm_choose(w, request, mode, start, name, types);
    if (err == 0)
        choices_open++;
    return err;
}

int kvw_save_finish(uint32_t request, int commit)
{
    return wm_save_finish(request, commit != 0);
}

/* ------------------------------------------------------------ clipboard -- */

int kvw_clipboard_put_text(const char *text, size_t size)
{
    if (text == NULL && size != 0)
        return -EINVAL;
    return clipboard_put_text(text != NULL ? text : "", size);
}

int kvw_clipboard_get_text(char **data, size_t *size)
{
    if (data == NULL || size == NULL)
        return -EINVAL;
    *data = NULL;
    *size = 0;
    int error = -ENOENT;
    char *text = clipboard_get_text(size, &error);
    if (text == NULL)
        return error < 0 ? error : -ENOENT;
    *data = text;
    return 0;
}

int kvw_clipboard_put_files(const char *const *paths, size_t count, int cut)
{
    if (paths == NULL || count == 0)
        return -EINVAL;
    for (size_t i = 0; i < count; i++)
        if (paths[i] == NULL)
            return -EINVAL;
    return clipboard_put_files(paths, count, cut != 0, NULL);
}

int kvw_clipboard_get_files(char **data, size_t *size, size_t *count, int *cut)
{
    if (data == NULL || size == NULL || count == NULL || cut == NULL)
        return -EINVAL;
    *data = NULL;
    *size = 0;
    *count = 0;
    *cut = 0;
    struct clipboard_files f;
    int err = clipboard_get_files(&f);
    if (err < 0)
        return err;
    /* One block of '\0'-terminated paths: a binding copies it once. */
    size_t total = 0;
    for (size_t i = 0; i < f.count; i++)
        total += strlen(f.paths[i]) + 1;
    char *block = malloc(total > 0 ? total : 1);
    if (block == NULL) {
        clipboard_files_free(&f);
        return -ENOMEM;
    }
    size_t at = 0;
    for (size_t i = 0; i < f.count; i++) {
        size_t length = strlen(f.paths[i]) + 1;
        memcpy(block + at, f.paths[i], length);
        at += length;
    }
    *data = block;
    *size = total;
    *count = f.count;
    *cut = f.cut ? 1 : 0;
    clipboard_files_free(&f);
    return 0;
}

int kvw_clipboard_put_image(const void *bmp, size_t size)
{
    if (bmp == NULL || size == 0)
        return -EINVAL;
    return clipboard_put_image(bmp, size);
}

int kvw_clipboard_get_image(void **data, size_t *size)
{
    if (data == NULL || size == NULL)
        return -EINVAL;
    *data = NULL;
    *size = 0;
    int error = -ENOENT;
    void *bmp = clipboard_get_image(size, &error);
    if (bmp == NULL)
        return error < 0 ? error : -ENOENT;
    *data = bmp;
    return 0;
}

int kvw_clipboard_has(uint32_t format)
{
    return clipboard_has(format) ? 1 : 0;
}

uint64_t kvw_clipboard_sequence(void)
{
    return clipboard_sequence();
}

int kvw_clipboard_clear(uint64_t sequence)
{
    return clipboard_clear(sequence);
}

void kvw_free(void *data)
{
    free(data);
}

/* A chosen file's handle as what the binding gets (wm_flat.h, `file`):
 * in the musl build a descriptor owning it. -1 (the handle closed) and
 * the error in *status when that fails. */
static int32_t chosen_file(const struct wm_choose_info *c, int32_t *status)
{
    if (c->status != 0 || c->handle < 0)
        return -1;
#ifdef KOVALEN_MUSL
    int fd = __kovalen_fd_adopt(c->handle, c->mode == WM_CHOOSE_SAVE ? ADOPT_WRITE : ADOPT_READ,
                                c->path);
    if (fd < 0) {
        if (fd != -EMFILE)
            handle_close(c->handle);    /* (-EMFILE closed it already) */
        *status = fd;
        return -1;
    }
    return fd;
#else
    (void)status;
    return c->handle;
#endif
}

static void drag_fields(const struct wm_drag_info *d, struct kvw_event *out, bool with_paths)
{
    out->drag = d->id;
    out->x = d->x;
    out->y = d->y;
    out->modifiers = d->modifiers;
    out->actions = d->actions & (KVW_DRAG_COPY | KVW_DRAG_MOVE);
    out->drag_action = d->action;
    out->drag_result = d->result;
    if (with_paths && d->paths != NULL && d->count <= UINT32_MAX) {
        out->count = (uint32_t)d->count;
        last_keep_paths(d->paths, d->count);
    }
}

/* wm.h's event as the flat one; false for one a binding has no use for
 * (tray icons, the window list, menus, root work's answers) or of a
 * window not opened here. */
static bool translate(const struct wm_event *e, struct kvw_event *out)
{
    memset(out, 0, sizeof *out);
    out->window = number_of(e->window);
    out->file = -1;
    switch (e->type) {
    case WM_EVENT_KEY:
        out->type = KVW_EVENT_KEY;
        out->time_ms = e->input.time_ms;
        out->key = e->input.key;
        out->action = e->input.action;
        out->codepoint = e->input.codepoint;
        out->accent = e->input.accent;
        out->modifiers = e->input.modifiers;
        break;
    case WM_EVENT_POINTER:
        out->type = KVW_EVENT_POINTER;
        out->time_ms = e->input.time_ms;
        out->modifiers = e->input.modifiers;
        out->buttons = e->input.buttons;
        out->changed = e->input.changed;
        out->x = e->input.x;
        out->y = e->input.y;
        out->dx = e->input.dx;
        out->dy = e->input.dy;
        out->wheel = e->input.wheel;
        out->hwheel = e->input.hwheel;
        break;
    case WM_EVENT_FOCUS:
        out->type = KVW_EVENT_FOCUS;
        out->on = e->on ? 1 : 0;
        break;
    case WM_EVENT_CLOSE:
        out->type = KVW_EVENT_CLOSE;
        break;
    case WM_EVENT_RESIZE:
        out->type = KVW_EVENT_RESIZE;
        out->width = e->width;
        out->height = e->height;
        break;
    case WM_EVENT_VISIBLE:
        out->type = KVW_EVENT_VISIBLE;
        out->on = e->on ? 1 : 0;
        break;
    case WM_EVENT_GONE:
        out->type = KVW_EVENT_GONE;
        out->window = 0;
        return true;
    case WM_EVENT_FRAME:
        out->type = KVW_EVENT_FRAME;
        out->frame_next_ns = e->frame.next_ns;
        out->frame_period_ns = e->frame.period_ns;
        break;
    case WM_EVENT_SETTINGS:
        out->type = KVW_EVENT_SETTINGS;
        out->window = 0;
        return true;
    case WM_EVENT_DRAG_ENTER:
    case WM_EVENT_DRAG_OVER:
    case WM_EVENT_DROP:
        if (out->window == 0)
            return false;               /* not ours: no paths kept either */
        out->type = e->type == WM_EVENT_DRAG_ENTER ? KVW_EVENT_DRAG_ENTER
                  : e->type == WM_EVENT_DRAG_OVER  ? KVW_EVENT_DRAG_OVER
                                                   : KVW_EVENT_DROP;
        drag_fields(&e->drag, out, true);
        break;
    case WM_EVENT_DRAG_LEAVE:
        out->type = KVW_EVENT_DRAG_LEAVE;
        drag_fields(&e->drag, out, false);
        break;
    case WM_EVENT_DRAG_DONE:
        out->type = KVW_EVENT_DRAG_DONE;
        drag_fields(&e->drag, out, false);
        break;
    case WM_EVENT_CHOSEN:
        if (e->choose.mode == WM_CHOOSE_ROOT)
            return false;               /* root work is not asked here */
        out->type = KVW_EVENT_CHOSEN;
        out->window = 0;
        out->request = e->choose.request;
        out->status = e->choose.status;
        out->mode = e->choose.mode;
        if (choices_open > 0 && (e->choose.mode != WM_CHOOSE_SAVE || e->choose.status != 0))
            choices_open--;             /* answered (a Save: once finished) */
        out->file = chosen_file(&e->choose, &out->status);
        if (out->status == 0 && e->choose.path != NULL && e->choose.path[0] == '/' &&
            strlen(e->choose.path) < sizeof last.chosen) {
            out->count = 1;
            last_forget();
            memcpy(last.chosen, e->choose.path, strlen(e->choose.path) + 1);
            last.has_chosen = true;
        } else if (out->file >= 0) {
            /* A file without its path: never handed out half. */
#ifdef KOVALEN_MUSL
            close(out->file);
#else
            handle_close(out->file);
#endif
            out->file = -1;
            out->status = -EIO;
        }
        /* A Save the program can't write (no descriptor, no path) is
         * thrown away here, so the desktop's half doesn't wait for a
         * kvw_save_finish that will never come (its SAVED answer is
         * passed on as usual). */
        if (e->choose.mode == WM_CHOOSE_SAVE && e->choose.status == 0 && out->status != 0)
            (void)wm_save_finish(e->choose.request, false);
        return true;
    case WM_EVENT_SAVED:
        out->type = KVW_EVENT_SAVED;
        out->window = 0;
        if (choices_open > 0)
            choices_open--;
        out->request = e->choose.request;
        out->status = e->choose.status;
        return true;
    default:
        return false;
    }
    return out->window != 0;
}

static bool any_window_open(void)
{
    for (size_t i = 0; i < WM_WINDOWS_PER_PROGRAM; i++)
        if (windows[i].window != NULL)
            return true;
    return false;
}

/* No window open: nothing can come from the desktop. wm.h disconnects
 * when a program's last window closes, and its wait would then answer
 * -EPIPE - "the desktop is gone" - for what is only "no windows now" (a
 * program may close its last window and open another). So wait for the
 * wake pipe alone, or the time. */
static int wait_without_windows(uint64_t timeout_ms, int wake)
{
    if (timeout_ms == 0)
        return 0;
    if (wake < 0) {
        if (timeout_ms == TIMEOUT_FOREVER)
            return -EINVAL;             /* forever, for nothing at all */
        int err = sleep_ms(timeout_ms);
        return err < 0 ? err : 0;
    }
    struct handle_wait item = { .handle = wake, .wanted = HANDLE_READABLE };
    long ready = handle_wait(&item, 1, timeout_ms);
    if (ready < 0)
        return (int)ready;
    return ready > 0 ? 2 : 0;
}

int kvw_wait(struct kvw_event *out, uint64_t timeout_ms, int wake)
{
    last_forget();                      /* the last event's paths: gone */
    if (out == NULL)
        return -EINVAL;
    if (!any_window_open() && choices_open == 0)
        return wait_without_windows(timeout_ms, wake);
    uint64_t start = uptime_ms();
    for (;;) {
        uint64_t left = timeout_ms;
        if (timeout_ms != TIMEOUT_FOREVER && timeout_ms != 0) {
            uint64_t spent = uptime_ms() - start;
            if (spent >= timeout_ms)
                return 0;
            left = timeout_ms - spent;
        }
        struct wm_event e;
        uint32_t ready = 0;
        last_forget();
        int got = wake >= 0 ? wm_wait_event_or(&e, left, wake, &ready)
                            : wm_wait_event(&e, left);
        if (got <= 0 || got == 2)
            return got;                 /* time, an error, or woken */
        if (translate(&e, out))
            return 1;
        /* Of no use here: look again (with timeout 0, wm.h answers 0
         * once the queue is empty). */
    }
}

int kvw_wake_open(int *read_end, int *write_end)
{
    if (read_end == NULL || write_end == NULL)
        return -EINVAL;
    int ends[2];
    int err = pipe_create(ends, PIPE_NONBLOCK);
    if (err < 0)
        return err;
    *read_end = ends[0];
    *write_end = ends[1];
    return 0;
}

int kvw_wake(int write_end)
{
    uint8_t byte = 1;
    long n = file_write(write_end, &byte, 1);
    if (n == 1 || n == -EAGAIN)
        return 0;                       /* full: a wake is pending anyway */
    return n < 0 ? (int)n : -EIO;
}

void kvw_wake_drain(int read_end)
{
    uint8_t bytes[WAKE_DRAIN_MAX];
    while (file_read(read_end, bytes, sizeof bytes) == (long)sizeof bytes)
        ;
}

static bool picture(struct gfx_surface *s, const uint32_t *pixels, int32_t width,
                    int32_t height, int32_t stride)
{
    if (pixels == NULL || width < 1 || height < 1 || stride < width ||
        width > WM_WINDOW_MAX_SIDE || height > WM_WINDOW_MAX_SIDE || stride > WM_WINDOW_MAX_SIDE)
        return false;
    /* golden.h reads only; gfx_surface's pointer is not const. */
    return gfx_surface_init(s, (uint32_t *)(uintptr_t)pixels, width, height, stride);
}

uint64_t kvw_golden_hash(const uint32_t *pixels, int32_t width, int32_t height, int32_t stride)
{
    struct gfx_surface s;
    return picture(&s, pixels, width, height, stride) ? golden_hash(&s) : 0;
}

int kvw_golden_check(const char *app, const char *name, const uint32_t *pixels, int32_t width,
                     int32_t height, int32_t stride, uint64_t expected)
{
    struct gfx_surface s;
    if (app == NULL || name == NULL || !picture(&s, pixels, width, height, stride))
        return -EINVAL;
    return golden_check(app, name, &s, expected);
}

void kvw_golden_set_output(const char *folder)
{
    golden_set_output(folder);
}

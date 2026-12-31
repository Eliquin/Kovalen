/*
 * windows.c - the windows: geometry, stacking order, focus, moving,
 * resizing, minimizing, maximizing, snapping, closing - and drawing
 * their glass frames.
 *
 * A WINDOW'S PARTS (normal state; maximized windows lose the borders)
 *
 *     +--------------------------------------------+  <- frame
 *     | [ic] Title                    [_][o][  X ] |  TITLE_HEIGHT (30)
 *     |  +--------------------------------------+  |
 *     |  |                                      |  |
 *     |  |          contents (the program's     |  |
 *     |  |          shared buffer)              |  |
 *     |  +--------------------------------------+  |
 *     +--------------------------------------------+  BORDER (8)
 *
 * TWO LOOKS
 * Classic (the Windows 7 layout): glass frames as above, the icon and
 * title on the left, three caption buttons on the right. Pantheon (the
 * default; after elementary OS): a flat dark header bar with the title
 * centred and minimize / maximize (diagonal arrows) / close on the right
 * as on Windows, round highlights under the pointer; a 1-pixel edge instead of
 * a border, with an invisible band just outside it to resize by. The
 * look follows desktop.layout; switching keeps each window's contents
 * the same size (windows_refit).
 *
 * BUFFERS AND RESIZING
 * The desktop makes each window's buffer (shared memory) at the contents'
 * size. When the window gets a new size, the desktop makes a NEW buffer
 * and sends it (WM_EV_RESIZE) with a new serial; it keeps showing the old
 * buffer until the program presents the new serial - so the user never
 * sees a half-drawn window. While one resize is waiting for the program,
 * no other is sent; when the program catches up, the desktop checks
 * whether the size changed again meanwhile and sends one more. So a slow
 * program during a fast drag gets a few resizes, not hundreds.
 *
 * PLACES BACK (K193)
 * A program's window that closes leaves its place behind in the
 * program's connection (struct client, WINDOW_PLACES of them by title,
 * the oldest replaced). A window the same program opens later with the
 * same title comes back there instead of cascading: Search out of the
 * tray (kui closes the hidden main window and opens it again), a
 * settings window opened a second time - what Windows apps do by
 * remembering their placement, done once here for all of them. It comes
 * back at the size it asks for, moved into the work area if the screen
 * got smaller; one that closed maximized comes back maximized, restoring
 * to where and how big it was. The places end with the connection: a
 * program started again cascades as before.
 */
#include "desktop.h"
#include "gates.h"

struct window *stack[MAX_WINDOWS];
int stack_count;

static struct window windows[MAX_WINDOWS];
static uint32_t next_window_id = 1;
static struct window *focused;
static int cascade;                     /* where the next new window goes */

/* What the pointer is doing with the windows. */
enum drag_kind { DRAG_NONE, DRAG_MOVE, DRAG_RESIZE, DRAG_BUTTON, DRAG_CONTENT };
static struct {
    enum drag_kind   kind;
    struct window   *w;
    enum frame_part  part;
    int32_t          start_x, start_y;
    struct gfx_rect  start_frame;
    bool             moved;             /* past the "it's a drag" threshold */
    struct gfx_rect  snap;              /* where the window would snap to   */
} drag;

/* The caption button under the pointer (for the hover colour). */
static struct {
    struct window   *w;
    enum frame_part  part;
} hover;

/* The window the pointer was last over (to tell it when it leaves). */
static struct window *pointer_window;

/* Double-clicks on a title bar. */
static uint64_t last_title_click;
static struct window *last_title_window;

/* "Show desktop" remembers what it minimized. */
static uint32_t shown_before[MAX_WINDOWS];
static int shown_before_count;

/* ------------------------------------------------------------ geometry -- */

/* The Pantheon (flat) frame. */
#define FLAT_TITLE_HEIGHT       36
#define FLAT_MAX_TITLE_HEIGHT   30
#define FLAT_RADIUS             8
#define FLAT_GRAB               6       /* resize band outside the edge     */
#define FLAT_BUTTON             28

static bool flat(void)
{
    return desktop.layout == LAYOUT_PANTHEON;
}

/* No frame at all: a full-screen window, the docked on-screen keyboard
 * (vkeys.c), which spans the bottom of the screen, and a bare window
 * that draws its own edge (the Run box). */
static bool frameless(const struct window *w)
{
    return w->fullscreen || w->docked || w->bare;
}

static int32_t top_size(const struct window *w)
{
    if (frameless(w) || klook_hides_title(w))
        return 0;                       /* no title bar (Kovalen Look: the panel's) */
    if (flat())
        return w->maximized ? FLAT_MAX_TITLE_HEIGHT : FLAT_TITLE_HEIGHT;
    return w->maximized ? MAX_TITLE_HEIGHT : TITLE_HEIGHT;
}

static int32_t side_size(const struct window *w)
{
    return w->maximized || frameless(w) ? 0 : flat() ? 1 : BORDER;
}

struct gfx_rect window_content(const struct window *w)
{
    int32_t side = side_size(w), top = top_size(w);
    return gfx_rect_make(w->frame.x + side, w->frame.y + top, w->frame.w - 2 * side,
                         w->frame.h - top - side);
}

struct gfx_rect window_bounds(const struct window *w)
{
    struct gfx_rect r = w->frame;
    return gfx_rect_make(r.x - SHADOW_BLUR, r.y - SHADOW_BLUR, r.w + 2 * SHADOW_BLUR,
                         r.h + 2 * SHADOW_BLUR + SHADOW_OFFSET);
}

void window_damage(const struct window *w)
{
    damage(window_bounds(w));
}

static bool resizable(const struct window *w)
{
    return (w->flags & WM_FLAG_RESIZABLE) != 0;
}

/* Which caption buttons it has: the desktop's dialogs only X; fixed-size
 * windows _ and X; resizable ones all three. */
static bool has_minimize(const struct window *w) { return w->ops == NULL; }
static bool has_maximize(const struct window *w) { return w->ops == NULL && resizable(w); }

static struct gfx_rect button_rect(const struct window *w, enum frame_part part)
{
    if (frameless(w) || klook_hides_title(w))
        return gfx_rect_make(0, 0, 0, 0);       /* no title bar */
    if (flat()) {
        /* All three on the right, as on Windows: minimize, maximize,
         * close at the edge. */
        int32_t y = w->frame.y + (top_size(w) - FLAT_BUTTON) / 2;
        int32_t right = w->frame.x + w->frame.w - 6;
        struct gfx_rect close = gfx_rect_make(right - FLAT_BUTTON, y, FLAT_BUTTON, FLAT_BUTTON);
        if (part == PART_CLOSE)
            return close;
        struct gfx_rect max = gfx_rect_make(close.x - FLAT_BUTTON, y, FLAT_BUTTON, FLAT_BUTTON);
        if (part == PART_MAXIMIZE)
            return has_maximize(w) ? max : gfx_rect_make(0, 0, 0, 0);
        if (part == PART_MINIMIZE && has_minimize(w))
            return gfx_rect_make((has_maximize(w) ? max.x : close.x) - FLAT_BUTTON, y,
                                 FLAT_BUTTON, FLAT_BUTTON);
        return gfx_rect_make(0, 0, 0, 0);
    }
    int32_t right = w->frame.x + w->frame.w - (w->maximized ? 2 : 6);
    int32_t y = w->frame.y + (w->maximized ? 0 : 1);
    int32_t h = w->maximized ? 19 : 20;
    struct gfx_rect close = gfx_rect_make(right - 43, y, 43, h);
    if (part == PART_CLOSE)
        return close;
    struct gfx_rect max = gfx_rect_make(close.x - 26, y, 27, h);
    if (part == PART_MAXIMIZE)
        return has_maximize(w) ? max : gfx_rect_make(0, 0, 0, 0);
    if (part == PART_MINIMIZE) {
        if (!has_minimize(w))
            return gfx_rect_make(0, 0, 0, 0);
        int32_t x = has_maximize(w) ? max.x - 26 : close.x - 26;
        return gfx_rect_make(x, y, 27, h);
    }
    return gfx_rect_make(0, 0, 0, 0);
}

/* The frame for contents of width x height at (x, y) (outer top-left). */
static struct gfx_rect frame_around(const struct window *w, int32_t x, int32_t y,
                                    int32_t width, int32_t height)
{
    int32_t side = side_size(w), top = top_size(w);
    return gfx_rect_make(x, y, width + 2 * side, height + top + side);
}

/* Where the pointer finds the window: its frame, and in the flat look the
 * band around it that resizes it. */
static struct gfx_rect hit_rect(const struct window *w)
{
    /* gfx_rect_inset GROWS by a positive amount (gfx.h): FLAT_GRAB
     * pixels all round. It was -FLAT_GRAB, which shrank the frame, so
     * only the title bar's top could ever resize a window. */
    if (flat() && resizable(w) && !w->maximized && !frameless(w))
        return gfx_rect_inset(w->frame, FLAT_GRAB);
    return w->frame;
}

enum frame_part window_part_at(const struct window *w, int32_t x, int32_t y)
{
    struct gfx_rect hit = hit_rect(w);
    if (!gfx_rect_contains(hit, x, y))
        return PART_NONE;
    static const enum frame_part buttons[] = { PART_CLOSE, PART_MAXIMIZE, PART_MINIMIZE };
    for (int i = 0; i < 3; i++)
        if (gfx_rect_contains(button_rect(w, buttons[i]), x, y))
            return buttons[i];

    /*
     * The flat frame's invisible resize band extends beyond the visible
     * frame and its edge calculation can otherwise claim the outermost
     * client pixel. Client content must win: controls at the edge (notably
     * narrow scrollbars) are still client controls, never resize handles.
     */
    if (gfx_rect_contains(window_content(w), x, y))
        return PART_CONTENT;

    if (resizable(w) && !w->maximized && !frameless(w)) {
        const int32_t corner = 16;
        int32_t edge = flat() ? FLAT_GRAB + side_size(w) : BORDER;
        int32_t edge_top = flat() ? FLAT_GRAB + 2 : 5;
        int32_t left = x - hit.x, right = hit.x + hit.w - 1 - x;
        int32_t top = y - hit.y, bottom = hit.y + hit.h - 1 - y;
        bool l = left < edge, r = right < edge, t = top < edge_top, b = bottom < edge;
        bool near_l = left < corner, near_r = right < corner;
        bool near_t = top < corner, near_b = bottom < corner;
        if ((t && near_l) || (l && near_t)) return PART_TOP_LEFT;
        if ((t && near_r) || (r && near_t)) return PART_TOP_RIGHT;
        if ((b && near_l) || (l && near_b)) return PART_BOTTOM_LEFT;
        if ((b && near_r) || (r && near_b)) return PART_BOTTOM_RIGHT;
        if (l) return PART_LEFT;
        if (r) return PART_RIGHT;
        if (t) return PART_TOP;
        if (b) return PART_BOTTOM;
    }
    return gfx_rect_contains(w->frame, x, y) ? PART_TITLE : PART_NONE;
}

/* A bare window's transparent pixels (its rounded corners, the gap
 * between its parts) are not part of it: a click there goes through. */
static bool see_through_at(const struct window *w, int32_t x, int32_t y)
{
    if (!w->bare || w->shown.pixels == NULL)
        return false;
    return (gfx_get_pixel(&w->shown, x - w->frame.x, y - w->frame.y) >> 24) == 0;
}

struct window *window_at(int32_t x, int32_t y)
{
    for (int i = stack_count - 1; i >= 0; i--)
        if (!stack[i]->minimized && gfx_rect_contains(hit_rect(stack[i]), x, y) &&
            !see_through_at(stack[i], x, y))
            return stack[i];
    return NULL;
}

struct window *window_find(uint32_t id)
{
    for (int i = 0; i < MAX_WINDOWS; i++)
        if (windows[i].used && windows[i].id == id)
            return &windows[i];
    return NULL;
}

struct window *window_active(void)
{
    return focused != NULL && !focused->minimized ? focused : NULL;
}

/* ------------------------------------------------------- talking to it -- */

static void send_state(struct window *w, uint32_t type, bool on)
{
    if (w->client == NULL)
        return;
    struct wm_ev_state m = { { type, w->id }, on ? 1u : 0u, 0 };
    client_send(w->client, &m, sizeof m, -1);
}

void window_send_pointer(struct window *w, const struct input_event *e)
{
    struct gfx_rect c = window_content(w);
    struct input_event local = *e;
    local.x -= c.x;
    local.y -= c.y;
    if (w->client == NULL) {
        if (w->ops != NULL && w->ops->pointer != NULL)
            w->ops->pointer(w, &local);
        return;
    }
    struct wm_ev_input m;
    memset(&m, 0, sizeof m);
    m.header.type = WM_EV_INPUT;
    m.header.window = w->id;
    m.event = local;
    client_send(w->client, &m, sizeof m, -1);
}

void windows_key(const struct input_event *e)
{
    struct window *w = window_active();
    if (w == NULL)
        return;
    if (w->client == NULL) {
        if (w->ops != NULL && w->ops->key != NULL)
            w->ops->key(w, e);
        return;
    }
    struct wm_ev_input m;
    memset(&m, 0, sizeof m);
    m.header.type = WM_EV_INPUT;
    m.header.window = w->id;
    m.event = *e;
    client_send(w->client, &m, sizeof m, -1);
}

/* --------------------------------------------------------------- buffers -- */

/* How many frames a window's buffers hold: two for WM_FLAG_FLIP. */
static uint32_t frames_of(const struct window *w)
{
    return (w->flags & WM_FLAG_FLIP) ? 2 : 1;
}

/* A new buffer for a program window: shared memory we map too, `frames`
 * pictures of width x height one after the other (out: frame 0). Filled
 * with the window colour so the window looks right before the program
 * draws. Returns the handle to send, or a negative error. */
static int make_buffer(int32_t width, int32_t height, uint32_t frames, struct gfx_surface *out,
                       void **memory)
{
    size_t bytes = (size_t)width * (size_t)height * 4 * frames;
    int handle = shm_create(bytes);
    if (handle < 0)
        return handle;
    int err;
    void *address = shm_map(handle, MAP_READ | MAP_WRITE, &err);
    if (address == NULL) {
        handle_close(handle);
        return err;
    }
    gfx_surface_init(out, (uint32_t *)address, width, height * (int32_t)frames, width);
    gfx_clear(out, WINDOW_BACKGROUND);
    gfx_surface_init(out, (uint32_t *)address, width, height, width);
    *memory = address;
    return handle;
}

/* Show frame `frame` of the buffer at w->shown_memory. */
static void show_frame(struct window *w, uint32_t frame)
{
    w->shown_frame = frame;
    gfx_surface_init(&w->shown, (uint32_t *)w->shown_memory + (size_t)frame *
                     (size_t)w->shown.stride * (size_t)w->shown.height,
                     w->shown.width, w->shown.height, w->shown.stride);
}

/* Give the program a buffer of the contents' current size, if it doesn't
 * have one (and none is on its way). */
static void request_buffer(struct window *w)
{
    if (w->client == NULL || w->next_memory != NULL)
        return;
    struct gfx_rect c = window_content(w);
    if (c.w == w->shown.width && c.h == w->shown.height)
        return;
    int handle = make_buffer(c.w, c.h, frames_of(w), &w->next, &w->next_memory);
    if (handle < 0)
        return;                 /* out of memory: keep the old size; try on the next change */
    w->next_serial = ++w->serials;
    w->next_sent_at = desktop.now;
    struct wm_ev_resize m = { { WM_EV_RESIZE, w->id }, w->next_serial, c.w, c.h,
                              (uint32_t)c.w };
    client_send(w->client, &m, sizeof m, handle);
}

bool windows_resize_lost(struct client *c, uint32_t id, uint32_t serial)
{
    struct window *w = window_find(id);
    if (w == NULL || w->client != c || w->next_memory == NULL || w->next_serial != serial)
        return false;
    /* The program never got it: unmapped here, or no later resize could
     * be sent (one would be pending for ever). */
    memory_unmap(w->next_memory);
    w->next_memory = NULL;
    struct gfx_surface none = { 0 };
    w->next = none;
    w->resize_owed = true;
    return true;
}

void windows_resize_owed(struct client *c)
{
    for (int i = 0; i < stack_count; i++) {
        struct window *w = stack[i];
        if (w->client == c && w->resize_owed) {
            w->resize_owed = false;
            request_buffer(w);          /* its size now; nothing if it has it */
        }
    }
}

/* A program's new pixels need repainting only if the window is on screen:
 * a minimized window that keeps animating (a clock, a game) must not keep
 * the desktop recomposing what nobody can see. Its frame is still
 * acknowledged, so the program carries on normally. */
static void damage_if_shown(const struct window *w, struct gfx_rect r)
{
    if (!w->minimized)
        damage(r);
}

/* WM_PRESENT (frame -1) and WM_FLIP (frame 0 or 1). */
static void presented(struct window *w, uint32_t serial, const struct wm_rect *rects,
                      uint32_t count, int frame)
{
    struct gfx_rect c = window_content(w);
    if (w->next_memory != NULL && serial == w->next_serial) {
        /* The program drew its new buffer: show it from now on. */
        memory_unmap(w->shown_memory);
        w->shown = w->next;
        w->shown_memory = w->next_memory;
        w->shown_serial = w->next_serial;
        w->shown_frame = 0;
        w->next_memory = NULL;
        if (frame > 0)
            show_frame(w, (uint32_t)frame);
        w->drawn = true;
        damage_if_shown(w, c);
        request_buffer(w);      /* the size may have changed again since */
    } else if (serial == w->shown_serial && frame >= 0) {
        /* A whole new picture in the other frame (or the same one again). */
        show_frame(w, (uint32_t)frame);
        w->drawn = true;
        damage_if_shown(w, c);
    } else if (serial == w->shown_serial) {
        /*
         * Still presenting the OLD buffer long after it was sent a new
         * one: the program could not take it (out of memory mapping it) -
         * it keeps the old size, and says so by carrying on as before.
         * Drop the unused buffer, or no later resize would ever be sent
         * (one is pending forever). A present that merely crossed the
         * resize message on its way arrives within milliseconds.
         */
        if (w->next_memory != NULL && desktop.now - w->next_sent_at > RESIZE_GIVE_UP_MS) {
            memory_unmap(w->next_memory);
            w->next_memory = NULL;
            struct gfx_surface none = { 0 };
            w->next = none;
        }
        w->drawn = true;
        if (count == 0) {
            damage_if_shown(w, c);
        } else {
            for (uint32_t i = 0; i < count && i < WM_PRESENT_RECTS; i++) {
                struct gfx_rect r = gfx_rect_make(rects[i].x, rects[i].y, rects[i].w,
                                                  rects[i].h);
                r = gfx_rect_intersect(r, gfx_surface_rect(&w->shown));
                r.x += c.x;
                r.y += c.y;
                damage_if_shown(w, gfx_rect_intersect(r, c));
            }
        }
    }
    /* Older serials: drawn in a buffer we no longer show. Nothing to do,
     * but the program still gets its confirmation. */
    w->ack_due = true;          /* sent after the next compose (main.c) */
    w->ack_serial = serial;
}

void window_presented(struct window *w, uint32_t serial, const struct wm_rect *rects,
                      uint32_t count)
{
    presented(w, serial, rects, count, -1);
}

void window_flipped(struct window *w, uint32_t serial, uint32_t frame)
{
    if ((w->flags & WM_FLAG_FLIP) && frame < 2)
        presented(w, serial, NULL, 0, (int)frame);
}

/* ------------------------------------------------------- creating -- */

/* Clean up text from a program: no control characters in a title. */
/* A program's title, made safe to show and to hand on (the window list
 * gives it to Task Manager and agents): controls a space or U+FFFD, the
 * direction and invisible characters U+FFFD, bad UTF-8 repaired, never
 * cut inside a character (gates.h, TEXT; audit 15). */
static void copy_title(char *dst, const char *src)
{
    gates_clean_text(src, WM_TITLE_MAX, dst, WM_TITLE_MAX);
}

/* A program window's contents never get bigger than the screen allows,
 * nor smaller than the protocol's least side: what window_new and
 * WM_SET_SIZE make of an asked size. */
static void contents_bounds(int32_t *width, int32_t *height)
{
    int32_t max_w = desktop.width - 2 * BORDER;
    int32_t max_h = desktop.work.h - TITLE_HEIGHT - BORDER;
    if (*width > max_w) *width = max_w;
    if (*height > max_h) *height = max_h;
    if (*width < WM_WINDOW_MIN_SIDE) *width = WM_WINDOW_MIN_SIDE;
    if (*height < WM_WINDOW_MIN_SIDE) *height = WM_WINDOW_MIN_SIDE;
}

/*
 * A PROGRAM'S WINDOW BUDGET (wm/protocol.h, WM_PROGRAM_SCREENS). A
 * program's window buffers are shared memory the DESKTOP makes and maps,
 * so their memory is the desktop's: without a bound, one program asking
 * for many big windows would make the desktop run out for everybody. The
 * bound is in pixels - every buffer of the program's windows together,
 * both frames of a WM_FLAG_FLIP window and a resize's new buffer
 * included - at most WM_PROGRAM_SCREENS screens' worth. It is checked
 * where the PROGRAM asks for more (WM_CREATE, WM_SET_SIZE, WM_FULLSCREEN
 * on); what the person does with the frame (maximize, snap, drag an edge)
 * is never refused: they decide, and their own resizes are bounded by
 * the screen anyway.
 */
static uint64_t window_pixels(const struct window *w)
{
    if (w->client == NULL)
        return 0;
    uint64_t one = 0;
    if (w->shown_memory != NULL)
        one += (uint64_t)w->shown.width * (uint64_t)w->shown.height;
    if (w->next_memory != NULL)
        one += (uint64_t)w->next.width * (uint64_t)w->next.height;
    return one * frames_of(w);
}

uint64_t window_budget_pixels(void)
{
    return (uint64_t)WM_PROGRAM_SCREENS * (uint64_t)desktop.width * (uint64_t)desktop.height;
}

uint64_t client_window_pixels(const struct client *c)
{
    uint64_t sum = 0;
    for (int i = 0; i < MAX_WINDOWS; i++)
        if (windows[i].used && windows[i].client == c)
            sum += window_pixels(&windows[i]);
    return sum;
}

/*
 * AN ACCOUNT'S BUDGET (wm/protocol.h, WM_ACCOUNT_SCREENS; owner, 25
 * December 2026, K704). The program's budget alone lets one account run
 * many programs (the desktop takes MAX_CLIENTS) and hold all their
 * budgets at once. So every program of one uid also shares a second,
 * larger budget. The uid is the kernel's (process_details at hello,
 * main.c), never the program's word, and it is counted live from the
 * window table like the program's, so a closed window or an ended
 * program gives its pixels back at once and nothing can be left over.
 * The system's own windows - the desktop's and the portal's (the file
 * chooser, the root dialog) - are not counted and never refused by it,
 * as with the kept slots.
 */
static bool system_client(const struct client *c)
{
    return c == NULL || portal_is_portal(c->pid);
}

uint64_t account_budget_pixels(void)
{
    return (uint64_t)WM_ACCOUNT_SCREENS * (uint64_t)desktop.width * (uint64_t)desktop.height;
}

uint64_t account_window_pixels(uint32_t uid)
{
    uint64_t sum = 0;
    for (int i = 0; i < MAX_WINDOWS; i++) {
        const struct window *w = &windows[i];
        if (w->used && !system_client(w->client) && w->client->uid == uid)
            sum += window_pixels(w);
    }
    return sum;
}

enum window_budget window_budget_allows(const struct client *c, const struct window *replacing,
                                        int32_t width, int32_t height, uint32_t flags,
                                        bool full_screen)
{
    if (full_screen) {
        width = desktop.width;
        height = desktop.height;
    } else {
        contents_bounds(&width, &height);
    }
    uint64_t frames = (flags & WM_FLAG_FLIP) ? 2 : 1;
    uint64_t wanted = (uint64_t)width * (uint64_t)height * frames;
    /* What the window gives up, and what it keeps beside the new buffer. */
    uint64_t mine = 0, kept = 0;
    if (replacing != NULL && replacing->client != NULL) {
        /*
         * The new buffer is made while the shown one is still mapped (it
         * goes only when the program presents into the new one), so the
         * window holds both at once. A resize already on its way becomes
         * the shown buffer first (request_buffer sends one at a time), so
         * the larger of the two is what stays beside the new one.
         */
        uint64_t shown = replacing->shown_memory != NULL
            ? (uint64_t)replacing->shown.width * (uint64_t)replacing->shown.height * frames : 0;
        uint64_t next = replacing->next_memory != NULL
            ? (uint64_t)replacing->next.width * (uint64_t)replacing->next.height * frames : 0;
        /* No bigger than it is: always allowed, even over a budget (the
         * person maximized it); what it holds only goes down after. */
        if (wanted <= shown)
            return BUDGET_FITS;
        mine = window_pixels(replacing);
        kept = shown > next ? shown : next;
    }
    uint64_t used = client_window_pixels(c);
    used = (used > mine ? used - mine : 0) + kept;
    if (used + wanted > window_budget_pixels())
        return BUDGET_PROGRAM;
    if (system_client(c))
        return BUDGET_FITS;
    uint64_t account = account_window_pixels(c->uid);
    account = (account > mine ? account - mine : 0) + kept;
    if (account + wanted > account_budget_pixels())
        return BUDGET_ACCOUNT;
    return BUDGET_FITS;
}

bool window_slot_free(const struct client *c)
{
    int used = 0;
    for (int i = 0; i < MAX_WINDOWS; i++)
        used += windows[i].used;
    return used < (system_client(c) ? MAX_WINDOWS : MAX_WINDOWS - WINDOWS_RESERVED);
}

static struct gfx_rect fit_into(struct gfx_rect f, struct gfx_rect work);

struct window *window_new(struct client *c, const char *title, int32_t width, int32_t height,
                          uint32_t flags, const char *icon)
{
    if (stack_count >= MAX_WINDOWS || !window_slot_free(c))
        return NULL;
    struct window *w = NULL;
    for (int i = 0; i < MAX_WINDOWS && w == NULL; i++)
        if (!windows[i].used)
            w = &windows[i];
    if (w == NULL)
        return NULL;
    memset(w, 0, sizeof *w);
    w->used = true;
    w->id = next_window_id++;
    if (next_window_id == 0)
        next_window_id = 1;
    w->client = c;
    if (c != NULL)
        c->windows++;                   /* window_destroy takes it back */
    /* Two frames only for a program's window (the desktop's own draw
     * into their surfaces directly). */
    w->flags = flags & (c != NULL ? WM_FLAGS_ALL : WM_FLAG_RESIZABLE);
    w->app = c != NULL ? app_of_process(c->pid) : -1;
    copy_title(w->title, title);
    /* The program's icon if it named one; else its catalog icon. */
    if (icon != NULL && icon[0] != '\0')
        w->icon = icon_get(icon);
    else
        w->icon = icon_get(w->app >= 0 ? apps[w->app].icon : "app");

    /* Never bigger than the screen allows. */
    contents_bounds(&width, &height);

    /* Where: dialogs in the middle; others cascade from the top left. */
    struct gfx_rect f = frame_around(w, 0, 0, width, height);
    if (c == NULL) {
        f.x = (desktop.width - f.w) / 2;
        f.y = desktop.work.y + (desktop.work.h - f.h) / 3;
    } else {
        f.x = 60 + cascade * 28;
        f.y = desktop.work.y + 30 + cascade * 28;
        if (f.x + f.w > desktop.width || f.y + f.h > desktop.work.y + desktop.work.h) {
            cascade = 0;
            f.x = (desktop.width - f.w) / 2;
            f.y = desktop.work.y + (desktop.work.h - f.h) / 2;
        } else {
            cascade = (cascade + 1) % 8;
        }
    }
    if (f.x < 0) f.x = 0;
    if (f.y < 0) f.y = 0;
    w->frame = f;
    w->restore = f;
    /* Where this program's window of this title last closed (K193) -
     * not the file chooser's (placed over its program, main.c) nor a
     * no-focus one's (the on-screen keyboard keeps its own place). */
    struct gfx_rect kept = frame_around(w, 0, 0, width, height);
    bool maximized = false;
    if (c != NULL && !(w->flags & WM_FLAG_NO_FOCUS) && !portal_is_portal(c->pid) &&
        window_place_recall(c, w->title, work_area(), &kept, &maximized)) {
        if (maximized && has_maximize(w)) {
            w->maximized = true;
            w->restore = kept;
            w->frame = work_area();
        } else {
            if (maximized) {                /* not resizable now: the size asked */
                struct gfx_rect asked = frame_around(w, kept.x, kept.y, width, height);
                kept = fit_into(asked, work_area());
            }
            w->frame = kept;
            w->restore = kept;
        }
    }
    return w;
}

/* ---------------------------------------------------- places back -- */

/* Fit f into `work`: moved so that all of it shows; resized only where
 * it is bigger than the work area. */
static struct gfx_rect fit_into(struct gfx_rect f, struct gfx_rect work)
{
    if (f.w > work.w) f.w = work.w;
    if (f.h > work.h) f.h = work.h;
    if (f.x + f.w > work.x + work.w) f.x = work.x + work.w - f.w;
    if (f.y + f.h > work.y + work.h) f.y = work.y + work.h - f.h;
    if (f.x < work.x) f.x = work.x;
    if (f.y < work.y) f.y = work.y;
    return f;
}

void window_place_keep(struct client *c, const struct window *w, uint64_t now)
{
    if (c == NULL || w == NULL || w->docked || w->title[0] == '\0')
        return;
    /* Its own frame, or the one maximize, a snap or the whole screen
     * goes back to. */
    struct gfx_rect f = w->fullscreen ? w->fs_restore : w->frame;
    if (w->maximized || w->snapped)
        f = w->restore;
    if (f.w <= 0 || f.h <= 0)
        return;
    struct window_place *slot = NULL;
    for (int i = 0; i < WINDOW_PLACES && slot == NULL; i++)
        if (c->places[i].used && strcmp(c->places[i].title, w->title) == 0)
            slot = &c->places[i];
    for (int i = 0; i < WINDOW_PLACES && slot == NULL; i++)
        if (!c->places[i].used)
            slot = &c->places[i];
    if (slot == NULL) {                     /* all taken: the oldest goes */
        slot = &c->places[0];
        for (int i = 1; i < WINDOW_PLACES; i++)
            if (c->places[i].when < slot->when)
                slot = &c->places[i];
    }
    slot->used = true;
    strlcpy(slot->title, w->title, sizeof slot->title);
    slot->frame = f;
    slot->maximized = w->maximized;
    slot->when = now;
}

bool window_place_recall(const struct client *c, const char *title, struct gfx_rect work,
                         struct gfx_rect *frame, bool *maximized)
{
    if (c == NULL || title == NULL || frame == NULL || maximized == NULL || work.w <= 0 ||
        work.h <= 0)
        return false;
    for (int i = 0; i < WINDOW_PLACES; i++) {
        const struct window_place *p = &c->places[i];
        if (!p->used || strcmp(p->title, title) != 0)
            continue;
        /* Maximized: the place and size it restores to; else its place
         * at the size asked now. */
        struct gfx_rect f = p->maximized ? p->frame : *frame;
        f.x = p->frame.x;
        f.y = p->frame.y;
        *frame = fit_into(f, work);
        *maximized = p->maximized;
        return true;
    }
    return false;
}

int window_show_new(struct window *w, uint32_t request)
{
    if (w->client != NULL) {
        /* Its first buffer, sent with the answer to WM_CREATE. */
        struct gfx_rect c = window_content(w);
        int handle = make_buffer(c.w, c.h, frames_of(w), &w->shown, &w->shown_memory);
        if (handle < 0)
            return handle;
        w->shown_serial = ++w->serials;
        struct wm_ev_created m = { { WM_EV_CREATED, w->id }, request, c.w, c.h,
                                   w->shown_serial, (uint32_t)c.w };
        client_send(w->client, &m, sizeof m, handle);
    }
    stack[stack_count++] = w;
    winlist_changed(w, WM_CHANGE_CREATED);
    window_activate(w);
    window_damage(w);
    bar_changed();
    return 0;
}

static void tell_front(const struct window *w);    /* K835, below */

void window_destroy(struct window *w)
{
    if (w == NULL || !w->used)
        return;
    klook_window_gone(w);
    window_damage(w);
    dnd_window_gone(w);                     /* a drag from it, or over it */
    winlist_changed(w, WM_CHANGE_CLOSED);   /* while its entry can still be read */
    int at = -1;
    for (int i = 0; i < stack_count; i++)
        if (stack[i] == w)
            at = i;
    if (at >= 0) {
        for (int i = at; i + 1 < stack_count; i++)
            stack[i] = stack[i + 1];
        stack_count--;
        window_place_keep(w->client, w, desktop.now);  /* it was shown (K193) */
    }
    vkeys_window_gone(w);                   /* the dock given back, keys let go */
    if (w->client == NULL) {
        gfx_surface_free(&w->shown);
    } else {
        memory_unmap(w->shown_memory);
        if (w->next_memory != NULL)
            memory_unmap(w->next_memory);
        w->client->windows--;
    }
    if (drag.w == w) {
        if (!gfx_rect_empty(drag.snap))
            damage(drag.snap);
        memset(&drag, 0, sizeof drag);
    }
    if (hover.w == w)
        hover.w = NULL;
    if (pointer_window == w)
        pointer_window = NULL;
    if (last_title_window == w)
        last_title_window = NULL;
    bool was_focused = focused == w;
    if (was_focused)
        focused = NULL;
    memset(w, 0, sizeof *w);
    /* Focus goes to the top window that is still showing (never to a
     * no-focus one: the on-screen keyboard). */
    if (was_focused)
        for (int i = stack_count - 1; i >= 0; i--)
            if (!stack[i]->minimized && !(stack[i]->flags & WM_FLAG_NO_FOCUS)) {
                window_activate(stack[i]);
                break;
            }
    if (focused == NULL)
        tell_front(NULL);               /* nothing in front now (K835) */
    bar_changed();
}

/* ---------------------------------------------------------- states -- */

/*
 * K835: tell the kernel which program the person is using, so it is the
 * last one ended when RAM runs out (abi/process.h MEMORY BANDS). Only
 * the screen's owner may say it (the desktop keeps owning it under the
 * secure screen). If the kernel refuses - the screen was taken back -
 * nothing is remembered, so the next change tries again. Sent only when
 * it changes.
 */
static void tell_front(const struct window *w)
{
    static int64_t told = -1;
    int64_t pid = w != NULL && w->client != NULL ? w->client->pid : 0;
    if (pid == told)
        return;
    if (syscall2(SYS_PROCESS, PROCESS_SET_FRONT, pid) == 0)
        told = pid;
}

static void set_focus(struct window *w)
{
    if (focused == w)
        return;
    if (focused != NULL) {
        send_state(focused, WM_EV_FOCUS, false);
        window_damage(focused);
    }
    focused = w;
    tell_front(w);
    if (w != NULL) {
        send_state(w, WM_EV_FOCUS, true);
        window_damage(w);
        winlist_changed(w, WM_CHANGE_ACTIVATED);
    }
}

bool window_contains(const struct window *w, int32_t x, int32_t y)
{
    return !w->minimized && gfx_rect_contains(hit_rect(w), x, y);
}

/* K784: the docked on-screen keyboard stays above every other window,
 * as the strip it lives in is the screen's and not a window's to cover.
 * The slot a raised `w` belongs in: the top for a docked window; for any
 * other, just under the docked ones above it (they are kept at the top). */
static int top_slot(const struct window *w)
{
    int to = stack_count - 1;
    if (w->docked)
        return to;
    for (int i = stack_count - 1; i >= 0 && (stack[i]->docked || stack[i] == w); i--)
        if (stack[i] != w)
            to--;
    return to < 0 ? 0 : to;
}

void window_activate(struct window *w)
{
    /* While the root dialog is up, it is the one window that may be
     * active (K484): any other activation - a new window, the taskbar,
     * Alt+Tab, a program's own request - goes to it instead. */
    struct window *root = portal_root_window();
    if (root != NULL)
        w = root;
    /* A WM_FLAG_NO_FOCUS window (the on-screen keyboard, vkeys.c) is
     * raised and shown, but the keys stay where they are: clicking it
     * types into the window one is working in. */
    bool takes_keys = !(w->flags & WM_FLAG_NO_FOCUS);
    /* Already the visible, topmost, focused window (the usual case for a
     * click inside the window one is working in): nothing changes, so
     * nothing - the taskbar especially - needs repainting. */
    if (!w->minimized && (focused == w || !takes_keys) && stack_count > 0 &&
        stack[top_slot(w)] == w)
        return;
    bool restored = w->minimized;
    if (w->minimized) {
        w->minimized = false;
        send_state(w, WM_EV_VISIBLE, true);
        window_damage(w);
    }
    if (restored)
        winlist_changed(w, WM_CHANGE_RESTORED);
    /* To the top of the stack. */
    int at = -1;
    for (int i = 0; i < stack_count; i++)
        if (stack[i] == w)
            at = i;
    int to = top_slot(w);
    if (at >= 0 && at != to) {
        if (at < to)
            for (int i = at; i < to; i++)
                stack[i] = stack[i + 1];
        else                            /* a new window above the dock */
            for (int i = at; i > to; i--)
                stack[i] = stack[i - 1];
        stack[to] = w;
        window_damage(w);
    }
    if (takes_keys)
        set_focus(w);
    bar_changed();
}

void windows_focus_desktop(void)
{
    if (focused != NULL) {
        set_focus(NULL);
        bar_changed();
    }
}

struct window *windows_content_press(void)
{
    return drag.kind == DRAG_CONTENT ? drag.w : NULL;
}

bool windows_move_start(struct window *w)
{
    if (w == NULL || drag.kind != DRAG_CONTENT || drag.w != w || w->fullscreen || w->docked ||
        !(desktop.buttons & BUTTON_LEFT))
        return false;
    /* The window's part of the drag ends here: it gets the release. */
    struct input_event up;
    memset(&up, 0, sizeof up);
    up.type = INPUT_EVENT_POINTER;
    up.time_ms = desktop.now;
    up.modifiers = desktop.modifiers;
    up.changed = desktop.buttons;
    up.buttons = 0;
    up.x = desktop.pointer_x;
    up.y = desktop.pointer_y;
    window_send_pointer(w, &up);
    /* From the press: the window catches up with the pointer. */
    drag.kind = DRAG_MOVE;
    drag.part = PART_TITLE;
    drag.moved = false;
    return true;
}

void windows_content_press_end(void)
{
    if (drag.kind == DRAG_CONTENT)
        memset(&drag, 0, sizeof drag);
}

void window_minimize(struct window *w)
{
    if (w->minimized || !has_minimize(w))
        return;
    window_damage(w);
    w->minimized = true;
    send_state(w, WM_EV_VISIBLE, false);
    winlist_changed(w, WM_CHANGE_MINIMIZED);
    if (focused == w) {
        struct window *next = NULL;
        for (int i = stack_count - 1; i >= 0 && next == NULL; i--)
            if (!stack[i]->minimized && !(stack[i]->flags & WM_FLAG_NO_FOCUS))
                next = stack[i];
        set_focus(next);
    }
    bar_changed();
}

void window_set_frame(struct window *w, struct gfx_rect frame)
{
    if (frame.x == w->frame.x && frame.y == w->frame.y && frame.w == w->frame.w &&
        frame.h == w->frame.h)
        return;
    window_damage(w);
    w->frame = frame;
    window_damage(w);
    request_buffer(w);
}

/* Kovalen Look took the title bar away, or gave it back (klook.c): the
 * contents are a new size, though the frame isn't. */
void window_look_changed(struct window *w)
{
    window_damage(w);
    request_buffer(w);
}

void windows_begin_move(struct window *w, int32_t x, int32_t y)
{
    if (w == NULL || drag.kind != DRAG_NONE)
        return;
    memset(&drag, 0, sizeof drag);
    drag.kind = DRAG_MOVE;
    drag.w = w;
    drag.part = PART_TITLE;
    drag.start_x = x;
    drag.start_y = y;
    drag.start_frame = w->frame;
}

/* The layout changed (layout.c): the frames have new borders and title
 * bars, and the work area moved. `contents` holds each window's contents
 * rectangle (stack order) from before: they keep their size and place;
 * maximized and snapped windows fill their part of the new work area. */
void windows_refit(const struct gfx_rect *contents)
{
    struct gfx_rect area = desktop.work;
    for (int i = 0; i < stack_count; i++) {
        struct window *w = stack[i];
        struct gfx_rect f;
        if (w->fullscreen) {
            f = gfx_rect_make(0, 0, desktop.width, desktop.height);
        } else if (w->docked) {
            f = vkeys_dock_rect(layout_base_work());   /* the strip under the work area */
        } else if (w->maximized) {
            f = area;
        } else if (w->snapped) {
            f = w->frame;
            f.y = area.y;
            f.h = area.h;
        } else {
            struct gfx_rect c = contents[i];
            f = frame_around(w, c.x - side_size(w), c.y - top_size(w), c.w, c.h);
            if (f.y < area.y)
                f.y = area.y;
            if (f.y > area.y + area.h - 24)
                f.y = area.y + area.h - 24;
        }
        if (w->restore.y < area.y)
            w->restore.y = area.y;
        window_damage(w);
        window_set_frame(w, f);
        window_damage(w);
    }
}

void window_toggle_maximize(struct window *w)
{
    if (!has_maximize(w) || w->fullscreen || w->docked)
        return;
    if (w->maximized) {
        w->maximized = false;
        window_set_frame(w, w->restore);
    } else {
        if (!w->snapped)
            w->restore = w->frame;
        w->snapped = false;
        w->maximized = true;
        window_set_frame(w, work_area());
    }
    window_damage(w);           /* the decorations changed even if the size didn't */
    winlist_changed(w, w->maximized ? WM_CHANGE_MAXIMIZED : WM_CHANGE_UNMAXIMIZED);
    window_activate(w);
}

/* Aero Snap: fill the left or right half of the screen. */
static void snap_to(struct window *w, struct gfx_rect area)
{
    if (!w->maximized && !w->snapped)
        w->restore = drag.start_frame;
    w->maximized = false;
    w->snapped = true;
    window_set_frame(w, area);
}

void window_ask_close(struct window *w)
{
    if (w->client == NULL) {
        if (w->ops != NULL && w->ops->close != NULL)
            w->ops->close(w);
        else
            window_destroy(w);
        return;
    }
    /* Asked before and it didn't listen: end it. Our own child: stop the
     * process (its windows go when it disconnects). Someone else's: we
     * can't stop it, but we can stop showing its windows. */
    if (w->close_asked_at != 0 && desktop.now - w->close_asked_at >= CLOSE_GRACE_MS) {
        if (kill(w->client->pid) != 0)
            window_destroy(w);
        return;
    }
    if (w->close_asked_at == 0)
        w->close_asked_at = desktop.now;
    struct wm_header m = { WM_EV_CLOSE, w->id };
    client_send(w->client, &m, sizeof m, -1);
}

void window_request_close(struct window *w)
{
    if (w->client == NULL) {
        window_ask_close(w);    /* our own dialog: closing it is all there is */
        return;
    }
    struct wm_header m = { WM_EV_CLOSE, w->id };
    client_send(w->client, &m, sizeof m, -1);
}

void window_restore(struct window *w)
{
    if (!w->minimized)
        return;
    w->minimized = false;
    send_state(w, WM_EV_VISIBLE, true);
    window_damage(w);
    winlist_changed(w, WM_CHANGE_RESTORED);
    /* Nothing had the focus (everything was minimized): it takes it -
     * unless it never takes the keys (WM_FLAG_NO_FOCUS). */
    if (window_active() == NULL && !(w->flags & WM_FLAG_NO_FOCUS))
        set_focus(w);
    bar_changed();
}

/*
 * FULL SCREEN (wm/protocol.h, WM_FULLSCREEN)
 *
 * The frame becomes the screen and has no parts: top_size and side_size
 * are 0, so the contents are the whole of it, and window_draw draws only
 * them. While such a window is the topmost one shown, the bar is neither
 * drawn nor clicked (layout.c asks windows_bar_hidden); compose.c's
 * covered-window shortcut then makes each of its frames a copy of its
 * pixels and nothing else. maximized/snapped are left alone, so leaving
 * goes back to exactly what it was.
 */
void window_set_fullscreen(struct window *w, bool on)
{
    if (w->client == NULL || !resizable(w) || w->fullscreen == on || w->docked)
        return;
    window_damage(w);
    if (on) {
        w->fs_restore = w->frame;
        w->fullscreen = true;
        window_set_frame(w, gfx_rect_make(0, 0, desktop.width, desktop.height));
    } else {
        w->fullscreen = false;
        window_set_frame(w, w->maximized ? work_area() : w->fs_restore);
    }
    damage(bar_rect());         /* hidden, or back */
    window_damage(w);           /* the decorations went or came back */
    winlist_changed(w, WM_CHANGE_FULLSCREEN);
    window_activate(w);
}

void window_set_content_size(struct window *w, int32_t width, int32_t height)
{
    if (w->client == NULL || w->maximized || w->snapped || w->fullscreen || w->docked)
        return;
    /* The same bounds as a new window (window_new). */
    contents_bounds(&width, &height);
    struct gfx_rect f = frame_around(w, w->frame.x, w->frame.y, width, height);
    /* Keep it on the screen: move it left or up if it now runs off. */
    if (f.x + f.w > desktop.width)
        f.x = desktop.width - f.w;
    if (f.y + f.h > desktop.work.y + desktop.work.h)
        f.y = desktop.work.y + desktop.work.h - f.h;
    if (f.x < 0)
        f.x = 0;
    if (f.y < desktop.work.y)
        f.y = desktop.work.y;
    window_set_frame(w, f);
    w->restore = f;
}

bool windows_bar_hidden(void)
{
    for (int i = stack_count - 1; i >= 0; i--)
        if (!stack[i]->minimized)
            return stack[i]->fullscreen;
    return false;
}

void window_set_title(struct window *w, const char *title)
{
    copy_title(w->title, title);
    damage(gfx_rect_make(w->frame.x, w->frame.y, w->frame.w, top_size(w)));
    winlist_changed(w, WM_CHANGE_TITLE);
    bar_changed();
}

void windows_show_desktop(void)
{
    bool any_shown = false;
    for (int i = 0; i < stack_count; i++)
        if (!stack[i]->minimized && has_minimize(stack[i]))
            any_shown = true;
    if (any_shown) {
        shown_before_count = 0;
        for (int i = 0; i < stack_count; i++)
            if (!stack[i]->minimized && has_minimize(stack[i])) {
                shown_before[shown_before_count++] = stack[i]->id;
                window_minimize(stack[i]);
            }
    } else {
        for (int i = 0; i < shown_before_count; i++) {
            struct window *w = window_find(shown_before[i]);
            if (w != NULL)
                window_activate(w);
        }
        shown_before_count = 0;
    }
}

/* Called now and then (main loop): windows that ignored "please close"
 * get "(Not Responding)" in their title. */
uint64_t windows_tick(void)
{
    uint64_t next = UINT64_MAX;
    for (int i = 0; i < stack_count; i++) {
        struct window *w = stack[i];
        if (w->close_asked_at == 0)
            continue;
        uint64_t age = desktop.now - w->close_asked_at;
        if (age >= CLOSE_GRACE_MS) {
            /* Redraw once, to show "(Not Responding)" - not on every pass
             * of the main loop (each mouse move would repaint the whole
             * window, forever). */
            if (!w->hung_drawn) {
                w->hung_drawn = true;
                window_damage(w);
            }
        } else if (CLOSE_GRACE_MS - age < next) {
            next = CLOSE_GRACE_MS - age;
        }
    }
    return next;
}

/* -------------------------------------------------------------- drawing -- */

static void draw_caption_glyph(struct gfx_surface *s, struct gfx_rect r, enum frame_part part,
                               bool maximized)
{
    float cx = (float)r.x + (float)r.w / 2.0f, cy = (float)r.y + (float)r.h / 2.0f;
    uint32_t dark = gfx_rgba(0, 0, 0, 0xC0), white = gfx_rgb(255, 255, 255);
    if (part == PART_CLOSE) {
        float d = 4.0f;
        gfx_draw_line_smooth(s, cx - d, cy - d, cx + d, cy + d, 4.2f, dark);
        gfx_draw_line_smooth(s, cx - d, cy + d, cx + d, cy - d, 4.2f, dark);
        gfx_draw_line_smooth(s, cx - d, cy - d, cx + d, cy + d, 2.2f, white);
        gfx_draw_line_smooth(s, cx - d, cy + d, cx + d, cy - d, 2.2f, white);
        return;
    }
    int32_t x = (int32_t)cx, y = (int32_t)cy;
    if (part == PART_MINIMIZE) {
        struct gfx_rect bar = gfx_rect_make(x - 5, y + 2, 10, 3);
        gfx_fill_rect(s, gfx_rect_make(bar.x - 1, bar.y - 1, bar.w + 2, bar.h + 2), dark);
        gfx_fill_rect(s, bar, white);
        return;
    }
    if (!maximized) {
        struct gfx_rect box = gfx_rect_make(x - 5, y - 4, 11, 9);
        /* Maximize: one box with a thick top (its title bar), outlined
         * in dark so it shows on light and dark glass alike. */
        gfx_draw_rect(s, gfx_rect_make(box.x - 1, box.y - 1, box.w + 2, box.h + 2), 1, dark);
        gfx_draw_rect(s, box, 1, white);
        gfx_draw_rect(s, gfx_rect_make(box.x + 1, box.y + 1, box.w - 2, 2), 1, white);
    } else {
        /* Restore: two overlapping boxes. */
        struct gfx_rect back = gfx_rect_make(x - 2, y - 6, 9, 7);
        struct gfx_rect front = gfx_rect_make(x - 6, y - 2, 9, 7);
        gfx_draw_rect(s, gfx_rect_make(back.x - 1, back.y - 1, back.w + 2, back.h + 2), 1, dark);
        gfx_draw_rect(s, back, 1, white);
        gfx_fill_rect(s, gfx_rect_make(front.x - 1, front.y - 1, front.w + 2, front.h + 2), dark);
        gfx_fill_rect(s, gfx_rect_inset(front, -1), gfx_rgba(0x7E, 0xA6, 0xD6, 0xFF));
        gfx_draw_rect(s, front, 1, white);
        gfx_draw_hline(s, front.x, front.y + 1, front.w, white);
    }
}

static void draw_caption_button(struct gfx_surface *s, const struct window *w,
                                enum frame_part part, bool active)
{
    struct gfx_rect r = button_rect(w, part);
    if (gfx_rect_empty(r))
        return;
    bool hot = hover.w == w && hover.part == part;
    bool pressed = drag.kind == DRAG_BUTTON && drag.w == w && drag.part == part && hot;
    uint32_t top, bottom;
    if (part == PART_CLOSE && (active || hot)) {
        top = pressed ? gfx_rgb(0xB0, 0x40, 0x30) : hot ? gfx_rgb(0xF4, 0xA8, 0x98)
                                                        : gfx_rgb(0xE3, 0x9C, 0x8D);
        bottom = pressed ? gfx_rgb(0x88, 0x18, 0x08) : hot ? gfx_rgb(0xE0, 0x3C, 0x1E)
                                                           : gfx_rgb(0xC1, 0x41, 0x28);
    } else if (pressed) {
        top = gfx_rgba(0x60, 0x90, 0xC0, 0xF0);
        bottom = gfx_rgba(0x20, 0x50, 0x80, 0xF0);
    } else if (hot) {
        top = gfx_rgba(0xC8, 0xE8, 0xFF, 0xF0);
        bottom = gfx_rgba(0x48, 0x98, 0xD8, 0xF0);
    } else {
        top = gfx_rgba(255, 255, 255, active ? 0x70 : 0x50);
        bottom = gfx_rgba(0xA0, 0xB8, 0xD0, active ? 0x60 : 0x40);
    }
    fill_round_gradient(s, r, 3, top, bottom);
    gfx_draw_round_rect(s, gfx_rect_inset(r, -1), 2, 1, gfx_rgba(255, 255, 255, 0x70));
    gfx_draw_round_rect(s, r, 3, 1, gfx_rgba(0x10, 0x20, 0x40, active ? 0xB0 : 0x70));
    draw_caption_glyph(s, r, part, w->maximized);
}

/* --- the flat (Pantheon) frame --- */

static void draw_flat_button(struct gfx_surface *s, const struct window *w, enum frame_part part,
                             bool active)
{
    struct gfx_rect r = button_rect(w, part);
    if (gfx_rect_empty(r))
        return;
    bool hot = hover.w == w && hover.part == part;
    bool pressed = drag.kind == DRAG_BUTTON && drag.w == w && drag.part == part && hot;
    float cx = (float)r.x + (float)r.w / 2.0f, cy = (float)r.y + (float)r.h / 2.0f;
    if (hot && part == PART_CLOSE)
        gfx_fill_circle(s, cx, cy, 11.0f, pressed ? gfx_rgb(0xA0, 0x28, 0x1C)
                                                  : gfx_rgb(0xD8, 0x3B, 0x2B));
    else if (hot)
        gfx_fill_circle(s, cx, cy, 11.0f,
                        shell_state_face(shell_state_of(true, pressed), pressed ? 0x3A : 0x22));
    /* The glyph: a soft white on dark (as before), the theme's text on
     * a light one; white on the red close. */
    uint32_t c = look.dark ? (active || hot ? gfx_rgb(0xEC, 0xEC, 0xEC) : gfx_rgb(0x8A, 0x8A, 0x8A))
               : hot && part == PART_CLOSE ? gfx_rgb(0xFF, 0xFF, 0xFF)
               : active || hot ? look.text : look.text_3;
    window_flat_glyph(s, cx, cy, part, w->maximized, c);
}

void window_flat_glyph(struct gfx_surface *s, float cx, float cy, enum frame_part part,
                       bool maximized, uint32_t c)
{
    const float wd = 1.6f;
    if (part == PART_CLOSE) {
        float d = 4.5f;
        gfx_draw_line_smooth(s, cx - d, cy - d, cx + d, cy + d, wd, c);
        gfx_draw_line_smooth(s, cx - d, cy + d, cx + d, cy - d, wd, c);
    } else if (part == PART_MINIMIZE) {
        gfx_draw_line_smooth(s, cx - 5.0f, cy + 0.5f, cx + 5.0f, cy + 0.5f, wd, c);
    } else if (!maximized) {
        /* Maximize: a diagonal with arrow heads at both ends, pointing out. */
        float d = 5.0f, a = 3.5f;
        gfx_draw_line_smooth(s, cx - d, cy + d, cx + d, cy - d, wd, c);
        gfx_draw_line_smooth(s, cx + d, cy - d, cx + d - a, cy - d, wd, c);
        gfx_draw_line_smooth(s, cx + d, cy - d, cx + d, cy - d + a, wd, c);
        gfx_draw_line_smooth(s, cx - d, cy + d, cx - d + a, cy + d, wd, c);
        gfx_draw_line_smooth(s, cx - d, cy + d, cx - d, cy + d - a, wd, c);
    } else {
        /* Restore: two arrows pointing in, to the middle. */
        float o = 5.5f, i = 1.5f, a = 3.5f;
        gfx_draw_line_smooth(s, cx + o, cy - o, cx + i, cy - i, wd, c);
        gfx_draw_line_smooth(s, cx + i, cy - i, cx + i, cy - i - a, wd, c);
        gfx_draw_line_smooth(s, cx + i, cy - i, cx + i + a, cy - i, wd, c);
        gfx_draw_line_smooth(s, cx - o, cy + o, cx - i, cy + i, wd, c);
        gfx_draw_line_smooth(s, cx - i, cy + i, cx - i, cy + i + a, wd, c);
        gfx_draw_line_smooth(s, cx - i, cy + i, cx - i - a, cy + i, wd, c);
    }
}

/* The system mark (portal.c): an accent line along the top of the frame
 * and a "System" badge where the title starts (at x, if it fits before
 * `limit`). Only the desktop draws a window's header, so a program can't
 * put this on its own window. The look is the owner's choice (option A,
 * 21 December 2026; docs/TOOLKIT.md section 9). Returns where the title
 * goes now. */
static int32_t draw_system_mark(struct gfx_surface *s, struct gfx_rect f, int32_t radius,
                                int32_t title_h, bool active, struct gfx_rect saved,
                                int32_t x, int32_t limit)
{
    struct gfx_rect top = gfx_rect_intersect(saved, gfx_rect_make(f.x, f.y, f.w, 3));
    gfx_set_clip(s, top);
    gfx_fill_round_rect(s, f, radius, ACCENT);
    gfx_set_clip(s, saved);
    static const char badge_text[] = "System";
    int32_t bw = gfx_text_width(desktop.font_bold, badge_text) + 16;
    int32_t bh = title_h - 12 > 14 ? title_h - 12 : 14;
    struct gfx_rect badge = gfx_rect_make(x, f.y + (title_h - bh) / 2, bw, bh);
    if (badge.x + badge.w >= limit)
        return x;
    gfx_fill_round_rect(s, badge, bh / 2, active ? look.accent : gfx_rgb(0x3A, 0x4A, 0x5C));
    gfx_draw_text_in(s, desktop.font_bold, badge, badge_text, GFX_ALIGN_CENTER,
                     gfx_rgb(0xFF, 0xFF, 0xFF));
    return badge.x + badge.w + 8;
}

static void draw_flat_frame(struct gfx_surface *s, const struct window *w, bool active)
{
    struct gfx_rect f = w->frame;
    int32_t radius = w->maximized ? 0 : FLAT_RADIUS;
    struct gfx_rect content = window_content(w);

    /* A big, soft shadow: windows float over the wallpaper. */
    if (!w->maximized) {
        struct gfx_rect sh = f;
        sh.y += SHADOW_OFFSET;
        gfx_draw_shadow(s, sh, radius, SHADOW_BLUR,
                        active ? look.window_shadow : look.window_shadow_away);
    }
    /* The header bar (and the 1-pixel sides), where the contents don't
     * cover them: one flat colour, a touch lighter when active. */
    uint32_t bar = active ? look.title_bar : look.title_bar_away;
    struct gfx_rect saved = s->clip;
    struct gfx_rect strips[4] = {
        gfx_rect_make(f.x, f.y, f.w, content.y - f.y),
        gfx_rect_make(f.x, content.y, content.x - f.x, content.h),
        gfx_rect_make(content.x + content.w, content.y, f.x + f.w - content.x - content.w,
                      content.h),
        gfx_rect_make(f.x, content.y + content.h, f.w, f.y + f.h - content.y - content.h),
    };
    for (int i = 0; i < 4; i++) {
        struct gfx_rect clip = gfx_rect_intersect(saved, strips[i]);
        if (gfx_rect_empty(clip))
            continue;
        gfx_set_clip(s, clip);
        gfx_fill_round_rect(s, f, radius, bar);
    }
    gfx_set_clip(s, saved);
    /* A faint light line along the top, the edge, a line under the bar. */
    if (look.dark && !look.high_contrast)   /* (a light bar needs no shine; high
                                               contrast has none) */
        gfx_draw_hline(s, f.x + radius, f.y + 1, f.w - 2 * radius,
                       shell_tint(active ? 0x1C : 0x10));
    if (!w->maximized)
        gfx_draw_round_rect(s, f, radius, 1, active ? look.window_edge : look.window_edge_away);
    gfx_draw_hline(s, content.x, content.y - 1, content.w, look.toolbar_line);

    /* The title, bold and centred (in the room between the buttons). */
    int32_t title_h = top_size(w);
    int32_t lo = f.x + 10, hi = f.x + f.w - 10;
    static const enum frame_part parts[] = { PART_CLOSE, PART_MINIMIZE, PART_MAXIMIZE };
    for (int i = 0; i < 3; i++) {
        struct gfx_rect b = button_rect(w, parts[i]);
        if (gfx_rect_empty(b))
            continue;
        if (b.x - 8 < hi)
            hi = b.x - 8;
    }
    if (w->system)
        lo = draw_system_mark(s, f, radius, title_h, active, saved, lo, hi);
    char title[WM_TITLE_MAX + 20];
    bool hung = w->close_asked_at != 0 && desktop.now - w->close_asked_at >= CLOSE_GRACE_MS;
    snprintf(title, sizeof title, "%s%s", w->title, hung ? " (Not Responding)" : "");
    int32_t tw = gfx_text_width(desktop.font_bold, title);
    int32_t x = f.x + (f.w - tw) / 2;
    if (x + tw > hi)
        x = hi - tw;
    if (x < lo)
        x = lo;
    if (hi - x > 0)
        gfx_draw_text_in(s, desktop.font_bold, gfx_rect_make(x, f.y, hi - x, title_h), title,
                         GFX_ALIGN_LEFT, active ? FLAT_TEXT : look.text_3);
    for (int i = 0; i < 3; i++)
        draw_flat_button(s, w, parts[i], active);
}

/* The program's picture, in the contents rectangle. */
static void draw_contents(struct gfx_surface *s, const struct window *w, struct gfx_rect content)
{
    struct gfx_rect shown = gfx_rect_make(content.x, content.y, w->shown.width, w->shown.height);
    shown = gfx_rect_intersect(shown, content);
    if (w->shown.pixels != NULL && !gfx_rect_empty(shown))
        gfx_blit(s, shown.x, shown.y, &w->shown,
                 gfx_rect_make(0, 0, shown.w, shown.h));
    /* During a resize the old buffer may be smaller than the window. */
    if (shown.w < content.w)
        gfx_fill_rect(s, gfx_rect_make(content.x + shown.w, content.y, content.w - shown.w,
                                       content.h), WINDOW_BACKGROUND);
    if (shown.h < content.h)
        gfx_fill_rect(s, gfx_rect_make(content.x, content.y + shown.h, shown.w,
                                       content.h - shown.h), WINDOW_BACKGROUND);
}

void window_draw(struct gfx_surface *s, const struct window *w)
{
    if (w->minimized)
        return;
    if (gfx_rect_empty(gfx_rect_intersect(window_bounds(w), s->clip)))
        return;                         /* nothing of it in this repaint */
    if (w->bare) {
        /* Its own edge: a shadow under each part, then the contents
         * blended (the corners and gaps are see-through). */
        bool active = w == window_active();
        for (int i = 0; i < w->bare_part_count && i < 2; i++) {
            struct gfx_rect sh = w->bare_parts[i];
            sh.x += w->frame.x;
            sh.y += w->frame.y + SHADOW_OFFSET;
            gfx_draw_shadow(s, sh, w->bare_radius, SHADOW_BLUR,
                            gfx_rgba(0, 0, 0, active ? 0x90 : 0x58));
        }
        if (w->shown.pixels != NULL)
            gfx_blend(s, w->frame.x, w->frame.y, &w->shown,
                      gfx_rect_intersect(gfx_surface_rect(&w->shown),
                                         gfx_rect_make(0, 0, w->frame.w, w->frame.h)), 255);
        return;
    }
    if (frameless(w)) {
        draw_contents(s, w, w->frame);  /* nothing round it */
        return;
    }
    bool active = w == window_active();
    if (flat()) {
        draw_flat_frame(s, w, active);
        draw_contents(s, w, window_content(w));
        return;
    }
    struct gfx_rect f = w->frame;
    int32_t radius = w->maximized ? 0 : FRAME_RADIUS;
    struct gfx_rect content = window_content(w);

    /* 1. The shadow. */
    if (!w->maximized) {
        struct gfx_rect sh = f;
        sh.y += SHADOW_OFFSET;
        gfx_draw_shadow(s, sh, radius, SHADOW_BLUR, gfx_rgba(0, 0, 0, active ? 0x90 : 0x58));
    }

    /* 2. The glass frame (only where the contents don't cover it). */
    struct gfx_rect saved = s->clip;
    uint32_t top = active ? gfx_rgba(0xB4, 0xD0, 0xEE, 0xE4) : gfx_rgba(0xD2, 0xDE, 0xEB, 0xD0);
    uint32_t bottom = active ? gfx_rgba(0x86, 0xAC, 0xD8, 0xE4) : gfx_rgba(0xB8, 0xC8, 0xDA, 0xD0);
    /* Four strips around the contents: top, left, right, bottom. */
    struct gfx_rect strips[4] = {
        gfx_rect_make(f.x, f.y, f.w, content.y - f.y),
        gfx_rect_make(f.x, content.y, content.x - f.x, content.h),
        gfx_rect_make(content.x + content.w, content.y, f.x + f.w - content.x - content.w,
                      content.h),
        gfx_rect_make(f.x, content.y + content.h, f.w, f.y + f.h - content.y - content.h),
    };
    for (int i = 0; i < 4; i++) {
        struct gfx_rect clip = gfx_rect_intersect(saved, strips[i]);
        if (gfx_rect_empty(clip))
            continue;
        gfx_set_clip(s, clip);
        fill_round_gradient(s, f, radius, top, bottom);
        /* The gloss: a soft white sheen over the top of the title bar. */
        fill_round_gradient(s, gfx_rect_make(f.x, f.y, f.w, top_size(w) / 2 + 2), radius,
                            gfx_rgba(255, 255, 255, active ? 0x70 : 0x50),
                            gfx_rgba(255, 255, 255, 0x08));
    }
    gfx_set_clip(s, saved);
    gfx_draw_round_rect(s, gfx_rect_inset(f, -1), radius > 0 ? radius - 1 : 0, 1,
                        gfx_rgba(255, 255, 255, active ? 0x90 : 0x70));
    gfx_draw_round_rect(s, f, radius, 1, gfx_rgba(0x10, 0x20, 0x40, active ? 0xC0 : 0x80));

    /* 3. Icon and title. */
    int32_t title_h = top_size(w);
    int32_t x = f.x + (w->maximized ? 6 : 10);
    if (w->icon != NULL) {
        int32_t iy = f.y + (title_h - 16) / 2 + (w->maximized ? 0 : 1);
        gfx_blend(s, x, iy, &w->icon->small, gfx_surface_rect(&w->icon->small), 255);
        x += 22;
    }
    int32_t buttons_left = f.x + f.w;
    static const enum frame_part parts[] = { PART_MINIMIZE, PART_MAXIMIZE, PART_CLOSE };
    for (int i = 0; i < 3; i++) {
        struct gfx_rect b = button_rect(w, parts[i]);
        if (!gfx_rect_empty(b) && b.x < buttons_left)
            buttons_left = b.x;
    }
    if (w->system)
        x = draw_system_mark(s, f, radius, title_h, active, saved, x, buttons_left - 8);
    char title[WM_TITLE_MAX + 20];
    bool hung = w->close_asked_at != 0 && desktop.now - w->close_asked_at >= CLOSE_GRACE_MS;
    snprintf(title, sizeof title, "%s%s", w->title, hung ? " (Not Responding)" : "");
    struct gfx_rect text = gfx_rect_make(x, f.y + (w->maximized ? 0 : 1), buttons_left - 8 - x,
                                         title_h - 1);
    if (text.w > 0)
        draw_text_glow(s, desktop.font, text, title, GFX_ALIGN_LEFT,
                       active ? TEXT_DARK : gfx_rgb(0x50, 0x58, 0x64));

    /* 4. Caption buttons. */
    for (int i = 0; i < 3; i++)
        draw_caption_button(s, w, parts[i], active);

    /* 5. The contents, inside a thin line. */
    if (!w->maximized)
        gfx_draw_rect(s, gfx_rect_make(content.x - 1, content.y - 1, content.w + 2,
                                       content.h + 2), 1, gfx_rgba(0x30, 0x40, 0x58, 0x90));
    draw_contents(s, w, content);
}

/* ----------------------------------------------------------- the pointer -- */

static enum wm_cursor cursor_for(enum frame_part part)
{
    switch (part) {
    case PART_LEFT: case PART_RIGHT:               return WM_CURSOR_RESIZE_LR;
    case PART_TOP: case PART_BOTTOM:               return WM_CURSOR_RESIZE_UD;
    case PART_TOP_LEFT: case PART_BOTTOM_RIGHT:    return WM_CURSOR_RESIZE_NWSE;
    case PART_TOP_RIGHT: case PART_BOTTOM_LEFT:    return WM_CURSOR_RESIZE_NESW;
    default:                                       return WM_CURSOR_ARROW;
    }
}

enum wm_cursor windows_cursor(int32_t x, int32_t y)
{
    if (drag.kind == DRAG_RESIZE)
        return cursor_for(drag.part);
    if (drag.kind != DRAG_NONE)
        return WM_CURSOR_ARROW;
    struct window *w = window_at(x, y);
    if (w == NULL)
        return WM_CURSOR_ARROW;
    enum frame_part part = window_part_at(w, x, y);
    /* Over the contents: the shape the program asked for (WM_SET_CURSOR). */
    if (part == PART_CONTENT && w->client != NULL && w->cursor < WM_CURSOR_COUNT)
        return (enum wm_cursor)w->cursor;
    return cursor_for(part);
}

bool windows_dragging(void)
{
    return drag.kind != DRAG_NONE;
}

struct gfx_rect windows_snap_preview(void)
{
    return drag.kind == DRAG_MOVE ? drag.snap : gfx_rect_make(0, 0, 0, 0);
}

static void set_hover(struct window *w, enum frame_part part)
{
    if (part != PART_MINIMIZE && part != PART_MAXIMIZE && part != PART_CLOSE)
        w = NULL;
    if (w == hover.w && (w == NULL || part == hover.part))
        return;
    if (hover.w != NULL)
        damage(button_rect(hover.w, hover.part));
    hover.w = w;
    hover.part = part;
    if (w != NULL)
        damage(button_rect(w, part));
}

/* The frame a resize drag gives, from the frame at the start and how far
 * the pointer moved. Never smaller than a minimum, never off the top. */
static struct gfx_rect resized(enum frame_part part, struct gfx_rect f, int32_t dx, int32_t dy)
{
    const int32_t min_w = WM_WINDOW_MIN_SIDE + 2 * BORDER + 100;
    const int32_t min_h = WM_WINDOW_MIN_SIDE + TITLE_HEIGHT + BORDER;
    int32_t left = f.x, top = f.y, right = f.x + f.w, bottom = f.y + f.h;
    if (part == PART_LEFT || part == PART_TOP_LEFT || part == PART_BOTTOM_LEFT)
        left = right - min_w < left + dx ? right - min_w : left + dx;
    if (part == PART_RIGHT || part == PART_TOP_RIGHT || part == PART_BOTTOM_RIGHT)
        right = left + min_w > right + dx ? left + min_w : right + dx;
    if (part == PART_TOP || part == PART_TOP_LEFT || part == PART_TOP_RIGHT) {
        top = bottom - min_h < top + dy ? bottom - min_h : top + dy;
        if (top < 0)
            top = 0;
    }
    if (part == PART_BOTTOM || part == PART_BOTTOM_LEFT || part == PART_BOTTOM_RIGHT)
        bottom = top + min_h > bottom + dy ? top + min_h : bottom + dy;
    /* Not bigger than the contents may be. */
    if (right - left > WM_WINDOW_MAX_SIDE)
        right = left + WM_WINDOW_MAX_SIDE;
    if (bottom - top > WM_WINDOW_MAX_SIDE)
        bottom = top + WM_WINDOW_MAX_SIDE;
    return gfx_rect_make(left, top, right - left, bottom - top);
}

/* Where a window dragged to the pointer's position would snap. */
static struct gfx_rect snap_target(const struct window *w, int32_t x, int32_t y)
{
    struct gfx_rect none = gfx_rect_make(0, 0, 0, 0);
    if (!has_maximize(w))
        return none;
    struct gfx_rect area = work_area();
    if (y <= SNAP_EDGE)
        return area;
    if (x <= SNAP_EDGE)
        return gfx_rect_make(area.x, area.y, area.w / 2, area.h);
    if (x >= desktop.width - 1 - SNAP_EDGE)
        return gfx_rect_make(area.x + area.w - area.w / 2, area.y, area.w / 2, area.h);
    return none;
}

static void window_menu_chosen(int index, void *context)
{
    struct window *w = window_find((uint32_t)(uintptr_t)context);
    if (w == NULL)
        return;
    switch (index) {
    case 0: if (w->maximized) window_toggle_maximize(w); break;
    case 1: window_minimize(w); break;
    case 2: if (!w->maximized) window_toggle_maximize(w); break;
    case 4: window_ask_close(w); break;
    }
}

/* Right-click on a title bar: the window menu. */
static void open_window_menu(struct window *w, int32_t x, int32_t y)
{
    struct menu_item items[] = {
        { .label = "Restore", .disabled = !w->maximized || !has_maximize(w) },
        { .label = "Minimize", .disabled = !has_minimize(w) },
        { .label = "Maximize", .disabled = w->maximized || !has_maximize(w) },
        { .label = NULL },
        { .label = "Close", .bold = true, .keys = "Alt+F4" },
    };
    menu_open(x, y, false, items, 5, window_menu_chosen, (void *)(uintptr_t)w->id);
}

/* Tell the window the pointer was last over that it has left (it gets
 * a pointer event at a position outside itself, so it can drop hover
 * highlights). */
static void track_pointer_window(struct window *now, const struct input_event *e)
{
    if (pointer_window != NULL && pointer_window != now && drag.kind == DRAG_NONE)
        window_send_pointer(pointer_window, e);
    pointer_window = now;
}

/* The pointer went somewhere windows don't get it (the taskbar, a
 * pop-up): drop caption-button highlights and tell the window under it
 * before that it has left. */
void windows_pointer_away(const struct input_event *e)
{
    if (drag.kind != DRAG_NONE)
        return;
    set_hover(NULL, PART_NONE);
    track_pointer_window(NULL, e);
}

bool windows_pointer(const struct input_event *e)
{
    int32_t x = e->x, y = e->y;
    bool left_down = (e->changed & BUTTON_LEFT) && (e->buttons & BUTTON_LEFT);
    bool left_up = (e->changed & BUTTON_LEFT) && !(e->buttons & BUTTON_LEFT);

    /* A drag in progress gets everything until the button goes up. */
    switch (drag.kind) {
    case DRAG_CONTENT:
        window_send_pointer(drag.w, e);
        if (e->buttons == 0)
            drag.kind = DRAG_NONE;
        return true;
    case DRAG_BUTTON:
        set_hover(window_part_at(drag.w, x, y) == drag.part ? drag.w : NULL, drag.part);
        if (left_up) {
            struct window *w = drag.w;
            enum frame_part part = drag.part;
            bool over = window_part_at(w, x, y) == part;
            drag.kind = DRAG_NONE;
            damage(button_rect(w, part));
            if (over) {
                if (part == PART_CLOSE) window_ask_close(w);
                else if (part == PART_MINIMIZE) window_minimize(w);
                else if (part == PART_MAXIMIZE) window_toggle_maximize(w);
            }
        }
        return true;
    case DRAG_MOVE: {
        struct window *w = drag.w;
        int32_t dx = x - drag.start_x, dy = y - drag.start_y;
        if (!drag.moved && dx * dx + dy * dy < 16 && !left_up)
            return true;                /* not a drag yet: just a click */
        drag.moved = true;
        if (left_up) {
            if (!gfx_rect_empty(drag.snap)) {
                damage(drag.snap);
                if (drag.snap.w == desktop.work.w && drag.snap.h == desktop.work.h) {
                    if (!w->snapped)
                        w->restore = drag.start_frame;
                    w->snapped = true;      /* the restore size is kept */
                    window_toggle_maximize(w);
                } else {
                    snap_to(w, drag.snap);
                }
            }
            memset(&drag, 0, sizeof drag);
            return true;
        }
        if (w->maximized || w->snapped) {
            /* Pulling a maximized or snapped window off: back to its
             * normal size, keeping the pointer at the same spot of the
             * title bar (in proportion). */
            struct gfx_rect r = w->restore;
            int32_t from_left = (x - w->frame.x) * r.w / (w->frame.w > 0 ? w->frame.w : 1);
            w->maximized = false;
            w->snapped = false;
            drag.start_frame = gfx_rect_make(x - from_left, y - 12, r.w, r.h);
            drag.start_x = x;
            drag.start_y = y;
            dx = dy = 0;
            window_damage(w);
        }
        struct gfx_rect f = drag.start_frame;
        f.x += dx;
        f.y += dy;
        /* Keep the title bar reachable. */
        if (f.y < desktop.work.y) f.y = desktop.work.y;
        if (f.y > desktop.work.y + desktop.work.h - 24) f.y = desktop.work.y + desktop.work.h - 24;
        if (f.x + f.w < 80) f.x = 80 - f.w;
        if (f.x > desktop.width - 80) f.x = desktop.width - 80;
        window_set_frame(w, f);
        struct gfx_rect snap = snap_target(w, x, y);
        if (snap.x != drag.snap.x || snap.y != drag.snap.y || snap.w != drag.snap.w ||
            snap.h != drag.snap.h) {
            damage(drag.snap);
            drag.snap = snap;
            damage(drag.snap);
        }
        return true;
    }
    case DRAG_RESIZE:
        window_set_frame(drag.w, resized(drag.part, drag.start_frame, x - drag.start_x,
                                         y - drag.start_y));
        if (left_up)
            memset(&drag, 0, sizeof drag);
        return true;
    case DRAG_NONE:
        break;
    }

    struct window *w = window_at(x, y);
    enum frame_part part = w != NULL ? window_part_at(w, x, y) : PART_NONE;
    set_hover(w, part);
    track_pointer_window(part == PART_CONTENT ? w : NULL, e);
    if (w == NULL)
        return false;

    bool any_down = (e->changed & e->buttons) != 0;
    if (any_down)
        window_activate(w);
    /* A bare window's body moves it, as a title bar would (asked before
     * the drag starts: the window may change its size as it answers). */
    if (part == PART_CONTENT && left_down && w->ops != NULL && w->ops->grab != NULL) {
        struct gfx_rect c = window_content(w);
        if (w->ops->grab(w, x - c.x, y - c.y))
            part = PART_TITLE;
    }
    if (part == PART_CONTENT) {
        window_send_pointer(w, e);
        if (any_down) {
            drag.kind = DRAG_CONTENT;
            drag.w = w;
            drag.start_x = x;           /* for WM_MOVE_START (K786) */
            drag.start_y = y;
            drag.start_frame = w->frame;
            drag.moved = false;
            drag.snap = gfx_rect_make(0, 0, 0, 0);
        }
        return true;
    }
    if ((e->changed & BUTTON_RIGHT) && !(e->buttons & BUTTON_RIGHT) && part == PART_TITLE) {
        open_window_menu(w, x, y);
        return true;
    }
    if (!left_down)
        return true;

    drag.w = w;
    drag.part = part;
    drag.start_x = x;
    drag.start_y = y;
    drag.start_frame = w->frame;
    drag.moved = false;
    drag.snap = gfx_rect_make(0, 0, 0, 0);
    switch (part) {
    case PART_MINIMIZE: case PART_MAXIMIZE: case PART_CLOSE:
        drag.kind = DRAG_BUTTON;
        damage(button_rect(w, part));
        break;
    case PART_TITLE:
        if (last_title_window == w && desktop.now - last_title_click < 450 && has_maximize(w)) {
            last_title_window = NULL;
            drag.kind = DRAG_NONE;
            window_toggle_maximize(w);
        } else {
            last_title_window = w;
            last_title_click = desktop.now;
            drag.kind = DRAG_MOVE;
        }
        break;
    default:
        drag.kind = DRAG_RESIZE;
        break;
    }
    return true;
}

/* ------------------------------------------------------------ selftest -- */

#define CHECK SELFTEST_CHECK

static struct window test_window(const char *title, struct gfx_rect frame)
{
    struct window w;
    memset(&w, 0, sizeof w);
    strlcpy(w.title, title, sizeof w.title);
    w.frame = w.restore = frame;
    return w;
}

static bool same(struct gfx_rect a, int32_t x, int32_t y, int32_t width, int32_t height)
{
    return a.x == x && a.y == y && a.w == width && a.h == height;
}

/*
 * `desktop --selftest windows` (K193): what PLACES BACK keeps and gives
 * back, without a screen - by title, at the size asked now, fitted into
 * a smaller work area, maximized / snapped / full-screen windows by the
 * frame they restore to, a docked one not at all, the oldest of
 * WINDOW_PLACES replaced, and another title or program not matched.
 */
int windows_selftest(void)
{
    struct client c, other;
    memset(&c, 0, sizeof c);
    memset(&other, 0, sizeof other);
    struct gfx_rect work = gfx_rect_make(0, 40, 1280, 760);
    struct gfx_rect f;
    bool max = true;

    f = gfx_rect_make(0, 0, 500, 350);
    CHECK(!window_place_recall(&c, "Search", work, &f, &max), "nothing kept yet");

    /* Closed where it was: back there, at the size it asks for now. */
    struct window w = test_window("Search", gfx_rect_make(100, 120, 400, 300));
    window_place_keep(&c, &w, 1);
    f = gfx_rect_make(0, 0, 500, 350);
    CHECK(window_place_recall(&c, "Search", work, &f, &max) && !max &&
          same(f, 100, 120, 500, 350), "back where it was: %d,%d %dx%d", f.x, f.y, f.w, f.h);
    f = gfx_rect_make(0, 0, 500, 350);
    CHECK(!window_place_recall(&c, "Search settings", work, &f, &max), "another title");
    CHECK(!window_place_recall(&other, "Search", work, &f, &max), "another program");

    /* The screen got smaller: moved in so that all of it shows. */
    w = test_window("Search", gfx_rect_make(1000, 600, 400, 300));
    window_place_keep(&c, &w, 2);
    f = gfx_rect_make(0, 0, 400, 300);
    struct gfx_rect small = gfx_rect_make(0, 30, 800, 570);
    CHECK(window_place_recall(&c, "Search", small, &f, &max) && same(f, 400, 300, 400, 300),
          "fitted into a smaller screen: %d,%d %dx%d", f.x, f.y, f.w, f.h);
    f = gfx_rect_make(0, 0, 900, 700);
    CHECK(window_place_recall(&c, "Search", small, &f, &max) && same(f, 0, 30, 800, 570),
          "bigger than the screen: its size: %d,%d %dx%d", f.x, f.y, f.w, f.h);
    w = test_window("Search", gfx_rect_make(-300, -50, 400, 300));
    window_place_keep(&c, &w, 3);
    f = gfx_rect_make(0, 0, 400, 300);
    CHECK(window_place_recall(&c, "Search", work, &f, &max) && same(f, 0, 40, 400, 300),
          "off the top left: moved in: %d,%d", f.x, f.y);

    /* Maximized: comes back maximized, restoring to where it was. */
    w = test_window("Search", work);
    w.restore = gfx_rect_make(50, 60, 640, 480);
    w.maximized = true;
    window_place_keep(&c, &w, 4);
    f = gfx_rect_make(0, 0, 1280, 760);
    CHECK(window_place_recall(&c, "Search", work, &f, &max) && max && same(f, 50, 60, 640, 480),
          "maximized, restoring to its frame: %d,%d %dx%d", f.x, f.y, f.w, f.h);

    /* Snapped or full screen: the frame it goes back to, not maximized. */
    w = test_window("Search", gfx_rect_make(0, 40, 640, 760));
    w.restore = gfx_rect_make(70, 80, 300, 200);
    w.snapped = true;
    window_place_keep(&c, &w, 5);
    f = gfx_rect_make(0, 0, 300, 200);
    CHECK(window_place_recall(&c, "Search", work, &f, &max) && !max && same(f, 70, 80, 300, 200),
          "snapped: its frame from before: %d,%d", f.x, f.y);
    w = test_window("Search", gfx_rect_make(0, 0, 1280, 800));
    w.fs_restore = gfx_rect_make(90, 100, 300, 200);
    w.fullscreen = true;
    window_place_keep(&c, &w, 6);
    f = gfx_rect_make(0, 0, 300, 200);
    CHECK(window_place_recall(&c, "Search", work, &f, &max) && !max && same(f, 90, 100, 300, 200),
          "full screen: its frame from before: %d,%d", f.x, f.y);

    /* Docked (the keyboard's strip) and untitled: nothing kept. */
    w = test_window("Keyboard", gfx_rect_make(0, 600, 1280, 200));
    w.docked = true;
    window_place_keep(&c, &w, 7);
    CHECK(!window_place_recall(&c, "Keyboard", work, &f, &max), "a docked window is not kept");

    /* One entry per title; with all taken, the oldest goes. */
    char title[WM_TITLE_MAX];
    for (int i = 0; i < WINDOW_PLACES; i++) {
        snprintf(title, sizeof title, "window %d", i);
        w = test_window(title, gfx_rect_make(10 * i, 50 + i, 200, 100));
        window_place_keep(&other, &w, 10 + (uint64_t)i);
    }
    w = test_window("window 0", gfx_rect_make(33, 44, 200, 100));
    window_place_keep(&other, &w, 20);          /* the same title: updated */
    w = test_window("window new", gfx_rect_make(55, 66, 200, 100));
    window_place_keep(&other, &w, 21);          /* replaces "window 1" */
    f = gfx_rect_make(0, 0, 200, 100);
    CHECK(window_place_recall(&other, "window 0", work, &f, &max) && same(f, 33, 44, 200, 100),
          "a title kept again is updated, not added: %d,%d", f.x, f.y);
    CHECK(!window_place_recall(&other, "window 1", work, &f, &max), "the oldest went");
    f = gfx_rect_make(0, 0, 200, 100);
    CHECK(window_place_recall(&other, "window new", work, &f, &max) && same(f, 55, 66, 200, 100) &&
          window_place_recall(&other, "window 3", work, &f, &max),
          "the new one and the rest are there");

    /* Audit 15, r4 X10: a bare window (see-through corners) never hides
     * the window under it; a full-screen one (opaque) does. */
    {
        struct gfx_surface saved_frame = desktop.display.frame;
        struct window *saved_stack[2] = { stack[0], stack[1] };
        int saved_count = stack_count;
        desktop.display.frame.width = 1280;
        desktop.display.frame.height = 800;
        struct window low = test_window("low", gfx_rect_make(200, 200, 300, 200));
        struct window top = test_window("top", gfx_rect_make(100, 100, 600, 500));
        low.used = top.used = true;
        top.bare = true;
        stack[0] = &low;
        stack[1] = &top;
        stack_count = 2;
        CHECK(!window_hides(&top, low.frame) && window_visible(&low),
              "a bare window on top doesn't hide the one under it");
        top.bare = false;
        top.fullscreen = true;
        CHECK(window_hides(&top, low.frame) && !window_visible(&low),
              "an opaque full-screen window on top hides it");
        top.minimized = true;
        CHECK(!window_hides(&top, low.frame) && window_visible(&low),
              "a minimized one hides nothing");
        stack[0] = saved_stack[0];
        stack[1] = saved_stack[1];
        stack_count = saved_count;
        desktop.display.frame = saved_frame;
    }

    int failures = selftest_failures();
    printf("desktop selftest windows: %s\n", failures == 0 ? "passed" : "FAILED");
    return failures == 0 ? 0 : 1;
}

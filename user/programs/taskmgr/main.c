/*
 * taskmgr - the Task Manager: see what is running, how busy the machine
 * is, and end a program that misbehaves.
 *
 *   taskmgr              open it (a window on the desktop; the whole
 *                        screen from the console)
 *   taskmgr --selftest   check its arithmetic without a window; exit code
 *                        = number of failed checks (the kernel tests run it)
 *
 * PAGES (the rail on the left; Ctrl+Tab / Tab, Ctrl+1 / Ctrl+2)
 *   Processes     every program: CPU, memory, threads, handles. Click a
 *                 column header to sort (again: reverse). Up/Down, PgUp/
 *                 PgDn, Home/End select; Del or "End task" ends the
 *                 selected program after a confirmation. Type (or Ctrl+F)
 *                 to search by name or PID; Esc clears the search.
 *   Performance   CPU and Memory over the last minute; Up/Down switch.
 * Ctrl+Q or Alt+F4 quits; from the console also Esc, or the X at the top.
 *
 * THE EVENT LOOP NEVER BLOCKS
 * Everything is measured once a second (sample.c). The loop waits for
 * input with wm_wait_event's TIMEOUT set to "until the next sample", so it
 * wakes for a key or a click at once and for the sample on time - one
 * thread, no busy waiting, nothing that can make the window freeze. While
 * the window is minimized nothing is drawn, but sampling goes on, so the
 * graphs have no gap when it comes back.
 *
 * DRAWING ONLY WHAT CHANGED
 * The window has three parts - the top bar, the navigation rail and the
 * page panel - and every change marks the part(s) it affects "dirty"
 * (app_invalidate). One flush per loop turn redraws and presents only
 * those: a sample redraws the page panel, hovering a rail item the rail.
 * The confirmation dialog lies over everything, so while it is open any
 * change redraws all of it.
 *
 * ENDING A PROGRAM
 * SYS_PROCESS_END (the rules are in the kernel: src/proc/process.h,
 * process_end). Between the list and the click the program may have
 * ended by itself: the kernel then says -ESRCH and we say "already
 * ended" - never an error dialog for something that is simply done.
 * Ending the Task Manager itself just closes it, as in Windows.
 */
#include "taskmgr.h"

struct app app;

#define TOP_HEIGHT     48
#define NAV_WIDE       200
#define NAV_NARROW     52
#define NAV_ITEM_H     36
#define MESSAGE_MS     5000
#define DIALOG_W       440
#define DIALOG_H       190

static const char *const page_names[PAGE_COUNT] = { "Processes", "Performance" };

/* ------------------------------------------------------------- layout -- */

static struct gfx_rect empty_rect(void)
{
    return gfx_rect_make(0, 0, 0, 0);
}

static bool message_active(void)
{
    return app.message[0] != '\0';
}

void layout_compute(const struct gfx_surface *s, struct layout *l)
{
    int32_t w = s->width, h = s->height;
    l->all = gfx_rect_make(0, 0, w, h);
    l->top = gfx_rect_make(0, 0, w, TOP_HEIGHT);
    l->close = wm_standalone() ? gfx_rect_make(w - 46, 0, 46, 40) : empty_rect();

    /* The rail: icons with labels when there is room and the user wants
     * them, icons only otherwise (as Windows collapses it). */
    l->nav_labels = app.nav_expanded && w >= 760;
    int32_t nav_w = l->nav_labels ? NAV_WIDE : NAV_NARROW;
    l->nav = gfx_rect_make(0, TOP_HEIGHT, nav_w, h - TOP_HEIGHT > 0 ? h - TOP_HEIGHT : 0);
    l->nav_menu = gfx_rect_make(6, TOP_HEIGHT + 2, l->nav_labels ? 40 : nav_w - 12, NAV_ITEM_H);
    for (int i = 0; i < PAGE_COUNT; i++)
        l->nav_items[i] = gfx_rect_make(6, TOP_HEIGHT + 46 + i * (NAV_ITEM_H + 4), nav_w - 12,
                                        NAV_ITEM_H);

    /* The search box, centred in the top bar but clear of the title (when
     * standalone) and the close button. */
    int32_t search_w = w * 2 / 5;
    if (search_w > 420) search_w = 420;
    if (search_w < 160) search_w = 160;
    int32_t left = wm_standalone() ? 180 : nav_w + 8;
    int32_t right = (l->close.w > 0 ? l->close.x : w) - 12;
    int32_t x = (w - search_w) / 2;
    if (x < left)
        x = left;
    if (x + search_w > right)
        search_w = right - x;
    l->search = search_w >= 80 ? gfx_rect_make(x, 8, search_w, 32) : empty_rect();

    /* The page panel and what is in it. */
    l->content = gfx_rect_make(nav_w, TOP_HEIGHT, w - nav_w > 0 ? w - nav_w : 0, l->nav.h);
    l->header = gfx_rect_make(l->content.x + 24, l->content.y + 10, l->content.w - 40, 40);
    l->end_button = app.page == PAGE_PROCESSES
                  ? gfx_rect_make(l->header.x + l->header.w - 118, l->header.y + 4, 118, 32)
                  : empty_rect();
    int32_t y = l->header.y + l->header.h + 4;
    if (message_active()) {
        l->message = gfx_rect_make(l->content.x + 16, y, l->content.w - 32, 36);
        y += 42;
    } else {
        l->message = empty_rect();
    }
    int32_t body_h = l->content.y + l->content.h - y - 4;
    l->body = gfx_rect_make(l->content.x + 8, y, l->content.w - 16 > 0 ? l->content.w - 16 : 0,
                            body_h > 0 ? body_h : 0);
}

/* -------------------------------------------------------------- state -- */

static unsigned dirty = DIRTY_ALL;

void app_invalidate(unsigned what)
{
    dirty |= what;
}

void app_message(bool error, const char *format, ...)
{
    va_list args;
    va_start(args, format);
    vsnprintf(app.message, sizeof app.message, format, args);
    va_end(args);
    app.message_error = error;
    app.message_until = uptime_ms() + MESSAGE_MS;
    app_invalidate(DIRTY_CONTENT);
}

void app_set_page(enum page page)
{
    if (page >= PAGE_COUNT || page == app.page)
        return;
    app.page = page;
    app.hover_row = -1;
    app.hover_column = -1;
    app.hover_perf = -1;
    app.dragging_thumb = false;
    app_invalidate(DIRTY_NAV | DIRTY_CONTENT);
}

void app_confirm_end(void)
{
    const struct proc_row *row = processes_selected();
    if (row == NULL)
        return;
    if (row->finished) {
        app_message(false, "%s has already ended.", row->name);
        return;
    }
    app.confirm_open = true;
    app.confirm_pid = row->pid;
    strlcpy(app.confirm_name, row->name, sizeof app.confirm_name);
    app.hover_confirm = 0;
    app_invalidate(DIRTY_ALL);
}

/* Set when the list should be measured again soon (after an End task, so
 * the ended program's new state shows without waiting a whole second). */
static bool resample_soon;

static void end_confirmed(void)
{
    app.confirm_open = false;
    app_invalidate(DIRTY_ALL);
    int64_t pid = app.confirm_pid;
    const char *name = app.confirm_name;
    if (pid == getpid()) {              /* ending ourselves: just close */
        app.quit = true;
        return;
    }
    int r = process_end(pid);
    switch (r) {
    case 0:
        if (strcmp(name, "desktop") == 0)
            app_message(false, "The desktop (PID %ld) was ended; it will start again.", (long)pid);
        else
            app_message(false, "%s (PID %ld) was ended.", name, (long)pid);
        break;
    case -ESRCH:
        app_message(false, "%s (PID %ld) has already ended.", name, (long)pid);
        break;
    case -EPERM:
        app_message(true, "%s can't be ended from here: only the program you are using "
                    "(not one running in the background) may end other programs.", name);
        break;
    case -EAGAIN:
        app_message(true, "%s is still starting. Try again in a moment.", name);
        break;
    default:
        app_message(true, "%s could not be ended: %s.", name, error_name(-r));
        break;
    }
    resample_soon = true;
}

/* -------------------------------------------------------------- drawing -- */

/* The Mica background (top bar and rail): a faint cool tint at the top
 * fading to grey, computed over the whole window so the two parts match. */
static void draw_background(struct gfx_surface *s, const struct layout *l, struct gfx_rect part)
{
    struct gfx_rect saved = s->clip;
    s->clip = gfx_rect_intersect(saved, part);
    gfx_fill_gradient(s, gfx_rect_make(0, 0, l->all.w, l->all.h > 300 ? 300 : l->all.h),
                      COLOR_BACKGROUND_2, COLOR_BACKGROUND, GFX_VERTICAL);
    if (l->all.h > 300)
        gfx_fill_rect(s, gfx_rect_make(0, 300, l->all.w, l->all.h - 300), COLOR_BACKGROUND);
    s->clip = saved;
}

static void draw_top(struct gfx_surface *s, const struct layout *l)
{
    draw_background(s, l, l->top);
    if (wm_standalone()) {
        /* Without the desktop there is no title bar: draw our own title
         * and close button. */
        icon_app(s, 16, 15, 18, true);
        gfx_draw_text_in(s, fonts.normal, gfx_rect_make(44, 0, 130, 46), "Task Manager",
                         GFX_ALIGN_LEFT, COLOR_TEXT);
        if (app.hover_close)
            gfx_fill_rect(s, l->close, COLOR_DANGER);
        icon_close(s, l->close.x + 15, l->close.y + 12, 16,
                   app.hover_close ? gfx_rgb(0xFF, 0xFF, 0xFF) : COLOR_TEXT);
    }
    if (l->search.w > 0) {
        struct gfx_rect r = l->search;
        bool focused = app.search_focused;
        gfx_fill_round_rect(s, r, 4, focused ? COLOR_CARD
                                     : app.hover_search ? gfx_rgb(0xFB, 0xFB, 0xFB)
                                                        : gfx_rgba(0xFF, 0xFF, 0xFF, 0xB0));
        gfx_draw_round_rect(s, r, 4, 1, COLOR_STROKE);
        /* Windows marks the focused box with an accent line at the bottom. */
        if (focused)
            gfx_fill_rect(s, gfx_rect_make(r.x + 2, r.y + r.h - 2, r.w - 4, 2), COLOR_ACCENT);
        icon_search(s, r.x + 12, r.y + 8, 16, COLOR_TEXT_2);
        struct gfx_rect text = gfx_rect_make(r.x + 38, r.y, r.w - 46, r.h);
        if (app.filter[0] != '\0') {
            gfx_draw_text_in(s, fonts.normal, text, app.filter, GFX_ALIGN_LEFT, COLOR_TEXT);
        } else {
            gfx_draw_text_in(s, fonts.normal, text, "Type a name or PID to search",
                             GFX_ALIGN_LEFT, COLOR_TEXT_2);
        }
        if (focused) {                  /* the text cursor */
            int32_t cx = text.x + (app.filter[0] ? gfx_text_width(fonts.normal, app.filter) : 0);
            if (cx < text.x + text.w)
                gfx_draw_vline(s, cx + 1, r.y + 8, r.h - 16, COLOR_TEXT);
        }
    }
}

static void draw_nav(struct gfx_surface *s, const struct layout *l)
{
    draw_background(s, l, l->nav);
    if (app.hover_nav == 0)
        gfx_fill_round_rect(s, l->nav_menu, 4, COLOR_HOVER);
    icon_menu(s, l->nav_menu.x + 12, l->nav_menu.y + 10, 16, COLOR_TEXT);
    for (int i = 0; i < PAGE_COUNT; i++) {
        struct gfx_rect r = l->nav_items[i];
        bool selected = app.page == (enum page)i;
        if (selected)
            gfx_fill_round_rect(s, r, 4, gfx_rgba(0, 0, 0, 0x0F));
        else if (app.hover_nav == 1 + i)
            gfx_fill_round_rect(s, r, 4, COLOR_HOVER);
        if (selected)                   /* the accent "pill" */
            gfx_fill_round_rect(s, gfx_rect_make(r.x, r.y + 10, 3, r.h - 20), 1, COLOR_ACCENT);
        uint32_t color = selected ? COLOR_ACCENT : COLOR_TEXT;
        if (i == PAGE_PROCESSES)
            icon_processes(s, r.x + 12, r.y + 10, 16, color);
        else
            icon_performance(s, r.x + 12, r.y + 10, 16, color);
        if (l->nav_labels)
            gfx_draw_text_in(s, fonts.normal, gfx_rect_make(r.x + 44, r.y, r.w - 48, r.h),
                             page_names[i], GFX_ALIGN_LEFT, COLOR_TEXT);
    }
}

static void draw_message(struct gfx_surface *s, const struct layout *l)
{
    struct gfx_rect r = l->message;
    gfx_fill_round_rect(s, r, 4, app.message_error ? gfx_rgb(0xFD, 0xE7, 0xE9)
                                                   : gfx_rgb(0xE6, 0xF0, 0xFA));
    gfx_draw_round_rect(s, r, 4, 1, app.message_error ? gfx_rgb(0xF1, 0xBB, 0xBB)
                                                      : gfx_rgb(0xC5, 0xDA, 0xEF));
    icon_info(s, r.x + 12, r.y + 10, 16, app.message_error);
    gfx_draw_text_in(s, fonts.normal, gfx_rect_make(r.x + 40, r.y, r.w - 50, r.h), app.message,
                     GFX_ALIGN_LEFT, COLOR_TEXT);
}

static void draw_content(struct gfx_surface *s, const struct layout *l)
{
    /* What shows through the panel's rounded corner is the background. */
    draw_background(s, l, gfx_rect_make(l->content.x, l->content.y, 10, 10));
    fill_top_left_rounded(s, l->content, 8, COLOR_PANEL, COLOR_STROKE);
    struct gfx_rect saved = s->clip;
    s->clip = gfx_rect_intersect(saved, gfx_rect_inset(l->content, -1));

    gfx_draw_text_in(s, fonts.title, gfx_rect_make(l->header.x, l->header.y, l->header.w / 2,
                                                   l->header.h),
                     page_names[app.page], GFX_ALIGN_LEFT, COLOR_TEXT);
    if (l->end_button.w > 0) {
        /* Enabled for a selected program that still runs. */
        const struct proc_row *selected = processes_selected();
        bool enabled = selected != NULL && !selected->finished;
        struct gfx_rect b = l->end_button;
        draw_button(s, b, NULL, BUTTON_FLAT, app.hover_end, enabled);
        uint32_t color = enabled ? COLOR_TEXT : COLOR_TEXT_DISABLED;
        icon_end_task(s, b.x + 14, b.y + 8, 16, color);
        gfx_draw_text_in(s, fonts.normal, gfx_rect_make(b.x + 40, b.y, b.w - 44, b.h),
                         "End task", GFX_ALIGN_LEFT, color);
    }
    if (message_active())
        draw_message(s, l);
    if (app.page == PAGE_PROCESSES)
        processes_draw(s, l);
    else
        performance_draw(s, l);
    s->clip = saved;
}

/* The dialog's box and buttons, centred in the window. */
static void dialog_rects(const struct layout *l, struct gfx_rect *box, struct gfx_rect *end,
                         struct gfx_rect *cancel)
{
    int32_t w = l->all.w - 32 < DIALOG_W ? l->all.w - 32 : DIALOG_W;
    *box = gfx_rect_make((l->all.w - w) / 2, (l->all.h - DIALOG_H) / 2, w, DIALOG_H);
    int32_t bw = (w - 24 * 2 - 8) / 2 < 130 ? (w - 24 * 2 - 8) / 2 : 130;
    *cancel = gfx_rect_make(box->x + w - 24 - bw, box->y + DIALOG_H - 24 - 32, bw, 32);
    *end = gfx_rect_make(cancel->x - 8 - bw, cancel->y, bw, 32);
}

static void draw_dialog(struct gfx_surface *s, const struct layout *l)
{
    gfx_fill_rect(s, l->all, gfx_rgba(0, 0, 0, 0x50));      /* the dim veil */
    struct gfx_rect box, end, cancel;
    dialog_rects(l, &box, &end, &cancel);
    gfx_draw_shadow(s, box, 8, 16, gfx_rgba(0, 0, 0, 0x50));
    gfx_fill_round_rect(s, box, 8, COLOR_CARD);
    /* Windows 11 dialogs: the buttons sit in a grey band at the bottom. */
    struct gfx_rect saved = s->clip;
    s->clip = gfx_rect_intersect(saved, gfx_rect_make(box.x, end.y - 20, box.w,
                                                      box.y + box.h - end.y + 20));
    gfx_fill_round_rect(s, box, 8, COLOR_BACKGROUND);
    s->clip = saved;
    gfx_draw_hline(s, box.x, end.y - 20, box.w, COLOR_STROKE);
    gfx_draw_round_rect(s, box, 8, 1, COLOR_STROKE_STRONG);

    char title[PROGRAM_NAME_MAX + 32];
    snprintf(title, sizeof title, "End %s?", app.confirm_name);
    gfx_draw_text_in(s, fonts.medium, gfx_rect_make(box.x + 24, box.y + 20, box.w - 48, 24),
                     title, GFX_ALIGN_LEFT, COLOR_TEXT);
    char text[256];
    if (app.confirm_pid == getpid())
        snprintf(text, sizeof text, "This is the Task Manager itself (PID %ld). It will close.",
                 (long)app.confirm_pid);
    else if (strcmp(app.confirm_name, "desktop") == 0)
        snprintf(text, sizeof text, "The desktop (PID %ld) and all its windows close%s, then "
                 "the desktop starts again. Open programs lose unsaved work.",
                 (long)app.confirm_pid, wm_standalone() ? "" : " - this one too");
    else
        snprintf(text, sizeof text, "PID %ld ends at once. Anything it has not saved is lost.",
                 (long)app.confirm_pid);
    gfx_draw_text_wrapped(s, fonts.normal, gfx_rect_make(box.x + 24, box.y + 54, box.w - 48, 60),
                          text, GFX_ALIGN_LEFT, COLOR_TEXT_2);
    draw_button(s, end, "End process", BUTTON_ACCENT, app.hover_confirm == 1, true);
    draw_button(s, cancel, "Cancel", BUTTON_STANDARD, app.hover_confirm == 2, true);
}

/* Redraw and present whatever is dirty. */
static void flush(void)
{
    if (dirty == 0 || !app.visible || app.window == NULL)
        return;
    struct gfx_surface *s = wm_window_surface(app.window);
    if (s == NULL)
        return;
    struct layout l;
    layout_compute(s, &l);
    if (app.confirm_open)
        dirty = DIRTY_ALL;
    gfx_reset_clip(s);
    struct gfx_rect rects[3];
    size_t count = 0;
    if (dirty & DIRTY_TOP) {
        draw_top(s, &l);
        rects[count++] = l.top;
    }
    if (dirty & DIRTY_NAV) {
        draw_nav(s, &l);
        rects[count++] = l.nav;
    }
    if (dirty & DIRTY_CONTENT) {
        draw_content(s, &l);
        rects[count++] = l.content;
    }
    if (app.confirm_open)
        draw_dialog(s, &l);
    int err = dirty == DIRTY_ALL ? wm_window_present(app.window, NULL, 0)
                                 : wm_window_present(app.window, rects, count);
    dirty = 0;
    if (err == -EPIPE)
        app.quit = true;                /* the desktop or the screen is gone */
}

/* --------------------------------------------------------------- input -- */

static void set_filter_changed(void)
{
    app.page = PAGE_PROCESSES;          /* the search is for programs */
    app.scroll = 0;
    processes_refresh_view();
    app_invalidate(DIRTY_ALL);
}

/* Keys while the search box has the focus. True if used. */
static bool search_key(const struct input_event *e)
{
    size_t length = strlen(app.filter);
    switch (e->key) {
    case KEY_BACKSPACE:
        if (length > 0) {
            app.filter[length - 1] = '\0';
            set_filter_changed();
        }
        return true;
    case KEY_ESCAPE:
        if (length > 0) {
            app.filter[0] = '\0';
            set_filter_changed();
        } else {
            app.search_focused = false;
            app_invalidate(DIRTY_TOP);
        }
        return true;
    case KEY_ENTER:
    case KEY_KP_ENTER:
    case KEY_DOWN:
    case KEY_TAB:
        app.search_focused = false;     /* on to the table */
        app_invalidate(DIRTY_TOP);
        return true;
    default:
        break;
    }
    /* Only plain ASCII goes in: program names are ASCII, and one byte per
     * character keeps Backspace trivially right. */
    if (e->codepoint >= 0x20 && e->codepoint < 0x7F && !(e->modifiers & (MOD_CTRL | MOD_ALT))) {
        if (length + 1 < sizeof app.filter) {
            app.filter[length] = (char)e->codepoint;
            app.filter[length + 1] = '\0';
            set_filter_changed();
        }
        return true;
    }
    return false;
}

static void on_key(const struct input_event *e)
{
    if (e->action == KEY_ACTION_RELEASE)
        return;
    bool ctrl = (e->modifiers & MOD_CTRL) != 0;
    bool alt = (e->modifiers & MOD_ALT) != 0;
    bool shift = (e->modifiers & MOD_SHIFT) != 0;

    if ((ctrl && e->key == KEY_Q) || (alt && e->key == KEY_F4)) {
        app.quit = true;
        return;
    }
    if (app.confirm_open) {
        if (e->key == KEY_ENTER || e->key == KEY_KP_ENTER)
            end_confirmed();
        else if (e->key == KEY_ESCAPE) {
            app.confirm_open = false;
            app_invalidate(DIRTY_ALL);
        }
        return;                         /* the dialog takes every key */
    }
    if (ctrl && e->key == KEY_F) {
        app.search_focused = true;
        app_invalidate(DIRTY_TOP);
        return;
    }
    if (app.search_focused && search_key(e))
        return;
    if (e->key == KEY_TAB) {            /* Tab / Ctrl+Tab: next page */
        app_set_page((enum page)((app.page + (shift ? PAGE_COUNT - 1 : 1)) % PAGE_COUNT));
        return;
    }
    if (ctrl && (e->key == KEY_1 || e->key == KEY_2)) {
        app_set_page(e->key == KEY_1 ? PAGE_PROCESSES : PAGE_PERFORMANCE);
        return;
    }
    bool used = app.page == PAGE_PROCESSES ? processes_key(NULL, e) : performance_key(e);
    if (used) {
        app_invalidate(DIRTY_CONTENT);
        return;
    }
    if (e->key == KEY_ESCAPE) {
        if (app.filter[0] != '\0') {
            app.filter[0] = '\0';
            set_filter_changed();
        } else if (wm_standalone()) {
            app.quit = true;            /* from the console, Esc leaves */
        }
        return;
    }
    /* Type to search, as in Windows: a letter or digit starts a search. */
    if (!ctrl && !alt && e->codepoint > 0x20 && e->codepoint < 0x7F) {
        app.search_focused = true;
        search_key(e);
    }
}

static void on_pointer(const struct input_event *e)
{
    struct gfx_surface *s = wm_window_surface(app.window);
    if (s == NULL)
        return;
    struct layout l;
    layout_compute(s, &l);
    bool pressed = (e->changed & BUTTON_LEFT) && (e->buttons & BUTTON_LEFT);

    if (app.confirm_open) {
        struct gfx_rect box, end, cancel;
        dialog_rects(&l, &box, &end, &cancel);
        int hover = gfx_rect_contains(end, e->x, e->y) ? 1
                  : gfx_rect_contains(cancel, e->x, e->y) ? 2 : 0;
        if (hover != app.hover_confirm) {
            app.hover_confirm = hover;
            app_invalidate(DIRTY_ALL);
        }
        if (pressed && hover == 1) {
            end_confirmed();
        } else if (pressed && hover == 2) {
            app.confirm_open = false;
            app_invalidate(DIRTY_ALL);
        }
        return;
    }

    /* Hover over the chrome. */
    int nav = gfx_rect_contains(l.nav_menu, e->x, e->y) ? 0 : -1;
    for (int i = 0; i < PAGE_COUNT; i++)
        if (gfx_rect_contains(l.nav_items[i], e->x, e->y))
            nav = 1 + i;
    if (nav != app.hover_nav) {
        app.hover_nav = nav;
        app_invalidate(DIRTY_NAV);
    }
    bool end = gfx_rect_contains(l.end_button, e->x, e->y);
    if (end != app.hover_end) {
        app.hover_end = end;
        app_invalidate(DIRTY_CONTENT);
    }
    bool close = gfx_rect_contains(l.close, e->x, e->y);
    bool search = gfx_rect_contains(l.search, e->x, e->y);
    if (close != app.hover_close || search != app.hover_search) {
        app.hover_close = close;
        app.hover_search = search;
        app_invalidate(DIRTY_TOP);
    }

    if (pressed) {
        if (close) {
            app.quit = true;
            return;
        }
        if (search != app.search_focused) {
            app.search_focused = search;
            app_invalidate(DIRTY_TOP);
        }
        if (nav == 0) {
            app.nav_expanded = !app.nav_expanded;
            app_invalidate(DIRTY_ALL);  /* everything moves */
            return;
        }
        if (nav > 0) {
            app_set_page((enum page)(nav - 1));
            return;
        }
        if (end) {
            app_confirm_end();
            return;
        }
    }

    /* The page itself (a scroll-bar drag continues even outside it). */
    if (gfx_rect_contains(l.content, e->x, e->y) || app.dragging_thumb ||
        app.hover_row >= 0 || app.hover_column >= 0 || app.hover_perf >= 0) {
        bool changed = app.page == PAGE_PROCESSES ? processes_pointer(&l, e)
                                                  : performance_pointer(&l, e);
        if (changed)
            app_invalidate(DIRTY_CONTENT);
    }
}

/* ---------------------------------------------------------------- main -- */

static void take_sample(void)
{
    monitor_sample(&app.monitor);
    processes_refresh_view();
    app_invalidate(DIRTY_CONTENT);
}

/* ----------------------------------------------------------- settings -- */

/*
 * Task Manager's settings (settings.h; explained in
 * res/defaults/taskmgr.conf). It opens the way it was left:
 *   view.page        processes | performance
 *   view.graph       cpu | memory (the Performance page's choice)
 *   view.navigation  the left rail with labels (true) or icons only
 *   processes.sort   name, pid, status, cpu, memory, threads, handles
 *   processes.descending
 *   window.width/height
 */
static const char *const page_keys[PAGE_COUNT] = { "processes", "performance" };
static const char *const graph_keys[PERF_COUNT] = { "cpu", "memory" };
static const char *const column_keys[COLUMN_COUNT] = {
    "name", "pid", "status", "cpu", "memory", "threads", "handles",
};

#define WINDOW_W_DEFAULT 940
#define WINDOW_H_DEFAULT 640

/* The index of the setting's word in `words`, or `fallback`. */
static int setting_choice(struct settings *s, const char *section, const char *key,
                          const char *const *words, int count, int fallback)
{
    const char *word = settings_get_string(s, section, key, "");
    for (int i = 0; i < count; i++)
        if (strcmp(word, words[i]) == 0)
            return i;
    return fallback;
}

static void load_settings(struct settings *s)
{
    app.page = (enum page)setting_choice(s, "view", "page", page_keys, PAGE_COUNT,
                                         PAGE_PROCESSES);
    app.perf_item = (enum perf_item)setting_choice(s, "view", "graph", graph_keys, PERF_COUNT,
                                                   PERF_CPU);
    app.nav_expanded = settings_get_bool(s, "view", "navigation", true);
    app.sort_key = (enum column)setting_choice(s, "processes", "sort", column_keys,
                                               COLUMN_COUNT, COLUMN_NAME);
    app.sort_descending = settings_get_bool(s, "processes", "descending", false);
}

/* Write what changed (a word setting only if it differs: the user's file
 * keeps just their choices). A failure only loses the memory of it. */
static void set_word(struct settings *s, const char *section, const char *key,
                     const char *const *words, int count, int value)
{
    if (setting_choice(s, section, key, words, count, -1) != value)
        settings_set_string(s, section, key, words[value]);
}

static void save_settings(struct settings *s)
{
    set_word(s, "view", "page", page_keys, PAGE_COUNT, (int)app.page);
    set_word(s, "view", "graph", graph_keys, PERF_COUNT, (int)app.perf_item);
    set_word(s, "processes", "sort", column_keys, COLUMN_COUNT, (int)app.sort_key);
    if (settings_get_bool(s, "view", "navigation", true) != app.nav_expanded)
        settings_set_bool(s, "view", "navigation", app.nav_expanded);
    if (settings_get_bool(s, "processes", "descending", false) != app.sort_descending)
        settings_set_bool(s, "processes", "descending", app.sort_descending);
    const struct gfx_surface *surface = wm_window_surface(app.window);
    if (surface != NULL) {
        if (surface->width != settings_get_int(s, "window", "width", WINDOW_W_DEFAULT))
            settings_set_int(s, "window", "width", surface->width);
        if (surface->height != settings_get_int(s, "window", "height", WINDOW_H_DEFAULT))
            settings_set_int(s, "window", "height", surface->height);
    }
    if (settings_dirty(s))
        settings_save(s);
}

int main(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "--selftest") == 0)
        return selftest_run();
    if (argc > 1) {
        printf("usage: taskmgr              open the Task Manager\n"
               "       taskmgr --selftest   check its calculations\n");
        return 2;
    }

    ui_init();
    app.visible = true;
    struct settings *prefs = settings_open("taskmgr");     /* NULL: defaults */
    load_settings(prefs);
    app.hover_row = app.hover_column = app.hover_perf = app.hover_nav = -1;
    take_sample();                      /* the list at once; % after a second */

    int err = 0;
    int32_t width = (int32_t)settings_get_int_in(prefs, "window", "width", WINDOW_W_DEFAULT,
                                                 480, 4096);
    int32_t height = (int32_t)settings_get_int_in(prefs, "window", "height", WINDOW_H_DEFAULT,
                                                  320, 4096);
    app.window = wm_window_open("Task Manager", width, height, WM_FLAG_RESIZABLE, "taskmgr",
                                &err);
    if (app.window == NULL && (width != WINDOW_W_DEFAULT || height != WINDOW_H_DEFAULT))
        app.window = wm_window_open("Task Manager", WINDOW_W_DEFAULT, WINDOW_H_DEFAULT,
                                    WM_FLAG_RESIZABLE, "taskmgr", &err);
    if (app.window == NULL) {
        settings_close(prefs);
        printf("taskmgr: can't open a window: %s\n", error_name(err));
        return 1;
    }

    uint64_t next_sample = uptime_ms() + SAMPLE_INTERVAL_MS;
    int status = 0;
    while (!app.quit) {
        uint64_t now = uptime_ms();
        if (resample_soon && next_sample > now + 150) {
            /* Shortly after an End task: see the result without waiting
             * up to a second (the program needs a moment to finish). */
            next_sample = now + 150;
        }
        resample_soon = false;
        if (now >= next_sample) {
            take_sample();
            next_sample += SAMPLE_INTERVAL_MS;
            if (next_sample <= now)     /* we fell behind (busy): re-align */
                next_sample = now + SAMPLE_INTERVAL_MS;
        }
        if (message_active() && now >= app.message_until) {
            app.message[0] = '\0';
            app_invalidate(DIRTY_CONTENT);
        }
        flush();

        /* Sleep until the next sample, the message's end, or an event. */
        now = uptime_ms();
        uint64_t wake = next_sample;
        if (message_active() && app.message_until < wake)
            wake = app.message_until;
        uint64_t timeout = wake > now ? wake - now : 1;
        struct wm_event e;
        int r = wm_wait_event(&e, timeout);
        if (r < 0) {
            status = r;
            break;
        }
        if (r == 0)
            continue;
        switch (e.type) {
        case WM_EVENT_KEY:
            on_key(&e.input);
            break;
        case WM_EVENT_POINTER:
            on_pointer(&e.input);
            break;
        case WM_EVENT_RESIZE:
            app_invalidate(DIRTY_ALL);
            break;
        case WM_EVENT_VISIBLE:
            app.visible = e.on;
            if (e.on)
                app_invalidate(DIRTY_ALL);
            break;
        case WM_EVENT_CLOSE:
            app.quit = true;
            break;
        case WM_EVENT_GONE:
            status = -EPIPE;
            app.quit = true;
            break;
        case WM_EVENT_FOCUS:
            break;
        }
    }
    if (status != -EPIPE)
        save_settings(prefs);
    settings_close(prefs);
    wm_window_close(app.window);
    if (status == -EPIPE && wm_standalone())
        printf("taskmgr: the screen was taken back (Ctrl+Alt+Backspace)\n");
    return 0;
}

/*
 * page_wallpaper.c - Wallpaper: the picture behind the desktop.
 *
 * Two settings of the desktop (res/defaults/desktop.conf):
 *   wallpaper.file   a BMP file, or "" for none (a plain blue gradient)
 *   wallpaper.fit    fill | fit | stretch
 *
 * The pictures offered are the BMP files in /res big enough to be a
 * wallpaper (the icons there are 48x48: anything under 64 KB is skipped
 * without even opening it), and those in your home folder and its
 * Pictures folder - so a picture of your own shows up here once it is
 * copied there. A wallpaper set some other way (`config set desktop
 * wallpaper.file ...`) is added to the list too, so the list always
 * shows what is chosen.
 *
 * THUMBNAILS, IN THE BACKGROUND
 * Each picture is loaded once, when the page is first shown, and shrunk
 * to at most 256 x 160 with its own shape kept. Loading a 1920 x 1080
 * BMP takes a noticeable moment, so it is done ONE STEP AT A TIME from
 * the event loop (work()): first each folder is listed (one per step)
 * into a queue of candidate files, then one picture is loaded per step.
 * The tiles appear one by one, a spinner tile shows that more are
 * coming, and the window answers clicks all the while. A big shrink in one step
 * would skip most of the pixels (smooth scaling looks at 4 of them), so
 * it is done in halves first. The tiles crop that thumbnail to their
 * shape; the preview at the top places it the way the desktop will
 * (wallpaper_geometry in model.c uses the desktop's own rules).
 */
#include "settingsapp.h"

enum { ID_PICTURE = 1, ID_FIT };

#define MAX_PICTURES 16
#define THUMB_W      256
#define THUMB_H      160
#define MIN_FILE     (16 * 1024)   /* skips icons (9 KB); a PNG wallpaper is 30 KB+ */
#define TILE_W       148
#define TILE_H       93

struct picture {
    char               path[FILE_PATH_MAX];     /* "" = none                */
    char               label[48];
    struct gfx_surface thumb;                   /* pixels NULL: no picture  */
};

static struct picture pictures[MAX_PICTURES];
static int picture_count;

/* The background scan: folders to list, then files to load. */
#define MAX_QUEUE    32
#define FOLDERS      3              /* /res, ~, ~/Pictures                  */
static bool started;                /* the scan has begun (once per run)    */
static int folder_step;             /* next folder to list (FOLDERS: done)  */
static char queue[MAX_QUEUE][FILE_PATH_MAX];
static int queue_len, queue_next;

static const char *const fit_keys[] = { "fill", "fit", "stretch" };
static const char *const fit_labels[] = { "Fill", "Fit", "Stretch" };
static const char *const fit_notes[] = {
    "Fill: covers the whole screen; the edges that don't fit are cut off.",
    "Fit: shows all of the picture, with bands of colour beside it.",
    "Stretch: pulled to the screen's shape, even if that distorts it.",
};

/* Before the wallpapers became PNG files they were /res/wallpaper.bmp,
 * dusk.bmp and aurora.bmp; a setting saved then still finds its picture. */
static const char *current_wallpaper_name(const char *file)
{
    static const char *const renamed[][2] = {
        { "/res/wallpaper.bmp", "/res/wallpaper.png" },
        { "/res/dusk.bmp", "/res/dusk.png" },
        { "/res/aurora.bmp", "/res/aurora.png" },
    };
    for (size_t i = 0; i < sizeof renamed / sizeof renamed[0]; i++)
        if (strcmp(file, renamed[i][0]) == 0)
            return renamed[i][1];
    return file;
}

/* A picture the wallpaper can be: by its name's ending. */
static bool is_picture_name(const char *name)
{
    static const char *const endings[] = { ".bmp", ".png", ".jpg", ".jpeg", ".gif" };
    size_t n = strlen(name);
    for (size_t i = 0; i < sizeof endings / sizeof endings[0]; i++) {
        size_t e = strlen(endings[i]);
        if (n <= e)
            continue;
        size_t k = 0;
        while (k < e && (name[n - e + k] | 0x20) == endings[i][k])
            k++;
        if (k == e)
            return true;
    }
    return false;
}

static const char *current_file(void)
{
    return current_wallpaper_name(settings_get_string(app.desktop, "wallpaper", "file",
                                                      "/res/wallpaper.png"));
}

static int current_fit(void)
{
    const char *fit = settings_get_string(app.desktop, "wallpaper", "fit", "fill");
    for (int i = 0; i < 3; i++)
        if (strcmp(fit, fit_keys[i]) == 0)
            return i;
    return 0;
}

/* "/res/dusk.png" -> "Dusk"; Kovalen's own wallpaper (Glass Waves, the
 * default) is called "Kovalen". */
static void label_of(const char *path, char *out, size_t size)
{
    if (strcmp(path, "/res/wallpaper.png") == 0) {
        strlcpy(out, "Kovalen", size);
        return;
    }
    const char *name = path;
    for (const char *p = path; *p != '\0'; p++)
        if (*p == '/')
            name = p + 1;
    strlcpy(out, name, size);
    if (is_picture_name(out))
        for (size_t k = strlen(out); k > 1; k--)
            if (out[k - 1] == '.') {
                out[k - 1] = '\0';
                break;
            }
    /* Kovalen's own pictures have plain names: "northern-lights" reads as
     * "Northern Lights". A picture of the user's keeps its name as it is. */
    if (strncmp(path, "/res/", 5) == 0) {
        bool start = true;
        for (char *c = out; *c != '\0'; c++) {
            if (*c == '-' || *c == '_') {
                *c = ' ';
                start = true;
            } else {
                if (start && *c >= 'a' && *c <= 'z')
                    *c = (char)(*c - 'a' + 'A');
                start = false;
            }
        }
    }
    if (strncmp(path, "/res/", 5) == 0 && out[0] >= 'a' && out[0] <= 'z')
        out[0] = (char)(out[0] - 'a' + 'A');
}

/* Shrink `image` to fit THUMB_W x THUMB_H, keeping its shape. */
static bool make_thumbnail(struct gfx_surface *image, struct gfx_surface *out)
{
    int32_t w = image->width, h = image->height;
    int32_t tw = THUMB_W, th = (int32_t)((int64_t)h * THUMB_W / w);
    if (th > THUMB_H) {
        th = THUMB_H;
        tw = (int32_t)((int64_t)w * THUMB_H / h);
    }
    if (tw < 1)
        tw = 1;
    if (th < 1)
        th = 1;
    /* Halve while more than twice too big. */
    struct gfx_surface current = *image;
    bool owned = false;
    while (current.width >= tw * 4 && current.height >= th * 4) {
        struct gfx_surface half;
        if (gfx_surface_alloc(&half, current.width / 2, current.height / 2) < 0)
            break;
        gfx_blit_scaled(&half, gfx_surface_rect(&half), &current, gfx_surface_rect(&current),
                        GFX_SCALE_SMOOTH);
        if (owned)
            gfx_surface_free(&current);
        current = half;
        owned = true;
    }
    bool ok = gfx_surface_alloc(out, tw, th) == 0;
    if (ok)
        gfx_blit_scaled(out, gfx_surface_rect(out), &current, gfx_surface_rect(&current),
                        GFX_SCALE_SMOOTH);
    if (owned)
        gfx_surface_free(&current);
    return ok;
}

static bool known(const char *path)
{
    for (int i = 0; i < picture_count; i++)
        if (strcmp(pictures[i].path, path) == 0)
            return true;
    return false;
}

static void add_picture(const char *path)
{
    if (picture_count >= MAX_PICTURES || known(path))
        return;
    struct gfx_surface image;
    if (gfx_image_load(path, &image, NULL) < 0)
        return;
    struct picture *p = &pictures[picture_count];
    if (image.width >= 160 && image.height >= 100 && make_thumbnail(&image, &p->thumb)) {
        strlcpy(p->path, path, sizeof p->path);
        label_of(path, p->label, sizeof p->label);
        picture_count++;
    }
    gfx_surface_free(&image);
}

static bool queued(const char *path)
{
    for (int i = queue_next; i < queue_len; i++)
        if (strcmp(queue[i], path) == 0)
            return true;
    return false;
}

/* Remember a file to load in a later step (once). */
static void enqueue(const char *path)
{
    if (known(path) || queued(path))
        return;
    if (queue_len == MAX_QUEUE && queue_next > 0) {
        /* Make room: drop what has been loaded already. */
        memmove(queue, queue + queue_next, (size_t)(queue_len - queue_next) * sizeof queue[0]);
        queue_len -= queue_next;
        queue_next = 0;
    }
    if (queue_len < MAX_QUEUE)
        strlcpy(queue[queue_len++], path, sizeof queue[0]);
}

/* Every big-enough picture in a folder goes into the queue. */
static void list_folder(const char *folder)
{
    int dir = file_open(folder, FILE_READ | FILE_DIRECTORY);
    if (dir < 0)
        return;                     /* no Pictures folder: nothing to do */
    struct file_entry entry;
    while (queue_len < MAX_QUEUE && dir_read(dir, &entry) == 1) {
        if (entry.type != FILE_TYPE_FILE || entry.size < MIN_FILE || !is_picture_name(entry.name))
            continue;
        /* The login screen's own picture (Glass Waves with the logo
         * moved up) is not a wallpaper to choose. */
        if (strcmp(folder, "/res") == 0 && strcmp(entry.name, "login.png") == 0)
            continue;
        char path[FILE_PATH_MAX];
        if (snprintf(path, sizeof path, "%s/%s", folder, entry.name) >= (int)sizeof path)
            continue;
        enqueue(path);
    }
    handle_close(dir);
}

static bool loading(void)
{
    return started && (folder_step < FOLDERS || queue_next < queue_len);
}

/* One step: list one folder, or load one picture. */
static uint64_t work(uint64_t now)
{
    if (!loading())
        return UINT64_MAX;
    if (folder_step < FOLDERS) {
        int step = folder_step++;
        if (step == 0) {
            list_folder("/res");
        } else {
            struct account_entry me;
            if (identity(&me) == 0) {
                char folder[FILE_PATH_MAX];
                snprintf(folder, sizeof folder, step == 1 ? "/home/%s" : "/home/%s/Pictures",
                         me.name);
                list_folder(folder);
            }
        }
    } else {
        add_picture(queue[queue_next++]);
        app_redraw();               /* a new tile (or the end of the spinner) */
    }
    if (loading())
        app_animate();
    return loading() ? now : UINT64_MAX;
}

static void enter(void)
{
    if (!started) {
        started = true;
        picture_count = 1;                  /* [0] is "None" */
        strlcpy(pictures[0].label, "None", sizeof pictures[0].label);
        enqueue("/res/wallpaper.png");      /* Kovalen's own first */
    }
    /* A wallpaper chosen elsewhere joins the list - loaded next, so the
     * preview is soon right. */
    const char *file = current_file();
    if (file[0] != '\0' && !known(file) && !queued(file)) {
        enqueue(file);
        if (queue_len - 1 > queue_next) {
            char path[FILE_PATH_MAX];
            strlcpy(path, queue[queue_len - 1], sizeof path);
            memmove(queue + queue_next + 1, queue + queue_next,
                    (size_t)(queue_len - 1 - queue_next) * sizeof queue[0]);
            strlcpy(queue[queue_next], path, sizeof queue[0]);
        }
    }
    if (loading())
        app_work_soon();
}

static int selected_index(void)
{
    const char *file = current_file();
    if (file[0] == '\0')
        return 0;
    for (int i = 1; i < picture_count; i++)
        if (strcmp(pictures[i].path, file) == 0)
            return i;
    return -1;
}

/* What the desktop draws with no picture (desktop/main.c). */
static void draw_plain(struct gfx_surface *s, struct gfx_rect r)
{
    gfx_fill_gradient(s, r, gfx_rgb(0x1B, 0x5A, 0x9C), gfx_rgb(0x0A, 0x24, 0x48), GFX_VERTICAL);
}

/* A picture's thumbnail placed into r the desktop's way. */
static void draw_placed(struct gfx_surface *s, struct gfx_rect r, const struct picture *p,
                        const char *fit)
{
    draw_plain(s, r);
    if (p == NULL || p->thumb.pixels == NULL)
        return;
    struct gfx_rect src, dst;
    wallpaper_geometry(p->thumb.width, p->thumb.height, r.w, r.h, fit, &src, &dst);
    dst.x += r.x;
    dst.y += r.y;
    gfx_blit_scaled(s, dst, &p->thumb, src, GFX_SCALE_SMOOTH);
}

/* The preview: a little screen with the wallpaper as it will be, and the
 * panel or taskbar of the chosen layout over it. */
static void draw_screen(struct gfx_surface *s, struct gfx_rect r, const struct picture *p,
                        const char *fit)
{
    gfx_fill_round_rect(s, gfx_rect_inset(r, 5), 8, gfx_rgb(0x15, 0x15, 0x15));
    gfx_draw_round_rect(s, gfx_rect_inset(r, 5), 8, 1, gfx_rgba(0x80, 0x80, 0x80, 0x60));
    struct gfx_rect saved = s->clip;
    gfx_set_clip(s, gfx_rect_intersect(saved, r));
    draw_placed(s, r, p, fit);
    bool pantheon = strcmp(settings_get_string(app.desktop, "layout", "style", "pantheon"),
                           "classic") != 0;
    if (pantheon)
        gfx_fill_rect(s, gfx_rect_make(r.x, r.y, r.w, 7), gfx_rgba(0x14, 0x14, 0x14, 0xE0));
    else
        gfx_fill_rect(s, gfx_rect_make(r.x, r.y + r.h - 9, r.w, 9),
                      gfx_rgba(0x16, 0x26, 0x3A, 0xE0));
    s->clip = saved;
}

static void draw_tile(struct gfx_surface *s, struct gfx_rect tile, int index, bool selected)
{
    const struct picture *p = &pictures[index];
    struct gfx_rect img = gfx_rect_make(tile.x, tile.y, TILE_W, TILE_H);
    bool hover = control_hovered(ID_PICTURE, index);
    struct gfx_rect saved = s->clip;
    gfx_set_clip(s, gfx_rect_intersect(saved, img));
    draw_placed(s, img, index == 0 ? NULL : p, "fill");
    s->clip = saved;
    /* Round the corners off by painting the background over them. */
    gfx_draw_round_rect(s, gfx_rect_inset(img, 3), 9, 3, COLOR_CONTENT);
    if (selected) {
        gfx_draw_round_rect(s, gfx_rect_inset(img, 3), 9, 2, COLOR_ACCENT);
        draw_check_badge(s, (float)(img.x + img.w - 13), (float)(img.y + 13), 8.0f);
    } else {
        gfx_draw_round_rect(s, img, 6, 1,
                            hover ? gfx_rgba(0xFF, 0xFF, 0xFF, 0x90)
                                  : gfx_rgba(0xFF, 0xFF, 0xFF, 0x20));
    }
    if (index == 0)
        gfx_draw_text_in(s, fonts.normal, img, "No picture", GFX_ALIGN_CENTER,
                         gfx_rgba(0xFF, 0xFF, 0xFF, 0xC0));
    gfx_draw_text_in(s, selected ? fonts.bold : fonts.normal,
                     gfx_rect_make(tile.x, img.y + img.h + 6, TILE_W, 18), p->label,
                     GFX_ALIGN_CENTER, selected ? COLOR_TEXT : COLOR_TEXT_2);
    if (control_focused(ID_PICTURE, index) && controls.focus_visible)
        draw_focus_ring(s, gfx_rect_inset(img, 2), 8);
    control_add(gfx_rect_make(tile.x, tile.y, TILE_W, TILE_H + 26), ID_PICTURE, index,
                CONTROL_CHOICE, true);
}

static int32_t draw(struct gfx_surface *s, struct gfx_rect area)
{
    int32_t x = area.x, w = area.w, y = area.y;
    int selected = selected_index();
    int fit = current_fit();
    const char *file = current_file();

    /* The current choice: preview, name, and how it fits. */
    int32_t screen_w = app.screen_w > 0 ? app.screen_w : 16;
    int32_t screen_h = app.screen_h > 0 ? app.screen_h : 10;
    int32_t pw = w >= 520 ? 216 : 150;
    int32_t ph = (int32_t)((int64_t)pw * screen_h / screen_w);
    struct gfx_rect card = gfx_rect_make(x, y, w, ph + 40);
    draw_card(s, card);
    struct gfx_rect screen = gfx_rect_make(x + 22, y + 20, pw, ph);
    draw_screen(s, screen, selected > 0 ? &pictures[selected] : NULL, fit_keys[fit]);
    int32_t tx = screen.x + screen.w + 26, tw = x + w - 18 - tx;
    int32_t ty = y + 22;
    char pending[48];
    const char *title = "A picture that can't be shown";
    if (selected >= 0) {
        title = pictures[selected].label;
    } else if (loading()) {
        label_of(file, pending, sizeof pending);
        title = pending;            /* its thumbnail is on the way */
    }
    gfx_draw_text_fit(s, fonts.medium, tx, ty, title, tw, COLOR_TEXT);
    ty += fonts.medium->line_height + 2;
    gfx_draw_text_fit(s, fonts.small, tx, ty,
                      file[0] != '\0' ? file : "The plain blue gradient", tw, COLOR_TEXT_3);
    ty += fonts.small->line_height + 14;
    if (selected != 0) {
        struct gfx_rect seg = ui_segmented(s, tx + segmented_width(fit_labels, 3), ty + 15,
                                           ID_FIT, fit_labels, 3, fit, true);
        anchor_add("How it fits", seg);
    }
    anchor_add("Current wallpaper", card);
    y += card.h + GAP_AFTER_CARD;
    if (selected != 0)
        y = draw_note(s, x, y, w, fit_notes[fit]) + GAP_SECTION;
    else
        y += GAP_SECTION - GAP_AFTER_CARD;

    /* Every picture there is. */
    y = draw_heading(s, x, y, w, "Pictures");
    int32_t gap = 18;
    int columns = (w + gap) / (TILE_W + gap);
    if (columns < 1)
        columns = 1;
    for (int i = 0; i < picture_count; i++) {
        int32_t tx2 = x + (i % columns) * (TILE_W + gap);
        int32_t ty2 = y + (i / columns) * (TILE_H + 26 + gap);
        draw_tile(s, gfx_rect_make(tx2, ty2, TILE_W, TILE_H + 26), i, i == selected);
    }
    int tiles = picture_count;
    if (loading()) {
        /* One more tile: a spinner while pictures are still coming. */
        int32_t tx2 = x + (tiles % columns) * (TILE_W + gap);
        int32_t ty2 = y + (tiles / columns) * (TILE_H + 26 + gap);
        struct gfx_rect img = gfx_rect_make(tx2, ty2, TILE_W, TILE_H);
        gfx_draw_round_rect(s, img, 6, 1, gfx_rgba(0xFF, 0xFF, 0xFF, 0x20));
        draw_spinner(s, (float)(img.x + img.w / 2), (float)(img.y + img.h / 2), 10.0f);
        gfx_draw_text_in(s, fonts.normal, gfx_rect_make(tx2, img.y + img.h + 6, TILE_W, 18),
                         "Loading...", GFX_ALIGN_CENTER, COLOR_TEXT_3);
        app_animate();
        tiles++;
    }
    y += ((tiles + columns - 1) / columns) * (TILE_H + 26 + gap);
    y = draw_note(s, x, y, w,
                  "Copy a picture (BMP, PNG, JPEG or GIF) into your home folder (or its Pictures folder) to see "
                  "it here. The desktop shows a new wallpaper within two seconds.");
    return y - area.y;
}

static void activate(int id, int value)
{
    if (id == ID_PICTURE && value >= 0 && value < picture_count) {
        if (value == selected_index())
            return;
        settings_set_string(app.desktop, "wallpaper", "file", pictures[value].path);
        app_save_desktop();
    } else if (id == ID_FIT && value >= 0 && value < 3) {
        if (value == current_fit())
            return;
        settings_set_string(app.desktop, "wallpaper", "fit", fit_keys[value]);
        app_save_desktop();
    }
    app_redraw();
}

const struct page page_wallpaper = {
    .name = "Wallpaper",
    .key = "wallpaper",
    .keywords = "Desktop picture=Pictures|Background=Pictures|Pictures|"
                "Fill=How it fits|Fit=How it fits|Stretch=How it fits|How it fits|"
                "Current wallpaper",
    .icon = ICON_WALLPAPER,
    .enter = enter,
    .draw = draw,
    .activate = activate,
    .work = work,
};

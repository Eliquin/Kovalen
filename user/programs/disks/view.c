/*
 * view.c - the Disks window through the toolkit (kui, TK4c): the state
 * (struct disks_app, main.c) becomes an element tree each frame.
 *
 *   tool bar   kui tool buttons (an icon in its own colour, the label);
 *              one that can't be done now is disabled, and its tooltip
 *              says why (it was the status bar's hint before TK4c)
 *   left       the disks: a kui list, 58-point items 4 apart; each item's
 *              face is Disks' own (a style class: the accent when chosen,
 *              as look_nav_item) and its content a painter (bus icon,
 *              model, size, lock, busy dot)
 *   right      the header (a painter), the banners (Disks' own rows: a
 *              tinted card, an icon, the text, Retry / Discard buttons),
 *              the message, the partition map (a kui share bar: hatched
 *              free space, a face per partition whose content is a
 *              painter), the table (a header row and a kui list of rows
 *              whose cells are painted)
 *   bottom     the status bar: disks, or the job's phase and progress
 *   on top     the context menu (kui menu items with Disks' icon in a
 *              template of its own) and the dialogs (kui text boxes,
 *              switches, a drop-down that steps through the types)
 *
 * The painters draw exactly what the window drew before the move (ui.c's
 * icons, the same fonts and places), so the reference pictures stay as
 * they were where the toolkit's own controls aren't involved.
 */
#include "disks.h"
#include "gfx/system.h"

/* ------------------------------------------------------------ the ids -- */

kui_id disks_id(const char *const *path, size_t count)
{
    kui_id id = kui_child_id(0, kui_key("kui-root"));
    for (size_t i = 0; i < count; i++)
        id = kui_child_id(id, kui_key(path[i]));
    return id;
}

/* ---------------------------------------------- icons, templates, class -- */

/* Each action's icon, white on nothing (16 x 16): a tool button and a menu
 * item draw it as a shape in their colour. */
static struct gfx_surface icons[ACT_COUNT];
static bool icons_made;
static uint32_t menu_template;          /* a menu item with Disks' icon     */

/* The disks' items: the accent when chosen, focused or not (look_nav_item),
 * the hover tint, 7-point corners. */
static const struct kui_setter disk_item_look[] = {
    KUI_SET(0, 0, KUI_PR_RADIUS, KUI_V_SIZE, KUI_S_RADIUS),
    KUI_SET_TOKEN(KUI_ST_CHECKED, KUI_PR_BACKGROUND, KUI_C_ACCENT),
    KUI_SET_TOKEN(KUI_ST_CHECKED | KUI_ST_AWAY, KUI_PR_BACKGROUND, KUI_C_ACCENT),
};

static int make_icons(void)
{
    if (icons_made)
        return 0;
    for (int a = 0; a < ACT_COUNT; a++) {
        if (gfx_surface_alloc(&icons[a], 16, 16) < 0) {
            for (int b = 0; b < a; b++)
                gfx_surface_free(&icons[b]);
            return -ENOMEM;
        }
        gfx_fill_rect(&icons[a], gfx_rect_make(0, 0, 16, 16), 0);
        icon_action(&icons[a], 0, 0, 16, (enum action)a, gfx_rgb(0xFF, 0xFF, 0xFF));
    }
    icons_made = true;
    return 0;
}

void disks_view_free(void)
{
    if (!icons_made)
        return;
    for (int a = 0; a < ACT_COUNT; a++)
        gfx_surface_free(&icons[a]);
    icons_made = false;
}

/* The menu item: the toolkit's, with the check mark's room holding the
 * action's icon (in the secondary grey; the toolkit greys it when the
 * item is disabled), as Disks' menu always had. */
static int add_menu_template(kui_ui *ui)
{
    const struct kui_template *base = kui_template_builtin(KUI_MENU_ITEM, 0);
    if (base == NULL || base->part_count > KUI_TEMPLATE_PARTS)
        return -EINVAL;
    struct kui_part parts[KUI_TEMPLATE_PARTS];
    uint32_t n = 0;
    bool replaced = false;
    for (uint32_t i = 0; i < base->part_count; i++) {
        parts[n] = base->parts[i];
        if (!replaced && parts[n].kind == KUI_MARK) {
            /* the 22-point check becomes a 22-point room for the icon */
            struct kui_part icon = {
                .kind = KUI_IMAGE, .depth = parts[n].depth, .show = KUI_SHOW_IMAGE,
                .props = { .size = sizeof(struct kui_props), .width = KUI_FIXED(22),
                           .height = KUI_FIXED(16), .color = KUI_TOKEN(KUI_C_TEXT_2) },
            };
            parts[n] = icon;
            replaced = true;
        }
        n++;
    }
    if (!replaced)
        return -EINVAL;
    struct kui_template t = { sizeof t, "disks-menu-item", parts, n };
    return kui_template_add(ui, &t, &menu_template);
}

int disks_templates(kui_app *a)
{
    kui_ui *ui = kui_app_ui(a);
    int err = make_icons();
    if (err < 0)
        return err;
    err = kui_class_add(ui, "disk-item", disk_item_look,
                        sizeof disk_item_look / sizeof disk_item_look[0]);
    if (err < 0)
        return err;
    return add_menu_template(ui);
}

/* ----------------------------------------------------------- painters -- */

/* The painters draw in the theme's colours and fonts and at the window's
 * scale (K481): PX scales a size in points, INK and FONT read the theme.
 * Each painter has `theme` and `scale` in its arguments. At the dark theme
 * and 100% they draw exactly what the window drew before the move. */
#define PX(n)   kui_scaled((n), scale)
#define INK(t)  kui_theme_color(theme, KUI_C_##t)
#define FONT(t) kui_theme_font(theme, KUI_F_##t, scale)

/* The violet of a protected partition's shield, readable on both grounds. */
#define SHIELD_COLOR gfx_rgb(0xB9, 0x8C, 0xF0)

/* Standalone (no desktop): the app's name at the tool bar's left. */
static void paint_title(void *user, struct gfx_surface *s, struct gfx_rect r,
                        const struct kui_theme *theme, uint32_t scale)
{
    (void)user;
    icon_bus(s, r.x + PX(14), r.y + PX(16), PX(16), DISK_BUS_SATA, INK(TEXT));
    gfx_draw_text_in(s, FONT(STRONG), gfx_rect_make(r.x + PX(38), r.y, PX(80), r.h), "Disks",
                     GFX_ALIGN_LEFT, INK(TEXT));
}

/* ... and its own close button (red under the pointer). */
static void paint_close(void *user, struct gfx_surface *s, struct gfx_rect r,
                        const struct kui_theme *theme, uint32_t scale, uint32_t state)
{
    (void)user;
    bool hot = state & (KUI_ST_HOT | KUI_ST_PRESSED | KUI_ST_FOCUSED);
    if (hot)
        gfx_fill_rect(s, r, INK(DANGER));
    icon_close(s, r.x + PX(15), r.y + PX(12), PX(16), hot ? INK(ON_ACCENT) : INK(TEXT));
}

/* A disk's item: the bus, the model, "name - size - bus", a lock when it
 * is read-only, a green dot while it is busy. A chosen item lies on the
 * accent, so its text is the accent's ink. */
static void paint_disk(void *user, struct gfx_surface *s, struct gfx_rect row,
                       const struct kui_theme *theme, uint32_t scale)
{
    size_t i = (size_t)(uintptr_t)user;
    if (i >= app.disk_count)
        return;
    const struct disk_info *d = &app.disks[i];
    bool selected = (int)i == app.disk;
    uint32_t ink = selected ? INK(ON_ACCENT) : INK(TEXT);
    icon_bus(s, row.x + PX(12), row.y + (row.h - PX(24)) / 2, PX(24), d->bus, ink);
    int32_t tx = row.x + PX(46), tw = row.w - PX(46 + 30);
    gfx_draw_text_fit(s, FONT(STRONG), tx, row.y + PX(9), d->model[0] ? d->model : d->name, tw,
                      ink);
    char size[24], line[64];
    format_size(d->sectors * DISK_SECTOR, size, sizeof size);
    snprintf(line, sizeof line, "%s  -  %s  -  %s", d->name, size, bus_name(d->bus));
    gfx_draw_text_fit(s, FONT(CAPTION), tx, row.y + PX(32), line, tw,
                      selected ? ink : INK(TEXT_2));
    if (d->flags & DISK_READ_ONLY)
        icon_lock(s, row.x + row.w - PX(26), row.y + PX(10), PX(14),
                  selected ? ink : INK(WARNING));
    if (d->flags & DISK_BUSY)
        gfx_fill_circle(s, (float)(row.x + row.w - PX(19)), (float)(row.y + PX(40)),
                        3.0f * (float)scale / 100.0f, INK(GOOD));
}

static void paint_header(void *user, struct gfx_surface *s, struct gfx_rect h,
                         const struct kui_theme *theme, uint32_t scale)
{
    (void)user;
    const struct disk_info *d = &app.layout.info;
    int32_t tx = h.x + PX(56), tw = h.w - PX(56);
    icon_bus(s, h.x, h.y + PX(8), PX(40), d->bus, INK(TEXT));
    gfx_draw_text_fit(s, FONT(TITLE), tx, h.y + PX(4), d->model[0] ? d->model : d->name, tw,
                      INK(TEXT));
    char size[24], line[200];
    format_size(d->sectors * DISK_SECTOR, size, sizeof size);
    snprintf(line, sizeof line, "%s  -  %s  -  %s  -  %s%s%s", d->name, size, bus_name(d->bus),
             table_name(d->table), d->flags & DISK_REMOVABLE ? "  -  removable" : "",
             d->flags & DISK_WAITING ? "  -  went away, waiting for it to come back" : "");
    gfx_draw_text_fit(s, FONT(BODY), tx, h.y + PX(32), line, tw, INK(TEXT_2));
    if (d->table == DISK_TABLE_GPT) {
        const uint8_t *g = d->guid;     /* the usual text form (mixed-endian) */
        snprintf(line, sizeof line,
                 "Disk GUID %02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X"
                 "  -  %u of %u entries used", g[3], g[2], g[1], g[0], g[5], g[4], g[7], g[6],
                 g[8], g[9], g[10], g[11], g[12], g[13], g[14], g[15], d->used_entries,
                 d->max_entries);
    } else if (d->table == DISK_TABLE_MBR) {
        snprintf(line, sizeof line, "Disk signature %08X  -  %u of 4 primary entries used",
                 d->mbr_signature, d->used_entries);
    } else {
        line[0] = '\0';
    }
    gfx_draw_text_fit(s, FONT(CAPTION), tx, h.y + PX(54), line, tw, INK(TEXT_3));
}

/* A banner's sign: a lock or a shield in the banner's colour. The
 * painter's user is the banner's colour token, with BANNER_LOCK for the
 * lock. */
#define BANNER_LOCK 0x100u
static void paint_banner_icon(void *user, struct gfx_surface *s, struct gfx_rect r,
                              const struct kui_theme *theme, uint32_t scale)
{
    uint32_t v = (uint32_t)(uintptr_t)user;
    uint32_t color = kui_theme_color(theme, (enum kui_color_token)(v & 0xFFu));
    if (v & BANNER_LOCK)
        icon_lock(s, r.x + PX(12), r.y + (r.h - PX(14)) / 2, PX(14), color);
    else
        icon_shield(s, r.x + PX(11), r.y + (r.h - PX(16)) / 2, PX(16), color);
}

static void paint_badge(void *user, struct gfx_surface *s, struct gfx_rect r,
                        const struct kui_theme *theme, uint32_t scale)
{
    (void)user, (void)theme;
    look_badge(s, r.x + PX(10), r.y + (r.h - PX(18)) / 2, PX(18),
               app.message_error ? LOOK_BADGE_ERROR : LOOK_BADGE_INFO);
}

/* A share of the map: "Free" and its size, or the partition's name, size
 * and file system, a shield (protected) or a green dot (mounted). The
 * shares' faces are the partitions' colours laid thinly over the window's
 * ground, so they are dark in the dark theme and pale in the light one:
 * the text takes the theme's own text colours. */
static void paint_share(void *user, struct gfx_surface *s, struct gfx_rect r,
                        const struct kui_theme *theme, uint32_t scale)
{
    size_t i = (size_t)(uintptr_t)user;
    if (i >= app.map_count)
        return;
    const struct item *it = &app.map[i];
    char size[24];
    format_size(it->sectors * DISK_SECTOR, size, sizeof size);
    int32_t tx = r.x + PX(6), tw = r.w - PX(12);
    if (it->kind == ITEM_GAP) {         /* on the share bar's free ground */
        gfx_draw_text_in(s, FONT(CAPTION), gfx_rect_make(tx, r.y + PX(8), tw, PX(18)), "Free",
                         GFX_ALIGN_LEFT, INK(TEXT_2));
        gfx_draw_text_in(s, FONT(CAPTION), gfx_rect_make(tx, r.y + PX(28), tw, PX(18)), size,
                         GFX_ALIGN_LEFT, INK(TEXT_3));
        return;
    }
    const struct disk_part *p = &app.layout.parts[it->index];
    const char *title = p->label[0] ? p->label : p->name[0] ? p->name
                      : p->device[0] ? p->device : "Partition";
    gfx_draw_text_in(s, FONT(STRONG), gfx_rect_make(tx, r.y + PX(9), tw, PX(18)), title,
                     GFX_ALIGN_LEFT, INK(TEXT));
    char line[64];
    snprintf(line, sizeof line, "%s %s", size, p->fs != DISK_FS_NONE ? fs_name(p->fs) : "");
    gfx_draw_text_in(s, FONT(CAPTION), gfx_rect_make(tx, r.y + PX(30), tw, PX(16)), line,
                     GFX_ALIGN_LEFT, INK(TEXT_2));
    if (p->flags & DPART_PROTECTED)
        icon_shield(s, r.x + r.w - PX(20), r.y + r.h - PX(24), PX(14), INK(TEXT));
    else if (p->flags & DPART_MOUNTED)
        gfx_fill_circle(s, (float)(r.x + r.w - PX(12)), (float)(r.y + r.h - PX(16)),
                        3.0f * (float)scale / 100.0f, INK(GOOD));
}

/* The table's columns: header text and share of the width (in 1/100). */
static const struct { const char *title; int share; } columns[] = {
    { "Device", 12 }, { "Label / name", 17 }, { "Type", 19 }, { "File system", 11 },
    { "Size", 9 }, { "Used", 15 }, { "Mounted at", 17 },
};
#define COLUMN_COUNT (sizeof columns / sizeof columns[0])

/* The columns' left edges in a row `width` wide, with a 12-unit margin at
 * each end (`margin`: 12 points, in the row's units). */
static void column_x(int32_t width, int32_t margin, int32_t *x)
{
    x[0] = margin;
    for (size_t c = 0; c < COLUMN_COUNT; c++)
        x[c + 1] = x[c] + (width - 2 * margin) * columns[c].share / 100;
}
/* A table row's cells. */
static void row_cells(const struct item *it, char cell[COLUMN_COUNT][96])
{
    memset(cell, 0, COLUMN_COUNT * sizeof cell[0]);
    char size[24];
    format_size(it->sectors * DISK_SECTOR, size, sizeof size);
    if (it->kind == ITEM_GAP) {
        strlcpy(cell[0], "-", sizeof cell[0]);
        strlcpy(cell[1], "Free space", sizeof cell[1]);
        strlcpy(cell[4], size, sizeof cell[4]);
        return;
    }
    const struct disk_part *p = &app.layout.parts[it->index];
    bool child = (p->flags & DPART_LOGICAL) != 0;
    snprintf(cell[0], sizeof cell[0], "%s%s", child ? "  " : "", p->device[0] ? p->device : "-");
    if (p->label[0] && p->name[0])
        snprintf(cell[1], sizeof cell[1], "%s (%s)", p->label, p->name);
    else
        strlcpy(cell[1], p->label[0] ? p->label : p->name, sizeof cell[1]);
    strlcpy(cell[2], p->type_name, sizeof cell[2]);
    strlcpy(cell[3], p->flags & DPART_EXTENDED ? "" : fs_name(p->fs), sizeof cell[3]);
    strlcpy(cell[4], size, sizeof cell[4]);
    if ((p->flags & DPART_FREE_KNOWN) && p->fs_bytes >= p->fs_free) {
        char used[24];
        format_size(p->fs_bytes - p->fs_free, used, sizeof used);
        uint64_t pct = p->fs_bytes ? (p->fs_bytes - p->fs_free) * 100 / p->fs_bytes : 0;
        snprintf(cell[5], sizeof cell[5], "%s (%lu%%)", used, (unsigned long)pct);
    }
    strlcpy(cell[6], p->mount, sizeof cell[6]);
    if (p->flags & DPART_SYSTEM) {
        size_t n = strlen(cell[6]);
        strlcpy(cell[6] + n, " (/home)", sizeof cell[6] - n);
    }
    if (p->flags & DPART_FS_DIRTY) {
        size_t n = strlen(cell[3]);
        strlcpy(cell[3] + n, " (dirty)", sizeof cell[3] - n);
    }
}

static void paint_row(void *user, struct gfx_surface *s, struct gfx_rect row,
                      const struct kui_theme *theme, uint32_t scale)
{
    size_t i = (size_t)(uintptr_t)user;
    if (i >= app.item_count)
        return;
    const struct item *it = &app.items[i];
    char cell[COLUMN_COUNT][96];
    row_cells(it, cell);
    uint32_t color = it->kind == ITEM_GAP ? INK(TEXT_2) : INK(TEXT);
    int32_t x[COLUMN_COUNT + 1];
    column_x(row.w, PX(12), x);
    bool shield = it->kind == ITEM_PART &&
                  (app.layout.parts[it->index].flags & DPART_PROTECTED);
    for (size_t c = 0; c < COLUMN_COUNT; c++) {
        int32_t cx = row.x + x[c], cw = x[c + 1] - x[c] - PX(8);
        if (c == 0 && shield) {
            icon_shield(s, cx, row.y + PX(8), PX(14), SHIELD_COLOR);
            cx += PX(18);
            cw -= PX(18);
        }
        gfx_draw_text_in(s, c == 0 ? FONT(STRONG) : FONT(BODY),
                         gfx_rect_make(cx, row.y, cw, row.h), cell[c], GFX_ALIGN_LEFT, color);
    }
}

/* Under the rows: why the selected partition is protected. */
static void paint_note(void *user, struct gfx_surface *s, struct gfx_rect r,
                       const struct kui_theme *theme, uint32_t scale)
{
    (void)user;
    const struct disk_part *p = disks_selected_part();
    if (p == NULL)
        return;
    char text[160];
    snprintf(text, sizeof text, "%s is protected: %s. Deleting or formatting it needs its "
             "name typed.", p->device, p->why_protected);
    icon_shield(s, r.x + PX(12), r.y + PX(4), PX(14), SHIELD_COLOR);
    gfx_draw_text_fit(s, FONT(BODY), r.x + PX(34), r.y + PX(2), text, r.w - PX(40),
                      INK(TEXT_2));
}

/* The status bar's progress: a 180-point bar and the percent. */
static void paint_progress(void *user, struct gfx_surface *s, struct gfx_rect r,
                           const struct kui_theme *theme, uint32_t scale)
{
    (void)user;
    struct gfx_rect bar = gfx_rect_make(r.x, r.y + (r.h - PX(6)) / 2, PX(180), PX(6));
    int32_t radius = PX(3);
    gfx_fill_round_rect(s, bar, radius, INK(PROGRESS_TRACK));
    uint32_t permille = app.job_active ? app.job.progress : 0;
    if (permille > 1000)
        permille = 1000;
    gfx_fill_round_rect(s, gfx_rect_make(bar.x, bar.y, (int32_t)(bar.w * permille / 1000),
                                         bar.h), radius, INK(ACCENT));
    char pct[16];
    snprintf(pct, sizeof pct, "%u%%", permille / 10);
    gfx_draw_text_in(s, FONT(CAPTION), gfx_rect_make(bar.x + bar.w + PX(8), r.y, PX(60), r.h),
                     pct, GFX_ALIGN_LEFT, INK(TEXT_2));
}

/* ------------------------------------------------------------ tool bar -- */

/* What the tool bar offers, left to right. Mount / Unmount share a place. */
static const enum action toolbar[] = {
    ACT_CREATE, ACT_DELETE, ACT_FORMAT, ACT_RESIZE, ACT_MERGE, ACT_CHECK, ACT_MOUNT,
    ACT_EDIT, ACT_NEW_TABLE,
};
#define TOOL_COUNT (sizeof toolbar / sizeof toolbar[0])

/* A label's width in points: the theme's body font at 100%, so a larger
 * text size (Accessibility) widens the buttons with it. */
static int32_t label_w(kui_ui *ui, const char *text)
{
    return gfx_text_width(kui_theme_font(kui_get_theme(ui), KUI_F_BODY, 100), text);
}

static void tool_bar(kui_ui *ui, int32_t w)
{
    static const struct kui_painter title = { .paint = paint_title };
    static const struct kui_painter close = { .paint_state = paint_close };
    int32_t x0 = app.standalone ? 120 : 10;
    int32_t right = (app.standalone ? w - 46 : w) - 10;
    int32_t needed = 0;
    for (size_t i = 0; i < TOOL_COUNT; i++)
        needed += label_w(ui, action_names[toolbar[i]]) + 40 + 4;
    bool labels = x0 + needed <= right;
    /* A destructive tool's icon: a light red on the dark tool bar, the
     * danger colour on the light one and under high contrast (a literal
     * colour would turn white there, like every other icon). */
    struct kui_color danger = kui_get_choices(ui)->dark && !kui_high_contrast(ui)
                                  ? KUI_ARGB(0xFFF28B8B)
                                  : KUI_TOKEN(KUI_C_DANGER);
    kui_stack(ui, KUI_KEY("toolbar"), .width = KUI_GROW, .height = KUI_FIXED(TOOLBAR_H),
              .background = KUI_TOKEN(KUI_C_TOOLBAR)) {
        kui_column(ui, .width = KUI_GROW, .height = KUI_GROW) {
            kui_box(ui, .width = KUI_GROW, .height = KUI_GROW);
            kui_toolbar_line(ui);
        }
        kui_row(ui, KUI_KEY("tools"), .width = KUI_GROW, .height = KUI_GROW,
                .pad = { .left = app.standalone ? 0 : 10 }, .gap = 4, .align_y = KUI_CENTER) {
            if (app.standalone)
                kui_custom(ui, KUI_KEY("title"), .width = KUI_FIXED(116), .height = KUI_GROW,
                           .painter = &title, .name = "Disks");
            int32_t x = x0;
            for (size_t i = 0; i < TOOL_COUNT; i++) {
                enum action place = toolbar[i];
                int32_t bw = labels ? label_w(ui, action_names[place]) + 40 : 36;
                if (place == ACT_MOUNT && labels) {     /* as wide as Unmount */
                    int32_t other = label_w(ui, action_names[ACT_UNMOUNT]) + 40;
                    if (other > bw)
                        bw = other;
                }
                if (x + bw > right)
                    break;
                x += bw + 4;
                enum action a = place == ACT_MOUNT ? disks_mount_action() : place;
                char why[160], tip[200];
                bool ok = disks_allowed(a, why, sizeof why);
                if (!ok)
                    snprintf(tip, sizeof tip, "%s: %s.", action_names[a], why);
                else
                    strlcpy(tip, labels ? "" : action_names[a], sizeof tip);
                kui_button(ui, labels ? (a == ACT_NEW_TABLE ? "New table" : action_names[a]) : "",
                           .key = kui_key_n("tool", (uint64_t)place), .variant = KUI_BUTTON_TOOL,
                           .image = &icons[a], .image_version = (uint64_t)a,
                           .color = ok && action_destroys(a) ? danger
                                                             : (struct kui_color){ 0 },
                           .width = KUI_FIXED(bw), .height = KUI_FIXED(32),
                           .flags = (ok ? 0 : KUI_DISABLED) |
                                    (action_destroys(a) ? KUI_PERSON_ONLY : 0),
                           .msg = MSG_ACTION, .value = (int32_t)a,
                           .name = action_names[a], .tooltip = tip[0] ? tip : NULL);
            }
            if (app.standalone) {
                kui_box(ui, .width = KUI_GROW);
                kui_column(ui, .width = KUI_FIXED(46), .height = KUI_GROW)
                    kui_custom(ui, KUI_KEY("close"), .width = KUI_FIXED(46),
                               .height = KUI_FIXED(40), .painter = &close, .msg = MSG_QUIT,
                               .name = "Close");
            }
        }
    }
}

/* ------------------------------------------------------------- sidebar -- */

static struct kui_painter disk_painters[DISK_MAX];

static void sidebar(kui_ui *ui, int32_t side)
{
    kui_row(ui, KUI_KEY("side"), .width = KUI_FIXED(side), .height = KUI_GROW,
            .background = KUI_TOKEN(KUI_C_SIDEBAR)) {
        kui_column(ui, KUI_KEY("in"), .width = KUI_GROW, .height = KUI_GROW,
                   .pad = { .left = 8, .right = 7, .top = 8 }) {
            kui_text(ui, "DISKS", KUI_KEY("caption"), .width = KUI_GROW, .height = KUI_FIXED(20),
                     .pad = { .left = 10, .right = 10 }, .font = KUI_FONT(KUI_F_CAPTION),
                     .color = KUI_TOKEN(KUI_C_TEXT_3));
            if (app.disk_count == 0) {
                kui_box(ui, .height = KUI_FIXED(12));
                kui_text(ui, app.have_status ? "No disks found." : "Looking for disks...",
                         KUI_KEY("none"), .width = KUI_GROW, .height = KUI_FIXED(80),
                         .pad = { .left = 10, .right = 10 }, .flags = KUI_WRAP,
                         .color = KUI_TOKEN(KUI_C_TEXT_2));
            } else {
                kui_box(ui, .height = KUI_FIXED(4));
                struct kui_range in;
                kui_list(ui, in, KUI_KEY("list"), .width = KUI_GROW, .height = KUI_GROW,
                         .count = (uint32_t)app.disk_count, .item_height = DISK_ROW_H, .gap = 4,
                         .value = app.disk, .msg = MSG_DISK, .name = "Disks")
                    for (uint32_t i = in.first; i < in.first + in.count && i < app.disk_count;
                         i++) {
                        const struct disk_info *d = &app.disks[i];
                        char name[96];
                        snprintf(name, sizeof name, "%s (%s%s)", d->model[0] ? d->model : d->name,
                                 d->name, d->flags & DISK_READ_ONLY ? ", read-only" : "");
                        disk_painters[i] = (struct kui_painter){
                            .paint = paint_disk, .user = (void *)(uintptr_t)i,
                            .version = app.version };
                        kui_item(ui, .value = (int32_t)i, KUI_KEY_N("disk", i),
                                 .checked = (int)i == app.disk, .classes = "disk-item",
                                 .name = name)
                            kui_custom(ui, KUI_KEY("face"), .width = KUI_GROW,
                                       .height = KUI_GROW, .painter = &disk_painters[i]);
                    }
            }
        }
        kui_box(ui, .width = KUI_FIXED(1), .height = KUI_GROW,
                .background = KUI_TOKEN(KUI_C_TOOLBAR_LINE));
    }
}

/* ---------------------------------------------------------------- main -- */

static struct kui_painter banner_painters[4];

_Static_assert(KUI_COLOR_COUNT <= 0x100, "a banner's token fits under BANNER_LOCK");

/* A banner's or message's edge: its colour, faint; under high contrast the
 * token itself, solid, so a warning still reads as one there (a literal
 * edge would become the plain card edge). */
static struct kui_color edge_of(kui_ui *ui, enum kui_color_token token, uint32_t color)
{
    return kui_high_contrast(ui) ? KUI_TOKEN(token) : KUI_ARGB(gfx_with_alpha(color, 0x90));
}

static void banner(kui_ui *ui, int index, enum kui_color_token token, bool lock,
                   const char *text, bool buttons)
{
    uint32_t color = kui_theme_color(kui_get_theme(ui), token);
    banner_painters[index] = (struct kui_painter){
        .paint = paint_banner_icon,
        .user = (void *)(uintptr_t)((uint32_t)token | (lock ? BANNER_LOCK : 0)),
        .version = app.version };
    kui_row(ui, .key = kui_key_n("banner", (uint64_t)index), .width = KUI_GROW,
            .height = KUI_FIXED(BANNER_H + 6), .pad = { .left = 16, .right = 16, .bottom = 6 }) {
        kui_row(ui, KUI_KEY("card"), .width = KUI_GROW, .height = KUI_GROW,
                .background = KUI_ARGB(gfx_with_alpha(color, 0x30)),
                .border = edge_of(ui, token, color), .radius = LOOK_CARD_RADIUS,
                .align_y = KUI_CENTER, .pad = { .right = 6 }) {
            kui_custom(ui, KUI_KEY("sign"), .width = KUI_FIXED(36), .height = KUI_GROW,
                       .painter = &banner_painters[index]);
            kui_text(ui, text, KUI_KEY("text"), .width = KUI_GROW, .pad = { .right = 8 });
            if (buttons) {
                char why[160], tip[200];
                bool ok = disks_allowed(ACT_RETRY_WRITES, why, sizeof why);
                snprintf(tip, sizeof tip, "%s.", why);
                kui_button(ui, action_names[ACT_RETRY_WRITES], KUI_KEY("retry"),
                           .msg = MSG_ACTION, .value = ACT_RETRY_WRITES,
                           .width = KUI_FIT,
                           .height = KUI_FIXED(26), .flags = ok ? 0 : KUI_DISABLED,
                           .tooltip = ok ? NULL : tip);
                kui_box(ui, .width = KUI_FIXED(6));
                ok = disks_allowed(ACT_DISCARD_WRITES, why, sizeof why);
                snprintf(tip, sizeof tip, "%s.", why);
                kui_button(ui, action_names[ACT_DISCARD_WRITES], KUI_KEY("discard"),
                           .msg = MSG_ACTION, .value = ACT_DISCARD_WRITES,
                           .variant = KUI_BUTTON_DANGER,
                           .width = KUI_FIT,
                           .height = KUI_FIXED(26),
                           .flags = (ok ? 0 : KUI_DISABLED) | KUI_PERSON_ONLY,
                           .tooltip = ok ? NULL : tip);
            }
        }
    }
}

static void banners(kui_ui *ui)
{
    const struct disk_info *d = &app.layout.info;
    int n = 0;
    if (!app.root)
        banner(ui, n++, KUI_C_ACCENT, true,
               "Only root can change disks. You can look; log in as root to change.", false);
    if (d->flags & DISK_READ_ONLY) {
        char text[120];
        snprintf(text, sizeof text, "Read-only: %s. Nothing on this disk can be changed.",
                 d->read_only_reason);
        banner(ui, n++, KUI_C_WARNING, true, text, false);
    }
    if (d->flags & DISK_UNWRITTEN) {
        /* The data the disk refused, kept in memory: the person decides. */
        char kept[24], text[80];
        format_size(d->unwritten_bytes, kept, sizeof kept);
        snprintf(text, sizeof text, "Unwritten data: %s", kept);
        banner(ui, n++, KUI_C_DANGER, false, text, true);
    }
    if (d->state != DISK_STATE_OK) {
        char text[200];
        snprintf(text, sizeof text, "%s%s", d->note[0] ? d->note : "The table is unusual",
                 d->state == DISK_STATE_PRIMARY_BAD || d->state == DISK_STATE_BACKUP_BAD
                     ? " - it can be repaired (right-click the disk)."
                     : " - it is shown, not changed.");
        banner(ui, n++, KUI_C_DANGER, false, text, false);
    }
}

static void message_box(kui_ui *ui)
{
    static const struct kui_painter badge = { .paint = paint_badge };
    uint32_t color = kui_theme_color(kui_get_theme(ui),
                                     app.message_error ? KUI_C_DANGER : KUI_C_ACCENT);
    kui_row(ui, KUI_KEY("message"), .width = KUI_GROW, .height = KUI_FIXED(46),
            .pad = { .left = 16, .right = 16, .bottom = 6 }) {
        kui_row(ui, KUI_KEY("card"), .width = KUI_GROW, .height = KUI_GROW,
                .background = KUI_ARGB(gfx_with_alpha(color, 0x30)),
                .border = edge_of(ui, app.message_error ? KUI_C_DANGER : KUI_C_ACCENT, color),
                .radius = LOOK_CARD_RADIUS) {
            kui_custom(ui, KUI_KEY("badge"), .width = KUI_FIXED(38), .height = KUI_GROW,
                       .painter = &badge, .name = app.message_error ? "Error" : "Information");
            kui_text(ui, app.message, KUI_KEY("text"), .width = KUI_GROW, .height = KUI_GROW,
                     .pad = { .top = 4, .bottom = 2, .right = 8 }, .flags = KUI_WRAP);
        }
    }
}

/* The map's place of the selected row, or -1. */
static int32_t chosen_share(void)
{
    if (app.item < 0 || (size_t)app.item >= app.item_count)
        return -1;
    const struct item *sel = &app.items[app.item];
    for (size_t i = 0; i < app.map_count; i++)
        if (app.map[i].kind == sel->kind && app.map[i].index == sel->index)
            return (int32_t)i;
    return -1;
}

static struct kui_painter share_painters[ITEM_MAX];

static void partition_map(kui_ui *ui)
{
    const char *empty = app.layout.info.table == DISK_TABLE_NONE
                      ? "Empty: no partition table. Create one to use the disk."
                      : app.layout.info.table == DISK_TABLE_UNKNOWN
                      ? "Contents not recognised." : "No partitions.";
    int32_t chosen = chosen_share();
    kui_row(ui, KUI_KEY("maprow"), .width = KUI_GROW, .height = KUI_FIXED(MAP_H),
            .pad = { .left = 20, .right = 20 }) {
        kui_sharebar(ui, KUI_KEY("map"), .width = KUI_GROW, .height = KUI_GROW, .gap = 3,
                     .value = chosen, .msg = MSG_PART, .placeholder = empty,
                     .name = "Partition map")
            for (size_t i = 0; i < app.map_count; i++) {
                const struct item *it = &app.map[i];
                share_painters[i] = (struct kui_painter){
                    .paint = paint_share, .user = (void *)(uintptr_t)i, .version = app.version };
                char name[96], size[24];
                format_size(it->sectors * DISK_SECTOR, size, sizeof size);
                if (it->kind == ITEM_GAP) {
                    snprintf(name, sizeof name, "Free space, %s", size);
                    kui_share(ui, KUI_KEY_N("share", i), .share = it->sectors,
                              .variant = KUI_SHARE_FREE, .checked = (int32_t)i == chosen,
                              .name = name)
                        kui_custom(ui, KUI_KEY("face"), .width = KUI_GROW, .height = KUI_GROW,
                                   .painter = &share_painters[i]);
                    continue;
                }
                const struct disk_part *p = &app.layout.parts[it->index];
                /* how full: the used bytes of the file system's, both
                 * shifted down to fit 31 bits */
                uint64_t used = 0, total = 0;
                if ((p->flags & DPART_FREE_KNOWN) && p->fs_bytes > 0 && p->fs_bytes >= p->fs_free) {
                    used = p->fs_bytes - p->fs_free;
                    total = p->fs_bytes;
                    while (total > INT32_MAX) {
                        total >>= 1;
                        used >>= 1;
                    }
                }
                snprintf(name, sizeof name, "%s, %s %s", p->device[0] ? p->device : "Partition",
                         size, p->fs != DISK_FS_NONE ? fs_name(p->fs) : "");
                kui_share(ui, KUI_KEY_N("share", i), .share = it->sectors,
                          .color = KUI_ARGB(part_color(p)), .value = (int32_t)used,
                          .max = (int32_t)total, .checked = (int32_t)i == chosen, .name = name)
                    kui_custom(ui, KUI_KEY("face"), .width = KUI_GROW, .height = KUI_GROW,
                               .painter = &share_painters[i]);
            }
    }
}

static struct kui_painter row_painters[ITEM_MAX];

static void table(kui_ui *ui, int32_t table_w, int32_t table_h)
{
    static struct kui_painter note;
    if (table_h < ROW_H * 2)
        return;
    int32_t x[COLUMN_COUNT + 1];
    column_x(table_w, 12, x);
    int32_t rows = (table_h - ROW_H) / ROW_H;
    int32_t shown = (int32_t)app.item_count < rows ? (int32_t)app.item_count : rows;
    kui_stack(ui, KUI_KEY("header"), .width = KUI_GROW, .height = KUI_FIXED(ROW_H)) {
        kui_column(ui, .width = KUI_GROW, .height = KUI_GROW) {
            kui_box(ui, .width = KUI_GROW, .height = KUI_GROW);
            kui_separator(ui);
        }
        kui_row(ui, KUI_KEY("titles"), .width = KUI_GROW, .height = KUI_GROW,
                .pad = { .left = 12 }) {
            for (size_t c = 0; c < COLUMN_COUNT; c++)
                kui_text(ui, columns[c].title, KUI_KEY_N("title", c),
                         .width = KUI_FIXED(x[c + 1] - x[c]), .height = KUI_GROW,
                         .pad = { .right = 8 }, .font = KUI_FONT(KUI_F_CAPTION),
                         .color = KUI_TOKEN(KUI_C_TEXT_3));
        }
    }
    struct kui_range in;
    kui_list(ui, in, KUI_KEY("rows"), .width = KUI_GROW, .height = KUI_FIXED(shown * ROW_H),
             .count = (uint32_t)app.item_count, .item_height = ROW_H, .value = app.item,
             .msg = MSG_ROW, .name = "Partitions")
        for (uint32_t i = in.first; i < in.first + in.count && i < app.item_count; i++) {
            char cell[COLUMN_COUNT][96], name[200];
            row_cells(&app.items[i], cell);
            snprintf(name, sizeof name, "%s %s %s %s", cell[0], cell[1], cell[4], cell[3]);
            row_painters[i] = (struct kui_painter){
                .paint = paint_row, .user = (void *)(uintptr_t)i, .version = app.version };
            kui_item(ui, .value = (int32_t)i, KUI_KEY_N("row", i),
                     .checked = (int)i == app.item, .name = name)
                kui_custom(ui, KUI_KEY("cells"), .width = KUI_GROW, .height = KUI_GROW,
                           .painter = &row_painters[i]);
        }
    const struct disk_part *p = disks_selected_part();
    if (p != NULL && (p->flags & DPART_PROTECTED) &&
        ROW_H + shown * ROW_H + 8 + 24 < table_h) {
        note = (struct kui_painter){ .paint = paint_note, .version = app.version };
        kui_box(ui, .height = KUI_FIXED(8));
        kui_custom(ui, KUI_KEY("note"), .width = KUI_GROW, .height = KUI_FIXED(24),
                   .painter = &note, .name = p->why_protected);
    }
}

static void main_content(kui_ui *ui, int32_t main_w, int32_t body_h);

static void main_area(kui_ui *ui, int32_t main_w, int32_t body_h)
{
    kui_column(ui, KUI_KEY("main"), .width = KUI_GROW, .height = KUI_GROW,
               .background = KUI_TOKEN(KUI_C_WINDOW)) {
        if (!app.have_layout) {
            kui_text(ui, app.disk_count ? "Reading the disk..." : "No disk selected",
                     KUI_KEY("none"), .width = KUI_GROW, .height = KUI_GROW,
                     .text_align = KUI_CENTER, .font = KUI_FONT(KUI_F_SUBTITLE),
                     .color = KUI_TOKEN(KUI_C_TEXT_2));
        } else {
            main_content(ui, main_w, body_h);
        }
    }
}

static void main_content(kui_ui *ui, int32_t main_w, int32_t body_h)
{
    static struct kui_painter header;
    const struct disk_info *d = &app.layout.info;
    kui_box(ui, .height = KUI_FIXED(8));
    header = (struct kui_painter){ .paint = paint_header, .version = app.version };
    kui_row(ui, KUI_KEY("headrow"), .width = KUI_GROW, .height = KUI_FIXED(HEADER_H),
            .pad = { .left = 20, .right = 20 })
        kui_custom(ui, KUI_KEY("header"), .width = KUI_GROW, .height = KUI_GROW,
                   .painter = &header, .name = d->model[0] ? d->model : d->name);
    /* the table gets what is left: its height decides how many rows show */
    int32_t y = 8 + HEADER_H;
    int count = !app.root + ((d->flags & DISK_READ_ONLY) != 0) +
                ((d->flags & DISK_UNWRITTEN) != 0) + (d->state != DISK_STATE_OK);
    banners(ui);
    y += count * (BANNER_H + 6);
    if (app.message[0]) {
        message_box(ui);
        y += 46;
    }
    kui_box(ui, .height = KUI_FIXED(4));
    partition_map(ui);
    kui_box(ui, .height = KUI_FIXED(16));
    y += MAP_H + 20;
    kui_column(ui, KUI_KEY("table"), .width = KUI_GROW, .height = KUI_GROW,
               .pad = { .left = 12, .right = 12, .bottom = 8 })
        table(ui, main_w - 24, body_h - y - 8);
}

/* ---------------------------------------------------------- status bar -- */

static void status_bar(kui_ui *ui)
{
    static const struct kui_painter progress = { .paint = paint_progress };
    bool job = disks_job_running();
    char line[200];
    if (job)
        snprintf(line, sizeof line, "%s%s%s%s",
                 app.job_active ? app.job.phase : "Another program is changing a disk",
                 app.job_active && app.job.device[0] ? " - " : "",
                 app.job_active ? app.job.device : "",
                 app.job_active && (app.job.flags & DISK_JOB_CAN_CANCEL)
                     ? "   (Esc stops it)" : "");
    else
        snprintf(line, sizeof line, "%lu disk%s%s", (unsigned long)app.disk_count,
                 app.disk_count == 1 ? "" : "s", app.root ? "" : "  -  looking only (not root)");
    kui_stack(ui, KUI_KEY("status"), .width = KUI_GROW, .height = KUI_FIXED(STATUS_H),
              .background = KUI_TOKEN(KUI_C_TOOLBAR)) {
        kui_column(ui, .width = KUI_GROW, .height = KUI_GROW)
            kui_toolbar_line(ui);
        kui_row(ui, KUI_KEY("in"), .width = KUI_GROW, .height = KUI_GROW,
                .pad = { .left = 12, .right = 12 }) {
            kui_text(ui, line, KUI_KEY("text"), .width = KUI_GROW, .height = KUI_GROW,
                     .pad = { .right = 12 }, .font = KUI_FONT(KUI_F_CAPTION),
                     .color = KUI_TOKEN(KUI_C_TEXT_2));
            if (job) {
                static struct kui_painter now;
                now = progress;
                now.version = app.version;
                char pct[32];
                snprintf(pct, sizeof pct, "%u percent done",
                         app.job_active ? app.job.progress / 10 : 0);
                kui_custom(ui, KUI_KEY("progress"), .width = KUI_FIXED(248), .height = KUI_GROW,
                           .painter = &now, .name = pct);
            }
        }
    }
}

/* -------------------------------------------------------------- menu -- */

static void menu(kui_ui *ui)
{
    if (!app.menu_open)
        return;
    kui_menu(ui, .key = kui_key_n("menu", app.menu_generation), .msg = MSG_MENU,
             .placement = KUI_PLACE_AT, .at_x = app.menu_x, .at_y = app.menu_y,
             .width = KUI_FIXED(230), .name = "Actions") {
        for (int i = 0; i < app.menu_count; i++) {
            enum action a = app.menu_items[i];
            char why[160], tip[200], label[48];
            bool ok = disks_allowed(a, why, sizeof why);
            snprintf(tip, sizeof tip, "%s.", why);
            const char *shortcut = a == ACT_DELETE ? "Del" : a == ACT_EDIT ? "F2"
                                 : a == ACT_CREATE ? "Ctrl+N" : NULL;
            bool asks = a == ACT_CREATE || a == ACT_DELETE || a == ACT_FORMAT ||
                        a == ACT_RESIZE || a == ACT_MERGE || a == ACT_REPAIR || a == ACT_EDIT ||
                        a == ACT_NEW_TABLE || a == ACT_REPAIR_TABLE || a == ACT_DISCARD_WRITES;
            snprintf(label, sizeof label, "%s%s",
                     a == ACT_RETRY_WRITES ? "Retry unwritten data"
                     : a == ACT_DISCARD_WRITES ? "Discard unwritten data" : action_names[a],
                     asks ? "..." : "");
            kui_menu_item(ui, label, .key = kui_key_n("item", (uint64_t)a), .msg = MSG_ACTION,
                          .value = (int32_t)a, .detail = shortcut, .image = &icons[a],
                          .image_version = (uint64_t)a, .template_id = menu_template,
                          .flags = (ok ? 0 : KUI_DISABLED) |
                                   (action_destroys(a) ? KUI_PERSON_ONLY : 0),
                          .tooltip = ok ? NULL : tip);
        }
    }
}

/* ------------------------------------------------------------ dialogs -- */

static void dialog(kui_ui *ui, int32_t width, int32_t height)
{
    struct dialog *d = &app.dlg;
    if (d->kind == DLG_NONE)
        return;
    int32_t w = width - 32 < DIALOG_W ? width - 32 : DIALOG_W;
    int32_t inner = w - 48;
    /* Measured in points: the theme's fonts at 100%. */
    const struct kui_theme *theme = kui_get_theme(ui);
    const struct gfx_font *body = kui_theme_font(theme, KUI_F_BODY, 100);
    const struct gfx_font *caption = kui_theme_font(theme, KUI_F_CAPTION, 100);
    int32_t body_h = d->body[0] ? gfx_text_wrapped_height(body, d->body, inner) : 0;
    int32_t hint_h = d->hint[0] ? gfx_text_wrapped_height(caption, d->hint, inner) : 0;
    int32_t error_h = d->error[0] ? gfx_text_wrapped_height(body, d->error, inner) : 0;
    int32_t h = 56 + body_h + 12;
    if (d->kind == DLG_NEW_TABLE)
        h += 44;
    h += d->field_count * 58;
    if (d->show_type)
        h += 44;
    if (d->show_switches)
        h += 2 * 34;
    if (d->hint[0])
        h += hint_h + 6;
    if (d->error[0])
        h += error_h + 8;
    h += 24 + 32 + 24;
    if (h > height - 16)
        h = height - 16;
    bool gpt = app.layout.info.table == DISK_TABLE_GPT;
    kui_dialog_open(ui, KUI_P(.key = kui_key_n("dialog", d->generation), .msg = MSG_DLG,
                              .width = KUI_FIXED(w), .height = KUI_FIXED(h),
                              .pad = { .left = 24, .top = 18, .right = 24, .bottom = 24 }),
                    d->title);
    /* the body 56 points below the box's top, as before: 18 (pad) + 20
     * (the title) + 12 (the dialog's gap) + 6 */
    kui_column(ui, KUI_KEY("content"), .width = KUI_GROW, .height = KUI_GROW,
               .pad = { .top = 6 }) {
        if (d->body[0])
            kui_text(ui, d->body, KUI_KEY("body"), .width = KUI_GROW,
                     .height = KUI_FIXED(body_h), .flags = KUI_WRAP,
                     .color = KUI_TOKEN(action_destroys(d->action) ? KUI_C_TEXT : KUI_C_TEXT_2));
        kui_box(ui, .height = KUI_FIXED(12));
        if (d->kind == DLG_NEW_TABLE) {
            kui_row(ui, KUI_KEY("tables"), .width = KUI_GROW, .height = KUI_FIXED(44),
                    .gap = 8) {
                kui_button(ui, "GPT (recommended)", KUI_KEY("gpt"), .msg = MSG_DLG_GPT,
                           .variant = d->gpt ? KUI_BUTTON_PRIMARY : KUI_BUTTON_NORMAL,
                           .width = KUI_GROW, .height = KUI_FIXED(34));
                kui_button(ui, "MBR (older PCs)", KUI_KEY("mbr"), .msg = MSG_DLG_MBR,
                           .variant = !d->gpt ? KUI_BUTTON_PRIMARY : KUI_BUTTON_NORMAL,
                           .width = KUI_GROW, .height = KUI_FIXED(34));
            }
        }
        for (int i = 0; i < d->field_count; i++) {
            const struct field *f = &d->fields[i];
            char label[96];
            if (f->typed_name)
                snprintf(label, sizeof label, "Type \"%s\" to confirm", d->typed);
            else
                strlcpy(label, f->label, sizeof label);
            kui_column(ui, .key = kui_key_n("field", (uint64_t)i), .width = KUI_GROW,
                       .height = KUI_FIXED(58)) {
                kui_text(ui, label, KUI_KEY("label"), .width = KUI_GROW, .height = KUI_FIXED(20),
                         .font = KUI_FONT(KUI_F_CAPTION),
                         .color = KUI_TOKEN(f->typed_name ? KUI_C_WARNING : KUI_C_TEXT_2));
                kui_field(ui, f->text, KUI_KEY("box"), .msg = MSG_DLG_FIELD + (uint32_t)i,
                          .max_length = (uint32_t)f->max, .width = KUI_GROW,
                          .height = KUI_FIXED(LOOK_FIELD_H), .name = label,
                          .flags = f->typed_name ? KUI_PERSON_ONLY : 0);
            }
        }
        if (d->show_type) {
            const char *name = "Keep the current type";
            if (d->type_index >= 0)
                name = gpt ? type_choices_gpt[d->type_index].name
                           : type_choices_mbr[d->type_index].name;
            char text[96];
            snprintf(text, sizeof text, "Type: %s", name);
            kui_column(ui, KUI_KEY("type"), .width = KUI_GROW, .height = KUI_FIXED(44),
                       .pad = { .top = 4 })
                kui_dropdown(ui, text, KUI_KEY("choose"), .msg = MSG_DLG_TYPE, .width = KUI_GROW,
                             .height = KUI_FIXED(32), .name = "Partition type");
        }
        if (d->show_switches) {
            kui_row(ui, KUI_KEY("format"), .width = KUI_GROW, .height = KUI_FIXED(34),
                    .align_y = KUI_START) {
                kui_text(ui, "Format it FAT32", .width = KUI_GROW, .height = KUI_FIXED(30));
                kui_row(ui, .height = KUI_FIXED(30), .align_y = KUI_CENTER)
                    kui_switch(ui, "", KUI_KEY("on"), .checked = d->format,
                               .msg = MSG_DLG_FORMAT, .name = "Format it FAT32");
            }
            kui_row(ui, KUI_KEY("mount"), .width = KUI_GROW, .height = KUI_FIXED(34),
                    .align_y = KUI_START) {
                if (d->format) {
                    kui_text(ui, "Mount it when done", .width = KUI_GROW,
                             .height = KUI_FIXED(30));
                    kui_row(ui, .height = KUI_FIXED(30), .align_y = KUI_CENTER)
                        kui_switch(ui, "", KUI_KEY("on"), .checked = d->mount,
                                   .msg = MSG_DLG_MOUNT, .name = "Mount it when done");
                }
            }
        }
        if (d->hint[0])
            kui_text(ui, d->hint, KUI_KEY("hint"), .width = KUI_GROW,
                     .height = KUI_FIXED(hint_h + 6), .pad = { .bottom = 6 }, .flags = KUI_WRAP,
                     .font = KUI_FONT(KUI_F_CAPTION), .color = KUI_TOKEN(KUI_C_TEXT_3));
        if (d->error[0])
            kui_text(ui, d->error, KUI_KEY("error"), .width = KUI_GROW,
                     .height = KUI_FIXED(error_h + 8), .pad = { .bottom = 8 }, .flags = KUI_WRAP,
                     .color = KUI_TOKEN(KUI_C_DANGER));
        kui_box(ui, .height = KUI_GROW);
        kui_row(ui, KUI_KEY("buttons"), .width = KUI_GROW, .height = KUI_FIXED(32), .gap = 8,
                .align_x = KUI_END) {
            bool ready = true;
            for (int i = 0; i < d->field_count; i++)
                if (d->fields[i].typed_name && strcmp(d->fields[i].text, d->typed) != 0)
                    ready = false;
            if (!d->view_only) {
                char tip[128];
                snprintf(tip, sizeof tip, "Type \"%s\" first.", d->typed ? d->typed : "");
                kui_button(ui, disks_ok_label(d->action), KUI_KEY("ok"), .msg = MSG_DLG_OK,
                           .variant = action_destroys(d->action) ? KUI_BUTTON_DANGER
                                                                 : KUI_BUTTON_PRIMARY,
                           .width = KUI_FIXED(140), .height = KUI_FIXED(32),
                           .flags = (ready ? 0 : KUI_DISABLED) | KUI_PERSON_ONLY,
                           .tooltip = ready ? NULL : tip);
            }
            kui_button(ui, d->view_only ? "Close" : "Cancel", KUI_KEY("cancel"),
                       .msg = MSG_DLG_CANCEL,
                       .variant = d->view_only ? KUI_BUTTON_PRIMARY : KUI_BUTTON_NORMAL,
                       .width = KUI_FIXED(140), .height = KUI_FIXED(32));
        }
    }
    kui_close(ui);
}

/* ------------------------------------------------------------ the view -- */

void disks_view(kui_ui *ui, const void *state, void *user)
{
    (void)state;
    (void)user;
    int32_t w, h;
    kui_frame_points(ui, &w, &h);
    kui_command(ui, KUI_KEY("delete"), .name = "Delete", .msg = MSG_ACTION, .value = ACT_DELETE,
                .shortcut = KUI_SHORTCUT(0, KUI_KEY_DELETE));
    kui_command(ui, KUI_KEY("properties"), .name = "Properties", .msg = MSG_ACTION,
                .value = ACT_EDIT, .shortcut = KUI_SHORTCUT(0, KUI_KEY_F2));
    kui_command(ui, KUI_KEY("create"), .name = "Create a partition", .msg = MSG_ACTION,
                .value = ACT_CREATE, .shortcut = KUI_SHORTCUT(KUI_MOD_CTRL, 'n'));
    kui_command(ui, KUI_KEY("refresh"), .name = "Look at the disks again", .msg = MSG_REFRESH,
                .shortcut = KUI_SHORTCUT(0, KUI_KEY_F5));
    kui_command(ui, KUI_KEY("quit"), .name = "Quit", .msg = MSG_QUIT,
                .shortcut = KUI_SHORTCUT(KUI_MOD_CTRL, 'q'));
    int32_t side = w >= 720 ? SIDEBAR_W : 200;
    int32_t body_h = h - TOOLBAR_H - STATUS_H;
    if (body_h < 0)
        body_h = 0;
    kui_column(ui, KUI_KEY("disks"), .width = KUI_FIXED(w), .height = KUI_FIXED(h)) {
        tool_bar(ui, w);
        kui_row(ui, KUI_KEY("body"), .width = KUI_GROW, .height = KUI_GROW) {
            sidebar(ui, side);
            main_area(ui, w - side > 0 ? w - side : 0, body_h);
        }
        status_bar(ui);
    }
    menu(ui);
    dialog(ui, w, h);
}

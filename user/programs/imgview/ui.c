/*
 * ui.c - the Photos window, described for Kovalen UI (kui).
 *
 *   +--------------------------------------------------------------+
 *   | [#] photo.jpg  3 of 25   [-]---o---[+] 50% [fit][r][x] [i][f][>][...] |  tool bar
 *   |                                                              |  (shows when
 *   | <                                                          > |   the mouse
 *   |                      the picture                             |   moves)
 *   |                        (a toast)                             |
 *   |  [thumb][thumb][THUMB][thumb][thumb]                          |  filmstrip
 *   +--------------------------------------------------------------+
 *
 * photos_view describes the window for the app's state; kui lays it out,
 * compares it with the last frame and redraws only what changed. The
 * picture is one custom element (KUI_TRACK: its pointer, wheel and drags
 * come to main.c as messages; KUI_TELL_SIZE: its size too), drawn by
 * picture_paint from a cached layer that is only drawn again when the
 * view or the picture changed (a version number tells kui). The tool bar
 * and the arrows float over it in stacks; each stack's other children
 * are only as big as themselves, so everything else of the picture still
 * takes the pointer (kui gives a point to the last element containing
 * it). The filmstrip and the information pane take their own room. In the
 * grid ("All photos") the window is a kui list of tiles.
 *
 * The look is today's (the reference pictures of the first commit of
 * this port): the dark backdrop, the translucent tool bar, the round-
 * cornered arrows, the filmstrip on the sidebar colour, the info pane.
 * Its symbols are line drawings (glyph_draw), made once per scale as
 * white images that kui draws in the text colour. In the light theme the
 * backdrop and the bars follow the theme's colours (an open question for
 * the owner: PLAN.md K483). Everything with an action has a name and,
 * through the window's commands, keys and an agent's way in (main.c).
 */
#include "photos.h"
#include "lib/time.h"

/* Today's measurements, points. */
#define BAR_H       48
#define STRIP_H     96
#define STRIP_TILE  76              /* thumbnails in the filmstrip           */
#define STRIP_RING  3               /* the chosen one's ring, inside its box */
#define PANE_W      320
#define ARROW_W     44
#define ARROW_H     88
#define ARROW_EDGE  8               /* from the window's edge                */
#define BUTTON      36              /* a square tool bar button              */
#define ICON        20              /* its symbol                            */
#define TILE        176             /* a grid tile (thumbnail + its margin)  */
#define TILE_TEXT   20
#define FIELD_W     200             /* the grid's search box                 */
#define LOADING_W   220
#define LOADING_H   34

/* ---------------------------------------------------------- colours -- */

/* Is the theme a dark one (its window colour dark)? */
static bool theme_dark(const struct kui_theme *t)
{
    uint32_t c = kui_theme_color(t, KUI_C_WINDOW);
    uint32_t luma = ((c >> 16 & 0xFF) * 3 + (c >> 8 & 0xFF) * 6 + (c & 0xFF)) / 10;
    return luma < 0x80;
}

/* The colours of Photos' own surfaces: today's in the dark theme; in the
 * light one made from the theme's (its tool bar, its flyouts). */
struct shades {
    uint32_t backdrop;              /* behind the picture and the grid      */
    uint32_t photo_bar;             /* the tool bar over the picture        */
    uint32_t note;                  /* a toast                              */
    uint32_t pill;                  /* the loading bar, slideshow controls  */
};

static struct shades shades_of(const struct kui_theme *t)
{
    if (theme_dark(t))
        return (struct shades){ gfx_rgb(0x16, 0x16, 0x16), gfx_rgba(0x1C, 0x1C, 0x1C, 0xE8),
                                gfx_rgba(0x30, 0x30, 0x30, 0xF2),
                                gfx_rgba(0x20, 0x20, 0x20, 0xE0) };
    uint32_t bar = kui_theme_color(t, KUI_C_TOOLBAR), flyout = kui_theme_color(t, KUI_C_FLYOUT);
    return (struct shades){ gfx_rgb(0xE6, 0xE6, 0xE6), gfx_with_alpha(bar, 0xE8),
                            gfx_with_alpha(flyout, 0xF2), gfx_with_alpha(flyout, 0xE8) };
}

static int32_t px(uint32_t scale, int32_t points)
{
    return kui_scaled(points, scale);
}

/* ----------------------------------------------------------- symbols -- */

enum glyph {
    GL_GRID, GL_ZOOM_OUT, GL_ZOOM_IN, GL_FIT, GL_ROTATE, GL_DELETE, GL_INFO, GL_FILMSTRIP,
    GL_PLAY, GL_PAUSE, GL_MENU, GL_PREV, GL_NEXT, GL_STOP,
    GL_COUNT
};

/* Small line drawings, centred at (cx, cy), drawn for a 20-point box at
 * k pixels a point (today's drawings at k = 1). */
static void glyph_draw(struct gfx_surface *s, enum glyph g, float cx, float cy, float k,
                       uint32_t color)
{
    float w = 1.6f * k;
    switch (g) {
    case GL_GRID:
        for (int i = 0; i < 4; i++) {
            float x = cx - 8 * k + (float)(i & 1) * 9 * k, y = cy - 8 * k + (float)(i >> 1) * 9 * k;
            gfx_draw_round_rect(s, gfx_rect_make((int32_t)x, (int32_t)y, (int32_t)(7 * k),
                                                 (int32_t)(7 * k)),
                                (int32_t)k, k >= 1.5f ? 2 : 1, color);
        }
        break;
    case GL_ZOOM_OUT:
    case GL_ZOOM_IN:
        gfx_draw_circle(s, cx - 2 * k, cy - 2 * k, 6.5f * k, w, color);
        gfx_draw_line_smooth(s, cx + 3 * k, cy + 3 * k, cx + 8 * k, cy + 8 * k, 2.0f * k, color);
        gfx_draw_line_smooth(s, cx - 5 * k, cy - 2 * k, cx + 1 * k, cy - 2 * k, 1.5f * k, color);
        if (g == GL_ZOOM_IN)
            gfx_draw_line_smooth(s, cx - 2 * k, cy - 5 * k, cx - 2 * k, cy + 1 * k, 1.5f * k,
                                 color);
        break;
    case GL_FIT:
        /* four corners */
        for (int i = 0; i < 4; i++) {
            float sx = (i & 1) ? 1.0f : -1.0f, sy = (i >> 1) ? 1.0f : -1.0f;
            float x = cx + sx * 8 * k, y = cy + sy * 7 * k;
            gfx_draw_line_smooth(s, x, y, x - sx * 5 * k, y, w, color);
            gfx_draw_line_smooth(s, x, y, x, y - sy * 5 * k, w, color);
        }
        break;
    case GL_ROTATE: {
        /* an arc of a circle with an arrow head */
        float px0 = cx - 7 * k, py0 = cy;
        for (int i = 1; i <= 12; i++) {
            float a = 3.14159f * (1.0f + 1.25f * (float)i / 12.0f);
            float x = cx + 7 * k * gfx_cos(a), y = cy + 7 * k * gfx_sin(a);
            gfx_draw_line_smooth(s, px0, py0, x, y, w, color);
            px0 = x;
            py0 = y;
        }
        gfx_draw_line_smooth(s, px0, py0, px0 - 5 * k, py0 - 1 * k, w, color);
        gfx_draw_line_smooth(s, px0, py0, px0 + 1 * k, py0 - 5 * k, w, color);
        break;
    }
    case GL_DELETE:
        gfx_draw_line_smooth(s, cx - 8 * k, cy - 5 * k, cx + 8 * k, cy - 5 * k, w, color);
        gfx_draw_line_smooth(s, cx - 3 * k, cy - 8 * k, cx + 3 * k, cy - 8 * k, w, color);
        gfx_draw_line_smooth(s, cx - 6 * k, cy - 5 * k, cx - 5 * k, cy + 8 * k, w, color);
        gfx_draw_line_smooth(s, cx + 6 * k, cy - 5 * k, cx + 5 * k, cy + 8 * k, w, color);
        gfx_draw_line_smooth(s, cx - 5 * k, cy + 8 * k, cx + 5 * k, cy + 8 * k, w, color);
        break;
    case GL_INFO:
        gfx_draw_circle(s, cx, cy, 8.5f * k, 1.5f * k, color);
        gfx_fill_circle(s, cx, cy - 4 * k, 1.4f * k, color);
        gfx_draw_line_smooth(s, cx, cy - 1 * k, cx, cy + 5 * k, 1.8f * k, color);
        break;
    case GL_FILMSTRIP:
        gfx_draw_round_rect(s, gfx_rect_make((int32_t)(cx - 9 * k), (int32_t)(cy - 7 * k),
                                             (int32_t)(18 * k), (int32_t)(14 * k)),
                            (int32_t)(2 * k), k >= 1.5f ? 2 : 1, color);
        for (int i = 0; i < 3; i++)
            gfx_fill_rect(s, gfx_rect_make((int32_t)(cx - 6 * k + (float)i * 5 * k),
                                           (int32_t)(cy + 1 * k), (int32_t)(3 * k),
                                           (int32_t)(3 * k)),
                          color);
        break;
    case GL_PLAY:
        gfx_draw_line_smooth(s, cx - 4 * k, cy - 7 * k, cx - 4 * k, cy + 7 * k, w, color);
        gfx_draw_line_smooth(s, cx - 4 * k, cy - 7 * k, cx + 7 * k, cy, w, color);
        gfx_draw_line_smooth(s, cx - 4 * k, cy + 7 * k, cx + 7 * k, cy, w, color);
        break;
    case GL_PAUSE:
        gfx_draw_line_smooth(s, cx - 4 * k, cy - 7 * k, cx - 4 * k, cy + 7 * k, 2.2f * k, color);
        gfx_draw_line_smooth(s, cx + 4 * k, cy - 7 * k, cx + 4 * k, cy + 7 * k, 2.2f * k, color);
        break;
    case GL_STOP:
        gfx_draw_line_smooth(s, cx - 6 * k, cy - 6 * k, cx + 6 * k, cy + 6 * k, w, color);
        gfx_draw_line_smooth(s, cx + 6 * k, cy - 6 * k, cx - 6 * k, cy + 6 * k, w, color);
        break;
    case GL_MENU:
        for (int i = -1; i <= 1; i++)
            gfx_fill_circle(s, cx + (float)i * 6 * k, cy, 1.7f * k, color);
        break;
    case GL_PREV:
    case GL_NEXT: {
        float d = (g == GL_PREV ? 4.0f : -4.0f) * k;
        gfx_draw_line_smooth(s, cx + d, cy - 9 * k, cx - d, cy, 2.2f * k, color);
        gfx_draw_line_smooth(s, cx - d, cy, cx + d, cy + 9 * k, 2.2f * k, color);
        break;
    }
    case GL_COUNT:
        break;
    }
}

/* The symbols as white images for kui (it draws their opacity in the
 * text colour), made for one scale. */
#define GLYPH_PX_MAX ((ICON * 200 + 99) / 100)
static uint32_t glyph_pixels[GL_COUNT][GLYPH_PX_MAX * GLYPH_PX_MAX];
static struct gfx_surface glyphs[GL_COUNT];
static uint32_t glyphs_scale;

int ui_rescale(uint32_t scale)
{
    if (scale < 100)
        scale = 100;
    if (scale > 200)
        scale = 200;
    if (scale == glyphs_scale)
        return 0;
    int32_t size = px(scale, ICON);
    if (size < 1 || size > GLYPH_PX_MAX)
        return -EINVAL;
    float k = (float)size / (float)ICON;
    for (int g = 0; g < GL_COUNT; g++) {
        gfx_surface_init(&glyphs[g], glyph_pixels[g], size, size, size);
        gfx_clear(&glyphs[g], 0);
        glyph_draw(&glyphs[g], (enum glyph)g, (float)size / 2, (float)size / 2, k,
                   gfx_rgb(0xFF, 0xFF, 0xFF));
    }
    glyphs_scale = scale;
    return 0;
}

static const struct gfx_surface *glyph(enum glyph g)
{
    return &glyphs[g < GL_COUNT ? g : GL_MENU];
}

/* --------------------------------------------------------- templates -- */

#define B(p) KUI_PROP_BIT(p)
#define PROPS(...) { .size = sizeof(struct kui_props), __VA_ARGS__ }
#define SETTERS(list) .setters = (list), .setter_count = sizeof(list) / sizeof((list)[0])

/* A tool bar button: square, flat until hovered (a pill), the symbol in
 * the text colour, greyed when it can't be pressed. The "-on" one is a
 * pane that is shown (a button has no checked state of its own). */
static const struct kui_setter tool_face[] = {
    KUI_SET(0, 0, KUI_PR_RADIUS, KUI_V_SIZE, KUI_S_RADIUS),
    KUI_SET_TOKEN(KUI_ST_HOT, KUI_PR_BACKGROUND, KUI_C_HOVER),
    KUI_SET_TOKEN(KUI_ST_PRESSED, KUI_PR_BACKGROUND, KUI_C_PRESSED),
};
static const struct kui_setter tool_on_face[] = {
    KUI_SET(0, 0, KUI_PR_RADIUS, KUI_V_SIZE, KUI_S_RADIUS),
    KUI_SET_TOKEN(0, KUI_PR_BACKGROUND, KUI_C_PRESSED),
};
static const struct kui_setter tool_ink[] = {
    KUI_SET_TOKEN(0, KUI_PR_COLOR, KUI_C_TEXT),
    KUI_SET_TOKEN(KUI_ST_DISABLED, KUI_PR_COLOR, KUI_C_DISABLED),
};
static const struct kui_part tool_parts[] = {
    { .kind = KUI_STACK, .depth = 0, .flags = KUI_PART_RING,
      .bind = B(KUI_PR_BACKGROUND) | B(KUI_PR_RADIUS),
      .props = PROPS(.width = KUI_FIXED(BUTTON), .height = KUI_FIXED(BUTTON),
                     .align_x = KUI_CENTER, .align_y = KUI_CENTER),
      SETTERS(tool_face) },
    { .kind = KUI_IMAGE, .depth = 1, .show = KUI_SHOW_IMAGE, .bind = B(KUI_PR_COLOR),
      .props = PROPS(.width = KUI_FIXED(ICON), .height = KUI_FIXED(ICON)), SETTERS(tool_ink) },
};
static const struct kui_part tool_on_parts[] = {
    { .kind = KUI_STACK, .depth = 0, .flags = KUI_PART_RING,
      .bind = B(KUI_PR_BACKGROUND) | B(KUI_PR_RADIUS),
      .props = PROPS(.width = KUI_FIXED(BUTTON), .height = KUI_FIXED(BUTTON),
                     .align_x = KUI_CENTER, .align_y = KUI_CENTER),
      SETTERS(tool_on_face) },
    { .kind = KUI_IMAGE, .depth = 1, .show = KUI_SHOW_IMAGE, .bind = B(KUI_PR_COLOR),
      .props = PROPS(.width = KUI_FIXED(ICON), .height = KUI_FIXED(ICON)), SETTERS(tool_ink) },
};

/* The arrows at the picture's sides: a dark translucent block, darker
 * when hovered, ARROW_EDGE points from the window's edge (the template
 * is that much wider, on the edge's side). One for each side and theme. */
static const struct kui_setter arrow_dark_face[] = {
    KUI_SET(0, 0, KUI_PR_RADIUS, KUI_V_SIZE, KUI_S_RADIUS),
    KUI_SET_ARGB(0, KUI_PR_BACKGROUND, 0xA00A0A0Au),
    KUI_SET_ARGB(KUI_ST_HOT, KUI_PR_BACKGROUND, 0xF01E1E1Eu),
};
static const struct kui_setter arrow_light_face[] = {
    KUI_SET(0, 0, KUI_PR_RADIUS, KUI_V_SIZE, KUI_S_RADIUS),
    KUI_SET(0, 0, KUI_PR_BACKGROUND, KUI_V_TOKEN_ALPHA, KUI_C_FLYOUT | 0xB0u << 16),
    KUI_SET(KUI_ST_HOT, 0, KUI_PR_BACKGROUND, KUI_V_TOKEN_ALPHA, KUI_C_FLYOUT | 0xF8u << 16),
};
static const struct kui_setter arrow_ink[] = {
    KUI_SET_TOKEN(0, KUI_PR_COLOR, KUI_C_TEXT),
};
#define ARROW_PARTS(name, face, on_left)                                                      \
    static const struct kui_part name[] = {                                               \
        { .kind = KUI_STACK, .depth = 0,                                                   \
          .props = { .size = sizeof(struct kui_props),                                     \
                     .width = KUI_FIXED(ARROW_W + ARROW_EDGE), .height = KUI_FIXED(ARROW_H), \
                     .pad.left = (on_left) ? ARROW_EDGE : 0,                                   \
                     .pad.right = (on_left) ? 0 : ARROW_EDGE } },                              \
        { .kind = KUI_STACK, .depth = 1, .flags = KUI_PART_RING,                           \
          .bind = B(KUI_PR_BACKGROUND) | B(KUI_PR_RADIUS),                                \
          .props = PROPS(.width = KUI_FIXED(ARROW_W), .height = KUI_FIXED(ARROW_H),         \
                         .align_x = KUI_CENTER, .align_y = KUI_CENTER),                     \
          SETTERS(face) },                                                                  \
        { .kind = KUI_IMAGE, .depth = 2, .show = KUI_SHOW_IMAGE, .bind = B(KUI_PR_COLOR),  \
          .props = PROPS(.width = KUI_FIXED(ICON), .height = KUI_FIXED(ICON)),              \
          SETTERS(arrow_ink) },                                                             \
    }
ARROW_PARTS(arrow_left_dark, arrow_dark_face, true);
ARROW_PARTS(arrow_right_dark, arrow_dark_face, false);
ARROW_PARTS(arrow_left_light, arrow_light_face, true);
ARROW_PARTS(arrow_right_light, arrow_light_face, false);

/* A grid tile (a list's item): kui's hover pill; the chosen one is shown
 * by today's accent ring round its thumbnail (tile_paint), not by kui's
 * filled tile. */
static const struct kui_setter tile_item[] = {
    KUI_SET_ARGB(KUI_ST_CHECKED, KUI_PR_BACKGROUND, 0),
    KUI_SET_TOKEN(KUI_ST_CHECKED | KUI_ST_HOT, KUI_PR_BACKGROUND, KUI_C_HOVER),
};

static uint32_t tool_template, tool_on_template, arrow_templates[2][2];   /* [dark][right] */

int ui_setup(kui_ui *ui)
{
    static const struct {
        const char *name;
        const struct kui_part *parts;
        uint32_t count;
        uint32_t *id;
    } list[] = {
        { "photos-tool", tool_parts, sizeof tool_parts / sizeof tool_parts[0], &tool_template },
        { "photos-tool-on", tool_on_parts, sizeof tool_on_parts / sizeof tool_on_parts[0],
          &tool_on_template },
        { "photos-arrow-left-light", arrow_left_light,
          sizeof arrow_left_light / sizeof arrow_left_light[0], &arrow_templates[0][0] },
        { "photos-arrow-right-light", arrow_right_light,
          sizeof arrow_right_light / sizeof arrow_right_light[0], &arrow_templates[0][1] },
        { "photos-arrow-left", arrow_left_dark,
          sizeof arrow_left_dark / sizeof arrow_left_dark[0], &arrow_templates[1][0] },
        { "photos-arrow-right", arrow_right_dark,
          sizeof arrow_right_dark / sizeof arrow_right_dark[0], &arrow_templates[1][1] },
    };
    for (size_t i = 0; i < sizeof list / sizeof list[0]; i++) {
        struct kui_template t = { sizeof t, list[i].name, list[i].parts, list[i].count };
        int r = kui_template_add(ui, &t, list[i].id);
        if (r < 0)
            return r;
    }
    glyphs_scale = 0;
    return ui_rescale(kui_scale(ui));
}

#undef SETTERS
#undef PROPS
#undef B

/* ------------------------------------------------------------- ids -- */

static kui_id root_id(void)
{
    return kui_child_id(0, kui_key("kui-root"));
}

static kui_id page_id(void)
{
    return kui_child_id(root_id(), kui_key("page"));
}

kui_id ui_grid_id(void)
{
    return kui_child_id(kui_child_id(kui_child_id(page_id(), kui_key("grid")),
                                     kui_key("grid-area")),
                        kui_key("tiles"));
}

kui_id ui_filter_id(void)
{
    return kui_child_id(kui_child_id(kui_child_id(page_id(), kui_key("grid")),
                                     kui_key("grid-bar")),
                        kui_key("filter"));
}

kui_id ui_menu_title_id(int title)
{
    return kui_child_id(kui_child_id(page_id(), kui_key("menubar")),
                        kui_key_n("title", (uint64_t)title));
}

kui_id ui_command_id(enum command c)
{
    return kui_child_id(page_id(), kui_key_n("command", (uint64_t)c));
}

/* ---------------------------------------------------------- painters -- */

static const struct gfx_font *font(const struct kui_theme *t, enum kui_font_token f,
                                   uint32_t scale)
{
    return kui_theme_font(t, f, scale);
}

static void draw_centered_text(struct gfx_surface *s, struct gfx_rect area, const char *text,
                               bool badge, const struct kui_theme *t, uint32_t scale)
{
    const struct gfx_font *f = font(t, KUI_F_BODY, scale);
    if (f == NULL)
        return;
    int32_t most = px(scale, 520), margin = px(scale, 80);
    int32_t w = area.w - margin > most ? most : area.w - margin;
    if (w < margin)
        w = area.w;
    int32_t h = gfx_text_wrapped_height(f, text, w);
    int32_t y = area.y + area.h / 2 - h / 2;
    if (badge) {
        int32_t b = px(scale, 32);
        look_badge(s, area.x + area.w / 2 - b / 2, y - px(scale, 48), b, LOOK_BADGE_WARNING);
    }
    gfx_draw_text_wrapped(s, f, gfx_rect_make(area.x + area.w / 2 - w / 2, y, w, h + 4), text,
                          GFX_ALIGN_CENTER, kui_theme_color(t, KUI_C_TEXT_2));
}

/* The picture (or what stands in for it) into the layer. */
static void draw_picture_layer(struct gfx_surface *s, struct gfx_rect area,
                               enum render_quality q, const struct kui_theme *t, uint32_t scale)
{
    gfx_fill_rect(s, area, shades_of(t).backdrop);
    if (app.current < 0) {
        draw_centered_text(s, area, app.folder.count == 0 && app.folder.path[0] != '\0'
                                    ? "There are no pictures in this folder."
                                    : "No picture.", false, t, scale);
        return;
    }
    const struct cache_entry *e = loader_entry(app.current);
    if (e != NULL && e->state == ENTRY_FAILED) {
        char text[400];
        describe_failure(path_name(app.path), e->status, e->format, text, sizeof text);
        draw_centered_text(s, area, text, true, t, scale);
        return;
    }
    struct gfx_rect saved = s->clip;
    gfx_set_clip(s, gfx_rect_intersect(area, saved));
    if (app.anim.active && app.anim.index == app.current) {
        render_surface(s, area, &app.anim.gif.canvas, &app.view, q);
    } else if (e != NULL && e->state == ENTRY_READY) {
        render_picture(s, area, &e->picture, &app.view, q);
    } else {
        const struct gfx_surface *preview = loader_preview(app.current);
        if (preview != NULL)
            render_surface(s, area, preview, &app.view, q);
    }
    s->clip = saved;
}

static bool ensure_layer(int32_t w, int32_t h)
{
    if (app.layer.pixels != NULL && app.layer.width == w && app.layer.height == h)
        return true;
    gfx_surface_free(&app.layer);
    memset(&app.layer, 0, sizeof app.layer);
    app.layer_valid = false;
    return gfx_surface_alloc(&app.layer, w, h) == 0;
}

/* The picture element: the cached layer (drawn again when it was made
 * invalid), or straight into the window when there is no memory for it. */
static void picture_paint(void *user, struct gfx_surface *s, struct gfx_rect r,
                          const struct kui_theme *t, uint32_t scale)
{
    (void)user;
    enum render_quality q = app.rough || !prefs.smooth ? RENDER_FAST : RENDER_SMOOTH;
    if (r.w <= 0 || r.h <= 0)
        return;
    if (!ensure_layer(r.w, r.h)) {
        draw_picture_layer(s, r, q, t, scale);
        return;
    }
    if (!app.layer_valid) {
        draw_picture_layer(&app.layer, gfx_rect_make(0, 0, r.w, r.h), q, t, scale);
        app.layer_valid = true;
    }
    gfx_blit(s, r.x, r.y, &app.layer, gfx_surface_rect(&app.layer));
}

/* The loading bar: how far, or a bit sliding along while that isn't known. */
static void loading_paint(void *user, struct gfx_surface *s, struct gfx_rect r,
                          const struct kui_theme *t, uint32_t scale)
{
    (void)user;
    const struct cache_entry *e = loader_entry(app.current);
    uint32_t permille = e != NULL ? e->permille : 0;
    gfx_fill_round_rect(s, r, r.h / 2, shades_of(t).pill);
    char text[48];
    if (permille > 0)
        snprintf(text, sizeof text, "Loading... %u%%", permille / 10);
    else
        strlcpy(text, "Loading...", sizeof text);
    const struct gfx_font *f = font(t, KUI_F_CAPTION, scale);
    if (f != NULL)
        gfx_draw_text_in(s, f, gfx_rect_make(r.x, r.y + px(scale, 4), r.w, px(scale, 16)), text,
                         GFX_ALIGN_CENTER, kui_theme_color(t, KUI_C_TEXT_2));
    struct gfx_rect track = gfx_rect_make(r.x + px(scale, 24), r.y + px(scale, 24),
                                          r.w - px(scale, 48), px(scale, 3));
    gfx_fill_rect(s, track, gfx_with_alpha(kui_theme_color(t, KUI_C_TEXT), 0x30));
    uint32_t accent = kui_theme_color(t, KUI_C_ACCENT);
    if (permille > 0) {
        gfx_fill_rect(s, gfx_rect_make(track.x, track.y, track.w * (int32_t)permille / 1000,
                                       track.h), accent);
    } else {
        int32_t bit = px(scale, 40);
        int32_t at = (int32_t)(app.loading_phase * (uint32_t)px(scale, 30) %
                               (uint32_t)(track.w + bit)) - bit;
        gfx_fill_rect(s, gfx_rect_intersect(gfx_rect_make(track.x + at, track.y, bit, track.h),
                                            track), accent);
    }
}

/* A thumbnail fitted into r (or a dim placeholder while it comes, with a
 * warning sign when it can't be made), and its ring STRIP_RING inside r. */
static void draw_thumb(struct gfx_surface *s, struct gfx_rect r, int index, bool selected,
                       bool hot, const struct kui_theme *t, uint32_t scale)
{
    const struct gfx_surface *th = loader_thumb(index, 0);
    int32_t ring = px(scale, STRIP_RING);
    if (th == NULL) {
        gfx_fill_round_rect(s, r, px(scale, 4),
                            gfx_with_alpha(kui_theme_color(t, KUI_C_TEXT), 0x10));
        if (loader_thumb_failed(index)) {
            int32_t b = px(scale, r.w < px(scale, 60) ? 20 : 28);
            look_badge(s, r.x + (r.w - b) / 2, r.y + (r.h - b) / 2, b, LOOK_BADGE_WARNING);
        }
    } else {
        int32_t w = th->width, h = th->height;
        if (w > r.w || h > r.h) {
            /* fit, keeping the shape */
            if ((int64_t)w * r.h > (int64_t)h * r.w) {
                h = (int32_t)((int64_t)h * r.w / w);
                w = r.w;
            } else {
                w = (int32_t)((int64_t)w * r.h / h);
                h = r.h;
            }
            if (w < 1)
                w = 1;
            if (h < 1)
                h = 1;
        }
        struct gfx_rect d = gfx_rect_make(r.x + (r.w - w) / 2, r.y + (r.h - h) / 2, w, h);
        if (w == th->width && h == th->height)
            gfx_blend(s, d.x, d.y, th, gfx_surface_rect(th), 255);
        else
            gfx_blit_scaled(s, d, th, gfx_surface_rect(th), GFX_SCALE_SMOOTH | GFX_SCALE_BLEND);
    }
    if (selected)
        gfx_draw_round_rect(s, gfx_rect_inset(r, -ring), px(scale, 5), px(scale, 2),
                            kui_theme_color(t, KUI_C_ACCENT));
    else if (hot)
        gfx_draw_round_rect(s, gfx_rect_inset(r, -ring), px(scale, 5), px(scale, 1),
                            kui_theme_color(t, KUI_C_TEXT_3));
}

/* A filmstrip thumbnail (user: its folder index). */
static void strip_paint(void *user, struct gfx_surface *s, struct gfx_rect r,
                        const struct kui_theme *t, uint32_t scale, uint32_t state)
{
    int index = (int)(intptr_t)user;
    if (index < 0 || index >= app.folder.count)
        return;
    draw_thumb(s, r, index, index == app.current,
               (state & KUI_ST_HOT) != 0, t, scale);
}

/* A grid tile's content (user: its folder index): the thumbnail 8 points
 * in, the accent ring when it is the chosen one, its name under it. */
static void tile_paint(void *user, struct gfx_surface *s, struct gfx_rect r,
                       const struct kui_theme *t, uint32_t scale)
{
    int index = (int)(intptr_t)user;
    if (index < 0 || index >= app.folder.count)
        return;
    int32_t m = px(scale, 8), side = px(scale, TILE - 16);
    draw_thumb(s, gfx_rect_make(r.x + m, r.y + m, side, side), index, index == app.current,
               false, t, scale);
    const struct gfx_font *f = font(t, KUI_F_CAPTION, scale);
    if (f != NULL)
        gfx_draw_text_in(s, f, gfx_rect_make(r.x + px(scale, 6), r.y + px(scale, TILE - 6),
                                             px(scale, TILE - 12), px(scale, 16)),
                         app.folder.names[index], GFX_ALIGN_CENTER,
                         kui_theme_color(t, index == app.current ? KUI_C_TEXT : KUI_C_TEXT_3));
}

/* The painters: kui keeps a pointer to each until the next frame. */
static struct kui_painter picture_painter = { .paint = picture_paint };
static struct kui_painter loading_painter = { .paint = loading_paint };
static struct kui_painter *strip_painters, *tile_painters;
static size_t strip_capacity, tile_capacity;

static bool painters(struct kui_painter **list, size_t *capacity, size_t need)
{
    if (need <= *capacity)
        return true;
    size_t n = need < 64 ? 64 : need;
    struct kui_painter *grown = realloc(*list, n * sizeof *grown);
    if (grown == NULL)
        return false;
    *list = grown;
    *capacity = n;
    return true;
}

/* ---------------------------------------------------------- commands -- */

static const struct command_info commands[CMD_COUNT] = {
    [CMD_PREV]         = { "Previous picture", "Left", 0, false },
    [CMD_NEXT]         = { "Next picture", "Right", 0, false },
    [CMD_FIRST]        = { "First picture", "Home", 0, false },
    [CMD_LAST]         = { "Last picture", "End", 0, false },
    [CMD_ZOOM_IN]      = { "Zoom in", "+", KUI_SHORTCUT(KUI_MOD_CTRL, '='), false },
    [CMD_ZOOM_OUT]     = { "Zoom out", "-", KUI_SHORTCUT(KUI_MOD_CTRL, '-'), false },
    [CMD_FIT]          = { "Fit to the window", "Ctrl+0", KUI_SHORTCUT(KUI_MOD_CTRL, '0'),
                           false },
    [CMD_ACTUAL]       = { "Actual size (100 %)", "Ctrl+1", KUI_SHORTCUT(KUI_MOD_CTRL, '1'),
                           false },
    [CMD_TOGGLE_FIT]   = { "Fit or actual size", NULL, 0, false },
    [CMD_ROTATE_RIGHT] = { "Rotate right", "Ctrl+R", KUI_SHORTCUT(KUI_MOD_CTRL, 'r'), false },
    [CMD_ROTATE_LEFT]  = { "Rotate left", "Ctrl+Shift+R",
                           KUI_SHORTCUT(KUI_MOD_CTRL | KUI_MOD_SHIFT, 'r'), false },
    [CMD_FLIP]         = { "Flip horizontally", "H", 0, false },
    [CMD_FLIP_V]       = { "Flip vertically", "V", 0, false },
    [CMD_SAVE_TURN]    = { "Save rotation", "Ctrl+S", KUI_SHORTCUT(KUI_MOD_CTRL, 's'), true },
    [CMD_COPY]         = { "Copy", "Ctrl+C", KUI_SHORTCUT(KUI_MOD_CTRL, 'c'), false },
    [CMD_COPY_PATH]    = { "Copy file path", "Ctrl+Shift+C",
                           KUI_SHORTCUT(KUI_MOD_CTRL | KUI_MOD_SHIFT, 'c'), false },
    [CMD_PAINT]        = { "Open with Paint", "E", 0, false },
    [CMD_LOCATION]     = { "Open file location", NULL, 0, false },
    [CMD_BACKGROUND]   = { "Set as desktop background", NULL, 0, true },
    [CMD_DELETE]       = { "Delete", "Delete", KUI_SHORTCUT(0, KUI_KEY_DELETE), true },
    [CMD_PROPERTIES]   = { "Properties", NULL, 0, false },
    [CMD_INFO]         = { "Info", "I", 0, false },
    [CMD_FILMSTRIP]    = { "Filmstrip", "F", 0, false },
    [CMD_GRID]         = { "All photos", "G", 0, false },
    [CMD_SEARCH]       = { "Search this folder", "Ctrl+F", KUI_SHORTCUT(KUI_MOD_CTRL, 'f'),
                           false },
    [CMD_SLIDESHOW]    = { "Slideshow", "F5", KUI_SHORTCUT(0, KUI_KEY_F5), false },
    [CMD_IMMERSIVE]    = { "Full screen", "F11", KUI_SHORTCUT(0, KUI_KEY_F11), false },
    [CMD_WHEEL_MODE]   = { "Mouse wheel zooms", NULL, 0, false },
    [CMD_MENUBAR]      = { "Menu bar", NULL, 0, false },
    [CMD_PLAY_PAUSE]   = { "Pause or play", "Space", 0, false },
    [CMD_MENU]         = { "More options", NULL, 0, false },
    [CMD_QUIT]         = { "Close Photos", "Ctrl+W", KUI_SHORTCUT(KUI_MOD_CTRL, 'w'), false },
};

const struct command_info *command_info(enum command c)
{
    static const struct command_info none = { "", NULL, 0, false };
    return c > CMD_NONE && c < CMD_COUNT ? &commands[c] : &none;
}

/* The window's commands: their keys work wherever the keyboard is (a
 * dialog keeps only its own), and agents find and press them by name -
 * those for the person only (deleting, overwriting, the desktop's
 * background) refuse agents. */
static void window_commands(kui_ui *ui)
{
    for (int c = CMD_NONE + 1; c < CMD_COUNT; c++) {
        const struct command_info *ci = &commands[c];
        uint32_t flags = (command_enabled((enum command)c) ? 0 : KUI_DISABLED) |
                         (ci->person_only ? KUI_PERSON_ONLY : 0);
        kui_command(ui, .key = kui_key_n("command", (uint64_t)c), .name = ci->label,
                    .shortcut = ci->shortcut, .msg = PM_COMMAND, .value = c, .flags = flags);
    }
}

/* A tool bar button for command c. */
static void tool(kui_ui *ui, enum command c, enum glyph g, bool on)
{
    const struct command_info *ci = command_info(c);
    char tip[96];
    if (ci->keys != NULL)
        snprintf(tip, sizeof tip, "%s (%s)", ci->label, ci->keys);
    else
        strlcpy(tip, ci->label, sizeof tip);
    uint32_t flags = (command_enabled(c) ? 0 : KUI_DISABLED) |
                     (ci->person_only ? KUI_PERSON_ONLY : 0);
    kui_button(ui, "", .key = kui_key_n("tool", (uint64_t)c),
               .template_id = on ? tool_on_template : tool_template, .image = glyph(g),
               .image_version = glyphs_scale, .msg = PM_COMMAND, .value = c, .flags = flags,
               .name = ci->label, .tooltip = tip);
}

static void gap(kui_ui *ui, int32_t points)
{
    kui_box(ui, .width = KUI_FIXED(points), .height = KUI_FIXED(1));
}

/* -------------------------------------------------------------- menus -- */

static const enum command context_items[] = {
    CMD_COPY, CMD_COPY_PATH, CMD_PAINT, CMD_LOCATION, CMD_NONE,
    CMD_ROTATE_RIGHT, CMD_ROTATE_LEFT, CMD_FLIP, CMD_FLIP_V, CMD_SAVE_TURN, CMD_NONE,
    CMD_BACKGROUND, CMD_SLIDESHOW, CMD_IMMERSIVE, CMD_WHEEL_MODE, CMD_MENUBAR, CMD_NONE,
    CMD_DELETE, CMD_PROPERTIES,
};
static const enum command file_items[] = {
    CMD_PAINT, CMD_LOCATION, CMD_PROPERTIES, CMD_NONE, CMD_SAVE_TURN, CMD_BACKGROUND, CMD_NONE,
    CMD_DELETE, CMD_NONE, CMD_QUIT,
};
static const enum command edit_items[] = {
    CMD_COPY, CMD_COPY_PATH, CMD_NONE, CMD_ROTATE_RIGHT, CMD_ROTATE_LEFT, CMD_FLIP, CMD_FLIP_V,
};
static const enum command view_items[] = {
    CMD_ZOOM_IN, CMD_ZOOM_OUT, CMD_FIT, CMD_ACTUAL, CMD_NONE, CMD_GRID, CMD_FILMSTRIP, CMD_INFO,
    CMD_NONE, CMD_SLIDESHOW, CMD_IMMERSIVE, CMD_NONE, CMD_WHEEL_MODE, CMD_MENUBAR,
};
static const enum command go_items[] = {
    CMD_PREV, CMD_NEXT, CMD_FIRST, CMD_LAST, CMD_NONE, CMD_SEARCH,
};
static const struct {
    const char *title;
    const enum command *items;
    size_t count;
} menus[MENU_TITLES] = {
    { "&File", file_items, sizeof file_items / sizeof file_items[0] },
    { "&Edit", edit_items, sizeof edit_items / sizeof edit_items[0] },
    { "&View", view_items, sizeof view_items / sizeof view_items[0] },
    { "&Go", go_items, sizeof go_items / sizeof go_items[0] },
};

static void menu_items(kui_ui *ui, const enum command *items, size_t count)
{
    for (size_t i = 0; i < count; i++) {
        enum command c = items[i];
        if (c == CMD_NONE) {
            kui_menu_separator(ui);
            continue;
        }
        const struct command_info *ci = command_info(c);
        uint32_t flags = (command_enabled(c) ? 0 : KUI_DISABLED) |
                         (ci->person_only ? KUI_PERSON_ONLY : 0);
        kui_menu_item(ui, ci->label, .key = kui_key_n("item", (uint64_t)c), .msg = PM_COMMAND,
                      .value = c, .detail = ci->keys, .checked = command_checked(c),
                      .flags = flags);
    }
}

static void menu_bar(kui_ui *ui)
{
    kui_menubar(ui, KUI_KEY("menubar"), .background = KUI_TOKEN(KUI_C_TOOLBAR)) {
        for (int i = 0; i < MENU_TITLES; i++)
            kui_menu_title(ui, menus[i].title, .key = kui_key_n("title", (uint64_t)i),
                           .checked = app.menu_title == i, .msg = PM_MENU_TITLE);
    }
}

static void menus_view(kui_ui *ui)
{
    if (app.menu_open)
        kui_menu(ui, .key = kui_key_n("menu", app.generation), .placement = KUI_PLACE_AT,
                 .at_x = app.menu_x, .at_y = app.menu_y, .msg = PM_MENU,
                 .min_width = MENU_WIDTH, .name = "Picture") {
            menu_items(ui, context_items, sizeof context_items / sizeof context_items[0]);
        }
    if (prefs.menubar && app.menu_title >= 0 && app.menu_title < MENU_TITLES) {
        int m = app.menu_title;
        kui_menu(ui, .key = kui_key_n("bar-menu", app.generation),
                 .anchor = ui_menu_title_id(m), .msg = PM_MENU, .min_width = 220,
                 .name = menus[m].title + 1) {
            menu_items(ui, menus[m].items, menus[m].count);
        }
    }
}

static const char *const sort_names[PHOTO_SORT_COUNT][2] = {
    [PHOTO_SORT_NAME] = { "Name (A to Z)", "Name (Z to A)" },
    [PHOTO_SORT_DATE] = { "Date (oldest first)", "Date (newest first)" },
    [PHOTO_SORT_SIZE] = { "Size (smallest first)", "Size (largest first)" },
};

static void sort_list(kui_ui *ui)
{
    if (!app.sort_open)
        return;
    kui_layer(ui, .key = kui_key_n("sort-list", app.generation), .variant = KUI_LAYER_LIST,
              .placement = KUI_PLACE_OVER, .anchor = app.sort_anchor, .msg = PM_SORT,
              .min_width = 180, .name = "Order") {
        for (int k = 0; k < PHOTO_SORT_COUNT; k++)
            for (int d = 0; d < 2; d++)
                kui_menu_item(ui, sort_names[k][d],
                              .key = kui_key_n("order", (uint64_t)(k * 2 + d)),
                              .variant = KUI_MENU_ITEM_CHOICE,
                              .checked = prefs.sort == k && prefs.descending == (d == 1),
                              .msg = PM_SORT_PICK, .value = k * 2 + d);
    }
}

static void dialog_view(kui_ui *ui)
{
    if (app.dialog == DIALOG_NONE)
        return;
    int32_t fw = 0, fh = 0;
    kui_frame_points(ui, &fw, &fh);
    int32_t w = fw - 40 < 440 ? fw - 40 : 440;
    if (w < 240)
        w = 240;
    const struct gfx_font *f = kui_theme_font(kui_get_theme(ui), KUI_F_BODY, 100);
    int32_t text_h = f != NULL ? gfx_text_wrapped_height(f, app.dialog_text, w - 48) : 40;
    if (text_h < 18)
        text_h = 18;
    int32_t h = 64 + text_h + 24 + 30 + 20;
    if (h > fh - 16 && fh > 160) {
        text_h -= h - (fh - 16);
        h = fh - 16;
    }
    kui_dialog_open(ui, KUI_P(.key = kui_key_n("dialog", app.generation), .msg = PM_DIALOG,
                              .width = KUI_FIXED(w), .height = KUI_FIXED(h),
                              .name = app.dialog_title,
                              .pad = { .left = 24, .top = 18, .right = 24, .bottom = 20 }),
                    app.dialog_title);
    kui_text(ui, app.dialog_text, KUI_KEY("text"), .width = KUI_GROW, .height = KUI_FIXED(text_h),
             .flags = KUI_WRAP | KUI_CLIP, .color = KUI_TOKEN(KUI_C_TEXT_2));
    kui_box(ui, .height = KUI_GROW);
    kui_row(ui, KUI_KEY("buttons"), .width = KUI_GROW, .gap = 10, .align_x = KUI_END) {
        if (app.dialog == DIALOG_DELETE) {
            kui_button(ui, action_trash_available() ? "Move to Trash" : "Delete",
                       KUI_KEY("yes"), .variant = KUI_BUTTON_DANGER, .msg = PM_DIALOG,
                       .value = 1, .flags = KUI_PERSON_ONLY);
            kui_button(ui, "Cancel", KUI_KEY("no"), .msg = PM_DIALOG, .value = 0);
        } else {
            kui_button(ui, "OK", KUI_KEY("ok"), .variant = KUI_BUTTON_PRIMARY, .msg = PM_DIALOG,
                       .value = 0);
        }
    }
    kui_close(ui);
}

/* --------------------------------------------------------- photo view -- */

/* A height of text lines in points, `points` at 100% text, grown with
 * the person's text size (K583: at 150% the title's two lines no longer
 * fitted and were cut at the top). */
static int32_t text_lines_h(kui_ui *ui, int32_t points)
{
    uint32_t size = kui_get_choices(ui)->text_size;
    return size <= 100 ? points : (int32_t)((points * (int64_t)size + 99) / 100);
}

/* The bars' height: BAR_H at 100% text, taller by what the title's two
 * lines grow. */
static int32_t bar_h(kui_ui *ui)
{
    return BAR_H + text_lines_h(ui, 18 + 16) - (18 + 16);
}

static void title_block(kui_ui *ui, const char *title, const char *sub)
{
    kui_column(ui, KUI_KEY("title"), .width = KUI_GROW, .height = KUI_FIXED(bar_h(ui)),
               .pad = { .top = 7 }, .flags = KUI_CLIP) {
        kui_text(ui, title, KUI_KEY("name"), .width = KUI_GROW,
                 .height = KUI_FIXED(text_lines_h(ui, 18)), .font = KUI_FONT(KUI_F_STRONG));
        kui_text(ui, sub, KUI_KEY("where"), .width = KUI_GROW,
                 .height = KUI_FIXED(text_lines_h(ui, 16)), .font = KUI_FONT(KUI_F_CAPTION),
                 .color = KUI_TOKEN(KUI_C_TEXT_3));
    }
}

/* The tool bar over the picture, `w` points wide: from the right, as many
 * buttons as fit with room for the title, the zoom when there is more. */
static void photo_bar(kui_ui *ui, int32_t w, uint32_t background)
{
    bool have = app_picture() != NULL || (app.anim.active && app.anim.index == app.current);
    kui_row(ui, KUI_KEY("photo-bar"), .width = KUI_GROW, .height = KUI_FIXED(bar_h(ui)),
            .pad = { .left = 6, .right = 6 }, .gap = 2, .align_y = KUI_CENTER,
            .background = KUI_ARGB(background), .name = "Tool bar") {
        tool(ui, CMD_GRID, GL_GRID, false);
        gap(ui, 4);
        char sub[96];
        if (app.folder.count > 0 && app.current >= 0 && !app.single)
            snprintf(sub, sizeof sub, "%d of %d", app.current + 1, app.folder.count);
        else
            strlcpy(sub, app.folder.path, sizeof sub);
        /* the room the right side may take: today's rules */
        static const struct { enum command c; enum glyph g; } right[] = {
            { CMD_MENU, GL_MENU }, { CMD_SLIDESHOW, GL_PLAY }, { CMD_FILMSTRIP, GL_FILMSTRIP },
            { CMD_INFO, GL_INFO }, { CMD_DELETE, GL_DELETE }, { CMD_ROTATE_RIGHT, GL_ROTATE },
            { CMD_TOGGLE_FIT, GL_FIT },
        };
        const int count = (int)(sizeof right / sizeof right[0]);
        int32_t x = 6 + BUTTON + 8, r = w - 6;
        int fit = 0;
        for (; fit < count; fit++) {
            if (r - BUTTON < x + 160)
                break;
            r -= BUTTON + 2 + (right[fit].c == CMD_INFO ? 8 : 0);
        }
        bool zoom = have && r - x > 480;
        title_block(ui, app.current >= 0 ? path_name(app.path) : APP_NAME, sub);
        gap(ui, 8);
        if (zoom) {
            char percent[16];
            snprintf(percent, sizeof percent, "%d%%", (int)(app.view.scale * 100 + 0.5));
            tool(ui, CMD_ZOOM_OUT, GL_ZOOM_OUT, false);
            kui_slider(ui, KUI_KEY("zoom"), .width = KUI_FIXED(118), .height = KUI_FIXED(BUTTON),
                       .min = 0, .max = 1000, .step = 1,
                       .value = (int32_t)view_scale_to_permille(&app.view, app.view.scale),
                       .msg = PM_ZOOM, .name = "Zoom");
            tool(ui, CMD_ZOOM_IN, GL_ZOOM_IN, false);
            kui_text(ui, percent, KUI_KEY("percent"), .width = KUI_FIXED(46),
                     .text_align = KUI_END, .font = KUI_FONT(KUI_F_CAPTION),
                     .color = KUI_TOKEN(KUI_C_TEXT_2), .pad = { .right = 2 });
        }
        for (int i = fit - 1; i >= 0; i--) {
            enum command c = right[i].c;
            tool(ui, c, right[i].g, (c == CMD_INFO && app.info_open) ||
                                    (c == CMD_FILMSTRIP && app.filmstrip_open));
            if (c == CMD_DELETE)
                gap(ui, 6);
        }
    }
}

/* The controls of a slideshow (while the pointer moves). */
static void slideshow_bar(kui_ui *ui, uint32_t background)
{
    bool paused = app.slideshow_next == UINT64_MAX;
    kui_row(ui, KUI_KEY("slideshow"), .pad = KUI_EDGES(4), .gap = 2, .radius = 22,
            .background = KUI_ARGB(background), .name = "Slideshow") {
        tool(ui, CMD_PREV, GL_PREV, false);
        kui_button(ui, "", KUI_KEY("play"), .template_id = tool_template,
                   .image = glyph(paused ? GL_PLAY : GL_PAUSE), .image_version = glyphs_scale,
                   .msg = PM_COMMAND, .value = CMD_PLAY_PAUSE,
                   .name = paused ? "Play the slideshow" : "Pause the slideshow",
                   .tooltip = paused ? "Play (Space)" : "Pause (Space)");
        tool(ui, CMD_NEXT, GL_NEXT, false);
        kui_button(ui, "", KUI_KEY("end"), .template_id = tool_template, .image = glyph(GL_STOP),
                   .image_version = glyphs_scale, .msg = PM_COMMAND, .value = CMD_SLIDESHOW,
                   .name = "End the slideshow", .tooltip = "End the slideshow (Esc)");
    }
}

/* What floats at the bottom of the picture or the grid: a toast, the
 * slideshow's controls, the loading bar (today's places: a toast's
 * bottom 70 points up, the loading bar's 24). */
static void bottom_notes(kui_ui *ui, int32_t w, const struct shades *sh, bool photo)
{
    uint64_t now = app_now();
    bool toast = app.toast[0] != '\0' && now < app.toast_until;
    bool controls = photo && app.slideshow && app_chrome_visible();
    const struct cache_entry *e = photo && app.current >= 0 ? loader_entry(app.current) : NULL;
    bool loading = photo && app.current >= 0 &&
                   (e == NULL || (e->state != ENTRY_READY && e->state != ENTRY_FAILED));
    if (!toast && !controls && !loading)
        return;
    kui_column(ui, KUI_KEY("notes"), .gap = 12, .align_x = KUI_CENTER) {
        if (toast) {
            int32_t most = w - 60 < 600 ? w - 60 : 600;
            if (most < 120)
                most = 120;
            kui_row(ui, KUI_KEY("toast"), .max_width = (uint16_t)most, .radius = 10,
                    .pad = { .left = app.toast_error ? 8 : 20, .right = 20, .top = 9,
                             .bottom = 9 },
                    .gap = 9, .background = KUI_ARGB(sh->note), .name = "Note") {
                if (app.toast_error)
                    kui_box(ui, .width = KUI_FIXED(3), .height = KUI_GROW, .radius = 1,
                            .background = KUI_TOKEN(KUI_C_DANGER));
                kui_text(ui, app.toast, KUI_KEY("text"), .flags = KUI_WRAP,
                         .text_align = KUI_CENTER);
            }
        }
        if (controls)
            slideshow_bar(ui, sh->pill);
        if (loading) {
            char name[64];
            uint32_t permille = e != NULL ? e->permille : 0;
            if (permille > 0)
                snprintf(name, sizeof name, "Loading, %u%%", permille / 10);
            else
                strlcpy(name, "Loading", sizeof name);
            loading_painter.version = (uint64_t)permille << 32 | app.loading_phase;
            kui_custom(ui, KUI_KEY("loading"), .width = KUI_FIXED(LOADING_W),
                       .height = KUI_FIXED(LOADING_H), .painter = &loading_painter,
                       .name = name);
        }
        kui_box(ui, .width = KUI_FIXED(1), .height = KUI_FIXED(controls || loading ? 12 : 58));
    }
}

/* What the picture element says it shows (its name in the meaning tree). */
static void picture_name(char *out, size_t size)
{
    if (app.current < 0) {
        strlcpy(out, app.folder.count == 0 ? "No pictures in this folder" : "No picture", size);
        return;
    }
    const struct cache_entry *e = loader_entry(app.current);
    const struct picture *p = app_picture();
    if (e != NULL && e->state == ENTRY_FAILED)
        snprintf(out, size, "%s: can't be shown", path_name(app.path));
    else if (p != NULL)
        snprintf(out, size, "%s, %d x %d, %d%%%s", path_name(app.path), p->info.width,
                 p->info.height, (int)(app.view.scale * 100 + 0.5),
                 turn_is_none(app.turn) ? "" : ", turned");
    else
        snprintf(out, size, "%s, loading", path_name(app.path));
}

static void filmstrip(kui_ui *ui, int32_t w)
{
    int32_t step = STRIP_TILE + 12;
    int visible = w / step;
    if (visible < 1)
        visible = 1;
    int first = app.current - visible / 2;
    if (first > app.folder.count - visible)
        first = app.folder.count - visible;
    if (first < 0)
        first = 0;
    int last = first + visible - 1;
    if (last >= app.folder.count)
        last = app.folder.count - 1;
    if (last < first || !painters(&strip_painters, &strip_capacity, (size_t)(last - first + 1)))
        return;
    kui_row(ui, KUI_KEY("filmstrip"), .width = KUI_GROW, .height = KUI_FIXED(STRIP_H),
            .gap = 12, .align_x = KUI_CENTER, .align_y = KUI_CENTER,
            .background = KUI_TOKEN(KUI_C_SIDEBAR), .name = "Filmstrip") {
        for (int i = first; i <= last; i++) {
            struct kui_painter *p = &strip_painters[i - first];
            *p = (struct kui_painter){ .paint_state = strip_paint, .user = (void *)(intptr_t)i,
                                       .version = app.thumbs_version };
            kui_custom(ui, .key = kui_key_n("thumb", (uint64_t)i),
                       .width = KUI_FIXED(STRIP_TILE), .height = KUI_FIXED(STRIP_TILE),
                       .painter = p,
                       .msg = PM_STRIP, .value = i, .flags = KUI_TRACK,
                       .name = app.folder.names[i], .tooltip = app.folder.names[i]);
        }
    }
    loader_thumbs_visible(first, last);
}

/* ----------------------------------------------------------- info pane -- */

static void exif_date(const char *exif, char *out, size_t size)
{
    /* "2024:06:01 14:03:22" -> "2024-06-01 14:03" */
    if (strlen(exif) < 16) {
        strlcpy(out, exif, size);
        return;
    }
    snprintf(out, size, "%.4s-%.2s-%.2s %.5s", exif, exif + 5, exif + 8, exif + 11);
}

static void unix_date(int64_t t, char *out, size_t size)
{
    if (t == 0) {
        out[0] = '\0';
        return;
    }
    struct date_time dt;
    time_from_unix(t, &dt);
    snprintf(out, size, "%d-%02u-%02u %02u:%02u", (int)dt.year, dt.month, dt.day, dt.hour,
             dt.minute);
}

static void degrees(int64_t e7, bool latitude, char *out, size_t size)
{
    char hemi = latitude ? (e7 < 0 ? 'S' : 'N') : (e7 < 0 ? 'W' : 'E');
    uint64_t a = e7 < 0 ? (uint64_t)0 - (uint64_t)e7 : (uint64_t)e7;
    snprintf(out, size, "%lu.%05lu %c", (unsigned long)(a / 10000000),
             (unsigned long)(a % 10000000 / 100), hemi);
}

static int info_row_count;

static void info_row(kui_ui *ui, const char *label, const char *value)
{
    if (value == NULL || value[0] == '\0')
        return;
    int n = info_row_count++;
    kui_column(ui, .key = kui_key_n("row", (uint64_t)n), .width = KUI_GROW, .gap = 1,
               .pad = { .bottom = 10 }, .name = label) {
        kui_text(ui, label, KUI_KEY("label"), .width = KUI_GROW, .height = KUI_FIXED(16),
                 .font = KUI_FONT(KUI_F_CAPTION), .color = KUI_TOKEN(KUI_C_TEXT_3));
        kui_text(ui, value, KUI_KEY("value"), .width = KUI_GROW, .flags = KUI_WRAP,
                 .min_height = 18);
    }
}

static void info_rows(kui_ui *ui)
{
    char text[160], more[96];
    info_row(ui, "File name", path_name(app.path));
    char folder[FILE_PATH_MAX];
    const char *name;
    if (path_split(app.path, folder, sizeof folder, &name))
        info_row(ui, "Folder", folder);
    const struct picture *p = app_picture();
    const struct cache_entry *e = loader_entry(app.current);
    if (p == NULL) {
        info_row(ui, "Picture", e != NULL && e->state == ENTRY_FAILED ? "Can't be shown"
                                                                       : "Loading...");
        return;
    }
    if (p->exif.date_taken[0] != '\0') {
        exif_date(p->exif.date_taken, text, sizeof text);
        info_row(ui, "Date taken", text);
    }
    unix_date(p->modified, text, sizeof text);
    info_row(ui, "Modified", text);
    uint64_t mp10 = ((uint64_t)p->info.width * (uint64_t)p->info.height + 50000) / 100000;
    snprintf(text, sizeof text, "%d x %d pixels (%lu.%lu MP)", p->info.width, p->info.height,
             (unsigned long)(mp10 / 10), (unsigned long)(mp10 % 10));
    info_row(ui, "Dimensions", text);
    format_bytes(p->file_size, more, sizeof more);
    info_row(ui, "Size", more);
    snprintf(text, sizeof text, "%s, %s%s%s%s", gfx_image_format_name(p->info.format),
             p->info.color, p->info.progressive ? ", progressive" : "",
             p->info.interlaced ? ", interlaced" : "", p->info.partial ? " (damaged)" : "");
    info_row(ui, "Type", text);
    if (p->info.frame_count > 1) {
        if (p->info.loop_count == 0)
            snprintf(text, sizeof text, "%u frames, %u.%u s, loops forever", p->info.frame_count,
                     p->info.duration_ms / 1000, p->info.duration_ms % 1000 / 100);
        else
            snprintf(text, sizeof text, "%u frames, %u.%u s, plays %u times",
                     p->info.frame_count, p->info.duration_ms / 1000,
                     p->info.duration_ms % 1000 / 100, p->info.loop_count + 1);
        info_row(ui, "Animation", text);
    }
    const struct gfx_exif *x = &p->exif;
    if (x->make[0] != '\0' || x->model[0] != '\0') {
        /* "Canon Canon EOS 80D" reads badly: skip a make the model repeats. */
        bool repeat = x->make[0] != '\0' && strncmp(x->model, x->make, strlen(x->make)) == 0;
        snprintf(text, sizeof text, "%s%s%s", repeat ? "" : x->make,
                 repeat || x->make[0] == '\0' ? "" : " ", x->model);
        info_row(ui, "Camera", text);
    }
    text[0] = '\0';
    size_t n = 0;
    if (x->exposure_den != 0 && x->exposure_num != 0) {
        if (x->exposure_num < x->exposure_den)
            n += (size_t)snprintf(text + n, sizeof text - n, "1/%u s   ",
                                  (x->exposure_den + x->exposure_num / 2) / x->exposure_num);
        else
            n += (size_t)snprintf(text + n, sizeof text - n, "%u s   ",
                                  x->exposure_num / x->exposure_den);
    }
    if (x->fnumber_den != 0 && x->fnumber_num != 0 && n < sizeof text)
        n += (size_t)snprintf(text + n, sizeof text - n, "f/%u.%u   ",
                              x->fnumber_num / x->fnumber_den,
                              x->fnumber_num * 10 / x->fnumber_den % 10);
    if (x->iso != 0 && n < sizeof text)
        n += (size_t)snprintf(text + n, sizeof text - n, "ISO %u   ", x->iso);
    if (x->focal_den != 0 && x->focal_num != 0 && n < sizeof text)
        n += (size_t)snprintf(text + n, sizeof text - n, "%u mm", x->focal_num / x->focal_den);
    info_row(ui, "Exposure", text);
    if (x->present && x->flash >= 0)
        info_row(ui, "Flash", (x->flash & 1) ? "Fired" : "Did not fire");
    if (x->has_gps) {
        char lat[32], lon[32];
        degrees(x->latitude_e7, true, lat, sizeof lat);
        degrees(x->longitude_e7, false, lon, sizeof lon);
        if (x->has_altitude)
            snprintf(text, sizeof text, "%s, %s, %d m", lat, lon, (int)(x->altitude_cm / 100));
        else
            snprintf(text, sizeof text, "%s, %s", lat, lon);
        info_row(ui, "Location", text);
    }
    if (x->software[0] != '\0')
        info_row(ui, "Software", x->software);
    if (!turn_is_none(app.turn))
        info_row(ui, "Shown", "Turned (not saved: right-click, Save rotation)");
}

static void info_pane(kui_ui *ui)
{
    kui_row(ui, KUI_KEY("info"), .width = KUI_FIXED(PANE_W), .height = KUI_GROW,
            .background = KUI_TOKEN(KUI_C_SIDEBAR), .name = "Info") {
        kui_box(ui, .width = KUI_FIXED(1), .height = KUI_GROW,
                .background = KUI_TOKEN(KUI_C_SEPARATOR));
        kui_column(ui, KUI_KEY("pane"), .width = KUI_GROW, .height = KUI_GROW) {
            kui_row(ui, KUI_KEY("head"), .width = KUI_GROW, .height = KUI_FIXED(60),
                    .pad = { .left = 19, .right = 12, .top = 12 }, .align_y = KUI_START) {
                kui_text(ui, "Info", KUI_KEY("title"), .width = KUI_GROW, .height = KUI_FIXED(32),
                         .font = KUI_FONT(KUI_F_SUBTITLE));
                kui_button(ui, "", KUI_KEY("close"), .variant = KUI_BUTTON_ICON,
                           .mark = KUI_MARK_CROSS, .width = KUI_FIXED(32),
                           .height = KUI_FIXED(32), .msg = PM_COMMAND, .value = CMD_INFO,
                           .name = "Close the info pane", .tooltip = "Close (I)");
            }
            kui_scroll(ui, KUI_KEY("rows"), .width = KUI_GROW, .height = KUI_GROW,
                       .pad = { .left = 19, .right = 20 }) {
                info_row_count = 0;
                if (app.current >= 0)
                    info_rows(ui);
            }
        }
    }
}

/* The picture, and what floats over it. kui gives the pointer to the
 * last element containing it: each stack's first child (the one before,
 * and in the innermost the picture) fills it, and its other child is
 * only as big as itself, placed by the stack's alignment - so only the
 * bars, the arrows and the notes are above the picture. */
static void stage(kui_ui *ui, int32_t w, const struct shades *sh, bool dark)
{
    bool chrome = app_chrome_visible() && !app.slideshow && !app.immersive;
    char name[FILE_PATH_MAX + 64];
    picture_name(name, sizeof name);
    picture_painter.version = app.picture_version;
    kui_stack(ui, KUI_KEY("s-bottom"), .width = KUI_GROW, .height = KUI_GROW,
              .align_x = KUI_CENTER, .align_y = KUI_END) {
        kui_stack(ui, KUI_KEY("s-right"), .width = KUI_GROW, .height = KUI_GROW,
                  .align_x = KUI_END, .align_y = KUI_CENTER) {
            kui_stack(ui, KUI_KEY("s-left"), .width = KUI_GROW, .height = KUI_GROW,
                      .align_x = KUI_START, .align_y = KUI_CENTER) {
                kui_stack(ui, KUI_KEY("s-top"), .width = KUI_GROW, .height = KUI_GROW) {
                    kui_custom(ui, KUI_KEY("picture"), .width = KUI_GROW, .height = KUI_GROW,
                               .painter = &picture_painter, .msg = PM_PICTURE,
                               .flags = KUI_TRACK | KUI_TELL_SIZE, .name = name);
                    if (chrome)
                        photo_bar(ui, w, sh->photo_bar);
                }
                if (chrome && app_has_neighbour(-1))
                    kui_button(ui, "", KUI_KEY("previous"),
                               .template_id = arrow_templates[dark][0], .image = glyph(GL_PREV),
                               .image_version = glyphs_scale, .msg = PM_COMMAND,
                               .value = CMD_PREV, .name = "Previous picture",
                               .tooltip = "Previous (Left)");
            }
            if (chrome && app_has_neighbour(1))
                kui_button(ui, "", KUI_KEY("next"), .template_id = arrow_templates[dark][1],
                           .image = glyph(GL_NEXT), .image_version = glyphs_scale,
                           .msg = PM_COMMAND, .value = CMD_NEXT, .name = "Next picture",
                           .tooltip = "Next (Right)");
        }
        bottom_notes(ui, w, sh, true);
    }
}

static void photo_page(kui_ui *ui, int32_t w, const struct shades *sh, bool dark)
{
    bool pane = app_pane_shown();
    int32_t stage_w = w - (pane ? PANE_W : 0);
    kui_row(ui, KUI_KEY("body"), .width = KUI_GROW, .height = KUI_GROW) {
        kui_column(ui, KUI_KEY("main"), .width = KUI_GROW, .height = KUI_GROW) {
            stage(ui, stage_w, sh, dark);
            if (app_strip_shown())
                filmstrip(ui, stage_w);
        }
        if (pane)
            info_pane(ui);
    }
}

/* -------------------------------------------------------------- grid -- */

static void grid_bar(kui_ui *ui, int32_t w)
{
    kui_row(ui, KUI_KEY("grid-bar"), .width = KUI_GROW, .height = KUI_FIXED(bar_h(ui) - 1),
            .pad = { .left = 6, .right = 6 }, .gap = 2, .align_y = KUI_CENTER,
            .background = KUI_TOKEN(KUI_C_TOOLBAR), .name = "Tool bar") {
        if (app.current >= 0) {
            kui_button(ui, "", KUI_KEY("back"), .template_id = tool_template,
                       .image = glyph(GL_PREV), .image_version = glyphs_scale,
                       .msg = PM_COMMAND, .value = CMD_GRID, .name = "Back to the picture",
                       .tooltip = "Back to the picture (Esc)");
            gap(ui, 4);
        } else {
            gap(ui, 6);
        }
        char sub[64];
        if (app.filter[0] != '\0')
            snprintf(sub, sizeof sub, "%d of %d pictures", app.shown_count, app.folder.count);
        else
            snprintf(sub, sizeof sub, "%d picture%s", app.folder.count,
                     app.folder.count == 1 ? "" : "s");
        const char *title = path_name(app.folder.path)[0] != '\0' ? path_name(app.folder.path)
                                                                  : app.folder.path;
        title_block(ui, title, sub);
        gap(ui, 8);
        if (w >= 640 && app.folder.count > 0) {
            kui_field(ui, app.filter, KUI_KEY("filter"), .variant = KUI_FIELD_SEARCH,
                      .width = KUI_FIXED(FIELD_W), .height = KUI_FIXED(30), .msg = PM_FILTER,
                      .max_length = FILTER_MAX - 1, .placeholder = "Search this folder",
                      .name = "Search this folder",
                      .tooltip = "Pictures whose names hold this (Ctrl+F)");
            gap(ui, 4);
            kui_dropdown(ui, sort_names[prefs.sort][prefs.descending ? 1 : 0], KUI_KEY("order"),
                         .height = KUI_FIXED(30), .min_width = 150, .msg = PM_SORT,
                         .checked = app.sort_open, .name = "Order");
            gap(ui, 4);
        }
        tool(ui, CMD_SLIDESHOW, GL_PLAY, false);
        tool(ui, CMD_MENU, GL_MENU, false);
    }
    kui_box(ui, .width = KUI_GROW, .height = KUI_FIXED(1),
            .background = KUI_TOKEN(KUI_C_SEPARATOR));
}

static int shown_index_of(int folder_index)
{
    for (int i = 0; i < app.shown_count; i++)
        if (app.shown[i] == folder_index)
            return i;
    return -1;
}

static void grid_page(kui_ui *ui, int32_t w, const struct shades *sh)
{
    if (app.shown_stale)
        app_shown_update();
    kui_column(ui, KUI_KEY("grid"), .width = KUI_GROW, .height = KUI_GROW) {
        grid_bar(ui, w);
        kui_stack(ui, KUI_KEY("grid-area"), .width = KUI_GROW, .height = KUI_GROW,
                  .align_x = KUI_CENTER, .align_y = KUI_END,
                  .background = KUI_ARGB(sh->backdrop)) {
            int columns = (w - 24) / TILE;
            if (columns < 1)
                columns = 1;
            int32_t left = (w - columns * TILE) / 2;
            if (left < 0)
                left = 0;
            struct kui_range in;
            kui_list(ui, in, KUI_KEY("tiles"), .variant = KUI_LIST_TILES,
                     .count = (uint32_t)app.shown_count, .value = shown_index_of(app.current),
                     .msg = PM_GRID, .item_width = TILE, .item_height = TILE + TILE_TEXT,
                     .width = KUI_GROW, .height = KUI_GROW,
                     .pad = { .left = (uint16_t)left, .top = 12, .bottom = 12 },
                     .name = "All photos") {
                if (in.count > 0 && painters(&tile_painters, &tile_capacity, in.count)) {
                    int lo = INT32_MAX, hi = -1;
                    for (uint32_t k = 0; k < in.count; k++) {
                        uint32_t i = in.first + k;
                        if (i >= (uint32_t)app.shown_count)
                            break;
                        int index = app.shown[i];
                        lo = index < lo ? index : lo;
                        hi = index > hi ? index : hi;
                        struct kui_painter *p = &tile_painters[k];
                        *p = (struct kui_painter){ .paint = tile_paint,
                                                   .user = (void *)(intptr_t)index,
                                                   .version = app.thumbs_version };
                        kui_item(ui, .key = kui_key_n("item", (uint64_t)index),
                                 .value = (int32_t)i, .checked = index == app.current,
                                 .msg = PM_TILE, .setters = tile_item,
                                 .setter_count = sizeof tile_item / sizeof tile_item[0],
                                 .name = app.folder.names[index]) {
                            kui_custom(ui, KUI_KEY("tile"), .width = KUI_GROW,
                                       .height = KUI_GROW, .painter = p,
                                       .name = app.folder.names[index]);
                        }
                    }
                    if (hi >= 0)
                        loader_thumbs_visible(lo, hi);
                }
            }
            if (app.shown_count == 0) {
                char text[FILTER_MAX + 64];
                if (app.folder.count > 0)
                    snprintf(text, sizeof text, "No picture's name holds \"%s\".", app.filter);
                else
                    strlcpy(text, "There are no pictures in this folder.", sizeof text);
                kui_text(ui, text, KUI_KEY("empty"), .width = KUI_GROW, .height = KUI_GROW,
                         .text_align = KUI_CENTER, .align_y = KUI_CENTER,
                         .color = KUI_TOKEN(KUI_C_TEXT_2));
            }
            bottom_notes(ui, w, sh, false);
        }
    }
}

/* ------------------------------------------------------------- frame -- */

void photos_view(kui_ui *ui, const void *state, void *user)
{
    (void)state;
    (void)user;
    const struct kui_theme *theme = kui_get_theme(ui);
    struct shades sh = shades_of(theme);
    bool dark = theme_dark(theme);
    int32_t w = 0, h = 0;
    kui_frame_points(ui, &w, &h);
    kui_column(ui, KUI_KEY("page"), .width = KUI_GROW, .height = KUI_GROW,
               .background = KUI_ARGB(sh.backdrop)) {
        window_commands(ui);
        if (prefs.menubar && !app.immersive && !app.slideshow)
            menu_bar(ui);
        if (app.mode == MODE_GRID)
            grid_page(ui, w, &sh);
        else
            photo_page(ui, w, &sh, dark);
    }
    menus_view(ui);
    sort_list(ui);
    dialog_view(ui);
}

void ui_free(void)
{
    gfx_surface_free(&app.layer);
    memset(&app.layer, 0, sizeof app.layer);
    app.layer_valid = false;
    free(strip_painters);
    free(tile_painters);
    strip_painters = tile_painters = NULL;
    strip_capacity = tile_capacity = 0;
}

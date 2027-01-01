/*
 * parts.c - Settings' look on Kovalen UI: headings, cards of rows, notes,
 * the hero card, and the anchors the search jumps to (settingsapp.h,
 * "THE PAGES ON KUI").
 *
 * Every page is made of these, so the pages look alike and a change of
 * look is made here once. The sizes are the ones Settings had before it
 * moved to kui (rows 44 points, cards 8-point corners, 14 points in,
 * headings in the second grey): the owner kept the layout (23 December
 * 2026) and kui's controls.
 *
 * ANCHORS. A heading or a row is named after its label - that is how the
 * meaning tree, a screen reader and an agent find it - and its id is
 * known as it is described: kui gives an element the id
 * kui_child_id(parent's id, key), so this file keys every container it
 * opens and follows the ids down from the page's column (main.c gives
 * it). The search then asks parts_anchor("Mute") for the row to bring
 * into view (kui_reveal) and light for a moment. Two rows of one page
 * with the same label get distinct keys (the second is numbered); the
 * first is the anchor.
 */
#include "settingsapp.h"

#define DEPTH_MAX    24
#define ANCHORS_MAX  160
/* Keys given in one frame, remembered to hand out each once. The
 * firewall page alone may show 256 rules of two keyed parts each, so
 * room for 2048 (it was 256: past it keys were not remembered, and two
 * parts could get one id - kui refused the frame's duplicate ids; audit
 * 17, L6). An open-addressing set, so a frame costs O(keys), not
 * O(keys^2), when the page is long. */
#define KEYS_MAX     2048
#define KEY_SLOTS    4096               /* a power of 2, twice KEYS_MAX     */
#define ICON_CACHE   48

static struct {
    kui_ui  *ui;
    kui_id   stack[DEPTH_MAX];
    int      depth;                     /* stack[depth - 1] is the parent  */
    int      cards;
    char     flash[SEARCH_TEXT_MAX];
    /* the anchors of the frame just described */
    struct { uint64_t hash; kui_id id; } anchors[ANCHORS_MAX];
    int      anchor_count;
    uint64_t keys[KEY_SLOTS];           /* keys given this frame, 0 empty  */
    int      key_count;
    bool     keys_full;                 /* more than KEYS_MAX: said once   */
} p;

static struct {
    enum icon_kind     icon;
    int32_t            px;
    struct gfx_surface s;
} icons[ICON_CACHE];
static int icon_count;

/* A case-blind hash of a name: anchors are found ignoring case. */
static uint64_t name_hash(const char *name)
{
    uint64_t h = 1469598103934665603ull;
    for (const char *c = name; c != NULL && *c != '\0'; c++) {
        char ch = *c >= 'A' && *c <= 'Z' ? (char)(*c - 'A' + 'a') : *c;
        h = (h ^ (uint8_t)ch) * 1099511628211ull;
    }
    return h;
}

static bool same_name(const char *a, const char *b)
{
    return a != NULL && b != NULL && name_hash(a) == name_hash(b) &&
           strlen(a) == strlen(b);
}

void parts_begin(kui_ui *ui, kui_id column, const char *flash)
{
    p.ui = ui;
    p.depth = 1;
    p.stack[0] = column;
    p.cards = 0;
    p.anchor_count = 0;
    if (p.key_count > 0)
        memset(p.keys, 0, sizeof p.keys);
    p.key_count = 0;
    strlcpy(p.flash, flash != NULL ? flash : "", sizeof p.flash);
}

void parts_end(void)
{
    p.depth = 0;
}

/* Is `key` free this frame? Then it is taken now, and true. Key 0 is
 * never stored (it marks a free slot). */
static bool key_take(uint64_t key)
{
    if (key == 0)
        return true;
    size_t i = (size_t)(key ^ (key >> 29)) & (KEY_SLOTS - 1);
    while (p.keys[i] != 0) {
        if (p.keys[i] == key)
            return false;
        i = (i + 1) & (KEY_SLOTS - 1);
    }
    if (p.key_count < KEYS_MAX) {
        p.keys[i] = key;
        p.key_count++;
    } else if (!p.keys_full) {
        /* Past the set's room a key may be given twice (kui then refuses
         * the frame's duplicate). No page comes near it; said once. */
        p.keys_full = true;
        printf("settings: more than %d keyed parts on one page\n", KEYS_MAX);
    }
    return true;
}

/* A key for `name` not used yet in this frame (the n-th of that name). */
static uint64_t fresh_key(const char *kind, const char *name)
{
    char text[SEARCH_TEXT_MAX + 8];
    snprintf(text, sizeof text, "%s:%s", kind, name != NULL ? name : "");
    for (uint64_t n = 0;; n++) {
        uint64_t key = n == 0 ? kui_key(text) : kui_key_n(text, n);
        if (key_take(key))
            return key;
    }
}

static kui_id parent_id(void)
{
    return p.depth > 0 ? p.stack[p.depth - 1] : 0;
}

/* Open a container of the tracked chain. */
static void open_tracked(kui_ui *ui, enum kui_kind kind, struct kui_props props)
{
    props.size = sizeof props;
    kui_id id = kui_child_id(parent_id(), props.key);
    kui_open(ui, kind, &props);
    if (p.depth < DEPTH_MAX)
        p.stack[p.depth] = id;
    p.depth++;                          /* (past DEPTH_MAX: ids unknown) */
}

static void anchor_add(const char *name, kui_id id)
{
    if (name == NULL || name[0] == '\0' || p.anchor_count >= ANCHORS_MAX)
        return;
    uint64_t h = name_hash(name);
    for (int i = 0; i < p.anchor_count; i++)
        if (p.anchors[i].hash == h)
            return;                     /* the first of that name */
    p.anchors[p.anchor_count].hash = h;
    p.anchors[p.anchor_count].id = id;
    p.anchor_count++;
}

kui_id parts_anchor(const char *name)
{
    uint64_t h = name_hash(name);
    for (int i = 0; i < p.anchor_count; i++)
        if (p.anchors[i].hash == h)
            return p.anchors[i].id;
    return 0;
}

kui_id parts_anchor_control(const char *name)
{
    kui_id row = parts_anchor(name);
    return row != 0 ? kui_child_id(row, kui_key("ctl")) : 0;
}

void part_close(kui_ui *ui)
{
    if (p.depth > 1)
        p.depth--;
    kui_close(ui);
}

void part_heading(kui_ui *ui, const char *text)
{
    uint64_t key = fresh_key("h", text);
    if (p.depth <= DEPTH_MAX)
        anchor_add(text, kui_child_id(parent_id(), key));
    kui_text(ui, text, .key = key, .font = KUI_FONT(KUI_F_STRONG),
             .color = KUI_TOKEN(KUI_C_TEXT_2), .width = KUI_GROW,
             .pad = { .left = 2, .top = 14, .bottom = 2 },
             .background = same_name(text, p.flash) ? KUI_TOKEN(KUI_C_ROW_SELECTED)
                                                    : (struct kui_color){ 0 });
}

void part_card_open(kui_ui *ui, const char *key)
{
    part_card_open_flags(ui, key, 0);
}

void part_card_open_flags(kui_ui *ui, const char *key, uint32_t flags)
{
    char name[24];
    if (key == NULL) {
        snprintf(name, sizeof name, "%d", p.cards++);
        key = name;
    }
    open_tracked(ui, KUI_COLUMN, (struct kui_props){
        .key = fresh_key("card", key), .width = KUI_GROW,
        .background = KUI_TOKEN(KUI_C_CARD), .border = KUI_TOKEN(KUI_C_CARD_BORDER),
        .radius = 8, .pad = { .top = 2, .bottom = 2 }, .flags = flags });
}

void part_row_open(kui_ui *ui, const char *label, const char *detail)
{
    part_row_open_picture(ui, label, detail, NULL, 0);
}

void part_row_open_picture(kui_ui *ui, const char *label, const char *detail,
                           const struct gfx_surface *picture, uint64_t version)
{
    uint64_t key = fresh_key("row", label);
    if (p.depth <= DEPTH_MAX)
        anchor_add(label, kui_child_id(parent_id(), key));
    bool lit = same_name(label, p.flash);
    open_tracked(ui, KUI_ROW, (struct kui_props){
        .key = key, .width = KUI_GROW, .min_height = 44, .gap = 12,
        .align_y = KUI_CENTER, .pad = { .left = 14, .right = 14, .top = 6, .bottom = 6 },
        .radius = 6, .name = label,
        .background = lit ? KUI_TOKEN(KUI_C_ROW_SELECTED) : (struct kui_color){ 0 } });
    if (picture != NULL)
        kui_image(ui, .key = kui_key("picture"), .width = KUI_FIXED(16),
                  .height = KUI_FIXED(16), .image = picture, .image_version = version);
    kui_column(ui, .key = kui_key("words"), .width = KUI_GROW, .gap = 1) {
        kui_text(ui, label, .flags = KUI_WRAP, .width = KUI_GROW);
        if (detail != NULL && detail[0] != '\0')
            kui_text(ui, detail, .flags = KUI_WRAP, .width = KUI_GROW,
                     .font = KUI_FONT(KUI_F_CAPTION), .color = KUI_TOKEN(KUI_C_TEXT_3));
    }
}

void part_row_open_painted(kui_ui *ui, const char *label, const char *detail,
                           const struct kui_painter *painter)
{
    uint64_t key = fresh_key("row", label);
    if (p.depth <= DEPTH_MAX)
        anchor_add(label, kui_child_id(parent_id(), key));
    bool lit = same_name(label, p.flash);
    open_tracked(ui, KUI_ROW, (struct kui_props){
        .key = key, .width = KUI_GROW, .min_height = 44, .gap = 12,
        .align_y = KUI_CENTER, .pad = { .left = 14, .right = 14, .top = 6, .bottom = 6 },
        .radius = 6, .name = label,
        .background = lit ? KUI_TOKEN(KUI_C_ROW_SELECTED) : (struct kui_color){ 0 } });
    if (painter != NULL)
        kui_custom(ui, .key = kui_key("picture"), .painter = painter,
                   .width = KUI_FIXED(20), .height = KUI_FIXED(20));
    kui_column(ui, .key = kui_key("words"), .width = KUI_GROW, .gap = 1) {
        kui_text(ui, label, .flags = KUI_WRAP, .width = KUI_GROW);
        if (detail != NULL && detail[0] != '\0')
            kui_text(ui, detail, .flags = KUI_WRAP, .width = KUI_GROW,
                     .font = KUI_FONT(KUI_F_CAPTION), .color = KUI_TOKEN(KUI_C_TEXT_3));
    }
}

void part_line(kui_ui *ui)
{
    kui_row(ui, .key = fresh_key("line", ""), .width = KUI_GROW,
            .pad = { .left = 14, .right = 14 }) {
        kui_separator(ui);
    }
}

void part_value(kui_ui *ui, const char *label, const char *detail, const char *value)
{
    part_row_open(ui, label, detail);
    if (value != NULL)
        kui_text(ui, value, .key = kui_key("ctl"), .color = KUI_TOKEN(KUI_C_TEXT_2),
                 .max_width = 380, .flags = KUI_WRAP, .text_align = KUI_END);
    part_close(ui);
}

void part_switch(kui_ui *ui, const char *label, const char *detail, int id, bool on,
                 bool enabled)
{
    part_row_open(ui, label, detail);
    kui_switch(ui, "", .key = kui_key("ctl"), .name = label, .checked = on, .msg = PM(id),
               .flags = enabled ? 0 : KUI_DISABLED);
    part_close(ui);
}

void part_choices(kui_ui *ui, const char *label, const char *detail, int id,
                  const char *const *labels, int count, int chosen, bool enabled)
{
    part_row_open(ui, label, detail);
    kui_segmented(ui, .key = kui_key("ctl"), .name = label) {
        for (int i = 0; i < count; i++)
            kui_segment(ui, labels[i], KUI_KEY_N("seg", (uint64_t)i), .checked = i == chosen,
                        .msg = PMC(id, i), .flags = enabled ? 0 : KUI_DISABLED);
    }
    part_close(ui);
}

void part_slider(kui_ui *ui, const char *label, const char *detail, int id, int32_t value,
                 int32_t min, int32_t max, int32_t step, bool enabled)
{
    part_row_open(ui, label, detail);
    kui_slider(ui, .key = kui_key("ctl"), .name = label, .value = value, .min = min,
               .max = max, .step = step, .msg = PM(id), .width = KUI_FIXED(220),
               .flags = enabled ? 0 : KUI_DISABLED);
    part_close(ui);
}

static uint8_t button_variant(enum part_style style)
{
    return style == PART_PRIMARY ? KUI_BUTTON_PRIMARY
         : style == PART_DANGER  ? KUI_BUTTON_DANGER : KUI_BUTTON_NORMAL;
}

void part_action(kui_ui *ui, const char *label, const char *detail, const char *button,
                 int id, int choice, enum part_style style, bool enabled)
{
    part_row_open(ui, label, detail);
    kui_button(ui, button, .key = kui_key("ctl"), .msg = PMC(id, choice),
               .variant = button_variant(style), .flags = enabled ? 0 : KUI_DISABLED);
    part_close(ui);
}

void part_button(kui_ui *ui, const char *label, int id, int choice, enum part_style style,
                 bool enabled)
{
    kui_button(ui, label, .key = fresh_key("button", label), .msg = PMC(id, choice),
               .variant = button_variant(style), .flags = enabled ? 0 : KUI_DISABLED);
}

void part_buttons_open(kui_ui *ui)
{
    open_tracked(ui, KUI_ROW, (struct kui_props){
        .key = fresh_key("buttons", ""), .width = KUI_GROW, .gap = 8,
        .align_x = KUI_END, .align_y = KUI_CENTER, .pad = { .top = 4 } });
}

void part_table(kui_ui *ui, const char *key, const char *const *labels,
                const char *const *values, int count)
{
    part_card_open(ui, key);
    for (int i = 0; i < count; i++) {
        if (i > 0)
            part_line(ui);
        part_value(ui, labels[i], NULL, values[i]);
    }
    part_close(ui);
}

void part_note(kui_ui *ui, const char *text)
{
    kui_text(ui, text, .key = fresh_key("note", text), .flags = KUI_WRAP, .width = KUI_GROW,
             .font = KUI_FONT(KUI_F_CAPTION), .color = KUI_TOKEN(KUI_C_TEXT_3),
             .pad = { .left = 2, .right = 2, .top = 2 });
}

static enum kui_color_token dot_token(enum part_dot dot)
{
    switch (dot) {
    case DOT_GOOD:    return KUI_C_GOOD;
    case DOT_WARNING: return KUI_C_WARNING;
    case DOT_DANGER:  return KUI_C_DANGER;
    default:          return KUI_C_TEXT_3;
    }
}

void part_status(kui_ui *ui, const char *text, enum part_dot dot)
{
    kui_text(ui, text, .key = fresh_key("status", text), .flags = KUI_WRAP, .width = KUI_GROW,
             .color = KUI_TOKEN(dot == DOT_NONE ? KUI_C_TEXT_2 : dot_token(dot)),
             .pad = { .left = 2, .right = 2 });
}

void part_dot(kui_ui *ui, enum part_dot dot)
{
    if (dot == DOT_NONE)
        return;
    kui_box(ui, .width = KUI_FIXED(8), .height = KUI_FIXED(8), .radius = 4,
            .background = KUI_TOKEN(dot_token(dot)));
}

/* The icon `icon` drawn at px pixels, kept for the program's life. */
static const struct gfx_surface *icon_picture(enum icon_kind icon, int32_t px)
{
    for (int i = 0; i < icon_count; i++)
        if (icons[i].icon == icon && icons[i].px == px)
            return &icons[i].s;
    if (icon_count == ICON_CACHE || px <= 0 || px > 256)
        return NULL;                    /* (a fixed handful of sizes is used) */
    struct gfx_surface *s = &icons[icon_count].s;
    if (gfx_surface_alloc(s, px, px) < 0)
        return NULL;                    /* no memory: the row shows no icon */
    for (int32_t y = 0; y < px; y++)
        memset(&s->pixels[(size_t)y * (size_t)s->stride], 0, (size_t)px * sizeof(uint32_t));
    draw_category_icon(s, 0, 0, px, icon);
    icons[icon_count].icon = icon;
    icons[icon_count].px = px;
    return &icons[icon_count++].s;
}

void part_icon(kui_ui *ui, enum icon_kind icon, int32_t points)
{
    const struct gfx_surface *s = icon_picture(icon, kui_px(ui, points));
    kui_image(ui, .width = KUI_FIXED(points), .height = KUI_FIXED(points), .image = s,
              .image_version = ((uint64_t)icon << 16) | (uint64_t)points);
}

bool part_text(const struct kui_msg *m, char *out, size_t size)
{
    if (size == 0)
        return false;
    size_t n = m->text != NULL ? m->text_len : 0;
    bool fits = n < size;
    if (!fits)
        n = size - 1;
    if (n > 0)
        memcpy(out, m->text, n);
    out[n] = '\0';
    return fits;
}

uint64_t part_anchor_key(const char *name)
{
    uint64_t key = fresh_key("anchor", name);
    if (p.depth <= DEPTH_MAX)
        anchor_add(name, kui_child_id(parent_id(), key));
    return key;
}

void part_hero(kui_ui *ui, enum icon_kind icon, const char *title, const char *line,
               enum part_dot dot)
{
    uint64_t key = fresh_key("hero", title);
    if (p.depth <= DEPTH_MAX)
        anchor_add(title, kui_child_id(parent_id(), key));
    kui_row(ui, .key = key, .width = KUI_GROW, .gap = 18, .align_y = KUI_CENTER,
            .background = KUI_TOKEN(KUI_C_CARD), .border = KUI_TOKEN(KUI_C_CARD_BORDER),
            .radius = 8, .pad = { .left = 20, .right = 14, .top = 18, .bottom = 18 },
            .name = title) {
        part_icon(ui, icon, 52);
        kui_column(ui, .width = KUI_GROW, .gap = 6) {
            kui_text(ui, title, .font = KUI_FONT(KUI_F_TITLE), .flags = KUI_WRAP,
                     .width = KUI_GROW);
            kui_row(ui, .width = KUI_GROW, .gap = 8, .align_y = KUI_CENTER) {
                part_dot(ui, dot);
                kui_text(ui, line, .color = KUI_TOKEN(KUI_C_TEXT_2), .flags = KUI_WRAP,
                         .width = KUI_GROW);
            }
        }
    }
}

void parts_free(void)
{
    for (int i = 0; i < icon_count; i++)
        gfx_surface_free(&icons[i].s);
    icon_count = 0;
}

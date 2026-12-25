/*
 * layoutfile.c - Kovalen UI's layout files (kui.h "layout files";
 * TOOLKIT.md sections 5 and 6c): load and check one, save it again in its
 * canonical form, give a ui its classes and templates, and describe its
 * view into a frame.
 *
 * xml.c reads the file's structure; this gives it meaning, with the
 * catalogue (catalog.c) as the only source of what an element is and what
 * its properties are. Everything is checked when the file is loaded:
 * every element, attribute and value, the tree's shape, the names it
 * refers to, each class and each template (with kui_template_add's own
 * check). A loaded layout is therefore always one kui can describe; what
 * can still be missing at view time is only what the program supplies
 * (its messages, bound values, slots), and that is reported, not fatal.
 *
 * Describing a layout is cheap: the file's values are kept as a ready
 * kui_props per element, so a frame is one pass of the elements with no
 * parsing, and only bound values call back into the program.
 *
 * Saving writes the one canonical form - the XML declaration, two-space
 * indents, classes, then templates, then the view, attributes in the
 * catalogue's order, comments dropped - so that save(load(save(x))) is
 * save(x) byte for byte (the host tests and the fuzzer check it).
 */
#include "kui/internal.h"
#include "kui/xml.h"

#define VIEW_DEPTH_MAX   48             /* the file's own nesting             */
#define VIEW_LEVELS_MAX  (KUI_MAX_DEPTH - 8)    /* kui's open levels the view
                                           may use: a group or an expander
                                           opens two; 8 are left for the
                                           program around it and in slots   */
#define ANCHORS_MAX      256
#define NAME_BYTES_MAX   63

/* The conveniences (catalogue entries with kind 0), by name. */
enum comp {
    C_NONE, C_SLOT, C_CARD, C_GROUP, C_EXPANDER, C_DIALOG, C_MENU, C_MENU_SEP, C_SEP,
    C_SEP_V, C_MENUBAR, C_TOOLBAR, C_TOOLBAR_LINE, C_STATUSBAR, C_TAB_PAGE, C_SEGMENTED,
    C_EMPTY, C_INFOBAR, C_TIME, C_COUNT
};
static const char *const comp_names[C_COUNT] = {
    NULL, "slot", "card", "group", "expander", "dialog", "menu", "menu-separator",
    "separator", "separator-v", "menubar", "toolbar", "toolbar-line", "statusbar",
    "tab-page", "segmented", "empty", "infobar", "time-picker",
};

/* One element of the view, or one part of a template, as the file gave it. */
struct lnode {
    uint16_t elem;                      /* index in the catalogue            */
    uint8_t  comp;                      /* enum comp                          */
    uint8_t  depth;                     /* the view's (or template's) root: 0 */
    uint32_t at;                        /* byte offset in the file            */
    uint32_t end;                       /* view: one past its subtree         */
    struct kui__props given;            /* properties the file wrote          */
    struct kui__props bound;            /* ... as "{name}"                    */
    struct kui_props p;                 /* the values (no strings in it)      */
    uint32_t str[KUI__P_TOTAL];         /* pool offset + 1 of a string value
                                           or a binding's name; 0: none      */
    bool     open;                      /* expander                           */
    uint8_t  status;                    /* infobar: index of its word         */
    uint8_t  source, part, fill, show;  /* a template part's                  */
    uint32_t bind;
    uint32_t set_first, set_count;      /* a template part's setters          */
    uint16_t msg_name;                  /* index + 1 in names; 0: none        */
    int16_t  anchor_slot;               /* placed by this anchor, or -1       */
    int16_t  own_slot;                  /* it is an anchor: its slot, or -1   */
    int16_t  template_index;            /* -1: the built-in look              */
    uint8_t  levels;                    /* view: kui's open levels around its
                                           children (a group opens two)      */
    bool     layer;                     /* view: a pop-up (its parent is the
                                           window, wherever it is written)   */
};

struct ltemplate {
    uint32_t name;                      /* pool offset                        */
    uint32_t first, count;              /* in pnodes and parts                */
    struct kui_template t;
};

struct lclass {
    uint32_t name;
    uint32_t first, count;              /* in setters                         */
};

struct kui_layout {
    char    *pool;                      /* every string the file gave         */
    struct lnode *view;
    uint32_t view_count;
    struct lnode *pnodes;               /* the templates' parts, as read      */
    struct kui_part *parts;             /* ... and as kui takes them          */
    uint32_t pnode_count;
    struct kui_setter *setters;
    uint32_t setter_count, setter_capacity;
    struct ltemplate *templates;
    uint32_t template_count;
    struct lclass *classes;
    uint32_t class_count;
    uint32_t names[KUI_LAYOUT_NAMES];   /* message names (pool offsets)       */
    uint32_t name_count;
    uint32_t anchor_count;
    bool     has_slots, has_bindings;
    uint64_t serial;                    /* which file, in a ui's install list */
};

/* --------------------------------------------------------- the words -- */

#define FONT_WORDS   "caption body strong subtitle title display mono"
#define SETTER_PROPS "background border color radius font visible"

/* The words a CHOICE or WORDS property of element e takes. */
static const char *choices_of(const struct kui_cat_element *e, uint32_t prop)
{
    if (prop == KUI__P_VARIANT)
        return e->variants;
    return kui_catalog_props(NULL)[prop].choices;
}

static bool color_token(const char *s, size_t n, uint32_t *t)
{
    for (uint32_t i = 0; i < KUI_COLOR_COUNT; i++) {
        const char *name = kui_color_name((enum kui_color_token)i);
        if (strlen(name) == n && memcmp(name, s, n) == 0) {
            *t = i;
            return true;
        }
    }
    return false;
}

static bool size_token(const char *s, size_t n, uint32_t *t)
{
    for (uint32_t i = 0; i < KUI_SIZE_COUNT; i++) {
        const char *name = kui_size_name((enum kui_size_token)i);
        if (strlen(name) == n && memcmp(name, s, n) == 0) {
            *t = i;
            return true;
        }
    }
    return false;
}

static bool font_token(const char *s, size_t n, uint32_t *t)
{
    int32_t i = kui__word_index(FONT_WORDS, s, n);
    if (i < 0)
        return false;
    *t = (uint32_t)i;
    return true;
}

/* A whole number: an optional '-', then 1-12 digits. */
static bool read_int(const char *s, size_t n, int64_t *out)
{
    size_t i = 0;
    bool negative = false;
    if (n > 0 && s[0] == '-') {
        negative = true;
        i = 1;
    }
    if (i == n || n - i > 12)
        return false;
    int64_t v = 0;
    for (; i < n; i++) {
        if (s[i] < '0' || s[i] > '9')
            return false;
        v = v * 10 + (s[i] - '0');
    }
    *out = negative ? -v : v;
    return true;
}

static bool read_hex(const char *s, size_t n, uint32_t *out)
{
    uint32_t v = 0;
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        uint32_t d;
        if (c >= '0' && c <= '9')
            d = (uint32_t)(c - '0');
        else if (c >= 'a' && c <= 'f')
            d = (uint32_t)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F')
            d = (uint32_t)(c - 'A' + 10);
        else
            return false;
        v = v << 4 | d;
    }
    *out = v;
    return true;
}

/* #RRGGBB or #AARRGGBB. */
static bool parse_argb(const char *s, size_t n, uint32_t *out)
{
    if (n == 7 && s[0] == '#' && read_hex(s + 1, 6, out)) {
        *out |= 0xFF000000u;
        return true;
    }
    return n == 9 && s[0] == '#' && read_hex(s + 1, 8, out);
}

static bool name_valid(const char *s, size_t n, size_t max)
{
    if (n == 0 || n > max)
        return false;
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
              c == '-' || c == '_'))
            return false;
    }
    return true;
}

/* --------------------------------------------- numbers in properties -- */

/* A number-like property's value (int, bool, choice index, word bits). */
static int64_t num_get(const struct lnode *n, uint32_t prop)
{
    const struct kui_props *p = &n->p;
    switch (prop) {
    case KUI__P_VARIANT:     return p->variant;
    case KUI__P_DISABLED:    return (p->flags & KUI_DISABLED) != 0;
    case KUI__P_CHECKED:     return p->checked;
    case KUI__P_OPEN:        return n->open;
    case KUI__P_VALUE:       return p->value;
    case KUI__P_MIN:         return p->min;
    case KUI__P_MAX:         return p->max;
    case KUI__P_STEP:        return p->step;
    case KUI__P_WARN_AT:     return p->warn_at;
    case KUI__P_DANGER_AT:   return p->danger_at;
    case KUI__P_MAX_LENGTH:  return p->max_length;
    case KUI__P_MARK:        return p->mark;
    case KUI__P_STATUS:      return n->status;
    case KUI__P_MIN_WIDTH:   return p->min_width;
    case KUI__P_MAX_WIDTH:   return p->max_width;
    case KUI__P_MIN_HEIGHT:  return p->min_height;
    case KUI__P_MAX_HEIGHT:  return p->max_height;
    case KUI__P_GAP:         return p->gap;
    case KUI__P_ALIGN_X:     return p->align_x;
    case KUI__P_ALIGN_Y:     return p->align_y;
    case KUI__P_COLUMNS:     return p->columns;
    case KUI__P_RADIUS:      return p->radius;
    case KUI__P_FONT:        return p->font == 0 ? -1 : p->font - 1;   /* -1: not set */
    case KUI__P_TEXT_ALIGN:  return p->text_align;
    case KUI__P_WRAP:        return (p->flags & KUI_WRAP) != 0;
    case KUI__P_CLIP:        return (p->flags & KUI_CLIP) != 0;
    case KUI__P_FOCUSABLE:   return (p->flags & KUI_FOCUSABLE) != 0;
    case KUI__P_LEVEL:       return p->level;
    case KUI__P_PLACEMENT:   return p->placement;
    case KUI__P_AT_X:        return p->at_x;
    case KUI__P_AT_Y:        return p->at_y;
    case KUI__P_COUNT:       return p->count;
    case KUI__P_ITEM_HEIGHT: return p->item_height;
    case KUI__P_ITEM_WIDTH:  return p->item_width;
    case KUI__P_SHORTCUT:    return p->shortcut;
    case KUI__P_MULTI:       return (p->flags & KUI_MULTI) != 0;
    case KUI__P_FONT_SIZE:   return p->font_size;
    case KUI__P_TRACK:       return (p->flags & KUI_TRACK) != 0;
    case KUI__P_PERSON_ONLY: return (p->flags & KUI_PERSON_ONLY) != 0;
    case KUI__P_CURSOR:      return p->cursor;
    case KUI__P_CONTENT_COLORS: return (p->flags & KUI_CONTENT_COLORS) != 0;
    case KUI__P_WHEEL_PASSES: return (p->flags & KUI_WHEEL_PASSES) != 0;
    case KUI__P_SHARE:       return p->share > (uint64_t)INT64_MAX ? INT64_MAX
                                                                   : (int64_t)p->share;
    case KUI__P_SOURCE:      /* the words: none label detail (text is text=) */
        return n->source == KUI_SRC_DETAIL ? 2 : n->source;
    case KUI__P_PART:        return n->part;
    case KUI__P_BIND:        return n->bind >> 1;      /* word i: KUI_PROP_BIT(i + 1) */
    case KUI__P_FILL:        return n->fill;
    case KUI__P_SHOW:        return n->show;
    default:                 return 0;
    }
}

static void flag(struct kui_props *p, uint32_t bit, int64_t v)
{
    p->flags = v ? (p->flags | bit) : (p->flags & ~bit);
}

static void num_set(struct lnode *n, uint32_t prop, int64_t v)
{
    struct kui_props *p = &n->p;
    switch (prop) {
    case KUI__P_VARIANT:     p->variant = (uint8_t)v; break;
    case KUI__P_DISABLED:    flag(p, KUI_DISABLED, v); break;
    case KUI__P_CHECKED:     p->checked = v != 0; break;
    case KUI__P_OPEN:        n->open = v != 0; break;
    case KUI__P_VALUE:       p->value = (int32_t)v; break;
    case KUI__P_MIN:         p->min = (int32_t)v; break;
    case KUI__P_MAX:         p->max = (int32_t)v; break;
    case KUI__P_STEP:        p->step = (int32_t)v; break;
    case KUI__P_WARN_AT:     p->warn_at = (int32_t)v; break;
    case KUI__P_DANGER_AT:   p->danger_at = (int32_t)v; break;
    case KUI__P_MAX_LENGTH:  p->max_length = (uint32_t)v; break;
    case KUI__P_MARK:        p->mark = (uint8_t)v; break;
    case KUI__P_STATUS:      n->status = (uint8_t)v; break;
    case KUI__P_MIN_WIDTH:   p->min_width = (uint16_t)v; break;
    case KUI__P_MAX_WIDTH:   p->max_width = (uint16_t)v; break;
    case KUI__P_MIN_HEIGHT:  p->min_height = (uint16_t)v; break;
    case KUI__P_MAX_HEIGHT:  p->max_height = (uint16_t)v; break;
    case KUI__P_GAP:         p->gap = (uint16_t)v; break;
    case KUI__P_ALIGN_X:     p->align_x = (uint8_t)v; break;
    case KUI__P_ALIGN_Y:     p->align_y = (uint8_t)v; break;
    case KUI__P_COLUMNS:     p->columns = (uint8_t)v; break;
    case KUI__P_RADIUS:      p->radius = (uint16_t)v; break;
    case KUI__P_FONT:        p->font = (uint8_t)(v + 1); break;
    case KUI__P_TEXT_ALIGN:  p->text_align = (uint8_t)v; break;
    case KUI__P_WRAP:        flag(p, KUI_WRAP, v); break;
    case KUI__P_CLIP:        flag(p, KUI_CLIP, v); break;
    case KUI__P_FOCUSABLE:   flag(p, KUI_FOCUSABLE, v); break;
    case KUI__P_LEVEL:       p->level = (uint8_t)v; break;
    case KUI__P_PLACEMENT:   p->placement = (uint8_t)v; break;
    case KUI__P_AT_X:        p->at_x = (int32_t)v; break;
    case KUI__P_AT_Y:        p->at_y = (int32_t)v; break;
    case KUI__P_COUNT:       p->count = (uint32_t)v; break;
    case KUI__P_ITEM_HEIGHT: p->item_height = (uint16_t)v; break;
    case KUI__P_ITEM_WIDTH:  p->item_width = (uint16_t)v; break;
    case KUI__P_SHORTCUT:    p->shortcut = (uint32_t)v; break;
    case KUI__P_MULTI:       flag(p, KUI_MULTI, v); break;
    case KUI__P_FONT_SIZE:   p->font_size = (uint16_t)v; break;
    case KUI__P_TRACK:       flag(p, KUI_TRACK, v); break;
    case KUI__P_PERSON_ONLY: flag(p, KUI_PERSON_ONLY, v); break;
    case KUI__P_CURSOR:      p->cursor = (uint8_t)v; break;
    case KUI__P_CONTENT_COLORS: flag(p, KUI_CONTENT_COLORS, v); break;
    case KUI__P_WHEEL_PASSES: flag(p, KUI_WHEEL_PASSES, v); break;
    case KUI__P_SHARE:       p->share = v < 0 ? 0 : (uint64_t)v; break;
    case KUI__P_SOURCE:      n->source = v == 2 ? KUI_SRC_DETAIL : (uint8_t)v; break;
    case KUI__P_PART:        n->part = (uint8_t)v; break;
    case KUI__P_BIND:        n->bind = (uint32_t)v << 1; break;
    case KUI__P_FILL:        n->fill = (uint8_t)v; break;
    case KUI__P_SHOW:        n->show = (uint8_t)v; break;
    default:                 break;
    }
}

/* Whether property `prop` of n has a value other than "not given". */
static bool has_value(const struct lnode *n, uint32_t prop)
{
    switch (kui_catalog_props(NULL)[prop].type) {
    case KUI_CAT_TEXT:
    case KUI_CAT_NAME:
        return n->str[prop] != 0;
    case KUI_CAT_LENGTH: {
        const struct kui_length *l = prop == KUI__P_WIDTH ? &n->p.width : &n->p.height;
        return l->mode != 0 || l->value != 0;
    }
    case KUI_CAT_EDGES:
        return n->p.pad.left || n->p.pad.top || n->p.pad.right || n->p.pad.bottom;
    case KUI_CAT_COLOR: {
        const struct kui_color *c = prop == KUI__P_BACKGROUND ? &n->p.background
                                  : prop == KUI__P_BORDER ? &n->p.border : &n->p.color;
        return c->kind != 0 || c->value != 0;
    }
    default:
        return prop == KUI__P_FONT ? n->p.font != 0 : num_get(n, prop) != 0;
    }
}

/* ------------------------------------------------------------ loading -- */

struct loader {
    struct kui__xml   *x;
    struct kui_layout *l;
    struct kui_layout_error *err;
    int                error;
};

static int refuse(struct loader *ld, uint32_t at, int error, const char *format, ...)
    __attribute__((format(printf, 4, 5)));
static int refuse(struct loader *ld, uint32_t at, int error, const char *format, ...)
{
    if (ld->error == 0) {
        ld->error = error;
        if (ld->err != NULL) {
            kui__xml_where(ld->x, at, &ld->err->line, &ld->err->column);
            va_list args;
            va_start(args, format);
            vsnprintf(ld->err->message, sizeof ld->err->message, format, args);
            va_end(args);
        }
    }
    return error;
}

static const char *xname(const struct loader *ld, uint32_t node)
{
    return ld->x->pool + ld->x->nodes[node].name;
}

static const char *xstr(const struct loader *ld, uint32_t off)
{
    return ld->x->pool + off;
}

/* One past the last node of node i's subtree. */
static uint32_t subtree_end(const struct kui__xml *x, uint32_t i)
{
    uint32_t j = i + 1;
    while (j < x->node_count && x->nodes[j].depth > x->nodes[i].depth)
        j++;
    return j;
}

/* An element's text, trimmed (in place, in the pool): its offset, or
 * UINT32_MAX when it has none. */
static uint32_t trimmed_text(struct loader *ld, uint32_t node)
{
    struct kui__xml_node *xn = &ld->x->nodes[node];
    if (xn->text == UINT32_MAX)
        return UINT32_MAX;
    char *s = ld->x->pool + xn->text;
    size_t n = xn->text_length;
    size_t a = 0;
    while (a < n && (s[a] == ' ' || s[a] == '\t' || s[a] == '\n' || s[a] == '\r'))
        a++;
    while (n > a && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\n' || s[n - 1] == '\r'))
        n--;
    if (n == a)
        return UINT32_MAX;
    s[n] = '\0';
    return xn->text + (uint32_t)a;
}

/* "{name}": a binding (its name's offset in *name), else a literal (with
 * a leading "{{" made "{": its offset in *literal). */
static bool binding_of(struct loader *ld, uint32_t value, uint32_t at, uint32_t *name,
                       uint32_t *literal)
{
    const char *s = xstr(ld, value);
    size_t n = strlen(s);
    if (n >= 2 && s[0] == '{' && s[1] == '{') {
        *literal = value + 1;
        *name = UINT32_MAX;
        return true;
    }
    if (n >= 1 && s[0] == '{') {
        if (n < 3 || s[n - 1] != '}' || !name_valid(s + 1, n - 2, NAME_BYTES_MAX)) {
            refuse(ld, at, -EINVAL,
                   "\"%.40s\": a binding is {name} (write {{ for a literal {)", s);
            return false;
        }
        ld->x->pool[value + n - 1] = '\0';
        *name = value + 1;
        *literal = UINT32_MAX;
        return true;
    }
    *literal = value;
    *name = UINT32_MAX;
    return true;
}

/* A length: auto, *, N*, N or a size token. */
static bool parse_length(const char *s, struct kui_length *out)
{
    size_t n = strlen(s);
    int64_t v;
    uint32_t t;
    if (strcmp(s, "auto") == 0) {
        *out = (struct kui_length){ KUI_SIZE_FIT, 0 };
    } else if (strcmp(s, "*") == 0) {
        *out = (struct kui_length){ KUI_SIZE_GROW, 1 };
    } else if (n >= 2 && s[n - 1] == '*' && s[0] != '-' && read_int(s, n - 1, &v) && v <= 65535) {
        *out = (struct kui_length){ KUI_SIZE_GROW, (uint16_t)v };
    } else if (s[0] != '-' && read_int(s, n, &v) && v <= 65535) {
        *out = (struct kui_length){ KUI_SIZE_FIXED, (uint16_t)v };
    } else if (size_token(s, n, &t)) {
        *out = (struct kui_length){ KUI_SIZE_TOKEN, (uint16_t)t };
    } else {
        return false;
    }
    return true;
}

/* Edges: N; X,Y; or L,T,R,B. */
static bool parse_edges(const char *s, struct kui_edges *out)
{
    int64_t v[4];
    uint32_t count = 0;
    const char *p = s;
    for (;;) {
        while (*p == ' ')
            p++;
        const char *start = p;
        while (*p >= '0' && *p <= '9')
            p++;
        if (count == 4 || !read_int(start, (size_t)(p - start), &v[count]) || v[count] > 65535)
            return false;
        count++;
        while (*p == ' ')
            p++;
        if (*p == '\0')
            break;
        if (*p != ',')
            return false;
        p++;
    }
    if (count == 1)
        *out = (struct kui_edges){ (uint16_t)v[0], (uint16_t)v[0], (uint16_t)v[0], (uint16_t)v[0] };
    else if (count == 2)
        *out = (struct kui_edges){ (uint16_t)v[0], (uint16_t)v[1], (uint16_t)v[0], (uint16_t)v[1] };
    else if (count == 4)
        *out = (struct kui_edges){ (uint16_t)v[0], (uint16_t)v[1], (uint16_t)v[2], (uint16_t)v[3] };
    else
        return false;
    return true;
}

static bool parse_color(const char *s, struct kui_color *out)
{
    size_t n = strlen(s);
    uint32_t v;
    if (strcmp(s, "none") == 0)
        *out = (struct kui_color){ 0, 0 };
    else if (parse_argb(s, n, &v))
        *out = KUI_ARGB(v);
    else if (color_token(s, n, &v))
        *out = KUI_TOKEN(v);
    else
        return false;
    return true;
}

/* Space-separated words of `choices` as bits (word i: bit i). */
static bool parse_words(const char *s, const char *choices, int64_t *out)
{
    int64_t bits = 0;
    const char *p = s;
    for (;;) {
        while (*p == ' ')
            p++;
        if (*p == '\0')
            break;
        const char *start = p;
        while (*p != '\0' && *p != ' ')
            p++;
        int32_t i = kui__word_index(choices, start, (size_t)(p - start));
        if (i < 0 || (bits & (1ll << i)))
            return false;
        bits |= 1ll << i;
    }
    *out = bits;
    return true;
}

/* Interns a message name: its index + 1, or 0 after a refusal. */
static uint16_t intern(struct loader *ld, uint32_t name, uint32_t at)
{
    struct kui_layout *l = ld->l;
    for (uint32_t i = 0; i < l->name_count; i++)
        if (strcmp(l->pool + l->names[i], l->pool + name) == 0)
            return (uint16_t)(i + 1);
    if (l->name_count == KUI_LAYOUT_NAMES) {
        refuse(ld, at, -E2BIG, "more than %u message names", KUI_LAYOUT_NAMES);
        return 0;
    }
    l->names[l->name_count++] = name;
    return (uint16_t)l->name_count;
}

/* The value of property `prop` of element e, written `value` (pool). */
/* A literal value s of property `prop` of element e, into n, by the
 * catalogue's rules: true, or false with the reason in why. Text and name
 * values are only checked here; the caller keeps the string. Shared by
 * the files and by kui_element (the bindings), so both take exactly the
 * same values. */
static bool parse_value(struct lnode *n, const struct kui_cat_element *e, uint32_t prop,
                        const char *s, char *why, size_t why_size)
{
    const struct kui_cat_prop *cp = &kui_catalog_props(NULL)[prop];
    size_t len = strlen(s);
    int64_t v;
    switch (cp->type) {
    case KUI_CAT_TEXT:
        return true;
    case KUI_CAT_NAME:
        if (!name_valid(s, len, NAME_BYTES_MAX)) {
            snprintf(why, why_size, "<%s> %s=\"%.40s\": a name is 1-63 letters, digits, - and _",
                     e->name, cp->name, s);
            return false;
        }
        if (prop == KUI__P_KEY && len >= 4 && memcmp(s, "kui-", 4) == 0) {
            snprintf(why, why_size, "<%s> key=\"%.40s\": keys starting kui- are the toolkit's",
                     e->name, s);
            return false;
        }
        if (prop == KUI__P_KEY)
            n->p.key = kui_key(s);
        return true;
    case KUI_CAT_INT:
        if (!read_int(s, len, &v) || v < cp->min || v > cp->max) {
            snprintf(why, why_size, "<%s> %s=\"%.40s\": a whole number from %lld to %lld",
                     e->name, cp->name, s, (long long)cp->min, (long long)cp->max);
            return false;
        }
        num_set(n, prop, v);
        return true;
    case KUI_CAT_BOOL:
        if (strcmp(s, "true") != 0 && strcmp(s, "false") != 0) {
            snprintf(why, why_size, "<%s> %s=\"%.40s\": true or false", e->name, cp->name, s);
            return false;
        }
        num_set(n, prop, s[0] == 't');
        return true;
    case KUI_CAT_LENGTH: {
        struct kui_length *out = prop == KUI__P_WIDTH ? &n->p.width : &n->p.height;
        if (!parse_length(s, out)) {
            snprintf(why, why_size,
                     "<%s> %s=\"%.40s\": auto, *, N*, points (0-65535) or a size token",
                     e->name, cp->name, s);
            return false;
        }
        return true;
    }
    case KUI_CAT_EDGES:
        if (!parse_edges(s, &n->p.pad)) {
            snprintf(why, why_size, "<%s> %s=\"%.40s\": N, X,Y or L,T,R,B points (0-65535)",
                     e->name, cp->name, s);
            return false;
        }
        return true;
    case KUI_CAT_COLOR: {
        struct kui_color *out = prop == KUI__P_BACKGROUND ? &n->p.background
                              : prop == KUI__P_BORDER ? &n->p.border : &n->p.color;
        if (!parse_color(s, out)) {
            snprintf(why, why_size,
                     "<%s> %s=\"%.40s\": a colour token, #RRGGBB, #AARRGGBB or none",
                     e->name, cp->name, s);
            return false;
        }
        return true;
    }
    case KUI_CAT_CHOICE: {
        const char *words = choices_of(e, prop);
        int32_t i = kui__word_index(words, s, len);
        if (i < 0) {
            snprintf(why, why_size, "<%s> %s=\"%.40s\": one of: %.60s", e->name, cp->name, s,
                     words != NULL ? words : "(none)");
            return false;
        }
        num_set(n, prop, i);
        return true;
    }
    case KUI_CAT_SHORTCUT: {
        uint32_t keys;
        if (!kui_shortcut_parse(s, len, &keys)) {
            snprintf(why, why_size, "<%s> %s=\"%.40s\": keys such as Ctrl+S, Ctrl+Shift+Z, F5 "
                     "or Delete", e->name, cp->name, s);
            return false;
        }
        num_set(n, prop, keys);
        return true;
    }
    case KUI_CAT_WORDS:
        if (!parse_words(s, cp->choices, &v)) {
            snprintf(why, why_size, "<%s> %s=\"%.40s\": any of: %.60s", e->name, cp->name, s,
                     cp->choices);
            return false;
        }
        num_set(n, prop, v);
        return true;
    }
    snprintf(why, why_size, "<%s> %s: a property kui can't read", e->name, cp->name);
    return false;
}

static bool take_value(struct loader *ld, struct lnode *n, const struct kui_cat_element *e,
                       uint32_t prop, uint32_t value, uint32_t at)
{
    const struct kui_cat_prop *cp = &kui_catalog_props(NULL)[prop];
    if (kui__props_has(n->given, prop)) {
        refuse(ld, at, -EINVAL, "<%s>: \"%s\" given twice", e->name, cp->name);
        return false;
    }
    kui__props_add(&n->given, prop);
    uint32_t name = UINT32_MAX, literal = value;
    if ((cp->flags & KUI_CAT_BINDABLE) && !binding_of(ld, value, at, &name, &literal))
        return false;
    if (name != UINT32_MAX) {
        kui__props_add(&n->bound, prop);
        n->str[prop] = name + 1;
        ld->l->has_bindings = true;
        return true;
    }
    char why[sizeof ld->err->message];
    if (!parse_value(n, e, prop, xstr(ld, literal), why, sizeof why)) {
        refuse(ld, at, -EINVAL, "%s", why);
        return false;
    }
    if (cp->type == KUI_CAT_TEXT || cp->type == KUI_CAT_NAME)
        n->str[prop] = literal + 1;
    return true;
}

static int32_t prop_by_name(const char *name)
{
    uint32_t count;
    const struct kui_cat_prop *props = kui_catalog_props(&count);
    for (uint32_t i = 0; i < count; i++)
        if (strcmp(props[i].name, name) == 0)
            return (int32_t)i;
    return -1;
}

/* Properties a template's part may have: what describes a look and a
 * place, never what names or sends (those are the control's). */
#define PART_PROPS (~(KUI__BIT(KUI__P_KEY) | KUI__BIT(KUI__P_NAME) | KUI__BIT(KUI__P_MSG) |    \
                      KUI__BIT(KUI__P_TEMPLATE) | KUI__BIT(KUI__P_CLASSES) |                    \
                      KUI__BIT(KUI__P_TITLE) | KUI__BIT(KUI__P_HINT) | KUI__BIT(KUI__P_OPEN) |  \
                      KUI__BIT(KUI__P_STATUS) | KUI__BIT(KUI__P_ANCHOR) |                       \
                      KUI__BIT(KUI__P_VARIANT) | KUI__BIT(KUI__P_TOOLTIP) |                     \
                      KUI__BIT(KUI__P_SHORTCUT) | KUI__BIT(KUI__P_MULTI) |      \
                      KUI__BIT(KUI__P_TRACK) | KUI__BIT(KUI__P_SHARE) |                         \
                      KUI__BIT(KUI__P_PERSON_ONLY) | KUI__BIT(KUI__P_CURSOR)) &                 \
                    KUI__ALL_PROPS)

#define PART_ONLY (KUI__BIT(KUI__P_SOURCE) | KUI__BIT(KUI__P_PART) | KUI__BIT(KUI__P_BIND) |      \
                   KUI__BIT(KUI__P_FILL) | KUI__BIT(KUI__P_SHOW))

/* What a part of element e's kind may have. None of the later properties:
 * content-colors is the control's (high contrast asks the part's owner). */
static struct kui__props part_props(const struct kui_cat_element *e)
{
    return (struct kui__props){ .lo = (e->props & PART_PROPS) | PART_ONLY, .hi = 0 };
}

/* An element (view or part) from XML node xi: its attributes and text. */
static bool take_element(struct loader *ld, uint32_t xi, struct lnode *n, bool part)
{
    struct kui__xml_node *xn = &ld->x->nodes[xi];
    const char *tag = xname(ld, xi);
    const struct kui_cat_element *e = kui_catalog_find(tag);
    if (e == NULL) {
        refuse(ld, xn->at, -EINVAL, "<%.40s>: no such element", tag);
        return false;
    }
    uint32_t count;
    const struct kui_cat_element *all = kui_catalog(&count);
    memset(n, 0, sizeof *n);
    n->elem = (uint16_t)(e - all);
    n->at = xn->at;
    n->p.size = sizeof n->p;
    n->anchor_slot = -1;
    n->own_slot = -1;
    n->template_index = -1;
    struct kui__props allowed;
    if (part) {
        if (!(e->flags & KUI_CAT_IS_PART)) {
            refuse(ld, xn->at, -EINVAL, "<%s> can't be a template's part", e->name);
            return false;
        }
        allowed = part_props(e);
    } else {
        if (!(e->flags & KUI_CAT_IN_FILES)) {
            refuse(ld, xn->at, -EINVAL,
                   "<%s> needs the program's data: put a <slot> where it goes", e->name);
            return false;
        }
        allowed = kui__element_props(e);
        for (uint32_t c = 1; c < C_COUNT; c++)
            if (strcmp(comp_names[c], e->name) == 0)
                n->comp = (uint8_t)c;
    }
    for (uint32_t k = 0; k < xn->attr_count; k++) {
        const struct kui__xml_attr *a = &ld->x->attrs[xn->attr_first + k];
        int32_t prop = prop_by_name(xstr(ld, a->name));
        if (prop < 0 || !kui__props_has(allowed, (uint32_t)prop)) {
            refuse(ld, a->at, -EINVAL, "<%s> has no property \"%.40s\"", e->name,
                   xstr(ld, a->name));
            return false;
        }
        if (!take_value(ld, n, e, (uint32_t)prop, a->value, a->at))
            return false;
    }
    uint32_t text = trimmed_text(ld, xi);
    if (text != UINT32_MAX) {
        if (e->content != KUI_CAT_LABEL) {
            refuse(ld, xn->at, -EINVAL, "<%s> holds no text", e->name);
            return false;
        }
        if (!take_value(ld, n, e, KUI__P_TEXT, text, xn->at))
            return false;
    }
    if (part && kui__props_has(n->bound, KUI__P_TEXT)) {
        refuse(ld, xn->at, -EINVAL, "a template's text can't be bound (source=\"label\" shows "
               "the control's)");
        return false;
    }
    if (part && (n->bound.lo | n->bound.hi) != 0) {
        refuse(ld, xn->at, -EINVAL, "a template's parts take no bindings");
        return false;
    }
    if (part && kui__props_has(n->given, KUI__P_TEXT) && n->source != KUI_SRC_NONE) {
        refuse(ld, xn->at, -EINVAL, "<%s>: text and source given together", e->name);
        return false;
    }
    return true;
}

/* -- setters -- */

static bool add_setter(struct loader *ld, const struct kui_setter *s, uint32_t at)
{
    struct kui_layout *l = ld->l;
    if (l->setter_count == l->setter_capacity) {
        uint32_t want = l->setter_capacity ? l->setter_capacity * 2 : 64;
        struct kui_setter *grown = realloc(l->setters, (size_t)want * sizeof *grown);
        if (grown == NULL) {
            refuse(ld, at, -ENOMEM, "out of memory");
            return false;
        }
        l->setters = grown;
        l->setter_capacity = want;
    }
    l->setters[l->setter_count++] = *s;
    return true;
}

/* A setter's value for kui property `prop` (KUI_PR_...). */
static bool setter_value(const char *s, uint8_t prop, struct kui_setter *out)
{
    size_t n = strlen(s);
    uint32_t t, u;
    int64_t v;
    out->prop = prop;
    switch (prop) {
    case KUI_PR_BACKGROUND:
    case KUI_PR_BORDER:
    case KUI_PR_COLOR:
        if (strcmp(s, "none") == 0) {
            out->kind = KUI_V_ARGB;
            out->value = 0;
        } else if (parse_argb(s, n, &t)) {
            if (t == 0)
                return false;           /* "none" is the one way to clear     */
            out->kind = KUI_V_ARGB;
            out->value = t;
        } else if (color_token(s, n, &t)) {
            out->kind = KUI_V_TOKEN;
            out->value = t;
        } else if (n > 7 && memcmp(s, "alpha(", 6) == 0 && s[n - 1] == ')') {
            /* alpha(token, 0-255) */
            const char *comma = memchr(s, ',', n);
            if (comma == NULL || !color_token(s + 6, (size_t)(comma - s - 6), &t))
                return false;
            const char *num = comma + 1;
            while (*num == ' ')
                num++;
            if (!read_int(num, (size_t)(s + n - 1 - num), &v) || v < 0 || v > 255)
                return false;
            out->kind = KUI_V_TOKEN_ALPHA;
            out->value = t | (uint32_t)v << 16;
        } else if (n > 5 && memcmp(s, "mix(", 4) == 0 && s[n - 1] == ')') {
            /* mix(a, b, 0-255) */
            const char *c1 = memchr(s, ',', n);
            if (c1 == NULL || !color_token(s + 4, (size_t)(c1 - s - 4), &t))
                return false;
            const char *b = c1 + 1;
            while (*b == ' ')
                b++;
            const char *c2 = memchr(b, ',', (size_t)(s + n - b));
            if (c2 == NULL || !color_token(b, (size_t)(c2 - b), &u))
                return false;
            const char *num = c2 + 1;
            while (*num == ' ')
                num++;
            if (!read_int(num, (size_t)(s + n - 1 - num), &v) || v < 0 || v > 255)
                return false;
            out->kind = KUI_V_MIX;
            out->value = t | u << 8 | (uint32_t)v << 16;
        } else {
            return false;
        }
        return true;
    case KUI_PR_RADIUS:
        if (s[0] != '-' && read_int(s, n, &v) && v <= KUI_THEME_SIZE_MAX) {
            out->kind = KUI_V_POINTS;
            out->value = (uint32_t)v;
        } else if (size_token(s, n, &t)) {
            out->kind = KUI_V_SIZE;
            out->value = t;
        } else {
            return false;
        }
        return true;
    case KUI_PR_FONT:
        if (!font_token(s, n, &t))
            return false;
        out->kind = KUI_V_FONT;
        out->value = t;
        return true;
    case KUI_PR_VISIBLE:
        if (strcmp(s, "true") != 0 && strcmp(s, "false") != 0)
            return false;
        out->kind = KUI_V_BOOL;
        out->value = s[0] == 't';
        return true;
    }
    return false;
}

/* A <set> element: its setters appended. */
static bool take_set(struct loader *ld, uint32_t xi)
{
    struct kui__xml_node *xn = &ld->x->nodes[xi];
    if (xn->children > 0 || trimmed_text(ld, xi) != UINT32_MAX) {
        refuse(ld, xn->at, -EINVAL, "<set> holds nothing");
        return false;
    }
    uint16_t when = 0, unless = 0;
    uint32_t props = 0;
    for (uint32_t k = 0; k < xn->attr_count; k++) {
        const struct kui__xml_attr *a = &ld->x->attrs[xn->attr_first + k];
        const char *name = xstr(ld, a->name), *value = xstr(ld, a->value);
        int64_t bits;
        if (strcmp(name, "when") == 0 || strcmp(name, "unless") == 0) {
            if (!parse_words(value, kui_catalog_states(), &bits)) {
                refuse(ld, a->at, -EINVAL, "<set> %s=\"%.40s\": any of: %.80s", name, value,
                       kui_catalog_states());
                return false;
            }
            if (name[0] == 'w')
                when = (uint16_t)bits;
            else
                unless = (uint16_t)bits;
        }
    }
    for (uint32_t k = 0; k < xn->attr_count; k++) {
        const struct kui__xml_attr *a = &ld->x->attrs[xn->attr_first + k];
        const char *name = xstr(ld, a->name), *value = xstr(ld, a->value);
        if (strcmp(name, "when") == 0 || strcmp(name, "unless") == 0)
            continue;
        int32_t prop = kui__word_index(SETTER_PROPS, name, strlen(name));
        if (prop < 0) {
            refuse(ld, a->at, -EINVAL, "<set> has no property \"%.40s\" (it sets: %s)", name,
                   SETTER_PROPS);
            return false;
        }
        struct kui_setter s = { .when = when, .unless = unless };
        if (!setter_value(value, (uint8_t)(prop + 1), &s) || !kui__setter_valid(&s)) {
            refuse(ld, a->at, -EINVAL, "<set> %s=\"%.40s\": not a value it can be", name,
                   value);
            return false;
        }
        if (!add_setter(ld, &s, a->at))
            return false;
        props++;
    }
    if (props == 0) {
        refuse(ld, xn->at, -EINVAL, "<set> sets nothing");
        return false;
    }
    return true;
}

/* -- classes and templates -- */

static bool only_name(struct loader *ld, uint32_t xi, uint32_t *name, size_t max)
{
    struct kui__xml_node *xn = &ld->x->nodes[xi];
    *name = UINT32_MAX;
    for (uint32_t k = 0; k < xn->attr_count; k++) {
        const struct kui__xml_attr *a = &ld->x->attrs[xn->attr_first + k];
        if (strcmp(xstr(ld, a->name), "name") != 0) {
            refuse(ld, a->at, -EINVAL, "<%s> has no property \"%.40s\"", xname(ld, xi),
                   xstr(ld, a->name));
            return false;
        }
        const char *v = xstr(ld, a->value);
        if (!name_valid(v, strlen(v), max)) {
            refuse(ld, a->at, -EINVAL, "<%s> name=\"%.40s\": 1-%u letters, digits, - and _",
                   xname(ld, xi), v, (unsigned)max);
            return false;
        }
        *name = a->value;
    }
    if (*name == UINT32_MAX) {
        refuse(ld, xn->at, -EINVAL, "<%s> needs a name", xname(ld, xi));
        return false;
    }
    if (trimmed_text(ld, xi) != UINT32_MAX) {
        refuse(ld, xn->at, -EINVAL, "<%s> holds no text", xname(ld, xi));
        return false;
    }
    return true;
}

static bool take_class(struct loader *ld, uint32_t xi)
{
    struct kui_layout *l = ld->l;
    uint32_t name;
    if (!only_name(ld, xi, &name, KUI_CLASS_NAME - 1))
        return false;
    for (uint32_t c = 0; c < l->class_count; c++)
        if (strcmp(l->pool + l->classes[c].name, l->pool + name) == 0) {
            refuse(ld, ld->x->nodes[xi].at, -EINVAL, "a second class \"%s\"", l->pool + name);
            return false;
        }
    if (l->class_count == KUI_MAX_CLASSES) {
        refuse(ld, ld->x->nodes[xi].at, -E2BIG, "more than %u classes", KUI_MAX_CLASSES);
        return false;
    }
    struct lclass *c = &l->classes[l->class_count++];
    c->name = name;
    c->first = l->setter_count;
    uint32_t end = subtree_end(ld->x, xi);
    for (uint32_t k = xi + 1; k < end; k++) {
        if (ld->x->nodes[k].depth != ld->x->nodes[xi].depth + 1)
            continue;                   /* refused below, as <set>'s child */
        if (strcmp(xname(ld, k), "set") != 0) {
            refuse(ld, ld->x->nodes[k].at, -EINVAL, "a <class> holds only <set>s");
            return false;
        }
        if (!take_set(ld, k))
            return false;
    }
    c->count = l->setter_count - c->first;
    if (c->count > KUI_CLASS_SETTERS) {
        refuse(ld, ld->x->nodes[xi].at, -E2BIG, "a class with more than %u setters",
               KUI_CLASS_SETTERS);
        return false;
    }
    return true;
}

static bool take_template(struct loader *ld, uint32_t xi)
{
    struct kui_layout *l = ld->l;
    uint32_t name;
    if (!only_name(ld, xi, &name, KUI_CLASS_NAME - 1))
        return false;
    for (uint32_t t = 0; t < l->template_count; t++)
        if (strcmp(l->pool + l->templates[t].name, l->pool + name) == 0) {
            refuse(ld, ld->x->nodes[xi].at, -EINVAL, "a second template \"%s\"", l->pool + name);
            return false;
        }
    if (l->template_count == KUI_MAX_TEMPLATES) {
        refuse(ld, ld->x->nodes[xi].at, -E2BIG, "more than %u templates", KUI_MAX_TEMPLATES);
        return false;
    }
    if (ld->x->nodes[xi].children != 1) {
        refuse(ld, ld->x->nodes[xi].at, -EINVAL, "a <template> holds one part, its root");
        return false;
    }
    struct ltemplate *t = &l->templates[l->template_count++];
    t->name = name;
    t->first = l->pnode_count;
    uint32_t end = subtree_end(ld->x, xi);
    uint32_t base = ld->x->nodes[xi].depth + 1;
    /* parts in order; a <set> belongs to the part it is in */
    for (uint32_t k = xi + 1; k < end; k++) {
        struct kui__xml_node *xn = &ld->x->nodes[k];
        uint32_t depth = xn->depth - base;
        if (strcmp(xname(ld, k), "set") == 0) {
            if (depth == 0) {
                refuse(ld, xn->at, -EINVAL, "a <set> belongs in a part");
                return false;
            }
            continue;                   /* taken with its part, below */
        }
        if (l->pnode_count - t->first == KUI_TEMPLATE_PARTS) {
            refuse(ld, xn->at, -E2BIG, "a template with more than %u parts", KUI_TEMPLATE_PARTS);
            return false;
        }
        if (depth > 8) {
            refuse(ld, xn->at, -EINVAL, "a template deeper than 8");
            return false;
        }
        struct lnode *n = &l->pnodes[l->pnode_count];
        if (!take_element(ld, k, n, true))
            return false;
        n->depth = (uint8_t)depth;
        l->pnode_count++;
        /* its own <set>s: the children of k that are <set> */
        n->set_first = l->setter_count;
        uint32_t kend = subtree_end(ld->x, k);
        for (uint32_t j = k + 1; j < kend; j++)
            if (ld->x->nodes[j].depth == xn->depth + 1 && strcmp(xname(ld, j), "set") == 0 &&
                !take_set(ld, j))
                return false;
        n->set_count = l->setter_count - n->set_first;
        if (n->set_count > KUI_TEMPLATE_SETTERS) {
            refuse(ld, xn->at, -E2BIG, "a part with more than %u setters", KUI_TEMPLATE_SETTERS);
            return false;
        }
    }
    t->count = l->pnode_count - t->first;
    return true;
}

/* -- the view -- */

static bool take_view(struct loader *ld, uint32_t xi)
{
    struct kui_layout *l = ld->l;
    uint32_t end = subtree_end(ld->x, xi);
    uint32_t base = ld->x->nodes[xi].depth;
    uint32_t count;
    const struct kui_cat_element *all = kui_catalog(&count);
    uint32_t parents[VIEW_DEPTH_MAX];   /* the open element at each depth   */
    uint32_t layers = 0;
    for (uint32_t k = xi; k < end; k++) {
        struct kui__xml_node *xn = &ld->x->nodes[k];
        const char *tag = xname(ld, k);
        if (strcmp(tag, "set") == 0 || strcmp(tag, "class") == 0 || strcmp(tag, "template") == 0) {
            refuse(ld, xn->at, -EINVAL, tag[0] == 's'
                       ? "<%s> belongs in a <class> or in a template's part"
                       : "<%s> belongs at the top of the file, in <kui-layout>", tag);
            return false;
        }
        uint32_t depth = xn->depth - base;
        if (depth >= VIEW_DEPTH_MAX) {
            refuse(ld, xn->at, -E2BIG, "elements nested deeper than %u", VIEW_DEPTH_MAX);
            return false;
        }
        struct lnode *n = &l->view[l->view_count];
        if (!take_element(ld, k, n, false))
            return false;
        n->depth = (uint8_t)depth;
        const struct kui_cat_element *e = &all[n->elem];
        if (xn->children > 0 && e->content != KUI_CAT_CHILDREN) {
            refuse(ld, xn->at, -EINVAL, "<%s> can't hold elements", e->name);
            return false;
        }
        /* kui's levels: the file must describe within kui's limits, so a
         * loaded layout can't make kui_end fail */
        uint32_t levels = depth > 0 ? l->view[parents[depth - 1]].levels : 0;
        if (e->content == KUI_CAT_CHILDREN)
            levels += n->comp == C_GROUP || n->comp == C_EXPANDER ? 2 : 1;
        if (levels > VIEW_LEVELS_MAX) {
            refuse(ld, xn->at, -E2BIG, "nested deeper than the toolkit's %u levels "
                   "(a group or an expander is two)", VIEW_LEVELS_MAX);
            return false;
        }
        n->levels = (uint8_t)levels;
        parents[depth] = l->view_count;
        n->layer = e->kind == KUI_LAYER || n->comp == C_MENU || n->comp == C_DIALOG;
        if (n->layer && ++layers > KUI_MAX_LAYERS) {
            refuse(ld, xn->at, -E2BIG, "more than %u pop-ups", KUI_MAX_LAYERS);
            return false;
        }
        if (n->comp == C_SLOT) {
            if (n->str[KUI__P_KEY] == 0) {
                refuse(ld, xn->at, -EINVAL, "a <slot> needs a key (the program fills it by it)");
                return false;
            }
            l->has_slots = true;
        }
        if (n->str[KUI__P_MSG] != 0) {
            n->msg_name = intern(ld, n->str[KUI__P_MSG] - 1, xn->at);
            if (n->msg_name == 0)
                return false;
        }
        /* a key is unique among siblings (kui_end's -EEXIST, found here).
         * A pop-up's siblings are the window's children: the view's root
         * and the other pop-ups, wherever they are written. */
        if (n->str[KUI__P_KEY] != 0) {
            for (uint32_t j = l->view_count; j-- > 0;) {
                const struct lnode *o = &l->view[j];
                bool sibling;
                if (n->layer) {
                    sibling = o->layer || o->depth == 0;
                } else {
                    if (o->depth < n->depth)
                        break;          /* the parent: no more siblings */
                    sibling = o->depth == n->depth && !o->layer;
                }
                if (sibling && o->str[KUI__P_KEY] != 0 && o->p.key == n->p.key &&
                    strcmp(l->pool + o->str[KUI__P_KEY] - 1,
                           l->pool + n->str[KUI__P_KEY] - 1) == 0) {
                    refuse(ld, xn->at, -EINVAL, "two siblings with the key \"%s\"",
                           l->pool + n->str[KUI__P_KEY] - 1);
                    return false;
                }
            }
        }
        /* an anchor names an element before it */
        if (n->str[KUI__P_ANCHOR] != 0) {
            const char *want = l->pool + n->str[KUI__P_ANCHOR] - 1;
            int32_t found = -1;
            for (uint32_t j = l->view_count; j-- > 0;)
                if (l->view[j].str[KUI__P_KEY] != 0 &&
                    strcmp(l->pool + l->view[j].str[KUI__P_KEY] - 1, want) == 0) {
                    found = (int32_t)j;
                    break;
                }
            if (found < 0) {
                refuse(ld, xn->at, -EINVAL, "anchor \"%s\": no element before it has that key",
                       want);
                return false;
            }
            struct lnode *target = &l->view[found];
            if (target->own_slot < 0) {
                if (l->anchor_count == ANCHORS_MAX) {
                    refuse(ld, xn->at, -E2BIG, "more than %u anchors", ANCHORS_MAX);
                    return false;
                }
                target->own_slot = (int16_t)l->anchor_count++;
            }
            n->anchor_slot = target->own_slot;
        }
        l->view_count++;
    }
    /* each element's subtree's end (an expander skips its own when shut) */
    for (uint32_t i = 0; i < l->view_count; i++) {
        uint32_t j = i + 1;
        while (j < l->view_count && l->view[j].depth > l->view[i].depth)
            j++;
        l->view[i].end = j;
    }
    return true;
}

/* Templates the view names, and kui's form of each template. */
static bool finish(struct loader *ld)
{
    struct kui_layout *l = ld->l;
    for (uint32_t i = 0; i < l->view_count; i++) {
        struct lnode *n = &l->view[i];
        if (n->str[KUI__P_TEMPLATE] == 0)
            continue;
        const char *want = l->pool + n->str[KUI__P_TEMPLATE] - 1;
        for (uint32_t t = 0; t < l->template_count; t++)
            if (strcmp(l->pool + l->templates[t].name, want) == 0)
                n->template_index = (int16_t)t;
        if (n->template_index < 0) {
            refuse(ld, n->at, -EINVAL, "template \"%s\": the file defines none of that name",
                   want);
            return false;
        }
    }
    uint32_t count;
    const struct kui_cat_element *all = kui_catalog(&count);
    for (uint32_t i = 0; i < l->pnode_count; i++) {
        const struct lnode *n = &l->pnodes[i];
        struct kui_part *part = &l->parts[i];
        memset(part, 0, sizeof *part);
        part->kind = all[n->elem].kind;
        part->depth = n->depth;
        part->props = n->p;
        part->props.size = sizeof part->props;
        part->flags = n->part;
        part->bind = n->bind;
        part->fill = n->fill;
        part->show = n->show;
        part->source = n->source;
        if (n->str[KUI__P_TEXT] != 0) {
            part->source = KUI_SRC_TEXT;
            part->text = l->pool + n->str[KUI__P_TEXT] - 1;
        }
        part->setters = n->set_count > 0 ? &l->setters[n->set_first] : NULL;
        part->setter_count = n->set_count;
    }
    for (uint32_t t = 0; t < l->template_count; t++) {
        struct ltemplate *lt = &l->templates[t];
        lt->t.size = sizeof lt->t;
        lt->t.name = l->pool + lt->name;
        lt->t.parts = &l->parts[lt->first];
        lt->t.part_count = lt->count;
        const char *problem = kui__template_check(&lt->t);
        if (problem != NULL) {
            refuse(ld, l->pnodes[lt->first].at, -EINVAL, "template \"%s\": %s", lt->t.name,
                   problem);
            return false;
        }
    }
    return true;
}

void kui_layout_free(kui_layout *l)
{
    if (l == NULL)
        return;
    free(l->pool);
    free(l->view);
    free(l->pnodes);
    free(l->parts);
    free(l->setters);
    free(l->templates);
    free(l->classes);
    free(l);
}

int kui_layout_load(const char *text, size_t length, kui_layout **out,
                    struct kui_layout_error *err)
{
    if (out == NULL)
        return -EINVAL;
    *out = NULL;
    struct kui__xml x;
    int r = kui__xml_parse(text, length, &x, err);
    if (r < 0) {
        kui__xml_free(&x);
        return r;
    }
    struct loader ld = { .x = &x, .err = err };
    struct kui_layout *l = calloc(1, sizeof *l);
    static uint64_t serials;
    if (l != NULL)
        l->serial = __atomic_add_fetch(&serials, 1, __ATOMIC_RELAXED);
    if (l == NULL) {
        kui__xml_free(&x);
        return -ENOMEM;
    }
    ld.l = l;
    l->pool = x.pool;                   /* the layout keeps the strings (the
                                           loader reads them through x until
                                           the end, when x lets go of them) */
    l->view = calloc(x.node_count, sizeof *l->view);
    l->pnodes = calloc(x.node_count, sizeof *l->pnodes);
    l->parts = calloc(x.node_count, sizeof *l->parts);
    l->templates = calloc(KUI_MAX_TEMPLATES, sizeof *l->templates);
    l->classes = calloc(KUI_MAX_CLASSES, sizeof *l->classes);
    if (l->view == NULL || l->pnodes == NULL || l->parts == NULL || l->templates == NULL ||
        l->classes == NULL) {
        refuse(&ld, 0, -ENOMEM, "out of memory");
        goto out;
    }
    /* the root: <kui-layout version="1"> */
    struct kui__xml_node *root = &x.nodes[0];
    if (strcmp(xname(&ld, 0), "kui-layout") != 0) {
        refuse(&ld, root->at, -EINVAL, "the root element must be <kui-layout>");
        goto out;
    }
    bool versioned = false;
    for (uint32_t k = 0; k < root->attr_count; k++) {
        const struct kui__xml_attr *a = &x.attrs[root->attr_first + k];
        if (strcmp(xstr(&ld, a->name), "version") != 0) {
            refuse(&ld, a->at, -EINVAL, "<kui-layout> has no property \"%.40s\"",
                   xstr(&ld, a->name));
            goto out;
        }
        if (strcmp(xstr(&ld, a->value), "1") != 0) {
            refuse(&ld, a->at, -EINVAL, "version \"%.20s\": this toolkit reads version 1",
                   xstr(&ld, a->value));
            goto out;
        }
        versioned = true;
    }
    if (!versioned) {
        refuse(&ld, root->at, -EINVAL, "<kui-layout> needs version=\"1\"");
        goto out;
    }
    if (trimmed_text(&ld, 0) != UINT32_MAX) {
        refuse(&ld, root->at, -EINVAL, "<kui-layout> holds no text");
        goto out;
    }
    bool view = false;
    for (uint32_t i = 1; i < x.node_count; i = subtree_end(&x, i)) {
        const char *tag = xname(&ld, i);
        bool ok;
        if (strcmp(tag, "class") == 0) {
            ok = take_class(&ld, i);
        } else if (strcmp(tag, "template") == 0) {
            ok = take_template(&ld, i);
        } else if (view) {
            refuse(&ld, x.nodes[i].at, -EINVAL,
                   "a second view: a layout has one, besides its classes and templates");
            ok = false;
        } else {
            view = true;
            ok = take_view(&ld, i);
        }
        if (!ok)
            goto out;
    }
    finish(&ld);
out:
    x.pool = NULL;                      /* the layout's, freed with it */
    kui__xml_free(&x);
    if (ld.error != 0) {
        kui_layout_free(l);
        return ld.error;
    }
    *out = l;
    return 0;
}

const struct kui_template *kui_layout_template(const kui_layout *l, const char *name)
{
    if (l == NULL || name == NULL)
        return NULL;
    for (uint32_t t = 0; t < l->template_count; t++)
        if (strcmp(l->pool + l->templates[t].name, name) == 0)
            return &l->templates[t].t;
    return NULL;
}

/* ------------------------------------------------------------- saving -- */

struct out {
    char  *buf;
    size_t length, capacity;
    bool   failed;
};

static void put(struct out *o, const char *s, size_t n)
{
    if (o->failed)
        return;
    if (o->length + n + 1 > o->capacity) {
        size_t want = o->capacity ? o->capacity : 4096;
        while (want < o->length + n + 1)
            want *= 2;
        char *grown = realloc(o->buf, want);
        if (grown == NULL) {
            o->failed = true;
            return;
        }
        o->buf = grown;
        o->capacity = want;
    }
    memcpy(o->buf + o->length, s, n);
    o->length += n;
    o->buf[o->length] = '\0';
}

static void puts_(struct out *o, const char *s)
{
    put(o, s, strlen(s));
}

static void putf(struct out *o, const char *format, ...) __attribute__((format(printf, 2, 3)));
static void putf(struct out *o, const char *format, ...)
{
    char line[160];
    va_list args;
    va_start(args, format);
    int n = vsnprintf(line, sizeof line, format, args);
    va_end(args);
    if (n < 0 || (size_t)n >= sizeof line)
        o->failed = true;               /* never: every use is short */
    else
        put(o, line, (size_t)n);
}

static void indent(struct out *o, uint32_t depth)
{
    for (uint32_t i = 0; i < depth; i++)
        put(o, "  ", 2);
}

/* Text with the characters XML gives meaning escaped; in an attribute,
 * also the quote and the white space that would be normalized away. */
static void escaped(struct out *o, const char *s, bool attribute)
{
    size_t start = 0, i = 0;
    for (; s[i] != '\0'; i++) {
        const char *with = NULL;
        switch (s[i]) {
        case '&': with = "&amp;"; break;
        case '<': with = "&lt;"; break;
        case '>': with = "&gt;"; break;
        case '"': with = attribute ? "&quot;" : NULL; break;
        case '\n': with = attribute ? "&#10;" : NULL; break;
        case '\t': with = attribute ? "&#9;" : NULL; break;
        case '\r': with = "&#13;"; break;
        }
        if (with != NULL) {
            put(o, s + start, i - start);
            puts_(o, with);
            start = i + 1;
        }
    }
    put(o, s + start, i - start);
}

static void put_word(struct out *o, const char *words, uint32_t index)
{
    size_t n;
    const char *w = kui__word(words, index, &n);
    if (w == NULL)
        o->failed = true;               /* a value the file can't say */
    else
        put(o, w, n);
}

static void put_words(struct out *o, const char *words, int64_t bits)
{
    bool first = true;
    for (uint32_t i = 0; i < 63 && bits != 0; i++) {
        if (!(bits & (1ll << i)))
            continue;
        bits &= ~(1ll << i);
        if (!first)
            put(o, " ", 1);
        put_word(o, words, i);
        first = false;
    }
}

static void put_color(struct out *o, struct kui_color c)
{
    if (c.kind == 0 && c.value == 0)
        puts_(o, "none");
    else if (c.kind == 1 && c.value < KUI_COLOR_COUNT)
        puts_(o, kui_color_name((enum kui_color_token)c.value));
    else if (c.kind == 2)
        putf(o, "#%08X", (unsigned)c.value);
    else
        o->failed = true;
}

static void put_length(struct out *o, struct kui_length l)
{
    if (l.mode == KUI_SIZE_FIT && l.value == 0)
        puts_(o, "auto");
    else if (l.mode == KUI_SIZE_GROW)
        l.value == 1 ? puts_(o, "*") : putf(o, "%u*", (unsigned)l.value);
    else if (l.mode == KUI_SIZE_FIXED)
        putf(o, "%u", (unsigned)l.value);
    else if (l.mode == KUI_SIZE_TOKEN && l.value < KUI_SIZE_COUNT)
        puts_(o, kui_size_name((enum kui_size_token)l.value));
    else
        o->failed = true;
}

static void put_edges(struct out *o, struct kui_edges e)
{
    if (e.left == e.top && e.top == e.right && e.right == e.bottom)
        putf(o, "%u", (unsigned)e.left);
    else if (e.left == e.right && e.top == e.bottom)
        putf(o, "%u,%u", (unsigned)e.left, (unsigned)e.top);
    else
        putf(o, "%u,%u,%u,%u", (unsigned)e.left, (unsigned)e.top, (unsigned)e.right,
             (unsigned)e.bottom);
}

/* Property `prop` of n, as a file writes it (strs: its string values). */
static void put_value(struct out *o, const struct lnode *n, const struct kui_cat_element *e,
                      uint32_t prop, const char *const *strs)
{
    const struct kui_cat_prop *cp = &kui_catalog_props(NULL)[prop];
    if (kui__props_has(n->bound, prop)) {
        put(o, "{", 1);
        puts_(o, strs[prop]);
        put(o, "}", 1);
        return;
    }
    int64_t v;
    switch (cp->type) {
    case KUI_CAT_TEXT:
        if ((cp->flags & KUI_CAT_BINDABLE) && strs[prop][0] == '{')
            put(o, "{", 1);             /* a literal "{": written "{{" */
        escaped(o, strs[prop], true);
        return;
    case KUI_CAT_NAME:
        puts_(o, strs[prop]);
        return;
    case KUI_CAT_INT:
        putf(o, "%lld", (long long)num_get(n, prop));
        return;
    case KUI_CAT_BOOL:
        puts_(o, num_get(n, prop) ? "true" : "false");
        return;
    case KUI_CAT_LENGTH:
        put_length(o, prop == KUI__P_WIDTH ? n->p.width : n->p.height);
        return;
    case KUI_CAT_EDGES:
        put_edges(o, n->p.pad);
        return;
    case KUI_CAT_COLOR:
        put_color(o, prop == KUI__P_BACKGROUND ? n->p.background
                   : prop == KUI__P_BORDER ? n->p.border : n->p.color);
        return;
    case KUI_CAT_CHOICE:
        v = num_get(n, prop);
        if (v < 0)
            v = 0;
        put_word(o, choices_of(e, prop), (uint32_t)v);
        return;
    case KUI_CAT_WORDS:
        put_words(o, cp->choices, num_get(n, prop));
        return;
    case KUI_CAT_SHORTCUT: {
        char keys[32];
        if (kui_shortcut_name(n->p.shortcut, keys, sizeof keys) == 0)
            o->failed = true;
        else
            puts_(o, keys);
        return;
    }
    }
}

static void put_setter(struct out *o, const struct kui_setter *s, uint32_t depth)
{
    indent(o, depth);
    puts_(o, "<set");
    if (s->when) {
        puts_(o, " when=\"");
        put_words(o, kui_catalog_states(), s->when);
        put(o, "\"", 1);
    }
    if (s->unless) {
        puts_(o, " unless=\"");
        put_words(o, kui_catalog_states(), s->unless);
        put(o, "\"", 1);
    }
    put(o, " ", 1);
    put_word(o, SETTER_PROPS, (uint32_t)s->prop - 1);
    puts_(o, "=\"");
    uint32_t v = s->value;
    switch (s->kind) {
    case KUI_V_TOKEN:
        puts_(o, kui_color_name((enum kui_color_token)v));
        break;
    case KUI_V_TOKEN_ALPHA:
        putf(o, "alpha(%s, %u)", kui_color_name((enum kui_color_token)(v & 0xFFFF)),
             (unsigned)(v >> 16));
        break;
    case KUI_V_ARGB:
        v == 0 ? puts_(o, "none") : putf(o, "#%08X", (unsigned)v);
        break;
    case KUI_V_POINTS:
        putf(o, "%u", (unsigned)v);
        break;
    case KUI_V_SIZE:
        puts_(o, kui_size_name((enum kui_size_token)v));
        break;
    case KUI_V_FONT:
        put_word(o, FONT_WORDS, v);
        break;
    case KUI_V_BOOL:
        puts_(o, v ? "true" : "false");
        break;
    case KUI_V_MIX:
        putf(o, "mix(%s, %s, %u)", kui_color_name((enum kui_color_token)(v & 0xFF)),
             kui_color_name((enum kui_color_token)((v >> 8) & 0xFF)), (unsigned)(v >> 16));
        break;
    default:
        o->failed = true;
    }
    puts_(o, "\"/>\n");
}

static bool content_form(const char *s)
{
    size_t n = strlen(s);
    if (n == 0)
        return false;
    char a = s[0], b = s[n - 1];
    return !(a == ' ' || a == '\t' || a == '\n' || a == '\r' || b == ' ' || b == '\t' ||
             b == '\n' || b == '\r');
}

/* An element's start tag and attributes, then either its text and end tag,
 * or (when it holds setters or elements) ">\n": the caller ends it. */
static bool put_open(struct out *o, const struct lnode *n, const char *const *strs, bool part,
                     const struct kui_setter *setters, uint32_t setter_count, bool children,
                     uint32_t depth)
{
    const struct kui_cat_element *e = &kui_catalog(NULL)[n->elem];
    struct kui__props mask = part ? part_props(e) : kui__element_props(e);
    indent(o, depth);
    put(o, "<", 1);
    puts_(o, e->name);
    bool text_as_content = setter_count == 0 && !children && e->content == KUI_CAT_LABEL &&
                           (kui__props_has(n->bound, KUI__P_TEXT) ||
                            (strs[KUI__P_TEXT] != NULL && content_form(strs[KUI__P_TEXT])));
    for (uint32_t prop = 0; prop < KUI__P_TOTAL; prop++) {
        if (!kui__props_has(mask, prop) || (prop == KUI__P_TEXT && text_as_content))
            continue;
        if (!kui__props_has(n->given, prop) && !kui__props_has(n->bound, prop) &&
            !has_value(n, prop))
            continue;
        put(o, " ", 1);
        puts_(o, kui_catalog_props(NULL)[prop].name);
        puts_(o, "=\"");
        put_value(o, n, e, prop, strs);
        put(o, "\"", 1);
    }
    if (text_as_content) {
        put(o, ">", 1);
        if (kui__props_has(n->bound, KUI__P_TEXT)) {   /* {name} as the content */
            put(o, "{", 1);
            puts_(o, strs[KUI__P_TEXT]);
            put(o, "}", 1);
        } else {
            if (strs[KUI__P_TEXT][0] == '{')
                put(o, "{", 1);
            escaped(o, strs[KUI__P_TEXT], false);
        }
        puts_(o, "</");
        puts_(o, e->name);
        puts_(o, ">\n");
        return false;
    }
    if (setter_count == 0 && !children) {
        puts_(o, "/>\n");
        return false;
    }
    puts_(o, ">\n");
    for (uint32_t k = 0; k < setter_count; k++)
        put_setter(o, &setters[k], depth + 1);
    return true;
}

static void put_close(struct out *o, const struct lnode *n, uint32_t depth)
{
    indent(o, depth);
    puts_(o, "</");
    puts_(o, kui_catalog(NULL)[n->elem].name);
    puts_(o, ">\n");
}

static void strs_of(const struct kui_layout *l, const struct lnode *n, const char **strs)
{
    for (uint32_t p = 0; p < KUI__P_TOTAL; p++)
        strs[p] = n->str[p] != 0 ? l->pool + n->str[p] - 1 : NULL;
}

/* A run of nodes (a view, or a template's parts) with their depths. */
static void put_tree(struct out *o, const struct kui_layout *l, const struct lnode *nodes,
                     uint32_t count, bool part, const struct kui_setter *setters,
                     const char *const *const *strs_given, uint32_t base)
{
    uint32_t stack[VIEW_DEPTH_MAX + 1];
    uint32_t sp = 0;
    for (uint32_t i = 0; i < count; i++) {
        const struct lnode *n = &nodes[i];
        while (sp > 0 && nodes[stack[sp - 1]].depth >= n->depth) {
            sp--;
            put_close(o, &nodes[stack[sp]], base + nodes[stack[sp]].depth);
        }
        bool children = i + 1 < count && nodes[i + 1].depth > n->depth;
        const char *strs[KUI__P_TOTAL];
        if (strs_given != NULL)
            memcpy(strs, strs_given[i], sizeof strs);
        else
            strs_of(l, n, strs);
        const struct kui_setter *own = setters != NULL ? setters + n->set_first : NULL;
        if (put_open(o, n, strs, part, own, n->set_count, children, base + n->depth))
            stack[sp++] = i;
    }
    while (sp > 0) {
        sp--;
        put_close(o, &nodes[stack[sp]], base + nodes[stack[sp]].depth);
    }
}

static const char header[] = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                             "<kui-layout version=\"1\">\n";

static int finish_out(struct out *o, char **out, size_t *length)
{
    puts_(o, "</kui-layout>\n");
    if (o->failed) {
        free(o->buf);
        return o->buf == NULL || o->capacity == 0 ? -ENOMEM : -EINVAL;
    }
    *out = o->buf;
    if (length != NULL)
        *length = o->length;
    return 0;
}

int kui_layout_save(const kui_layout *l, char **out, size_t *length)
{
    if (l == NULL || out == NULL)
        return -EINVAL;
    *out = NULL;
    struct out o = { 0 };
    puts_(&o, header);
    for (uint32_t c = 0; c < l->class_count; c++) {
        const struct lclass *lc = &l->classes[c];
        puts_(&o, "  <class name=\"");
        puts_(&o, l->pool + lc->name);
        puts_(&o, lc->count > 0 ? "\">\n" : "\"/>\n");
        for (uint32_t k = 0; k < lc->count; k++)
            put_setter(&o, &l->setters[lc->first + k], 2);
        if (lc->count > 0)
            puts_(&o, "  </class>\n");
    }
    for (uint32_t t = 0; t < l->template_count; t++) {
        const struct ltemplate *lt = &l->templates[t];
        puts_(&o, "  <template name=\"");
        puts_(&o, l->pool + lt->name);
        puts_(&o, "\">\n");
        put_tree(&o, l, &l->pnodes[lt->first], lt->count, true, l->setters, NULL, 2);
        puts_(&o, "  </template>\n");
    }
    put_tree(&o, l, l->view, l->view_count, false, NULL, NULL, 1);
    return finish_out(&o, out, length);
}

int kui_template_save(const struct kui_template *t, char **out, size_t *length)
{
    if (t == NULL || out == NULL || kui__template_check(t) != NULL)
        return -EINVAL;
    *out = NULL;
    uint32_t count;
    const struct kui_cat_element *all = kui_catalog(&count);
    struct lnode *nodes = calloc(t->part_count, sizeof *nodes);
    const char *(*strs)[KUI__P_TOTAL] = calloc(t->part_count, sizeof *strs);
    const char **rows[KUI_TEMPLATE_PARTS];
    struct kui_setter *setters = NULL;
    uint32_t setter_total = 0;
    for (uint32_t i = 0; i < t->part_count; i++)
        setter_total += t->parts[i].setter_count;
    if (setter_total > 0)
        setters = malloc(setter_total * sizeof *setters);
    if (nodes == NULL || strs == NULL || (setter_total > 0 && setters == NULL)) {
        free(nodes);
        free(strs);
        free(setters);
        return -ENOMEM;
    }
    int r = 0;
    uint32_t next = 0;
    for (uint32_t i = 0; i < t->part_count && r == 0; i++) {
        const struct kui_part *part = &t->parts[i];
        struct lnode *n = &nodes[i];
        n->elem = UINT16_MAX;
        for (uint32_t e = 0; e < count; e++)
            if (all[e].kind == part->kind && (all[e].flags & KUI_CAT_IS_PART))
                n->elem = (uint16_t)e;
        if (n->elem == UINT16_MAX) {
            r = -EINVAL;
            break;
        }
        n->depth = part->depth;
        n->p = part->props;
        n->source = part->source == KUI_SRC_TEXT ? KUI_SRC_NONE : part->source;
        n->part = part->flags;
        n->bind = part->bind;
        n->fill = part->fill;
        n->show = part->show;
        if (part->source == KUI_SRC_TEXT) {
            strs[i][KUI__P_TEXT] = part->text;
            n->str[KUI__P_TEXT] = 1;    /* "has a value" (has_value reads it) */
        }
        /* what a part can't say in a file is left out, as kui_template_add
         * leaves it out too */
        n->p.key = 0;
        n->p.msg = 0;
        n->p.template_id = 0;
        n->set_first = next;
        n->set_count = part->setter_count;
        if (part->setter_count > 0)
            memcpy(setters + next, part->setters, part->setter_count * sizeof *setters);
        next += part->setter_count;
        rows[i] = strs[i];
    }
    if (r == 0) {
        struct out o = { 0 };
        puts_(&o, header);
        puts_(&o, "  <template name=\"");
        size_t length_ = 0;
        while (t->name != NULL && t->name[length_] != '\0' && length_ < KUI_CLASS_NAME - 1)
            length_++;
        if (length_ == 0 || !name_valid(t->name, length_, KUI_CLASS_NAME - 1))
            puts_(&o, "unnamed");
        else
            put(&o, t->name, length_);
        puts_(&o, "\">\n");
        put_tree(&o, NULL, nodes, t->part_count, true, setters,
                 (const char *const *const *)rows, 2);
        puts_(&o, "  </template>\n");
        r = finish_out(&o, out, length);
    }
    free(nodes);
    free(strs);
    free(setters);
    return r;
}

/* ---------------------------------------------- installing, describing -- */

/* Where this file's templates start in ui, or 0 if it isn't installed. */
static uint32_t installed_at(const kui_ui *ui, const kui_layout *l)
{
    for (uint32_t i = 0; i < ui->layout_count; i++)
        if (ui->layouts[i].serial == l->serial)
            return ui->layouts[i].first_template;
    return 0;
}

int kui_layout_install(kui_ui *ui, kui_layout *l)
{
    if (ui == NULL || l == NULL)
        return -EINVAL;
    for (uint32_t i = 0; i < ui->layout_count; i++)
        if (ui->layouts[i].serial == l->serial)
            return -EEXIST;
    /* All or nothing (K523): the room is checked first, then everything is
     * added; if anything is refused on the way (a name taken, memory),
     * what this call added is given up again and the ui is as it was. */
    if (ui->layout_count == KUI_MAX_LAYOUTS ||
        l->class_count > KUI_MAX_CLASSES - ui->class_count ||
        l->template_count > KUI_MAX_TEMPLATES - ui->template_count)
        return -E2BIG;
    uint32_t classes = ui->class_count, templates = ui->template_count;
    int r = 0;
    for (uint32_t c = 0; c < l->class_count && r == 0; c++) {
        const struct lclass *lc = &l->classes[c];
        r = kui_class_add(ui, l->pool + lc->name, &l->setters[lc->first], lc->count);
    }
    for (uint32_t t = 0; t < l->template_count && r == 0; t++) {
        uint32_t id;
        r = kui_template_add(ui, &l->templates[t].t, &id);
        if (r == 0 && id != templates + 1 + t)
            r = -EIO;                   /* ids not one after the other: never */
    }
    if (r < 0) {
        kui__style_truncate(ui, classes, templates);
        return r;
    }
    /* ids are 1-based: the first is templates + 1 (0 marks "not here") */
    ui->layouts[ui->layout_count].serial = l->serial;
    ui->layouts[ui->layout_count].first_template = templates + 1;
    ui->layout_count++;
    return 0;
}

enum close_kind { CLOSE_NONE, CLOSE_KUI, CLOSE_GROUP, CLOSE_EXPANDER };

struct viewer {
    kui_ui *ui;
    const kui_layout *l;
    const struct kui_layout_binding *b;
    uint32_t msgs[KUI_LAYOUT_NAMES];
    kui_id anchors[ANCHORS_MAX];
    int result;
};

static void note(struct viewer *v, int error)
{
    if (v->result == 0 || (v->result == -ENOENT && error == -EINVAL))
        v->result = error;
}

/* A bound value from the program. */
static const char *bound_text(struct viewer *v, const struct lnode *n, uint32_t prop)
{
    const char *name = v->l->pool + n->str[prop] - 1;
    const char *s = v->b != NULL && v->b->text != NULL ? v->b->text(v->b->user, name) : NULL;
    if (s == NULL) {
        note(v, v->b == NULL || v->b->text == NULL ? -EINVAL : -ENOENT);
        return "";
    }
    return s;
}

static void bound_number(struct viewer *v, struct lnode *n, uint32_t prop)
{
    const struct kui_cat_prop *cp = &kui_catalog_props(NULL)[prop];
    const char *name = v->l->pool + n->str[prop] - 1;
    int64_t value;
    if (v->b == NULL || v->b->number == NULL || !v->b->number(v->b->user, name, &value)) {
        note(v, v->b == NULL || v->b->number == NULL ? -EINVAL : -ENOENT);
        return;
    }
    if (cp->type == KUI_CAT_BOOL)
        value = value != 0;
    else if (value < cp->min)           /* the program's value, kept in range */
        value = cp->min;
    else if (value > cp->max)
        value = cp->max;
    num_set(n, prop, value);
}

/* Node n's props and texts for this frame. */
static void props_for(struct viewer *v, const struct lnode *given, struct lnode *n,
                      const char **text, const char **title, const char **hint)
{
    const kui_layout *l = v->l;
    *n = *given;
    struct kui_props *p = &n->p;
    p->size = sizeof *p;
    const char *strs[KUI__P_TOTAL];
    strs_of(l, n, strs);
    *text = strs[KUI__P_TEXT];
    *title = strs[KUI__P_TITLE];
    *hint = strs[KUI__P_HINT];
    p->name = strs[KUI__P_NAME];
    p->classes = strs[KUI__P_CLASSES];
    p->placeholder = strs[KUI__P_PLACEHOLDER];
    p->detail = strs[KUI__P_DETAIL];
    p->tooltip = strs[KUI__P_TOOLTIP];
    for (uint32_t prop = 0; prop < KUI__P_TOTAL; prop++) {
        if (!kui__props_has(n->bound, prop))
            continue;
        const struct kui_cat_prop *cp = &kui_catalog_props(NULL)[prop];
        if (cp->type != KUI_CAT_TEXT) {
            bound_number(v, n, prop);
            continue;
        }
        const char *s = bound_text(v, n, prop);
        switch (prop) {
        case KUI__P_TEXT:        *text = s; break;
        case KUI__P_TITLE:       *title = s; break;
        case KUI__P_HINT:        *hint = s; break;
        case KUI__P_NAME:        p->name = s; break;
        case KUI__P_CLASSES:     p->classes = s; break;
        case KUI__P_PLACEHOLDER: p->placeholder = s; break;
        case KUI__P_DETAIL:      p->detail = s; break;
        case KUI__P_TOOLTIP:     p->tooltip = s; break;
        }
    }
    if (n->msg_name != 0)
        p->msg = v->msgs[n->msg_name - 1];
    if (n->template_index >= 0) {
        uint32_t first = installed_at(v->ui, l);
        if (first != 0)
            p->template_id = first + (uint32_t)n->template_index;
        else
            note(v, -ENOENT);           /* kui_layout_install wasn't called */
    }
    if (n->anchor_slot >= 0)
        p->anchor = v->anchors[n->anchor_slot];
}

/* Put element e (n holds its values for this frame) into the frame being
 * built; returns how it is to be closed after its children (CLOSE_NONE
 * and *skip_children for a shut expander). Shared by the files' view and
 * by kui_element. Not for a slot: the caller fills it. */
static enum close_kind place(kui_ui *ui, const struct kui_cat_element *e, struct lnode *n,
                             const char *text, const char *title, const char *hint,
                             bool *skip_children)
{
    struct kui_props *p = &n->p;
    size_t tl = text != NULL ? strlen(text) : 0;
    *skip_children = false;
    switch (n->comp) {
    case C_CARD:
        p->background = KUI_TOKEN(KUI_C_CARD);
        p->border = KUI_TOKEN(KUI_C_CARD_BORDER);
        p->radius = 8;
        p->pad = KUI_EDGES(12);
        kui_open(ui, KUI_COLUMN, p);
        return CLOSE_KUI;
    case C_GROUP:
        kui_group_open(ui, p, title != NULL ? title : "");
        return CLOSE_GROUP;
    case C_EXPANDER:
        if (!kui_expander_open(ui, p, text != NULL ? text : "", n->open)) {
            kui_expander_close(ui, false);
            *skip_children = true;
            return CLOSE_NONE;
        }
        return CLOSE_EXPANDER;
    case C_DIALOG:
        kui_dialog_open(ui, p, title != NULL ? title : "");
        return CLOSE_KUI;
    case C_MENU:
        p->variant = KUI_LAYER_MENU;
        kui_layer_open(ui, p);
        return CLOSE_KUI;
    case C_MENU_SEP:
        kui_open(ui, KUI_COLUMN, KUI_P(.key = p->key, .width = KUI_GROW,
                                       .pad = { .left = 10, .top = 4, .right = 10, .bottom = 4 }));
        kui_separator(ui);
        kui_close(ui);
        return CLOSE_NONE;
    case C_SEP:
        kui_box(ui, .key = p->key, .width = KUI_GROW, .height = KUI_FIXED(1),
                .background = KUI_TOKEN(KUI_C_SEPARATOR));
        return CLOSE_NONE;
    case C_SEP_V:
        kui_box(ui, .key = p->key, .width = KUI_FIXED(1), .height = KUI_GROW,
                .background = KUI_TOKEN(KUI_C_SEPARATOR));
        return CLOSE_NONE;
    case C_TOOLBAR_LINE:
        kui_toolbar_line(ui);
        return CLOSE_NONE;
    case C_MENUBAR:
    case C_TOOLBAR:
    case C_STATUSBAR: {
        bool gap = kui__props_has(n->given, KUI__P_GAP);
        struct kui_props q = { .size = sizeof q, .key = p->key, .width = KUI_GROW,
                               .align_y = KUI_CENTER, .gap = p->gap };
        if (n->comp == C_MENUBAR) {
            q.height = KUI_SIZED(KUI_S_MENUBAR_HEIGHT);
            q.pad = (struct kui_edges){ .left = 4, .right = 4, .top = 2, .bottom = 2 };
            q.gap = gap ? p->gap : 2;
        } else if (n->comp == C_TOOLBAR) {
            q.height = KUI_SIZED(KUI_S_TOOLBAR_HEIGHT);
            q.pad = KUI_EDGES_XY(12, 9);
            q.gap = gap ? p->gap : 4;
            q.background = KUI_TOKEN(KUI_C_TOOLBAR);
        } else {
            q.height = KUI_SIZED(KUI_S_STATUSBAR_HEIGHT);
            q.pad = (struct kui_edges){ .left = 10, .right = 10 };
            q.gap = gap ? p->gap : 12;
            q.background = KUI_TOKEN(KUI_C_TOOLBAR);
        }
        kui_open(ui, KUI_ROW, &q);
        return CLOSE_KUI;
    }
    case C_TAB_PAGE:
        if (!kui__props_has(n->given, KUI__P_WIDTH))
            p->width = KUI_GROW;
        if (!kui__props_has(n->given, KUI__P_HEIGHT))
            p->height = KUI_GROW;
        if (!kui__props_has(n->given, KUI__P_PAD))
            p->pad = KUI_EDGES(12);
        p->radius = 6;
        p->background = KUI_TOKEN(KUI_C_CARD);
        kui_open(ui, KUI_COLUMN, p);
        return CLOSE_KUI;
    case C_SEGMENTED:
        p->background = KUI_TOKEN(KUI_C_TRACK);
        p->border = KUI_TOKEN(KUI_C_FIELD_BORDER);
        p->radius = 8;
        p->pad = KUI_EDGES(2);
        kui_open(ui, KUI_ROW, p);
        return CLOSE_KUI;
    case C_EMPTY:
        kui_empty_p(ui, p, title != NULL ? title : "", hint != NULL ? hint : "");
        return CLOSE_NONE;
    case C_INFOBAR:
        kui_infobar(ui, p->key, (enum kui_color_token)kui__status_tokens[n->status & 3],
                    text != NULL ? text : "", p->msg);
        return CLOSE_NONE;
    case C_TIME:
        p->variant = KUI_SPIN_TIME;
        kui_control_n(ui, KUI_SPINBOX, p, NULL, 0);
        return CLOSE_NONE;
    default:
        break;
    }
    switch (e->kind) {
    case KUI_ROW:
    case KUI_COLUMN:
    case KUI_STACK:
    case KUI_GRID:
    case KUI_SCROLL:
    case KUI_SHAREBAR:
    case KUI_SHARE:
        kui_open(ui, (enum kui_kind)e->kind, p);
        return CLOSE_KUI;
    case KUI_LAYER:
        kui_layer_open(ui, p);
        return CLOSE_KUI;
    case KUI_TEXT:
        kui_text_n(ui, p, text, tl);
        return CLOSE_NONE;
    case KUI_BOX:
        kui_box_p(ui, p);
        return CLOSE_NONE;
    case KUI_MARK:
        kui_mark_p(ui, p);
        return CLOSE_NONE;
    case KUI_COMMAND:
        kui_command_p(ui, p);
        return CLOSE_NONE;
    default:
        kui_control_n(ui, (enum kui_kind)e->kind, p, text, tl);
        return CLOSE_NONE;
    }
}


/* Describe node i; returns how it is to be closed after its children. */
static enum close_kind describe(struct viewer *v, uint32_t i, bool *skip_children)
{
    kui_ui *ui = v->ui;
    const struct kui_cat_element *e = &kui_catalog(NULL)[v->l->view[i].elem];
    struct lnode n;
    const char *text, *title, *hint;
    props_for(v, &v->l->view[i], &n, &text, &title, &hint);
    if (n.comp == C_SLOT) {
        *skip_children = false;
        kui_open(ui, KUI_COLUMN, &n.p);
        if (v->b != NULL && v->b->slot != NULL)
            v->b->slot(v->b->user, ui, v->l->pool + n.str[KUI__P_KEY] - 1);
        else
            note(v, -EINVAL);
        return CLOSE_KUI;
    }
    return place(ui, e, &n, text, title, hint, skip_children);
}

int kui_layout_view(kui_ui *ui, const kui_layout *l, const struct kui_layout_binding *b)
{
    if (ui == NULL || l == NULL)
        return -EINVAL;
    struct viewer v = { .ui = ui, .l = l, .b = b };
    if (b != NULL && b->size < sizeof *b) {
        v.b = NULL;
        note(&v, -EINVAL);
    }
    /* each message name's number, once per frame */
    for (uint32_t i = 0; i < l->name_count; i++) {
        v.msgs[i] = 0;
        const char *name = l->pool + l->names[i];
        if (v.b != NULL)
            for (uint32_t k = 0; k < v.b->msg_count && v.b->msgs != NULL; k++)
                if (v.b->msgs[k].name != NULL && strcmp(v.b->msgs[k].name, name) == 0) {
                    v.msgs[i] = v.b->msgs[k].msg;
                    break;
                }
        if (v.msgs[i] == 0)
            note(&v, v.b == NULL ? -EINVAL : -ENOENT);
    }
    struct open_element { uint8_t depth; uint8_t how; } stack[VIEW_DEPTH_MAX + 1];
    uint32_t sp = 0;
    for (uint32_t i = 0; i < l->view_count;) {
        const struct lnode *n = &l->view[i];
        while (sp > 0 && stack[sp - 1].depth >= n->depth) {
            sp--;
            if (stack[sp].how == CLOSE_KUI)
                kui_close(ui);
            else if (stack[sp].how == CLOSE_GROUP)
                kui_group_close(ui);
            else if (stack[sp].how == CLOSE_EXPANDER)
                kui_expander_close(ui, true);
        }
        uint32_t before = ui->node_count;
        bool skip;
        enum close_kind how = describe(&v, i, &skip);
        if (n->own_slot >= 0)
            v.anchors[n->own_slot] = ui->node_count > before ? ui->nodes[before].id : 0;
        if (how != CLOSE_NONE)
            stack[sp++] = (struct open_element){ n->depth, (uint8_t)how };
        i = skip ? n->end : i + 1;
    }
    while (sp > 0) {
        sp--;
        if (stack[sp].how == CLOSE_KUI)
            kui_close(ui);
        else if (stack[sp].how == CLOSE_GROUP)
            kui_group_close(ui);
        else if (stack[sp].how == CLOSE_EXPANDER)
            kui_expander_close(ui, true);
    }
    return v.result;
}

/* --------------------------------------------- elements by name (TK6) -- */

static void close_how(kui_ui *ui, uint8_t how)
{
    if (how == CLOSE_KUI)
        kui_close(ui);
    else if (how == CLOSE_GROUP)
        kui_group_close(ui);
    else if (how == CLOSE_EXPANDER)
        kui_expander_close(ui, true);
}

int kui_element(kui_ui *ui, const char *element, const struct kui_attr *attrs, uint32_t count,
                uint32_t msg, struct kui_element_out *out, char *why, size_t why_size)
{
    char spare[1];
    if (why == NULL || why_size == 0) {
        why = spare;
        why_size = sizeof spare;
    }
    why[0] = '\0';
    if (out != NULL)
        *out = (struct kui_element_out){ 0 };
    if (ui == NULL || !ui->building) {
        snprintf(why, why_size, "elements are described between kui_begin and kui_end");
        return -EBUSY;
    }
    if (ui->element_depth >= KUI_MAX_DEPTH) {
        snprintf(why, why_size, "more than %u elements open", (unsigned)KUI_MAX_DEPTH);
        return -E2BIG;
    }
    const struct kui_cat_element *e = element != NULL ? kui_catalog_find(element) : NULL;
    if (e == NULL) {
        snprintf(why, why_size, "<%.40s>: no such element", element != NULL ? element : "");
        return -EINVAL;
    }
    bool listy = e->kind == KUI_LIST || e->kind == KUI_ITEM || e->kind == KUI_CELL;
    if ((!(e->flags & KUI_CAT_IN_FILES) && !listy) || strcmp(e->name, "slot") == 0) {
        snprintf(why, why_size, "<%s> needs the program's own code: a binding can't describe "
                 "it yet", e->name);
        return -EINVAL;
    }
    if (count > KUI_ELEMENT_ATTRS || (count > 0 && attrs == NULL)) {
        snprintf(why, why_size, "<%s>: at most %u properties", e->name,
                 (unsigned)KUI_ELEMENT_ATTRS);
        return -EINVAL;
    }
    struct lnode n;
    memset(&n, 0, sizeof n);
    n.p.size = sizeof n.p;
    n.anchor_slot = -1;
    n.own_slot = -1;
    n.template_index = -1;
    for (uint32_t c = 1; c < C_COUNT; c++)
        if (strcmp(comp_names[c], e->name) == 0)
            n.comp = (uint8_t)c;
    const char *strs[KUI__P_TOTAL] = { 0 };
    for (uint32_t k = 0; k < count; k++) {
        const char *name = attrs[k].name, *value = attrs[k].value;
        if (name == NULL || value == NULL) {
            snprintf(why, why_size, "<%s>: a property without a name or a value", e->name);
            return -EINVAL;
        }
        int32_t prop = prop_by_name(name);
        if (prop == KUI__P_MSG) {
            snprintf(why, why_size, "<%s>: msg is the program's message number, not a property",
                     e->name);
            return -EINVAL;
        }
        if (prop < 0 || !kui_catalog_has(e, (uint32_t)prop)) {
            snprintf(why, why_size, "<%s> has no property \"%.40s\"", e->name, name);
            return -EINVAL;
        }
        if (kui__props_has(n.given, (uint32_t)prop)) {
            snprintf(why, why_size, "<%s>: \"%s\" given twice", e->name, name);
            return -EINVAL;
        }
        kui__props_add(&n.given, (uint32_t)prop);
        if (strlen(value) >= KUI_LAYOUT_VALUE_MAX) {
            snprintf(why, why_size, "<%s> %s: at most %u bytes", e->name, name,
                     (unsigned)KUI_LAYOUT_VALUE_MAX - 1);
            return -EINVAL;
        }
        if (!parse_value(&n, e, (uint32_t)prop, value, why, why_size))
            return -EINVAL;
        strs[prop] = value;
        if (prop == KUI__P_ANCHOR) {
            /* the last element of this frame with that key */
            uint64_t key = kui_key(value);
            kui_id found = 0;
            for (uint32_t i = ui->node_count; i-- > 0;)
                if (ui->nodes[i].p.key == key) {
                    found = ui->nodes[i].id;
                    break;
                }
            if (found == 0) {
                snprintf(why, why_size, "<%s> anchor=\"%.40s\": no element with that key yet",
                         e->name, value);
                return -EINVAL;
            }
            n.p.anchor = found;
        }
        if (prop == KUI__P_TEMPLATE) {
            /* K489: one of this ui's templates by name, the last added
             * first (a layout file's installed here, or the program's own) */
            uint32_t id = 0;
            for (uint32_t t = ui->template_count; t-- > 0 && id == 0;)
                if (strcmp(ui->templates[t]->name, value) == 0)
                    id = t + 1;
            if (id == 0) {
                snprintf(why, why_size, "<%s> template=\"%.40s\": no template of that name "
                         "(a layout file installed in this window defines it)", e->name, value);
                return -EINVAL;
            }
            n.p.template_id = id;
        }
    }
    struct kui_props *p = &n.p;
    p->msg = msg;
    p->name = strs[KUI__P_NAME];
    p->classes = strs[KUI__P_CLASSES];
    p->placeholder = strs[KUI__P_PLACEHOLDER];
    p->detail = strs[KUI__P_DETAIL];
    p->tooltip = strs[KUI__P_TOOLTIP];
    enum close_kind how;
    bool skip = false;
    uint32_t before = ui->node_count;
    if (e->kind == KUI_LIST) {
        struct kui_range r = kui_list_open(ui, p);
        if (out != NULL)
            out->range = r;
        how = CLOSE_KUI;
    } else if (e->kind == KUI_ITEM || e->kind == KUI_CELL) {
        kui_open(ui, (enum kui_kind)e->kind, p);
        how = CLOSE_KUI;
    } else {
        how = place(ui, e, &n, strs[KUI__P_TEXT], strs[KUI__P_TITLE], strs[KUI__P_HINT], &skip);
    }
    if (out != NULL && ui->node_count > before)
        out->id = ui->nodes[before].id;
    if (skip)
        return KUI_ELEMENT_SHUT;
    if (how == CLOSE_NONE)
        return KUI_ELEMENT_LEAF;
    ui->element_how[ui->element_depth++] = (uint8_t)how;
    return KUI_ELEMENT_OPEN;
}

int kui_element_close(kui_ui *ui)
{
    if (ui == NULL)
        return -EINVAL;
    if (!ui->building || ui->element_depth == 0) {
        kui__fail(ui, -EINVAL);
        return -EINVAL;
    }
    close_how(ui, ui->element_how[--ui->element_depth]);
    return 0;
}

/* ---------------------------------------------- the inspector (TK8c) -- */

void kui_set_inspect(kui_ui *ui, bool on)
{
    if (ui != NULL)
        ui->inspect = on;
}

bool kui_inspect_allowed(const kui_ui *ui)
{
    return ui != NULL && ui->inspect;
}

/* A text of the last frame ([at, at + length) of its text) as a string:
 * copied into buf, cut at a whole byte count with "..." when longer. */
static const char *frame_string(const kui_ui *ui, uint32_t at, uint32_t length, char *buf,
                                size_t size)
{
    if (length == 0 || at > ui->text_used || length > ui->text_used - at)
        return "";
    size_t n = length < size - 1 ? length : size - 4;
    memcpy(buf, ui->text + at, n);
    if (n < length)
        memcpy(buf + n, "...", 4);
    else
        buf[n] = '\0';
    return buf;
}

int kui_inspect(const kui_ui *ui, kui_id id, char **out, size_t *length)
{
    if (ui == NULL || out == NULL)
        return -EINVAL;
    *out = NULL;
    if (!ui->inspect)
        return -EACCES;
    int32_t i = kui__node_of(ui, id);
    if (i < 0)
        return -ENOENT;
    const struct kui_node *n = &ui->nodes[i];
    uint32_t count = 0;
    const struct kui_cat_element *cat = kui_catalog(&count), *e = NULL;
    for (uint32_t k = 0; k < count && e == NULL; k++)
        if (cat[k].kind == n->kind)
            e = &cat[k];
    struct out o = { 0 };
    putf(&o, "kui-inspect 1\nelement %s\nid %016llx\n", e != NULL ? e->name : "?",
         (unsigned long long)n->id);
    struct gfx_rect r;
    if (kui_rect_of(ui, id, &r))
        putf(&o, "rect %d %d %d %d\n", (int)r.x, (int)r.y, (int)r.w, (int)r.h);
    putf(&o, "focused %s\n", kui_focused(ui) == id ? "yes" : "no");
    if (n->class_count > 0) {
        puts_(&o, "classes");
        for (uint32_t c = 0; c < n->class_count && c < KUI_ELEMENT_CLASSES; c++)
            if (n->classes[c] < ui->class_count)
                putf(&o, " %s", ui->classes[n->classes[c]].name);
        puts_(&o, "\n");
    }
    if (e != NULL) {
        /* the properties the element has, as a layout file writes them; the
         * strings come from the frame. A password box's text is never
         * given out (TOOLKIT.md section 9). */
        char text[1024], name[1024], place[1024], tip[1024], detail[1024];
        const char *strs[KUI__P_TOTAL];
        for (uint32_t k = 0; k < KUI__P_TOTAL; k++)
            strs[k] = "";
        size_t name_len = 0;
        const char *nm = kui__name(ui, n, &name_len);
        strs[KUI__P_TEXT] = n->kind == KUI_PASSWORD ? "(hidden)"
                            : frame_string(ui, n->text, n->text_len, text, sizeof text);
        strs[KUI__P_NAME] = nm != NULL ? frame_string(ui, (uint32_t)(nm - ui->text),
                                                      (uint32_t)name_len, name, sizeof name) : "";
        strs[KUI__P_PLACEHOLDER] = frame_string(ui, n->placeholder, n->placeholder_len, place,
                                                sizeof place);
        strs[KUI__P_TOOLTIP] = frame_string(ui, n->tooltip, n->tooltip_len, tip, sizeof tip);
        strs[KUI__P_DETAIL] = frame_string(ui, n->detail, n->detail_len, detail, sizeof detail);
        struct lnode ln = { 0 };
        ln.p = n->p;
        ln.open = n->p.checked;
        const struct kui_cat_prop *props = kui_catalog_props(NULL);
        for (uint32_t k = 0; k < KUI__P_TOTAL; k++) {
            if (!kui_catalog_has(e, k))
                continue;
            uint8_t type = props[k].type;
            if (type == KUI_CAT_NAME)
                continue;               /* key, msg, template, anchor: not kept */
            if ((type == KUI_CAT_TEXT && strs[k][0] == '\0') ||
                (type == KUI_CAT_SHORTCUT && n->p.shortcut == 0) ||
                (k == KUI__P_FONT && n->p.font == 0))
                continue;               /* not given: the look's own */
            if (k == KUI__P_SOURCE || k == KUI__P_PART || k == KUI__P_BIND ||
                k == KUI__P_FILL || k == KUI__P_SHOW || k == KUI__P_STATUS)
                continue;               /* a template part's or a file's own */
            putf(&o, "%s = ", props[k].name);
            put_value(&o, &ln, e, k, strs);
            puts_(&o, "\n");
        }
        if (n->p.msg != 0)
            putf(&o, "msg %u\n", n->p.msg);
    }
    if (o.failed) {
        free(o.buf);
        return -ENOMEM;
    }
    *out = o.buf;
    if (length != NULL)
        *length = o.length;
    return 0;
}

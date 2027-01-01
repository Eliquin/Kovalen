/*
 * core.c - Kovalen UI's frame: describing it, matching it with the last
 * one by id, input, focus, messages and actions (kui.h says what each
 * call promises; internal.h how the tree and records are kept).
 *
 * THE DIFF. kui_end lays the new tree out, then builds a new record table
 * from its nodes. Each node looks for its id in the last frame's table:
 * found, it takes over that record's state (scroll position) and is
 * compared with it - where it was shown and a hash of how it looked; not
 * found, it is new and its area is damaged. Records of the last frame no
 * node claimed belong to elements that went away: their old area is
 * damaged. Painting then redraws only the damaged rectangles (paint.c).
 * Input that changes an element's state (hover, press, focus, scroll)
 * runs the same comparison on the frame already laid out, so a hover
 * redraws one button without the program describing anything again.
 */
#include "kui/internal.h"

#define POSITIONAL_TAG 0x9E3779B97F4A7C15ull

static int32_t top_layer(const struct kui_ui *ui);
static bool within(const struct kui_ui *ui, int32_t i, int32_t l);
static bool list_reveal(struct kui_ui *ui, int32_t l, uint32_t index);
static bool post(struct kui_ui *ui, const struct kui_msg *m);

uint32_t kui_version(void)
{
    return KUI_VERSION;
}

uint32_t kui_version_minor(void)
{
    return KUI_VERSION_MINOR;
}

/* ----------------------------------------------------------- helpers -- */

int32_t kui__px(const struct kui_ui *ui, int32_t points)
{
    int64_t px = ((int64_t)points * ui->scale + 50) / 100;
    if (px > KUI_PX_LIMIT)
        return KUI_PX_LIMIT;
    if (px < -KUI_PX_LIMIT)
        return -KUI_PX_LIMIT;
    return (int32_t)px;
}

int32_t kui_px(const kui_ui *ui, int32_t points)
{
    return kui__px(ui, points);
}

const char *kui__text(const struct kui_ui *ui, const struct kui_node *n)
{
    return ui->text + n->text;
}

const char *kui__name(const struct kui_ui *ui, const struct kui_node *n, size_t *length)
{
    if (n->name_len > 0) {
        *length = n->name_len;
        return ui->text + n->name;
    }
    if (n->kind == KUI_PASSWORD) {
        /* a password box's text is the secret (audit 15): with no name it
         * is known by its placeholder, the hint the screen shows anyway,
         * or by nothing; never by its text (TOOLKIT.md section 9) */
        *length = n->placeholder_len;
        return ui->text + n->placeholder;
    }
    *length = n->text_len;
    return ui->text + n->text;
}

bool kui__interactive(const struct kui_node *n)
{
    if ((n->p.flags & KUI_DISABLED) || n->part != NULL)
        return false;
    return kui__takes_input(n->kind) || n->kind == KUI_ITEM ||
           (n->kind == KUI_CELL && n->p.msg != 0) ||
           (n->kind == KUI_LAYER && n->p.variant == KUI_LAYER_TOAST && n->p.msg != 0) ||
           (n->kind == KUI_CUSTOM && (n->p.msg != 0 || (n->p.flags & KUI_FOCUSABLE)));
}

bool kui__focusable(const struct kui_node *n)
{
    if ((n->p.flags & KUI_DISABLED) || n->part != NULL)
        return false;
    /* items, cells, days and shares take clicks but their list, calendar or
     * share bar has the keys */
    return (kui__takes_input(n->kind) && n->kind != KUI_ITEM && n->kind != KUI_CELL &&
            n->kind != KUI_DAY && n->kind != KUI_SHARE) ||
           n->kind == KUI_LIST || n->kind == KUI_CALENDAR ||
           (n->kind == KUI_SHAREBAR && n->p.msg != 0) ||
           (n->kind == KUI_CUSTOM && (n->p.flags & KUI_FOCUSABLE));
}

/* splitmix64's finaliser: a good spread of every input bit. */
static uint64_t mix(uint64_t x)
{
    x ^= x >> 30;
    x *= 0xBF58476D1CE4E5B9ull;
    x ^= x >> 27;
    x *= 0x94D049BB133111EBull;
    x ^= x >> 31;
    return x;
}

uint64_t kui_key(const char *name)
{
    uint64_t h = 0xCBF29CE484222325ull;
    for (const char *c = name != NULL ? name : ""; *c != '\0'; c++) {
        h ^= (uint8_t)*c;
        h *= 0x100000001B3ull;
    }
    return h | 1;                       /* never 0: 0 means "no key" */
}

uint64_t kui_key_n(const char *name, uint64_t n)
{
    return mix(kui_key(name) ^ mix(n + 1)) | 1;
}

kui_id kui_child_id(kui_id parent, uint64_t key)
{
    kui_id id = mix(parent * 0x100000001B3ull ^ key);
    return id != 0 ? id : 1;            /* 0 means "none" in records */
}

/* ------------------------------------------------------------ records -- */

static int table_reserve(struct kui_table *t, uint32_t elements)
{
    uint32_t want = 64;
    while (want < elements * 2u && want < (1u << 30))
        want <<= 1;
    if (t->capacity < want) {
        struct kui_record *slots = malloc((size_t)want * sizeof *slots);
        if (slots == NULL)
            return -ENOMEM;
        free(t->slots);
        t->slots = slots;
        t->capacity = want;
    }
    memset(t->slots, 0, (size_t)t->capacity * sizeof *t->slots);
    t->count = 0;
    return 0;
}

static struct kui_record *table_find(const struct kui_table *t, kui_id id)
{
    if (t->capacity == 0)
        return NULL;
    uint32_t mask = t->capacity - 1;
    for (uint32_t i = (uint32_t)id & mask;; i = (i + 1) & mask) {
        if (t->slots[i].id == id)
            return &t->slots[i];
        if (t->slots[i].id == 0)
            return NULL;
    }
}

/* A new slot for id (the table is sized for every node, so one is free).
 * NULL if the id is already there. */
static struct kui_record *table_add(struct kui_table *t, kui_id id)
{
    uint32_t mask = t->capacity - 1;
    for (uint32_t i = (uint32_t)id & mask;; i = (i + 1) & mask) {
        if (t->slots[i].id == id)
            return NULL;
        if (t->slots[i].id == 0) {
            t->slots[i].id = id;
            t->count++;
            return &t->slots[i];
        }
    }
}

struct kui_record *kui__record(struct kui_ui *ui, const struct kui_node *n)
{
    return &ui->records.slots[n->record];
}

static int32_t node_of(const struct kui_ui *ui, kui_id id);
int32_t kui__node_of(const struct kui_ui *ui, kui_id id)
{
    return node_of(ui, id);
}

static int32_t node_of(const struct kui_ui *ui, kui_id id)
{
    if (!ui->ended || id == 0)
        return KUI_NONE;
    const struct kui_record *r = table_find(&ui->records, id);
    return r != NULL ? r->node : KUI_NONE;
}

/* ------------------------------------------------------ create, theme -- */

/* Does this program run as root (K539)? Asked once per window, when the
 * runner puts it on the screen (kui__on_screen): a process's account never
 * changes while it runs. The kernel's answer (SYS_STATS about ourselves);
 * a program that can't ask is taken as root, so agents fail closed. */
#ifdef KUI_HOST
bool kui__test_as_root;
static bool runs_as_root(void)
{
    return kui__test_as_root;
}
#else
static bool runs_as_root(void)
{
    struct process_details me;
    int64_t pid = syscall0(SYS_GETPID);
    if (pid <= 0 || process_details(pid, &me) < 0)
        return true;
    return me.uid == 0;
}
#endif

/* K539: a window on the screen - the only kind an agent outside the
 * program could ever reach. A headless ui (a self-test, a golden
 * picture, run as root by the kernel's tests) is the program's own and
 * stays as it was made. */
void kui__on_screen(kui_ui *ui)
{
    if (ui != NULL)
        ui->as_root = runs_as_root();
}

int kui_create(const struct kui_config *cfg, kui_ui **out)
{
    if (out == NULL)
        return -EINVAL;
    *out = NULL;
    uint32_t elements = KUI_DEFAULT_ELEMENTS, text = KUI_DEFAULT_TEXT;
    if (cfg != NULL) {
        if (cfg->size < sizeof *cfg)
            return -EINVAL;
        if (cfg->max_elements != 0)
            elements = cfg->max_elements;
        if (cfg->text_bytes != 0)
            text = cfg->text_bytes;
        if (elements < 2 || elements > KUI_MAX_ELEMENTS || text > KUI_MAX_TEXT)
            return -EINVAL;
    }
    struct kui_ui *ui = calloc(1, sizeof *ui);
    if (ui == NULL)
        return -ENOMEM;
    ui->theme = *kui_theme_builtin();
    ui->given = ui->theme;
    ui->scale = 100;
    ui->max_elements = elements;
    ui->text_bytes = text;
    ui->text = malloc(text + 1);
    if (ui->text == NULL) {
        free(ui);
        return -ENOMEM;
    }
    ui->window_active = true;
    ui->everything = true;
    ui->as_root = false;                /* kui__on_screen decides (K539) */
    ui->choices = *kui_get_choices(NULL);
    gfx_damage_init(&ui->damage, gfx_rect_make(0, 0, 0, 0));
    *out = ui;
    return 0;
}

#ifdef KUI_HOST
void (*kui__test_text_freed)(const char *text, uint32_t size);
void (*kui__test_paste_freed)(const char *buffer, size_t size);
uint64_t kui__test_looks, kui__test_visits;
#endif

/* Wipe the frame text that held passwords (K522): a password box's text
 * is copied into the frame's text space like any label, and that space is
 * reused, not cleared, by the next frame - so its bytes are zeroed when
 * the frame they belong to is given up. Only the span the passwords used,
 * not the whole space each frame. volatile: not optimised away. */
static void wipe_secrets(struct kui_ui *ui)
{
    if (ui->secret_hi == 0)
        return;
    volatile char *wipe = ui->text;
    for (uint32_t i = ui->secret_lo; i < ui->secret_hi; i++)
        wipe[i] = 0;
    ui->secret_lo = ui->secret_hi = 0;
}

/* ------------------------------------------ messages' own texts (F10) -- */

struct kui__text_copy *kui__copy_text(const char *text, uint32_t length)
{
    struct kui__text_copy *c = malloc(sizeof *c + (size_t)length + 1);
    if (c == NULL)
        return NULL;
    c->next = NULL;
    c->len = length;
    if (length > 0)
        memcpy(c->bytes, text, length);
    c->bytes[length] = '\0';
    return c;
}

void kui__copy_free(struct kui__text_copy *copy)
{
    free(copy);
}

/* The copies taken messages gave out: their promise (kui_msg.text, until
 * the next event or kui_end) is over. */
static void free_spent(struct kui_ui *ui)
{
    while (ui->spent != NULL) {
        struct kui__text_copy *next = ui->spent->next;
        kui__copy_free(ui->spent);
        ui->spent = next;
    }
    while (ui->spent_blocks != NULL) {
        struct kui__spent_block *next = ui->spent_blocks->next;
        volatile char *wipe = ui->spent_blocks->bytes;   /* as edit.c's buffers */
        for (uint32_t i = 0; i < ui->spent_blocks->cap; i++)
            wipe[i] = 0;
        free(ui->spent_blocks->bytes);
        free(ui->spent_blocks);
        ui->spent_blocks = next;
    }
    ui->spent_epoch++;                  /* every edit's lent text is over too */
}

int kui__edit_lend_check(struct kui_ui *ui, struct kui_edit *e, uint32_t need)
{
    if (e->text == NULL || e->lent != ui->spent_epoch + 1)
        return 0;                       /* no taken message points into it */
    /* Both made before anything changes: no memory leaves the box as it
     * was. The new buffer holds `need` bytes and a NUL, so the caller's
     * set_text doesn't allocate again. */
    uint32_t cap = 32;
    while (cap < need + 1)
        cap *= 2;
    struct kui__spent_block *b = malloc(sizeof *b);
    char *fresh = malloc(cap);
    if (b == NULL || fresh == NULL) {
        free(b);
        free(fresh);
        return -ENOMEM;
    }
    memset(fresh, 0, cap);
    /* The old block stays as it is, unmoved and unchanged, until the next
     * event or kui_end; the edit goes on in the new one. */
    b->bytes = e->text;
    b->cap = e->cap;
    b->next = ui->spent_blocks;
    ui->spent_blocks = b;
    e->text = fresh;
    e->cap = cap;
    e->len = 0;
    e->caret = e->anchor = 0;
    e->lent = 0;
    return 0;
}

int32_t kui__live_text_slot(const struct kui_ui *ui, kui_id element)
{
    for (uint32_t k = ui->msg_count; k-- > 0;) {
        uint32_t at = (ui->msg_head + k) % KUI_MAX_MESSAGES;
        if (ui->messages[at].element == element && ui->messages[at].text != NULL)
            return ui->msg_copy[at] == NULL ? (int32_t)at : -1;
    }
    return -1;
}

void kui__keep_text(struct kui_ui *ui, int32_t slot, struct kui__text_copy *copy)
{
    ui->msg_copy[slot] = copy;
    ui->messages[slot].text = copy->bytes;
    ui->messages[slot].text_len = copy->len;
}

bool kui__post_owned(struct kui_ui *ui, const struct kui_msg *m, struct kui__text_copy *copy)
{
    if (ui->msg_count == KUI_MAX_MESSAGES) {
        ui->msg_lost++;
        return false;
    }
    uint32_t at = (ui->msg_head + ui->msg_count) % KUI_MAX_MESSAGES;
    ui->messages[at] = *m;
    kui__keep_text(ui, (int32_t)at, copy);
    ui->msg_count++;
    return true;
}

void kui_destroy(kui_ui *ui)
{
    if (ui == NULL)
        return;
    wipe_secrets(ui);
    free_spent(ui);
    for (uint32_t i = 0; i < KUI_MAX_MESSAGES; i++)
        kui__copy_free(ui->msg_copy[i]);
    for (uint32_t i = 0; i < ui->records.capacity; i++)
        kui__edit_free(ui->records.slots[i].edit);
    for (uint32_t i = 0; i < ui->old_records.capacity; i++)
        kui__edit_free(ui->old_records.slots[i].edit);
    free(ui->nodes);
#ifdef KUI_HOST
    if (kui__test_text_freed != NULL)
        kui__test_text_freed(ui->text, ui->text_bytes + 1);
#endif
    free(ui->text);
    free(ui->records.slots);
    free(ui->old_records.slots);
    kui__style_free(ui);
    free(ui);
}

/* 1.1: each KUI_TELL_SIZE custom element hears its laid-out size when
 * it is new or changed (KUI_WHAT_SIZE). Posted, so a full queue only
 * delays it to the next frame (the size stays untold until it fits). */
static void tell_sizes(struct kui_ui *ui)
{
    ui->sized = false;
    for (uint32_t i = 0; i < ui->node_count; i++) {
        const struct kui_node *n = &ui->nodes[i];
        if (!(n->p.flags & KUI_TELL_SIZE))  /* (a custom with a message: take_props) */
            continue;
        struct kui_record *r = &ui->records.slots[n->record];
        if (r->sized_w == n->r.w && r->sized_h == n->r.h)
            continue;
        struct kui_msg m = { .size = sizeof m, .msg = n->p.msg, .element = n->id,
                             .source = KUI_SOURCE_PROGRAM, .what = KUI_WHAT_SIZE,
                             .value = n->r.w, .last = n->r.h };
        if (!post(ui, &m))
            continue;
        r->sized_w = n->r.w;
        r->sized_h = n->r.h;
        ui->sized = true;
    }
}

/* (24 December 2026) A list describes the items kui_list_open asked for,
 * worked out from the LAST frame's size of the list (the new one isn't
 * laid out yet). When the list changed size - wider tiles fit more
 * across, so item i moves to another row; a taller list shows more rows -
 * the items described may not be the ones now in sight: rows left blank
 * until the next input. Note it (ui->list_short) and kui_app_frame
 * describes the frame once more, as for a list reveal. */
static void lists_short(struct kui_ui *ui)
{
    ui->list_short = false;
    for (uint32_t i = 0; i < ui->node_count; i++) {
        const struct kui_node *n = &ui->nodes[i];
        if (n->kind != KUI_LIST || n->p.count == 0)
            continue;
        const struct kui_record *r = &ui->records.slots[n->record];
        int64_t step = kui__item_step(ui, n);
        if (step <= 0 || r->view_h <= 0)
            continue;
        uint64_t cols = n->list_cols > 0 ? n->list_cols : 1;
        uint64_t first = (uint64_t)(r->scroll_y > 0 ? r->scroll_y : 0) / (uint64_t)step * cols;
        uint64_t last = first + ((uint64_t)r->view_h / (uint64_t)step + 1) * cols;
        if (last > n->p.count)
            last = n->p.count;
        if (first > last)
            first = last;
        uint64_t had_from = n->list_first, had_to = had_from + n->children;
        if (first < had_from || (last > had_to && n->children < ui->max_elements))
            ui->list_short = true;
    }
}

/* The look changed under a finished frame (scale, theme): lay it out
 * again and note each element's new area, so the next frame's damage
 * covers where things are now drawn - a pop-up's shadow at 200% reaches
 * twice as far - and not where they were. Everything is redrawn. */
static void restyled(struct kui_ui *ui)
{
    ui->everything = true;
    if (ui->ended) {
        kui__layout(ui);
        tell_sizes(ui);
        kui__changed(ui);
    }
}

/* 1.5: the theme drawn with. While the person has high contrast on
 * (kui_set_choices), only High contrast black's colours are used, whatever
 * the program set - its own theme, even one of its own that says
 * "contrast = high", keeps only its sizes, fonts and motion: the person's
 * need wins over every look (TOOLKIT.md "Built in 1.5"). */
static void drawn_theme(struct kui_ui *ui)
{
    ui->theme = ui->given;
    if (ui->choices.high_contrast) {
        const struct kui_theme *hc = kui_theme_builtin_high_contrast();
        memcpy(ui->theme.color, hc->color, sizeof ui->theme.color);
        memcpy(ui->theme.name, hc->name, sizeof ui->theme.name);
        ui->theme.flags = hc->flags;
    }
    restyled(ui);                       /* fonts may have changed size */
    gfx_damage_all(&ui->damage);
}

void kui_set_theme(kui_ui *ui, const struct kui_theme *theme)
{
    if (theme == NULL)
        theme = kui_theme_builtin();
    ui->given = *theme;
    drawn_theme(ui);
}

const struct kui_theme *kui_get_theme(const kui_ui *ui)
{
    return &ui->theme;
}

void kui_set_scale(kui_ui *ui, uint32_t percent)
{
    percent = percent < 100 ? 100 : percent > 400 ? 400 : percent;
    if (percent != ui->scale) {
        ui->scale = percent;
        restyled(ui);
    }
}

uint32_t kui_scale(const kui_ui *ui)
{
    return ui->scale;
}

void kui_set_focus_always(kui_ui *ui, bool on)
{
    if (ui->focus_always == on)
        return;
    ui->focus_always = on;
    if (on)
        ui->focus_visible = true;
    gfx_damage_all(&ui->damage);
}

static const struct kui_choices default_choices = {
    .size = sizeof(struct kui_choices), .dark = true, .accent = 0, .scale = 100,
    .text_size = 100, .week_start = 1, .date_format = KUI_DATE_DMY,
    .temperature = KUI_TEMP_CELSIUS,
};

/* 1.0's struct kui_choices ended at .temperature (36 bytes): a program
 * built then passes that size, and must keep working (TOOLKIT.md 7b). */
#define CHOICES_1_0_SIZE offsetof(struct kui_choices, high_contrast)

int kui_set_choices(kui_ui *ui, const struct kui_choices *c)
{
    if (ui == NULL || c == NULL || (c->size != sizeof *c && c->size != CHOICES_1_0_SIZE))
        return -EINVAL;
    /* read only the bytes the program has; what it lacks is off */
    struct kui_choices k;
    memset(&k, 0, sizeof k);
    memcpy(&k, c, c->size);
    k.size = sizeof k;
    if (k.accent >= KUI_ACCENT_COUNT || k.scale < 100 || k.scale > 400 || k.text_size < 100 ||
        k.text_size > 200 || k.week_start < 1 || k.week_start > 7 ||
        k.date_format > KUI_DATE_YMD || k.temperature > KUI_TEMP_FAHRENHEIT)
        return -EINVAL;
    bool contrast = ui->choices.high_contrast != k.high_contrast;
    ui->choices = k;
    if (contrast)
        drawn_theme(ui);                /* on: High contrast black's colours;
                                           off: the program's own again */
    /* high contrast always shows where the keys are (TOOLKIT.md 6b) */
    kui_set_focus_always(ui, k.focus_always || k.high_contrast);
    return 0;
}

bool kui_high_contrast(const kui_ui *ui)
{
    return ui != NULL && kui_theme_is_high_contrast(&ui->theme);
}

const struct kui_choices *kui_get_choices(const kui_ui *ui)
{
    return ui != NULL ? &ui->choices : &default_choices;
}

/* --------------------------------------------------- building a frame -- */

static void fail(struct kui_ui *ui, int error)
{
    kui__fail(ui, error);
}

/* Copy text into the frame's text space; its offset, or fail. */
static bool keep_text(struct kui_ui *ui, const char *text, size_t length, uint32_t *offset,
                      uint32_t *kept)
{
    *offset = 0;
    *kept = 0;
    if (text == NULL || length == 0)
        return true;
    /* each string is kept with its NUL (the text space is text_bytes + 1
     * long, so text_bytes of strings and their NULs always fit) */
    if (length >= (size_t)ui->text_bytes + 1 - ui->text_used) {
        fail(ui, -ENOSPC);
        return false;
    }
    *offset = ui->text_used;
    memcpy(ui->text + ui->text_used, text, length);
    ui->text[ui->text_used + length] = '\0';
    ui->text_used += (uint32_t)length + 1;
    *kept = (uint32_t)length;
    return true;
}

void kui_begin(kui_ui *ui, int32_t width, int32_t height)
{
    width = width < 1 ? 1 : width > 32768 ? 32768 : width;
    height = height < 1 ? 1 : height > 32768 ? 32768 : height;
    if (width != ui->width || height != ui->height) {
        ui->width = width;
        ui->height = height;
        ui->everything = true;
    }
    wipe_secrets(ui);                   /* the last frame's passwords (K522) */
    ui->building = true;
    ui->node_count = 0;
    ui->changed_used = 0;
    ui->text[0] = '\0';
    ui->text_used = 1;                  /* offset 0 is always "" */
    ui->open_depth = 0;
    ui->skipped_depth = 0;
    ui->element_depth = 0;
    ui->error = 0;
    ui->setter_used = 0;
    /* the root: a stack the size of the window, the window's colour */
    static const struct kui_props root_props = { .size = sizeof(struct kui_props) };
    if (ui->node_capacity == 0) {
        ui->nodes = malloc(256 * sizeof *ui->nodes);
        if (ui->nodes == NULL) {
            fail(ui, -ENOMEM);
            ui->building = false;
            return;
        }
        ui->node_capacity = 256;
    }
    struct kui_node *root = &ui->nodes[0];
    memset(root, 0, sizeof *root);
    root->kind = KUI_STACK;
    root->parent = root->first = root->last = root->next = KUI_NONE;
    root->id = kui_child_id(0, kui_key("kui-root"));
    root->p = root_props;
    root->p.width = KUI_FIXED(0);
    root->p.height = KUI_FIXED(0);
    root->owner = KUI_NONE;
    root->ring = root->ring_forced = 0;
    root->in_layer = KUI_NONE;
    ui->layer_count = 0;
    ui->node_count = 1;
    ui->open[0] = 0;
}

/* Drop what this frame has described and start it again at the same size.
 * A binding uses it when its script's view fails half way, so the failure
 * page is the whole window and nothing half-built is laid out. */
int kui_restart(kui_ui *ui)
{
    if (!ui->building)
        return -EBUSY;
    kui_begin(ui, ui->width, ui->height);
    return ui->error;
}

/* Copy what a program gave, with the fields the core decides cleared or
 * checked; enums out of range become their defaults. */
static void take_props(struct kui_node *n, const struct kui_props *given)
{
    static const struct kui_props none = { .size = sizeof(struct kui_props) };
    if (given == NULL || given->size < sizeof(struct kui_props))
        given = &none;  /* a program built against an older, smaller header */
    n->p = *given;
    n->p.flags &= KUI_FLAGS_KNOWN;
    if (n->p.width.mode > KUI_SIZE_TOKEN ||
        (n->p.width.mode == KUI_SIZE_TOKEN && n->p.width.value >= KUI_SIZE_COUNT))
        n->p.width = KUI_FIT;
    if (n->p.height.mode > KUI_SIZE_TOKEN ||
        (n->p.height.mode == KUI_SIZE_TOKEN && n->p.height.value >= KUI_SIZE_COUNT))
        n->p.height = KUI_FIT;
    if (n->p.align_x > KUI_END)
        n->p.align_x = KUI_START;
    if (n->p.align_y > KUI_END)
        n->p.align_y = KUI_START;
    if (n->p.text_align > KUI_END)
        n->p.text_align = KUI_START;
    /* 1.1: an unknown shape is the toolkit's. The last known one is
     * KUI_CURSOR_NONE (1.2): this said RESIZE_UD until December 2026, so
     * a film's hidden pointer became an arrow again here. */
    if (n->p.cursor > KUI_CURSOR_NONE)
        n->p.cursor = KUI_CURSOR_ARROW;
    /* the most a kind has (kui.h): a layer's styles, a day's bits, else 4
     * (each kind's own range: kui_template_builtin) */
    if (n->p.variant > (n->kind == KUI_LAYER ? KUI_LAYER_TOAST
                        : n->kind == KUI_DAY ? (KUI_DAY_TODAY | KUI_DAY_OUTSIDE | KUI_DAY_MARKED |
                                             KUI_DAY_WEEKEND)
                        : n->kind == KUI_BUTTON ? KUI_BUTTON_TOOL
                        : n->kind == KUI_SHARE ? KUI_SHARE_FREE : 4))
        n->p.variant = 0;
    if (n->p.font > KUI_FONT_COUNT)
        n->p.font = 0;
    if (n->p.mark >= KUI_MARK_COUNT)
        n->p.mark = KUI_MARK_NONE;
    n->p.checked = n->p.checked != false;
    if (n->p.font_size > KUI_THEME_FONT_MAX)
        n->p.font_size = KUI_THEME_FONT_MAX;
    /* pointers into the program's memory: copied by add_node or not kept */
    n->p.name = NULL;
    n->p.painter = NULL;
    n->p.detail = NULL;
    n->p.tooltip = NULL;
    n->p.changed = NULL;
    n->p.changed_count = 0;
    if (n->p.shortcut != 0 && !kui__shortcut_valid(n->p.shortcut))
        n->p.shortcut = 0;
    if (n->kind != KUI_LIST)
        n->p.flags &= ~KUI_MULTI;
    if (n->kind != KUI_CUSTOM || n->p.msg == 0)
        n->p.flags &= ~(KUI_TRACK | KUI_RAW_KEYS | KUI_TELL_SIZE);  /* only a custom
                                                                       with a message */
    if (!(n->p.flags & KUI_TRACK))
        n->p.flags &= ~KUI_ALL_BUTTONS;     /* 1.3: only a tracked element */
    if (n->p.msg == 0 || n->kind == KUI_LIST || n->kind == KUI_SHAREBAR || n->kind == KUI_ITEM ||
        n->kind == KUI_SHARE || n->kind == KUI_LAYER)
        n->p.flags &= ~KUI_ASKS_MENU;   /* 1.1: a control with a message (these
                                           ask already, or are no control) */
    if (n->kind != KUI_LIST || (n->p.flags & KUI_MULTI))
        n->p.flags &= ~KUI_ARROWS_OUT;  /* 1.1: a list choosing one */
    if (n->kind != KUI_LIST || n->p.msg == 0)
        n->p.flags &= ~KUI_DRAG_ITEMS;  /* 1.1: a list with a message */
    if (n->p.placement > KUI_PLACE_CENTER)
        n->p.placement = KUI_PLACE_BELOW;
    n->p.setters = NULL;
    n->p.setter_count = 0;
    n->p.classes = NULL;
}

/* A new node under `parent` (KUI_NONE: the innermost open container),
 * known by `key` (0: the props' key or its place); its index, or KUI_NONE
 * (left out: a limit, or not building). */
static int32_t add_node_at(struct kui_ui *ui, enum kui_kind kind, const struct kui_props *p,
                           int32_t parent, uint64_t part_key)
{
    if (!ui->building) {
        fail(ui, -EINVAL);
        return KUI_NONE;
    }
    if (ui->skipped_depth > 0)
        return KUI_NONE;
    if (ui->node_count >= ui->max_elements) {
        fail(ui, -E2BIG);
        return KUI_NONE;
    }
    if (ui->node_count == ui->node_capacity) {
        uint32_t grown = ui->node_capacity * 2;
        if (grown > ui->max_elements)
            grown = ui->max_elements;
        struct kui_node *nodes = realloc(ui->nodes, (size_t)grown * sizeof *nodes);
        if (nodes == NULL) {
            fail(ui, -ENOMEM);
            return KUI_NONE;
        }
        ui->nodes = nodes;
        ui->node_capacity = grown;
    }
    if (parent == KUI_NONE)
        parent = ui->open[ui->open_depth];
    struct kui_node *up = &ui->nodes[parent];
    int32_t index = (int32_t)ui->node_count++;
    struct kui_node *n = &ui->nodes[index];
    memset(n, 0, sizeof *n);
    n->kind = (uint8_t)kind;
    n->depth = (uint8_t)(up->depth + 1);
    n->parent = parent;
    n->first = n->last = n->next = KUI_NONE;
    n->owner = KUI_NONE;
    n->ring = n->ring_forced = index;
    n->in_layer = kind == KUI_LAYER ? index : up->in_layer;
    take_props(n, p);
    if (n->p.flags & KUI_RAW_KEYS)      /* (a custom: take_props) its own cursor */
        n->ring = KUI_NONE;             /* shows it has the keys, not a ring    */
    uint64_t key = part_key != 0 ? part_key : n->p.key;
    if (key == 0)                       /* by kind and place among siblings */
        key = mix(POSITIONAL_TAG ^ ((uint64_t)kind << 32 | up->children));
    n->id = kui_child_id(up->id, key);
    if (up->last == KUI_NONE)
        up->first = index;
    else
        ui->nodes[up->last].next = index;
    up->last = index;
    up->children++;
    if (p != NULL && p->size >= sizeof(struct kui_props)) {
        if (p->name != NULL)
            keep_text(ui, p->name, strlen(p->name), &n->name, &n->name_len);
        if (p->painter != NULL && kind == KUI_CUSTOM) {
            n->painter = *p->painter;
            /* its changed parts, copied; too many: the whole element */
            if (p->changed != NULL && p->changed_count > 0 &&
                p->changed_count <= KUI_CHANGED_MAX - ui->changed_used) {
                memcpy(&ui->changed[ui->changed_used], p->changed,
                       p->changed_count * sizeof *p->changed);
                n->changed = (uint16_t)ui->changed_used;
                n->changed_count = (uint16_t)p->changed_count;
                ui->changed_used += p->changed_count;
            }
        }
        if (p->placeholder != NULL && (kui__is_text((uint8_t)kind) || kind == KUI_SHAREBAR))
            keep_text(ui, p->placeholder, strlen(p->placeholder), &n->placeholder,
                      &n->placeholder_len);
        if (p->detail != NULL && (kind == KUI_MENU_ITEM || kind == KUI_NAV))  /* 1.1: a nav
                                                   item's, for a template's DETAIL part */
            keep_text(ui, p->detail, strlen(p->detail), &n->detail, &n->detail_len);
        if (p->tooltip != NULL && part_key == 0) {
            size_t length = 0;          /* at most 512 bytes, cut at a character */
            while (length < 512 && p->tooltip[length] != '\0')
                length++;
            while (length > 0 && length < 512 + 1 && p->tooltip[length] != '\0' &&
                   ((unsigned char)p->tooltip[length] & 0xC0) == 0x80)
                length--;
            keep_text(ui, p->tooltip, length, &n->tooltip, &n->tooltip_len);
        }
    }
    if (kind == KUI_PASSWORD) {
        /* the system's: drawn only by the built-in template, unstyled
         * (TOOLKIT.md section 9: an app could otherwise fake one) */
        n->p.template_id = 0;
        n->p.background = n->p.border = n->p.color = (struct kui_color){ 0, 0 };
        n->p.radius = 0;
        n->p.font = 0;
    } else if (part_key == 0) {
        kui__take_style(ui, index, p);  /* a part's style is its template's */
    }
    return index;
}

static int32_t add_node(struct kui_ui *ui, enum kui_kind kind, const struct kui_props *p)
{
    return add_node_at(ui, kind, p, KUI_NONE, 0);
}

void kui_open(kui_ui *ui, enum kui_kind kind, const struct kui_props *p)
{
    if (kind == KUI_LAYER) {
        kui_layer_open(ui, p);
        return;
    }
    if (kind != KUI_ROW && kind != KUI_COLUMN && kind != KUI_STACK && kind != KUI_GRID &&
        kind != KUI_SCROLL && kind != KUI_LIST && kind != KUI_ITEM && kind != KUI_CELL &&
        kind != KUI_CALENDAR && kind != KUI_SHAREBAR && kind != KUI_SHARE) {
        fail(ui, -EINVAL);
        ui->skipped_depth++;            /* its close must still match */
        return;
    }
    if (ui->skipped_depth > 0 || ui->open_depth >= KUI_MAX_DEPTH) {
        if (ui->skipped_depth == 0)
            fail(ui, -E2BIG);
        ui->skipped_depth++;
        return;
    }
    int32_t index = add_node(ui, kind, p);
    if (index == KUI_NONE) {
        ui->skipped_depth++;
        return;
    }
    ui->open[++ui->open_depth] = index;
    struct kui_node *n = &ui->nodes[index];
    if (kind == KUI_ITEM && n->p.level > 0) {   /* a tree's indent: 18 points a level */
        uint32_t left = n->p.pad.left + 18u * n->p.level;
        n->p.pad.left = (uint16_t)(left > 4000 ? 4000 : left);
    }
    if (kind == KUI_LIST || kind == KUI_CALENDAR || kind == KUI_SHAREBAR)
        n->ring = KUI_NONE;             /* the chosen item shows where the keys are */
    if (kind == KUI_SHARE && n->parent != KUI_NONE &&
        ui->nodes[n->parent].kind == KUI_SHAREBAR)
        n->p.flags |= ui->nodes[n->parent].p.flags & KUI_DISABLED;  /* its bar's */
}

bool kui__layer_takes_input(const struct kui_node *layer)
{
    return layer->kind == KUI_LAYER && layer->p.variant != KUI_LAYER_TOOLTIP;
}

/* A pop-up that has the keyboard while it is up (and is closed by Esc
 * and by clicks elsewhere): not a tooltip, not a toast. */
static bool layer_takes_keys(const struct kui_node *layer)
{
    return kui__layer_takes_input(layer) && layer->p.variant != KUI_LAYER_TOAST;
}

void kui_layer_open(kui_ui *ui, const struct kui_props *p)
{
    if (ui->skipped_depth > 0 || ui->open_depth >= KUI_MAX_DEPTH ||
        ui->layer_count == KUI_MAX_LAYERS) {
        if (ui->skipped_depth == 0)
            fail(ui, -E2BIG);
        ui->skipped_depth++;
        return;
    }
    /* a layer's parent is the window, wherever it is described */
    int32_t index = add_node_at(ui, KUI_LAYER, p, 0, 0);
    if (index == KUI_NONE) {
        ui->skipped_depth++;
        return;
    }
    struct kui_node *n = &ui->nodes[index];
    if (n->p.variant > KUI_LAYER_TOAST)
        n->p.variant = KUI_LAYER_MENU;
    if (n->p.variant == KUI_LAYER_DIALOG)
        n->p.placement = KUI_PLACE_CENTER;
    if (n->p.variant == KUI_LAYER_TOAST && n->p.placement != KUI_PLACE_AT)
        n->p.placement = KUI_PLACE_CORNER;
    /* the decided paddings, unless the program gave its own */
    if (n->p.pad.left == 0 && n->p.pad.top == 0 && n->p.pad.right == 0 && n->p.pad.bottom == 0)
        n->p.pad = n->p.variant == KUI_LAYER_DIALOG ? KUI_EDGES(22)
                 : n->p.variant == KUI_LAYER_TOOLTIP ? KUI_EDGES_XY(10, 6)
                 : n->p.variant == KUI_LAYER_TOAST || n->p.variant == KUI_LAYER_FLYOUT
                   ? KUI_EDGES(12)
                 : (struct kui_edges){ .left = 0, .top = 6, .right = 0, .bottom = 6 };
    if (n->p.variant == KUI_LAYER_DIALOG && n->p.gap == 0)
        n->p.gap = 12;
    if (n->p.variant == KUI_LAYER_FLYOUT && n->p.min_width == 0)
        n->p.min_width = 1;             /* its content's width, not a menu's 160 */
    if (n->p.variant == KUI_LAYER_TOAST) {
        if (n->p.min_width == 0)
            n->p.min_width = 300;
        if (n->p.max_width == 0)
            n->p.max_width = 360;
    }
    if (n->p.variant != KUI_LAYER_DIALOG && n->p.min_width == 0 &&
        n->p.variant != KUI_LAYER_TOOLTIP)
        n->p.min_width = 160;
    n->ring = KUI_NONE;
    n->subtree_end = 0;
    ui->layers[ui->layer_count++] = index;
    ui->open[++ui->open_depth] = index;
}

void kui_dialog_open(kui_ui *ui, const struct kui_props *p, const char *title)
{
    static const struct kui_props none = { .size = sizeof(struct kui_props) };
    struct kui_props q = p != NULL && p->size >= sizeof q ? *p : none;
    q.variant = KUI_LAYER_DIALOG;
    q.placement = KUI_PLACE_CENTER;
    uint32_t depth = ui->open_depth, skipped = ui->skipped_depth;
    kui_layer_open(ui, &q);
    if (ui->skipped_depth == skipped && ui->open_depth == depth + 1 && title != NULL)
        kui_text(ui, title, KUI_KEY("kui-title"), .font = KUI_FONT(KUI_F_SUBTITLE));
}

int32_t kui__item_h(const struct kui_ui *ui, const struct kui_node *list)
{
    if (list->p.item_height != 0)
        return kui__px(ui, list->p.item_height);
    return list->p.variant == KUI_LIST_TILES ? kui__px(ui, 100)
                                             : kui__px(ui, ui->theme.size[KUI_S_ROW_HEIGHT]);
}

/* From one item's top to the next one's: its height and the list's .gap
 * (TK4c: Disks' sidebar keeps 4 points between its disks). */
int32_t kui__item_step(const struct kui_ui *ui, const struct kui_node *list)
{
    return kui__item_h(ui, list) + kui__px(ui, list->p.gap);
}

int32_t kui__item_w(const struct kui_ui *ui, const struct kui_node *list)
{
    return kui__px(ui, list->p.item_width != 0 ? list->p.item_width : 104);
}

/* 1.1 (TK7): from one tile's left to the next one's - its width and the
 * list's .gap, across as down (Music's album tiles, 18 points apart). */
int32_t kui__tile_step(const struct kui_ui *ui, const struct kui_node *list)
{
    return kui__item_w(ui, list) + kui__px(ui, list->p.gap);
}

struct kui_range kui_list_open(kui_ui *ui, const struct kui_props *p)
{
    struct kui_range range = { 0, 0 };
    uint32_t depth = ui->open_depth, skipped = ui->skipped_depth;
    kui_open(ui, KUI_LIST, p);
    if (ui->skipped_depth != skipped || ui->open_depth != depth + 1)
        return range;                   /* left out (a limit): describe nothing */
    struct kui_node *n = &ui->nodes[ui->open[ui->open_depth]];
    /* where it was scrolled and how big it was, in the last frame (the
     * record table is still the last frame's while one is described) */
    const struct kui_record *was = table_find(&ui->records, n->id);
    int32_t view_w = was != NULL && was->view_w > 0 ? was->view_w : ui->width;
    int32_t view_h = was != NULL && was->view_h > 0 ? was->view_h : ui->height;
    int32_t scroll = was != NULL ? was->scroll_y : 0;
    int32_t ih = kui__item_step(ui, n), iw = kui__tile_step(ui, n);
    int32_t gap = kui__px(ui, n->p.gap);
    if (ih <= 0)
        return range;
    uint64_t cols = n->p.variant == KUI_LIST_TILES && iw > 0 && (view_w + gap) / iw > 1
                  ? (uint64_t)((view_w + gap) / iw) : 1;
    uint64_t first = (uint64_t)(scroll > 0 ? scroll : 0) / (uint64_t)ih * cols;
    uint64_t in_view = ((uint64_t)view_h / (uint64_t)ih + 2) * cols;
    if (first > n->p.count)
        first = n->p.count;
    if (in_view > n->p.count - first)
        in_view = n->p.count - first;
    if (in_view > ui->max_elements)     /* never more than a frame can hold */
        in_view = ui->max_elements;
    n->list_first = (uint32_t)first;
    range.first = (uint32_t)first;
    range.count = (uint32_t)in_view;
    return range;
}

void kui_close(kui_ui *ui)
{
    if (ui->skipped_depth > 0) {
        ui->skipped_depth--;
        return;
    }
    if (!ui->building || ui->open_depth == 0) {
        fail(ui, -EINVAL);
        return;
    }
    struct kui_node *closing = &ui->nodes[ui->open[ui->open_depth]];
    if (closing->kind == KUI_LAYER)
        closing->subtree_end = ui->node_count;
    ui->open_depth--;
}

static void leaf(struct kui_ui *ui, enum kui_kind kind, const struct kui_props *p,
                 const char *text, size_t length)
{
    int32_t index = add_node(ui, kind, p);
    if (index == KUI_NONE)
        return;
    struct kui_node *n = &ui->nodes[index];
    keep_text(ui, text, length, &n->text, &n->text_len);
}

void kui_text_n(kui_ui *ui, const struct kui_props *p, const char *text, size_t length)
{
    leaf(ui, KUI_TEXT, p, text, length);
}

/* Add the parts of control c's template under it (the parts' ids are the
 * control's mixed with their place in the template, so they stay the
 * same frame after frame). */
static void expand(struct kui_ui *ui, int32_t c)
{
    if (ui->nodes[c].p.template_id != 0 && ui->nodes[c].p.template_id > ui->template_count)
        fail(ui, -ENOENT);              /* drawn with the built-in one */
    const struct kui_template *t = kui__template_of(ui, c);
    if (t == NULL)
        return;
    int32_t under[KUI_TEMPLATE_PARTS + 1];
    under[0] = c;
    for (uint32_t k = 0; k < t->part_count; k++) {
        const struct kui_part *part = &t->parts[k];
        int32_t i = add_node_at(ui, (enum kui_kind)part->kind, &part->props, under[part->depth],
                                kui_key_n("kui-part", k));
        if (i == KUI_NONE)
            return;                     /* a limit: the frame says so */
        struct kui_node *n = &ui->nodes[i];
        n->owner = c;
        n->part = part;
        if (part->kind == KUI_TEXT && part->source == KUI_SRC_LABEL) {
            n->text = ui->nodes[c].text;
            n->text_len = ui->nodes[c].text_len;
        } else if (part->kind == KUI_TEXT && part->source == KUI_SRC_DETAIL) {
            n->text = ui->nodes[c].detail;
            n->text_len = ui->nodes[c].detail_len;
        } else if (part->kind == KUI_TEXT && part->source == KUI_SRC_TEXT) {
            keep_text(ui, part->text, strlen(part->text), &n->text, &n->text_len);
        }
        if (part->show & KUI_SHOW_MARK)
            n->p.mark = ui->nodes[c].p.mark;
        if (part->show & KUI_SHOW_IMAGE) {
            n->p.image = ui->nodes[c].p.image;
            n->p.image_version = ui->nodes[c].p.image_version;
        }
        if (part->flags & KUI_PART_RING)
            ui->nodes[c].ring = i;
        if (part->flags & KUI_PART_NO_RING) {   /* the template shows focus itself */
            ui->nodes[c].ring = KUI_NONE;
            ui->nodes[c].ring_forced = i;       /* ... but high contrast rings it */
        }
        under[part->depth + 1] = i;
    }
}

void kui_control_n(kui_ui *ui, enum kui_kind kind, const struct kui_props *p,
                   const char *label, size_t length)
{
    if (!kui__is_control((uint8_t)kind)) {
        fail(ui, -EINVAL);
        return;
    }
    int32_t index = add_node(ui, kind, p);
    if (index == KUI_NONE)
        return;
    struct kui_node *n = &ui->nodes[index];
    /* sizes some controls have unless the program gave one: a splitter
     * runs the length of its panes, an expander's header across */
    if (kind == KUI_SPLITTER && n->p.variant == KUI_SPLIT_ROWS && n->p.width.mode == KUI_SIZE_FIT)
        n->p.width = KUI_GROW;
    else if (kind == KUI_SPLITTER && n->p.height.mode == KUI_SIZE_FIT)
        n->p.height = KUI_GROW;
    if (kind == KUI_DISCLOSURE && n->p.variant == KUI_DISCLOSURE_HEADER &&
        n->p.width.mode == KUI_SIZE_FIT)
        n->p.width = KUI_GROW;
    keep_text(ui, label, length, &n->text, &n->text_len);
    if (kind == KUI_PASSWORD && n->text_len > 0) {
        /* note where the secret lies, to wipe it when this frame goes */
        uint32_t end = n->text + n->text_len;
        if (ui->secret_hi == 0 || n->text < ui->secret_lo)
            ui->secret_lo = n->text;
        if (end > ui->secret_hi)
            ui->secret_hi = end;
    }
    if ((kind == KUI_MENU_TITLE || kind == KUI_MENU_ITEM) && n->text_len > 0)
        n->text_len = kui__access(ui->text + n->text, n->text_len, &n->access, &n->access_at);
    expand(ui, index);
}

void kui_button_n(kui_ui *ui, const struct kui_props *p, const char *label, size_t length)
{
    kui_control_n(ui, KUI_BUTTON, p, label, length);
}

void kui_box_p(kui_ui *ui, const struct kui_props *p)
{
    leaf(ui, KUI_BOX, p, NULL, 0);
}

void kui_mark_p(kui_ui *ui, const struct kui_props *p)
{
    leaf(ui, KUI_MARK, p, NULL, 0);
}

void kui_image_p(kui_ui *ui, const struct kui_props *p)
{
    leaf(ui, KUI_IMAGE, p, NULL, 0);
}

void kui_infobar(kui_ui *ui, uint64_t key, enum kui_color_token status, const char *message,
                 uint32_t close_msg)
{
    if ((unsigned)status >= KUI_COLOR_COUNT) {
        fail(ui, -EINVAL);
        status = KUI_C_ACCENT;
    }
    /* the band: the status colour mixed into the window's, followed when
     * the theme changes (a setter, not a colour fixed now) */
    struct kui_setter band = KUI_SET(0, 0, KUI_PR_BACKGROUND, KUI_V_MIX,
                                     (uint32_t)status | (uint32_t)KUI_C_WINDOW << 8 | 0x40u << 16);
    kui_column(ui, .key = key, .width = KUI_GROW) {
        kui_separator(ui);
        kui_row(ui, KUI_KEY("band"), .width = KUI_GROW, .pad = KUI_EDGES_XY(12, 6), .gap = 8,
                .align_y = KUI_CENTER, .setters = &band, .setter_count = 1) {
            kui_text(ui, message, KUI_KEY("message"), .width = KUI_GROW, .flags = KUI_WRAP);
            if (close_msg != 0)
                kui_button(ui, "", KUI_KEY("close"), .variant = KUI_BUTTON_ICON,
                           .mark = KUI_MARK_CROSS, .name = "Close", .msg = close_msg);
        }
    }
}

/* ------------------------------------------ TK2f: containers, feedback -- */

static struct kui_props props_or_none(const struct kui_props *p)
{
    static const struct kui_props none = { .size = sizeof(struct kui_props) };
    return p != NULL && p->size >= sizeof none ? *p : none;
}

void kui_group_open(kui_ui *ui, const struct kui_props *p, const char *title)
{
    struct kui_props outer = props_or_none(p), card = { .size = sizeof card };
    outer.gap = 6;
    outer.pad = (struct kui_edges){ 0 };
    outer.background = (struct kui_color){ 0 };
    outer.border = (struct kui_color){ 0 };
    if (outer.name == NULL)
        outer.name = title;             /* the meaning tree's name for the box */
    kui_open(ui, KUI_COLUMN, &outer);
    /* the caption in capitals (ASCII letters; others as they are), cut at
     * a character's start if it is very long */
    char caps[128];
    size_t n = 0;
    for (; title != NULL && title[n] != '\0' && n < sizeof caps; n++)
        caps[n] = title[n] >= 'a' && title[n] <= 'z' ? (char)(title[n] - 'a' + 'A') : title[n];
    if (title != NULL && n == sizeof caps && title[n] != '\0')
        while (n > 0 && ((unsigned char)title[n] & 0xC0) == 0x80)
            n--;                        /* title[n] is the next character's start */
    kui_text_n(ui, KUI_P(KUI_KEY("kui-caption"), .font = KUI_FONT(KUI_F_CAPTION),
                         .color = KUI_TOKEN(KUI_C_TEXT_3), .pad = { .left = 2 }), caps, n);
    card.key = kui_key("kui-card");
    card.width = KUI_GROW;
    card.height = outer.height.mode == KUI_SIZE_GROW ? KUI_GROW : (struct kui_length){ 0 };
    card.background = KUI_TOKEN(KUI_C_CARD);
    card.border = KUI_TOKEN(KUI_C_CARD_BORDER);
    card.radius = 8;
    card.pad = KUI_EDGES(12);
    card.gap = p != NULL && p->size >= sizeof card ? p->gap : 0;
    kui_open(ui, KUI_COLUMN, &card);
}

void kui_group_close(kui_ui *ui)
{
    kui_close(ui);                      /* the card */
    kui_close(ui);                      /* the box */
}

bool kui_expander_open(kui_ui *ui, const struct kui_props *p, const char *label, bool open)
{
    struct kui_props outer = props_or_none(p);
    uint32_t msg = outer.msg;
    outer.msg = 0;
    outer.gap = 2;
    if (outer.name == NULL)
        outer.name = label;
    kui_open(ui, KUI_COLUMN, &outer);
    kui_control_n(ui, KUI_DISCLOSURE, KUI_P(KUI_KEY("kui-header"), .variant = KUI_DISCLOSURE_HEADER,
                                            .checked = open, .msg = msg,
                                            .flags = outer.flags & KUI_DISABLED),
                  label, kui__len(label));
    if (open)                           /* the content, under the label */
        kui_open(ui, KUI_COLUMN, KUI_P(KUI_KEY("kui-body"), .width = KUI_GROW,
                                       .pad = { .left = 24, .top = 4, .bottom = 4 },
                                       .gap = p != NULL && p->size >= sizeof outer ? p->gap : 0));
    return open;
}

void kui_expander_close(kui_ui *ui, bool open)
{
    if (open)
        kui_close(ui);                  /* the content */
    kui_close(ui);
}

#define KUI_MAX_CRUMBS 64

void kui_breadcrumb(kui_ui *ui, uint64_t key, const char *const *crumbs, uint32_t count,
                    uint32_t msg, uint32_t edit_msg)
{
    if (count > KUI_MAX_CRUMBS || (crumbs == NULL && count > 0)) {
        fail(ui, -E2BIG);
        count = crumbs == NULL ? 0 : KUI_MAX_CRUMBS;
    }
    kui_row(ui, .key = key, .width = KUI_GROW, .align_y = KUI_CENTER, .name = "Path") {
        for (uint32_t i = 0; i < count; i++) {
            if (i > 0)
                kui_mark(ui, KUI_KEY_N("kui-chevron", i), .width = KUI_FIXED(14),
                         .height = KUI_FIXED(12), .mark = KUI_MARK_CHEVRON_RIGHT,
                         .color = KUI_TOKEN(KUI_C_TEXT_3));
            const char *c = crumbs[i] != NULL ? crumbs[i] : "";
            kui_control_n(ui, KUI_CRUMB, KUI_P(KUI_KEY_N("kui-crumb", i), .value = (int32_t)i,
                                               .checked = i + 1 == count, .msg = msg),
                          c, kui__len(c));
        }
        if (edit_msg != 0)
            kui_control_n(ui, KUI_CRUMB, KUI_P(KUI_KEY("kui-edit"), .variant = KUI_CRUMB_EDIT,
                                               .width = KUI_GROW, .msg = edit_msg,
                                               .name = "Type a path",
                                               .shortcut = KUI_SHORTCUT(KUI_MOD_CTRL, 'l')),
                          NULL, 0);
    }
}

void kui_empty_p(kui_ui *ui, const struct kui_props *p, const char *title, const char *hint)
{
    struct kui_props q = props_or_none(p);
    const struct gfx_surface *image = q.image;
    uint8_t mark = q.mark;
    struct kui_props page = { .size = sizeof page, .key = q.key, .name = q.name,
                              .width = KUI_GROW, .height = KUI_GROW, .align_x = KUI_CENTER };
    kui_open(ui, KUI_COLUMN, &page);
    /* a third of the way down: room above and twice that below */
    kui_box(ui, KUI_KEY("kui-above"), .height = KUI_GROW_BY(1), .width = KUI_FIXED(1));
    kui_column(ui, KUI_KEY("kui-note"), .width = KUI_GROW, .align_x = KUI_CENTER, .gap = 6,
               .pad = { .left = 20, .right = 20 }) {
        if (image != NULL)
            kui_image(ui, KUI_KEY("kui-sign"), .image = image, .image_version = q.image_version,
                      .width = KUI_FIXED(56), .height = KUI_FIXED(56));
        else if (mark != KUI_MARK_NONE)
            kui_mark(ui, KUI_KEY("kui-sign"), .mark = mark, .width = KUI_FIXED(56),
                     .height = KUI_FIXED(56), .color = KUI_TOKEN(KUI_C_EMPTY_GLYPH));
        kui_box(ui, KUI_KEY("kui-gap"), .height = KUI_FIXED(8), .width = KUI_FIXED(1));
        kui_text(ui, title, KUI_KEY("kui-title"), .font = KUI_FONT(KUI_F_SUBTITLE),
                 .color = KUI_TOKEN(KUI_C_TEXT_2), .text_align = KUI_CENTER,
                 .width = KUI_GROW, .flags = KUI_WRAP);
        if (hint != NULL && hint[0] != '\0')
            kui_text(ui, hint, KUI_KEY("kui-hint"), .color = KUI_TOKEN(KUI_C_TEXT_3),
                     .text_align = KUI_CENTER, .width = KUI_GROW, .flags = KUI_WRAP);
    }
    kui_box(ui, KUI_KEY("kui-below"), .height = KUI_GROW_BY(2), .width = KUI_FIXED(1));
    kui_close(ui);
}

void kui_toast_p(kui_ui *ui, const struct kui_props *p, const char *title, const char *body,
                 const char *time)
{
    struct kui_props q = props_or_none(p);
    const struct gfx_surface *image = q.image;
    uint8_t mark = q.mark;
    q.variant = KUI_LAYER_TOAST;
    q.image = NULL;
    q.mark = KUI_MARK_NONE;
    if (q.name == NULL)
        q.name = title;
    uint32_t depth = ui->open_depth, skipped = ui->skipped_depth;
    kui_layer_open(ui, &q);
    if (ui->skipped_depth != skipped || ui->open_depth != depth + 1)
        goto out;                       /* not opened: the failure is counted */
    kui_row(ui, KUI_KEY("kui-toast"), .width = KUI_GROW, .gap = 10) {
        if (image != NULL)
            kui_image(ui, KUI_KEY("kui-sign"), .image = image, .image_version = q.image_version,
                      .width = KUI_FIXED(32), .height = KUI_FIXED(32));
        else if (mark != KUI_MARK_NONE)
            kui_mark(ui, KUI_KEY("kui-sign"), .mark = mark, .width = KUI_FIXED(20),
                     .height = KUI_FIXED(20), .color = KUI_TOKEN(KUI_C_ACCENT));
        kui_column(ui, KUI_KEY("kui-words"), .width = KUI_GROW, .gap = 3) {
            kui_row(ui, KUI_KEY("kui-head"), .width = KUI_GROW, .gap = 8) {
                kui_text(ui, title, KUI_KEY("kui-title"), .font = KUI_FONT(KUI_F_STRONG),
                         .width = KUI_GROW);
                if (time != NULL && time[0] != '\0')
                    kui_text(ui, time, KUI_KEY("kui-time"), .font = KUI_FONT(KUI_F_CAPTION),
                             .color = KUI_TOKEN(KUI_C_TEXT_3));
            }
            if (body != NULL && body[0] != '\0')
                kui_text(ui, body, KUI_KEY("kui-body"), .color = KUI_TOKEN(KUI_C_TEXT_2),
                         .width = KUI_GROW, .flags = KUI_WRAP);
        }
    }
out:
    kui_close(ui);
}

/* ---------------------------------------------- TK2g: choosing values -- */

void kui_calendar(kui_ui *ui, uint64_t key, const struct kui_month *month, uint32_t msg,
                  uint32_t month_msg)
{
    if (month == NULL || month->size < sizeof *month || month->year < 1 ||
        month->year > 9999 || month->month < 1 || month->month > 12) {
        fail(ui, -EINVAL);
        return;
    }
    static const char *const names[12] = {
        "January", "February", "March", "April", "May", "June", "July", "August",
        "September", "October", "November", "December",
    };
    static const char *const initials[7] = { "Mo", "Tu", "We", "Th", "Fr", "Sa", "Su" };
    int32_t first = month->year * 10000 + month->month * 100 + 1;
    int32_t chosen = kui_date_valid(month->chosen) ? month->chosen : 0;
    /* six weeks from the Monday on or before the 1st: the same size every
     * month (none before 0001-01-01: the grid then starts on the 1st) */
    int32_t start = kui_date_add_days(first, -kui__weekday(first));
    if (start == 0)
        start = first;
    kui_column(ui, .key = key, .gap = 4, .name = "Calendar") {
        kui_row(ui, KUI_KEY("kui-head"), .width = KUI_GROW, .align_y = KUI_CENTER,
                .pad = { .left = 6 }) {
            kui_textf(ui, KUI_P(KUI_KEY("kui-title"), .font = KUI_FONT(KUI_F_STRONG),
                                .width = KUI_GROW), "%s %d", names[month->month - 1],
                      (int)month->year);
            if (month_msg != 0) {
                kui_button(ui, "", KUI_KEY("kui-prev"), .variant = KUI_BUTTON_ICON,
                           .mark = KUI_MARK_CHEVRON_LEFT, .name = "Previous month",
                           .msg = month_msg, .value = -1);
                kui_button(ui, "", KUI_KEY("kui-next"), .variant = KUI_BUTTON_ICON,
                           .mark = KUI_MARK_CHEVRON_RIGHT, .name = "Next month",
                           .msg = month_msg, .value = 1);
            }
        }
        kui_row(ui, KUI_KEY("kui-weekdays")) {
            for (int i = 0; i < 7; i++)
                kui_text(ui, initials[i], KUI_KEY_N("kui-wd", (uint64_t)i),
                         .width = KUI_FIXED(38), .text_align = KUI_CENTER,
                         .font = KUI_FONT(KUI_F_CAPTION),
                         .color = KUI_TOKEN(i >= 5 ? KUI_C_TEXT_3 : KUI_C_TEXT_2));
        }
        kui_open(ui, KUI_CALENDAR, KUI_P(KUI_KEY("kui-days"), .value = chosen, .min = first,
                                         .msg = msg, .name = "Days"));
        for (int i = 0, d = start; i < 42 && d != 0; i++, d = kui_date_add_days(d, 1)) {
            uint8_t bits = 0;
            bool inside = d / 100 == first / 100;
            if (d == month->today)
                bits |= KUI_DAY_TODAY;
            if (!inside)
                bits |= KUI_DAY_OUTSIDE;
            if (inside && (month->marked >> (d % 100 - 1) & 1u))
                bits |= KUI_DAY_MARKED;
            if (i % 7 >= 5)
                bits |= KUI_DAY_WEEKEND;
            char number[4], name[11];
            snprintf(number, sizeof number, "%d", (int)(d % 100));
            kui_date_format(d, name);
            kui_control_n(ui, KUI_DAY, KUI_P(KUI_KEY_N("kui-day", (uint64_t)d), .value = d,
                                             .checked = d == chosen, .variant = bits,
                                             .name = name),
                          number, strlen(number));
        }
        kui_close(ui);
    }
}

kui_id kui_date_picker_p(kui_ui *ui, const struct kui_props *p, const char *text,
                         uint32_t open_msg)
{
    struct kui_props q = props_or_none(p);
    struct kui_props row = { .size = sizeof row, .key = q.key, .gap = 4,
                             .align_y = KUI_CENTER, .name = q.name != NULL ? q.name : "Date" };
    kui_open(ui, KUI_ROW, &row);
    kui_id id = 0;
    if (ui->skipped_depth == 0 && ui->open_depth > 0)
        id = ui->nodes[ui->open[ui->open_depth]].id;
    kui_control_n(ui, KUI_FIELD, KUI_P(KUI_KEY("kui-date"), .width = KUI_FIXED(130),
                                       .max_length = 10, .placeholder = "YYYY-MM-DD",
                                       .msg = q.msg, .name = row.name,
                                       .flags = q.flags & KUI_DISABLED),
                  text, kui__len(text));
    kui_button(ui, "", KUI_KEY("kui-open"), .variant = KUI_BUTTON_ICON, .mark = KUI_MARK_CALENDAR,
               .name = "Choose a date", .msg = open_msg, .flags = q.flags & KUI_DISABLED);
    kui_close(ui);
    return id;
}

#define KUI_MAX_SWATCHES 64

void kui_colours(kui_ui *ui, uint64_t key, const uint32_t *colours, uint32_t count,
                 int32_t chosen, uint32_t msg, uint32_t more_msg)
{
    if (count > KUI_MAX_SWATCHES || (colours == NULL && count > 0)) {
        fail(ui, -E2BIG);
        count = colours == NULL ? 0 : KUI_MAX_SWATCHES;
    }
    kui_row(ui, .key = key, .gap = 2, .align_y = KUI_CENTER, .name = "Colours") {
        for (uint32_t i = 0; i < count; i++) {
            char name[10];
            snprintf(name, sizeof name, "#%06X", (unsigned)(colours[i] & 0xFFFFFFu));
            kui_control_n(ui, KUI_SWATCH, KUI_P(KUI_KEY_N("kui-swatch", i), .value = (int32_t)i,
                                                .checked = (int32_t)i == chosen,
                                                .background = KUI_ARGB(colours[i]), .msg = msg,
                                                .name = name), NULL, 0);
        }
        if (more_msg != 0) {
            kui_box(ui, KUI_KEY("kui-gap"), .width = KUI_FIXED(6));
            kui_link(ui, "More colours...", KUI_KEY("kui-more"), .msg = more_msg);
        }
    }
}

void kui_text_z(kui_ui *ui, const struct kui_props *p, const char *text)
{
    leaf(ui, KUI_TEXT, p, text, text != NULL ? strlen(text) : 0);
}

void kui_button_z(kui_ui *ui, const struct kui_props *p, const char *label)
{
    kui_control_n(ui, KUI_BUTTON, p, label, label != NULL ? strlen(label) : 0);
}

void kui_command_p(kui_ui *ui, const struct kui_props *p)
{
    struct kui_props q = p != NULL && p->size >= sizeof q ? *p
                                                          : (struct kui_props){ .size = sizeof q };
    q.width = q.height = KUI_FIXED(0);  /* no room, no look */
    leaf(ui, KUI_COMMAND, &q, NULL, 0);
}

void kui_custom_p(kui_ui *ui, const struct kui_props *p)
{
    leaf(ui, KUI_CUSTOM, p, NULL, 0);
}

void kui_textf(kui_ui *ui, const struct kui_props *p, const char *format, ...)
{
    char line[1024];
    va_list args;
    va_start(args, format);
    vsnprintf(line, sizeof line, format, args);
    va_end(args);
    leaf(ui, KUI_TEXT, p, line, strlen(line));
}

/* ------------------------------------------------------------ the diff -- */

/* A custom element that says which parts changed (kui_props.changed):
 * if nothing but its painter's version differs from what was drawn, only
 * those parts are damaged (true); else false, and the caller damages it
 * all. The look is worked out again with the old version: the same hash
 * means nothing else changed. */
static bool only_parts(struct kui_ui *ui, int32_t i, const struct kui_record *r,
                       struct gfx_rect shown)
{
    struct kui_node *n = &ui->nodes[i];
    if (n->kind != KUI_CUSTOM || n->changed_count == 0 ||
        memcmp(&shown, &r->shown, sizeof shown) != 0)
        return false;
    uint64_t version = n->painter.version;
    n->painter.version = r->version;
    bool same = kui__look(ui, i) == r->look;
    n->painter.version = version;
    if (!same)
        return false;
    for (uint32_t k = 0; k < n->changed_count; k++) {
        struct gfx_rect part = ui->changed[n->changed + k];
        part.x += n->r.x;
        part.y += n->r.y;
        part = gfx_rect_intersect(part, shown);
        if (part.w > 0 && part.h > 0)
            gfx_damage_add(&ui->damage, part);
    }
    return true;
}

/* One node against what was drawn (diff's step); returns what it shows. */
static struct gfx_rect diff_one(struct kui_ui *ui, int32_t i)
{
    struct gfx_damage *d = &ui->damage;
    struct kui_node *n = &ui->nodes[i];
    struct kui_record *r = kui__record(ui, n);
    uint64_t look = kui__look(ui, i);
    struct gfx_rect shown = kui__shown(ui, i);
    if (r->fresh) {
        gfx_damage_add(d, shown);
    } else if (look != r->look || memcmp(&shown, &r->shown, sizeof shown) != 0) {
        if (!only_parts(ui, i, r, shown)) {
            gfx_damage_add(d, r->shown);
            gfx_damage_add(d, shown);
        }
    }
    r->fresh = false;
    r->look = look;
    r->version = n->painter.version;
    r->shown = shown;
    return shown;
}

/* A control and its template's parts (the tick: a spinner's arc). */
static void diff_parts(struct kui_ui *ui, int32_t c)
{
    (void)diff_one(ui, c);
    for (int32_t i = c + 1; i < (int32_t)ui->node_count && ui->nodes[i].owner == c; i++)
        (void)diff_one(ui, i);
}

/* Compare every node with what was drawn and damage what differs; then
 * remember what is drawn now. `old` is the last frame's table (its
 * unmatched records went away), or NULL when only state changed. */
static void diff(struct kui_ui *ui, struct kui_table *old)
{
    struct gfx_damage *d = &ui->damage;
    gfx_damage_init(d, gfx_rect_make(0, 0, ui->width, ui->height));
    kui__ground_pass(ui);               /* nothing changes in the loop */
    for (uint32_t i = 0; i < ui->node_count; i++)
        (void)diff_one(ui, (int32_t)i);
    ui->ink = KUI__INK_SHOWN;           /* what each shows is known; its ink
                                           is found if painting needs it */
    kui__ground_pass_end(ui);
    if (old != NULL)
        for (uint32_t i = 0; i < old->capacity; i++)
            if (old->slots[i].id != 0 && !old->slots[i].matched)
                gfx_damage_add(d, old->slots[i].shown);
}

/* The same diff, adding to damage already collected (input between
 * frames: the damage of the last frame may not be painted yet). */
static void diff_more(struct kui_ui *ui);

/* Something changed how the last frame looks outside an event (an
 * action): keep the caret in view and collect what to redraw. */
void kui__changed(struct kui_ui *ui)
{
    kui__edit_scroll(ui);
    diff_more(ui);
}

static void diff_more(struct kui_ui *ui)
{
    struct gfx_damage before = ui->damage;
    diff(ui, NULL);
    for (uint32_t i = 0; i < before.count; i++)
        gfx_damage_add(&ui->damage, before.rects[i]);
}

/* The tooltip of the element under the resting pointer (TK3c): the
 * toolkit's own layer, added after the program's frame, in the decided
 * look (DEFAULT_LOOK: the text bold, the shortcut under it in the
 * second grey), placed below the element. */
static void add_tooltip(struct kui_ui *ui)
{
    int32_t t = KUI_NONE;
    for (uint32_t i = 0; i < ui->node_count && t == KUI_NONE; i++)
        if (ui->nodes[i].id == ui->tip_shown && ui->nodes[i].tooltip_len > 0)
            t = (int32_t)i;
    if (t == KUI_NONE) {
        ui->tip_shown = 0;              /* it went */
        return;
    }
    char text[513], keys[32];
    uint32_t length = ui->nodes[t].tooltip_len;     /* copied: the frame's text may move */
    memcpy(text, ui->text + ui->nodes[t].tooltip, length);
    size_t keys_length = kui_shortcut_name(ui->nodes[t].p.shortcut, keys, sizeof keys);
    kui_id anchor = ui->tip_shown;
    kui_layer_open(ui, KUI_P(KUI_KEY("kui-tooltip"), .variant = KUI_LAYER_TOOLTIP,
                             .anchor = anchor));
    kui_text_n(ui, KUI_P(KUI_KEY("kui-tip"), .font = KUI_FONT(KUI_F_STRONG)), text, length);
    if (keys_length > 0)
        kui_text_n(ui, KUI_P(KUI_KEY("kui-keys"), .color = KUI_TOKEN(KUI_C_TEXT_2)), keys,
                   keys_length);
    kui_close(ui);
}

int kui_end(kui_ui *ui)
{
    if (!ui->building) {
        fail(ui, -EINVAL);
        return ui->error;
    }
    free_spent(ui);                     /* the taken messages' texts' time is up */
    if (ui->skipped_depth > 0 || ui->open_depth > 0 || ui->element_depth > 0)
        fail(ui, -EINVAL);              /* an open without its close */
    else if (ui->tip_shown != 0)
        add_tooltip(ui);
    for (uint32_t k = 0; k < ui->layer_count; k++)     /* layers left open end here */
        if (ui->nodes[ui->layers[k]].subtree_end == 0)
            ui->nodes[ui->layers[k]].subtree_end = ui->node_count;
    ui->building = false;
    ui->skipped_depth = 0;
    ui->open_depth = 0;
    ui->element_depth = 0;

    /* the new records: this frame's ids, with the old state carried over */
    struct kui_table swap = ui->old_records;
    ui->old_records = ui->records;
    ui->records = swap;
    if (table_reserve(&ui->records, ui->node_count) < 0) {
        /* no memory for records: keep the old table, draw everything */
        swap = ui->records;
        ui->records = ui->old_records;
        ui->old_records = swap;
        fail(ui, -ENOMEM);
        ui->node_count = 0;
        ui->ended = false;
        ui->everything = true;
        return ui->error;
    }
    for (uint32_t i = 0; i < ui->node_count; i++) {
        struct kui_node *n = &ui->nodes[i];
        struct kui_record *r = table_add(&ui->records, n->id);
        while (r == NULL) {
            /* the id twice: a program bug. Tell, and give this one a new
             * id so its state is its own and drawing still works. */
            fail(ui, -EEXIST);
            n->id = kui_child_id(n->id, POSITIONAL_TAG);
            r = table_add(&ui->records, n->id);
        }
        r->node = (int32_t)i;
        n->record = (uint32_t)(r - ui->records.slots);
        struct kui_record *was = table_find(&ui->old_records, n->id);
        if (was != NULL) {
            was->matched = true;
            r->scroll_y = was->scroll_y;
            r->anchor = was->anchor;
            r->shown = was->shown;
            r->look = was->look;
            r->version = was->version;
            r->sized_w = was->sized_w;
            r->sized_h = was->sized_h;
            r->edit = was->edit;        /* moved, not shared */
            was->edit = NULL;
            r->fresh = false;
        } else {
            r->fresh = true;
            r->sized_w = r->sized_h = -1;
        }
    }
    ui->ended = true;
    kui__edit_sync(ui);
    kui__layout(ui);
    tell_sizes(ui);
    lists_short(ui);
    kui__edit_scroll(ui);

    /* a list of several at once: the focus ring is round its current item */
    for (uint32_t i = 0; i < ui->node_count; i++) {
        struct kui_node *l = &ui->nodes[i];
        if (l->kind != KUI_LIST || !(l->p.flags & KUI_MULTI))
            continue;
        l->ring = KUI_NONE;
        for (int32_t c = l->first; c != KUI_NONE; c = ui->nodes[c].next)
            if (ui->nodes[c].kind == KUI_ITEM && ui->nodes[c].p.value == l->p.value)
                l->ring = c;
    }

    /* state that points at elements that went away */
    if (node_of(ui, ui->tip_over) == KUI_NONE)
        ui->tip_over = ui->tip_shown = 0;
    if (node_of(ui, ui->menu_hover) == KUI_NONE)
        ui->menu_hover = 0;
    if (node_of(ui, ui->hot) == KUI_NONE)
        ui->hot = 0;
    if (node_of(ui, ui->pressed) == KUI_NONE)
        ui->pressed = 0;
    if (ui->bar_node != 0 && node_of(ui, ui->bar_node) == KUI_NONE) {
        ui->bar_node = 0;               /* its container went: a drag ends */
        memset(&ui->bar, 0, sizeof ui->bar);
    }
    int32_t focused = node_of(ui, ui->focus);
    if (focused == KUI_NONE || !kui__focusable(&ui->nodes[focused])) {
        /* the pop-up that had the keyboard went: back where it came from */
        int32_t back = node_of(ui, ui->return_focus);
        ui->focus = back != KUI_NONE && kui__focusable(&ui->nodes[back]) &&
                    ui->nodes[back].in_layer == KUI_NONE ? ui->return_focus : 0;
        if (ui->focus != 0)
            ui->return_focus = 0;
        focused = node_of(ui, ui->focus);
    }
    /* a pop-up that is new (or a dialog the keys are outside of) takes the
     * keyboard: a drop-down's list on its chosen row, anything else on its
     * first item (a menu's ticked item is not where the keys start) */
    int32_t top = top_layer(ui);
    if (top != KUI_NONE && !within(ui, focused, top) &&
        (ui->records.slots[ui->nodes[top].record].fresh ||
         ui->nodes[top].p.variant == KUI_LAYER_DIALOG)) {
        int32_t first = KUI_NONE, chosen = KUI_NONE;
        for (uint32_t i = (uint32_t)top; i < ui->nodes[top].subtree_end; i++) {
            const struct kui_node *n = &ui->nodes[i];
            if (n->in_layer != top || !kui__focusable(n))
                continue;
            if (first == KUI_NONE)
                first = (int32_t)i;
            if (chosen == KUI_NONE && ui->nodes[top].p.variant == KUI_LAYER_FLYOUT &&
                (n->kind == KUI_CALENDAR || n->kind == KUI_LIST))
                chosen = (int32_t)i;
            if (chosen == KUI_NONE && ui->nodes[top].p.variant == KUI_LAYER_LIST &&
                kui__checkable(n->kind) && n->p.checked)
                chosen = (int32_t)i;
        }
        int32_t to = chosen != KUI_NONE ? chosen : first;
        if (to != KUI_NONE) {
            if (focused != KUI_NONE && ui->nodes[focused].in_layer == KUI_NONE)
                ui->return_focus = ui->focus;
            ui->focus = ui->nodes[to].id;
        }
    }

    /* 1.1: the list item a program asked to bring into sight */
    ui->revealed = false;
    if (ui->reveal_list != 0) {
        int32_t l = node_of(ui, ui->reveal_list);
        if (l != KUI_NONE && ui->nodes[l].kind == KUI_LIST &&
            ui->reveal_index < ui->nodes[l].p.count) {
            bool before = ui->rebuild;
            ui->revealed = list_reveal(ui, l, ui->reveal_index);
            ui->rebuild = before;       /* not an event's scroll */
        }
        ui->reveal_list = 0;
    }

    /* 1.1: the element a program asked to give the keyboard to, once it
     * is there - and not past a pop-up that has the keyboard */
    if (ui->focus_soon != 0) {
        int32_t soon = node_of(ui, ui->focus_soon);
        if (soon != KUI_NONE && (top == KUI_NONE || within(ui, soon, top))) {
            if (kui__focusable(&ui->nodes[soon]) && ui->focus != ui->focus_soon) {
                if (ui->focus != 0)
                    kui__edit_leave(ui, ui->focus);
                ui->focus = ui->focus_soon;
                ui->focus_visible = true;
            }
            ui->focus_soon = 0;
        }
    }

    /* audit 15 (F5): the spinners, so the tick needn't look at every node */
    ui->spinner_count = 0;
    ui->spin_many = false;
    for (uint32_t i = 0; i < ui->node_count; i++) {
        if (ui->nodes[i].kind != KUI_SPINNER)
            continue;
        if (ui->spinner_count == KUI__SPINNERS) {
            ui->spin_many = true;
            break;
        }
        ui->spinners[ui->spinner_count++] = (int32_t)i;
    }

    struct gfx_damage unpainted = ui->damage;
    diff(ui, &ui->old_records);
    /* the editing state of elements that went away: wiped and freed */
    for (uint32_t i = 0; i < ui->old_records.capacity; i++) {
        kui__edit_free(ui->old_records.slots[i].edit);
        ui->old_records.slots[i].edit = NULL;
    }
    for (uint32_t i = 0; i < unpainted.count; i++)
        gfx_damage_add(&ui->damage, unpainted.rects[i]);
    if (ui->everything)
        gfx_damage_all(&ui->damage);
    return ui->error;
}

/* ------------------------------------------------------------ drawing -- */

const struct gfx_damage *kui_damage(const kui_ui *ui)
{
    return &ui->damage;
}

/* Audit 15 (F6): each node's ink - where it and its subtree may paint:
 * its area as the diff kept it (kui__shown) and its box inside its clip (a
 * container's face, scroll bar, grid lines) - taken into its parent's,
 * children after their parents in the array; so painting a damaged spot
 * can pass over a whole subtree away from it (paint.c paint_node). */
static void find_ink(struct kui_ui *ui)
{
    for (uint32_t i = 0; i < ui->node_count; i++) {
        struct kui_node *n = &ui->nodes[i];
        n->ink = gfx_rect_union(kui__record(ui, n)->shown, n->vis);
    }
    for (uint32_t i = ui->node_count; i-- > 1;) {
        int32_t p = ui->nodes[i].parent;
        if (p < 0)
            continue;                   /* (a layer may have none) */
        if ((uint32_t)p >= i)
            return;                     /* not in order: no ink, every node visited */
        ui->nodes[p].ink = gfx_rect_union(ui->nodes[p].ink, ui->nodes[i].ink);
    }
    ui->ink = KUI__INK_READY;
}

void kui_paint(kui_ui *ui, struct gfx_surface *s, bool all)
{
    if (!ui->ended)
        return;
    if (all || ui->everything)
        gfx_damage_all(&ui->damage);
    else if (ui->damage.count >= 2 && ui->ink == KUI__INK_SHOWN)
        find_ink(ui);                   /* audit 15 (F6): spots, each a pass */
    for (uint32_t i = 0; i < ui->damage.count; i++)
        kui__paint_area(ui, s, ui->damage.rects[i]);
    gfx_damage_clear(&ui->damage);
    ui->everything = false;
}

/* --------------------------------------------------------------- input -- */

/* The topmost element under (x, y): the last in the tree's order whose
 * visible area holds the point (later siblings are drawn over earlier). */
static int32_t topmost_at(const struct kui_ui *ui, int32_t x, int32_t y)
{
    /* layers first, the last on top; a dialog takes every point (modal);
     * a tooltip takes none */
    for (int32_t k = (int32_t)ui->layer_count - 1; k >= 0; k--) {
        int32_t l = ui->layers[k];
        const struct kui_node *layer = &ui->nodes[l];
        if (!kui__layer_takes_input(layer))
            continue;
        bool modal = layer->p.variant == KUI_LAYER_DIALOG;
        if (!modal && !gfx_rect_contains(layer->vis, x, y))
            continue;
        for (int32_t i = (int32_t)layer->subtree_end - 1; i >= l; i--)
            if (ui->nodes[i].in_layer == l && gfx_rect_contains(ui->nodes[i].vis, x, y))
                return i;
        return modal ? l : KUI_NONE;
    }
    for (int32_t i = (int32_t)ui->node_count - 1; i >= 0; i--)
        if (ui->nodes[i].in_layer == KUI_NONE && gfx_rect_contains(ui->nodes[i].vis, x, y))
            return i;
    return KUI_NONE;
}

/* The topmost layer that has the keyboard, or KUI_NONE. */
static int32_t top_layer(const struct kui_ui *ui)
{
    for (int32_t k = (int32_t)ui->layer_count - 1; k >= 0; k--)
        if (layer_takes_keys(&ui->nodes[ui->layers[k]]))
            return ui->layers[k];
    return KUI_NONE;
}

int32_t kui__raw_keys_node(const struct kui_ui *ui)
{
    if (!ui->ended || ui->focus == 0)
        return KUI_NONE;
    int32_t i = node_of(ui, ui->focus);
    if (i == KUI_NONE)
        return KUI_NONE;
    const struct kui_node *n = &ui->nodes[i];
    if (n->kind != KUI_CUSTOM || !(n->p.flags & KUI_RAW_KEYS) || !(n->p.flags & KUI_FOCUSABLE) ||
        (n->p.flags & KUI_DISABLED) || n->p.msg == 0)
        return KUI_NONE;
    /* a menu, a dialog or another layer with the keys: kui's, not raw */
    int32_t top = top_layer(ui);
    if (top != KUI_NONE && n->in_layer != top)
        return KUI_NONE;
    return i;
}

/* Ask the program to close layer l (KUI_WHAT_CLOSE with its .msg). */
static void layer_close(struct kui_ui *ui, int32_t l)
{
    const struct kui_node *n = &ui->nodes[l];
    if (n->p.msg == 0)
        return;
    struct kui_msg m = { .size = sizeof m, .msg = n->p.msg, .element = n->id,
                         .source = KUI_SOURCE_PERSON, .what = KUI_WHAT_CLOSE };
    post(ui, &m);
}

/* A press at (x, y): pop-ups it misses are asked to close - all those
 * above the one it lands in (submenus), or every one if it lands in none
 * (then the press goes no further: true). A dialog is never closed so. */
static bool dismiss_at(struct kui_ui *ui, int32_t x, int32_t y)
{
    int32_t hit = KUI_NONE;                 /* the highest pop-up holding the point */
    for (int32_t k = (int32_t)ui->layer_count - 1; k >= 0 && hit == KUI_NONE; k--) {
        const struct kui_node *n = &ui->nodes[ui->layers[k]];
        if (layer_takes_keys(n) && (n->p.variant == KUI_LAYER_DIALOG ||
                                    gfx_rect_contains(n->vis, x, y)))
            hit = k;
    }
    bool any = false;
    for (int32_t k = (int32_t)ui->layer_count - 1; k > hit; k--) {
        const struct kui_node *n = &ui->nodes[ui->layers[k]];
        if (layer_takes_keys(n) && n->p.variant != KUI_LAYER_DIALOG) {
            layer_close(ui, ui->layers[k]);
            any = true;
        }
    }
    return any && hit == KUI_NONE;
}

/* Is node i inside layer l (or l itself)? */
static bool within(const struct kui_ui *ui, int32_t i, int32_t l)
{
    return i != KUI_NONE && (i == l || ui->nodes[i].in_layer == l);
}

/* The element that takes the pointer at (x, y): the topmost element, or
 * its nearest ancestor that takes input. */
static int32_t target_at(const struct kui_ui *ui, int32_t x, int32_t y)
{
    for (int32_t i = topmost_at(ui, x, y); i != KUI_NONE; i = ui->nodes[i].parent) {
        const struct kui_node *n = &ui->nodes[i];
        if (kui__interactive(n))
            return i;
        /* 1.1: a KUI_DRAG_ITEMS list takes the pointer in its empty room */
        if (n->kind == KUI_LIST && (n->p.flags & KUI_DRAG_ITEMS) && !(n->p.flags & KUI_DISABLED))
            return i;
    }
    return KUI_NONE;
}

/* The element a right-click at (x, y) asks about: the control under it, as
 * target_at finds it, or - when that one asks nothing - the nearest
 * container above with a message and KUI_ASKS_MENU. A container is no
 * control, so target_at passes over it; without this walk a right-click on
 * the text and picture inside Files' "This folder is empty" column (a
 * column that asks) found no one and no menu opened (owner on the Legion,
 * 30 December 2026). A control under the pointer still comes first. */
static int32_t menu_target_at(const struct kui_ui *ui, int32_t x, int32_t y)
{
    int32_t t = target_at(ui, x, y);
    if (t != KUI_NONE)
        return t;
    for (int32_t i = topmost_at(ui, x, y); i != KUI_NONE; i = ui->nodes[i].parent) {
        const struct kui_node *n = &ui->nodes[i];
        if ((n->p.flags & KUI_ASKS_MENU) && n->p.msg != 0 && !(n->p.flags & KUI_DISABLED))
            return i;
    }
    return KUI_NONE;
}

/* 1.1: is i a KUI_DRAG_ITEMS list (its own empty room was hit)? */
static bool drag_list(const struct kui_ui *ui, int32_t i)
{
    return i != KUI_NONE && ui->nodes[i].kind == KUI_LIST &&
           (ui->nodes[i].p.flags & KUI_DRAG_ITEMS) != 0;
}

static int32_t scroll_above(const struct kui_ui *ui, int32_t i)
{
    for (; i != KUI_NONE; i = ui->nodes[i].parent)
        if (kui__scrolls(ui->nodes[i].kind))
            return i;
    return KUI_NONE;
}

/* --------------------- the scroll bar of kui's own containers -- */

static bool scroll_by(struct kui_ui *ui, int32_t i, int64_t by);

/* (24 December 2026, the owner on Music: a bar you can see but not take
 * hold of.) Until now a KUI_SCROLL's or KUI_LIST's bar was only drawn:
 * the wheel and the keys scrolled, the pointer couldn't. Now it is 1.4's
 * kui_scrollbar, the custom elements' bar, driven by kui itself: the
 * pointer near it widens it on its faint track (DEFAULT_LOOK batch 2, B),
 * a press on the thumb drags it, a press on the track pages. Its room is
 * KUI_SCROLLBAR_ROOM points along the container's right edge, taken only
 * while there is something to scroll (no thumb: the room is the
 * content's, as before). */
bool kui__container_bar(const struct kui_ui *ui, const struct kui_node *n,
                        struct kui_scrollbar *out)
{
    if (!kui__scrolls(n->kind) || n->record >= ui->records.capacity)
        return false;
    const struct kui_record *r = &ui->records.slots[n->record];
    if (r->scroll_max <= 0 || n->content_h <= 0 || n->r.w <= 0 || n->r.h <= 0)
        return false;
    int32_t room = kui__px(ui, KUI_SCROLLBAR_ROOM);
    if (room > n->r.w)
        room = n->r.w;
    memset(out, 0, sizeof *out);
    out->size = sizeof *out;
    out->rect = gfx_rect_make(n->r.x + n->r.w - room, n->r.y, room, n->r.h);
    out->total = n->content_h;
    out->visible = n->r.h;
    out->position = r->scroll_y;
    if (ui->bar_node != 0 && ui->bar_node == n->id) {
        out->hot = ui->bar.hot;
        out->dragging = ui->bar.dragging;
        out->grab = ui->bar.grab;
    }
    return true;
}

/* The scroll container whose bar is under (x, y), or KUI_NONE: the
 * topmost element there and the containers around it (so a pop-up over
 * a list keeps its points, and a modal dialog all of them). */
static int32_t bar_at(const struct kui_ui *ui, int32_t x, int32_t y)
{
    for (int32_t i = topmost_at(ui, x, y); i != KUI_NONE; i = ui->nodes[i].parent) {
        const struct kui_node *n = &ui->nodes[i];
        struct kui_scrollbar sb;
        if (!kui__scrolls(n->kind) || (n->p.flags & KUI_DISABLED) ||
            !gfx_rect_contains(n->vis, x, y) || !kui__container_bar(ui, n, &sb))
            continue;
        if (kui_scrollbar_hit(&sb, x, y, ui->scale) != KUI_SCROLLBAR_NONE)
            return i;
    }
    return KUI_NONE;
}

/* Container s's bar takes pointer message `what` at (x, y): its state
 * kept in ui->bar, the container scrolled where the bar says (*moved),
 * the bar redrawn when it looks different. What kui_scrollbar_pointer
 * did. */
static uint32_t bar_pointer(struct kui_ui *ui, int32_t s, uint32_t what, uint8_t button,
                            int32_t x, int32_t y, bool *moved)
{
    struct kui_scrollbar sb;
    if (s == KUI_NONE || !kui__container_bar(ui, &ui->nodes[s], &sb)) {
        memset(&ui->bar, 0, sizeof ui->bar);
        ui->bar_node = 0;
        return 0;
    }
    if (ui->bar_node != ui->nodes[s].id) {      /* a new bar: from rest */
        sb.hot = 0;
        sb.dragging = false;
        sb.grab = 0;
    }
    struct kui_msg m = { .size = sizeof m, .what = what, .button = button };
    uint32_t did = kui_scrollbar_pointer(&sb, &m, x, y, ui->scale);
    struct gfx_rect band = sb.rect;
    ui->bar = sb;
    ui->bar_node = sb.hot != KUI_SCROLLBAR_NONE || sb.dragging ? ui->nodes[s].id : 0;
    if (did & KUI_SCROLLBAR_MOVED) {
        struct kui_record *r = kui__record(ui, &ui->nodes[s]);
        *moved |= scroll_by(ui, s, sb.position - r->scroll_y);
    }
    if (did & KUI_SCROLLBAR_REDRAW)
        gfx_damage_add(&ui->damage, band);
    return did;
}

/* The pointer moved to (x, y), not dragging a bar: the bar it is near
 * (if any) shows it, the one it left goes back to rest. True if it is
 * over a bar (the bar is what is under it, not the content). */
static bool bar_hover(struct kui_ui *ui, int32_t x, int32_t y, bool *moved)
{
    int32_t b = bar_at(ui, x, y);
    int32_t was = node_of(ui, ui->bar_node);
    if (was != KUI_NONE && was != b)
        bar_pointer(ui, was, KUI_WHAT_LEAVE, 0, x, y, moved);
    else if (was == KUI_NONE)
        ui->bar_node = 0;
    if (b != KUI_NONE)
        bar_pointer(ui, b, KUI_WHAT_HOVER, 0, x, y, moved);
    return b != KUI_NONE;
}

static bool post(struct kui_ui *ui, const struct kui_msg *m);
bool kui__post(struct kui_ui *ui, const struct kui_msg *m)
{
    return post(ui, m);
}

static bool post(struct kui_ui *ui, const struct kui_msg *m)
{
    if (ui->msg_count == KUI_MAX_MESSAGES) {
        ui->msg_lost++;
        return false;
    }
    ui->messages[(ui->msg_head + ui->msg_count) % KUI_MAX_MESSAGES] = *m;
    ui->msg_count++;
    return true;
}

/* A KUI_TRACK custom element's pointer message (TK4): (x, y) in the
 * window, given in the element. */
static bool tracked(const struct kui_ui *ui, int32_t i)
{
    return i != KUI_NONE && (ui->nodes[i].p.flags & KUI_TRACK) != 0;
}

static void track_msg_mods(struct kui_ui *ui, int32_t i, uint32_t what, int32_t x, int32_t y,
                           int64_t value, int64_t last, uint32_t modifiers)
{
    const struct kui_node *n = &ui->nodes[i];
    struct kui_msg m = { .size = sizeof m, .msg = n->p.msg, .element = n->id,
                         .source = KUI_SOURCE_PERSON, .what = what, .x = x - n->r.x,
                         .y = y - n->r.y, .value = value, .last = last,
                         .modifiers = modifiers };
    if (what == KUI_WHAT_DOWN || what == KUI_WHAT_DRAG || what == KUI_WHAT_UP)
        m.button = ui->press_button;    /* 1.3: which button the press holds */
    post(ui, &m);
}

/* 1.3: a tracked element's press that a button holds (KUI_ALL_BUTTONS:
 * the first button down owns the drag). */
static bool track_held(const struct kui_ui *ui)
{
    return ui->press_button != 0 && tracked(ui, node_of(ui, ui->pressed));
}

/* (the modifiers of the press: a drag's and a release's are the press's) */
static void track_msg(struct kui_ui *ui, int32_t i, uint32_t what, int32_t x, int32_t y,
                      int64_t value, int64_t last)
{
    track_msg_mods(ui, i, what, x, y, value, last, ui->press_mods);
}

/* ---------------------------------------------------------- share bars -- */

/* Share i's place in its bar: its shares counted from 0. */
static int32_t share_place(const struct kui_ui *ui, int32_t i)
{
    int32_t place = 0;
    for (int32_t c = ui->nodes[ui->nodes[i].parent].first; c != KUI_NONE && c != i;
         c = ui->nodes[c].next)
        place += ui->nodes[c].kind == KUI_SHARE;
    return place;
}

static int32_t share_count(const struct kui_ui *ui, int32_t bar)
{
    int32_t count = 0;
    for (int32_t c = ui->nodes[bar].first; c != KUI_NONE; c = ui->nodes[c].next)
        count += ui->nodes[c].kind == KUI_SHARE;
    return count;
}

/* Choose the share at `place` of bar b: its message (the program sets
 * .value and .checked, as for a list). */
static bool sharebar_choose(struct kui_ui *ui, int32_t b, int32_t place, enum kui_source source,
                            uint32_t agent)
{
    const struct kui_node *n = &ui->nodes[b];
    if (n->p.msg == 0 || (n->p.flags & KUI_DISABLED))
        return false;
    struct kui_msg m = { .size = sizeof m, .msg = n->p.msg, .element = n->id, .source = source,
                         .agent = source == KUI_SOURCE_AGENT ? agent : 0, .value = place };
    return post(ui, &m);
}

/* A key on share bar b: the place it moves to (from the chosen one; none
 * chosen: the first). False if the key isn't a share bar's. */
static bool sharebar_key(struct kui_ui *ui, int32_t b, uint32_t key)
{
    int32_t count = share_count(ui, b), from = ui->nodes[b].p.value, to;
    if (key != KUI_KEY_LEFT && key != KUI_KEY_RIGHT && key != KUI_KEY_HOME && key != KUI_KEY_END)
        return false;
    if (count == 0)
        return true;                    /* nothing to move to: the key is still its */
    bool none = from < 0 || from >= count;
    switch (key) {
    case KUI_KEY_LEFT:  to = none ? 0 : from > 0 ? from - 1 : 0; break;
    case KUI_KEY_RIGHT: to = none ? 0 : from + 1 < count ? from + 1 : from; break;
    case KUI_KEY_HOME:  to = 0; break;
    default:            to = count - 1; break;
    }
    if (to != from)
        sharebar_choose(ui, b, to, KUI_SOURCE_PERSON, 0);
    return true;
}

static int32_t list_above(const struct kui_ui *ui, int32_t i);

/* ------------------------------------------------------- menu requests -- */

/* KUI_WHAT_MENU (kui.h) from element i, at (x, y) in the window: what
 * it is about and whose message says so. False if i asks for no menu
 * (it isn't an item, a share or a tracking custom element, or has no
 * message) or the queue is full. */
static bool menu_request(struct kui_ui *ui, int32_t i, int32_t x, int32_t y,
                         enum kui_source source, uint32_t agent)
{
    const struct kui_node *n = &ui->nodes[i];
    struct kui_msg m = { .size = sizeof m, .what = KUI_WHAT_MENU, .element = n->id,
                         .source = source, .agent = source == KUI_SOURCE_AGENT ? agent : 0,
                         .x = x, .y = y };
    if (n->kind == KUI_ITEM) {
        int32_t l = list_above(ui, i);
        m.msg = n->p.msg != 0 ? n->p.msg : l != KUI_NONE ? ui->nodes[l].p.msg : 0;
        m.value = n->p.value;
        if (l != KUI_NONE)
            m.element = ui->nodes[l].id;
    } else if (n->kind == KUI_SHARE && ui->nodes[n->parent].kind == KUI_SHAREBAR) {
        m.msg = ui->nodes[n->parent].p.msg;
        m.value = share_place(ui, i);
        m.element = ui->nodes[n->parent].id;
    } else if (n->kind == KUI_CUSTOM && (n->p.flags & KUI_TRACK)) {
        m.msg = n->p.msg;
    } else if (n->p.flags & KUI_ASKS_MENU) {
        m.msg = n->p.msg;               /* 1.1: a control that asks */
        m.value = n->p.value;
    } else if (n->kind == KUI_LIST && (n->p.flags & KUI_DRAG_ITEMS)) {
        m.msg = n->p.msg;               /* 1.1: the list's empty room: no item */
        m.value = -1;
    }
    if (m.msg == 0 || (n->p.flags & KUI_DISABLED))
        return false;
    return post(ui, &m);
}

/* The Menu key or Shift+F10 on focused element f: a list or share bar
 * asks about its chosen one, placed at its bottom left (or f's). False
 * if f isn't one with a message. */
static bool menu_key(struct kui_ui *ui, int32_t f, enum kui_source source, uint32_t agent)
{
    const struct kui_node *n = &ui->nodes[f];
    if ((n->p.flags & KUI_ASKS_MENU) && n->kind != KUI_LIST && n->kind != KUI_SHAREBAR)
        return menu_request(ui, f, n->r.x, n->r.y + n->r.h, source, agent);   /* 1.1 */
    if ((n->kind != KUI_LIST && n->kind != KUI_SHAREBAR) || n->p.msg == 0)
        return false;
    struct gfx_rect at = n->r;
    int32_t place = 0;
    for (int32_t c = n->first; c != KUI_NONE; c = ui->nodes[c].next) {
        const struct kui_node *k = &ui->nodes[c];
        bool chosen = n->kind == KUI_LIST ? k->kind == KUI_ITEM && k->p.value == n->p.value
                                          : k->kind == KUI_SHARE && place == n->p.value;
        place += k->kind == KUI_SHARE;
        if (chosen && !gfx_rect_empty(k->vis)) {
            at = k->vis;
            break;
        }
    }
    struct kui_msg m = { .size = sizeof m, .msg = n->p.msg, .what = KUI_WHAT_MENU,
                         .element = n->id, .source = source,
                         .agent = source == KUI_SOURCE_AGENT ? agent : 0, .value = n->p.value,
                         .x = at.x, .y = at.y + at.h };
    post(ui, &m);
    return true;
}

static bool press(struct kui_ui *ui, int32_t i, enum kui_source source, uint32_t agent,
                  int32_t x, int32_t y)
{
    const struct kui_node *n = &ui->nodes[i];
    struct kui_msg m = {
        .size = sizeof m, .msg = n->p.msg, .element = n->id, .source = source,
        .agent = source == KUI_SOURCE_AGENT ? agent : 0,
    };
    if (n->kind == KUI_CUSTOM) {
        m.x = x;
        m.y = y;
    }
    if (n->kind == KUI_SHARE) {         /* its bar's message, with its place */
        if (n->parent == KUI_NONE || ui->nodes[n->parent].kind != KUI_SHAREBAR)
            return false;
        return sharebar_choose(ui, n->parent, share_place(ui, i), source, agent);
    }
    if (n->kind == KUI_LAYER) {         /* a toast: a click sends it away */
        m.what = KUI_WHAT_CLOSE;
        return post(ui, &m);
    }
    if (n->kind == KUI_CRUMB || n->kind == KUI_BUTTON || n->kind == KUI_LINK ||
        n->kind == KUI_SWATCH || n->kind == KUI_COMMAND)
        m.value = n->p.value;           /* which step, which one: the program's */
    else if (n->kind == KUI_DAY) {
        m.value = n->p.value;           /* the date */
        if (m.msg == 0 && ui->nodes[n->parent].kind == KUI_CALENDAR)
            m.msg = ui->nodes[n->parent].p.msg;     /* the calendar's, by default */
        if (m.msg == 0)
            return false;
    }
    else if (n->kind == KUI_CHECKBOX || n->kind == KUI_SWITCH || n->kind == KUI_DISCLOSURE)
        m.value = !n->p.checked;        /* what it is to become */
    else if (n->kind == KUI_RADIO || n->kind == KUI_SEGMENT || n->kind == KUI_TAB ||
             n->kind == KUI_NAV)
        m.value = 1;
    else if (n->kind == KUI_MENU_TITLE || n->kind == KUI_DROPDOWN)
        m.value = !n->p.checked;        /* open it, or close it */
    else if (n->kind == KUI_MENU_ITEM)
        m.value = n->p.value;           /* the program's: which command or choice */
    else if (n->kind == KUI_HEADER)     /* the direction it asks for: 1 descending */
        m.value = n->p.checked ? n->p.variant == 0 : 0;
    else if (n->kind == KUI_ITEM || n->kind == KUI_CELL) {
        m.value = n->p.value;           /* which one */
        if (m.msg == 0 && n->kind == KUI_ITEM && ui->nodes[n->parent].kind == KUI_LIST)
            m.msg = ui->nodes[n->parent].p.msg;     /* the list's, by default */
        if (m.msg == 0)
            return false;
    }
    return post(ui, &m);
}

/* ------------------------------------------------------------ sliders -- */

static int64_t clamp_value(const struct kui_node *n, int64_t v)
{
    int64_t lo = n->p.min < n->p.max ? n->p.min : n->p.max;
    int64_t hi = n->p.min < n->p.max ? n->p.max : n->p.min;
    int64_t step = n->p.step > 0 ? n->p.step : 1;
    v = v < lo ? lo : v > hi ? hi : v;
    v = lo + (v - lo + step / 2) / step * step;   /* onto a step */
    return v > hi ? hi : v;
}

/* The value a slider has with the pointer at x: along its track, which is
 * the slider inset by the knob's radius (9 points) at each end. */
static int64_t slider_value_at(const struct kui_ui *ui, const struct kui_node *n, int32_t x)
{
    int32_t inset = kui__px(ui, 9);
    int64_t track = (int64_t)n->r.w - 2 * inset;
    if (track <= 0 || n->p.max == n->p.min)
        return n->p.min;
    int64_t at = (int64_t)x - n->r.x - inset;
    at = at < 0 ? 0 : at > track ? track : at;
    int64_t span = (int64_t)n->p.max - n->p.min;
    return clamp_value(n, n->p.min + (span * at + (span >= 0 ? track / 2 : -track / 2)) / track);
}

/* Send a slider's new value (once per change: dragging over one pixel
 * that maps to the same value sends nothing). */
static bool slide(struct kui_ui *ui, int32_t i, int64_t value, enum kui_source source,
                  uint32_t agent)
{
    const struct kui_node *n = &ui->nodes[i];
    if (n->p.msg == 0 || (value == ui->slid_value && n->id == ui->slid))
        return false;
    ui->slid = n->id;
    ui->slid_value = value;
    struct kui_msg m = {
        .size = sizeof m, .msg = n->p.msg, .element = n->id, .source = source,
        .agent = source == KUI_SOURCE_AGENT ? agent : 0, .value = value,
    };
    return post(ui, &m);
}

/* ----------------------------------------------------------- calendars -- */

/* Send calendar c's message with date d (as a choice). */
static bool calendar_choose(struct kui_ui *ui, int32_t c, int32_t d, enum kui_source source,
                            uint32_t agent)
{
    const struct kui_node *n = &ui->nodes[c];
    if (n->p.msg == 0 || !kui_date_valid(d))
        return false;
    struct kui_msg m = { .size = sizeof m, .msg = n->p.msg, .element = n->id, .source = source,
                         .agent = source == KUI_SOURCE_AGENT ? agent : 0, .value = d };
    return post(ui, &m);
}

/* A key on calendar c: the date it moves to (from the chosen one, else
 * the shown month's first day). False if the key isn't a calendar's. */
static bool calendar_key(struct kui_ui *ui, int32_t c, uint32_t key)
{
    const struct kui_node *n = &ui->nodes[c];
    int32_t from = kui_date_valid(n->p.value) ? n->p.value : n->p.min;
    if (!kui_date_valid(from))
        return false;
    int32_t to;
    switch (key) {
    case KUI_KEY_LEFT:      to = kui_date_add_days(from, -1); break;
    case KUI_KEY_RIGHT:     to = kui_date_add_days(from, 1); break;
    case KUI_KEY_UP:        to = kui_date_add_days(from, -7); break;
    case KUI_KEY_DOWN:      to = kui_date_add_days(from, 7); break;
    case KUI_KEY_PAGE_UP:   to = kui_date_add_months(from, -1); break;
    case KUI_KEY_PAGE_DOWN: to = kui_date_add_months(from, 1); break;
    case KUI_KEY_HOME:      to = from / 100 * 100 + 1; break;
    case KUI_KEY_END:
        to = from / 100 * 100 + kui__days_in_month(from / 10000, from / 100 % 100);
        break;
    default:
        return false;
    }
    if (to != 0)                        /* 0: past year 9999 or before year 1 */
        calendar_choose(ui, c, to, KUI_SOURCE_PERSON, 0);
    return true;
}

/* ----------------------------------------------------------- splitters -- */

/* Where the element a splitter sizes starts (pixels along its axis): the
 * element before it, or (none) its parent's inner edge. */
static int64_t split_start(const struct kui_ui *ui, const struct kui_node *n)
{
    const struct kui_node *parent = &ui->nodes[n->parent];
    bool rows = n->p.variant == KUI_SPLIT_ROWS;
    int32_t before = KUI_NONE;
    for (int32_t c = parent->first; c != KUI_NONE && &ui->nodes[c] != n; c = ui->nodes[c].next)
        before = c;
    if (before != KUI_NONE)
        return rows ? ui->nodes[before].r.y : ui->nodes[before].r.x;
    return rows ? (int64_t)parent->r.y + kui__px(ui, parent->p.pad.top)
                : (int64_t)parent->r.x + kui__px(ui, parent->p.pad.left);
}

/* A splitter's range in points: the program's .min-.max, or (both 0)
 * from 0 to the room its parent has for that element and the splitter. */
static void split_range(const struct kui_ui *ui, const struct kui_node *n, int64_t *lo,
                        int64_t *hi)
{
    if (n->p.min != 0 || n->p.max != 0) {
        *lo = n->p.min < n->p.max ? n->p.min : n->p.max;
        *hi = n->p.min < n->p.max ? n->p.max : n->p.min;
        return;
    }
    const struct kui_node *parent = &ui->nodes[n->parent];
    bool rows = n->p.variant == KUI_SPLIT_ROWS;
    int64_t end = rows ? (int64_t)parent->r.y + parent->r.h - kui__px(ui, parent->p.pad.bottom)
                       : (int64_t)parent->r.x + parent->r.w - kui__px(ui, parent->p.pad.right);
    int64_t room = end - split_start(ui, n) - (rows ? n->r.h : n->r.w);
    *lo = 0;
    *hi = room > 0 ? room * 100 / (ui->scale > 0 ? ui->scale : 100) : 0;
}

static int64_t split_clamp(const struct kui_ui *ui, const struct kui_node *n, int64_t v)
{
    int64_t lo, hi;
    split_range(ui, n, &lo, &hi);
    return v < lo ? lo : v > hi ? hi : v;
}

/* The size the pane before splitter n gets with the pointer at (x, y):
 * from the parent's inner edge to where the splitter's leading edge goes
 * (the pointer less where the splitter was taken), in points. */
static int64_t split_value_at(const struct kui_ui *ui, const struct kui_node *n, int32_t x,
                              int32_t y)
{
    bool rows = n->p.variant == KUI_SPLIT_ROWS;
    int64_t px = (rows ? (int64_t)y : (int64_t)x) - ui->grab - split_start(ui, n);
    int64_t scale = ui->scale > 0 ? ui->scale : 100;
    int64_t points = px >= 0 ? (px * 100 + scale / 2) / scale : -((-px * 100 + scale / 2) / scale);
    return split_clamp(ui, n, points);
}

/* Arrow keys in a group of radios or segments: the previous or next one
 * of the same kind under the same parent, or KUI_NONE. */
static int32_t group_neighbour(const struct kui_ui *ui, int32_t i, bool back)
{
    const struct kui_node *n = &ui->nodes[i];
    int32_t found = KUI_NONE;
    for (int32_t c = ui->nodes[n->parent].first; c != KUI_NONE; c = ui->nodes[c].next) {
        if (c == i) {
            if (back)
                return found;
            continue;
        }
        if (ui->nodes[c].kind != n->kind || !kui__focusable(&ui->nodes[c]))
            continue;
        if (!back && c > i)
            return c;
        found = c;
    }
    return back ? found : KUI_NONE;
}

/* Scroll node i by `by` pixels (clamped); true if it moved. */
static bool scroll_by(struct kui_ui *ui, int32_t i, int64_t by)
{
    struct kui_record *r = kui__record(ui, &ui->nodes[i]);
    int64_t y = (int64_t)r->scroll_y + by;
    y = y < 0 ? 0 : y > r->scroll_max ? r->scroll_max : y;
    if (y == r->scroll_y)
        return false;
    r->scroll_y = (int32_t)y;
    if (ui->nodes[i].kind == KUI_LIST)
        ui->rebuild = true;             /* other items come into sight */
    kui__place(ui);
    return true;
}

/* Bring node i into view inside the scroll areas around it. */
static bool reveal(struct kui_ui *ui, int32_t i)
{
    bool moved = false;
    for (int32_t s = scroll_above(ui, ui->nodes[i].parent); s != KUI_NONE;
         s = scroll_above(ui, ui->nodes[s].parent)) {
        const struct kui_node *area = &ui->nodes[s], *n = &ui->nodes[i];
        int32_t top = area->r.y + kui__px(ui, area->p.pad.top);
        int32_t bottom = area->r.y + area->r.h - kui__px(ui, area->p.pad.bottom);
        if (n->r.y < top)
            moved |= scroll_by(ui, s, (int64_t)n->r.y - top);
        else if ((int64_t)n->r.y + n->r.h > bottom)
            moved |= scroll_by(ui, s, (int64_t)n->r.y + n->r.h - bottom);
    }
    return moved;
}

/* The next (or previous) element that takes the keyboard, in the tree's
 * order, round the end. */
static int32_t next_focusable(const struct kui_ui *ui, int32_t from, bool backwards)
{
    /* with a pop-up open, the keys stay in it */
    int32_t l = top_layer(ui);
    int32_t count = (int32_t)ui->node_count;
    for (int32_t step = 1; step <= count; step++) {
        int32_t i = backwards ? from - step : from + step;
        i = ((i % count) + count) % count;
        if (kui__focusable(&ui->nodes[i]) && !gfx_rect_empty(ui->nodes[i].clip) &&
            (l == KUI_NONE ? ui->nodes[i].in_layer == KUI_NONE : within(ui, i, l)))
            return i;
    }
    return KUI_NONE;
}

/* ------------------------------------------------------------- lists -- */

static int32_t list_above(const struct kui_ui *ui, int32_t i)
{
    for (; i != KUI_NONE; i = ui->nodes[i].parent)
        if (ui->nodes[i].kind == KUI_LIST)
            return i;
    return KUI_NONE;
}

/* Scroll list l so item `index` is in sight; true if it moved. */
static bool list_reveal(struct kui_ui *ui, int32_t l, uint32_t index)
{
    const struct kui_node *n = &ui->nodes[l];
    struct kui_record *r = kui__record(ui, n);
    int64_t ih = kui__item_h(ui, n), cols = n->list_cols > 0 ? n->list_cols : 1;
    int64_t top = (int64_t)(index / cols) * kui__item_step(ui, n), view = r->view_h;
    int64_t to = r->scroll_y;
    if (top < to)
        to = top;
    else if (top + ih > to + view)
        to = top + ih - view;
    if (to == r->scroll_y)
        return false;
    return scroll_by(ui, l, to - r->scroll_y);
}

/* Send list l's message: item `index`, for `what`. */
static bool list_choose(struct kui_ui *ui, int32_t l, uint32_t index, uint32_t what,
                        enum kui_source source, uint32_t agent)
{
    const struct kui_node *n = &ui->nodes[l];
    if (n->p.msg == 0)
        return false;
    struct kui_msg m = {
        .size = sizeof m, .msg = n->p.msg, .element = n->id, .source = source,
        .agent = source == KUI_SOURCE_AGENT ? agent : 0, .value = index, .what = what,
    };
    return post(ui, &m);
}

/* A range of list l, from item `from` to item `to` (TK3c). */
static bool list_range(struct kui_ui *ui, int32_t l, uint32_t from, uint32_t to, uint32_t what,
                       enum kui_source source, uint32_t agent)
{
    const struct kui_node *n = &ui->nodes[l];
    if (n->p.msg == 0)
        return false;
    struct kui_msg m = {
        .size = sizeof m, .msg = n->p.msg, .element = n->id, .source = source,
        .agent = source == KUI_SOURCE_AGENT ? agent : 0, .value = from, .last = to, .what = what,
    };
    return post(ui, &m);
}

/* Where list l's Shift ranges start: the anchor, else `fallback`. */
static uint32_t list_anchor(struct kui_ui *ui, int32_t l, uint32_t fallback)
{
    const struct kui_node *n = &ui->nodes[l];
    uint32_t a = kui__record(ui, n)->anchor;
    return a != 0 && a - 1 < n->p.count ? a - 1 : fallback;
}

/* A click on item `index` of KUI_MULTI list l, with the modifiers held
 * when the pointer went down: alone, only it; Ctrl, it in or out; Shift,
 * the range from the anchor (Ctrl+Shift: added). */
static void multi_click(struct kui_ui *ui, int32_t l, uint32_t index, uint32_t mods)
{
    if (mods & KUI_MOD_SHIFT) {
        list_range(ui, l, list_anchor(ui, l, index), index,
                   (mods & KUI_MOD_CTRL) ? KUI_WHAT_RANGE_ADD : KUI_WHAT_RANGE,
                   KUI_SOURCE_PERSON, 0);
        return;                         /* the anchor stays */
    }
    list_choose(ui, l, index, (mods & KUI_MOD_CTRL) ? KUI_WHAT_TOGGLE : KUI_WHAT_PRESS,
                KUI_SOURCE_PERSON, 0);
    kui__record(ui, &ui->nodes[l])->anchor = index + 1;
}

/* A key on focused list l: true if it used it; *moved if it scrolled. */
static bool list_key(struct kui_ui *ui, int32_t l, const struct kui_event *e, bool *moved)
{
    const struct kui_node *n = &ui->nodes[l];
    bool multi = (n->p.flags & KUI_MULTI) != 0;
    uint32_t mods = e->modifiers;
    if (n->p.count == 0 || (mods != 0 && !multi) || (mods & KUI_MOD_ALT))
        return false;
    int64_t cur = n->p.value, last = (int64_t)n->p.count - 1;
    if (multi && e->key == 'a' && mods == KUI_MOD_CTRL) {
        list_choose(ui, l, 0, KUI_WHAT_ALL, KUI_SOURCE_PERSON, 0);
        return true;
    }
    if (multi && e->key == KUI_KEY_SPACE && (mods & ~KUI_MOD_CTRL) == 0) {
        if (cur < 0 || cur > last)
            return false;
        list_choose(ui, l, (uint32_t)cur, KUI_WHAT_TOGGLE, KUI_SOURCE_PERSON, 0);
        kui__record(ui, n)->anchor = (uint32_t)cur + 1;
        return true;
    }
    if (mods != 0 && (e->key < KUI_KEY_UP || e->key > KUI_KEY_RIGHT))
        return false;                   /* Ctrl/Shift with the moving keys only */
    int64_t cols = n->list_cols > 0 ? n->list_cols : 1;
    const struct kui_record *r = &ui->records.slots[n->record];
    int64_t page = r->view_h / (kui__item_step(ui, n) > 0 ? kui__item_step(ui, n) : 1);
    page = (page > 1 ? page - 1 : 1) * cols;
    bool tiles = n->p.variant == KUI_LIST_TILES, none = cur < 0 || cur > last;
    int64_t to;
    switch (e->key) {
    case KUI_KEY_UP:        to = none ? 0 : cur - cols; break;
    case KUI_KEY_DOWN:      to = none ? 0 : cur + cols; break;
    case KUI_KEY_PAGE_UP:   to = none ? 0 : cur - page; break;
    case KUI_KEY_PAGE_DOWN: to = none ? 0 : cur + page; break;
    case KUI_KEY_HOME:      to = 0; break;
    case KUI_KEY_END:       to = last; break;
    case KUI_KEY_LEFT:
    case KUI_KEY_RIGHT:
        if (tiles) {
            to = none ? 0 : cur + (e->key == KUI_KEY_RIGHT ? 1 : -1);
            break;
        }
        if (none || mods != 0)
            return false;
        /* rows: a tree's fold (the program decides what it means) */
        list_choose(ui, l, (uint32_t)cur, e->key == KUI_KEY_RIGHT ? KUI_WHAT_EXPAND
                                                                  : KUI_WHAT_COLLAPSE,
                    KUI_SOURCE_PERSON, 0);
        return true;
    case KUI_KEY_ENTER:
        if (none || mods != 0)
            return false;
        list_choose(ui, l, (uint32_t)cur, KUI_WHAT_ACTIVATE, KUI_SOURCE_PERSON, 0);
        return true;
    default:
        return false;
    }
    to = to < 0 ? 0 : to > last ? last : to;
    *moved |= list_reveal(ui, l, (uint32_t)to);
    if (to == cur && !(multi && none))
        return true;
    if (multi && (mods & KUI_MOD_SHIFT)) {      /* from the anchor to here */
        uint32_t from = list_anchor(ui, l, none ? (uint32_t)to : (uint32_t)cur);
        list_range(ui, l, from, (uint32_t)to,
                   (mods & KUI_MOD_CTRL) ? KUI_WHAT_RANGE_ADD : KUI_WHAT_RANGE,
                   KUI_SOURCE_PERSON, 0);
        if (kui__record(ui, n)->anchor == 0)
            kui__record(ui, n)->anchor = from + 1;
    } else if (multi && (mods & KUI_MOD_CTRL)) {   /* the current one moves alone */
        list_choose(ui, l, (uint32_t)to, KUI_WHAT_CURRENT, KUI_SOURCE_PERSON, 0);
    } else {
        list_choose(ui, l, (uint32_t)to, KUI_WHAT_PRESS, KUI_SOURCE_PERSON, 0);
        if (multi)
            kui__record(ui, n)->anchor = (uint32_t)to + 1;
    }
    return true;
}

/* The part of control c under (x, y) that has an action of its own (a
 * spin box's halves, a password's eye), or KUI_NONE. */
static int32_t action_part_at(const struct kui_ui *ui, int32_t c, int32_t x, int32_t y)
{
    if (c == KUI_NONE)
        return KUI_NONE;
    for (int32_t i = (int32_t)ui->node_count - 1; i > c; i--) {
        const struct kui_node *n = &ui->nodes[i];
        if (n->owner == c && n->part != NULL &&
            (n->part->flags & (KUI_PART_UP | KUI_PART_DOWN | KUI_PART_REVEAL)) &&
            gfx_rect_contains(n->vis, x, y))
            return i;
    }
    return KUI_NONE;
}

void kui_set_clipboard(kui_ui *ui, const struct kui_clipboard *clipboard)
{
    if (clipboard == NULL || clipboard->size < sizeof *clipboard)
        memset(&ui->clipboard, 0, sizeof ui->clipboard);
    else
        ui->clipboard = *clipboard;
}

/* A second press on the same element, soon and near the first (500 ms, 4
 * points): a list's item is activated (as Enter), a text box's word under
 * the pointer chosen. True when it was such a press and did something;
 * the press then goes no further (the release presses nothing). */
static bool double_click(struct kui_ui *ui, int32_t i, const struct kui_event *e)
{
    int32_t near = kui__px(ui, 4);
    bool twice = e->time_ms != 0 && ui->click_id == ui->nodes[i].id &&
                 e->time_ms >= ui->click_time && e->time_ms - ui->click_time <= 500 &&
                 e->x - ui->click_x <= near && ui->click_x - e->x <= near &&
                 e->y - ui->click_y <= near && ui->click_y - e->y <= near;
    if (!twice) {
        ui->click_id = ui->nodes[i].id;
        ui->click_time = e->time_ms;
        ui->click_x = e->x;
        ui->click_y = e->y;
        return false;
    }
    ui->click_id = 0;                   /* a third press starts again */
    const struct kui_node *n = &ui->nodes[i];
    if (n->kind == KUI_ITEM) {
        int32_t l = list_above(ui, i);
        if (l == KUI_NONE || n->p.value < 0)
            return false;
        list_choose(ui, l, (uint32_t)n->p.value, KUI_WHAT_ACTIVATE, KUI_SOURCE_PERSON, 0);
        ui->pressed = 0;
        return true;
    }
    if (kui__is_text(n->kind) && ui->reveal == 0 && action_part_at(ui, i, e->x, e->y) == KUI_NONE) {
        kui__edit_pointer(ui, i, e->x, e->y, false);
        kui__edit_word(ui, i);
        return true;
    }
    if (n->kind == KUI_SPLITTER && n->p.msg != 0) {
        /* 1.1: fit the column to what it shows (Search's headers): the
         * program decides; .value is the size now */
        struct kui_msg m = { .size = sizeof m, .msg = n->p.msg, .element = n->id,
                             .source = KUI_SOURCE_PERSON, .what = KUI_WHAT_ACTIVATE,
                             .value = n->p.value };
        post(ui, &m);
        ui->slid = 0;                   /* the drag that may follow starts afresh */
        return true;
    }
    return false;
}

/* ------------------------------------- TK3c: tips, menus, shortcuts -- */

#define TIP_DELAY_MS   500              /* the pointer rests: its tooltip     */
#define MENU_DELAY_MS  400              /* ... on a menu item: its submenu    */

/* The element with a tooltip under (x, y): the topmost one or its nearest
 * ancestor with one (disabled ones too: a tip may say why). */
static kui_id tip_at(const struct kui_ui *ui, int32_t x, int32_t y)
{
    for (int32_t i = topmost_at(ui, x, y); i != KUI_NONE; i = ui->nodes[i].parent)
        if (ui->nodes[i].tooltip_len > 0)
            return ui->nodes[i].id;
    return 0;
}

/* A press, a key, the wheel: the tip goes, and stays away from that
 * element until the pointer leaves it. */
static void tip_hide(struct kui_ui *ui)
{
    ui->tip_blocked = ui->tip_over;
    if (ui->tip_shown != 0) {
        ui->tip_shown = 0;
        ui->rebuild = true;
    }
}

/* The pointer moved to (x, y), not dragging. */
static void tip_track(struct kui_ui *ui, int32_t x, int32_t y)
{
    kui_id over = tip_at(ui, x, y);
    if (over == ui->tip_over)
        return;
    ui->tip_over = over;
    ui->tip_since = ui->now;
    ui->tip_blocked = 0;
    if (ui->tip_shown != 0) {           /* from one tip to the next: at once */
        ui->tip_shown = over;
        ui->rebuild = true;
    }
}

/* Layers anchored on an element of layer l (its open submenus). */
static void close_submenus_of(struct kui_ui *ui, int32_t l, kui_id except)
{
    for (uint32_t k = 0; k < ui->layer_count; k++) {
        int32_t sub = ui->layers[k];
        const struct kui_node *n = &ui->nodes[sub];
        if (sub == l || n->p.anchor == 0 || n->p.anchor == except)
            continue;
        int32_t a = node_of(ui, n->p.anchor);
        if (a != KUI_NONE && ui->nodes[a].in_layer == l)
            layer_close(ui, sub);
    }
}

/* The pointer moved onto node i: a menu bar's title opens when another
 * of the bar's menus is open (the program closes that one); a menu item
 * starts the wait for its submenu. */
static void menu_track(struct kui_ui *ui, int32_t i)
{
    kui_id item = 0;
    if (i != KUI_NONE && ui->nodes[i].kind == KUI_MENU_TITLE && !ui->nodes[i].p.checked &&
        ui->nodes[i].p.msg != 0) {
        bool other_open = false;
        int32_t bar = ui->nodes[i].parent;
        for (int32_t c = ui->nodes[bar].first; c != KUI_NONE; c = ui->nodes[c].next)
            other_open |= c != i && ui->nodes[c].kind == KUI_MENU_TITLE && ui->nodes[c].p.checked;
        if (other_open) {
            press(ui, i, KUI_SOURCE_PERSON, 0, 0, 0);
            ui->focus = ui->nodes[i].id;
        }
    }
    if (i != KUI_NONE && ui->nodes[i].kind == KUI_MENU_ITEM && ui->nodes[i].in_layer != KUI_NONE)
        item = ui->nodes[i].id;
    if (item != ui->menu_hover) {
        ui->menu_hover = item;
        ui->menu_hover_since = ui->now;
        ui->menu_hover_done = false;
    }
}

/* The pointer has rested on menu item i long enough: its submenu opens,
 * and the menu's other submenus close. */
static void menu_rested(struct kui_ui *ui, int32_t i)
{
    const struct kui_node *n = &ui->nodes[i];
    ui->menu_hover_done = true;
    bool sub = n->p.variant == KUI_MENU_ITEM_SUBMENU && !(n->p.flags & KUI_DISABLED);
    close_submenus_of(ui, n->in_layer, sub ? n->id : 0);
    if (sub && !n->p.checked && n->p.msg != 0)
        press(ui, i, KUI_SOURCE_PERSON, 0, 0, 0);
}

bool kui__access_shown(const struct kui_ui *ui)
{
    if (ui->alt_held)
        return true;
    int32_t f = node_of(ui, ui->focus);
    return ui->focus_visible && f != KUI_NONE &&
           (ui->nodes[f].kind == KUI_MENU_TITLE || ui->nodes[f].kind == KUI_MENU_ITEM);
}

/* The menu bar's title whose access key is `key` (or the first title,
 * key 0); KUI_NONE if none. Titles in pop-ups don't count. */
static int32_t menu_title(const struct kui_ui *ui, uint8_t key)
{
    for (uint32_t i = 0; i < ui->node_count; i++) {
        const struct kui_node *n = &ui->nodes[i];
        if (n->kind == KUI_MENU_TITLE && n->in_layer == KUI_NONE &&
            !(n->p.flags & KUI_DISABLED) && (key == 0 || n->access == key))
            return (int32_t)i;
    }
    return KUI_NONE;
}

/* In layer l, the next enabled menu item after `from` (round to the
 * start) whose access key is `key`; *count gets how many there are. */
static int32_t menu_item_for(const struct kui_ui *ui, int32_t l, int32_t from, uint8_t key,
                             uint32_t *count)
{
    int32_t first = KUI_NONE, after = KUI_NONE;
    *count = 0;
    for (uint32_t i = (uint32_t)l; i < ui->nodes[l].subtree_end; i++) {
        const struct kui_node *n = &ui->nodes[i];
        if (n->kind != KUI_MENU_ITEM || n->in_layer != l || (n->p.flags & KUI_DISABLED) ||
            n->access != key)
            continue;
        (*count)++;
        if (first == KUI_NONE)
            first = (int32_t)i;
        if (after == KUI_NONE && (int32_t)i > from)
            after = (int32_t)i;
    }
    return after != KUI_NONE ? after : first;
}

/* The element a window shortcut presses: an enabled one with that
 * .shortcut and a message - inside the dialog when one is open. */
static int32_t shortcut_target(const struct kui_ui *ui, uint32_t shortcut)
{
    int32_t top = top_layer(ui);
    bool modal = top != KUI_NONE && ui->nodes[top].p.variant == KUI_LAYER_DIALOG;
    for (uint32_t i = 0; i < ui->node_count; i++) {
        const struct kui_node *n = &ui->nodes[i];
        if (n->p.shortcut != shortcut || n->part != NULL || n->p.msg == 0 ||
            (n->p.flags & KUI_DISABLED) || (modal && !within(ui, (int32_t)i, top)))
            continue;
        if (n->kind == KUI_COMMAND || (kui__interactive(n) && !kui__is_text(n->kind) &&
                                       n->kind != KUI_SLIDER && n->kind != KUI_SPLITTER))
            return (int32_t)i;
    }
    return KUI_NONE;
}

/* 1.1 (TK7): Left or Right in a menu that hangs from a menu bar's title
 * (not a submenu: those open and close with Right and Left): the
 * neighbouring title is pressed, so its menu opens in place of this one,
 * as in every desktop's menu bar. */
static void menu_bar_step(struct kui_ui *ui, int32_t item, bool back)
{
    int32_t l = ui->nodes[item].in_layer;
    if (l == KUI_NONE || ui->nodes[l].p.anchor == 0)
        return;
    int32_t title = node_of(ui, ui->nodes[l].p.anchor);
    if (title == KUI_NONE || ui->nodes[title].kind != KUI_MENU_TITLE ||
        ui->nodes[title].in_layer != KUI_NONE)
        return;
    int32_t to = group_neighbour(ui, title, back);
    if (to == KUI_NONE || to == title || ui->nodes[to].p.msg == 0)
        return;
    /* (the keys stay on this item: when its menu goes, they go back where
     * they came from, and the new menu takes them from there) */
    press(ui, to, KUI_SOURCE_PERSON, 0, 0, 0);
}

/* -------------------------------------------- Kovalen Look (K570) -- */

/* A title of the window's own menu bar (not one inside a pop-up). */
static bool bar_title(const struct kui_node *n)
{
    return n->kind == KUI_MENU_TITLE && n->in_layer == KUI_NONE && n->part == NULL;
}

/* The window's menu bar: the first one in the window (the owner, 23
 * December 2026: a large app may have a second or third bar - a tool
 * pane's, a document's - and only the first goes to the panel; the others
 * stay in the window as they are). A bar is a row outside the pop-ups
 * whose first child is a menu title (kui_menubar). The nodes are in tree
 * order, so the first found is the topmost in the description; the walk
 * stops there, early in the tree. */
static bool bar_row(const struct kui_ui *ui, const struct kui_node *n)
{
    return n->in_layer == KUI_NONE && n->kind == KUI_ROW && n->first != KUI_NONE &&
           bar_title(&ui->nodes[n->first]);
}

static int32_t window_bar(const struct kui_ui *ui)
{
    for (uint32_t i = 0; i < ui->node_count; i++)
        if (bar_row(ui, &ui->nodes[i]))
            return (int32_t)i;
    return KUI_NONE;
}

/* A title of the window's menu bar (the one the panel shows). */
static bool window_title(int32_t bar, const struct kui_node *n)
{
    return bar != KUI_NONE && bar_title(n) && n->parent == bar;
}

uint32_t kui__menubar(const struct kui_ui *ui, struct kui__bar_title out[KUI__BAR_MAX])
{
    uint32_t count = 0;
    int32_t bar = window_bar(ui);
    for (uint32_t i = 0; i < ui->node_count && count < KUI__BAR_MAX; i++) {
        const struct kui_node *n = &ui->nodes[i];
        if (!window_title(bar, n))
            continue;
        out[count++] = (struct kui__bar_title){
            .text = kui__text(ui, n), .len = n->text_len,
            .access_at = n->access != 0 ? n->access_at : UINT32_MAX,
            .enabled = !(n->p.flags & KUI_DISABLED) && n->p.msg != 0,
            .open = n->p.checked,
            .focused = ui->focus == n->id && ui->focus_visible && n->id != 0,
        };
    }
    return count;
}

void kui__menubar_host(struct kui_ui *ui, uint32_t count, const int32_t *x, int32_t y)
{
    if (count > KUI__BAR_MAX || (count > 0 && x == NULL))
        count = 0;                      /* nonsense: the window keeps its bar */
    ui->hosted_count = count;
    for (uint32_t i = 0; i < KUI__BAR_MAX; i++)
        ui->hosted_x[i] = i < count ? (x[i] < 0 ? 0 : x[i]) : 0;
    ui->hosted_y = count > 0 && y > 0 ? y : 0;
    ui->everything = true;              /* the bar went or came back */
}

bool kui__bar_hosted(const struct kui_ui *ui, const struct kui_node *n)
{
    /* only the window's bar: the others stay (the cheap test first, so the
     * walk runs only for the few bar rows) */
    return ui->hosted_count > 0 && bar_row(ui, n) && window_bar(ui) == (int32_t)(n - ui->nodes);
}

int32_t kui__bar_index(const struct kui_ui *ui, int32_t t)
{
    if (ui->hosted_count == 0 || t == KUI_NONE)
        return -1;
    int32_t bar = window_bar(ui);
    if (!window_title(bar, &ui->nodes[t]))
        return -1;                      /* a title of another bar: in the window */
    int32_t index = 0;
    for (int32_t i = 0; i < t; i++)
        if (window_title(bar, &ui->nodes[i]))
            index++;
    return index < (int32_t)ui->hosted_count ? index : -1;
}

bool kui__menubar_open(struct kui_ui *ui, int32_t index)
{
    if (ui->hosted_count == 0 || index < -1 || index >= (int32_t)ui->hosted_count)
        return false;
    if (index == -1) {
        bool any = false;
        for (int32_t k = (int32_t)ui->layer_count - 1; k >= 0; k--)
            if (ui->nodes[ui->layers[k]].p.variant == KUI_LAYER_MENU) {
                layer_close(ui, ui->layers[k]);
                any = true;
            }
        return any;
    }
    int32_t seen = 0;
    int32_t bar = window_bar(ui);
    for (uint32_t i = 0; i < ui->node_count; i++) {
        struct kui_node *n = &ui->nodes[i];
        if (!window_title(bar, n) || seen++ != index)
            continue;
        if ((n->p.flags & KUI_DISABLED) || n->p.msg == 0 || n->p.checked)
            return false;               /* can't, or open already */
        /* as a click on the title: the focus stays where it is (the menu
         * takes the keys while it is open, and gives them back) */
        press(ui, (int32_t)i, KUI_SOURCE_PERSON, 0, 0, 0);
        return true;
    }
    return false;
}

/* The window's keys for its menus and commands, after the focused element
 * had its chance: F10 or Alt alone (the menu bar takes the keys, or gives
 * them back), Alt+letter (a menu opens), a shortcut. */
static bool window_key(struct kui_ui *ui, const struct kui_event *e)
{
    int32_t f = node_of(ui, ui->focus);
    bool on_bar = f != KUI_NONE && ui->nodes[f].kind == KUI_MENU_TITLE &&
                  ui->nodes[f].in_layer == KUI_NONE;
    if ((e->key == KUI_KEY_F10 || e->key == KUI_KEY_ALT) && e->modifiers == 0) {
        if (on_bar || (f != KUI_NONE && ui->nodes[f].kind == KUI_MENU_ITEM)) {
            for (int32_t k = (int32_t)ui->layer_count - 1; k >= 0; k--)    /* menus close */
                if (ui->nodes[ui->layers[k]].p.variant == KUI_LAYER_MENU)
                    layer_close(ui, ui->layers[k]);
            ui->focus = node_of(ui, ui->menubar_from) != KUI_NONE ? ui->menubar_from : 0;
            ui->menubar_from = 0;
            return true;
        }
        int32_t t = menu_title(ui, 0);
        if (t == KUI_NONE)
            return false;
        ui->menubar_from = ui->focus;
        ui->focus = ui->nodes[t].id;
        ui->focus_visible = true;
        return true;
    }
    if (e->key == KUI_KEY_ESCAPE && e->modifiers == 0 && on_bar) {
        ui->focus = node_of(ui, ui->menubar_from) != KUI_NONE ? ui->menubar_from : 0;
        ui->menubar_from = 0;
        return true;
    }
    if (e->modifiers == KUI_MOD_ALT && e->key >= 'a' && e->key <= 'z') {
        int32_t t = menu_title(ui, (uint8_t)e->key);
        if (t == KUI_NONE)
            return false;
        if (!on_bar)
            ui->menubar_from = ui->focus;
        ui->focus = ui->nodes[t].id;
        ui->focus_visible = true;
        if (!ui->nodes[t].p.checked && ui->nodes[t].p.msg != 0)
            press(ui, t, KUI_SOURCE_PERSON, 0, 0, 0);
        return true;
    }
    int32_t s = shortcut_target(ui, KUI_SHORTCUT(e->modifiers, e->key));
    if (s == KUI_NONE)
        return false;
    press(ui, s, KUI_SOURCE_PERSON, 0, 0, 0);
    return true;
}

/* A letter typed while the menus have the keys: on the bar, its menu
 * opens; in a menu, its item is pressed (or, with several, the next one
 * takes the focus). */
static bool menu_letter(struct kui_ui *ui, const char *text, uint32_t length)
{
    if (length != 1)
        return false;
    char c = text[0];
    uint8_t key = c >= 'A' && c <= 'Z' ? (uint8_t)(c - 'A' + 'a')
                : (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ? (uint8_t)c : 0;
    int32_t f = node_of(ui, ui->focus);
    if (key == 0 || f == KUI_NONE)
        return false;
    const struct kui_node *n = &ui->nodes[f];
    if (n->kind == KUI_MENU_TITLE && n->in_layer == KUI_NONE) {
        int32_t t = menu_title(ui, key);
        if (t == KUI_NONE)
            return false;
        ui->focus = ui->nodes[t].id;
        ui->focus_visible = true;
        if (!ui->nodes[t].p.checked && ui->nodes[t].p.msg != 0)
            press(ui, t, KUI_SOURCE_PERSON, 0, 0, 0);
        return true;
    }
    if (n->kind != KUI_MENU_ITEM || n->in_layer == KUI_NONE)
        return false;
    uint32_t count;
    int32_t to = menu_item_for(ui, n->in_layer, f, key, &count);
    if (to == KUI_NONE)
        return true;                    /* a letter no item has: nothing */
    ui->focus = ui->nodes[to].id;
    ui->focus_visible = true;
    if (count == 1 && ui->nodes[to].p.msg != 0)
        press(ui, to, KUI_SOURCE_PERSON, 0, 0, 0);
    return true;
}

uint32_t kui_tick(kui_ui *ui, uint64_t now_ms)
{
    if (!ui->ended || ui->building)
        return UINT32_MAX;
    ui->now = now_ms;
    ui->tick_did = 0;
    uint32_t wait = UINT32_MAX, messages = ui->msg_count;
    /* a tooltip, once the pointer has rested half a second */
    if (ui->tip_over != 0 && ui->tip_shown == 0 && ui->tip_over != ui->tip_blocked &&
        ui->pressed == 0 && ui->window_active) {
        uint64_t due = ui->tip_since + TIP_DELAY_MS;
        if (now_ms >= due) {
            ui->tip_shown = ui->tip_over;
            ui->tick_did |= KUI_REBUILD;
        } else if (due - now_ms < wait) {
            wait = (uint32_t)(due - now_ms);
        }
    }
    /* a submenu, once the pointer has rested on its item */
    if (ui->menu_hover != 0 && !ui->menu_hover_done) {
        int32_t m = node_of(ui, ui->menu_hover);
        uint64_t due = ui->menu_hover_since + MENU_DELAY_MS;
        if (m != KUI_NONE && now_ms >= due)
            menu_rested(ui, m);
        else if (m != KUI_NONE && due - now_ms < wait)
            wait = (uint32_t)(due - now_ms);
    }
    /* the caret: on 530 ms, off 530 ms, while a text box has the keys in
     * an active window; still (on) 10 s after the last input, so an idle
     * screen doesn't wake the processor */
    bool caret_off = false;
    int32_t f = node_of(ui, ui->focus);
    if (ui->blink_restart) {
        ui->blink_restart = false;
        ui->blink_from = now_ms;
    }
    if (f != KUI_NONE && kui__is_text(ui->nodes[f].kind) && ui->window_active &&
        now_ms >= ui->blink_from) {
        uint64_t since = now_ms - ui->blink_from;
        if (since < 10000) {
            caret_off = (since / 530) % 2 == 1;
            uint32_t blink = (uint32_t)(530 - since % 530);
            if (blink < wait)           /* audit 15 (F4): a sooner tooltip or */
                wait = blink;           /* submenu keeps its time             */
        }
    }
    /* spinners: one turn a second, drawn at the screen's pace (kui_end
     * listed them; audit 15, F5) */
    uint32_t phase = ui->spin_phase;
    bool spinning = false;
    if (ui->spin_many) {
        for (uint32_t i = 0; i < ui->node_count && !spinning; i++)
            spinning = ui->nodes[i].kind == KUI_SPINNER && !gfx_rect_empty(ui->nodes[i].vis);
    } else {
        for (uint32_t k = 0; k < ui->spinner_count && !spinning; k++)
            spinning = !gfx_rect_empty(ui->nodes[ui->spinners[k]].vis);
    }
    if (spinning) {
        phase = (uint32_t)(now_ms % 1000);
        if (wait > 16)
            wait = 16;
    }
    if (caret_off != ui->caret_off || phase != ui->spin_phase) {
        uint64_t before = gfx_damage_area(&ui->damage);
        bool blinked = caret_off != ui->caret_off, turned = phase != ui->spin_phase;
        ui->caret_off = caret_off;
        ui->spin_phase = phase;
        /* audit 15 (F5): only what the blink and the turn change is
         * compared - the focused box's editor, the spinners' parts - not
         * the whole tree, which hashed every text box's text each time */
        kui__ground_pass(ui);
        if (blinked && f != KUI_NONE)
            for (int32_t i = f + 1; i < (int32_t)ui->node_count && ui->nodes[i].owner == f; i++)
                if (ui->nodes[i].kind == KUI_EDITOR)
                    (void)diff_one(ui, i);
        if (turned) {
            if (ui->spin_many) {
                for (uint32_t i = 0; i < ui->node_count; i++)
                    if (ui->nodes[i].kind == KUI_SPINNER)
                        diff_parts(ui, (int32_t)i);
            } else {
                for (uint32_t k = 0; k < ui->spinner_count; k++)
                    diff_parts(ui, ui->spinners[k]);
            }
        }
        kui__ground_pass_end(ui);
        if (gfx_damage_area(&ui->damage) != before)
            ui->tick_did |= KUI_REDRAW;
    }
    if (ui->msg_count > messages)
        ui->tick_did |= KUI_MESSAGE;
    return wait;
}

uint32_t kui_tick_did(const kui_ui *ui)
{
    return ui->tick_did;
}

enum kui_cursor kui_cursor(const kui_ui *ui)
{
    int32_t i = node_of(ui, ui->pressed != 0 ? ui->pressed : ui->hot);
    if (i == KUI_NONE)
        return KUI_CURSOR_ARROW;
    const struct kui_node *n = &ui->nodes[i];
    if (n->p.cursor != KUI_CURSOR_ARROW)
        return (enum kui_cursor)n->p.cursor;  /* 1.1: the element's own */
    if (n->kind == KUI_SPLITTER)
        return n->p.variant == KUI_SPLIT_ROWS ? KUI_CURSOR_RESIZE_UD : KUI_CURSOR_RESIZE_LR;
    if (kui__is_text(n->kind) && ui->over == 0)     /* not over a chevron or the eye */
        return KUI_CURSOR_TEXT;
    return KUI_CURSOR_ARROW;
}

uint32_t kui_event(kui_ui *ui, const struct kui_event *e)
{
    if (!ui->ended || ui->building || e == NULL || e->size < sizeof *e)
        return 0;
    free_spent(ui);                     /* the taken messages' texts' time is up */
    kui_id hot = ui->hot, pressed = ui->pressed, focus = ui->focus, over = ui->over;
    kui_id shown_secret = ui->reveal;
    bool visible = ui->focus_visible, active = ui->window_active, moved = false;
    bool access = kui__access_shown(ui);
    if (e->kind == KUI_EV_KEY_DOWN || e->kind == KUI_EV_MODIFIERS || e->kind == KUI_EV_WHEEL ||
        (e->kind >= KUI_EV_POINTER_MOVE && e->kind <= KUI_EV_POINTER_UP))
        ui->alt_held = (e->modifiers & KUI_MOD_ALT) != 0 && e->key != KUI_KEY_ALT;
    bool caret_off = ui->caret_off;
    if (e->time_ms != 0)
        ui->now = e->time_ms;
    ui->key_mods = e->kind == KUI_EV_KEY_DOWN ? e->modifiers : 0;
    if (e->kind == KUI_EV_KEY_DOWN || e->kind == KUI_EV_TEXT || e->kind == KUI_EV_POINTER_DOWN) {
        ui->blink_restart = true;           /* the caret shows while one types */
        ui->caret_off = false;
    }
    bool edited = false;
    ui->rebuild = false;
    uint32_t result = 0, messages = ui->msg_count;

    switch (e->kind) {
    case KUI_EV_POINTER_MOVE: {
        if (ui->bar.dragging) {         /* a container's bar: wherever the pointer is */
            bar_pointer(ui, node_of(ui, ui->bar_node), KUI_WHAT_DRAG, 1, e->x, e->y, &moved);
            result |= KUI_HANDLED;
            break;
        }
        /* dragging a slider: it follows the pointer, wherever it is */
        int32_t held = node_of(ui, ui->pressed);
        if (tracked(ui, held)) {        /* a tracked element: its drag */
            track_msg(ui, held, KUI_WHAT_DRAG, e->x, e->y, 0, 0);
            result |= KUI_HANDLED;
            break;
        }
        if (held != KUI_NONE && ui->nodes[held].kind == KUI_SLIDER) {
            ui->hot = ui->pressed;
            slide(ui, held, slider_value_at(ui, &ui->nodes[held], e->x), KUI_SOURCE_PERSON, 0);
            result |= KUI_HANDLED;
            break;
        }
        if (held != KUI_NONE && ui->nodes[held].kind == KUI_SPLITTER) {
            ui->hot = ui->pressed;      /* the grip stays while dragged */
            slide(ui, held, split_value_at(ui, &ui->nodes[held], e->x, e->y),
                  KUI_SOURCE_PERSON, 0);
            result |= KUI_HANDLED;
            break;
        }
        if (held != KUI_NONE && kui__is_text(ui->nodes[held].kind) && ui->reveal == 0) {
            kui__edit_pointer(ui, held, e->x, e->y, true);     /* selecting */
            edited = true;
            result |= KUI_HANDLED;
            break;
        }
        if (held != KUI_NONE && ui->nodes[held].kind == KUI_ITEM) {
            /* 1.1: an item of a KUI_DRAG_ITEMS list moved far enough with
             * the button held is dragged: the program starts the drag,
             * and the press ends here (its release chooses nothing) */
            int32_t l = list_above(ui, held);
            int32_t far = kui__px(ui, 6);
            int32_t dx = e->x - ui->press_x, dy = e->y - ui->press_y;
            if (drag_list(ui, l) && ui->nodes[held].p.value >= 0 &&
                (dx > far || -dx > far || dy > far || -dy > far)) {
                const struct kui_node *ln = &ui->nodes[l];
                struct kui_msg m = { .size = sizeof m, .msg = ln->p.msg, .element = ln->id,
                                     .source = KUI_SOURCE_PERSON, .what = KUI_WHAT_DRAG,
                                     .value = ui->nodes[held].p.value, .x = ui->press_x,
                                     .y = ui->press_y, .modifiers = ui->press_mods };
                post(ui, &m);
                ui->pressed = 0;
                ui->click_id = 0;           /* no double-click after a drag */
                result |= KUI_HANDLED;
                break;
            }
        }
        /* over a container's bar: the bar is what is under the pointer */
        int32_t i = bar_hover(ui, e->x, e->y, &moved) ? KUI_NONE : target_at(ui, e->x, e->y);
        int32_t was = node_of(ui, ui->hot);
        if (tracked(ui, was) && was != i)
            track_msg(ui, was, KUI_WHAT_LEAVE, e->x, e->y, 0, 0);
        if (tracked(ui, i))
            track_msg(ui, i, KUI_WHAT_HOVER, e->x, e->y, 0, 0);
        ui->hot = i != KUI_NONE ? ui->nodes[i].id : 0;
        int32_t part = action_part_at(ui, i, e->x, e->y);
        ui->over = part != KUI_NONE ? ui->nodes[part].id : 0;
        tip_track(ui, e->x, e->y);
        menu_track(ui, i);
        break;
    }
    case KUI_EV_POINTER_LEAVE:
        if (!ui->bar.dragging && ui->bar_node != 0)
            bar_pointer(ui, node_of(ui, ui->bar_node), KUI_WHAT_LEAVE, 0, e->x, e->y, &moved);
        if (tracked(ui, node_of(ui, ui->hot)))
            track_msg(ui, node_of(ui, ui->hot), KUI_WHAT_LEAVE, e->x, e->y, 0, 0);
        ui->hot = 0;
        tip_hide(ui);
        ui->tip_over = ui->tip_blocked = 0;
        ui->menu_hover = 0;
        break;
    case KUI_EV_MODIFIERS:
        break;
    case KUI_EV_POINTER_DOWN: {
        if (track_held(ui)) {           /* 1.3: another button during a drag:
                                           the press keeps its place and keys */
            result |= KUI_HANDLED;
            break;
        }
        ui->focus_visible = ui->focus_always;
        ui->press_mods = e->modifiers;
        ui->press_x = e->x;
        ui->press_y = e->y;
        tip_hide(ui);
        if (dismiss_at(ui, e->x, e->y)) {   /* outside every pop-up: closes them */
            result |= KUI_HANDLED;
            break;
        }
        if (e->button == 1) {           /* a container's bar: its thumb or track */
            int32_t b = bar_at(ui, e->x, e->y);
            if (b != KUI_NONE &&
                (bar_pointer(ui, b, KUI_WHAT_DOWN, 1, e->x, e->y, &moved) & KUI_SCROLLBAR_USED)) {
                ui->click_id = 0;       /* no double-click across the bar */
                result |= KUI_HANDLED;
                break;
            }
        }
        if (e->button == 2 || e->button == 3) {
            /* 1.3: a KUI_ALL_BUTTONS element takes the right and middle
             * buttons as it takes the left: a press, a drag, a release */
            int32_t i = target_at(ui, e->x, e->y);
            if (tracked(ui, i) && (ui->nodes[i].p.flags & KUI_ALL_BUTTONS) &&
                !(kui__state(ui, i) & KUI_ST_DISABLED)) {
                ui->hot = ui->pressed = ui->nodes[i].id;
                ui->press_button = (uint8_t)e->button;
                if (kui__focusable(&ui->nodes[i]))
                    ui->focus = ui->nodes[i].id;
                ui->click_id = 0;       /* no double-click across buttons */
                track_msg(ui, i, KUI_WHAT_DOWN, e->x, e->y, 0, 1);
                result |= KUI_HANDLED;
                break;
            }
        }
        if (e->button == 3) {           /* a right-click: a menu about it */
            int32_t i = menu_target_at(ui, e->x, e->y);
            if (i != KUI_NONE && menu_request(ui, i, e->x, e->y, KUI_SOURCE_PERSON, 0)) {
                /* as a click would: its list or bar takes the keys */
                int32_t owner = ui->nodes[i].kind == KUI_ITEM ? list_above(ui, i)
                              : ui->nodes[i].kind == KUI_SHARE ? ui->nodes[i].parent : i;
                if (owner != KUI_NONE && kui__focusable(&ui->nodes[owner]))
                    ui->focus = ui->nodes[owner].id;
                result |= KUI_HANDLED;
            }
            break;
        }
        if (e->button == 2) {           /* the middle button (1.1) */
            int32_t i = target_at(ui, e->x, e->y);
            if (i != KUI_NONE && ui->nodes[i].p.msg != 0 &&
                !(kui__state(ui, i) & KUI_ST_DISABLED) &&
                (kui__focusable(&ui->nodes[i]) || tracked(ui, i))) {
                const struct kui_node *n = &ui->nodes[i];
                struct kui_msg m = { .size = sizeof m, .msg = n->p.msg, .element = n->id,
                                     .source = KUI_SOURCE_PERSON, .what = KUI_WHAT_MIDDLE,
                                     .value = n->p.value, .x = e->x - n->r.x,
                                     .y = e->y - n->r.y, .modifiers = e->modifiers };
                post(ui, &m);
                result |= KUI_HANDLED;
            }
            break;
        }
        if (e->button != 1)
            break;
        int32_t i = target_at(ui, e->x, e->y);
        ui->hot = i != KUI_NONE ? ui->nodes[i].id : 0;
        if (i != KUI_NONE) {
            ui->pressed = ui->nodes[i].id;
            if (kui__focusable(&ui->nodes[i]))
                ui->focus = ui->nodes[i].id;
            else if (ui->nodes[i].kind == KUI_DAY) {
                int32_t cal = ui->nodes[i].parent;
                if (ui->nodes[cal].kind == KUI_CALENDAR && kui__focusable(&ui->nodes[cal]))
                    ui->focus = ui->nodes[cal].id;
            } else if (ui->nodes[i].kind == KUI_SHARE) {
                int32_t bar = ui->nodes[i].parent;  /* its bar takes the keys */
                if (ui->nodes[bar].kind == KUI_SHAREBAR && kui__focusable(&ui->nodes[bar]))
                    ui->focus = ui->nodes[bar].id;
            } else if (ui->nodes[i].kind == KUI_ITEM || ui->nodes[i].kind == KUI_CELL) {
                int32_t l = list_above(ui, i);      /* the list takes the keys */
                if (l != KUI_NONE && kui__focusable(&ui->nodes[l]))
                    ui->focus = ui->nodes[l].id;
            }
            if (ui->nodes[i].kind == KUI_SLIDER) {
                ui->slid = 0;           /* a new drag sends its first value */
                slide(ui, i, slider_value_at(ui, &ui->nodes[i], e->x), KUI_SOURCE_PERSON, 0);
            }
            if (ui->nodes[i].kind == KUI_SPLITTER) {
                /* taken where it is: it moves only when the pointer does */
                const struct kui_node *sp = &ui->nodes[i];
                ui->grab = sp->p.variant == KUI_SPLIT_ROWS ? e->y - sp->r.y : e->x - sp->r.x;
                ui->slid = sp->id;
                ui->slid_value = sp->p.value;
            }
            ui->press_button = tracked(ui, i) ? 1 : 0;
            if (tracked(ui, i)) {       /* its press, with the clicks so far */
                kui_id last_click = ui->click_id;
                bool twice = !double_click(ui, i, e) && last_click == ui->nodes[i].id &&
                             ui->click_id == 0;
                track_msg(ui, i, KUI_WHAT_DOWN, e->x, e->y, 0, twice ? 2 : 1);
                result |= KUI_HANDLED;
                break;
            }
            if (double_click(ui, i, e)) {
                edited = true;          /* a word chosen, or an item activated */
                result |= KUI_HANDLED;
                break;
            }
            if (kui__is_text(ui->nodes[i].kind)) {
                int32_t part = action_part_at(ui, i, e->x, e->y);
                uint8_t act = part != KUI_NONE ? ui->nodes[part].part->flags : 0;
                if (act & KUI_PART_REVEAL)
                    ui->reveal = ui->nodes[i].id;          /* while held */
                else if (act & (KUI_PART_UP | KUI_PART_DOWN))
                    kui__spin_step(ui, i, (act & KUI_PART_UP) ? 1 : -1);
                else
                    kui__edit_pointer(ui, i, e->x, e->y, false);
                edited = true;
            }
            result |= KUI_HANDLED;
        }
        break;
    }
    case KUI_EV_POINTER_UP: {
        if (ui->bar.dragging) {         /* the bar let go, wherever the pointer is */
            if (e->button == 1) {
                bar_pointer(ui, node_of(ui, ui->bar_node), KUI_WHAT_UP, 1, e->x, e->y, &moved);
                bar_hover(ui, e->x, e->y, &moved);
            }
            result |= KUI_HANDLED;
            break;
        }
        if (track_held(ui)) {           /* let go, wherever the pointer is */
            if (e->button != ui->press_button) {
                result |= KUI_HANDLED;  /* 1.3: not the button that holds it */
                break;
            }
            int32_t held = node_of(ui, ui->pressed);
            int32_t i = target_at(ui, e->x, e->y);
            ui->reveal = 0;
            track_msg(ui, held, KUI_WHAT_UP, e->x, e->y, i == held, 0);
            ui->pressed = 0;
            ui->press_button = 0;
            int32_t far = kui__px(ui, 6);
            int32_t dx = e->x - ui->press_x, dy = e->y - ui->press_y;
            if (e->button == 3 && dx <= far && -dx <= far && dy <= far && -dy <= far)
                menu_request(ui, held, e->x, e->y, KUI_SOURCE_PERSON, 0);  /* 1.3: a
                                                   right-click that didn't drag */
            result |= KUI_HANDLED;
            break;
        }
        if (e->button != 1)
            break;
        int32_t i = target_at(ui, e->x, e->y);
        ui->reveal = 0;
        int32_t held = node_of(ui, ui->pressed);
        if (tracked(ui, held)) {        /* (a press it took before it tracked) */
            track_msg(ui, held, KUI_WHAT_UP, e->x, e->y, i == held, 0);
            ui->pressed = 0;
            result |= KUI_HANDLED;
            break;
        }
        if (ui->pressed != 0 && i != KUI_NONE && ui->nodes[i].id == ui->pressed &&
            drag_list(ui, i)) {
            /* 1.1: a click on a KUI_DRAG_ITEMS list's empty room */
            const struct kui_node *n = &ui->nodes[i];
            struct kui_msg m = { .size = sizeof m, .msg = n->p.msg, .element = n->id,
                                 .source = KUI_SOURCE_PERSON, .what = KUI_WHAT_PRESS,
                                 .value = -1, .modifiers = ui->press_mods };
            post(ui, &m);
            ui->pressed = 0;
            result |= KUI_HANDLED;
            break;
        }
        if (ui->pressed != 0 && i != KUI_NONE && ui->nodes[i].id == ui->pressed &&
            ui->nodes[i].kind != KUI_SLIDER &&    /* a slider sent while dragged */
            ui->nodes[i].kind != KUI_SPLITTER &&
            !kui__is_text(ui->nodes[i].kind)) {   /* a press in a text box edits */
            int32_t l = ui->nodes[i].kind == KUI_ITEM ? list_above(ui, i) : KUI_NONE;
            if (l != KUI_NONE && (ui->nodes[l].p.flags & KUI_MULTI) && ui->nodes[i].p.value >= 0 &&
                (uint32_t)ui->nodes[i].p.value < ui->nodes[l].p.count)
                multi_click(ui, l, (uint32_t)ui->nodes[i].p.value, ui->press_mods);
            else if (ui->nodes[i].p.msg != 0 || ui->nodes[i].kind == KUI_ITEM ||
                     ui->nodes[i].kind == KUI_DAY ||    /* an item, a day, a share: */
                     ui->nodes[i].kind == KUI_SHARE)    /* its list's, calendar's or
                                                           bar's message by default */
                press(ui, i, KUI_SOURCE_PERSON, 0, e->x - ui->nodes[i].r.x,
                      e->y - ui->nodes[i].r.y);
            result |= KUI_HANDLED;
        }
        ui->pressed = 0;
        break;
    }
    case KUI_EV_WHEEL: {
        tip_hide(ui);
        int64_t delta = e->delta < -100 ? -100 : e->delta > 100 ? 100 : e->delta;
        int32_t under = target_at(ui, e->x, e->y);
        bool sideways = e->button == KUI_WHEEL_SIDEWAYS;
        /* a sideways wheel only to an element that asked for it: 1.0
         * programs read a wheel as up and down (.last is new in 1.1) */
        if (tracked(ui, under) && delta != 0 &&
            !(ui->nodes[under].p.flags & KUI_WHEEL_PASSES) &&     /* 1.6 */
            (!sideways || (ui->nodes[under].p.flags & KUI_SIDEWAYS_WHEEL))) {     /* the element's own wheel, with
                                                       the wheel's own modifiers
                                                       (1.1: Ctrl zooms, Shift goes
                                                       sideways) */
            track_msg_mods(ui, under, KUI_WHAT_WHEEL, e->x, e->y, delta,
                           sideways ? KUI_WHEEL_SIDEWAYS : 0, e->modifiers);
            result |= KUI_HANDLED;
            break;
        }
        if (sideways)
            break;                      /* kui's own boxes scroll up and down only */
        if (under != KUI_NONE && ui->nodes[under].kind == KUI_TEXTAREA && delta != 0) {
            struct kui_edit *ed = kui__edit_of(ui, under);
            if (ed != NULL) {               /* kept in range by kui__edit_scroll */
                int64_t by = ed->scroll_y + delta * 3 * kui__px(ui, 16);
                ed->scroll_y = (int32_t)(by < 0 ? 0 : by > KUI_PX_LIMIT ? KUI_PX_LIMIT : by);
                edited = true;
                result |= KUI_HANDLED;
            }
            break;
        }
        int32_t s = scroll_above(ui, topmost_at(ui, e->x, e->y));
        if (s != KUI_NONE && delta != 0) {
            moved = scroll_by(ui, s, delta * 3 * kui__px(ui, 16));
            result |= KUI_HANDLED;
            /* what is under the pointer changed */
            int32_t i = target_at(ui, e->x, e->y);
            ui->hot = i != KUI_NONE ? ui->nodes[i].id : 0;
        }
        break;
    }
    case KUI_EV_KEY_DOWN: {
        tip_hide(ui);
        int32_t f = node_of(ui, ui->focus);
        int32_t top = top_layer(ui);
        uint8_t fk = f != KUI_NONE ? ui->nodes[f].kind : 0;
        bool text_esc = f != KUI_NONE && kui__is_text(fk) && e->key == KUI_KEY_ESCAPE;
        if (e->key == KUI_KEY_ESCAPE && top != KUI_NONE && e->modifiers == 0 &&
            !(text_esc && kui__edit_key(ui, f, e))) {
            layer_close(ui, top);           /* Esc closes the topmost pop-up */
            result |= KUI_HANDLED;
        } else if (text_esc && top != KUI_NONE) {
            edited = true;                  /* the box used its Esc */
            result |= KUI_HANDLED;
        } else if (f != KUI_NONE && ((e->key == KUI_KEY_MENU && e->modifiers == 0) ||
                                     (e->key == KUI_KEY_F10 && e->modifiers == KUI_MOD_SHIFT)) &&
                   menu_key(ui, f, KUI_SOURCE_PERSON, 0)) {
            ui->focus_visible = true;
            result |= KUI_HANDLED;
        } else if (f != KUI_NONE && e->modifiers == 0 &&
                   (fk == KUI_MENU_ITEM || fk == KUI_NAV) &&
                   (e->key == KUI_KEY_UP || e->key == KUI_KEY_DOWN)) {
            /* move along a menu or a sidebar: a menu's items only take the
             * focus; a sidebar's choose */
            int32_t to = group_neighbour(ui, f, e->key == KUI_KEY_UP);
            if (to != KUI_NONE) {
                ui->focus = ui->nodes[to].id;
                ui->focus_visible = true;
                if (fk == KUI_NAV && ui->nodes[to].p.msg != 0)
                    press(ui, to, KUI_SOURCE_PERSON, 0, 0, 0);
            }
            result |= KUI_HANDLED;
        } else if (f != KUI_NONE && e->modifiers == 0 && fk == KUI_MENU_ITEM &&
                   (e->key == KUI_KEY_RIGHT || e->key == KUI_KEY_LEFT)) {
            if (e->key == KUI_KEY_RIGHT && ui->nodes[f].p.variant == KUI_MENU_ITEM_SUBMENU)
                press(ui, f, KUI_SOURCE_PERSON, 0, 0, 0);      /* open the submenu */
            else if (e->key == KUI_KEY_LEFT && ui->nodes[f].in_layer != KUI_NONE &&
                     ui->nodes[ui->nodes[f].in_layer].p.placement == KUI_PLACE_RIGHT)
                layer_close(ui, ui->nodes[f].in_layer);        /* back out of a submenu */
            else
                menu_bar_step(ui, f, e->key == KUI_KEY_LEFT);  /* 1.1: the next menu */
            result |= KUI_HANDLED;
        } else if (f != KUI_NONE && e->modifiers == 0 && (fk == KUI_TAB || fk == KUI_MENU_TITLE) &&
                   (e->key == KUI_KEY_LEFT || e->key == KUI_KEY_RIGHT)) {
            int32_t to = group_neighbour(ui, f, e->key == KUI_KEY_LEFT);
            if (to != KUI_NONE) {
                ui->focus = ui->nodes[to].id;
                ui->focus_visible = true;
                if (fk == KUI_TAB && ui->nodes[to].p.msg != 0)
                    press(ui, to, KUI_SOURCE_PERSON, 0, 0, 0);
            }
            result |= KUI_HANDLED;
        } else if (f != KUI_NONE && e->modifiers == 0 &&
                   ((fk == KUI_MENU_TITLE && e->key == KUI_KEY_DOWN) ||
                    (fk == KUI_DROPDOWN && (e->key == KUI_KEY_DOWN || e->key == KUI_KEY_UP))) &&
                   !ui->nodes[f].p.checked) {
            ui->focus_visible = true;       /* open it */
            if (ui->nodes[f].p.msg != 0)
                press(ui, f, KUI_SOURCE_PERSON, 0, 0, 0);
            result |= KUI_HANDLED;
        } else if (f != KUI_NONE && (ui->nodes[f].p.flags & KUI_ARROWS_OUT) &&
                   e->modifiers == 0 &&
                   ((e->key >= KUI_KEY_UP && e->key <= KUI_KEY_DOWN) ||
                    e->key == KUI_KEY_LEFT || e->key == KUI_KEY_RIGHT ||
                    e->key == KUI_KEY_SPACE)) {
            /* 1.1: the program's (keys_msg), not the list's nor a scroll */
        } else if (f != KUI_NONE && ui->nodes[f].kind == KUI_LIST && list_key(ui, f, e, &moved)) {
            ui->focus_visible = true;
            result |= KUI_HANDLED;
        } else if (f != KUI_NONE && kui__is_text(ui->nodes[f].kind) &&
            !(ui->nodes[f].p.flags & KUI_DISABLED) && kui__edit_key(ui, f, e)) {
            ui->focus_visible = true;
            edited = true;
            result |= KUI_HANDLED;
        } else if (e->key == KUI_KEY_TAB && !(e->modifiers & (KUI_MOD_CTRL | KUI_MOD_ALT))) {
            /* with nothing focused, Tab starts at the first element and
             * Shift+Tab at the last (from the root, index 0, either way) */
            int32_t from = f != KUI_NONE ? f : 0;
            int32_t to = next_focusable(ui, from, (e->modifiers & KUI_MOD_SHIFT) != 0);
            if (to != KUI_NONE) {
                ui->focus = ui->nodes[to].id;
                ui->focus_visible = true;
                moved = reveal(ui, to);
                result |= KUI_HANDLED;
            }
        } else if (f != KUI_NONE && ui->nodes[f].kind == KUI_SPLITTER && e->modifiers == 0 &&
                   (((ui->nodes[f].p.variant == KUI_SPLIT_ROWS)
                         ? (e->key == KUI_KEY_UP || e->key == KUI_KEY_DOWN)
                         : (e->key == KUI_KEY_LEFT || e->key == KUI_KEY_RIGHT)) ||
                    e->key == KUI_KEY_HOME || e->key == KUI_KEY_END)) {
            /* the pane before it grows or shrinks by .step (10 points) */
            const struct kui_node *n = &ui->nodes[f];
            int64_t step = n->p.step > 0 ? n->p.step : 10, v = n->p.value, lo, hi;
            split_range(ui, n, &lo, &hi);
            switch (e->key) {
            case KUI_KEY_LEFT: case KUI_KEY_UP: v -= step; break;
            case KUI_KEY_RIGHT: case KUI_KEY_DOWN: v += step; break;
            case KUI_KEY_HOME: v = lo; break;
            default: v = hi; break;
            }
            ui->focus_visible = true;
            ui->slid = 0;
            slide(ui, f, split_clamp(ui, n, v), KUI_SOURCE_PERSON, 0);
            result |= KUI_HANDLED;
        } else if (f != KUI_NONE && ui->nodes[f].kind == KUI_SLIDER && e->modifiers == 0 &&
                   (e->key == KUI_KEY_LEFT || e->key == KUI_KEY_RIGHT || e->key == KUI_KEY_UP ||
                    e->key == KUI_KEY_DOWN || e->key == KUI_KEY_PAGE_UP ||
                    e->key == KUI_KEY_PAGE_DOWN || e->key == KUI_KEY_HOME ||
                    e->key == KUI_KEY_END)) {
            const struct kui_node *n = &ui->nodes[f];
            int64_t step = n->p.step > 0 ? n->p.step : 1, v = n->p.value;
            switch (e->key) {
            case KUI_KEY_LEFT: case KUI_KEY_DOWN: v -= step; break;
            case KUI_KEY_RIGHT: case KUI_KEY_UP: v += step; break;
            case KUI_KEY_PAGE_DOWN: v -= 10 * step; break;
            case KUI_KEY_PAGE_UP: v += 10 * step; break;
            case KUI_KEY_HOME: v = n->p.min; break;
            default: v = n->p.max; break;
            }
            ui->focus_visible = true;
            ui->slid = 0;
            slide(ui, f, clamp_value(n, v), KUI_SOURCE_PERSON, 0);
            result |= KUI_HANDLED;
        } else if (f != KUI_NONE && ui->nodes[f].kind == KUI_CALENDAR && e->modifiers == 0 &&
                   calendar_key(ui, f, e->key)) {
            ui->focus_visible = true;
            result |= KUI_HANDLED;
        } else if (f != KUI_NONE && ui->nodes[f].kind == KUI_SHAREBAR && e->modifiers == 0 &&
                   sharebar_key(ui, f, e->key)) {
            ui->focus_visible = true;
            result |= KUI_HANDLED;
        } else if (f != KUI_NONE && (ui->nodes[f].kind == KUI_RADIO ||
                                     ui->nodes[f].kind == KUI_SEGMENT ||
                                     ui->nodes[f].kind == KUI_SWATCH) && e->modifiers == 0 &&
                   (e->key == KUI_KEY_LEFT || e->key == KUI_KEY_RIGHT || e->key == KUI_KEY_UP ||
                    e->key == KUI_KEY_DOWN)) {
            /* move along the group, choosing as the focus moves */
            int32_t to = group_neighbour(ui, f, e->key == KUI_KEY_LEFT || e->key == KUI_KEY_UP);
            if (to != KUI_NONE) {
                ui->focus = ui->nodes[to].id;
                ui->focus_visible = true;
                if (ui->nodes[to].p.msg != 0)
                    press(ui, to, KUI_SOURCE_PERSON, 0, 0, 0);
            }
            result |= KUI_HANDLED;
        } else if ((e->key == KUI_KEY_ENTER || e->key == KUI_KEY_SPACE) && f != KUI_NONE &&
                   e->modifiers == 0 && !kui__is_text(ui->nodes[f].kind)) {
            ui->focus_visible = true;
            if (ui->nodes[f].p.msg != 0)
                press(ui, f, KUI_SOURCE_PERSON, 0, 0, 0);
            result |= KUI_HANDLED;
        } else if (e->key >= KUI_KEY_UP && e->key <= KUI_KEY_END && e->modifiers == 0) {
            /* (a focused slider or radio took its arrows above) */
            int32_t s = scroll_above(ui, f != KUI_NONE ? f : KUI_NONE);
            if (s != KUI_NONE) {
                struct kui_node *area = &ui->nodes[s];
                int64_t line = kui__px(ui, 16) * 3, page = area->r.h * 9 / 10;
                int64_t by = e->key == KUI_KEY_UP ? -line : e->key == KUI_KEY_DOWN ? line
                           : e->key == KUI_KEY_PAGE_UP ? -page : e->key == KUI_KEY_PAGE_DOWN ? page
                           : e->key == KUI_KEY_HOME ? -(int64_t)KUI_PX_LIMIT : KUI_PX_LIMIT;
                moved = scroll_by(ui, s, by);
                result |= KUI_HANDLED;
            }
        }
        if (!(result & KUI_HANDLED) && window_key(ui, e))
            result |= KUI_HANDLED;
        break;
    }
    case KUI_EV_FOCUS_LOST:
        if (tracked(ui, node_of(ui, ui->pressed))) {    /* a drag ends, nowhere */
            const struct kui_node *t = &ui->nodes[node_of(ui, ui->pressed)];
            track_msg(ui, node_of(ui, ui->pressed), KUI_WHAT_UP, t->r.x, t->r.y, 0, 0);
        }
        ui->press_button = 0;
        tip_hide(ui);
        ui->tip_over = ui->tip_blocked = 0;
        ui->menu_hover = 0;
        ui->alt_held = false;
        ui->window_active = false;
        ui->pressed = 0;
        ui->hot = 0;
        ui->reveal = 0;
        ui->over = 0;
        break;
    case KUI_EV_TEXT: {
        tip_hide(ui);
        int32_t f = node_of(ui, ui->focus);
        if (e->text != NULL && menu_letter(ui, e->text, e->text_len)) {
            result |= KUI_HANDLED;
        } else if (f != KUI_NONE && kui__is_text(ui->nodes[f].kind) &&
            !(ui->nodes[f].p.flags & KUI_DISABLED) && e->text != NULL &&
            kui__edit_text(ui, f, e->text, e->text_len)) {
            edited = true;
            result |= KUI_HANDLED;
        }
        break;
    }
    default:
        return 0;
    }
    if (e->kind != KUI_EV_FOCUS_LOST)
        ui->window_active = true;

    if (focus != ui->focus && focus != 0)
        kui__edit_leave(ui, focus);         /* a spin box's typing counts */
    if (edited || focus != ui->focus)
        kui__edit_scroll(ui);
    if (moved || edited || hot != ui->hot || pressed != ui->pressed || focus != ui->focus ||
        visible != ui->focus_visible || active != ui->window_active || over != ui->over ||
        shown_secret != ui->reveal || caret_off != ui->caret_off ||
        access != kui__access_shown(ui))
        diff_more(ui);
    if (!gfx_damage_empty(&ui->damage))
        result |= KUI_REDRAW;
    if (ui->msg_count > messages)
        result |= KUI_MESSAGE | KUI_HANDLED;
    if (ui->rebuild)
        result |= KUI_REBUILD;
    return result;
}

bool kui_message(kui_ui *ui, struct kui_msg *out)
{
    if (ui->msg_count == 0 || out == NULL)
        return false;
    *out = ui->messages[ui->msg_head];
    struct kui__text_copy *own = ui->msg_copy[ui->msg_head];
    ui->msg_copy[ui->msg_head] = NULL;
    ui->msg_head = (ui->msg_head + 1) % KUI_MAX_MESSAGES;
    ui->msg_count--;
    kui__edit_taken(ui, out->element);      /* one fewer edit on its way */
    if (own != NULL) {                      /* its own text (F10) */
        own->next = ui->spent;
        ui->spent = own;
        return true;
    }
    if (out->text != NULL) {
        /* a text message: its text is filled in now, not when it was sent -
         * the buffer may have grown (and moved) since. Unless another hand
         * wrote the box after it (audit 15, F10: an agent's kui_act_text
         * between the person's typing and the program taking it): then the
         * newest message of this hand before that write kept the text as it
         * was (edit.c kui__act_text), and this one gives that, so the
         * person's message never carries the agent's text. */
        for (uint32_t k = 0; k < ui->msg_count; k++) {
            uint32_t at = (ui->msg_head + k) % KUI_MAX_MESSAGES;
            const struct kui_msg *later = &ui->messages[at];
            if (later->element != out->element || later->text == NULL ||
                ui->msg_copy[at] == NULL)
                continue;
            if (later->source == out->source && later->agent == out->agent) {
                out->text = later->text;
                out->text_len = later->text_len;
                return true;
            }
            break;
        }
        int32_t i = node_of(ui, out->element);
        struct kui_edit *e = i != KUI_NONE ? ui->records.slots[ui->nodes[i].record].edit : NULL;
        out->text = e != NULL && e->text != NULL ? e->text : "";
        out->text_len = e != NULL && e->text != NULL ? e->len : 0;
        if (e != NULL && e->text != NULL)
            e->lent = ui->spent_epoch + 1;  /* K1344: kui_act_text keeps it */
    }
    return true;
}

uint64_t kui_messages_lost(const kui_ui *ui)
{
    return ui->msg_lost;
}

/* ------------------------------------------------------------ actions -- */

static int act_inner(kui_ui *ui, kui_id id, enum kui_action action, enum kui_source source,
            uint32_t agent)
{
    if (source > KUI_SOURCE_AGENT)
        return -EINVAL;
    int32_t i = node_of(ui, id);
    if (i == KUI_NONE || ui->building)
        return -ENOENT;
    const struct kui_node *n = &ui->nodes[i];
    if (n->p.flags & KUI_DISABLED)
        return -EPERM;
    switch (action) {
    case KUI_ACT_PRESS:
        if ((!kui__interactive(n) && n->kind != KUI_COMMAND) || n->p.msg == 0 ||
            n->kind == KUI_SLIDER ||
            n->kind == KUI_SPLITTER ||
            kui__is_text(n->kind))      /* text: kui_act_text; a spin box: its keys */
            return -ENOSYS;
        return press(ui, i, source, agent, 0, 0) ? 0 : -ENOSPC;
    case KUI_ACT_FOCUS:
        if (!kui__focusable(n))
            return -ENOSYS;
        if (ui->focus != id) {
            if (ui->focus != 0)
                kui__edit_leave(ui, ui->focus);
            ui->focus = id;
            ui->focus_visible = true;
            reveal(ui, i);
            diff_more(ui);
        }
        return 0;
    case KUI_ACT_MENU: {
        if (n->kind == KUI_LIST || n->kind == KUI_SHAREBAR) {
            if (n->p.msg == 0)
                return -ENOSYS;
            size_t before = ui->msg_count;
            menu_key(ui, i, source, agent);
            return ui->msg_count > before ? 0 : -ENOSPC;
        }
        bool asks = n->kind == KUI_ITEM || n->kind == KUI_SHARE ||
                    (n->kind == KUI_CUSTOM && (n->p.flags & KUI_TRACK)) ||
                    (n->p.flags & KUI_ASKS_MENU) != 0;
        if (!asks)
            return -ENOSYS;
        if (menu_request(ui, i, n->r.x, n->r.y + n->r.h, source, agent))
            return 0;
        return ui->msg_count == KUI_MAX_MESSAGES ? -ENOSPC : -ENOSYS;   /* full, or no msg */
    }
    default:
        return -ENOSYS;
    }
}

/* ------------------------------------------------------------- agents -- */

static int act_value_inner(kui_ui *ui, kui_id id, int64_t value, enum kui_source source,
                           uint32_t agent);
static int act_choose_inner(kui_ui *ui, kui_id list, uint32_t what, int64_t value, int64_t last,
                            enum kui_source source, uint32_t agent);

int kui_set_agents(kui_ui *ui, enum kui_agents mode)
{
    if (ui == NULL || mode > KUI_AGENTS_OFF)
        return -EINVAL;
    if (ui->agents != mode) {
        ui->agents = mode;
        kui__changed(ui);               /* the meaning tree says it */
    }
    return 0;
}

enum kui_agents kui_agents(const kui_ui *ui)
{
    return ui->agents;
}

const char *kui_refusal(const kui_ui *ui)
{
    return ui->refusal != NULL ? ui->refusal : "";
}

void kui_set_agent_watch(kui_ui *ui, kui_agent_watch_fn watch, void *user)
{
    ui->agent_watch = watch;
    ui->agent_watch_user = watch != NULL ? user : NULL;
}

/* The element, or a container around it, is the person's alone. */
bool kui__person_only(const struct kui_ui *ui, int32_t i)
{
    for (; i != KUI_NONE; i = ui->nodes[i].parent)
        if (ui->nodes[i].p.flags & KUI_PERSON_ONLY)
            return true;
    return false;
}

/* Could the person reach node i now, with the pointer or the keys? Not
 * behind a dialog (modal: it takes every point and every key), and not
 * in the window behind an open pop-up (a menu, a drop-down, a flyout: a
 * press outside it only closes it). An agent gets no more than that: it
 * must not press, type into or choose in what the person can't see to
 * use - e.g. queue a paste behind a question, then answer it elsewhere. */
static bool person_could_reach(const struct kui_ui *ui, int32_t i)
{
    int32_t floor_k = -1;               /* the highest dialog's place, if any */
    bool popup = false;
    for (uint32_t k = 0; k < ui->layer_count; k++) {
        const struct kui_node *layer = &ui->nodes[ui->layers[k]];
        if (!layer_takes_keys(layer))
            continue;
        popup = true;
        if (layer->p.variant == KUI_LAYER_DIALOG)
            floor_k = (int32_t)k;
    }
    if (!popup)
        return true;
    int32_t l = ui->nodes[i].in_layer;
    if (l == KUI_NONE)
        return false;                   /* the window, behind the pop-up */
    for (uint32_t k = 0; k < ui->layer_count; k++)
        if (ui->layers[k] == l)
            return kui__layer_takes_input(&ui->nodes[l]) && (int32_t)k >= floor_k;
    return false;
}

/* The agent rules, before the rules every source has: 0, or the refusal
 * (and its words in ui->refusal). An element that isn't there is left to
 * the call itself (-ENOENT). */
static int agent_gate(struct kui_ui *ui, kui_id id, enum kui_source source)
{
    if (source != KUI_SOURCE_AGENT)
        return 0;
    /* K539: a root program's window is the person's alone - the one place
     * agent input enters a window (agents have no window-manager
     * connection at all: their lot refuses SYS_PORT_LOOKUP). */
    if (ui->as_root) {
        ui->refusal = "agents never act in a window of a program running as root";
        return -EACCES;
    }
    if (ui->agents == KUI_AGENTS_OFF) {
        ui->refusal = "agents are off in this window";
        return -EACCES;
    }
    if (ui->agents == KUI_AGENTS_PAUSED) {
        ui->refusal = "agents are paused in this window";
        return -EAGAIN;
    }
    int32_t i = ui->building ? KUI_NONE : node_of(ui, id);
    if (i != KUI_NONE && kui__person_only(ui, i)) {
        ui->refusal = "the element is for the person only";
        return -EACCES;
    }
    if (i != KUI_NONE && !person_could_reach(ui, i)) {
        ui->refusal = "the element is behind an open dialog or menu: only what is on top can "
                      "be used";
        return -EACCES;
    }
    return 0;
}

/* The words for a refusal the call itself made. */
static const char *refusal_words(const struct kui_ui *ui, kui_id id, int r)
{
    switch (r) {
    case 0:       return "";
    case -EINVAL: return "the request is not valid";
    case -ENOENT: return "no such element in the window now";
    case -EPERM: {
        int32_t i = ui->building ? KUI_NONE : node_of(ui, id);
        if (i != KUI_NONE && ui->nodes[i].kind == KUI_PASSWORD)
            return "a password box takes only the person's own typing";
        return "the element is disabled";
    }
    case -ENOSYS: return "the element has no such action";
    case -ERANGE: return "the value is out of the element's range";
    case -E2BIG:  return "the text is longer than the box takes";
    case -ENOSPC: return "the window is busy: its message queue is full";
    case -ENOMEM: return "out of memory";
    default:      return "refused";
    }
}

/* After a kui_act* call: its words, and the watcher told of an agent's. */
static int acted(struct kui_ui *ui, int r, bool gated, enum kui_source source, uint32_t agent,
                 const struct kui_agent_act *what)
{
    if (!gated)
        ui->refusal = refusal_words(ui, what->element, r);
    if (source == KUI_SOURCE_AGENT && ui->agent_watch != NULL) {
        struct kui_agent_act a = *what;
        a.size = sizeof a;
        a.agent = agent;
        a.result = r;
        a.refusal = kui_refusal(ui);
        ui->agent_watch(ui->agent_watch_user, &a);
    }
    return r;
}

int kui_act(kui_ui *ui, kui_id id, enum kui_action action, enum kui_source source,
            uint32_t agent)
{
    int r = agent_gate(ui, id, source);
    bool gated = r < 0;
    if (!gated)
        r = act_inner(ui, id, action, source, agent);
    struct kui_agent_act a = { .kind = KUI_AGENT_ACT, .element = id, .action = action };
    return acted(ui, r, gated, source, agent, &a);
}

int kui_act_value(kui_ui *ui, kui_id id, int64_t value, enum kui_source source, uint32_t agent)
{
    int r = agent_gate(ui, id, source);
    bool gated = r < 0;
    if (!gated)
        r = act_value_inner(ui, id, value, source, agent);
    struct kui_agent_act a = { .kind = KUI_AGENT_ACT_VALUE, .element = id, .value = value };
    return acted(ui, r, gated, source, agent, &a);
}

int kui_act_choose(kui_ui *ui, kui_id list, uint32_t what, int64_t value, int64_t last,
                   enum kui_source source, uint32_t agent)
{
    int r = agent_gate(ui, list, source);
    bool gated = r < 0;
    if (!gated)
        r = act_choose_inner(ui, list, what, value, last, source, agent);
    struct kui_agent_act a = { .kind = KUI_AGENT_ACT_CHOOSE, .element = list, .action = what,
                               .value = value, .last = last };
    return acted(ui, r, gated, source, agent, &a);
}

int kui_act_text(kui_ui *ui, kui_id id, const char *text, size_t length, enum kui_source source,
                 uint32_t agent)
{
    int r = agent_gate(ui, id, source);
    bool gated = r < 0;
    if (!gated)
        r = kui__act_text(ui, id, text, length, source, agent);
    struct kui_agent_act a = { .kind = KUI_AGENT_ACT_TEXT, .element = id,
                               .value = (int64_t)length };
    return acted(ui, r, gated, source, agent, &a);
}

/* -------------------------------------------------------- looking back -- */

bool kui_rect_of(const kui_ui *ui, kui_id id, struct gfx_rect *out)
{
    int32_t i = node_of(ui, id);
    if (i == KUI_NONE)
        return false;
    *out = ui->nodes[i].r;
    return true;
}

int kui_reveal(kui_ui *ui, kui_id id)
{
    int32_t i = node_of(ui, id);
    if (i == KUI_NONE)
        return -ENOENT;
    if (reveal(ui, i))
        diff_more(ui);
    return 0;
}

kui_id kui_focused(const kui_ui *ui)
{
    return ui->focus;
}

int kui_list_reveal(kui_ui *ui, kui_id list, uint32_t index)
{
    if (ui == NULL || list == 0)
        return -EINVAL;
    ui->reveal_list = list;
    ui->reveal_index = index;
    return 0;
}

int kui_focus_soon(kui_ui *ui, kui_id id)
{
    if (ui == NULL || id == 0)
        return -EINVAL;
    int32_t i = node_of(ui, id);
    int32_t top = top_layer(ui);
    if (i != KUI_NONE && ui->ended && (top == KUI_NONE || within(ui, i, top))) {
        if (kui__focusable(&ui->nodes[i]) && ui->focus != id) {
            if (ui->focus != 0)
                kui__edit_leave(ui, ui->focus);
            ui->focus = id;
            ui->focus_visible = true;
            reveal(ui, i);
            diff_more(ui);
        }
        ui->focus_soon = 0;
        return 0;
    }
    ui->focus_soon = id;
    return 0;
}

void kui_frame_points(const kui_ui *ui, int32_t *width, int32_t *height)
{
    uint32_t scale = ui->scale > 0 ? ui->scale : 100;
    if (width != NULL)
        *width = (int32_t)((int64_t)ui->width * 100 / scale);
    if (height != NULL)
        *height = (int32_t)((int64_t)ui->height * 100 / scale);
}

uint32_t kui_element_count(const kui_ui *ui)
{
    return ui->ended ? ui->node_count : 0;
}

static int act_value_inner(kui_ui *ui, kui_id id, int64_t value, enum kui_source source, uint32_t agent)
{
    if (source > KUI_SOURCE_AGENT)
        return -EINVAL;
    int32_t i = node_of(ui, id);
    if (i == KUI_NONE || ui->building)
        return -ENOENT;
    const struct kui_node *n = &ui->nodes[i];
    if (n->p.flags & KUI_DISABLED)
        return -EPERM;
    if ((n->kind != KUI_SLIDER && n->kind != KUI_SPLITTER && n->kind != KUI_LIST &&
         n->kind != KUI_CALENDAR && n->kind != KUI_SHAREBAR && n->kind != KUI_SPINBOX) ||
        n->p.msg == 0)
        return -ENOSYS;
    if (n->kind == KUI_SHAREBAR) {      /* choose a share by its place */
        if (value < 0 || value >= share_count(ui, i))
            return -ERANGE;
        return sharebar_choose(ui, i, (int32_t)value, source, agent) ? 0 : -ENOSPC;
    }
    if (n->kind == KUI_CALENDAR) {      /* choose a date */
        if (value < (int64_t)INT32_MIN || value > (int64_t)INT32_MAX ||
            !kui_date_valid((int32_t)value))
            return -ERANGE;
        return calendar_choose(ui, i, (int32_t)value, source, agent) ? 0 : -ENOSPC;
    }
    if (value < (int64_t)INT32_MIN || value > (int64_t)INT32_MAX)
        return -ERANGE;
    if (n->kind == KUI_SPINBOX)         /* K566: as if typed and Enter pressed */
        return kui__spin_set(ui, i, value, source, agent);
    if (n->kind == KUI_LIST) {          /* choose an item */
        if (value < 0 || value >= (int64_t)n->p.count)
            return -ERANGE;
        /* 1.1: and bring it into sight, as the keys do (Search's arrows in
         * its search box; an agent's choice the person should see) */
        (void)list_reveal(ui, i, (uint32_t)value);     /* (its message re-describes) */
        return list_choose(ui, i, (uint32_t)value, KUI_WHAT_PRESS, source, agent) ? 0 : -ENOSPC;
    }
    ui->slid = 0;
    return slide(ui, i, n->kind == KUI_SPLITTER ? split_clamp(ui, n, value) : clamp_value(n, value),
                 source, agent) ? 0 : -ENOSPC;
}

static int act_choose_inner(kui_ui *ui, kui_id list, uint32_t what, int64_t value, int64_t last,
                   enum kui_source source, uint32_t agent)
{
    if (source > KUI_SOURCE_AGENT)
        return -EINVAL;
    int32_t l = node_of(ui, list);
    if (l == KUI_NONE || ui->building)
        return -ENOENT;
    const struct kui_node *n = &ui->nodes[l];
    if (n->p.flags & KUI_DISABLED)
        return -EPERM;
    bool multi = (n->p.flags & KUI_MULTI) != 0;
    if (n->kind != KUI_LIST || n->p.msg == 0 || what > KUI_WHAT_CURRENT ||
        what == KUI_WHAT_EXPAND || what == KUI_WHAT_COLLAPSE || what == KUI_WHAT_CLOSE ||
        (!multi && what != KUI_WHAT_PRESS && what != KUI_WHAT_ACTIVATE))
        return -ENOSYS;
    bool range = what == KUI_WHAT_RANGE || what == KUI_WHAT_RANGE_ADD;
    if (what != KUI_WHAT_ALL && (value < 0 || value >= (int64_t)n->p.count))
        return -ERANGE;
    if (range && (last < 0 || last >= (int64_t)n->p.count))
        return -ERANGE;
    bool sent = range ? list_range(ui, l, (uint32_t)value, (uint32_t)last, what, source, agent)
                      : list_choose(ui, l, what == KUI_WHAT_ALL ? 0 : (uint32_t)value, what,
                                    source, agent);
    if (sent && multi && (what == KUI_WHAT_PRESS || what == KUI_WHAT_TOGGLE))
        kui__record(ui, n)->anchor = (uint32_t)value + 1;
    return sent ? 0 : -ENOSPC;
}

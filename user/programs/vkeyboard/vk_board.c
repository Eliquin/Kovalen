/*
 * vk_board.c - the Virtual Keyboard's boards, their geometry, the labels
 * from the person's layout, and what clicks send (vk_board.h says what
 * and why). Pure code: built into /bin/vkeyboard and into the host check
 * tests/host/vkeyboard_test.c with the sanitizers.
 */
#include "vk_board.h"
#include "input/keymap.h"

/* ------------------------------------------------------------ building -- */

struct builder {
    struct vk_board *b;
    int32_t open[VK_DEPTH_MAX];         /* the containers open, innermost last */
    uint32_t depth;
};

static int32_t add_node(struct builder *u, uint8_t type, uint16_t weight)
{
    struct vk_board *b = u->b;
    if (b->node_count == VK_NODES_MAX) {
        b->broken = true;
        return -1;
    }
    if (u->depth > 0) {
        struct vk_node *parent = &b->nodes[u->open[u->depth - 1]];
        if (parent->children == UINT8_MAX) {
            b->broken = true;
            return -1;
        }
        parent->children++;
    }
    int32_t at = (int32_t)b->node_count++;
    b->nodes[at] = (struct vk_node){ .type = type, .weight = weight };
    return at;
}

static void open_box(struct builder *u, uint8_t type, uint16_t weight)
{
    int32_t at = add_node(u, type, weight);
    if (at < 0 || u->depth == VK_DEPTH_MAX) {
        u->b->broken = true;
        return;
    }
    u->open[u->depth++] = at;
}

static void row(struct builder *u, uint16_t weight)    { open_box(u, VK_N_ROW, weight); }
static void column(struct builder *u, uint16_t weight) { open_box(u, VK_N_COLUMN, weight); }

static void end(struct builder *u)
{
    if (u->depth == 0)
        u->b->broken = true;
    else
        u->depth--;
}

static void gap(struct builder *u, uint16_t weight)
{
    (void)add_node(u, VK_N_GAP, weight);
}

static struct vk_key *key(struct builder *u, uint16_t weight, uint8_t code, uint8_t kind,
                          const char *word, const char *name)
{
    struct vk_board *b = u->b;
    if (b->key_count == VK_KEYS_MAX) {
        b->broken = true;
        static struct vk_key spare;     /* a sink: the board is marked broken */
        return &spare;
    }
    int32_t at = add_node(u, VK_N_KEY, weight);
    if (at < 0) {
        static struct vk_key spare2;
        return &spare2;
    }
    b->nodes[at].key = (uint16_t)b->key_count;
    struct vk_key *k = &b->keys[b->key_count++];
    *k = (struct vk_key){ .code = code, .kind = kind, .word = word,
                          .name = name != NULL ? name : word };
    return k;
}

/* A key of the layout's (its label comes from the keymap). */
static void ch(struct builder *u, uint16_t weight, uint8_t code)
{
    (void)key(u, weight, code, VK_CHAR, NULL, NULL);
}

static struct vk_key *iconic(struct builder *u, uint16_t weight, uint8_t code, uint8_t kind,
                             const char *word, const char *name, uint8_t icon)
{
    struct vk_key *k = key(u, weight, code, kind, word, name);
    k->icon = icon;
    return k;
}

static const uint8_t number_row[13] = {
    KEY_GRAVE, KEY_1, KEY_2, KEY_3, KEY_4, KEY_5, KEY_6, KEY_7, KEY_8, KEY_9, KEY_0,
    KEY_MINUS, KEY_EQUAL,
};
static const uint8_t top_row[12] = {
    KEY_Q, KEY_W, KEY_E, KEY_R, KEY_T, KEY_Y, KEY_U, KEY_I, KEY_O, KEY_P,
    KEY_LEFT_BRACKET, KEY_RIGHT_BRACKET,
};
static const uint8_t home_row[11] = {
    KEY_A, KEY_S, KEY_D, KEY_F, KEY_G, KEY_H, KEY_J, KEY_K, KEY_L, KEY_SEMICOLON,
    KEY_APOSTROPHE,
};
static const uint8_t bottom_row[10] = {
    KEY_Z, KEY_X, KEY_C, KEY_V, KEY_B, KEY_N, KEY_M, KEY_COMMA, KEY_PERIOD, KEY_SLASH,
};

static const char *const f_names[12] = {
    "F1", "F2", "F3", "F4", "F5", "F6", "F7", "F8", "F9", "F10", "F11", "F12",
};

/* The main block: 60 quarters wide, five rows of 4; `weight` along the
 * container it is in (its height in a column, its width in a row). */
static void main_block(struct builder *u, uint16_t weight, bool docked, bool iso)
{
    column(u, weight);
    row(u, 4);
    for (int i = 0; i < 13; i++) {
        uint16_t w = 4;
        ch(u, w, number_row[i]);
        if (docked && i >= 1) {             /* Fn: 1..= are F1..F12 */
            struct vk_key *k = &u->b->keys[u->b->key_count - 1];
            k->fn_code = (uint8_t)(KEY_F1 + i - 1);
            k->fn_word = f_names[i - 1];
        }
    }
    struct vk_key *bk = iconic(u, 8, KEY_BACKSPACE, VK_WORD, "Backspace", NULL,
                               VK_ICON_BACKSPACE);
    if (docked) {
        bk->fn_code = KEY_DELETE;
        bk->fn_word = "Del";
    }
    end(u);
    row(u, 4);
    (void)iconic(u, 6, KEY_TAB, VK_WORD, "Tab", NULL, VK_ICON_TAB);
    for (int i = 0; i < 12; i++) {
        ch(u, 4, top_row[i]);
        if (docked && top_row[i] == KEY_P) {
            struct vk_key *k = &u->b->keys[u->b->key_count - 1];
            k->fn_code = KEY_PRINT_SCREEN;
            k->fn_word = "PrtSc";
        }
    }
    ch(u, 6, KEY_BACKSLASH);
    if (docked) {
        struct vk_key *k = &u->b->keys[u->b->key_count - 1];
        k->fn_code = KEY_INSERT;
        k->fn_word = "Ins";
    }
    end(u);
    row(u, 4);
    (void)key(u, 7, KEY_CAPS_LOCK, VK_LOCK, "Caps Lock", NULL);
    for (int i = 0; i < 11; i++)
        ch(u, 4, home_row[i]);
    (void)iconic(u, 9, KEY_ENTER, VK_WORD, "Enter", NULL, VK_ICON_ENTER);
    end(u);
    row(u, 4);
    if (iso) {
        (void)iconic(u, 5, KEY_LEFT_SHIFT, VK_MOD, "Shift", "Left Shift", VK_ICON_SHIFT);
        ch(u, 4, KEY_102ND);
    } else {
        (void)iconic(u, 9, KEY_LEFT_SHIFT, VK_MOD, "Shift", "Left Shift", VK_ICON_SHIFT);
    }
    for (int i = 0; i < 10; i++)
        ch(u, 4, bottom_row[i]);
    (void)iconic(u, 11, KEY_RIGHT_SHIFT, VK_MOD, "Shift", "Right Shift", VK_ICON_SHIFT);
    end(u);
    row(u, 4);
    (void)key(u, 5, KEY_LEFT_CTRL, VK_MOD, "Ctrl", "Left Ctrl");
    (void)iconic(u, 5, KEY_LEFT_SUPER, VK_MOD, NULL, "Left Super", VK_ICON_SUPER);
    (void)key(u, 5, KEY_LEFT_ALT, VK_MOD, "Alt", "Left Alt");
    (void)key(u, 25, KEY_SPACE, VK_WORD, "", "Space");
    (void)key(u, 5, KEY_RIGHT_ALT, VK_MOD, "AltGr", "Right Alt");
    /* docked (picture C): Super, then Fn in place of Menu (the Menu key
     * is in the docked board's small cluster) */
    (void)iconic(u, 5, KEY_RIGHT_SUPER, VK_MOD, NULL, "Right Super", VK_ICON_SUPER);
    if (docked)
        (void)key(u, 5, 0, VK_FN, "Fn", "Fn");
    else
        (void)iconic(u, 5, KEY_MENU, VK_WORD, NULL, "Menu", VK_ICON_MENU);
    (void)key(u, 5, KEY_RIGHT_CTRL, VK_MOD, "Ctrl", "Right Ctrl");
    end(u);
    end(u);
}

static void arrows(struct builder *u)
{
    row(u, 4);
    gap(u, 4);
    (void)iconic(u, 4, KEY_UP, VK_WORD, NULL, "Up", VK_ICON_UP);
    gap(u, 4);
    end(u);
    row(u, 4);
    (void)iconic(u, 4, KEY_LEFT, VK_WORD, NULL, "Left", VK_ICON_LEFT);
    (void)iconic(u, 4, KEY_DOWN, VK_WORD, NULL, "Down", VK_ICON_DOWN);
    (void)iconic(u, 4, KEY_RIGHT, VK_WORD, NULL, "Right", VK_ICON_RIGHT);
    end(u);
}

static void word3(struct builder *u, uint8_t a, const char *wa, const char *na, uint8_t b,
                  const char *wb, const char *nb, uint8_t c, const char *wc, const char *nc)
{
    row(u, 4);
    (void)key(u, 4, a, a == KEY_SCROLL_LOCK ? VK_LOCK : VK_WORD, wa, na);
    (void)key(u, 4, b, b == KEY_SCROLL_LOCK ? VK_LOCK : VK_WORD, wb, nb);
    if (c == KEY_MENU)
        (void)iconic(u, 4, c, VK_WORD, NULL, nc, VK_ICON_MENU);
    else
        (void)key(u, 4, c, c == KEY_SCROLL_LOCK ? VK_LOCK : VK_WORD, wc, nc);
    end(u);
}

static struct vk_key *pad(struct builder *u, uint16_t weight, uint8_t code, const char *off,
                          const char *name)
{
    struct vk_key *k = key(u, weight, code, VK_PAD, NULL, name);
    k->pad_off = off;
    return k;
}

/* The number pad: 16 quarters wide, 20 high. */
static void number_pad(struct builder *u)
{
    row(u, 4);
    (void)key(u, 4, KEY_NUM_LOCK, VK_LOCK, "Num", "Num Lock");
    (void)pad(u, 4, KEY_KP_SLASH, NULL, "Keypad /");
    (void)pad(u, 4, KEY_KP_STAR, NULL, "Keypad *");
    (void)pad(u, 4, KEY_KP_MINUS, NULL, "Keypad -");
    end(u);
    row(u, 16);
    column(u, 12);
    row(u, 4);
    (void)pad(u, 4, KEY_KP_7, "Home", "Keypad 7");
    (void)pad(u, 4, KEY_KP_8, NULL, "Keypad 8");
    (void)pad(u, 4, KEY_KP_9, "PgUp", "Keypad 9");
    end(u);
    row(u, 4);
    (void)pad(u, 4, KEY_KP_4, NULL, "Keypad 4");
    (void)pad(u, 4, KEY_KP_5, NULL, "Keypad 5");
    (void)pad(u, 4, KEY_KP_6, NULL, "Keypad 6");
    end(u);
    row(u, 4);
    (void)pad(u, 4, KEY_KP_1, "End", "Keypad 1");
    (void)pad(u, 4, KEY_KP_2, NULL, "Keypad 2");
    (void)pad(u, 4, KEY_KP_3, "PgDn", "Keypad 3");
    end(u);
    row(u, 4);
    (void)pad(u, 8, KEY_KP_0, "Ins", "Keypad 0");
    (void)pad(u, 4, KEY_KP_PERIOD, "Del", "Keypad .");
    end(u);
    end(u);
    column(u, 4);
    (void)pad(u, 8, KEY_KP_PLUS, NULL, "Keypad +");
    (void)key(u, 8, KEY_KP_ENTER, VK_WORD, "Enter", "Keypad Enter");
    end(u);
    end(u);
}

void vk_board_build(struct vk_board *b, bool docked, bool numpad, bool iso)
{
    for (size_t i = 0; i < sizeof *b; i++)
        ((unsigned char *)b)[i] = 0;
    b->docked = docked;
    b->numpad = numpad;
    b->iso = iso;
    struct builder u = { .b = b };
    row(&u, 0);                             /* the root: fills the board's room */
    if (!docked) {
        column(&u, 60);
        row(&u, 4);
        (void)key(&u, 4, KEY_ESCAPE, VK_WORD, "Esc", "Escape");
        gap(&u, 4);
        for (int i = 0; i < 12; i++) {
            (void)key(&u, 4, (uint8_t)(KEY_F1 + i), VK_FKEY, f_names[i], f_names[i]);
            if (i == 3 || i == 7)
                gap(&u, 2);
        }
        end(&u);
        gap(&u, 1);
        main_block(&u, 20, false, iso);     /* five rows of 4, under the F row */
        end(&u);
        gap(&u, 1);
        column(&u, 12);
        word3(&u, KEY_PRINT_SCREEN, "PrtSc", "Print Screen", KEY_SCROLL_LOCK, "ScrLk",
              "Scroll Lock", KEY_PAUSE, "Pause", "Pause");
        gap(&u, 1);
        word3(&u, KEY_INSERT, "Ins", "Insert", KEY_HOME, "Home", "Home", KEY_PAGE_UP, "PgUp",
              "Page Up");
        word3(&u, KEY_DELETE, "Del", "Delete", KEY_END, "End", "End", KEY_PAGE_DOWN, "PgDn",
              "Page Down");
        gap(&u, 4);
        arrows(&u);
        end(&u);
        if (numpad) {
            gap(&u, 1);
            column(&u, 16);
            gap(&u, 5);
            number_pad(&u);
            end(&u);
        }
        b->width_q = numpad ? 60 + 1 + 12 + 1 + 16 : 60 + 1 + 12;
        b->height_q = 25;
    } else {
        main_block(&u, 60, true, iso);
        gap(&u, 2);
        column(&u, 12);
        word3(&u, KEY_ESCAPE, "Esc", "Escape", KEY_HOME, "Home", "Home", KEY_END, "End", "End");
        word3(&u, KEY_DELETE, "Del", "Delete", KEY_PAGE_UP, "PgUp", "Page Up", KEY_PAGE_DOWN,
              "PgDn", "Page Down");
        word3(&u, KEY_INSERT, "Ins", "Insert", KEY_PRINT_SCREEN, "PrtSc", "Print Screen",
              KEY_MENU, NULL, "Menu");
        arrows(&u);
        end(&u);
        if (numpad) {
            gap(&u, 2);
            column(&u, 16);
            number_pad(&u);
            end(&u);
        }
        b->width_q = numpad ? 60 + 2 + 12 + 2 + 16 : 60 + 2 + 12;
        b->height_q = 20;
    }
    end(&u);
    if (u.depth != 0)
        b->broken = true;
}

bool vk_layout_iso(const struct keymap *map)
{
    /* The US table gives KEY_102ND the backslash too (an ISO keyboard
     * used with it): a key of its own only where it types something the
     * backslash key doesn't. */
    if (map == NULL)
        return false;
    uint32_t extra = keymap_level(map, KEY_102ND, 0, NULL);
    return extra != 0 && extra != keymap_level(map, KEY_BACKSLASH, 0, NULL);
}

int vk_board_find(const struct vk_board *b, uint32_t code)
{
    for (uint32_t i = 0; i < b->key_count; i++)
        if (b->keys[i].code == code && code != 0)
            return (int)i;
    return -1;
}

/* ------------------------------------------------------------ geometry -- */

/* Lay out node `at` in r; returns the index after its subtree. The
 * toolkit's rule (user/kui/layout.c share()): along a row or a column,
 * child i's far edge is space * (weights up to and including i) / (all
 * the weights), so the pixels a division leaves spread one at a time;
 * across, every child fills its container. */
static uint32_t place(const struct vk_board *b, uint32_t at, struct vk_rect r,
                      struct vk_rect *out, uint32_t depth)
{
    if (at >= b->node_count)
        return b->node_count;
    const struct vk_node *n = &b->nodes[at];
    if (n->type == VK_N_KEY) {
        if (n->key < b->key_count)
            out[n->key] = r;
        return at + 1;
    }
    if (n->type == VK_N_GAP || depth >= VK_DEPTH_MAX)
        return at + 1;
    bool across = n->type == VK_N_ROW;
    /* the weights of the direct children */
    int64_t weights = 0;
    uint32_t c = at + 1;
    for (uint32_t i = 0; i < n->children && c < b->node_count; i++) {
        weights += b->nodes[c].weight != 0 ? b->nodes[c].weight : 1;
        /* past the child's subtree (pre-order: a node, then its children) */
        uint32_t open = 1, k = c;
        while (open > 0 && k < b->node_count) {
            open += b->nodes[k].children;
            open--;
            k++;
        }
        c = k;
    }
    int64_t space = across ? r.w : r.h;
    if (space < 0)
        space = 0;
    int64_t before = 0, edge = 0;
    c = at + 1;
    for (uint32_t i = 0; i < n->children && c < b->node_count; i++) {
        before += b->nodes[c].weight != 0 ? b->nodes[c].weight : 1;
        int64_t next = weights > 0 ? space * before / weights : 0;
        struct vk_rect cr = r;
        if (across) {
            cr.x = r.x + (int32_t)edge;
            cr.w = (int32_t)(next - edge);
        } else {
            cr.y = r.y + (int32_t)edge;
            cr.h = (int32_t)(next - edge);
        }
        edge = next;
        c = place(b, c, cr, out, depth + 1);
    }
    return c;
}

void vk_board_place(const struct vk_board *b, struct vk_rect area, struct vk_rect *out)
{
    for (uint32_t i = 0; i < b->key_count; i++)
        out[i] = (struct vk_rect){ 0, 0, 0, 0 };
    if (b->node_count > 0)
        (void)place(b, 0, area, out, 0);
}

int vk_board_hit(const struct vk_board *b, const struct vk_rect *places, int32_t x, int32_t y)
{
    for (uint32_t i = 0; i < b->key_count; i++) {
        const struct vk_rect *r = &places[i];
        if (x >= r->x && y >= r->y && x < r->x + r->w && y < r->y + r->h)
            return (int)i;
    }
    return -1;
}

/* -------------------------------------------------------------- labels -- */

size_t vk_utf8(uint32_t c, char out[4])
{
    if (c < 0x80) {
        out[0] = (char)c;
        return 1;
    }
    if (c < 0x800) {
        out[0] = (char)(0xC0 | (c >> 6));
        out[1] = (char)(0x80 | (c & 0x3F));
        return 2;
    }
    if (c >= 0xD800 && c <= 0xDFFF)
        return 0;
    if (c < 0x10000) {
        out[0] = (char)(0xE0 | (c >> 12));
        out[1] = (char)(0x80 | ((c >> 6) & 0x3F));
        out[2] = (char)(0x80 | (c & 0x3F));
        return 3;
    }
    if (c < 0x110000) {
        out[0] = (char)(0xF0 | (c >> 18));
        out[1] = (char)(0x80 | ((c >> 12) & 0x3F));
        out[2] = (char)(0x80 | ((c >> 6) & 0x3F));
        out[3] = (char)(0x80 | (c & 0x3F));
        return 4;
    }
    return 0;
}

static void put_text(char *out, const char *text)
{
    size_t i = 0;
    for (; text != NULL && text[i] != '\0' && i < 15; i++)
        out[i] = text[i];
    out[i] = '\0';
}

static void put_char(char *out, uint32_t c)
{
    size_t n = c >= 0x20 ? vk_utf8(c, out) : 0;
    out[n] = '\0';
}

void vk_key_label(const struct vk_key *k, const struct keymap *map,
                  const struct vk_view_state *v, char *out, char *small)
{
    out[0] = small[0] = '\0';
    if (v->fn && k->fn_word != NULL) {
        put_text(out, k->fn_word);
        return;
    }
    switch (k->kind) {
    case VK_CHAR: {
        if (map == NULL)
            return;
        unsigned base = v->altgr && keymap_has_altgr(map) ? 2 : 0;
        uint32_t plain = keymap_level(map, k->code, base, NULL);
        uint32_t shifted = keymap_level(map, k->code, base + 1, NULL);
        if (plain == 0 && base == 2) {      /* nothing on AltGr: the key's own */
            base = 0;
            plain = keymap_level(map, k->code, 0, NULL);
            shifted = keymap_level(map, k->code, 1, NULL);
        }
        /* A letter (one that has a capital that is its shifted level)
         * follows Caps Lock; other characters only Shift - the kernel's
         * rule (keymap.c). */
        bool letter = keymap_upper(plain) != plain && keymap_upper(plain) == shifted;
        bool up = v->shift != (v->caps && letter);
        if (letter) {
            put_char(out, up ? shifted : plain);
        } else {
            put_char(out, v->shift ? (shifted != 0 ? shifted : plain) : plain);
            if (shifted != 0 && shifted != plain)
                put_char(small, v->shift ? plain : shifted);
        }
        return;
    }
    case VK_PAD: {
        static const char digits[] = "0123456789";
        char main_label[4] = "";
        switch (k->code) {
        case KEY_KP_SLASH:  put_text(main_label, "/"); break;
        case KEY_KP_STAR:   put_text(main_label, "*"); break;
        case KEY_KP_MINUS:  put_text(main_label, "-"); break;
        case KEY_KP_PLUS:   put_text(main_label, "+"); break;
        case KEY_KP_PERIOD: put_char(main_label, map != NULL ? keymap_keypad_decimal(map) : '.');
                            break;
        case KEY_KP_0:      main_label[0] = digits[0]; main_label[1] = '\0'; break;
        default:
            if (k->code >= KEY_KP_1 && k->code <= KEY_KP_9) {
                main_label[0] = digits[k->code - KEY_KP_1 + 1];
                main_label[1] = '\0';
            }
            break;
        }
        if (k->pad_off != NULL && !v->num) {
            put_text(out, k->pad_off);      /* Num Lock off: the other use */
            put_text(small, main_label);
        } else {
            put_text(out, main_label);
            if (k->pad_off != NULL)
                put_text(small, k->pad_off);
        }
        return;
    }
    case VK_MOD:
        if (k->code == KEY_RIGHT_ALT && (map == NULL || !keymap_has_altgr(map))) {
            put_text(out, "Alt");
            return;
        }
        put_text(out, k->word);
        return;
    default:
        put_text(out, k->word);
        return;
    }
}

/* -------------------------------------------------------------- clicks -- */

const uint8_t vk_mod_codes[VK_MODS] = {
    KEY_LEFT_SHIFT, KEY_RIGHT_SHIFT, KEY_LEFT_CTRL, KEY_RIGHT_CTRL,
    KEY_LEFT_ALT, KEY_RIGHT_ALT, KEY_LEFT_SUPER, KEY_RIGHT_SUPER,
};
static const uint32_t mod_bits[VK_MODS] = {
    MOD_LEFT_SHIFT, MOD_RIGHT_SHIFT, MOD_LEFT_CTRL, MOD_RIGHT_CTRL,
    MOD_LEFT_ALT, MOD_RIGHT_ALT, MOD_LEFT_SUPER, MOD_RIGHT_SUPER,
};

int vk_mod_index(uint32_t code)
{
    for (int i = 0; i < VK_MODS; i++)
        if (vk_mod_codes[i] == code)
            return i;
    return -1;
}

void vk_engine_init(struct vk_engine *e, bool sticky, vk_emit_fn emit, void *user)
{
    *e = (struct vk_engine){ .sticky = sticky, .emit = emit, .user = user };
}

static void send(struct vk_engine *e, uint32_t code, uint32_t action)
{
    if (e->emit != NULL && code != 0)
        e->emit(e->user, code, action);
}

void vk_engine_down(struct vk_engine *e, const struct vk_key *k, bool double_click)
{
    if (k->kind == VK_FN) {
        if (double_click && e->fn == VK_LATCHED && e->sticky)
            e->fn = VK_LOCKED;
        else if (e->fn != VK_OFF)
            e->fn = VK_OFF;
        else
            e->fn = e->sticky ? VK_LATCHED : VK_LOCKED;
        return;
    }
    int m = vk_mod_index(k->code);
    if (m >= 0) {
        if (double_click && e->mods[m] == VK_LATCHED && e->sticky) {
            e->mods[m] = VK_LOCKED;         /* held until clicked again */
        } else if (e->mods[m] != VK_OFF) {
            e->mods[m] = VK_OFF;
            send(e, k->code, KEY_ACTION_RELEASE);
        } else {
            e->mods[m] = e->sticky ? VK_LATCHED : VK_LOCKED;
            send(e, k->code, KEY_ACTION_PRESS);
        }
        return;
    }
    if (e->down != 0)
        vk_engine_up(e);                    /* a second press before the release */
    uint32_t code = e->fn != VK_OFF && k->fn_code != 0 ? k->fn_code : k->code;
    if (code == 0)
        return;
    e->down = (uint8_t)code;
    send(e, code, KEY_ACTION_PRESS);
}

void vk_engine_up(struct vk_engine *e)
{
    if (e->down == 0)
        return;
    uint32_t code = e->down;
    e->down = 0;
    send(e, code, KEY_ACTION_RELEASE);
    bool lock_key = code == KEY_CAPS_LOCK || code == KEY_NUM_LOCK || code == KEY_SCROLL_LOCK;
    if (lock_key)
        return;                             /* a lock doesn't use up a latch */
    /* the key used up the latched modifiers (not the locked ones) */
    for (int i = 0; i < VK_MODS; i++)
        if (e->mods[i] == VK_LATCHED) {
            e->mods[i] = VK_OFF;
            send(e, vk_mod_codes[i], KEY_ACTION_RELEASE);
        }
    if (e->fn == VK_LATCHED)
        e->fn = VK_OFF;
}

bool vk_engine_can_repeat(const struct vk_engine *e)
{
    uint32_t c = e->down;
    return c != 0 && c != KEY_CAPS_LOCK && c != KEY_NUM_LOCK && c != KEY_SCROLL_LOCK &&
           vk_mod_index(c) < 0;
}

bool vk_engine_repeat(struct vk_engine *e)
{
    if (!vk_engine_can_repeat(e))
        return false;
    send(e, e->down, KEY_ACTION_REPEAT);
    return true;
}

void vk_engine_release_all(struct vk_engine *e)
{
    if (e->down != 0) {
        send(e, e->down, KEY_ACTION_RELEASE);
        e->down = 0;
    }
    for (int i = 0; i < VK_MODS; i++)
        if (e->mods[i] != VK_OFF) {
            e->mods[i] = VK_OFF;
            send(e, vk_mod_codes[i], KEY_ACTION_RELEASE);
        }
    e->fn = VK_OFF;
}

void vk_engine_sync(struct vk_engine *e, uint32_t modifiers)
{
    for (int i = 0; i < VK_MODS; i++)
        if (e->mods[i] != VK_OFF && !(modifiers & mod_bits[i]))
            e->mods[i] = VK_OFF;
}

void vk_engine_forget(struct vk_engine *e)
{
    for (int i = 0; i < VK_MODS; i++)
        e->mods[i] = VK_OFF;
    e->down = 0;
    e->fn = VK_OFF;
}

uint32_t vk_engine_modifiers(const struct vk_engine *e)
{
    uint32_t m = 0;
    for (int i = 0; i < VK_MODS; i++)
        if (e->mods[i] != VK_OFF)
            m |= mod_bits[i];
    return m;
}

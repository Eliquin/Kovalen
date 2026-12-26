/*
 * vkeyboard_test.c - the Virtual Keyboard's pure part (user/programs/
 * vkeyboard/vk_board.c) on the build machine, with the sanitizers: every
 * board is whole and fits its room without overlaps at many sizes, the
 * rows line up, clicking a key's centre finds that key and gaps find
 * none, the labels follow the layout (US, German with AltGr and dead
 * keys, an ISO key), and what clicks send - sticky keys, double clicks,
 * the toggle mode, Fn, repeat, letting go. `make vkeyboard-host-test`.
 */
#include <stdio.h>
#include <string.h>
#include "vk_board.h"
#include "input/keymap.h"

static int failures, checks;

#define CHECK(cond) do { checks++; if (!(cond)) { \
    fprintf(stderr, "vkeyboard_test.c:%d: CHECK(%s) failed\n", __LINE__, #cond); \
    failures++; } } while (0)

static struct vk_board board;
static struct vk_rect places[VK_KEYS_MAX];

static int key_index(uint32_t code)
{
    return vk_board_find(&board, code);
}

/* Every board: whole, the size it says, inside its room, no two keys
 * overlapping, every key at least a pixel, and a click on each key's
 * centre finds it. */
static void test_boards(void)
{
    static const struct { int32_t w, h; } rooms[] = {
        { 839, 287 }, { 1000, 300 }, { 413, 150 }, { 1920, 400 }, { 777, 233 }, { 1035, 288 },
        { 2900, 640 },
    };
    for (int docked = 0; docked < 2; docked++)
        for (int numpad = 0; numpad < 2; numpad++)
            for (int iso = 0; iso < 2; iso++) {
                vk_board_build(&board, docked, numpad, iso);
                CHECK(!board.broken);
                CHECK(board.key_count > 60 && board.key_count <= VK_KEYS_MAX);
                CHECK(board.width_q == (docked ? (numpad ? 92 : 74) : (numpad ? 90 : 73)));
                CHECK(board.height_q == (docked ? 20 : 25));
                CHECK((key_index(KEY_102ND) >= 0) == (bool)iso);
                CHECK((key_index(KEY_F1) >= 0) == !docked);
                CHECK((key_index(KEY_KP_5) >= 0) == (bool)numpad);
                for (size_t r = 0; r < sizeof rooms / sizeof rooms[0]; r++) {
                    struct vk_rect area = { 17, 41, rooms[r].w, rooms[r].h };
                    vk_board_place(&board, area, places);
                    for (uint32_t i = 0; i < board.key_count; i++) {
                        const struct vk_rect *a = &places[i];
                        CHECK(a->w > 0 && a->h > 0);
                        CHECK(a->x >= area.x && a->y >= area.y &&
                              a->x + a->w <= area.x + area.w && a->y + a->h <= area.y + area.h);
                        CHECK(vk_board_hit(&board, places, a->x + a->w / 2, a->y + a->h / 2) ==
                              (int)i);
                        for (uint32_t j = i + 1; j < board.key_count; j++) {
                            const struct vk_rect *b = &places[j];
                            bool apart = a->x + a->w <= b->x || b->x + b->w <= a->x ||
                                         a->y + a->h <= b->y || b->y + b->h <= a->y;
                            CHECK(apart);
                        }
                    }
                    /* the main block's rows end at the same edge (Backspace,
                     * \, Enter, right Shift, right Ctrl) */
                    int ends[] = { KEY_BACKSPACE, KEY_BACKSLASH, KEY_ENTER, KEY_RIGHT_SHIFT,
                                   KEY_RIGHT_CTRL };
                    const struct vk_rect *first = &places[key_index(ends[0])];
                    for (int e = 1; e < 5; e++) {
                        const struct vk_rect *o = &places[key_index(ends[e])];
                        CHECK(o->x + o->w == first->x + first->w);
                    }
                    /* outside: nothing; the gap left of Up: nothing */
                    CHECK(vk_board_hit(&board, places, area.x - 1, area.y) == -1);
                    CHECK(vk_board_hit(&board, places, area.x + area.w, area.y + area.h) == -1);
                    const struct vk_rect *up = &places[key_index(KEY_UP)];
                    CHECK(vk_board_hit(&board, places, up->x - 2, up->y + up->h / 2) == -1);
                    /* a letter key is about a 60th of the main block wide */
                    const struct vk_rect *q = &places[key_index(KEY_Q)];
                    int32_t expect = (int32_t)((int64_t)rooms[r].w * 4 / board.width_q);
                    CHECK(q->w >= expect - 2 && q->w <= expect + 2);
                }
            }
    /* the number pad's tall keys: + and Enter, each two rows high */
    vk_board_build(&board, false, true, false);
    struct vk_rect area = { 0, 0, 1035, 288 };
    vk_board_place(&board, area, places);
    const struct vk_rect *plus = &places[key_index(KEY_KP_PLUS)];
    const struct vk_rect *nine = &places[key_index(KEY_KP_9)];
    CHECK(plus->h >= 2 * nine->h - 1 && plus->h <= 2 * nine->h + 1);
    CHECK(places[key_index(KEY_KP_0)].w >= 2 * nine->w - 1);
    /* the function row sits above the number row, with Esc over ` */
    CHECK(places[key_index(KEY_ESCAPE)].x == places[key_index(KEY_GRAVE)].x);
    CHECK(places[key_index(KEY_ESCAPE)].y < places[key_index(KEY_GRAVE)].y);
}

static void label(const struct vk_key *k, const struct keymap *map, struct vk_view_state v,
                  const char *want, const char *want_small)
{
    char out[16], small[16];
    vk_key_label(k, map, &v, out, small);
    bool ok = strcmp(out, want) == 0 && (want_small == NULL || strcmp(small, want_small) == 0);
    checks++;
    if (!ok) {
        fprintf(stderr, "label of key %u: \"%s\"/\"%s\", expected \"%s\"/\"%s\"\n",
                (unsigned)k->code, out, small, want, want_small != NULL ? want_small : "*");
        failures++;
    }
}

static void test_labels(void)
{
    const struct keymap *us = keymap_find("us"), *de = keymap_find("de");
    CHECK(us != NULL && de != NULL);
    CHECK(!vk_layout_iso(us));
    CHECK(vk_layout_iso(keymap_find("uk")));
    CHECK(vk_layout_iso(de));
    vk_board_build(&board, false, true, false);
    const struct vk_key *a = &board.keys[key_index(KEY_A)];
    const struct vk_key *two = &board.keys[key_index(KEY_2)];
    const struct vk_key *y = &board.keys[key_index(KEY_Y)];
    const struct vk_key *q = &board.keys[key_index(KEY_Q)];
    const struct vk_key *grave = &board.keys[key_index(KEY_GRAVE)];
    const struct vk_key *ralt = &board.keys[key_index(KEY_RIGHT_ALT)];
    const struct vk_key *kp7 = &board.keys[key_index(KEY_KP_7)];
    const struct vk_key *kpdot = &board.keys[key_index(KEY_KP_PERIOD)];
    struct vk_view_state none = { 0 }, shift = { .shift = true }, caps = { .caps = true },
                         both = { .shift = true, .caps = true }, altgr = { .altgr = true },
                         num = { .num = true };
    label(a, us, none, "a", "");
    label(a, us, shift, "A", "");
    label(a, us, caps, "A", "");
    label(a, us, both, "a", "");
    label(two, us, none, "2", "@");
    label(two, us, shift, "@", "2");
    label(two, us, caps, "2", "@");             /* Caps leaves the number row alone */
    label(y, de, none, "z", "");                /* QWERTZ */
    label(q, de, altgr, "@", NULL);             /* AltGr + Q */
    label(q, us, altgr, "q", "");               /* no AltGr on US: the key's own */
    label(grave, de, none, "^", NULL);          /* a dead accent shows its accent */
    label(ralt, us, none, "Alt", NULL);
    label(ralt, de, none, "AltGr", NULL);
    label(kp7, us, num, "7", "Home");
    label(kp7, us, none, "Home", "7");
    label(kpdot, de, num, ",", "Del");          /* German keypad comma */
    /* the ISO key on German: < > */
    vk_board_build(&board, false, false, true);
    label(&board.keys[key_index(KEY_102ND)], de, none, "<", ">");
    /* Fn's legends on the docked board */
    vk_board_build(&board, true, false, false);
    struct vk_view_state fn = { .fn = true };
    label(&board.keys[key_index(KEY_1)], us, fn, "F1", NULL);
    label(&board.keys[key_index(KEY_EQUAL)], us, fn, "F12", NULL);
    label(&board.keys[key_index(KEY_BACKSPACE)], us, fn, "Del", NULL);
    label(&board.keys[key_index(KEY_A)], us, fn, "a", NULL);
    /* UTF-8 */
    char u[4];
    CHECK(vk_utf8('a', u) == 1 && u[0] == 'a');
    CHECK(vk_utf8(0xDF, u) == 2 && (unsigned char)u[0] == 0xC3 && (unsigned char)u[1] == 0x9F);
    CHECK(vk_utf8(0x20AC, u) == 3);
    CHECK(vk_utf8(0xD800, u) == 0);
    CHECK(vk_utf8(0x110000, u) == 0);
}

/* ------------------------------------------------------------ clicks -- */

static struct { uint32_t code, action; } sent[64];
static int sent_count;

static void record(void *user, uint32_t code, uint32_t action)
{
    (void)user;
    if (sent_count < 64)
        sent[sent_count++] = (typeof(sent[0])){ code, action };
}

static bool was_sent(int at, uint32_t code, uint32_t action)
{
    return at < sent_count && sent[at].code == code && sent[at].action == action;
}

static const struct vk_key *k_of(uint32_t code)
{
    return &board.keys[key_index(code)];
}

static void click(struct vk_engine *e, uint32_t code, bool double_click)
{
    vk_engine_down(e, k_of(code), double_click);
    vk_engine_up(e);
}

static void test_clicks(void)
{
    vk_board_build(&board, true, false, false);
    struct vk_engine e;

    /* a plain key: press then release */
    vk_engine_init(&e, true, record, NULL);
    sent_count = 0;
    click(&e, KEY_A, false);
    CHECK(sent_count == 2 && was_sent(0, KEY_A, KEY_ACTION_PRESS) &&
          was_sent(1, KEY_A, KEY_ACTION_RELEASE));

    /* sticky: Shift latched for one key, then let go */
    sent_count = 0;
    click(&e, KEY_LEFT_SHIFT, false);
    CHECK(vk_engine_modifiers(&e) == MOD_LEFT_SHIFT);
    click(&e, KEY_A, false);
    click(&e, KEY_B, false);
    CHECK(sent_count == 6);
    CHECK(was_sent(0, KEY_LEFT_SHIFT, KEY_ACTION_PRESS) && was_sent(1, KEY_A, KEY_ACTION_PRESS) &&
          was_sent(2, KEY_A, KEY_ACTION_RELEASE) &&
          was_sent(3, KEY_LEFT_SHIFT, KEY_ACTION_RELEASE) && was_sent(4, KEY_B, KEY_ACTION_PRESS));
    CHECK(vk_engine_modifiers(&e) == 0);

    /* a double click locks: held over several keys, until clicked again */
    sent_count = 0;
    vk_engine_down(&e, k_of(KEY_LEFT_CTRL), false);
    vk_engine_up(&e);
    vk_engine_down(&e, k_of(KEY_LEFT_CTRL), true);
    vk_engine_up(&e);
    CHECK(e.mods[vk_mod_index(KEY_LEFT_CTRL)] == VK_LOCKED);
    click(&e, KEY_C, false);
    click(&e, KEY_V, false);
    CHECK(vk_engine_modifiers(&e) == MOD_LEFT_CTRL);
    click(&e, KEY_LEFT_CTRL, false);
    CHECK(vk_engine_modifiers(&e) == 0);
    CHECK(sent_count == 6 && was_sent(0, KEY_LEFT_CTRL, KEY_ACTION_PRESS) &&
          was_sent(5, KEY_LEFT_CTRL, KEY_ACTION_RELEASE));

    /* clicking a latched modifier again lets it go */
    sent_count = 0;
    click(&e, KEY_LEFT_ALT, false);
    click(&e, KEY_LEFT_ALT, false);
    CHECK(sent_count == 2 && was_sent(1, KEY_LEFT_ALT, KEY_ACTION_RELEASE));

    /* sticky keys off: a click holds it until clicked again */
    vk_engine_init(&e, false, record, NULL);
    sent_count = 0;
    click(&e, KEY_RIGHT_SHIFT, false);
    click(&e, KEY_A, false);
    click(&e, KEY_B, false);
    CHECK(vk_engine_modifiers(&e) == MOD_RIGHT_SHIFT);
    click(&e, KEY_RIGHT_SHIFT, false);
    CHECK(vk_engine_modifiers(&e) == 0 && sent_count == 6);

    /* a lock key doesn't use up a latch */
    vk_engine_init(&e, true, record, NULL);
    sent_count = 0;
    click(&e, KEY_LEFT_SHIFT, false);
    click(&e, KEY_CAPS_LOCK, false);
    CHECK(vk_engine_modifiers(&e) == MOD_LEFT_SHIFT);
    vk_engine_release_all(&e);
    CHECK(vk_engine_modifiers(&e) == 0);

    /* Fn: sends F1 for 1, is never sent itself, and is used up */
    sent_count = 0;
    int fn = -1;
    for (uint32_t i = 0; i < board.key_count; i++)
        if (board.keys[i].kind == VK_FN)
            fn = (int)i;
    CHECK(fn >= 0);
    vk_engine_down(&e, &board.keys[fn], false);
    vk_engine_up(&e);
    CHECK(sent_count == 0 && e.fn == VK_LATCHED);
    click(&e, KEY_1, false);
    click(&e, KEY_1, false);
    CHECK(sent_count == 4 && was_sent(0, KEY_F1, KEY_ACTION_PRESS) &&
          was_sent(1, KEY_F1, KEY_ACTION_RELEASE) && was_sent(2, KEY_1, KEY_ACTION_PRESS));

    /* repeat: only a held typing key */
    sent_count = 0;
    vk_engine_down(&e, k_of(KEY_X), false);
    CHECK(vk_engine_repeat(&e));
    vk_engine_up(&e);
    CHECK(!vk_engine_repeat(&e));
    vk_engine_down(&e, k_of(KEY_CAPS_LOCK), false);
    CHECK(!vk_engine_repeat(&e));
    vk_engine_up(&e);
    CHECK(was_sent(1, KEY_X, KEY_ACTION_REPEAT));

    /* the desktop let go (a refusal): held modifiers are forgotten, not sent */
    click(&e, KEY_LEFT_SHIFT, false);
    sent_count = 0;
    vk_engine_sync(&e, MOD_CAPS_LOCK);
    CHECK(vk_engine_modifiers(&e) == 0 && sent_count == 0);
    click(&e, KEY_LEFT_SHIFT, false);
    vk_engine_sync(&e, MOD_LEFT_SHIFT);
    CHECK(vk_engine_modifiers(&e) == MOD_LEFT_SHIFT);
    vk_engine_forget(&e);
    CHECK(vk_engine_modifiers(&e) == 0 && e.down == 0);
}

int main(void)
{
    test_boards();
    test_labels();
    test_clicks();
    if (failures > 0) {
        printf("vkeyboard: %d of %d checks FAILED\n", failures, checks);
        return 1;
    }
    printf("vkeyboard: %d checks passed\n", checks);
    return 0;
}

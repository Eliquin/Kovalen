/*
 * desk_gates_test.c - the desktop's trust rules (user/programs/desktop/
 * gates.c; audit 15) and the wm library's full-queue choice (user/wm/
 * evqueue.c), on the host with the sanitizers.
 *
 *   agents    every request an agent's program may send (hello,
 *             notifications, islands, its own windows' destroy, the stats)
 *             and every other one refused with words - windows, the window
 *             list and its actions, the lock, the chooser, the tray, drags,
 *             the keyboard, the Magnifier, Snip - and unknown types;
 *   clients   the places kept for the system's own programs (portalk,
 *             vkeyboard, snip, magnifier by their /bin path only), the
 *             table's end, the per-program limit;
 *   lock      the agent, another account, not connected or not active,
 *             no recent press, a press before the unlock, too soon after
 *             an unlock or the program's last lock; root and the person;
 *   tray      another account; full; a program's second icon only beyond
 *             the kept places;
 *   asking    agents' and devices' questions each their own two places;
 *   text      tabs as spaces; DEL, C1, U+202E, U+200B, U+FEFF and bad
 *             UTF-8 as U+FFFD; nothing cut inside a character; random
 *             bytes always give valid, safe UTF-8;
 *   root      a system program by its name, any other by its path, the
 *             title after; the back-off key shared by non-system programs;
 *   backlog   the tier of every kind of message and the places each may
 *             fill;
 *   evqueue   ranks, and which event a full queue gives up.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gates.h"
#include "abi/errno.h"
#include "abi/input.h"
#include "gfx/font.h"
#include "wm/protocol.h"
#include "wm/evqueue.h"

/* What the gfx code wants from the program. */
void *gfx_mem_alloc(size_t bytes) { return malloc(bytes); }
void gfx_mem_free(void *p) { free(p); }

static int checks, failures;

#define CHECK(c) do {                                                           \
    checks++;                                                                   \
    if (!(c)) {                                                                 \
        failures++;                                                             \
        printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);                     \
    }                                                                           \
} while (0)

/* ---------------------------------------------------------- agents -- */

static void test_agents(void)
{
    static const uint32_t allowed[] = { WM_HELLO, WM_NOTIFY, WM_ISLAND_SET, WM_ISLAND_CLEAR,
                                        WM_DESTROY, WM_GET_STATS };
    for (size_t i = 0; i < sizeof allowed / sizeof allowed[0]; i++)
        CHECK(gates_agent_refusal(allowed[i]) == NULL);
    static const uint32_t refused[] = {
        WM_CREATE, WM_PRESENT, WM_SET_TITLE, WM_LOCK, WM_TRAY_SET, WM_TRAY_REMOVE, WM_FRAME,
        WM_LIST_WINDOWS, WM_WATCH_WINDOWS, WM_WINDOW_ACTION, WM_TRAY_MENU, WM_SET_CURSOR,
        WM_DRAG_START, WM_DRAG_DATA, WM_DRAG_ANSWER, WM_DRAG_CANCEL, WM_FLIP, WM_FULLSCREEN,
        WM_DRAG_START_SHARED, WM_SET_SIZE, WM_CHOOSE_PATH, WM_CHOOSE, WM_SAVE_FINISH,
        WM_MENUBAR, WM_KEY_SEND, WM_DOCK, WM_KEYBOARD_START, WM_MAGNIFY, WM_SNIP, WM_MOVE_START,
    };
    for (size_t i = 0; i < sizeof refused / sizeof refused[0]; i++) {
        const char *no = gates_agent_refusal(refused[i]);
        CHECK(no != NULL && strlen(no) > 10);
    }
    /* Anything unknown (a newer request, garbage) is refused too. */
    CHECK(gates_agent_refusal(0) != NULL);
    CHECK(gates_agent_refusal(WM_ISLAND_CLEAR + 1) != NULL);
    CHECK(gates_agent_refusal(0xFFFFFFFFu) != NULL);
    CHECK(gates_agent_refusal(WM_EV_WELCOME) != NULL);
}

/* --------------------------------------------------------- clients -- */

static void test_clients(void)
{
    CHECK(gates_reserved_program("/bin/portalk"));
    CHECK(gates_reserved_program("/bin/vkeyboard"));
    CHECK(gates_reserved_program("/bin/snip"));
    CHECK(gates_reserved_program("/bin/magnifier"));
    CHECK(!gates_reserved_program("/bin/notepad"));
    CHECK(!gates_reserved_program("/home/ann/portalk"));
    CHECK(!gates_reserved_program("/bin/portalk2"));
    CHECK(!gates_reserved_program("portalk"));
    CHECK(!gates_reserved_program(""));
    CHECK(!gates_reserved_program(NULL));

    /* 64 places, 8 kept, 16 per program. */
    CHECK(gates_client_admit(0, 64, 8, false, 0, 16) == 0);
    CHECK(gates_client_admit(55, 64, 8, false, 0, 16) == 0);     /* the last ordinary */
    CHECK(gates_client_admit(56, 64, 8, false, 0, 16) == -ENFILE);
    CHECK(gates_client_admit(63, 64, 8, false, 0, 16) == -ENFILE);
    CHECK(gates_client_admit(56, 64, 8, true, 0, 16) == 0);      /* the kept ones */
    CHECK(gates_client_admit(63, 64, 8, true, 0, 16) == 0);
    CHECK(gates_client_admit(64, 64, 8, true, 0, 16) == -ENFILE);
    CHECK(gates_client_admit(70, 64, 8, true, 0, 16) == -ENFILE);
    CHECK(gates_client_admit(10, 64, 8, false, 15, 16) == 0);
    CHECK(gates_client_admit(10, 64, 8, false, 16, 16) == -EMFILE);
    CHECK(gates_client_admit(10, 64, 8, true, 40, 16) == 0);     /* no limit for those */
    /* Ordinary programs alone never take a kept place, whatever order. */
    for (unsigned used = 0; used <= 64; used++) {
        int a = gates_client_admit(used, 64, 8, false, 0, 16);
        CHECK((used < 56) == (a == 0));
    }
}

/* ------------------------------------------------------------ lock -- */

static struct gates_lock_ask good_ask(void)
{
    struct gates_lock_ask a = {
        .agent = false, .uid = 1000, .desktop_uid = 1000, .connected = true, .active = true,
        .person_pressed = true, .now = 100000, .pressed_at = 99500, .unlocked = true,
        .unlocked_at = 50000, .asked_before = true, .asked_at = 60000,
    };
    return a;
}

static void test_lock(void)
{
    struct gates_lock_ask a = good_ask();
    CHECK(gates_lock_refusal(&a) == NULL);
    a.uid = 0;
    CHECK(gates_lock_refusal(&a) == NULL);                      /* root's program */
    a = good_ask();
    a.agent = true;
    CHECK(gates_lock_refusal(&a) != NULL);
    a = good_ask();
    a.uid = 1001;
    CHECK(gates_lock_refusal(&a) != NULL);
    a = good_ask();
    a.connected = false;
    CHECK(gates_lock_refusal(&a) != NULL);
    a = good_ask();
    a.active = false;
    CHECK(gates_lock_refusal(&a) != NULL);
    a = good_ask();
    a.person_pressed = false;
    CHECK(gates_lock_refusal(&a) != NULL);
    a = good_ask();
    a.pressed_at = a.now - GATES_LOCK_ASK_MS - 1;
    CHECK(gates_lock_refusal(&a) != NULL);
    a.pressed_at = a.now - GATES_LOCK_ASK_MS;
    CHECK(gates_lock_refusal(&a) == NULL);
    a.pressed_at = a.now + 5;                                   /* clock odd */
    CHECK(gates_lock_refusal(&a) != NULL);
    /* The press must come after the unlock (the unlock itself isn't one). */
    a = good_ask();
    a.unlocked_at = a.pressed_at;
    CHECK(gates_lock_refusal(&a) != NULL);
    /* Too soon after the unlock. */
    a = good_ask();
    a.unlocked_at = a.now - GATES_LOCK_GAP_MS + 1;
    a.pressed_at = a.now - 10;
    CHECK(gates_lock_refusal(&a) != NULL);
    a.unlocked_at = a.now - GATES_LOCK_GAP_MS;
    CHECK(gates_lock_refusal(&a) == NULL);
    /* Too soon after its own last lock. */
    a = good_ask();
    a.asked_at = a.now - GATES_LOCK_GAP_MS + 1;
    CHECK(gates_lock_refusal(&a) != NULL);
    a.asked_before = false;
    CHECK(gates_lock_refusal(&a) == NULL);
    /* Never unlocked yet (the first lock of the session). */
    a = good_ask();
    a.unlocked = false;
    a.asked_before = false;
    CHECK(gates_lock_refusal(&a) == NULL);
}

/* ------------------------------------------------------- tray, asking -- */

static void test_tray_and_asking(void)
{
    CHECK(gates_tray_admit(32, 0, 1000, 1000) == 0);
    CHECK(gates_tray_admit(32, 0, 0, 1000) == 0);               /* root's */
    CHECK(gates_tray_admit(32, 0, 1001, 1000) == -EPERM);
    CHECK(gates_tray_admit(0, 0, 1000, 1000) == -ENOSPC);
    CHECK(gates_tray_admit(1, 0, 1000, 1000) == 0);             /* a first icon */
    CHECK(gates_tray_admit(GATES_TRAY_KEEP, 1, 1000, 1000) == -ENOSPC);
    CHECK(gates_tray_admit(GATES_TRAY_KEEP + 1, 1, 1000, 1000) == 0);
    CHECK(gates_tray_admit(GATES_TRAY_KEEP + 1, 3, 1000, 1000) == 0);
    /* Programs taking four each leave room for later programs' first. */
    unsigned free_places = 32, programs = 0;
    for (;;) {
        unsigned mine = 0;
        while (mine < 4 && gates_tray_admit(free_places, mine, 1000, 1000) == 0) {
            free_places--;
            mine++;
        }
        if (mine == 0)
            break;
        programs++;
    }
    CHECK(programs >= 6 + GATES_TRAY_KEEP);

    CHECK(gates_asking_room(0, 0, false) && gates_asking_room(0, 0, true));
    CHECK(gates_asking_room(1, 0, false));
    CHECK(!gates_asking_room(2, 0, false));
    CHECK(gates_asking_room(2, 0, true));                       /* agents fill theirs only */
    CHECK(gates_asking_room(2, 1, true));
    CHECK(!gates_asking_room(2, 2, true));
    CHECK(gates_asking_room(0, 2, false));                      /* and devices theirs */
    CHECK(GATES_ASKING_MAX == GATES_ASKING_AGENTS + GATES_ASKING_DEVICES);
}

/* ------------------------------------------------------------ text -- */

/* Valid UTF-8 with nothing gfx_text_hides, and no byte below 0x20? */
static bool safe(const char *s)
{
    const char *p = s, *end = s + strlen(s);
    while (p < end) {
        if ((unsigned char)*p < 0x20)
            return false;
        const char *before = p;
        uint32_t c = gfx_utf8_next(&p, end);
        if (c == 0xFFFD && !(p - before == 3 && memcmp(before, "\xef\xbf\xbd", 3) == 0))
            return false;                       /* a bad sequence left in */
        if (c != 0xFFFD && gfx_text_hides(c))
            return false;
    }
    return true;
}

static void test_text(void)
{
    char out[GFX_TEXT_SAFE_SIZE(WM_TITLE_MAX)];
    CHECK(gates_clean_text("Notes - a.txt", WM_TITLE_MAX, out, sizeof out) == 0);
    CHECK(strcmp(out, "Notes - a.txt") == 0);
    gates_clean_text("a\tb\nc", WM_TITLE_MAX, out, sizeof out);
    CHECK(strcmp(out, "a b c") == 0);
    /* U+202E (right-to-left override), U+200B (zero width), U+FEFF, DEL,
     * a C1 control, bad bytes: each U+FFFD. */
    CHECK(gates_clean_text("x\xe2\x80\xaey", WM_TITLE_MAX, out, sizeof out) == 1);
    CHECK(strcmp(out, "x\xef\xbf\xbdy") == 0);
    CHECK(gates_clean_text("\xe2\x80\x8b" "a", WM_TITLE_MAX, out, sizeof out) == 1);
    CHECK(gates_clean_text("\xef\xbb\xbf" "a", WM_TITLE_MAX, out, sizeof out) == 1);
    CHECK(gates_clean_text("a\x7f" "b", WM_TITLE_MAX, out, sizeof out) == 1);
    CHECK(gates_clean_text("a\xc2\x85" "b", WM_TITLE_MAX, out, sizeof out) == 1);
    CHECK(gates_clean_text("a\xff\xc0\xaf", WM_TITLE_MAX, out, sizeof out) >= 2);
    CHECK(safe(out));
    /* Real text stays. */
    CHECK(gates_clean_text("caf\xc3\xa9 \xf0\x9f\x98\x80", WM_TITLE_MAX, out, sizeof out) == 0);
    CHECK(strcmp(out, "caf\xc3\xa9 \xf0\x9f\x98\x80") == 0);
    /* Only in_size bytes are read; never cut inside a character. */
    gates_clean_text("abcdef", 3, out, sizeof out);
    CHECK(strcmp(out, "abc") == 0);
    char small[6];
    gates_clean_text("ab\xc3\xa9\xc3\xa9", 16, small, sizeof small);
    CHECK(strcmp(small, "ab\xc3\xa9") == 0);
    gates_clean_text(NULL, 16, out, sizeof out);
    CHECK(out[0] == '\0');
    /* A title as big as the field: what fits, ended, safe. */
    char field[WM_TITLE_MAX];
    memset(field, 'a', sizeof field);                           /* not even ended */
    gates_clean_text(field, sizeof field, out, WM_TITLE_MAX);
    CHECK(strlen(out) == WM_TITLE_MAX - 1);
    /* Random bytes: always safe, always ended, never past the buffer. */
    srand(15);
    for (int round = 0; round < 200000; round++) {
        char in[WM_TITLE_MAX];
        size_t n = (size_t)(rand() % WM_TITLE_MAX);
        for (size_t i = 0; i < n; i++) {
            int r = rand() % 10;
            in[i] = r < 3 ? (char)(0x80 + rand() % 0x40)
                  : r < 4 ? (char)(rand() % 0x20)
                  : r < 6 ? "\xe2\x80\xae\xe2\x80\x8b\xc2\x85\x7f"[rand() % 9]
                          : (char)(rand() % 256);
        }
        in[n] = '\0';
        size_t size = 1 + (size_t)(rand() % WM_TITLE_MAX);
        char o[WM_TITLE_MAX];
        gates_clean_text(in, sizeof in, o, size);
        CHECK(strlen(o) < size);
        if (!safe(o)) {
            CHECK(safe(o));
            break;
        }
    }
}

/* ------------------------------------------------------------ root -- */

static void test_root(void)
{
    char who[300];
    gates_root_who(who, sizeof who, true, "settings", "/bin/settings", "Settings");
    CHECK(strcmp(who, "settings (Settings)") == 0);
    gates_root_who(who, sizeof who, true, "settings", "/bin/settings", "settings");
    CHECK(strcmp(who, "settings") == 0);
    gates_root_who(who, sizeof who, true, "settings", "/bin/settings", NULL);
    CHECK(strcmp(who, "settings") == 0);
    /* Not the system's: its whole path, so a copy can't pass for it. */
    gates_root_who(who, sizeof who, false, "settings", "/home/ann/apps/settings", "Settings");
    CHECK(strcmp(who, "/home/ann/apps/settings (Settings)") == 0);
    gates_root_who(who, sizeof who, false, "settings", "/home/ann/apps/settings", "");
    CHECK(strcmp(who, "/home/ann/apps/settings") == 0);
    /* Too small for both: the kernel's name alone, cut. */
    char small[12];
    gates_root_who(small, sizeof small, false, "settings", "/home/ann/apps/settings", "S");
    CHECK(strcmp(small, "/home/ann/a") == 0);
    gates_root_who(small, sizeof small, true, "settings", "/bin/settings", "A long title");
    CHECK(strcmp(small, "settings") == 0);

    char key[64];
    gates_root_quiet_key(key, sizeof key, true, "/bin/settings");
    CHECK(strcmp(key, "/bin/settings") == 0);
    gates_root_quiet_key(key, sizeof key, false, "/home/ann/a");
    CHECK(key[0] == '\0');
    char key2[64];
    gates_root_quiet_key(key2, sizeof key2, false, "/home/ann/b");
    CHECK(strcmp(key, key2) == 0);                              /* one shared wait */
}

/* --------------------------------------------------------- backlog -- */

static struct wm_ev_input_from input(uint16_t type, uint16_t action, uint32_t buttons,
                                     uint32_t changed, int32_t wheel)
{
    struct wm_ev_input_from m;
    memset(&m, 0, sizeof m);
    m.input.header.type = WM_EV_INPUT;
    m.input.event.type = type;
    m.input.event.action = action;
    m.input.event.buttons = buttons;
    m.input.event.changed = changed;
    m.input.event.wheel = wheel;
    return m;
}

static void test_backlog(void)
{
    struct wm_ev_input_from m = input(INPUT_EVENT_POINTER, 0, 0, 0, 0);
    CHECK(gates_backlog_tier(&m, sizeof m.input, false) == GATES_DROPPABLE);
    CHECK(gates_backlog_tier(&m, sizeof m, false) == GATES_DROPPABLE);
    m = input(INPUT_EVENT_POINTER, 0, BUTTON_LEFT, BUTTON_LEFT, 0);     /* press */
    CHECK(gates_backlog_tier(&m, sizeof m.input, false) == GATES_ORDINARY);
    m = input(INPUT_EVENT_POINTER, 0, 0, BUTTON_LEFT, 0);               /* release */
    CHECK(gates_backlog_tier(&m, sizeof m.input, false) == GATES_EDGE);
    m = input(INPUT_EVENT_POINTER, 0, 0, 0, 1);                         /* wheel */
    CHECK(gates_backlog_tier(&m, sizeof m.input, false) == GATES_ORDINARY);
    m = input(INPUT_EVENT_KEY, KEY_ACTION_REPEAT, 0, 0, 0);
    CHECK(gates_backlog_tier(&m, sizeof m, false) == GATES_DROPPABLE);
    m = input(INPUT_EVENT_KEY, KEY_ACTION_PRESS, 0, 0, 0);
    CHECK(gates_backlog_tier(&m, sizeof m, false) == GATES_ORDINARY);
    m = input(INPUT_EVENT_KEY, KEY_ACTION_RELEASE, 0, 0, 0);
    CHECK(gates_backlog_tier(&m, sizeof m, false) == GATES_EDGE);
    CHECK(gates_backlog_tier(&m, sizeof m.input - 1, false) == GATES_ORDINARY);  /* short */

    struct wm_header h = { 0, 7 };
    static const uint32_t edges[] = { WM_EV_FOCUS, WM_EV_VISIBLE, WM_EV_CLOSE, WM_EV_CREATED,
                                      WM_EV_FAILED, WM_EV_RESIZE, WM_EV_DROP, WM_EV_DRAG_LEAVE,
                                      WM_EV_DRAG_DONE, WM_EV_ACTION_DONE, WM_EV_SNIP,
                                      WM_EV_ISLAND };
    for (size_t i = 0; i < sizeof edges / sizeof edges[0]; i++) {
        h.type = edges[i];
        CHECK(gates_backlog_tier(&h, sizeof h, false) == GATES_EDGE);
    }
    static const uint32_t answers[] = { WM_EV_CHOSEN_PATH, WM_EV_CHOSEN, WM_EV_SAVED };
    for (size_t i = 0; i < sizeof answers / sizeof answers[0]; i++) {
        h.type = answers[i];
        CHECK(gates_backlog_tier(&h, sizeof h, true) == GATES_ANSWER);
    }
    h.type = WM_EV_DRAG_OVER;
    CHECK(gates_backlog_tier(&h, sizeof h, false) == GATES_DROPPABLE);
    CHECK(gates_backlog_tier(&h, sizeof h, true) == GATES_EDGE);
    h.type = WM_EV_FRAME;
    CHECK(gates_backlog_tier(&h, sizeof h, false) == GATES_ORDINARY);
    h.type = WM_EV_DRAG_ENTER;                                  /* carries its paths */
    CHECK(gates_backlog_tier(&h, sizeof h, true) == GATES_EDGE);
    CHECK(gates_backlog_tier(&h, 4, false) == GATES_ORDINARY);
    CHECK(gates_backlog_tier(NULL, 0, false) == GATES_ORDINARY);

    CHECK(gates_backlog_limit(GATES_ANSWER, 48, 8, 12) == 48);
    CHECK(gates_backlog_limit(GATES_EDGE, 48, 8, 12) == 40);
    CHECK(gates_backlog_limit(GATES_ORDINARY, 48, 8, 12) == 28);
    CHECK(gates_backlog_limit(GATES_DROPPABLE, 48, 8, 12) == 28);
}

/* --------------------------------------------------------- evqueue -- */

static void test_evqueue(void)
{
    struct wm_event e;
    memset(&e, 0, sizeof e);
    e.type = WM_EVENT_POINTER;
    CHECK(wm_event_rank(&e) == WM_RANK_PASSING);
    e.input.changed = BUTTON_LEFT;
    e.input.buttons = BUTTON_LEFT;
    CHECK(wm_event_rank(&e) == WM_RANK_ORDINARY);
    e.input.buttons = 0;
    CHECK(wm_event_rank(&e) == WM_RANK_STATE);
    e.input.changed = 0;
    e.input.wheel = -1;
    CHECK(wm_event_rank(&e) == WM_RANK_ORDINARY);
    memset(&e, 0, sizeof e);
    e.type = WM_EVENT_KEY;
    e.input.action = KEY_ACTION_REPEAT;
    CHECK(wm_event_rank(&e) == WM_RANK_PASSING);
    e.input.action = KEY_ACTION_PRESS;
    CHECK(wm_event_rank(&e) == WM_RANK_ORDINARY);
    e.input.action = KEY_ACTION_RELEASE;
    CHECK(wm_event_rank(&e) == WM_RANK_STATE);
    static const int states[] = { WM_EVENT_CLOSE, WM_EVENT_FOCUS, WM_EVENT_VISIBLE,
                                  WM_EVENT_RESIZE, WM_EVENT_GONE, WM_EVENT_DRAG_LEAVE,
                                  WM_EVENT_DROP, WM_EVENT_DRAG_DONE, WM_EVENT_SNIP,
                                  WM_EVENT_ISLAND };
    for (size_t i = 0; i < sizeof states / sizeof states[0]; i++) {
        memset(&e, 0, sizeof e);
        e.type = states[i];
        CHECK(wm_event_rank(&e) == WM_RANK_STATE);
    }
    e.type = WM_EVENT_CHOSEN;
    CHECK(wm_event_rank(&e) == WM_RANK_ANSWER);
    e.type = WM_EVENT_SAVED;
    CHECK(wm_event_rank(&e) == WM_RANK_ANSWER);
    e.type = WM_EVENT_FRAME;
    CHECK(wm_event_rank(&e) == WM_RANK_PASSING);
    e.type = WM_EVENT_TRAY;
    CHECK(wm_event_rank(&e) == WM_RANK_ORDINARY);

    /* The oldest of the lowest goes. */
    uint8_t q1[] = { 1, 2, 0, 1, 0 };
    CHECK(wm_event_drop_pick(q1, 5, WM_RANK_STATE) == 2);
    /* A close arriving at a queue of clicks: the oldest click goes, never
     * the close; a move arriving: the move goes. */
    uint8_t q2[] = { 2, 1, 1, 3 };
    CHECK(wm_event_drop_pick(q2, 4, WM_RANK_STATE) == 1);
    CHECK(wm_event_drop_pick(q2, 4, WM_RANK_PASSING) == -1);
    /* All closes and releases: a click arriving goes; another close takes
     * the oldest's place. */
    uint8_t q3[] = { 2, 2, 2 };
    CHECK(wm_event_drop_pick(q3, 3, WM_RANK_ORDINARY) == -1);
    CHECK(wm_event_drop_pick(q3, 3, WM_RANK_STATE) == 0);
    /* Answers never go. */
    uint8_t q4[] = { 3, 3, 2 };
    CHECK(wm_event_drop_pick(q4, 3, WM_RANK_ANSWER) == 2);
    uint8_t q5[] = { 3, 3 };
    CHECK(wm_event_drop_pick(q5, 2, WM_RANK_ANSWER) == -1);
    CHECK(wm_event_drop_pick(q5, 0, WM_RANK_STATE) == -1);
}

int main(void)
{
    test_agents();
    test_clients();
    test_lock();
    test_tray_and_asking();
    test_text();
    test_root();
    test_backlog();
    test_evqueue();
    printf("desktop gates: %d checks, %d failed\n", checks, failures);
    return failures == 0 ? 0 : 1;
}

/*
 * selftest.c - `vkeyboard --selftest`: the Virtual Keyboard without a
 * window, driven through the toolkit as kui_run drives it (kui_app_*),
 * with keys taken from where kui_run would send them (kui_app_keys_take).
 *
 *   geometry    every key lands where vk_board_place says, for both
 *               boards with and without the number pad
 *   clicks      a click sends press and release; sticky Shift; a double
 *               click locks; Caps and Shift change the labels
 *   desktop     "Types into", "Keys off" and a refusal (held keys are
 *               forgotten), the honest names in the meaning tree
 *   timing      hover to type after its time and only once; key repeat
 *               after the delay at the rate
 *   window      dock and float ask the desktop; the number pad grows the
 *               window; settings kept and read back
 *   move/size   K786: the grip and the gaps hand a drag to the desktop
 *               (kui_begin_move), keys never do, agents can't; the docked
 *               edge sizes the dock within its limits, kept
 *   agents      an agent's press on a key is refused and sends nothing
 *   pictures    golden images: normal, Shift held, Caps Lock, docked,
 *               high contrast, light, 150% (golden.h; --golden-out)
 * Exit code 0 = all passed.
 */
#include "vkeyboard.h"
#include "golden.h"
#include "input/keymap.h"
#include "wm/wm.h"
#include "gfx/system.h"

static int failures, checks;

#define CHECK(cond, ...) do {                                                  \
    checks++;                                                                   \
    if (!(cond)) {                                                              \
        failures++;                                                             \
        printf("FAIL vkeyboard selftest line %d: ", __LINE__);                  \
        printf(__VA_ARGS__);                                                    \
        printf("\n");                                                           \
    }                                                                           \
} while (0)

static struct vk_app st;
static uint64_t clock_ms = 1000;

static kui_app *make(bool docked, bool numpad)
{
    vk_app_init(&st, NULL, true);
    st.docked = docked;
    st.numpad = numpad;
    vk_app_read_layout(&st, "us");
    vk_app_rebuild(&st);
    struct kui_app_def def = { .size = sizeof def, .state = &st, .view = vk_view,
                               .update = vk_update, .user = &st, .setup = vk_setup,
                               .close_msg = MSG_CLOSE };
    kui_app *app = NULL;
    int r = kui_app_create(&def, &app);
    CHECK(r == 0, "the app was made: %d", r);
    return r == 0 ? app : NULL;
}

/* What the desktop says (WM_EV_KEY_TARGET as the runner delivers it). */
static void told(kui_app *app, uint32_t reason, const char *title, const char *text,
                 uint32_t modifiers, uint32_t refused)
{
    struct wm_keys_info info;
    memset(&info, 0, sizeof info);
    info.reason = reason;
    info.modifiers = modifiers;
    info.refused_key = refused;
    strlcpy(info.title, title, sizeof info.title);
    strlcpy(info.text, text, sizeof info.text);
    struct kui_msg m = { .size = sizeof m, .msg = MSG_TARGET, .source = KUI_SOURCE_PROGRAM,
                         .what = KUI_WHAT_KEY_TARGET, .value = reason, .raw = &info,
                         .raw_size = sizeof info };
    CHECK(kui_app_deliver(app, &m), "the desktop's word was delivered");
}

static void deliver(kui_app *app, uint32_t msg, int64_t value)
{
    struct kui_msg m = { .size = sizeof m, .msg = msg, .source = KUI_SOURCE_PERSON,
                         .value = value };
    CHECK(kui_app_deliver(app, &m), "message %u delivered", (unsigned)msg);
}

/* ------------------------------------------------- the meaning tree -- */

static char meaning[160 * 1024];

struct seen {
    kui_id id;
    struct vk_rect at;
};
static struct seen customs[VK_KEYS_MAX + 4];
static int custom_count;
static struct vk_rect keys_rect;

/* Read the custom elements (the status line, then every key in the
 * board's order) and the keys' room from the meaning tree. */
static void read_meaning(kui_app *app)
{
    kui_meaning(kui_app_ui(app), meaning, sizeof meaning);
    custom_count = 0;
    keys_rect = (struct vk_rect){ 0, 0, 0, 0 };
    for (char *line = meaning; line != NULL && *line != '\0';) {
        char *next = strchr(line, '\n');
        if (next != NULL)
            *next = '\0';
        char *p = line;
        while (*p == ' ')
            p++;
        char *at = strstr(p, " at=");
        struct vk_rect r = { 0, 0, 0, 0 };
        if (at != NULL) {
            char *q = at + 4;
            int64_t v[4];
            for (int i = 0; i < 4; i++) {
                bool neg = *q == '-';
                if (neg)
                    q++;
                v[i] = 0;
                while (*q >= '0' && *q <= '9')
                    v[i] = v[i] * 10 + (*q++ - '0');
                if (neg)
                    v[i] = -v[i];
                if (*q == ',')
                    q++;
            }
            r = (struct vk_rect){ (int32_t)v[0], (int32_t)v[1], (int32_t)v[2], (int32_t)v[3] };
        }
        /* the grip, the gaps and the docked edge (K786) are not keys */
        bool holder = strstr(p, "name=\"Move the keyboard\"") != NULL ||
                      strstr(p, "name=\"Keyboard height") != NULL;
        if (!holder && strncmp(p, "custom id=", 10) == 0 &&
            custom_count < (int)(sizeof customs / sizeof customs[0])) {
            kui_id id = 0;
            for (const char *h = p + 10; *h != ' ' && *h != '\0'; h++)
                id = id * 16 + (uint64_t)(*h <= '9' ? *h - '0' : *h - 'a' + 10);
            customs[custom_count++] = (struct seen){ id, r };
        }
        if (strncmp(p, "group id=", 9) == 0 && (strstr(p, "name=\"Keys\"") != NULL ||
                                               strstr(p, "name=\"Keys, docked\"") != NULL))
            keys_rect = r;
        if (next != NULL)
            *next = '\n';
        line = next != NULL ? next + 1 : NULL;
    }
}

static struct vk_rect key_rect(uint32_t code)
{
    int i = vk_board_find(&st.board, code);
    if (i < 0 || i + 1 >= custom_count)
        return (struct vk_rect){ -100, -100, 0, 0 };
    return customs[i + 1].at;
}

static kui_id key_id(uint32_t code)
{
    int i = vk_board_find(&st.board, code);
    return i >= 0 && i + 1 < custom_count ? customs[i + 1].id : 0;
}

/* -------------------------------------------------------- the pointer -- */

static void pointer(kui_app *app, uint32_t kind, int32_t x, int32_t y)
{
    clock_ms += 20;
    struct kui_event e = { .size = sizeof e, .kind = kind, .x = x, .y = y, .button = 1,
                           .time_ms = clock_ms };
    kui_app_event(app, &e);
}

static void click_at(kui_app *app, struct vk_rect r)
{
    int32_t x = r.x + r.w / 2, y = r.y + r.h / 2;
    pointer(app, KUI_EV_POINTER_MOVE, x, y);
    pointer(app, KUI_EV_POINTER_DOWN, x, y);
    pointer(app, KUI_EV_POINTER_UP, x, y);
    clock_ms += 600;                    /* never a double click by accident */
}

static void click(kui_app *app, uint32_t code)
{
    click_at(app, key_rect(code));
}

static struct kui_key_sent taken[KUI_KEYS_QUEUED];
static size_t taken_count;

static void take(kui_app *app)
{
    taken_count = kui_app_keys_take(app, taken, KUI_KEYS_QUEUED);
}

static bool sent(size_t at, uint32_t code, uint32_t action)
{
    return at < taken_count && taken[at].key == code && taken[at].action == action;
}

/* ---------------------------------------------------------- the tests -- */

static void test_geometry(void)
{
    static const struct { int32_t w, h; } sizes[] = { { 864, 356 }, { 1100, 420 }, { 700, 300 },
                                                      { 1920, 410 }, { 1280, 360 } };
    for (int docked = 0; docked < 2; docked++)
        for (int numpad = 0; numpad < 2; numpad++)
            for (size_t s = 0; s < sizeof sizes / sizeof sizes[0]; s++) {
                kui_app *app = make(docked, numpad);
                if (app == NULL)
                    return;
                CHECK(!st.board.broken, "the board is whole");
                CHECK(kui_app_frame(app, sizes[s].w, sizes[s].h) == 0, "a frame");
                read_meaning(app);
                CHECK(custom_count == (int)st.board.key_count + 1,
                      "every key is an element: %d of %u", custom_count - 1,
                      (unsigned)st.board.key_count);
                CHECK(keys_rect.w > 0 && keys_rect.h > 0, "the keys' room");
                static struct vk_rect model[VK_KEYS_MAX];
                vk_board_place(&st.board, keys_rect, model);
                int wrong = 0;
                for (uint32_t i = 0; i < st.board.key_count && (int)i + 1 < custom_count; i++) {
                    const struct vk_rect *a = &customs[i + 1].at, *b = &model[i];
                    wrong += a->x != b->x || a->y != b->y || a->w != b->w || a->h != b->h;
                }
                CHECK(wrong == 0, "%d keys not where the model says (%s, %s, %dx%d)", wrong,
                      docked ? "docked" : "floating", numpad ? "pad" : "no pad",
                      (int)sizes[s].w, (int)sizes[s].h);
                kui_app_destroy(app);
            }
}

/* The desktop's kernel test (src/proc/desktop_vkeyboard_test.c) clicks
 * the docked keyboard's space bar on QEMU's 1280 x 800 screen: the dock
 * is vk_dock_points(800) = 304 pixels, the full width, at the bottom, and
 * it clicks (500, 270) of it. Kept true here. */
static void test_docked_space_bar(void)
{
    CHECK(vk_dock_points(800, 100) == 304, "the dock on 800 lines: %d",
          (int)vk_dock_points(800, 100));
    kui_app *app = make(true, false);
    if (app == NULL)
        return;
    kui_app_frame(app, 1280, 304);
    read_meaning(app);
    struct vk_rect r = key_rect(KEY_SPACE);
    CHECK(r.x + 20 <= 500 && 500 + 20 < r.x + r.w && r.y + 8 <= 270 && 270 + 8 < r.y + r.h,
          "(500, 270) is well inside the docked space bar: %d,%d %dx%d", (int)r.x, (int)r.y,
          (int)r.w, (int)r.h);
    kui_app_destroy(app);
}

/* K788: a word from the desktop reads the layout again, so a layout the
 * desktop has just switched shows on the keys at once (not at the next
 * look, up to VK_LAYOUT_LOOK_MS later). */
static void test_layout_told(void)
{
    kui_app *app = make(false, false);
    if (app == NULL)
        return;
    CHECK(strcmp(st.layout, "us") == 0, "starts on us: %s", st.layout);
    st.test_layout = "de";
    uint32_t looks = st.looks;
    told(app, WM_KEYS_ON, "Notes", "", 0, 0);
    CHECK(strcmp(st.layout, "de") == 0, "the desktop's word brought the new layout: %s",
          st.layout);
    CHECK(st.looks == looks + 1, "one look at the system per word (audit 17 L14): %u",
          (unsigned)(st.looks - looks));
    st.test_layout = NULL;
    kui_app_destroy(app);
}

static void test_clicks(void)
{
    kui_app *app = make(false, false);
    if (app == NULL)
        return;
    told(app, WM_KEYS_ON, "*Untitled - Notepad", "", 0, 0);
    kui_app_frame(app, 864, 356);
    read_meaning(app);

    click(app, KEY_A);
    take(app);
    CHECK(taken_count == 2 && sent(0, KEY_A, KEY_ACTION_PRESS) &&
          sent(1, KEY_A, KEY_ACTION_RELEASE), "a click on A: press and release (%u sent)",
          (unsigned)taken_count);

    /* sticky Shift: held for one key; the labels show Shift's level */
    click(app, KEY_LEFT_SHIFT);
    kui_app_frame(app, 864, 356);
    int a_key = vk_board_find(&st.board, KEY_A), two = vk_board_find(&st.board, KEY_2);
    CHECK(strcmp(st.faces[a_key].label, "A") == 0 && strcmp(st.faces[two].label, "@") == 0,
          "Shift held: A and @ (%s, %s)", st.faces[a_key].label, st.faces[two].label);
    int shift = vk_board_find(&st.board, KEY_LEFT_SHIFT);
    CHECK(strstr(st.faces[shift].name, "held for the next key") != NULL,
          "the name says Shift is held: %s", st.faces[shift].name);
    click(app, KEY_A);
    take(app);
    CHECK(taken_count == 4 && sent(0, KEY_LEFT_SHIFT, KEY_ACTION_PRESS) &&
          sent(1, KEY_A, KEY_ACTION_PRESS) && sent(3, KEY_LEFT_SHIFT, KEY_ACTION_RELEASE),
          "Shift, A: Shift held around A, then let go (%u sent)", (unsigned)taken_count);
    CHECK(strcmp(st.faces[a_key].label, "a") == 0, "Shift used up: a again");

    /* a double click locks Ctrl */
    struct vk_rect ctrl = key_rect(KEY_LEFT_CTRL);
    int32_t x = ctrl.x + ctrl.w / 2, y = ctrl.y + ctrl.h / 2;
    pointer(app, KUI_EV_POINTER_MOVE, x, y);
    pointer(app, KUI_EV_POINTER_DOWN, x, y);
    pointer(app, KUI_EV_POINTER_UP, x, y);
    pointer(app, KUI_EV_POINTER_DOWN, x, y);
    pointer(app, KUI_EV_POINTER_UP, x, y);
    clock_ms += 600;
    click(app, KEY_C);
    click(app, KEY_V);
    take(app);
    CHECK(st.engine.mods[vk_mod_index(KEY_LEFT_CTRL)] == VK_LOCKED && taken_count == 5,
          "a double click locks Ctrl over C and V (%u sent)", (unsigned)taken_count);
    click(app, KEY_LEFT_CTRL);
    take(app);
    CHECK(taken_count == 1 && sent(0, KEY_LEFT_CTRL, KEY_ACTION_RELEASE),
          "clicking it again lets go");

    /* Caps Lock as the desktop says it: letters up, the light on */
    click(app, KEY_CAPS_LOCK);
    take(app);
    CHECK(taken_count == 2 && sent(0, KEY_CAPS_LOCK, KEY_ACTION_PRESS), "Caps sent");
    told(app, WM_KEYS_ON, "*Untitled - Notepad", "", MOD_CAPS_LOCK, 0);
    int caps = vk_board_find(&st.board, KEY_CAPS_LOCK);
    CHECK(strcmp(st.faces[a_key].label, "A") == 0 && strcmp(st.faces[two].label, "2") == 0 &&
          (st.faces[caps].flags & VKF_LIT) && strstr(st.faces[caps].name, ", on") != NULL,
          "Caps on: A, 2, the light lit (%s)", st.faces[caps].name);
    told(app, WM_KEYS_ON, "*Untitled - Notepad", "", 0, 0);

    /* the status line and the meaning tree say where keys go */
    kui_app_frame(app, 864, 356);
    kui_meaning(kui_app_ui(app), meaning, sizeof meaning);
    CHECK(strstr(meaning, "Types into *Untitled - Notepad. Layout us.") != NULL,
          "the meaning tree says where keys go");
    CHECK(strstr(meaning, "for=person") != NULL, "the keys are the person's only");

    /* keys off: said, with the desktop's reason; a refusal forgets held keys */
    click(app, KEY_LEFT_SHIFT);
    take(app);
    told(app, WM_KEYS_PASSWORD, "", "the system's password dialog is open", 0, KEY_LEFT_SHIFT);
    CHECK(vk_engine_modifiers(&st.engine) == 0, "a refusal: Shift forgotten");
    CHECK(strstr(st.status_name, "Keys off: the system's password dialog is open") != NULL,
          "keys off, and why: %s", st.status_name);
    CHECK((st.faces[a_key].flags & VKF_OFF) != 0, "the keys look off");
    take(app);
    CHECK(taken_count == 0, "nothing was sent for the refusal");
    kui_app_destroy(app);
}

static void test_agents(void)
{
    kui_app *app = make(false, false);
    if (app == NULL)
        return;
    told(app, WM_KEYS_ON, "Notepad", "", 0, 0);
    kui_app_frame(app, 864, 356);
    read_meaning(app);
    kui_id id = key_id(KEY_A);
    CHECK(id != 0, "key A found");
    int r = kui_act(kui_app_ui(app), id, KUI_ACT_PRESS, KUI_SOURCE_AGENT, 7);
    kui_app_tick(app, clock_ms += 10);
    take(app);
    CHECK(r == -EACCES && taken_count == 0, "an agent's press is refused (%d), nothing sent", r);
    CHECK(strstr(kui_refusal(kui_app_ui(app)), "person") != NULL, "the refusal says why: %s",
          kui_refusal(kui_app_ui(app)));
    /* the program's own press (not the person's pointer) sends nothing either */
    r = kui_act(kui_app_ui(app), id, KUI_ACT_PRESS, KUI_SOURCE_PROGRAM, 0);
    kui_app_tick(app, clock_ms += 10);
    take(app);
    CHECK(taken_count == 0, "only the person's own pointer types (%d)", r);
    kui_app_destroy(app);
}

/* The id of the element named `name` in the meaning tree (0: none). */
static kui_id named_id(kui_app *app, const char *name)
{
    static char text[160 * 1024];
    char want[96];
    snprintf(want, sizeof want, "name=\"%s\"", name);
    kui_meaning(kui_app_ui(app), text, sizeof text);
    char *at = strstr(text, want);
    if (at == NULL)
        return 0;
    while (at > text && at[-1] != '\n')
        at--;
    char *id = strstr(at, " id=");
    char *end = strchr(at, '\n');
    if (id == NULL || (end != NULL && id > end))
        return 0;
    kui_id v = 0;
    for (const char *h = id + 4; (*h >= '0' && *h <= '9') || (*h >= 'a' && *h <= 'f'); h++)
        v = v * 16 + (uint64_t)(*h <= '9' ? *h - '0' : *h - 'a' + 10);
    return v;
}

static bool meaning_has(kui_app *app, const char *what)
{
    static char text[160 * 1024];
    kui_meaning(kui_app_ui(app), text, sizeof text);
    return strstr(text, what) != NULL;
}

/* Hover to type comes on only by the person's own click (review of
 * da97fe4: the settings file is anyone's of the person's to write). */
static void test_hover_needs_the_person(void)
{
    const char *root = "/tmp/vkeyboard-selftest-hover";
    (void)dir_create(root);
    struct settings *prefs = settings_open_in(root, "vkeyboard");
    CHECK(prefs != NULL, "settings opened in %s", root);
    if (prefs == NULL)
        return;
    settings_set_bool(prefs, "hover", "on", true);   /* as any program could */
    vk_app_init(&st, prefs, true);
    vk_app_read_layout(&st, "us");
    vk_app_rebuild(&st);
    struct kui_app_def def = { .size = sizeof def, .state = &st, .view = vk_view,
                               .update = vk_update, .user = &st, .setup = vk_setup,
                               .close_msg = MSG_CLOSE };
    kui_app *app = NULL;
    CHECK(kui_app_create(&def, &app) == 0, "the app was made");
    if (app != NULL) {
        told(app, WM_KEYS_ON, "Notepad", "", 0, 0);
        kui_app_frame(app, 864, 356);
        read_meaning(app);
        CHECK(!st.dwell_on && st.dwell_offer, "the file's hover to type is only offered");
        CHECK(!meaning_has(app, "Hover to type is on"), "and not said to be on");
        kui_id again = named_id(app, "Turn hover to type on again");
        CHECK(again != 0, "the strip offers it");
        /* resting on a key types nothing while it is only offered */
        struct vk_rect k = key_rect(KEY_K);
        pointer(app, KUI_EV_POINTER_MOVE, k.x + k.w / 2, k.y + k.h / 2);
        for (uint64_t t = clock_ms; t < clock_ms + 3000; t += VK_DWELL_STEP_MS)
            kui_app_tick(app, t);
        clock_ms += 3000;
        take(app);
        CHECK(taken_count == 0, "no hover typing before the person turns it on");
        pointer(app, KUI_EV_POINTER_MOVE, 2, 2);
        /* an agent's press, and the program's own message: nothing */
        int r = kui_act(kui_app_ui(app), again, KUI_ACT_PRESS, KUI_SOURCE_AGENT, 7);
        kui_app_tick(app, clock_ms += 10);
        CHECK(r == -EACCES && !st.dwell_on, "an agent can't turn it on (%d)", r);
        struct kui_msg m = { .size = sizeof m, .msg = MSG_DWELL_AGAIN,
                             .source = KUI_SOURCE_PROGRAM };
        CHECK(kui_app_deliver(app, &m), "delivered");
        m.msg = MSG_DWELL_ON;
        m.value = 1;
        CHECK(kui_app_deliver(app, &m), "delivered");
        CHECK(!st.dwell_on, "nor a message that isn't the person's");
        /* the person's click on the offer: on, and said so always */
        deliver(app, MSG_DWELL_AGAIN, 0);
        kui_app_tick(app, clock_ms += 10);
        CHECK(st.dwell_on && !st.dwell_offer, "the person's click turns it on");
        kui_app_frame(app, 864, 356);
        CHECK(meaning_has(app, "Hover to type is on"), "the strip says it is on");
        CHECK(strstr(st.status_name, "Hover to type is on.") != NULL,
              "so does the status: %s", st.status_name);
        told(app, WM_KEYS_PASSWORD, "", "the system's password dialog is open", 0, 0);
        kui_app_tick(app, clock_ms += 10);
        CHECK(strstr(st.status_name, "Hover to type is on.") != NULL,
              "with the keys off too: %s", st.status_name);
        CHECK(settings_get_bool(prefs, "hover", "on", false), "kept on for next time");
        deliver(app, MSG_DWELL_ON, 0);
        CHECK(!st.dwell_on && !st.dwell_offer && !settings_get_bool(prefs, "hover", "on", true),
              "turned off: no offer next time");
        kui_app_destroy(app);
    }
    settings_close(prefs);
    char path[FILE_PATH_MAX];
    snprintf(path, sizeof path, "%s/vkeyboard.conf", root);
    (void)file_delete(path);
    (void)dir_delete(root);
}

static void test_timing(void)
{
    kui_app *app = make(false, false);
    if (app == NULL)
        return;
    told(app, WM_KEYS_ON, "Notepad", "", 0, 0);
    kui_app_frame(app, 864, 356);
    read_meaning(app);
    deliver(app, MSG_DWELL_ON, 1);
    deliver(app, MSG_DWELL_MS, 800);
    CHECK(st.dwell_on && st.dwell_ms == 800, "hover to type on, 800 ms");
    struct vk_rect k = key_rect(KEY_K);
    pointer(app, KUI_EV_POINTER_MOVE, k.x + k.w / 2, k.y + k.h / 2);
    uint64_t start = clock_ms;
    for (uint64_t t = start; t < start + 700; t += VK_DWELL_STEP_MS)
        kui_app_tick(app, t);
    take(app);
    int kk = vk_board_find(&st.board, KEY_K);
    CHECK(taken_count == 0 && (st.faces[kk].flags & VKF_DWELL) &&
          st.faces[kk].dwell_permille > 700, "not typed before its time (%u, %u)",
          (unsigned)taken_count, (unsigned)st.faces[kk].dwell_permille);
    for (uint64_t t = start + 700; t <= start + 900; t += VK_DWELL_STEP_MS)
        kui_app_tick(app, t);
    take(app);
    CHECK(taken_count == 2 && sent(0, KEY_K, KEY_ACTION_PRESS) &&
          sent(1, KEY_K, KEY_ACTION_RELEASE), "typed after 800 ms (%u sent)",
          (unsigned)taken_count);
    for (uint64_t t = start + 900; t <= start + 3000; t += VK_DWELL_STEP_MS)
        kui_app_tick(app, t);
    take(app);
    CHECK(taken_count == 0, "once: resting longer types nothing more (%u)",
          (unsigned)taken_count);
    clock_ms = start + 3000;
    deliver(app, MSG_DWELL_ON, 0);

    /* key repeat: the person's delay, then the rate */
    st.repeat_delay_ms = 500;
    st.repeat_rate = 20;
    struct vk_rect x = key_rect(KEY_X);
    pointer(app, KUI_EV_POINTER_MOVE, x.x + x.w / 2, x.y + x.h / 2);
    pointer(app, KUI_EV_POINTER_DOWN, x.x + x.w / 2, x.y + x.h / 2);
    start = clock_ms;
    for (uint64_t t = start; t <= start + 450; t += 10)
        kui_app_tick(app, t);
    take(app);
    CHECK(taken_count == 1 && sent(0, KEY_X, KEY_ACTION_PRESS), "no repeat before the delay");
    for (uint64_t t = start + 460; t <= start + 1000; t += 10)
        kui_app_tick(app, t);
    take(app);
    size_t repeats = 0;
    for (size_t i = 0; i < taken_count; i++)
        repeats += taken[i].key == KEY_X && taken[i].action == KEY_ACTION_REPEAT;
    /* 500 ms delay, then every 50 ms: at 500, 550, ... 1000 = 10 or 11 */
    CHECK(repeats >= 9 && repeats <= 11 && repeats == taken_count, "repeats at the rate: %u",
          (unsigned)repeats);
    clock_ms = start + 1000;
    pointer(app, KUI_EV_POINTER_UP, x.x + x.w / 2, x.y + x.h / 2);
    for (uint64_t t = clock_ms; t <= clock_ms + 300; t += 10)
        kui_app_tick(app, t);
    take(app);
    CHECK(taken_count == 1 && sent(0, KEY_X, KEY_ACTION_RELEASE), "let go: no more repeats");
    /* with repeat off, nothing repeats */
    deliver(app, MSG_REPEAT_ON, 0);
    clock_ms += 1000;
    pointer(app, KUI_EV_POINTER_DOWN, x.x + x.w / 2, x.y + x.h / 2);
    for (uint64_t t = clock_ms; t <= clock_ms + 1500; t += 10)
        kui_app_tick(app, t);
    clock_ms += 1500;
    pointer(app, KUI_EV_POINTER_UP, x.x + x.w / 2, x.y + x.h / 2);
    take(app);
    CHECK(taken_count == 2, "repeat off: press and release only (%u)", (unsigned)taken_count);
    kui_app_destroy(app);
}

static void test_window(void)
{
    kui_app *app = make(false, false);
    if (app == NULL)
        return;
    told(app, WM_KEYS_ON, "Notepad", "", 0, 0);
    kui_app_frame(app, 864, 356);
    /* the number pad: on the board, and the window asked to grow */
    uint32_t before = kui_app_resize_asked(app, NULL, NULL);
    deliver(app, MSG_NUMPAD, 0);
    int32_t w = 0, h = 0;
    CHECK(st.numpad && vk_board_find(&st.board, KEY_KP_5) >= 0, "the number pad is shown");
    CHECK(kui_app_resize_asked(app, &w, &h) == before + 1 && w > 864 && h == 356,
          "the window grows for it: %dx%d", (int)w, (int)h);
    deliver(app, MSG_NUMPAD, 0);
    CHECK(!st.numpad && vk_board_find(&st.board, KEY_KP_5) < 0, "and hidden again");
    /* dock and float */
    uint32_t serial = 0;
    deliver(app, MSG_DOCK, 0);
    int32_t dock = kui_app_dock(app, &serial);
    CHECK(st.docked && dock == vk_dock_points(1080, 100) && serial > 0,
          "docked: the bottom asked for (%d points)", (int)dock);
    CHECK(vk_board_find(&st.board, KEY_F1) < 0 && st.board.docked, "the docked board");
    deliver(app, MSG_DOCK, 0);
    CHECK(!st.docked && kui_app_dock(app, NULL) == 0, "floating again: the bottom given back");
    CHECK(vk_dock_points(1080, 100) == 410 && vk_dock_points(480, 100) == 240 &&
          vk_dock_points(2160, 200) == 210, "the dock's height: %d %d %d",
          (int)vk_dock_points(1080, 100), (int)vk_dock_points(480, 100),
          (int)vk_dock_points(2160, 200));
    /* sticky keys off: a modifier is held until clicked again */
    deliver(app, MSG_STICKY, 0);
    CHECK(!st.sticky && !st.engine.sticky, "sticky keys off");
    /* the options page instead of the keys, and back */
    deliver(app, MSG_OPTIONS, 0);
    kui_app_frame(app, 864, 356);
    kui_meaning(kui_app_ui(app), meaning, sizeof meaning);
    bool hover_there = strstr(meaning, "name=\"Hover to type\"") != NULL;
    read_meaning(app);
    CHECK(st.options && hover_there && custom_count == 1,
          "the options page: no keys, only the status (%d customs)", custom_count);
    deliver(app, MSG_OPTIONS, 0);
    kui_app_destroy(app);

    /* settings: kept, and read back */
    const char *root = "/tmp/vkeyboard-selftest";
    (void)dir_create(root);
    struct settings *prefs = settings_open_in(root, "vkeyboard");
    CHECK(prefs != NULL, "settings opened in %s", root);
    if (prefs == NULL)
        return;
    vk_app_init(&st, prefs, true);
    st.numpad = true;
    st.docked = true;
    st.sticky = false;
    st.dwell_on = true;
    st.dwell_ms = 1700;
    st.repeat_on = false;
    st.float_w = 1000;
    st.float_h = 400;
    vk_save(&st);
    settings_close(prefs);
    prefs = settings_open_in(root, "vkeyboard");
    vk_app_init(&st, prefs, true);
    CHECK(st.numpad && st.docked && !st.sticky && st.dwell_ms == 1700 &&
          !st.repeat_on && st.float_w == 1000 && st.float_h == 400, "every setting read back");
    /* hover to type: kept as an offer, never on from the file */
    CHECK(!st.dwell_on && st.dwell_offer, "a saved hover to type is offered, not on");
    /* a hand-edited file out of range: held to the limits */
    settings_set_int(prefs, "hover", "ms", 99999);
    settings_set_int(prefs, "window", "width", 5);
    vk_app_init(&st, prefs, true);
    CHECK(st.dwell_ms == VK_DWELL_MAX_MS && st.float_w == 0, "bad values are not taken");
    settings_close(prefs);
    char path[FILE_PATH_MAX];
    snprintf(path, sizeof path, "%s/vkeyboard.conf", root);
    (void)file_delete(path);
    (void)dir_delete(root);
}

/* Where the first element whose name starts with `name` is (its at=). */
static struct vk_rect rect_named(kui_app *app, const char *name)
{
    char want[96];
    snprintf(want, sizeof want, "name=\"%s", name);
    kui_meaning(kui_app_ui(app), meaning, sizeof meaning);
    char *line = strstr(meaning, want);
    if (line == NULL)
        return (struct vk_rect){ -100, -100, 0, 0 };
    while (line > meaning && line[-1] != '\n')
        line--;
    char *at = strstr(line, " at="), *end = strchr(line, '\n');
    if (at == NULL || (end != NULL && at > end))
        return (struct vk_rect){ -100, -100, 0, 0 };
    int v[4] = { 0, 0, 0, 0 };
    char *q = at + 4;
    for (int i = 0; i < 4; i++) {
        bool neg = *q == '-';
        if (neg)
            q++;
        while (*q >= '0' && *q <= '9')
            v[i] = v[i] * 10 + (*q++ - '0');
        if (neg)
            v[i] = -v[i];
        if (*q == ',')
            q++;
    }
    return (struct vk_rect){ v[0], v[1], v[2], v[3] };
}

/* K786: the floating keyboard moves by its grip and its gaps (a drag
 * handed to the desktop, once per press; a press on a key types and
 * moves nothing; an agent can't); the docked one's edge sizes it within
 * the limits, and the height is kept. */
static void test_move_and_size(void)
{
    kui_app *app = make(false, false);
    if (app == NULL)
        return;
    told(app, WM_KEYS_ON, "Notepad", "", 0, 0);
    kui_app_frame(app, 864, 356);
    struct vk_rect grip = rect_named(app, "Move the keyboard");
    CHECK(grip.w == VK_GRIP_PT && grip.h > 10 && grip.x < 40,
          "the grip at the strip's left: %d,%d %dx%d", grip.x, grip.y, grip.w, grip.h);
    CHECK(kui_app_move_asked(app, NULL) == 0, "no move yet");
    int32_t gx = grip.x + grip.w / 2, gy = grip.y + grip.h / 2;
    pointer(app, KUI_EV_POINTER_MOVE, gx, gy);
    pointer(app, KUI_EV_POINTER_DOWN, gx, gy);
    CHECK(kui_app_move_asked(app, NULL) == 0, "a press alone moves nothing");
    pointer(app, KUI_EV_POINTER_MOVE, gx + 12, gy + 5);
    pointer(app, KUI_EV_POINTER_MOVE, gx + 30, gy + 9);
    uint32_t window = 9;
    CHECK(kui_app_move_asked(app, &window) == 1 && window == 0 && st.moving,
          "a drag of the grip: the desktop asked once to move the window");
    pointer(app, KUI_EV_POINTER_UP, gx + 30, gy + 9);
    CHECK(!st.moving, "let go");
    take(app);
    CHECK(taken_count == 0, "nothing typed");
    /* a gap between the keys moves it too */
    kui_app_frame(app, 864, 356);
    kui_meaning(kui_app_ui(app), meaning, sizeof meaning);
    int gaps = 0;
    for (const char *at = meaning; (at = strstr(at, "name=\"Move the keyboard\"")) != NULL; at++)
        gaps++;
    CHECK(gaps >= 2, "the grip and the gaps can hold it: %d", gaps);
    /* a key pressed and dragged types; it never moves the window */
    struct vk_rect k = key_rect(KEY_G);
    clock_ms += 600;
    pointer(app, KUI_EV_POINTER_MOVE, k.x + k.w / 2, k.y + k.h / 2);
    pointer(app, KUI_EV_POINTER_DOWN, k.x + k.w / 2, k.y + k.h / 2);
    pointer(app, KUI_EV_POINTER_MOVE, k.x + k.w / 2 + 40, k.y + k.h / 2 + 20);
    pointer(app, KUI_EV_POINTER_UP, k.x + k.w / 2 + 40, k.y + k.h / 2 + 20);
    CHECK(kui_app_move_asked(app, NULL) == 1, "a key's drag moves nothing");
    /* an agent's message on the grip: nothing */
    struct kui_msg m = { .size = sizeof m, .msg = MSG_GRIP, .source = KUI_SOURCE_AGENT,
                         .agent = 4, .what = KUI_WHAT_DRAG, .button = 1 };
    CHECK(kui_app_deliver(app, &m), "delivered");
    CHECK(kui_app_move_asked(app, NULL) == 1 && !st.moving, "an agent can't move it");
    kui_app_destroy(app);

    /* the docked edge, at 100% on a 1080-pixel screen (410 points) */
    CHECK(vk_dock_drag(410, 5, -25, 100) == 420 && vk_dock_drag(410, 5, 35, 100) == 380 &&
          vk_dock_drag(410, 5, 900, 100) == VK_DOCK_MIN_PX &&
          vk_dock_drag(300, 5, -900, 200) == VK_DOCK_MAX_PX / 2,
          "the edge follows the pointer within the limits: %d %d %d %d",
          (int)vk_dock_drag(410, 5, -25, 100), (int)vk_dock_drag(410, 5, 35, 100),
          (int)vk_dock_drag(410, 5, 900, 100), (int)vk_dock_drag(300, 5, -900, 200));
    const char *root = "/tmp/vkeyboard-selftest-dock";
    (void)dir_create(root);
    struct settings *prefs = settings_open_in(root, "vkeyboard");
    CHECK(prefs != NULL, "settings opened in %s", root);
    if (prefs == NULL)
        return;
    vk_app_init(&st, prefs, true);
    st.docked = true;
    vk_app_read_layout(&st, "us");
    vk_app_rebuild(&st);
    struct kui_app_def def = { .size = sizeof def, .state = &st, .view = vk_view,
                               .update = vk_update, .user = &st, .setup = vk_setup,
                               .close_msg = MSG_CLOSE };
    app = NULL;
    CHECK(kui_app_create(&def, &app) == 0, "the docked app was made");
    if (app != NULL) {
        told(app, WM_KEYS_ON, "Notepad", "", 0, 0);
        uint32_t serial = 0;
        int32_t first = kui_app_dock(app, &serial);
        CHECK(first == vk_dock_points(1080, 100), "docked at the screen's share: %d", first);
        kui_app_frame(app, 1920, first);
        CHECK(rect_named(app, "Move the keyboard").w == 0, "no grip while docked");
        struct vk_rect edge = rect_named(app, "Keyboard height");
        CHECK(edge.y == 0 && edge.w == 1920 && edge.h == VK_EDGE_PT,
              "the edge along the top: %d,%d %dx%d", edge.x, edge.y, edge.w, edge.h);
        int32_t ex = 960, ey = edge.h / 2;
        pointer(app, KUI_EV_POINTER_MOVE, ex, ey);
        pointer(app, KUI_EV_POINTER_DOWN, ex, ey);
        pointer(app, KUI_EV_POINTER_MOVE, ex, ey + 60);     /* down: shorter */
        CHECK(kui_app_dock(app, NULL) == first - 60, "60 points shorter: %d",
              (int)kui_app_dock(app, NULL));
        kui_app_frame(app, 1920, first - 60);               /* the desktop did it */
        pointer(app, KUI_EV_POINTER_MOVE, ex, ey + 10);     /* 10 more */
        CHECK(kui_app_dock(app, NULL) == first - 70, "follows on: %d",
              (int)kui_app_dock(app, NULL));
        pointer(app, KUI_EV_POINTER_MOVE, ex, ey + 2000);   /* far: the least */
        CHECK(kui_app_dock(app, NULL) == VK_DOCK_MIN_PX, "never below the least: %d",
              (int)kui_app_dock(app, NULL));
        pointer(app, KUI_EV_POINTER_UP, ex, ey + 2000);
        CHECK(!st.sizing && st.dock_kept_px == VK_DOCK_MIN_PX &&
              settings_get_int(prefs, "board", "dock_height", 0) == VK_DOCK_MIN_PX,
              "let go: the height kept (%d)", (int)st.dock_kept_px);
        /* an agent's drag on the edge: nothing */
        uint32_t before = 0;
        kui_app_dock(app, &before);
        struct kui_msg am = { .size = sizeof am, .msg = MSG_DOCK_EDGE,
                              .source = KUI_SOURCE_AGENT, .agent = 4, .what = KUI_WHAT_DOWN,
                              .button = 1 };
        CHECK(kui_app_deliver(app, &am), "delivered");
        am.what = KUI_WHAT_DRAG;
        am.y = -300;
        CHECK(kui_app_deliver(app, &am), "delivered");
        kui_app_dock(app, &serial);
        CHECK(serial == before && !st.sizing, "an agent can't size it");
        kui_app_destroy(app);
    }
    settings_close(prefs);
    /* opened again: docked at the kept height */
    prefs = settings_open_in(root, "vkeyboard");
    vk_app_init(&st, prefs, true);
    CHECK(st.dock_kept_px == VK_DOCK_MIN_PX &&
          vk_dock_height(&st, 1080, 100) == VK_DOCK_MIN_PX &&
          vk_dock_height(&st, 1080, 200) == VK_DOCK_MIN_PX / 2,
          "the kept height comes back: %d", (int)vk_dock_height(&st, 1080, 100));
    settings_set_int(prefs, "board", "dock_height", 5000);
    vk_app_init(&st, prefs, true);
    CHECK(st.dock_kept_px == 0 && vk_dock_height(&st, 1080, 100) == vk_dock_points(1080, 100),
          "a hand-edited height out of range is not taken");
    settings_close(prefs);
    char path[FILE_PATH_MAX];
    snprintf(path, sizeof path, "%s/vkeyboard.conf", root);
    (void)file_delete(path);
    (void)dir_delete(root);
}

/* ---------------------------------------------------------- pictures -- */

#define GOLDEN_VK_NORMAL     0x943428df20a909f3ull
#define GOLDEN_VK_SHIFT      0xfa425a2d3487b641ull
#define GOLDEN_VK_CAPS       0x56bc1c3a88125791ull
#define GOLDEN_VK_DOCKED     0x0eaef6501c1d8e52ull
#define GOLDEN_VK_CONTRAST   0x776d0874e804c134ull
#define GOLDEN_VK_LIGHT      0x520152343952b946ull
#define GOLDEN_VK_SCALED     0x68f8a4bcb69e7c6cull

enum shown { SHOW_NORMAL, SHOW_SHIFT, SHOW_CAPS };

static void picture(const char *name, bool docked, bool numpad, enum shown how,
                    const struct kui_choices *choices, int32_t w, int32_t h, uint64_t expected)
{
    kui_app *app = make(docked, numpad);
    if (app == NULL)
        return;
    checks++;
    if (choices != NULL &&
        kui_app_follow(app, choices, kui_system_theme(choices->dark)) < 0) {
        printf("FAIL picture %s: the choices\n", name);
        failures++;
    }
    told(app, WM_KEYS_ON, "*Untitled - Notepad", "", how == SHOW_CAPS ? MOD_CAPS_LOCK | MOD_NUM_LOCK
                                                                      : MOD_NUM_LOCK, 0);
    kui_app_frame(app, w, h);
    read_meaning(app);
    if (how == SHOW_SHIFT) {
        click(app, KEY_LEFT_SHIFT);
        take(app);
    }
    if (how == SHOW_CAPS) {
        /* the pointer resting on Enter (hovered) */
        struct vk_rect e = key_rect(KEY_ENTER);
        pointer(app, KUI_EV_POINTER_MOVE, e.x + e.w / 2, e.y + e.h / 2);
    }
    kui_app_frame(app, w, h);
    struct gfx_surface s;
    if (gfx_surface_alloc(&s, w, h) < 0) {
        printf("FAIL picture %s: no memory\n", name);
        failures++;
        kui_app_destroy(app);
        return;
    }
    kui_paint(kui_app_ui(app), &s, true);
    if (golden_check("vkeyboard", name, &s, expected) < 0)
        failures++;
    gfx_surface_free(&s);
    kui_app_destroy(app);
}

/* The sizes are the design pictures' (the owner's choice, design A and
 * C): the floating keyboard with its number pad as the 1054 x 351
 * contents of a window, the docked one along a 1920 x 1080 screen
 * (vk_dock_points(1080) = 410 lines), so the app can be shown in the
 * same frames. */
static void test_pictures(void)
{
    struct kui_choices dark = { .size = sizeof dark, .dark = true, .scale = 100,
                                .text_size = 100, .week_start = 1 };
    struct kui_choices light = dark, contrast = dark, scaled = dark;
    light.dark = false;
    contrast.high_contrast = true;
    scaled.scale = 150;
    picture("normal", false, true, SHOW_NORMAL, &dark, 1054, 351, GOLDEN_VK_NORMAL);
    picture("shift", false, false, SHOW_SHIFT, &dark, 864, 356, GOLDEN_VK_SHIFT);
    picture("caps", false, false, SHOW_CAPS, &dark, 864, 356, GOLDEN_VK_CAPS);
    picture("docked", true, false, SHOW_NORMAL, &dark, 1920, 410, GOLDEN_VK_DOCKED);
    picture("contrast", false, true, SHOW_NORMAL, &contrast, 1054, 351, GOLDEN_VK_CONTRAST);
    picture("light", false, true, SHOW_NORMAL, &light, 1054, 351, GOLDEN_VK_LIGHT);
    picture("scaled", false, false, SHOW_NORMAL, &scaled, 1296, 534, GOLDEN_VK_SCALED);
}

int vk_selftest(void)
{
    test_geometry();
    test_docked_space_bar();
    test_layout_told();
    test_clicks();
    test_agents();
    test_timing();
    test_hover_needs_the_person();
    test_window();
    test_move_and_size();
    test_pictures();
    if (failures > 0) {
        printf("vkeyboard selftest: %d of %d checks FAILED\n", failures, checks);
        return 1;
    }
    printf("vkeyboard selftest: all %d checks passed\n", checks);
    return 0;
}

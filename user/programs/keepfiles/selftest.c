/*
 * keepfiles/selftest.c - `keepfiles --selftest [--golden-out DIR]`
 *
 * Nothing here asks the kernel anything: a made-up kernel (struct
 * kf_backend) answers, so no test ever sets up a disk.
 *
 * THE PICTURES. Every screen in a fixed state, drawn headless and hashed
 * (golden.h). The screens' look is the reference look the window had
 * before it moved to kui (TK7; the old pictures are in the commit before
 * the move): a changed hash is printed with the new number, and the
 * picture is looked at (--golden-out) before the number here changes.
 *
 * THE WINDOW, driven as the person and as an agent would:
 *   - an agent can press nothing, type nothing and move nothing (the
 *     window is KUI_PERSON_ONLY), and a message that claims to be an
 *     agent's does nothing either;
 *   - the password is the system password box: never in the meaning
 *     tree, wiped from the program as soon as it was handed over, wrong
 *     ones said in words; the request carries the size chosen;
 *   - the setup is followed by the program's own timer; the recovery key
 *     is shown, in no meaning tree, and wiped once written down;
 *   - the X while working or while the key shows says why it stays;
 *   - "Not now", "Don't ask again" (and when the stick can't note it),
 *     "Ask at login again", "Try again", Esc on each screen.
 */
#include "keepfiles.h"
#include "golden.h"
#include "gfx/system.h"             /* gfx_surface_alloc */

static int checks, failures;

#define CHECK(cond, what)                                                       \
    do {                                                                        \
        checks++;                                                               \
        if (!(cond)) {                                                          \
            failures++;                                                         \
            printf("keepfiles selftest: FAILED line %d: %s\n", __LINE__, what);  \
        }                                                                       \
    } while (0)

/* ------------------------------------------------- the made-up kernel -- */

static struct {
    struct disk_keep_info info;     /* what INFO says                      */
    int info_result;
    int choose_result;
    uint32_t choices[8];
    int choice_count;
    int start_result;
    int starts;
    struct disk_keep_request last;  /* the last START's request (password
                                       kept only to check it, then wiped) */
    struct disk_keep_status status; /* what STATUS says                    */
    int status_calls;
} fake;

static int fake_info(struct disk_keep_info *out, bool at_login)
{
    (void)at_login;
    if (fake.info_result < 0)
        return fake.info_result;
    *out = fake.info;
    return 0;
}

static int fake_choose(uint32_t choice)
{
    if (fake.choice_count < 8)
        fake.choices[fake.choice_count++] = choice;
    return fake.choose_result;
}

static int fake_start(struct disk_keep_request *req)
{
    fake.starts++;
    fake.last = *req;
    return fake.start_result;
}

static int fake_status(struct disk_keep_status *out)
{
    fake.status_calls++;
    *out = fake.status;
    /* the key is handed over once */
    kf_wipe(fake.status.recovery_key, sizeof fake.status.recovery_key);
    return 0;
}

static const struct kf_backend made_up = {
    .info = fake_info, .choose = fake_choose, .start = fake_start, .status = fake_status,
};

/* -------------------------------------------------------------- scenes -- */

/* The scenes' clock: each window starts at the same time, so a picture
 * (the spinner's turn) never depends on what ran before it. */
static uint64_t clock_ms;

/* A 32 GB stick with 28.5 GB free after Kovalen's partitions. */
static void stick(void)
{
    clock_ms = 1000;
    memset(&kf, 0, sizeof kf);
    memset(&fake, 0, sizeof fake);
    kf.be = &made_up;
    kf.info.state = DISK_KEEP_FREE;
    kf.info.flags = DISK_KEEP_ASK;
    strlcpy(kf.info.disk, "usb0", sizeof kf.info.disk);
    kf.info.disk_sectors = 32768ull * KF_MIB;
    kf.info.free_start = 1024ull * KF_MIB;
    kf.info.free_sectors = 29184ull * KF_MIB;
    kf.info.min_sectors = 1024ull * KF_MIB;
    kf.size = kf.info.free_sectors;
    fake.info = kf.info;
}

static int settle(kui_app *a)
{
    clock_ms += 10;
    kui_app_tick(a, clock_ms);
    struct kui_event none = { .size = sizeof none, .time_ms = clock_ms };
    kui_app_event(a, &none);
    return kui_app_frame(a, KF_WINDOW_W, KF_WINDOW_H);
}

static int open_window(kui_app **out)
{
    struct kui_app_def def = kf_app_def();
    int r = kui_app_create(&def, out);
    if (r < 0)
        return r;
    r = kui_app_frame(*out, KF_WINDOW_W, KF_WINDOW_H);
    if (r == 0)
        r = settle(*out);           /* the keyboard on the first control */
    if (r < 0) {
        kui_app_destroy(*out);
        *out = NULL;
        kf.kui = NULL;
    }
    return r;
}

static void close_window(kui_app *a)
{
    kui_app_destroy(a);
    kf.kui = NULL;
}

static void hover(kui_app *a, kui_id id)
{
    struct gfx_rect r;
    if (!kui_rect_of(kui_app_ui(a), id, &r))
        return;
    struct kui_event e = { .size = sizeof e, .kind = KUI_EV_POINTER_MOVE,
                           .x = r.x + r.w / 2, .y = r.y + r.h / 2, .time_ms = clock_ms };
    kui_app_event(a, &e);
    settle(a);
}

/* The screens, as the old window drew them (the same made-up facts). */
static int scene(int n, kui_app **a)
{
    stick();
    switch (n) {
    case 0:                             /* root's login offers it */
        kf.login = true;
        kf.screen = KF_ASK;
        break;
    case 1:                             /* from Settings, the size chosen */
        kf.screen = KF_ASK;
        kf.size = 12288ull * KF_MIB;
        break;
    case 2:                             /* a partition is there already */
        kf.login = true;
        kf.info.state = DISK_KEEP_EXISTING;
        strlcpy(kf.info.device, "usb0p3", sizeof kf.info.device);
        kf.info.existing_sectors = 14848ull * KF_MIB;
        strlcpy(kf.info.existing_what, "exFAT \"DATA\"", sizeof kf.info.existing_what);
        kf.screen = KF_ASK;
        break;
    case 3:                             /* a setup cut short */
        kf.info.state = DISK_KEEP_EXISTING;
        kf.info.flags |= DISK_KEEP_UNFINISHED;
        strlcpy(kf.info.device, "usb0p3", sizeof kf.info.device);
        kf.info.existing_sectors = 29184ull * KF_MIB;
        kf.screen = KF_ASK;
        break;
    case 4:                             /* the password, a wrong one before */
        kf.screen = KF_PASSWORD;
        strlcpy(kf.password, "secret", sizeof kf.password);
        snprintf(kf.error, sizeof kf.error, "That is not root's password.");
        break;
    case 5:                             /* the second step */
        kf.screen = KF_WORKING;
        kf.status.state = DISK_KEEP_WORKING;
        kf.status.step = 2;
        strlcpy(kf.status.phase, "Copying the files of /home (412 of 1630)",
                sizeof kf.status.phase);
        fake.status = kf.status;
        break;
    case 6:
        kf.screen = KF_KEY;
        strlcpy(kf.key, "K7QF-2MXD-9RTA-HB4C-WL8N-3ZEP", sizeof kf.key);
        kf.key_version = 1;
        break;
    case 7:
        kf.screen = KF_DONE;
        strlcpy(kf.status.message, "Your files are now kept on usb0p3 (28.5 GB), "
                "encrypted.", sizeof kf.status.message);
        break;
    case 8:
        kf.screen = KF_FAILED;
        strlcpy(kf.status.message, "The stick refused a write at 2.1 GB (I/O error). "
                "Nothing of Kovalen's own changed.", sizeof kf.status.message);
        break;
    case 9:                             /* "Don't ask again" was chosen */
        kf.info.state = DISK_KEEP_FREE;
        kf.info.flags = DISK_KEEP_DECLINED;
        strlcpy(kf.info.why, "Root's login doesn't offer to keep your files on this "
                "stick any more. You can still set it up here.", sizeof kf.info.why);
        kf.screen = KF_CANT;
        break;
    default:
        return -EINVAL;
    }
    fake.info = kf.info;
    int r = open_window(a);
    if (r == 0 && n == 1) {             /* the slider has the keys, as before */
        (void)kui_act(kui_app_ui(*a), kf_slider_id(), KUI_ACT_FOCUS, KUI_SOURCE_PROGRAM, 0);
        settle(*a);
        hover(*a, kf_button_id("set-up"));
    }
    return r;
}

/* The reference pictures, at 100% in the dark theme (TK7: drawn by kui
 * since the move; the pictures before are the commit before it). */
#define GOLDEN_KF_ASK       0x964c567d47d78b6dull
#define GOLDEN_KF_SLIDER    0x4732e04481a12e89ull
#define GOLDEN_KF_EXISTING  0x9d3f72fe8770815aull
#define GOLDEN_KF_FINISH    0x2cb5068696393e7aull
#define GOLDEN_KF_PASSWORD  0xc484b87a87bf417bull
#define GOLDEN_KF_WORKING   0x9ca1a9d25bfd05e5ull
#define GOLDEN_KF_KEY       0x03d24e33b0a4c26aull
#define GOLDEN_KF_DONE      0xc7d58dfa9020da0dull
#define GOLDEN_KF_FAILED    0x64415aad8fe46d8dull
#define GOLDEN_KF_CANT      0x9f7d4e4689280ae4ull

static void test_pictures(void)
{
    static const struct { const char *name; uint64_t expected; } scenes[] = {
        { "ask", GOLDEN_KF_ASK },         { "slider", GOLDEN_KF_SLIDER },
        { "existing", GOLDEN_KF_EXISTING }, { "finish", GOLDEN_KF_FINISH },
        { "password", GOLDEN_KF_PASSWORD }, { "working", GOLDEN_KF_WORKING },
        { "key", GOLDEN_KF_KEY },         { "done", GOLDEN_KF_DONE },
        { "failed", GOLDEN_KF_FAILED },   { "cant", GOLDEN_KF_CANT },
    };
    struct gfx_surface s;
    if (gfx_surface_alloc(&s, KF_WINDOW_W, KF_WINDOW_H) < 0) {
        CHECK(false, "memory for the pictures");
        return;
    }
    for (int i = 0; i < (int)(sizeof scenes / sizeof scenes[0]); i++) {
        kui_app *a = NULL;
        int r = scene(i, &a);
        CHECK(r == 0, scenes[i].name);
        if (r < 0)
            continue;
        kui_paint(kui_app_ui(a), &s, true);
        checks++;
        if (golden_check("keepfiles", scenes[i].name, &s, scenes[i].expected) < 0)
            failures++;
        close_window(a);
    }
    gfx_surface_free(&s);
}

/* -------------------------------------------------------------- window -- */

static int press(kui_app *a, kui_id id, enum kui_source source)
{
    int r = kui_act(kui_app_ui(a), id, KUI_ACT_PRESS, source, source == KUI_SOURCE_AGENT ? 7 : 0);
    settle(a);
    return r;
}

/* An agent's typing: kui_act_text (refused for a password box). */
static int agent_types(kui_app *a, const char *text)
{
    int r = kui_act_text(kui_app_ui(a), kf_password_id(), text, strlen(text),
                         KUI_SOURCE_AGENT, 7);
    settle(a);
    return r;
}

/* The person's typing: keys into the password box (no kui_act types a
 * password, whoever asks), replacing what is there. */
static void type(kui_app *a, const char *text)
{
    (void)kui_act(kui_app_ui(a), kf_password_id(), KUI_ACT_FOCUS, KUI_SOURCE_PROGRAM, 0);
    settle(a);
    struct kui_event all = { .size = sizeof all, .kind = KUI_EV_KEY_DOWN, .key = 'a',
                             .modifiers = KUI_MOD_CTRL, .time_ms = clock_ms };
    kui_app_event(a, &all);
    struct kui_event e = { .size = sizeof e, .kind = KUI_EV_TEXT, .text = text,
                           .text_len = (uint32_t)strlen(text), .time_ms = clock_ms };
    kui_app_event(a, &e);
    settle(a);
}

static void deliver(kui_app *a, uint32_t msg, int64_t value, enum kui_source source)
{
    struct kui_msg m = { .size = sizeof m, .msg = msg, .value = value, .source = source,
                         .agent = source == KUI_SOURCE_AGENT ? 7 : 0 };
    kui_app_deliver(a, &m);
    settle(a);
}

static void escape(kui_app *a)
{
    struct kui_msg m = { .size = sizeof m, .msg = KF_MSG_KEYS, .what = KUI_WHAT_KEY,
                         .value = KUI_KEY_ESCAPE, .source = KUI_SOURCE_PERSON };
    kui_app_deliver(a, &m);
    settle(a);
}

static bool meaning_has(kui_app *a, const char *what)
{
    static char meaning[64 * 1024];
    size_t n = kui_meaning(kui_app_ui(a), meaning, sizeof meaning);
    if (n == 0 || n >= sizeof meaning)
        return false;
    meaning[n] = '\0';
    return strstr(meaning, what) != NULL;
}

static bool all_zero(const void *p, size_t n)
{
    const uint8_t *b = p;
    for (size_t i = 0; i < n; i++)
        if (b[i] != 0)
            return false;
    return true;
}

/* Time passes: the poll timer fires. */
static void wait_ms(kui_app *a, uint32_t ms)
{
    for (uint32_t t = 0; t < ms; t += 50) {
        clock_ms += 50;
        kui_app_tick(a, clock_ms);
        kui_app_frame(a, KF_WINDOW_W, KF_WINDOW_H);
    }
}

/* From the offer at root's login to the recovery key and the end. */
static void test_whole_way(void)
{
    kui_app *a = NULL;
    stick();
    kf.login = true;
    kf_first_screen();
    CHECK(kf.screen == KF_ASK, "the offer first");
    if (open_window(&a) < 0) {
        CHECK(false, "the window opens");
        return;
    }
    kui_ui *ui = kui_app_ui(a);
    CHECK(fake.status_calls == 1, "the window looked once for a key left waiting");
    fake.status_calls = 0;
    CHECK(kui_focused(ui) == kf_button_id("set-up"), "the keyboard starts on Set up");
    CHECK(meaning_has(a, "for=person"), "the meaning tree says the window is the person's");

    /* An agent: refused by kui with the rule's words; nothing happens. */
    CHECK(press(a, kf_button_id("set-up"), KUI_SOURCE_AGENT) == -EACCES, "agent: Set up");
    CHECK(kui_refusal(ui)[0] != '\0', "the refusal says why");
    CHECK(press(a, kf_button_id("never"), KUI_SOURCE_AGENT) == -EACCES, "agent: Don't ask");
    CHECK(kui_act_value(ui, kf_slider_id(), 2048, KUI_SOURCE_AGENT, 7) == -EACCES,
          "agent: the size");
    /* ... and a message that claims to be an agent's does nothing */
    deliver(a, KF_MSG_SET_UP, 0, KUI_SOURCE_AGENT);
    deliver(a, KF_MSG_NEVER, 0, KUI_SOURCE_AGENT);
    deliver(a, KF_MSG_SIZE, 2048, KUI_SOURCE_AGENT);
    deliver(a, KF_MSG_POLL, 0, KUI_SOURCE_AGENT);
    CHECK(kf.screen == KF_ASK && fake.choice_count == 0 && kf.size == kf.info.free_sectors &&
          fake.status_calls == 0, "agent messages change nothing");

    /* The person's size: whole MiB, kept in range. */
    uint64_t step = kf_size_step() / KF_MIB, want = 1024 + 5 * step;
    CHECK(kui_act_value(ui, kf_slider_id(), (int64_t)want, KUI_SOURCE_PERSON, 0) == 0,
          "the size");
    settle(a);
    CHECK(kf.size == want * KF_MIB, "five steps up chosen");
    deliver(a, KF_MSG_SIZE, 1, KUI_SOURCE_PERSON);
    CHECK(kf.size == kf.info.min_sectors, "never below the least");
    deliver(a, KF_MSG_SIZE, INT32_MAX, KUI_SOURCE_PERSON);
    CHECK(kf.size == kf.info.free_sectors, "never above the free space");
    deliver(a, KF_MSG_SIZE, 1024, KUI_SOURCE_PERSON);
    deliver(a, KF_MSG_SIZE, (1ll << 53) + 1, KUI_SOURCE_PERSON); /* x 2048 wraps to 2048 */
    CHECK(kf.size == kf.info.free_sectors, "a huge size: all of it, no wrap");
    deliver(a, KF_MSG_SIZE, 12288, KUI_SOURCE_PERSON);     /* (as a drag ends) */
    CHECK(kf.size == 12288ull * KF_MIB, "12 GB");

    /* Set up: the password box, with the keyboard; Start waits for it. */
    CHECK(press(a, kf_button_id("set-up"), KUI_SOURCE_PERSON) == 0, "Set up");
    settle(a);
    CHECK(kf.screen == KF_PASSWORD, "the password screen");
    CHECK(kui_focused(ui) == kf_password_id(), "the keyboard in the password box");
    CHECK(press(a, kf_button_id("start"), KUI_SOURCE_PERSON) == -EPERM, "Start waits");
    CHECK(agent_types(a, "hunter2") != 0 && kf.password[0] == '\0',
          "an agent types no password");
    type(a, "hunter2");
    CHECK(strcmp(kf.password, "hunter2") == 0, "the person types it");
    CHECK(!meaning_has(a, "hunter2"), "the password is in no meaning tree");

    /* A wrong one: said, wiped, typed again. */
    fake.start_result = -EACCES;
    CHECK(press(a, kf_button_id("start"), KUI_SOURCE_PERSON) == 0, "Start");
    CHECK(fake.starts == 1 && strcmp(fake.last.password, "hunter2") == 0 &&
          fake.last.sectors == 12288ull * KF_MIB && fake.last.use_existing == 0,
          "the request: the password and the size");
    kf_wipe(&fake.last, sizeof fake.last);
    CHECK(all_zero(kf.password, sizeof kf.password), "the password wiped at once");
    CHECK(kf.screen == KF_PASSWORD && strstr(kf.error, "not root's password") != NULL,
          "a wrong password is said");
    fake.start_result = -EAGAIN;
    type(a, "again");
    CHECK(kf.error[0] == '\0', "typing clears the message");
    press(a, kf_button_id("start"), KUI_SOURCE_PERSON);
    CHECK(strstr(kf.error, "wait a little") != NULL, "too many: wait");

    /* The right one, by Enter in the box: the setup starts. */
    fake.start_result = 0;
    fake.status.state = DISK_KEEP_WORKING;
    fake.status.step = 1;
    strlcpy(fake.status.phase, "Making the partition", sizeof fake.status.phase);
    type(a, "hunter2");
    struct kui_msg submit = { .size = sizeof submit, .msg = KF_MSG_PASSWORD,
                              .value = KUI_EDIT_SUBMIT, .text = "hunter2", .text_len = 7,
                              .source = KUI_SOURCE_PERSON };
    kui_app_deliver(a, &submit);
    settle(a);
    CHECK(fake.starts == 3 && kf.screen == KF_WORKING && kf.poll_timer > 0,
          "Enter starts it, and the window follows it");
    kf_wipe(&fake.last, sizeof fake.last);
    CHECK(all_zero(kf.password, sizeof kf.password), "wiped again");
    wait_ms(a, 600);
    CHECK(fake.status_calls >= 2 && meaning_has(a, "Making the partition"), "followed");

    /* The X while it works: the window stays and says why. */
    kui_app_close(a);
    settle(a);
    CHECK(!kui_app_done(a, NULL) && kf.notice[0] != '\0', "the X while working: why it stays");
    escape(a);
    CHECK(!kui_app_done(a, NULL) && kf.screen == KF_WORKING, "Esc stops nothing");

    /* Finished: the key, once, on the screen only. */
    fake.status.state = DISK_KEEP_FINISHED;
    fake.status.step = 3;
    strlcpy(fake.status.recovery_key, "AAAA-BBBB-CCCC-DDDD-EEEE-FFFF",
            sizeof fake.status.recovery_key);
    strlcpy(fake.status.message, "Your files are now kept on usb0p3.",
            sizeof fake.status.message);
    wait_ms(a, 300);
    CHECK(kf.screen == KF_KEY && strcmp(kf.key, "AAAA-BBBB-CCCC-DDDD-EEEE-FFFF") == 0,
          "the key is shown");
    CHECK(kf.poll_timer == 0, "following stops");
    CHECK(all_zero(kf.status.recovery_key, sizeof kf.status.recovery_key),
          "no second copy of the key");
    CHECK(!meaning_has(a, "AAAA-BBBB") && meaning_has(a, "shown on the screen only"),
          "the key is in no meaning tree");
    CHECK(kui_focused(ui) == kf_button_id("wrote"), "the keyboard on I wrote it down");
    CHECK(press(a, kf_button_id("wrote"), KUI_SOURCE_AGENT) == -EACCES, "agent: wrote");
    kui_app_close(a);
    settle(a);
    CHECK(!kui_app_done(a, NULL) && strstr(kf.notice, "only this once") != NULL,
          "the X on the key: why it stays");
    CHECK(press(a, kf_button_id("wrote"), KUI_SOURCE_PERSON) == 0, "I wrote it down");
    CHECK(kf.screen == KF_DONE && all_zero(kf.key, sizeof kf.key), "done, the key wiped");
    CHECK(meaning_has(a, "Your files are now kept"), "what happened");
    CHECK(press(a, kf_button_id("close"), KUI_SOURCE_PERSON) == 0 && kui_app_done(a, NULL),
          "Close");
    close_window(a);
}

/* "Not now", "Don't ask again" and the stick that can't note it. */
static void test_answers(void)
{
    kui_app *a = NULL;
    stick();
    kf.login = true;
    kf_first_screen();
    if (open_window(&a) < 0) {
        CHECK(false, "the window opens");
        return;
    }
    press(a, kf_button_id("not-now"), KUI_SOURCE_PERSON);
    CHECK(fake.choice_count == 1 && fake.choices[0] == DISK_KEEP_NOT_NOW && kui_app_done(a, NULL),
          "Not now: noted for this boot, closed");
    close_window(a);

    stick();
    kf.login = true;
    kf_first_screen();
    open_window(&a);
    fake.choose_result = -EROFS;
    press(a, kf_button_id("never"), KUI_SOURCE_PERSON);
    CHECK(fake.choice_count == 2 && fake.choices[0] == DISK_KEEP_NEVER &&
          fake.choices[1] == DISK_KEEP_NOT_NOW && !kui_app_done(a, NULL) &&
          strstr(kf.error, "can't note that") != NULL,
          "Don't ask again that can't be kept: said, not now instead");
    fake.choose_result = 0;
    fake.choice_count = 0;
    press(a, kf_button_id("never"), KUI_SOURCE_PERSON);
    CHECK(fake.choice_count == 1 && fake.choices[0] == DISK_KEEP_NEVER && kui_app_done(a, NULL),
          "Don't ask again");
    close_window(a);

    /* From Settings: Cancel notes nothing; the X and Esc are Cancel. */
    stick();
    kf_first_screen();
    open_window(&a);
    CHECK(!meaning_has(a, "Don't ask again"), "only the login offers Don't ask again");
    escape(a);
    CHECK(kui_app_done(a, NULL) && fake.choice_count == 0, "Esc: Cancel");
    close_window(a);
    stick();
    kf.login = true;
    kf_first_screen();
    open_window(&a);
    kui_app_close(a);
    CHECK(kui_app_done(a, NULL) && fake.choice_count == 1 && fake.choices[0] == DISK_KEEP_NOT_NOW,
          "the X at the login: Not now");
    close_window(a);
}

/* A partition that is there, Back and Esc, a failure, Try again, the
 * declined offer asked again, and screens that can't set up. */
static void test_other_ways(void)
{
    kui_app *a = NULL;
    stick();
    kf.info.state = DISK_KEEP_EXISTING;
    strlcpy(kf.info.device, "usb0p3", sizeof kf.info.device);
    kf.info.existing_sectors = 14848ull * KF_MIB;
    fake.info = kf.info;
    kf_first_screen();
    open_window(&a);
    CHECK(!meaning_has(a, "Size of the encrypted space"), "no slider for a partition");
    press(a, kf_button_id("set-up"), KUI_SOURCE_PERSON);
    type(a, "pw");
    escape(a);
    CHECK(kf.screen == KF_ASK && all_zero(kf.password, sizeof kf.password),
          "Esc from the password: back, the password wiped");
    press(a, kf_button_id("set-up"), KUI_SOURCE_PERSON);
    type(a, "pw");
    press(a, kf_button_id("back"), KUI_SOURCE_PERSON);
    CHECK(kf.screen == KF_ASK && all_zero(kf.password, sizeof kf.password), "Back: the same");
    press(a, kf_button_id("set-up"), KUI_SOURCE_PERSON);
    type(a, "pw");
    fake.status.state = DISK_KEEP_FAILED;
    strlcpy(fake.status.message, "The stick refused a write.", sizeof fake.status.message);
    press(a, kf_button_id("start"), KUI_SOURCE_PERSON);
    CHECK(fake.last.use_existing == 1 && fake.last.sectors == 0, "the partition there is used");
    kf_wipe(&fake.last, sizeof fake.last);
    wait_ms(a, 300);
    CHECK(kf.screen == KF_FAILED && meaning_has(a, "refused a write"), "a failure is said");
    fake.info.state = DISK_KEEP_FREE;
    press(a, kf_button_id("retry"), KUI_SOURCE_PERSON);
    CHECK(kf.screen == KF_ASK && kf.info.state == DISK_KEEP_FREE, "Try again: asked afresh");
    close_window(a);

    /* "Don't ask again" was chosen: Settings can ask at login again. */
    stick();
    kf.info.flags = DISK_KEEP_DECLINED | DISK_KEEP_READ_ONLY;
    strlcpy(kf.info.why, "The stick can't be written now.", sizeof kf.info.why);
    fake.info = kf.info;
    fake.info.flags = 0;
    kf_first_screen();
    open_window(&a);
    CHECK(kf.screen == KF_CANT && meaning_has(a, "can't be written"), "why it can't");
    press(a, kf_button_id("ask-again"), KUI_SOURCE_PERSON);
    CHECK(fake.choice_count == 1 && fake.choices[0] == DISK_KEEP_ASK_AGAIN && kf.screen == KF_ASK,
          "Ask at login again: noted, and the offer");
    close_window(a);

    /* A partition in use: why, and only Close. */
    stick();
    kf.info.state = DISK_KEEP_EXISTING;
    kf.info.flags = DISK_KEEP_IN_USE;
    strlcpy(kf.info.device, "usb0p3", sizeof kf.info.device);
    kf_first_screen();
    open_window(&a);
    CHECK(kf.screen == KF_CANT && meaning_has(a, "is in use"), "in use: unmount it first");
    escape(a);
    CHECK(kui_app_done(a, NULL), "Esc closes");
    close_window(a);

    /* The setup already running when the window opens: followed. */
    stick();
    kf.info.flags = DISK_KEEP_RUNNING;
    fake.status.state = DISK_KEEP_WORKING;
    fake.status.step = 2;
    kf_first_screen();
    open_window(&a);
    CHECK(kf.screen == KF_WORKING && kf.poll_timer > 0, "a running setup is followed");
    wait_ms(a, 300);
    CHECK(fake.status_calls > 0 && kf.status.step == 2, "its step");
    close_window(a);
}

/* What the security review of 23 December 2026 found; each check fails on
 * the window before its fix. */
static void test_review(void)
{
    kui_app *a = NULL;

    /* 1. A setup that another program started, found by Try again: the
     * working screen follows it (before: no timer, no button, Esc and the
     * X refused - stuck for good). The failed try's steps don't show
     * meanwhile (6), and the kernel's strings end in a NUL (8). */
    stick();
    kf.screen = KF_FAILED;
    kf.status.state = DISK_KEEP_FAILED;
    kf.status.step = 2;
    strlcpy(kf.status.message, "The stick refused a write.", sizeof kf.status.message);
    fake.info = kf.info;
    open_window(&a);
    fake.info.flags = DISK_KEEP_RUNNING;
    memset(fake.info.why, 'y', sizeof fake.info.why);        /* no NUL */
    fake.status.state = DISK_KEEP_WORKING;
    fake.status.step = 1;
    memset(fake.status.phase, 'x', sizeof fake.status.phase); /* no NUL */
    press(a, kf_button_id("retry"), KUI_SOURCE_PERSON);
    CHECK(kf.screen == KF_WORKING && kf.poll_timer > 0,
          "Try again finds a setup running: it is followed");
    CHECK(kf.status.step == 0 && kf.status.message[0] == '\0',
          "Try again: the failed try's steps are gone");
    CHECK(kf.info.why[sizeof kf.info.why - 1] == '\0', "INFO's words end in a NUL");
    fake.status_calls = 0;
    wait_ms(a, 300);
    CHECK(fake.status_calls > 0 && kf.status.step == 1 &&
          kf.status.phase[sizeof kf.status.phase - 1] == '\0',
          "followed, and STATUS's words end in a NUL");
    close_window(a);

    /* ... and when the window can't follow it (no timer left): said, and
     * the window can be closed. */
    stick();
    kf.screen = KF_FAILED;
    fake.info = kf.info;
    open_window(&a);
    while (kui_timer_start(a, 999, 60000, false) > 0)
        ;                               /* every timer taken */
    fake.info.flags = DISK_KEEP_RUNNING;
    fake.status.state = DISK_KEEP_WORKING;
    press(a, kf_button_id("retry"), KUI_SOURCE_PERSON);
    CHECK(kf.screen == KF_WORKING && kf.poll_timer == 0 && kf.poll_failed &&
          strstr(kf.error, "can't follow it") != NULL, "no timer: said");
    CHECK(meaning_has(a, "Close"), "no timer: a Close button");
    kui_app_close(a);
    CHECK(kui_app_done(a, NULL), "no timer: the X closes");
    close_window(a);

    /* ... the same by "Ask at login again". */
    stick();
    kf.info.flags = DISK_KEEP_DECLINED | DISK_KEEP_READ_ONLY;
    kf.screen = KF_CANT;
    fake.info = kf.info;
    fake.info.flags = DISK_KEEP_RUNNING;
    fake.status.state = DISK_KEEP_WORKING;
    open_window(&a);
    press(a, kf_button_id("ask-again"), KUI_SOURCE_PERSON);
    CHECK(kf.screen == KF_WORKING && kf.poll_timer > 0, "asked again, a setup running: followed");
    close_window(a);

    /* 2. Finished, but the key was handed to another program: no blank
     * key card; done, and how to get a new key. */
    stick();
    kf.info.flags = DISK_KEEP_RUNNING;
    fake.info = kf.info;
    fake.status.state = DISK_KEEP_WORKING;
    kf_first_screen();
    open_window(&a);
    fake.status.state = DISK_KEEP_FINISHED;
    strlcpy(fake.status.message, "Your files are now kept on usb0p3.",
            sizeof fake.status.message);
    wait_ms(a, 300);
    CHECK(kf.screen == KF_DONE && kf.key[0] == '\0' && kf.poll_timer == 0,
          "finished, the key taken elsewhere: done, not a blank key");
    CHECK(meaning_has(a, "homes recovery-key"), "how to make a new key");
    close_window(a);

    /* 3. A key left waiting is read only once the window is there. */
    stick();
    fake.status.state = DISK_KEEP_FINISHED;
    strlcpy(fake.status.recovery_key, "WAIT-INGK-EY00-0000-0000-0000",
            sizeof fake.status.recovery_key);
    kf_first_screen();
    CHECK(fake.status_calls == 0 && kf.screen == KF_ASK, "no key read before the window");
    open_window(&a);
    CHECK(kf.screen == KF_KEY && strcmp(kf.key, "WAIT-INGK-EY00-0000-0000-0000") == 0 &&
          all_zero(kf.status.recovery_key, sizeof kf.status.recovery_key),
          "the waiting key shown once the window is open");
    close_window(a);

    /* 4. The account service didn't answer: said so, not "wrong". */
    stick();
    kf_first_screen();
    open_window(&a);
    press(a, kf_button_id("set-up"), KUI_SOURCE_PERSON);
    type(a, "pw");
    fake.start_result = -EIO;
    press(a, kf_button_id("start"), KUI_SOURCE_PERSON);
    kf_wipe(&fake.last, sizeof fake.last);
    CHECK(kf.screen == KF_PASSWORD && strstr(kf.error, "didn't answer") != NULL,
          "no answer from the account service: said");
    close_window(a);

    /* 7. Start on stale facts: said in words, then the facts again. */
    stick();
    kf_first_screen();
    open_window(&a);
    press(a, kf_button_id("set-up"), KUI_SOURCE_PERSON);
    type(a, "pw");
    fake.start_result = -ENODEV;
    fake.info.state = DISK_KEEP_NONE;
    fake.info.flags = 0;
    strlcpy(fake.info.why, "No USB stick started this computer.", sizeof fake.info.why);
    press(a, kf_button_id("start"), KUI_SOURCE_PERSON);
    kf_wipe(&fake.last, sizeof fake.last);
    CHECK(kf.screen == KF_CANT && strstr(kf.error, "changed since") != NULL &&
          strstr(kf.error, "ENODEV") == NULL && meaning_has(a, "No USB stick"),
          "a stick that changed: in words, and what it can do now");
    close_window(a);
}

int kf_selftest(void)
{
    checks = failures = 0;
    test_pictures();
    test_whole_way();
    test_answers();
    test_other_ways();
    test_review();
    kf_wipe(&kf, sizeof kf);
    kf_wipe(&fake, sizeof fake);
    if (failures == 0) {
        printf("keepfiles selftest: all %d checks passed\n", checks);
        return 0;
    }
    printf("keepfiles selftest: %d of %d checks FAILED\n", failures, checks);
    return 1;
}

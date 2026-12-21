/*
 * selftest.c - `portalk --selftest`: the chooser without a window.
 *
 * In a scratch folder under /tmp: the type filter, what each mode lists,
 * walking folders (places, crumbs, Up, a typed path), Save's name (the
 * type added, bad names refused, a folder's name goes in, asking before
 * replacing), Save starting at a file's old path, a failed open keeping
 * the chooser open with the reason, and Esc and Cancel. Then the
 * reference pictures (golden.h): Open in the dark theme, Save in the
 * light one, and the replace question.
 *
 * The agent question's window (TK5b, agentask.h): the times offered and
 * the one chosen first, the grant in plain words, Allow not live at
 * first, input not the person's ignored, the answers given, an answer
 * that comes too late, and its pictures.
 *
 * The protocol side - the desktop's tickets, the answer, the finish - is
 * tested end to end by wmtest (the raw part) on a running desktop.
 */
#include "chooser.h"
#include "agentask.h"
#include "golden.h"
#include "gfx/system.h"

static int failures;
static int checks;

#define CHECK(condition)                                                     \
    do {                                                                     \
        checks++;                                                            \
        if (!(condition)) {                                                  \
            failures++;                                                      \
            printf("portalk selftest: FAILED line %d: %s\n", __LINE__, #condition); \
        }                                                                    \
    } while (0)

#define CHECK_EQ(actual, expected)                                           \
    do {                                                                     \
        int64_t got_ = (int64_t)(actual), want_ = (int64_t)(expected);       \
        checks++;                                                            \
        if (got_ != want_) {                                                 \
            failures++;                                                      \
            printf("portalk selftest: FAILED line %d: %s = %ld, expected %ld\n", \
                   __LINE__, #actual, (long)got_, (long)want_);              \
        }                                                                    \
    } while (0)

#define CHECK_STR(actual, expected)                                          \
    do {                                                                     \
        checks++;                                                            \
        if (strcmp((actual), (expected)) != 0) {                             \
            failures++;                                                      \
            printf("portalk selftest: FAILED line %d: \"%s\", expected \"%s\"\n", \
                   __LINE__, (actual), (expected));                          \
        }                                                                    \
    } while (0)

#define DIR "/tmp/portalk-selftest"

/* ------------------------------------------------------------ helpers -- */

static int make_file(const char *path, const char *text)
{
    return file_save_atomic(path, text, strlen(text));
}

static void remove_scratch(void)
{
    struct op_report r;
    memset(&r, 0, sizeof r);
    struct file_info info;
    if (file_stat(DIR, &info) == 0)
        (void)delete_tree(DIR, &r, NULL);
}

static bool make_scratch(void)
{
    remove_scratch();
    if (dir_create(DIR) < 0 || dir_create(DIR "/sub") < 0 || dir_create(DIR "/sub/deeper") < 0)
        return false;
    return make_file(DIR "/a.txt", "alpha") == 0 && make_file(DIR "/b.png", "not really") == 0 &&
           make_file(DIR "/Notes.MD", "# notes") == 0 && make_file(DIR "/.hidden", "x") == 0 &&
           make_file(DIR "/sub/c.txt", "gamma") == 0;
}

/* The names shown, joined by ',' (to compare at a glance). */
static void shown_names(const struct chooser *c, char *out, size_t size)
{
    out[0] = '\0';
    size_t used = 0;
    for (size_t i = 0; c->have_shown && i < c->shown.count && used < size; i++)
        used += (size_t)snprintf(out + used, size - used, "%s%s", i ? "," : "",
                                 item_name(&c->shown, &c->shown.items[i]));
}

static int index_of(const struct chooser *c, const char *name)
{
    for (size_t i = 0; c->have_shown && i < c->shown.count; i++)
        if (strcmp(item_name(&c->shown, &c->shown.items[i]), name) == 0)
            return (int)i;
    return -1;
}

static int accepted;
static int accept_result;
static char accepted_path[FILE_PATH_MAX];

static int test_accept(struct chooser *c, const char *path)
{
    (void)c;
    accepted++;
    strlcpy(accepted_path, path, sizeof accepted_path);
    return accept_result;
}

/* A headless app around the chooser, to send it messages as kui would. */
static kui_app *app_for(struct chooser *c)
{
    struct kui_app_def def = { .size = sizeof def, .state = c, .view = chooser_view,
                               .update = chooser_update };
    kui_app *a = NULL;
    if (kui_app_create(&def, &a) < 0)
        return NULL;
    return a;
}

static void send(kui_app *a, struct chooser *c, uint32_t msg, int64_t value, uint32_t what,
                 const char *text)
{
    struct kui_msg m = { .size = sizeof m, .msg = msg, .value = value, .what = what,
                         .source = KUI_SOURCE_PROGRAM, .text = text,
                         .text_len = text != NULL ? (uint32_t)strlen(text) : 0 };
    chooser_update(a, c, &m, NULL);
}

static void ready(struct chooser *c, uint8_t mode, const char *types, const char *name,
                  const char *start)
{
    chooser_init(c, mode, "Notepad", types, name, start);
    c->accept = test_accept;
    accepted = 0;
    accept_result = 0;
    accepted_path[0] = '\0';
}

/* -------------------------------------------------------------- tests -- */

static void test_filter(void)
{
    static struct chooser c;
    ready(&c, WM_CHOOSE_OPEN, "txt  MD", "", DIR);
    CHECK_EQ(c.type_count, 2);
    CHECK_STR(c.types[1], "md");
    CHECK(chooser_type_matches(&c, "a.txt"));
    CHECK(chooser_type_matches(&c, "A.TXT"));
    CHECK(chooser_type_matches(&c, "x.y.md"));
    CHECK(!chooser_type_matches(&c, "a.mdx"));
    CHECK(!chooser_type_matches(&c, "txt"));
    CHECK(!chooser_type_matches(&c, ".txt"));
    CHECK(!chooser_type_matches(&c, "a."));
    char names[256];
    shown_names(&c, names, sizeof names);
    CHECK_STR(names, "sub,a.txt,Notes.MD");      /* folders first; no .hidden */
    kui_app *a = app_for(&c);
    CHECK(a != NULL);
    if (a != NULL) {
        send(a, &c, MSG_ALL, 1, KUI_WHAT_PRESS, NULL);
        shown_names(&c, names, sizeof names);
        CHECK_STR(names, "sub,a.txt,b.png,Notes.MD");
        kui_app_destroy(a);
    }
    chooser_free(&c);

    ready(&c, WM_CHOOSE_FOLDER, "txt", "", DIR);
    shown_names(&c, names, sizeof names);
    CHECK_STR(names, "sub");                      /* only folders */
    chooser_free(&c);

    /* Too many or too long types: the rest are left out, nothing overflows. */
    ready(&c, WM_CHOOSE_OPEN, "a b c d e f g h i j abcdefghijklmnopqrstuvwxyz", "", DIR);
    CHECK_EQ(c.type_count, CHOOSER_TYPES);
    chooser_free(&c);
}

static void test_open(void)
{
    static struct chooser c;
    ready(&c, WM_CHOOSE_OPEN, "txt", "", DIR);
    CHECK_STR(c.folder, DIR);
    CHECK_EQ(chooser_ok(&c), 0);                  /* nothing chosen */
    CHECK_STR(c.info, "Choose a file first.");
    CHECK_EQ(accepted, 0);

    kui_app *a = app_for(&c);
    CHECK(a != NULL);
    if (a == NULL)
        return;
    int code = -1;
    /* A folder opens on Enter; a file is chosen. */
    send(a, &c, MSG_PICK, index_of(&c, "sub"), KUI_WHAT_ACTIVATE, NULL);
    CHECK_STR(c.folder, DIR "/sub");
    CHECK(!kui_app_done(a, &code));
    /* Up, then a crumb ("This PC" is 0, "tmp" 1). */
    send(a, &c, MSG_UP, 0, KUI_WHAT_PRESS, NULL);
    CHECK_STR(c.folder, DIR);
    send(a, &c, MSG_CRUMB, 1, KUI_WHAT_PRESS, NULL);
    CHECK_STR(c.folder, "/tmp");
    send(a, &c, MSG_CRUMB, 0, KUI_WHAT_PRESS, NULL);
    CHECK_STR(c.folder, "/");
    send(a, &c, MSG_UP, 0, KUI_WHAT_PRESS, NULL);  /* at the top: stays */
    CHECK_STR(c.folder, "/");
    /* A typed path: a folder goes there; a missing one is refused. */
    send(a, &c, MSG_EDIT_PATH, 0, KUI_WHAT_PRESS, NULL);
    CHECK(c.typing_path);
    send(a, &c, MSG_PATH, KUI_EDIT_SUBMIT, KUI_WHAT_PRESS, DIR "/nothing-here");
    CHECK_STR(c.folder, "/");
    CHECK(c.info[0] != '\0');
    send(a, &c, MSG_PATH, KUI_EDIT_SUBMIT, KUI_WHAT_PRESS, DIR "/sub/../sub");
    CHECK_STR(c.folder, DIR "/sub");
    CHECK(!c.typing_path);
    CHECK_STR(c.info, "");
    /* A failed open stays, with the reason. */
    accept_result = -EACCES;
    send(a, &c, MSG_PICK, index_of(&c, "c.txt"), KUI_WHAT_ACTIVATE, NULL);
    CHECK_EQ(accepted, 1);
    CHECK(!kui_app_done(a, &code));
    CHECK(strstr(c.info, "c.txt") != NULL);
    /* Then it works: chosen, and done with 1. */
    accept_result = 0;
    send(a, &c, MSG_PICK, index_of(&c, "c.txt"), KUI_WHAT_PRESS, NULL);
    send(a, &c, MSG_OK, 0, KUI_WHAT_PRESS, NULL);
    CHECK_EQ(accepted, 2);
    CHECK_STR(c.result, DIR "/sub/c.txt");
    CHECK(kui_app_done(a, &code) && code == 1);
    kui_app_destroy(a);
    chooser_free(&c);

    /* A typed file's path opens it at once. */
    ready(&c, WM_CHOOSE_OPEN, "", "", DIR);
    a = app_for(&c);
    if (a != NULL) {
        send(a, &c, MSG_PATH, KUI_EDIT_SUBMIT, KUI_WHAT_PRESS, "b.png");   /* relative */
        CHECK_STR(accepted_path, DIR "/b.png");
        CHECK(kui_app_done(a, &code) && code == 1);
        kui_app_destroy(a);
    }
    chooser_free(&c);

    /* A start that can't be read: home, else "/" - never nowhere. */
    ready(&c, WM_CHOOSE_OPEN, "", "", DIR "/missing");
    CHECK(c.folder[0] == '/');
    CHECK_STR(c.info, "");
    chooser_free(&c);
}

static void test_save(void)
{
    static struct chooser c;
    ready(&c, WM_CHOOSE_SAVE, "txt", "report", DIR);
    CHECK_STR(c.name, "report");
    kui_app *a = app_for(&c);
    CHECK(a != NULL);
    if (a == NULL)
        return;
    int code = -1;
    /* Bad names are refused with a reason. */
    send(a, &c, MSG_NAME, KUI_EDIT_SUBMIT, KUI_WHAT_PRESS, "");
    CHECK_STR(c.info, "Type a name for the file.");
    send(a, &c, MSG_NAME, KUI_EDIT_SUBMIT, KUI_WHAT_PRESS, "a/b");
    CHECK(c.info[0] != '\0');
    send(a, &c, MSG_NAME, KUI_EDIT_SUBMIT, KUI_WHAT_PRESS, "..");
    CHECK(c.info[0] != '\0');
    CHECK_EQ(accepted, 0);
    /* A folder's name goes into it. */
    send(a, &c, MSG_NAME, KUI_EDIT_SUBMIT, KUI_WHAT_PRESS, "sub");
    CHECK_STR(c.folder, DIR "/sub");
    CHECK_STR(c.name, "");
    send(a, &c, MSG_UP, 0, KUI_WHAT_PRESS, NULL);
    /* An existing file: asked first; "no" keeps choosing. */
    send(a, &c, MSG_PICK, index_of(&c, "a.txt"), KUI_WHAT_PRESS, NULL);
    CHECK_STR(c.name, "a.txt");                 /* a file chosen: its name */
    send(a, &c, MSG_OK, 0, KUI_WHAT_PRESS, NULL);
    CHECK(c.asking_replace);
    CHECK_EQ(accepted, 0);
    send(a, &c, MSG_REPLACE_NO, 0, KUI_WHAT_PRESS, NULL);
    CHECK(!c.asking_replace);
    CHECK(!kui_app_done(a, &code));
    /* Esc closes the question, not the chooser. */
    send(a, &c, MSG_OK, 0, KUI_WHAT_PRESS, NULL);
    send(a, &c, MSG_KEYS, KUI_KEY_ESCAPE, KUI_WHAT_KEY, NULL);
    CHECK(!c.asking_replace);
    CHECK(!kui_app_done(a, &code));
    /* A new name gets the first type. */
    send(a, &c, MSG_NAME, KUI_EDIT_SUBMIT, KUI_WHAT_PRESS, "fresh");
    CHECK_STR(accepted_path, DIR "/fresh.txt");
    CHECK(kui_app_done(a, &code) && code == 1);
    kui_app_destroy(a);
    chooser_free(&c);

    /* "Replace" goes ahead. */
    ready(&c, WM_CHOOSE_SAVE, "", "a.txt", DIR);
    a = app_for(&c);
    if (a != NULL) {
        send(a, &c, MSG_OK, 0, KUI_WHAT_PRESS, NULL);
        CHECK(c.asking_replace);
        send(a, &c, MSG_REPLACE_YES, 0, KUI_WHAT_PRESS, NULL);
        CHECK_STR(c.result, DIR "/a.txt");
        CHECK(kui_app_done(a, &code) && code == 1);
        kui_app_destroy(a);
    }
    chooser_free(&c);

    /* Save from a file's old path: its folder, its name. */
    ready(&c, WM_CHOOSE_SAVE, "txt", "ignored", DIR "/sub/c.txt");
    CHECK_STR(c.folder, DIR "/sub");
    CHECK_STR(c.name, "c.txt");
    chooser_free(&c);

    /* A suggested name that isn't one is dropped. */
    ready(&c, WM_CHOOSE_SAVE, "", "../x", DIR);
    CHECK_STR(c.name, "");
    chooser_free(&c);
}

static void test_folder_and_cancel(void)
{
    static struct chooser c;
    ready(&c, WM_CHOOSE_FOLDER, "", "", DIR);
    kui_app *a = app_for(&c);
    CHECK(a != NULL);
    if (a == NULL)
        return;
    int code = -1;
    /* None chosen: the folder we are in. */
    send(a, &c, MSG_OK, 0, KUI_WHAT_PRESS, NULL);
    CHECK_STR(accepted_path, DIR);
    CHECK(kui_app_done(a, &code) && code == 1);
    kui_app_destroy(a);
    chooser_free(&c);

    ready(&c, WM_CHOOSE_FOLDER, "", "", DIR);
    a = app_for(&c);
    if (a != NULL) {
        send(a, &c, MSG_PICK, index_of(&c, "sub"), KUI_WHAT_PRESS, NULL);
        send(a, &c, MSG_OK, 0, KUI_WHAT_PRESS, NULL);
        CHECK_STR(accepted_path, DIR "/sub");
        kui_app_destroy(a);
    }
    chooser_free(&c);

    /* Cancel, and Esc: done with 0, nothing accepted. */
    ready(&c, WM_CHOOSE_OPEN, "", "", DIR);
    a = app_for(&c);
    if (a != NULL) {
        send(a, &c, MSG_CANCEL, 0, KUI_WHAT_PRESS, NULL);
        CHECK(kui_app_done(a, &code) && code == 0);
        kui_app_destroy(a);
    }
    a = app_for(&c);
    if (a != NULL) {
        send(a, &c, MSG_KEYS, KUI_KEY_ESCAPE, KUI_WHAT_KEY, NULL);
        CHECK(kui_app_done(a, &code) && code == 0);
        kui_app_destroy(a);
    }
    CHECK_EQ(accepted, 0);
    chooser_free(&c);

    /* Messages out of range change nothing. */
    ready(&c, WM_CHOOSE_OPEN, "", "", DIR);
    a = app_for(&c);
    if (a != NULL) {
        send(a, &c, MSG_PLACE, 99, KUI_WHAT_PRESS, NULL);
        send(a, &c, MSG_PLACE, -1, KUI_WHAT_PRESS, NULL);
        send(a, &c, MSG_PICK, 1000, KUI_WHAT_PRESS, NULL);
        send(a, &c, MSG_PICK, -5, KUI_WHAT_ACTIVATE, NULL);
        send(a, &c, MSG_CRUMB, 77, KUI_WHAT_PRESS, NULL);
        CHECK_EQ(c.chosen, -1);
        CHECK(!kui_app_done(a, &code));
        kui_app_destroy(a);
    }
    chooser_free(&c);
}

/* --------------------------------------------------- reference pictures -- */

/* The look the owner agreed (PLAN.md TK5a). A changed hash is printed
 * with the new number; the picture is looked at (--golden-out) before
 * the number here is changed. */
#define GOLDEN_OPEN        0x6c94462abacf60e2ull
#define GOLDEN_SAVE_LIGHT  0x135b5d2067991a31ull
#define GOLDEN_REPLACE     0x561e8633a7b88f20ull
/* Approved by the owner, 21 December 2026. */
#define GOLDEN_AGENT       0x4407788bb2428b80ull
#define GOLDEN_AGENT_LIGHT 0x6804443da2e2b20aull

static void picture(const char *name, struct chooser *c, const struct kui_choices *choices,
                    uint64_t expected)
{
    checks++;
    /* Fixed places: what a machine has under home must not change it. */
    c->place_count = 0;
    static const char *const places[][2] = { { "Home", "/home/person" },
                                             { "Documents", "/home/person/Documents" },
                                             { "Pictures", "/home/person/Pictures" },
                                             { "This PC", "/" } };
    for (size_t i = 0; i < 4; i++) {
        strlcpy(c->places[i].name, places[i][0], sizeof c->places[i].name);
        strlcpy(c->places[i].path, places[i][1], sizeof c->places[i].path);
    }
    c->place_count = 4;
    struct gfx_surface s;
    uint32_t scale = choices != NULL ? choices->scale : 100;
    if (gfx_surface_alloc(&s, (int32_t)(760 * scale / 100), (int32_t)(500 * scale / 100)) < 0) {
        printf("FAIL picture %s: no memory\n", name);
        failures++;
        return;
    }
    struct kui_app_def def = { .size = sizeof def, .state = c, .view = chooser_view,
                               .update = chooser_update };
    kui_app *a = NULL;
    int r = kui_app_create(&def, &a);
    if (r == 0 && choices != NULL && kui_app_follow(a, choices, kui_system_theme(choices->dark)) < 0)
        r = -EINVAL;
    if (r == 0)
        r = kui_app_frame(a, s.width, s.height);
    if (r == 0) {
        chooser_focus(kui_app_ui(a), c);
        struct kui_event none = { .size = sizeof none };
        kui_app_event(a, &none);
        r = kui_app_frame(a, s.width, s.height);
    }
    if (r == 0)
        kui_paint(kui_app_ui(a), &s, true);
    if (a != NULL)
        kui_app_destroy(a);
    if (r != 0) {
        printf("FAIL picture %s: not drawn (%d)\n", name, r);
        failures++;
    } else if (golden_check("portalk", name, &s, expected) < 0) {
        failures++;
    }
    gfx_surface_free(&s);
}

static void test_pictures(void)
{
    static struct chooser c;
    ready(&c, WM_CHOOSE_OPEN, "txt md", "", DIR);
    c.chosen = index_of(&c, "a.txt");
    picture("open", &c, NULL, GOLDEN_OPEN);
    chooser_free(&c);

    struct kui_choices light = *kui_get_choices(NULL);
    light.dark = 0;
    ready(&c, WM_CHOOSE_SAVE, "txt", "Report.txt", DIR);
    picture("save-light", &c, &light, GOLDEN_SAVE_LIGHT);
    c.asking_replace = true;
    strlcpy(c.name, "a.txt", sizeof c.name);
    picture("replace", &c, NULL, GOLDEN_REPLACE);
    chooser_free(&c);
}

/* ------------------------------------------------ an agent's question -- */

static uint32_t answered_how, answered_for, answered_question;
static int64_t answer_gives;

static int64_t fake_answer(uint32_t question, uint32_t how, uint32_t duration_s)
{
    answered_question = question;
    answered_how = how;
    answered_for = duration_s;
    return answer_gives;
}

static void sample_question(struct agent_question *q, uint32_t asked_s)
{
    memset(q, 0, sizeof *q);
    q->version = AGENT_QUESTION_VERSION;
    q->size = sizeof *q;
    q->id = 7;
    q->agent = 3;
    q->state = AGENT_QUESTION_WAITING;
    strlcpy(q->agent_name, "helper", sizeof q->agent_name);
    strlcpy(q->reason, "to sort the photos from the trip into folders by date",
            sizeof q->reason);
    CHECK(agent_grant_parse("write /home/person/Pictures/Trip", &q->grant));
    q->grant.duration_s = asked_s;
}

static kui_app *asking_app;

static void ask_send(struct asking *a, uint32_t msg, enum kui_source source)
{
    struct kui_msg m = { .size = sizeof m, .msg = msg, .source = source };
    asking_update(asking_app, a, &m, NULL);
}

static void test_asking(void)
{
    static struct asking a;
    struct agent_question q;
    char words[200];

    struct kui_app_def def = { .size = sizeof def, .state = &a, .view = asking_view,
                               .update = asking_update };
    if (kui_app_create(&def, &asking_app) < 0) {
        printf("portalk selftest: FAILED: no app for the question\n");
        failures++;
        return;
    }
    /* In plain words. */
    struct agent_grant g;
    CHECK(agent_grant_parse("read /home/person/Notes", &g));
    asking_describe(&g, words, sizeof words);
    CHECK_STR(words, "Read the files in /home/person/Notes");
    CHECK(agent_grant_parse("write \"/home/person/My Files\" for 1h", &g));
    asking_describe(&g, words, sizeof words);
    CHECK_STR(words, "Read and change the files in \"/home/person/My Files\"");
    CHECK(agent_grant_parse("net tcp to 10.0.0.0/8 port 443", &g));
    asking_describe(&g, words, sizeof words);
    CHECK_STR(words, "Use the network: TCP to 10.0.0.0/8 port 443");

    /* The times: what it asked first (and chosen); never "until taken
     * back" unless chosen; 1 hour when it asked for no time. */
    a.answer = fake_answer;
    sample_question(&q, 2 * 3600);
    asking_init(&a, &q);
    CHECK_EQ(a.duration_count, 5);
    CHECK_STR(a.duration_names[0], "2 hours, as it asked");
    CHECK_EQ(a.durations[a.duration], 2 * 3600);
    sample_question(&q, 0);
    asking_init(&a, &q);
    CHECK_EQ(a.duration_count, 4);
    CHECK_EQ(a.durations[a.duration], 3600);
    sample_question(&q, 600);
    asking_init(&a, &q);
    CHECK_EQ(a.duration_count, 4);
    CHECK_EQ(a.durations[a.duration], 600);

    /* Allow isn't live at first; input that isn't the person's is
     * ignored, Allow and the times alike. */
    answered_how = 0;
    ask_send(&a, ASK_MSG_ALLOW, KUI_SOURCE_PERSON);
    CHECK_EQ(answered_how, 0);
    ask_send(&a, ASK_MSG_ARM, KUI_SOURCE_PROGRAM);
    CHECK(a.armed);
    ask_send(&a, ASK_MSG_ALLOW, KUI_SOURCE_AGENT);
    ask_send(&a, ASK_MSG_ALLOW, KUI_SOURCE_PROGRAM);
    ask_send(&a, ASK_MSG_DENY, KUI_SOURCE_AGENT);
    ask_send(&a, ASK_MSG_DURATION + 3, KUI_SOURCE_AGENT);
    CHECK_EQ(answered_how, 0);
    CHECK_EQ(a.durations[a.duration], 600);
    /* The person picks a day, and allows. */
    ask_send(&a, ASK_MSG_DURATION + 2, KUI_SOURCE_PERSON);
    ask_send(&a, ASK_MSG_DURATION + 9, KUI_SOURCE_PERSON);     /* not a time: ignored */
    CHECK_EQ(a.durations[a.duration], 86400);
    answer_gives = 12;
    ask_send(&a, ASK_MSG_ALLOW, KUI_SOURCE_PERSON);
    CHECK_EQ(answered_question, 7);
    CHECK_EQ(answered_how, AGENT_ANSWER_ALLOW);
    CHECK_EQ(answered_for, 86400);
    CHECK(a.over);
    CHECK_EQ(a.result, 12);
    answered_how = 0;
    ask_send(&a, ASK_MSG_ALLOW, KUI_SOURCE_PERSON);              /* once */
    CHECK_EQ(answered_how, 0);

    /* Deny (the window's X too); one that comes too late says so. */
    sample_question(&q, 0);
    asking_init(&a, &q);
    answer_gives = 0;
    ask_send(&a, ASK_MSG_DENY, KUI_SOURCE_PERSON);
    CHECK_EQ(answered_how, AGENT_ANSWER_DENY);
    CHECK(a.over);
    asking_init(&a, &q);
    answer_gives = -EALREADY;
    ask_send(&a, ASK_MSG_ARM, KUI_SOURCE_PROGRAM);
    ask_send(&a, ASK_MSG_ALLOW, KUI_SOURCE_PERSON);
    CHECK(a.over);
    CHECK(strstr(a.info, "ended already") != NULL);
    CHECK(strstr(a.info, "Nothing was given") != NULL);
    kui_app_destroy(asking_app);
    asking_app = NULL;
}

static void asking_picture(const char *name, const struct kui_choices *choices, bool armed,
                           uint64_t expected)
{
    checks++;
    static struct asking a;
    struct agent_question q;
    sample_question(&q, 2 * 3600);
    a.answer = fake_answer;
    asking_init(&a, &q);
    a.armed = armed;
    struct gfx_surface s;
    uint32_t scale = choices != NULL ? choices->scale : 100;
    if (gfx_surface_alloc(&s, (int32_t)(ASKING_WIDTH * scale / 100),
                          (int32_t)(ASKING_HEIGHT * scale / 100)) < 0) {
        printf("FAIL picture %s: no memory\n", name);
        failures++;
        return;
    }
    struct kui_app_def def = { .size = sizeof def, .state = &a, .view = asking_view,
                               .update = asking_update };
    kui_app *app = NULL;
    int r = kui_app_create(&def, &app);
    if (r == 0 && choices != NULL &&
        kui_app_follow(app, choices, kui_system_theme(choices->dark)) < 0)
        r = -EINVAL;
    if (r == 0)
        r = kui_app_frame(app, s.width, s.height);
    if (r == 0)
        kui_paint(kui_app_ui(app), &s, true);
    if (app != NULL)
        kui_app_destroy(app);
    if (r != 0) {
        printf("FAIL picture %s: not drawn (%d)\n", name, r);
        failures++;
    } else if (golden_check("portalk", name, &s, expected) < 0) {
        failures++;
    }
    gfx_surface_free(&s);
}

int portalk_selftest(void)
{
    if (!make_scratch()) {
        printf("portalk selftest: can't make %s\n", DIR);
        return 1;
    }
    test_filter();
    test_open();
    test_save();
    test_folder_and_cancel();
    test_pictures();
    test_asking();
    asking_picture("agent", NULL, true, GOLDEN_AGENT);
    struct kui_choices light = *kui_get_choices(NULL);
    light.dark = 0;
    asking_picture("agent-light", &light, false, GOLDEN_AGENT_LIGHT);
    remove_scratch();
    printf("portalk selftest: %d checks, %d failed\n", checks, failures);
    return failures == 0 ? 0 : 1;
}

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
#include "rootask.h"
#include "apppackage.h"
#include "lib/sha256.h"
#include "abi/program.h"
#include "golden.h"
#include "micask.h"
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

static void send_from(kui_app *a, struct chooser *c, uint32_t source, uint32_t msg,
                      int64_t value, uint32_t what, const char *text)
{
    struct kui_msg m = { .size = sizeof m, .msg = msg, .value = value, .what = what,
                         .source = source, .text = text,
                         .text_len = text != NULL ? (uint32_t)strlen(text) : 0 };
    chooser_update(a, c, &m, NULL);
}

/* The person's input, as kui sends it. */
static void send(kui_app *a, struct chooser *c, uint32_t msg, int64_t value, uint32_t what,
                 const char *text)
{
    send_from(a, c, KUI_SOURCE_PERSON, msg, value, what, text);
}

/* A headless app around the chooser, without its arming (K1442). */
static kui_app *app_unarmed(struct chooser *c)
{
    struct kui_app_def def = { .size = sizeof def, .state = c, .view = chooser_view,
                               .update = chooser_update };
    kui_app *a = NULL;
    if (kui_app_create(&def, &a) < 0)
        return NULL;
    return a;
}

/* ... and armed, as kui would have it once the window was in front for
 * CHOOSER_ARM_MS: shown, then the timer's message. */
static kui_app *app_for(struct chooser *c)
{
    kui_app *a = app_unarmed(c);
    if (a == NULL)
        return NULL;
    send_from(a, c, KUI_SOURCE_PROGRAM, MSG_SHOWN, 1, 0, NULL);
    send_from(a, c, KUI_SOURCE_PROGRAM, MSG_ARM, c->arm_timer, 0, NULL);
    CHECK(c->armed);
    return a;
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

/* K800: a shortcut in the chooser stands for its target - a folder's
 * opens that folder, a file's is the file chosen; a shortcut to a file of
 * another type, or one that leads nowhere, isn't offered; choosing a
 * folder takes a shortcut's target folder. */
static void test_shortcuts(void)
{
    static struct chooser c;
    char to_sub[FILE_PATH_MAX], to_c[FILE_PATH_MAX], to_png[FILE_PATH_MAX];
    char gone[FILE_PATH_MAX];
    CHECK_EQ(dir_create(DIR "/links"), 0);
    CHECK_EQ(make_file(DIR "/links/gone.txt", "soon gone"), 0);
    CHECK_EQ(shortcut_create(DIR "/links", DIR "/sub", to_sub, sizeof to_sub), 0);
    CHECK_EQ(shortcut_create(DIR "/links", DIR "/sub/c.txt", to_c, sizeof to_c), 0);
    CHECK_EQ(shortcut_create(DIR "/links", DIR "/b.png", to_png, sizeof to_png), 0);
    CHECK_EQ(shortcut_create(DIR "/links", DIR "/links/gone.txt", gone, sizeof gone), 0);
    CHECK_EQ(file_delete(DIR "/links/gone.txt"), 0);
    ready(&c, WM_CHOOSE_OPEN, "txt", "", DIR "/links");
    char names[256];
    shown_names(&c, names, sizeof names);
    CHECK(index_of(&c, path_name(to_sub)) >= 0 && index_of(&c, path_name(to_c)) >= 0);
    CHECK(index_of(&c, path_name(to_png)) < 0 && index_of(&c, path_name(gone)) < 0);
    kui_app *a = app_for(&c);
    CHECK(a != NULL);
    if (a != NULL) {
        send(a, &c, MSG_PICK, index_of(&c, path_name(to_sub)), KUI_WHAT_ACTIVATE, NULL);
        CHECK_STR(c.folder, DIR "/sub");
        chooser_go(&c, DIR "/links");
        send(a, &c, MSG_PICK, index_of(&c, path_name(to_c)), KUI_WHAT_ACTIVATE, NULL);
        CHECK_STR(accepted_path, DIR "/sub/c.txt");
        kui_app_destroy(a);
    }
    chooser_free(&c);
    ready(&c, WM_CHOOSE_FOLDER, "", "", DIR "/links");
    shown_names(&c, names, sizeof names);
    CHECK_STR(names, path_name(to_sub));          /* only the folder's shortcut */
    a = app_for(&c);
    if (a != NULL) {
        send(a, &c, MSG_PICK, 0, KUI_WHAT_PRESS, NULL);
        send(a, &c, MSG_OK, 0, KUI_WHAT_PRESS, NULL);
        CHECK_STR(c.result, DIR "/sub");
        kui_app_destroy(a);
    }
    chooser_free(&c);
    struct op_report r;
    memset(&r, 0, sizeof r);
    CHECK_EQ(delete_tree(DIR "/links", &r, NULL), 0);
}

/* The sidebar's places, pressed as a click presses them (each went to the
 * second place: kui sends a nav item's value as 1). */
static void test_places(void)
{
    static struct chooser c;
    ready(&c, WM_CHOOSE_OPEN, "txt", NULL, DIR);
    kui_app *a = app_for(&c);
    CHECK(a != NULL);
    if (a == NULL)
        return;
    CHECK(c.place_count >= 1);
    CHECK_EQ(kui_app_frame(a, 800, 500), 0);
    for (int i = c.place_count - 1; i >= 0; i--) {
        CHECK_EQ(kui_act(kui_app_ui(a), chooser_place_id(i), KUI_ACT_PRESS,
                         KUI_SOURCE_PERSON, 0), 0);
        (void)kui_app_tick(a, 1000 + (uint64_t)i);  /* the press is delivered */
        CHECK_EQ(kui_app_frame(a, 800, 500), 0);
        CHECK_STR(c.folder, c.places[i].path);
    }
    printf("portalk selftest: %d places pressed\n", c.place_count);
    kui_app_destroy(a);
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

/* K1442 (audit 16 R2-5): nothing chooses before the chooser is armed -
 * CHOOSER_ARM_MS after its window is in front - and only the person
 * chooses or types the name; walking folders and Cancel work at once. */
static void test_arming(void)
{
    static struct chooser c;
    ready(&c, WM_CHOOSE_SAVE, "txt", "report", DIR);
    kui_app *a = app_unarmed(&c);
    CHECK(a != NULL);
    if (a == NULL)
        return;
    int code = -1;
    /* Not armed: the Enter in the name box, OK, a double-click. */
    send(a, &c, MSG_NAME, KUI_EDIT_SUBMIT, KUI_WHAT_PRESS, "report");
    send(a, &c, MSG_OK, 0, KUI_WHAT_PRESS, NULL);
    send(a, &c, MSG_PICK, index_of(&c, "a.txt"), KUI_WHAT_ACTIVATE, NULL);
    CHECK_EQ(accepted, 0);
    CHECK(!c.asking_replace);
    CHECK(!kui_app_done(a, &code));
    /* Typing and walking work at once. */
    send(a, &c, MSG_NAME, 0, KUI_WHAT_PRESS, "notes");
    CHECK_STR(c.name, "notes");
    send(a, &c, MSG_PICK, index_of(&c, "sub"), KUI_WHAT_PRESS, NULL);
    CHECK_EQ(c.chosen, index_of(&c, "sub"));
    /* Shown, then out of the front before the timer: starts over; a
     * timer message that isn't the running one, or isn't the program's,
     * arms nothing. */
    send_from(a, &c, KUI_SOURCE_PROGRAM, MSG_SHOWN, 1, 0, NULL);
    int first = c.arm_timer;
    CHECK(first > 0 && !c.armed);
    send_from(a, &c, KUI_SOURCE_PROGRAM, MSG_SHOWN, 0, 0, NULL);
    CHECK(c.arm_timer == 0 && !c.armed);
    send_from(a, &c, KUI_SOURCE_PROGRAM, MSG_ARM, first, 0, NULL);
    CHECK(!c.armed);                        /* the stopped timer */
    send_from(a, &c, KUI_SOURCE_PROGRAM, MSG_SHOWN, 1, 0, NULL);
    CHECK(c.arm_timer > 0 && c.arm_timer != first);
    send(a, &c, MSG_ARM, c.arm_timer, 0, NULL);             /* the person's? no */
    send_from(a, &c, KUI_SOURCE_AGENT, MSG_SHOWN, 1, 0, NULL);
    send_from(a, &c, KUI_SOURCE_AGENT, MSG_ARM, c.arm_timer, 0, NULL);
    CHECK(!c.armed);
    send_from(a, &c, KUI_SOURCE_PROGRAM, MSG_ARM, c.arm_timer, 0, NULL);
    CHECK(c.armed && c.arm_timer == 0);
    /* Armed: still only the person. A program or an agent choosing or
     * typing the name changes nothing. */
    send_from(a, &c, KUI_SOURCE_AGENT, MSG_NAME, 0, KUI_WHAT_PRESS, "agent");
    send_from(a, &c, KUI_SOURCE_PROGRAM, MSG_NAME, KUI_EDIT_SUBMIT, KUI_WHAT_PRESS, "prog");
    send_from(a, &c, KUI_SOURCE_AGENT, MSG_OK, 0, KUI_WHAT_PRESS, NULL);
    send_from(a, &c, KUI_SOURCE_PROGRAM, MSG_PATH, KUI_EDIT_SUBMIT, KUI_WHAT_PRESS,
              DIR "/a.txt");
    CHECK_STR(c.name, "notes");
    CHECK_EQ(accepted, 0);
    CHECK(!kui_app_done(a, &code));
    /* Once out of the front after it was armed, it stays armed. */
    send_from(a, &c, KUI_SOURCE_PROGRAM, MSG_SHOWN, 0, 0, NULL);
    CHECK(c.armed);
    /* The person's Enter now saves. */
    send(a, &c, MSG_NAME, KUI_EDIT_SUBMIT, KUI_WHAT_PRESS, "notes");
    CHECK_STR(accepted_path, DIR "/notes.txt");
    CHECK(kui_app_done(a, &code) && code == 1);
    kui_app_destroy(a);
    chooser_free(&c);

    /* Cancel needs no arming. */
    ready(&c, WM_CHOOSE_OPEN, "", "", DIR);
    a = app_unarmed(&c);
    if (a != NULL) {
        send(a, &c, MSG_CANCEL, 0, KUI_WHAT_PRESS, NULL);
        CHECK(kui_app_done(a, &code) && code == 0);
        kui_app_destroy(a);
    }
    CHECK_EQ(accepted, 0);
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
#define GOLDEN_MIC         0x91b9f670c12ebe3full
#define GOLDEN_MIC_LIGHT   0x63aca76e615576b5ull
#define GOLDEN_CAMERA      0x1152207d1710a8acull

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

static void ask_send_value(struct asking *a, uint32_t msg, enum kui_source source,
                           int64_t value)
{
    struct kui_msg m = { .size = sizeof m, .msg = msg, .source = source, .value = value };
    asking_update(asking_app, a, &m, NULL);
}

static void ask_send(struct asking *a, uint32_t msg, enum kui_source source)
{
    ask_send_value(a, msg, source, 0);
}

/* K486: the runner says the window is in front, and the arm timer it
 * started fires (headless: stopped here, then its message sent). */
static void ask_arm(struct asking *a)
{
    ask_send_value(a, ASK_MSG_SHOWN, KUI_SOURCE_PROGRAM, 1);
    int id = a->arm_timer;
    CHECK(id > 0);
    (void)kui_timer_stop(asking_app, id);
    ask_send_value(a, ASK_MSG_ARM, KUI_SOURCE_PROGRAM, id);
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
    /* K486: the delay runs only from when the window is in front. An arm
     * message with no timer of ours, one from anyone but the program, or
     * a "shown" from anyone but the program counts for nothing. */
    ask_send(&a, ASK_MSG_ARM, KUI_SOURCE_PROGRAM);
    CHECK(!a.armed);
    ask_send_value(&a, ASK_MSG_SHOWN, KUI_SOURCE_PERSON, 1);
    ask_send_value(&a, ASK_MSG_SHOWN, KUI_SOURCE_AGENT, 1);
    CHECK_EQ(a.arm_timer, 0);
    ask_send_value(&a, ASK_MSG_SHOWN, KUI_SOURCE_PROGRAM, 1);
    int first = a.arm_timer;
    CHECK(first > 0);
    CHECK(!a.armed);
    ask_send_value(&a, ASK_MSG_SHOWN, KUI_SOURCE_PROGRAM, 1);   /* again: same timer */
    CHECK_EQ(a.arm_timer, first);
    ask_send_value(&a, ASK_MSG_ARM, KUI_SOURCE_AGENT, first);
    ask_send_value(&a, ASK_MSG_ARM, KUI_SOURCE_PROGRAM, first + 1000);
    CHECK(!a.armed);
    /* Away from the front before the delay is over: it starts again. */
    ask_send_value(&a, ASK_MSG_SHOWN, KUI_SOURCE_PROGRAM, 0);
    CHECK_EQ(a.arm_timer, 0);
    ask_send_value(&a, ASK_MSG_ARM, KUI_SOURCE_PROGRAM, first);  /* the stopped one */
    CHECK(!a.armed);
    ask_send(&a, ASK_MSG_ALLOW, KUI_SOURCE_PERSON);
    CHECK_EQ(answered_how, 0);
    ask_arm(&a);
    CHECK(a.armed);
    CHECK_EQ(a.arm_timer, 0);
    /* Armed, then another window is activated: dead again until back
     * in front for the whole delay. */
    ask_send_value(&a, ASK_MSG_SHOWN, KUI_SOURCE_PROGRAM, 0);
    CHECK(!a.armed);
    ask_send(&a, ASK_MSG_ALLOW, KUI_SOURCE_PERSON);
    CHECK_EQ(answered_how, 0);
    ask_arm(&a);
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
    ask_arm(&a);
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

/* ------------------------------------------- a microphone question -- */

static int mic_answer_gives;
static unsigned mic_answered_how = 99;
static uint32_t mic_answered_id;

static int fake_mic_answer(uint32_t question, unsigned how)
{
    mic_answered_id = question;
    mic_answered_how = how;
    return mic_answer_gives;
}

static void sample_mic_question(struct audio_mic_question *q)
{
    memset(q, 0, sizeof *q);
    q->id = 5;
    q->uid = 1000;
    q->pid = 77;
    strlcpy(q->subject, "app:recorder", sizeof q->subject);
    strlcpy(q->program, "Recorder", sizeof q->program);
}

static kui_app *mic_app;

static void mic_send(struct micask *m, uint32_t msg, enum kui_source source, int64_t value)
{
    struct kui_msg k = { .size = sizeof k, .msg = msg, .source = source, .value = value };
    micask_update(mic_app, m, &k, NULL);
}

static void mic_arm(struct micask *m)
{
    mic_send(m, MIC_MSG_SHOWN, KUI_SOURCE_PROGRAM, 1);
    int id = m->arm_timer;
    CHECK(id > 0);
    (void)kui_timer_stop(mic_app, id);
    mic_send(m, MIC_MSG_ARM, KUI_SOURCE_PROGRAM, id);
}


/* K670 review: a title that only LOOKS like another name is no title.
 * appconf refuses invisible characters and broken UTF-8 in a title or a
 * description; a title that gets past it anyway is compared by its look
 * (app_names.c), against the built-in apps, the other installed apps'
 * titles and installed names, the system's own programs and words. */
static void test_lookalike_titles(struct micask *m, struct audio_mic_question *q,
                                  struct app_catalog *catalog)
{
    static const char *const refused[] = {
        "Camera\xC2\x85",              /* U+0085, a C1 control: drawn as nothing */
        "Camera\xC2\xA0",              /* a no-break space at the end            */
        "Cam\xE2\x80\x8D" "era",         /* a zero-width joiner inside             */
        "\xEF\xBB\xBF" "Camera",         /* a byte order mark first                */
        "Cam\xE2\x80\xAE" "era",         /* right-to-left override                 */
        "Cam\xC2\xAD" "era",             /* a soft hyphen                          */
        "Camera\xE2\x81\xA0",           /* a word joiner                          */
        "Cam\xC1\x81" "ra",              /* an overlong 'A'                        */
        "Camera\xFF",                  /* not UTF-8                              */
        "Camera\xE2\x80",               /* cut off                                */
        "Cam\xED\xA0\x80" "era",         /* a surrogate half                       */
    };
    for (size_t i = 0; i < sizeof refused / sizeof refused[0]; i++) {
        char text[256];
        snprintf(text, sizeof text, "name = fake\nversion = 1\nprogram = fake\ntitle = %s\n",
                 refused[i]);
        struct appconf conf;
        char why[96];
        CHECK_EQ(appconf_parse(text, strlen(text), &conf, why, sizeof why), -1);
        snprintf(text, sizeof text, "name = fake\nversion = 1\nprogram = fake\n"
                 "description = %s\n", refused[i]);
        CHECK_EQ(appconf_parse(text, strlen(text), &conf, why, sizeof why), -1);
    }
    {
        static const char good[] = "name = fake\nversion = 1\nprogram = fake\n"
                                   "title = Caf\xC3\xA9 Notes\ndescription = Notes, with \xE2\x82\xAC\n";
        struct appconf conf;
        CHECK_EQ(appconf_parse(good, strlen(good), &conf, NULL, 0), 0);
        CHECK_STR(conf.title, "Caf\xC3\xA9 Notes");
    }
    /* Past appconf (the tests' own catalog): the look decides. */
    static const char *const lookalikes[] = {
        "Camera\xC2\x85", "Camera\xC2\xA0", "Cam\xE2\x80\x8D" "era", "\xC2\xA0 camera",
        "Ca\xE2\x80\x8Bmera", "CAMERA\xEF\xBB\xBF", "Task  Manager", "calc",
        "Kernel", "A Program", "kovalen  security", "Administrator", "ROOT", "System",
        "portalk", "Desktop", "VoiceNotes", "brokenapp",
        /* K730: other scripts' look-alike letters */
        "\xD0\xA1\xD0\xB0mera",          /* Cyrillic С and а                      */
        "C\xCE\xB1m\xD0\xB5r\xD0\xB0",   /* Greek α, Cyrillic е and а             */
        "\xD0\xA1\xD0\x90\xD0\x9C\xD0\x95R\xD0\x90", /* СAМЕRА in capitals     */
        "Vo\xC4\xB1" "ce Notes",        /* a dotless i                           */
        /* audit 14: Latin look-alikes of Latin (I l 1 |, 0 o, rn m, vv w, cl d) */
        "TerminaI", "Carnera", "Fi1es", "Adrnin", "AdmIn", "KerneI", "SettIngs",
        "P0rtalk", "Voice N0tes", "Vo|ce Notes", "Terrninal", "CAMERA",
    };
    for (size_t i = 0; i < sizeof lookalikes / sizeof lookalikes[0]; i++) {
        app_catalog_init(catalog);
        CHECK(app_catalog_add_test(catalog, "voicenotes", "Voice Notes"));
        CHECK(app_catalog_add_test(catalog, "fakeapp", lookalikes[i]));
        catalog->seen_count = 1;            /* an app whose app.conf failed */
        strlcpy(catalog->seen_name[0], "brokenapp", sizeof catalog->seen_name[0]);
        strlcpy(q->subject, "app:fakeapp", sizeof q->subject);
        m->catalog = catalog;
        micask_init(m, q);
        if (strcmp(m->who, "\"fakeapp\" wants to use the microphone") != 0) {
            printf("portalk selftest: FAILED: the title %zu passed: %s\n", i, m->who);
            failures++;
        }
        checks++;
    }
    /* Titles of their own that only share letters stay as they are: the
     * look-alike classes don't turn every title into another. */
    static const char *const own[] = { "Cards", "Mill Notes", "Word Board", "Clue" };
    for (size_t i = 0; i < sizeof own / sizeof own[0]; i++) {
        app_catalog_init(catalog);
        CHECK(app_catalog_add_test(catalog, "fakeapp", own[i]));
        CHECK(app_catalog_titled(catalog, "fakeapp") != NULL);
    }
    /* The volume flyout and Settings > Sound name an installed app the
     * same way (audit 14 L16): one titled like a built-in shows its
     * installed name, never a second "Music". */
    {
        app_catalog_init(catalog);
        CHECK(app_catalog_add_test(catalog, "fakemusic", "Music"));
        CHECK(app_catalog_add_test(catalog, "ownsound", "Sound Garden"));
        const char *icon;
        CHECK_STR(app_catalog_program_name(catalog, "fakemusic", &icon), "fakemusic");
        CHECK_STR(app_catalog_program_name(catalog, "ownsound", &icon), "Sound Garden");
    }
    /* A title of its own, beyond ASCII, is shown as it is. */
    app_catalog_init(catalog);
    CHECK(app_catalog_add_test(catalog, "notes", "Caf\xC3\xA9 Notes"));
    strlcpy(q->subject, "app:notes", sizeof q->subject);
    micask_init(m, q);
    CHECK_STR(m->who, "\"Caf\xC3\xA9 Notes\" wants to use the microphone");
    /* A real Cyrillic title that passes for nothing is shown as it is:
     * only the letters that look Latin are compared as Latin (K730). */
    app_catalog_init(catalog);
    CHECK(app_catalog_add_test(catalog, "notes", "\xD0\x97\xD0\xB0\xD0\xBC\xD0\xB5\xD1\x82\xD0\xBA\xD0\xB8"));
    micask_init(m, q);
    CHECK_STR(m->who, "\"\xD0\x97\xD0\xB0\xD0\xBC\xD0\xB5\xD1\x82\xD0\xBA\xD0\xB8\" wants to use the microphone");
    app_catalog_init(catalog);
}

/* K670 review: an icon is kept by name AND install (a reinstalled app
 * shows its new picture), and a file over 1 MiB is never decoded. */
static void test_icon_cache(void)
{
    static const char path_a[] = "/tmp/portalk-icon-a.bmp", path_b[] = "/tmp/portalk-icon-b.bmp",
                      path_big[] = "/tmp/portalk-icon-big.bmp";
    static uint32_t pixels[24 * 24];
    struct gfx_surface pic;
    gfx_surface_init(&pic, pixels, 24, 24, 24);
    gfx_fill_rect(&pic, gfx_surface_rect(&pic), gfx_rgb(200, 30, 30));
    CHECK_EQ(gfx_image_save(path_a, &pic, gfx_surface_rect(&pic), false), 0);
    CHECK_EQ(gfx_image_save(path_big, &pic, gfx_surface_rect(&pic), false), 0);
    gfx_fill_rect(&pic, gfx_surface_rect(&pic), gfx_rgb(30, 30, 200));
    CHECK_EQ(gfx_image_save(path_b, &pic, gfx_surface_rect(&pic), false), 0);
    /* The same small picture, then 1.5 MiB of nothing after it. */
    int h = file_open(path_big, FILE_WRITE | FILE_APPEND);
    CHECK(h >= 0);
    if (h >= 0) {
        static uint8_t zeros[64 * 1024];
        for (int i = 0; i < 24; i++)
            CHECK_EQ(file_write(h, zeros, sizeof zeros), (long)sizeof zeros);
        handle_close(h);
    }
    static struct app_catalog c;
    app_catalog_init(&c);
    CHECK(app_catalog_add_test_icon(&c, "iconapp", "Icon App", "1111111111111111", path_a));
    const struct app_icon *first = app_icon_get(&c, "@iconapp");
    CHECK(app_icon_cached_test("@iconapp", "1111111111111111"));
    uint32_t red = first->small.pixels[8 * first->small.stride + 8];
    /* Reinstalled: a new install, a new picture. */
    app_catalog_init(&c);
    CHECK(app_catalog_add_test_icon(&c, "iconapp", "Icon App", "2222222222222222", path_b));
    int entries_before, loaded_before, entries_now, loaded_now;
    app_icon_stats_test(&entries_before, &loaded_before);
    const struct app_icon *second = app_icon_get(&c, "@iconapp");
    /* One entry per app (audit 14 M4): the new picture goes into it, so a
     * window that kept the pointer shows the new picture, nothing leaks. */
    CHECK(second == first);
    CHECK(app_icon_cached_test("@iconapp", "2222222222222222"));
    CHECK(second->small.pixels[8 * second->small.stride + 8] != red);
    /* Reinstalled again and again: still one entry, one set of pictures. */
    for (int i = 0; i < 50; i++) {
        char gen[24];
        snprintf(gen, sizeof gen, "%016d", 3000 + i);
        app_catalog_init(&c);
        CHECK(app_catalog_add_test_icon(&c, "iconapp", "Icon App", gen, i % 2 ? path_a : path_b));
        CHECK(app_icon_get(&c, "@iconapp") == first);
    }
    app_icon_stats_test(&entries_now, &loaded_now);
    CHECK_EQ(entries_now, entries_before);
    CHECK_EQ(loaded_now, loaded_before);
    /* Missing pictures take no entry, however many names. */
    for (int i = 0; i < 300; i++) {
        char name[16];
        snprintf(name, sizeof name, "nosuch%d", i);
        CHECK(app_icon_get(&c, name) == app_icon_get(&c, "app"));
    }
    app_icon_stats_test(&entries_now, &loaded_now);
    CHECK_EQ(entries_now, entries_before);
    /* More apps than pictures are kept: every one still gets its own
     * picture (32 before, then the generic one), the least recently used
     * give theirs back, and a kept pointer shows its picture again once
     * it is asked for. */
    const struct app_icon *generic = app_icon_get(&c, "app");
    const struct app_icon *oldest = NULL;
    int many = APP_ICONS_LOADED_MAX + 40;
    for (int i = 0; i < many; i++) {
        if (i % 100 == 0)
            app_catalog_init(&c);
        char name[16];
        snprintf(name, sizeof name, "many%d", i);
        CHECK(app_catalog_add_test_icon(&c, name, "Many", "4444444444444444", path_a));
        char key[20];
        snprintf(key, sizeof key, "@%s", name);
        const struct app_icon *got = app_icon_get(&c, key);
        if (got->small.pixels == generic->small.pixels ||
            got->small.pixels[8 * got->small.stride + 8] != red) {
            printf("portalk selftest: FAILED: icon %d of %d is not its own\n", i, many);
            failures++;
            break;
        }
        if (i == 0)
            oldest = got;
    }
    app_icon_stats_test(&entries_now, &loaded_now);
    CHECK(loaded_now <= APP_ICONS_LOADED_MAX);
    CHECK(entries_now >= entries_before + many);
    CHECK(oldest != NULL && oldest->small.pixels == generic->small.pixels);    /* evicted */
    app_catalog_init(&c);
    CHECK(app_catalog_add_test_icon(&c, "many0", "Many", "4444444444444444", path_a));
    CHECK(app_icon_get(&c, "@many0") == oldest);
    CHECK(oldest != NULL && oldest->small.pixels != generic->small.pixels &&
          oldest->small.pixels[8 * oldest->small.stride + 8] == red);
    /* Too big a file: the generic icon, whatever is in it. */
    CHECK(app_catalog_add_test_icon(&c, "bigicon", "Big Icon", "3333333333333333", path_big));
    const struct app_icon *big = app_icon_get(&c, "@bigicon");
    CHECK(big->small.pixels == app_icon_get(&c, "app")->small.pixels);
    file_delete(path_a);
    file_delete(path_b);
    file_delete(path_big);
}

static void test_micask(void)
{
    static struct micask m;
    struct audio_mic_question q;
    struct kui_app_def def = { .size = sizeof def, .state = &m, .view = micask_view,
                               .update = micask_update };
    if (kui_app_create(&def, &mic_app) < 0) {
        printf("portalk selftest: FAILED: no app for the microphone question\n");
        failures++;
        return;
    }
    m.answer = fake_mic_answer;
    sample_mic_question(&q);
    /* Strings from the kernel are ended here, whatever came. */
    memset(q.program, 'x', sizeof q.program);
    micask_init(&m, &q);
    CHECK_EQ(strlen(m.q.program), sizeof q.program - 1);
    sample_mic_question(&q);
    micask_init(&m, &q);
    CHECK_STR(m.who, "\"recorder\" wants to use the microphone");
    /* The verified subject, never the name it was started under. */
    strlcpy(q.program, "Settings", sizeof q.program);
    micask_init(&m, &q);
    CHECK_STR(m.who, "\"recorder\" wants to use the microphone");
    sample_mic_question(&q);
    CHECK_STR(m.kind, "The installed app \"recorder\"");
    strlcpy(q.subject, "path:/home/ana/rec", sizeof q.subject);
    micask_init(&m, &q);
    CHECK_STR(m.kind, "The program /home/ana/rec");
    CHECK_STR(m.who, "\"rec\" wants to use the microphone");
    /* K670 (option B): the headline shows the Applications list's name.
     * A system program: its title. An installed app: its title, unless
     * that is a built-in app's ("Camera") or another installed app's
     * (trimmed, without case) - then its installed name; one whose
     * app.conf could not be read: its installed name. The verified line
     * always names the installed app. */
    static struct app_catalog catalog;
    app_catalog_init(&catalog);
    CHECK(app_catalog_add_test(&catalog, "recorder", "Camera"));
    CHECK(app_catalog_add_test(&catalog, "voicenotes", "Voice Notes"));
    CHECK(app_catalog_add_test(&catalog, "twin-a", "Twin"));
    CHECK(app_catalog_add_test(&catalog, "twin-b", " twin "));
    CHECK(app_catalog_add_test(&catalog, "broken", NULL));
    CHECK(app_catalog_add_test(&catalog, "spaces", "  "));
    m.catalog = &catalog;
    sample_mic_question(&q);
    micask_init(&m, &q);
    CHECK(m.catalog == &catalog);                          /* kept by init */
    CHECK_STR(m.who, "\"recorder\" wants to use the microphone");
    CHECK_STR(m.kind, "The installed app \"recorder\"");
    static const struct { const char *subject, *shown; } named[] = {
        { "app:voicenotes", "Voice Notes" },
        { "app:twin-a", "twin-a" },
        { "app:twin-b", "twin-b" },
        { "app:broken", "broken" },
        { "app:spaces", "spaces" },
        { "app:gone", "gone" },
        { "bin:recorder", "Recorder" },
        { "bin:cameraapp", "Camera" },
        { "bin:sometool", "sometool" },
    };
    for (size_t i = 0; i < sizeof named / sizeof named[0]; i++) {
        strlcpy(q.subject, named[i].subject, sizeof q.subject);
        micask_init(&m, &q);
        char want[96];
        snprintf(want, sizeof want, "\"%s\" wants to use the microphone", named[i].shown);
        CHECK_STR(m.who, want);
    }
    strlcpy(q.subject, "app:voicenotes", sizeof q.subject);
    micask_init(&m, &q);
    CHECK_STR(m.kind, "The installed app \"voicenotes\"");
    /* A title that is a built-in app's in another case is no title. */
    app_catalog_init(&catalog);
    CHECK(app_catalog_add_test(&catalog, "fakecam", "  cAMERA "));
    strlcpy(q.subject, "app:fakecam", sizeof q.subject);
    m.camera = true;
    micask_init(&m, &q);
    CHECK_STR(m.who, "\"fakecam\" wants to use the camera");
    /* The window title names the subject too, never argv[0] (K670 review). */
    strlcpy(q.program, "Settings", sizeof q.program);
    micask_init(&m, &q);
    char window_title[WM_TITLE_MAX];
    micask_window_title(&m, window_title, sizeof window_title);
    CHECK_STR(window_title, "Camera - fakecam");
    m.camera = false;
    micask_init(&m, &q);
    micask_window_title(&m, window_title, sizeof window_title);
    CHECK_STR(window_title, "Microphone - fakecam");
    test_lookalike_titles(&m, &q, &catalog);
    m.catalog = NULL;
    sample_mic_question(&q);
    micask_init(&m, &q);
    /* Allow is dead until the window has been in front for the delay;
     * nobody but the person answers. */
    mic_send(&m, MIC_MSG_ALLOW, KUI_SOURCE_PERSON, 0);
    CHECK_EQ(mic_answered_how, 99);
    mic_send(&m, MIC_MSG_SHOWN, KUI_SOURCE_AGENT, 1);
    CHECK_EQ(m.arm_timer, 0);
    mic_send(&m, MIC_MSG_ARM, KUI_SOURCE_PROGRAM, 1234);
    CHECK(!m.armed);
    mic_arm(&m);
    CHECK(m.armed);
    mic_send(&m, MIC_MSG_SHOWN, KUI_SOURCE_PROGRAM, 0);      /* away: dead again */
    CHECK(!m.armed);
    mic_arm(&m);
    mic_send(&m, MIC_MSG_ALLOW, KUI_SOURCE_AGENT, 0);
    mic_send(&m, MIC_MSG_ALLOW, KUI_SOURCE_PROGRAM, 0);
    mic_send(&m, MIC_MSG_DENY, KUI_SOURCE_AGENT, 0);
    mic_send(&m, MIC_MSG_LATER, KUI_SOURCE_AGENT, 0);
    CHECK_EQ(mic_answered_how, 99);
    mic_answer_gives = 0;
    mic_send(&m, MIC_MSG_ALLOW, KUI_SOURCE_PERSON, 0);
    CHECK_EQ(mic_answered_id, 5);
    CHECK_EQ(mic_answered_how, AUDIO_MIC_ALLOW);
    CHECK(m.over);
    mic_answered_how = 99;
    mic_send(&m, MIC_MSG_ALLOW, KUI_SOURCE_PERSON, 0);       /* once */
    CHECK_EQ(mic_answered_how, 99);
    /* Don't allow needs no delay; closing is "not now". */
    micask_init(&m, &q);
    mic_send(&m, MIC_MSG_DENY, KUI_SOURCE_PERSON, 0);
    CHECK_EQ(mic_answered_how, AUDIO_MIC_DENY);
    micask_init(&m, &q);
    mic_send(&m, MIC_MSG_LATER, KUI_SOURCE_PERSON, 0);
    CHECK_EQ(mic_answered_how, AUDIO_MIC_NOT_NOW);
    /* An answer that comes too late, or a full table, says so. */
    micask_init(&m, &q);
    mic_answer_gives = -ENOENT;
    mic_send(&m, MIC_MSG_DENY, KUI_SOURCE_PERSON, 0);
    CHECK(m.over);
    CHECK(strstr(m.info, "ended already") != NULL);
    micask_init(&m, &q);
    mic_answer_gives = -ENOSPC;
    mic_arm(&m);
    mic_send(&m, MIC_MSG_ALLOW, KUI_SOURCE_PERSON, 0);
    CHECK(strstr(m.info, "64 answers") != NULL);
    CHECK(strstr(m.info, "Privacy > Microphone") != NULL);
    /* The camera's question: the same window naming the camera, and the
     * flag survives init (portalk sets it before). */
    m.camera = true;
    micask_init(&m, &q);
    CHECK(m.camera);
    CHECK_STR(m.who, "\"recorder\" wants to use the camera");
    mic_answer_gives = -ENOSPC;
    mic_arm(&m);
    mic_send(&m, MIC_MSG_ALLOW, KUI_SOURCE_PERSON, 0);
    CHECK(strstr(m.info, "Privacy > Camera") != NULL);
    mic_answer_gives = 0;
    micask_init(&m, &q);
    mic_send(&m, MIC_MSG_DENY, KUI_SOURCE_PERSON, 0);
    CHECK_EQ(mic_answered_how, CAMERA_DENY);
    m.camera = false;
    kui_app_destroy(mic_app);
    mic_app = NULL;
}

static void micask_picture(const char *name, const struct kui_choices *choices, bool armed,
                           bool camera, uint64_t expected)
{
    checks++;
    static struct micask m;
    struct audio_mic_question q;
    sample_mic_question(&q);
    m.answer = fake_mic_answer;
    m.camera = camera;
    micask_init(&m, &q);
    m.armed = armed;
    struct gfx_surface s;
    uint32_t scale = choices != NULL ? choices->scale : 100;
    if (gfx_surface_alloc(&s, (int32_t)(MICASK_WIDTH * scale / 100),
                          (int32_t)(MICASK_HEIGHT * scale / 100)) < 0) {
        printf("FAIL picture %s: no memory\n", name);
        failures++;
        return;
    }
    struct kui_app_def def = { .size = sizeof def, .state = &m, .view = micask_view,
                               .update = micask_update };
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

/* ------------------------------------------------- the root dialog -- */

/* The job, faked: start answers start_gives - -EINPROGRESS while "the
 * secure screen asks" (K1400) - and notes what it was given; poll prints
 * poll_prints and ends after poll_rounds with poll_code. */
static int start_gives, start_calls, poll_rounds, poll_code;
static const char *poll_prints;
static struct login_root_ask started_ask;
static kui_app *root_app;

static int fake_start(struct rootask *r)
{
    start_calls++;
    if (r->action == WM_ROOT_RUN_PROGRAM && start_gives == 0)
        r->started_pid = 4242;          /* what the kernel would give */
    started_ask = r->ask;
    return start_gives;
}

static int fake_poll(struct rootask *r, int *exit_code)
{
    if (poll_rounds > 0) {
        poll_rounds--;
        return 0;
    }
    if (poll_prints != NULL)
        rootask_output(r, poll_prints, strlen(poll_prints));
    *exit_code = poll_code;
    return 1;
}

static void root_send(struct rootask *r, uint32_t msg, enum kui_source source, const char *text,
                      int64_t value)
{
    struct kui_msg m = { .size = sizeof m, .msg = msg, .source = source, .value = value,
                         .text = text, .text_len = text != NULL ? (uint32_t)strlen(text) : 0 };
    rootask_update(root_app, r, &m, NULL);
}

/* K486: in front, and the arm timer the dialog started fires (headless:
 * stopped here, then its message sent). */
static void root_arm(struct rootask *r)
{
    root_send(r, ROOT_MSG_SHOWN, KUI_SOURCE_PROGRAM, NULL, 1);
    int id = r->arm_timer;
    CHECK(id > 0);
    (void)kui_timer_stop(root_app, id);
    root_send(r, ROOT_MSG_ARM, KUI_SOURCE_PROGRAM, NULL, id);
}

static int refusals_told;
static void fake_refused(struct rootask *r)
{
    (void)r;
    refusals_told++;
}

/* Ready and armed. With an app, a job other than a new account goes to
 * the secure screen as it arms (K1400): it is then in phase SECURE, the
 * fake kernel "asking" (-EINPROGRESS); root_answer gives its answer. */
static void root_ready(struct rootask *r, uint32_t action, uint32_t option, const char *argument)
{
    r->start = fake_start;
    r->poll = fake_poll;
    r->refused = fake_refused;
    CHECK(rootask_init(r, action, option, "Settings (settings)", argument));
    CHECK(rootask_asker(r, "77", "Settings"));
    start_gives = -EINPROGRESS;
    poll_rounds = 0;
    poll_code = 0;
    poll_prints = NULL;
    if (root_app != NULL)
        root_arm(r);
    else
        r->armed = true;
    start_calls = 0;
}

/* The secure screen's answer reaches the dialog at its next poll. */
static void root_answer(struct rootask *r, int err)
{
    start_gives = err;
    root_send(r, ROOT_MSG_POLL, KUI_SOURCE_PROGRAM, NULL, 0);
}

static void root_stop_timer(struct rootask *r)
{
    if (r->poll_timer > 0 && root_app != NULL)
        (void)kui_timer_stop(root_app, r->poll_timer);
    r->poll_timer = 0;
}

/* Typed into the real dialog (the toolkit's own field). */
static void root_type(kui_app *app, const char *text)
{
    struct kui_event e = { .size = sizeof e, .kind = KUI_EV_TEXT, .text = text,
                           .text_len = (uint32_t)strlen(text) };
    kui_app_event(app, &e);
    (void)kui_app_frame(app, ROOTASK_WIDTH, ROOTASK_HEIGHT);
}

/* K487: the package read once into memory, its SHA-256 from those bytes;
 * a missing file, an empty one, one that is no package. */
static void test_package_image(void)
{
    uint8_t h[32], back[32];
    for (int i = 0; i < 32; i++)
        h[i] = (uint8_t)(i * 17);
    char hex[KAPP_SHA256_HEX + 1];
    kapp_sha256_hex(h, hex);
    CHECK_STR(hex, "00112233445566778899aabbccddeeff102132435465768798a9bacbdcedfe0f");
    CHECK(kapp_sha256_parse(hex, back) && memcmp(back, h, 32) == 0);
    CHECK(!kapp_sha256_parse("00ff", back));
    CHECK(!kapp_sha256_parse("00112233445566778899AABBCCDDEEFF102132435465768798a9bacbdcedfe0f",
                             back));
    CHECK(!kapp_sha256_parse(NULL, back));
    struct kapp_image image;
    char why[KZ_MESSAGE_MAX];
    bool not_found = false;
    CHECK(kapp_image_load(DIR "/no such.kapp", &image, why, sizeof why, &not_found) < 0);
    CHECK(not_found && image.data == NULL);
    static const char text[] = "not a zip at all";
    int f = file_open(DIR "/text.kapp", FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
    CHECK(f >= 0);
    if (f >= 0) {
        CHECK_EQ(file_write(f, text, sizeof text - 1), (long)(sizeof text - 1));
        handle_close(f);
    }
    CHECK_EQ(kapp_image_load(DIR "/text.kapp", &image, why, sizeof why, &not_found), 0);
    CHECK_EQ(image.size, sizeof text - 1);
    uint8_t want[32];
    sha256(text, sizeof text - 1, want);
    CHECK(memcmp(image.sha256, want, 32) == 0);
    kz_archive *archive = NULL;
    struct appconf conf;
    uint64_t bytes;
    size_t files;
    CHECK(kapp_image_open(&image, "text.kapp", &archive, &conf, &bytes, &files, why,
                          sizeof why) < 0);
    CHECK(archive == NULL);
    kapp_image_free(&image);
    CHECK(image.data == NULL);
    f = file_open(DIR "/empty.kapp", FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
    if (f >= 0)
        handle_close(f);
    CHECK(kapp_image_load(DIR "/empty.kapp", &image, why, sizeof why, &not_found) < 0);
    CHECK(!not_found && strstr(why, "empty") != NULL);
    file_delete(DIR "/text.kapp");
    file_delete(DIR "/empty.kapp");

    /* audit 14 L13: a package whose program is damaged (one byte changed
     * in its stored data, the mark still readable) is refused when it is
     * judged - Settings and the install window showed it as installable. */
    dir_create(DIR "/pkg");
    char conf_text[128];
    int conf_length = snprintf(conf_text, sizeof conf_text,
                               "name = damaged\nversion = 1\nprogram = hello\nrequires = %u\n",
                               (unsigned)KOVALEN_NOTE_ABI);
    f = file_open(DIR "/pkg/app.conf", FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
    CHECK(f >= 0);
    if (f >= 0) {
        CHECK_EQ(file_write(f, conf_text, (size_t)conf_length), (long)conf_length);
        handle_close(f);
    }
    struct kapp_image program;
    CHECK_EQ(kapp_image_load("/bin/hello", &program, why, sizeof why, &not_found), 0);
    f = file_open(DIR "/pkg/hello", FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
    CHECK(f >= 0 && program.data != NULL);
    if (f >= 0 && program.data != NULL)
        CHECK_EQ(file_write(f, program.data, program.size), (long)program.size);
    if (f >= 0)
        handle_close(f);
    size_t program_size = program.size;
    kapp_image_free(&program);
    struct kz_create_options co;
    kz_create_options_default(&co);
    co.format = KZ_FORMAT_ZIP;          /* a .kapp is a zip (its name says nothing to kz) */
    co.level = 0;                       /* stored: the byte to change is easy to find */
    co.replace = true;
    struct kz_result kr;
    const char *sources[] = { DIR "/pkg/." };
    CHECK_EQ(kz_create(DIR "/damaged.kapp", sources, 1, &co, &kr), KZ_OK);
    CHECK_EQ(kapp_image_load(DIR "/damaged.kapp", &image, why, sizeof why, &not_found), 0);
    CHECK(kapp_image_open(&image, "damaged.kapp", &archive, &conf, &bytes, &files, why,
                          sizeof why) == 0);       /* whole: fine */
    if (archive != NULL)
        kz_close(archive);
    archive = NULL;
    /* Change one byte in the middle of the stored program. */
    size_t elf = 0;
    bool found = false;
    for (size_t i = 0; image.data != NULL && i + 4 <= image.size && !found; i++)
        if (memcmp((const uint8_t *)image.data + i, "\x7f" "ELF", 4) == 0) {
            elf = i;
            found = true;
        }
    CHECK(found);
    size_t image_size = image.size;
    uint8_t *copy = image.data != NULL ? malloc(image_size) : NULL;
    if (copy != NULL)
        memcpy(copy, image.data, image_size);
    kapp_image_free(&image);
    if (found && copy != NULL && elf + program_size <= image_size) {
        copy[elf + program_size / 2] ^= 0x5A;
        f = file_open(DIR "/damaged.kapp", FILE_WRITE | FILE_TRUNCATE);
        CHECK(f >= 0);
        if (f >= 0) {
            CHECK_EQ(file_write(f, copy, image_size), (long)image_size);
            handle_close(f);
        }
        CHECK_EQ(kapp_image_load(DIR "/damaged.kapp", &image, why, sizeof why, &not_found), 0);
        why[0] = '\0';
        CHECK(kapp_image_open(&image, "damaged.kapp", &archive, &conf, &bytes, &files, why,
                              sizeof why) < 0);
        CHECK(archive == NULL && strstr(why, "damaged") != NULL);
        if (archive != NULL)
            kz_close(archive);
        kapp_image_free(&image);
    }
    free(copy);
    file_delete(DIR "/damaged.kapp");
    file_delete(DIR "/pkg/app.conf");
    file_delete(DIR "/pkg/hello");
    dir_delete(DIR "/pkg");
}

/* The real dialog: no password field for any job - root's (K1400) nor a
 * new account's (K1401) - in what a reader or an agent sees, and text
 * typed into it goes nowhere. */
static void test_root_typing(void)
{
    static const uint32_t actions[] = { WM_ROOT_CREATE_ACCOUNT, WM_ROOT_UNINSTALL_APP,
                                        WM_ROOT_DELETE_ACCOUNT };
    static const char *const arguments[] = { "sam", "paint", "sam" };
    for (size_t a = 0; a < sizeof actions / sizeof actions[0]; a++) {
        static struct rootask r;
        root_ready(&r, actions[a], 0, arguments[a]);
        struct kui_app_def def = { .size = sizeof def, .state = &r, .view = rootask_view,
                                   .update = rootask_update };
        kui_app *app = NULL;
        if (kui_app_create(&def, &app) < 0 ||
            kui_app_frame(app, ROOTASK_WIDTH, ROOTASK_HEIGHT) < 0) {
            printf("portalk selftest: FAILED: no app for the root dialog\n");
            failures++;
            if (app != NULL)
                kui_app_destroy(app);
            return;
        }
        root_type(app, "sunny day");
        static char tree[16384];
        size_t n = kui_meaning(kui_app_ui(app), tree, sizeof tree);
        CHECK(n > 0 && n < sizeof tree);
        CHECK(strstr(tree, "password name=") == NULL);
        CHECK(strstr(tree, "sunny") == NULL);
        CHECK(strstr(tree, "secure screen") != NULL);
        kui_app_destroy(app);
    }
}

static void test_root(void)
{
    static struct rootask r;
    struct kui_app_def def = { .size = sizeof def, .state = &r, .view = rootask_view,
                               .update = rootask_update };
    if (kui_app_create(&def, &root_app) < 0) {
        printf("portalk selftest: FAILED: no app for the root dialog\n");
        failures++;
        return;
    }
    /* Only what the desktop sends. */
    r.start = fake_start;
    CHECK(!rootask_init(&r, 0, 0, "x", "a"));
    CHECK(!rootask_init(&r, WM_ROOT_RUN_PROGRAM + 1, 0, "x", "a"));
    CHECK(!rootask_init(&r, WM_ROOT_UNINSTALL_APP, 2, "x", "a"));
    CHECK(!rootask_init(&r, WM_ROOT_UNINSTALL_APP, 0, "x", ""));
    CHECK(!rootask_init(&r, WM_ROOT_UNINSTALL_APP, 0, "x", NULL));
    CHECK(r.start == fake_start);                       /* kept by init */
    /* K1400: the asker's pid and title as the desktop sends them. */
    CHECK(rootask_init(&r, WM_ROOT_UNINSTALL_APP, 0, "x", "paint"));
    CHECK(rootask_asker(&r, "123", "Settings"));
    CHECK_EQ(r.ask.asker, 123);
    CHECK_STR(r.ask.title, "Settings");
    CHECK_EQ(r.ask.version, LOGIN_ROOT_ASK_VERSION);
    CHECK(rootask_asker(&r, "9", ""));
    CHECK(!rootask_asker(&r, "", "x"));
    CHECK(!rootask_asker(&r, "-5", "x"));
    CHECK(!rootask_asker(&r, "12a", "x"));
    CHECK(!rootask_asker(&r, "1234567890123456789", "x"));
    CHECK(!rootask_asker(&r, NULL, "x"));
    CHECK(!rootask_asker(&r, "5", NULL));
    char long_title[LOGIN_ROOT_TITLE_MAX + 1];
    memset(long_title, 't', sizeof long_title - 1);
    long_title[sizeof long_title - 1] = '\0';
    CHECK(!rootask_asker(&r, "5", long_title));

    /* Nothing counts before the dialog is armed (typing meant for another
     * window as it popped up); arming wipes what came. */
    CHECK(rootask_init(&r, WM_ROOT_UNINSTALL_APP, 0, "x", "paint"));
    start_calls = 0;
    start_gives = 0;
    root_send(&r, ROOT_MSG_OK, KUI_SOURCE_PERSON, NULL, 0);
    CHECK_EQ(start_calls, 0);
    CHECK(!r.armed);
    /* K486: only the timer started once it is in front arms it; not one
     * from anyone else, not "shown" from anyone but the program, not the
     * timer of a showing that ended before the delay was over. */
    root_send(&r, ROOT_MSG_ARM, KUI_SOURCE_PROGRAM, NULL, 0);
    root_send(&r, ROOT_MSG_SHOWN, KUI_SOURCE_PERSON, NULL, 1);
    root_send(&r, ROOT_MSG_SHOWN, KUI_SOURCE_AGENT, NULL, 1);
    CHECK_EQ(r.arm_timer, 0);
    root_send(&r, ROOT_MSG_SHOWN, KUI_SOURCE_PROGRAM, NULL, 1);
    int early = r.arm_timer;
    CHECK(early > 0);
    root_send(&r, ROOT_MSG_ARM, KUI_SOURCE_AGENT, NULL, early);
    root_send(&r, ROOT_MSG_ARM, KUI_SOURCE_PERSON, NULL, early);
    CHECK(!r.armed);
    root_send(&r, ROOT_MSG_SHOWN, KUI_SOURCE_PROGRAM, NULL, 0);
    CHECK_EQ(r.arm_timer, 0);
    root_send(&r, ROOT_MSG_ARM, KUI_SOURCE_PROGRAM, NULL, early);
    CHECK(!r.armed);
    CHECK_EQ(start_calls, 0);
    /* K1400: armed, a job with nothing to type goes to the secure screen
     * at once, in the person's look; the dialog waits, asking again on
     * its timer with the same request until the answer. */
    start_gives = -EINPROGRESS;
    struct kui_choices look = *kui_get_choices(NULL);
    look.dark = false;
    look.high_contrast = true;
    look.text_size = 150;
    CHECK_EQ(kui_set_choices(kui_app_ui(root_app), &look), 0);
    root_arm(&r);
    CHECK(r.armed);
    CHECK_EQ(start_calls, 1);
    CHECK_EQ(r.phase, ROOTASK_SECURE);
    CHECK(r.poll_timer > 0);
    CHECK_EQ(started_ask.look, LOGIN_ROOT_LOOK_LIGHT | LOGIN_ROOT_LOOK_HIGH_CONTRAST);
    CHECK_EQ(started_ask.text_size, 150);
    look = *kui_get_choices(NULL);
    look.dark = true;
    look.high_contrast = false;
    look.text_size = 100;
    CHECK_EQ(kui_set_choices(kui_app_ui(root_app), &look), 0);
    root_send(&r, ROOT_MSG_POLL, KUI_SOURCE_PROGRAM, NULL, 0);
    CHECK_EQ(start_calls, 2);
    CHECK_EQ(r.phase, ROOTASK_SECURE);
    /* A poll from anyone but the dialog's own timer asks nothing. */
    root_send(&r, ROOT_MSG_POLL, KUI_SOURCE_PERSON, NULL, 0);
    root_send(&r, ROOT_MSG_POLL, KUI_SOURCE_AGENT, NULL, 0);
    CHECK_EQ(start_calls, 2);
    /* Nothing the person, a program or an agent presses here changes it
     * meanwhile: no Cancel (the secure screen's), no OK, no Esc. */
    root_send(&r, ROOT_MSG_OK, KUI_SOURCE_PERSON, NULL, 0);
    root_send(&r, ROOT_MSG_CANCEL, KUI_SOURCE_PERSON, NULL, 0);
    struct kui_msg esc = { .size = sizeof esc, .msg = ROOT_MSG_KEYS, .what = KUI_WHAT_KEY,
                           .value = KUI_KEY_ESCAPE, .source = KUI_SOURCE_PERSON };
    rootask_update(root_app, &r, &esc, NULL);
    CHECK_EQ(start_calls, 2);
    CHECK_EQ(r.phase, ROOTASK_SECURE);
    /* Arming again (it left the front and came back) asks nothing more. */
    root_send(&r, ROOT_MSG_SHOWN, KUI_SOURCE_PROGRAM, NULL, 1);
    CHECK_EQ(r.arm_timer, 0);
    root_stop_timer(&r);

    /* The job in plain words. */
    root_ready(&r, WM_ROOT_INSTALL_APP, 0, "/home/person/hello.kapp");
    CHECK_STR(r.what, "Install the app in /home/person/hello.kapp");
    /* K487: an install is never asked for bytes the dialog didn't read
     * and show: without its package, nothing goes to the secure screen ... */
    CHECK_EQ(r.phase, ROOTASK_ASKING);
    CHECK(strstr(r.info, "wasn't read") != NULL);
    root_send(&r, ROOT_MSG_OK, KUI_SOURCE_PERSON, NULL, 0);
    CHECK_EQ(start_calls, 0);
    /* ... with it, the name, title and version are what is shown, and the
     * name and SHA-256 are what is asked for ... */
    struct appconf conf;
    memset(&conf, 0, sizeof conf);
    strlcpy(conf.name, "hello-window", sizeof conf.name);
    strlcpy(conf.title, "Hello Window", sizeof conf.title);
    strlcpy(conf.version, "1.0", sizeof conf.version);
    static const char sha[] = "00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff";
    rootask_package(&r, &conf, sha);
    CHECK_STR(r.what, "Install the app \"hello-window\" (Hello Window), version 1.0, from "
                      "/home/person/hello.kapp");
    CHECK_STR(r.app_name, "hello-window");
    CHECK_STR(r.sha256, sha);
    CHECK_EQ(rootask_what_height(&r), 60);
    start_gives = 0;
    root_send(&r, ROOT_MSG_OK, KUI_SOURCE_PERSON, NULL, 0);
    CHECK_EQ(start_calls, 1);
    CHECK_EQ(r.phase, ROOTASK_WORKING);
    /* ... and one that can't be read or would be refused: said, Close
     * only, -EIO. */
    root_stop_timer(&r);
    root_ready(&r, WM_ROOT_INSTALL_APP, 0, "/home/person/hello.kapp");
    rootask_package_refused(&r, "not a .kapp");
    CHECK_EQ(r.phase, ROOTASK_DONE);
    CHECK_EQ(r.status, -EIO);
    CHECK_STR(r.info, "This package can't be installed: not a .kapp.");
    root_send(&r, ROOT_MSG_OK, KUI_SOURCE_PERSON, NULL, 0);
    CHECK_EQ(start_calls, 0);
    /* A package whose title turns text around (U+202E), or a version
     * with a zero-width space: refused, never shown (audit 16, R2-6). */
    root_ready(&r, WM_ROOT_INSTALL_APP, 0, "/home/person/hello.kapp");
    strlcpy(conf.title, "Hello \xE2\x80\xAEwodniW", sizeof conf.title);
    rootask_package(&r, &conf, sha);
    CHECK(r.phase == ROOTASK_DONE && r.status == -EIO);
    CHECK(strstr(r.info, "can't show as they are") != NULL);
    CHECK(strstr(r.what, "\xE2\x80\xAE") == NULL);
    root_send(&r, ROOT_MSG_OK, KUI_SOURCE_PERSON, NULL, 0);
    CHECK_EQ(start_calls, 0);
    root_ready(&r, WM_ROOT_INSTALL_APP, 0, "/home/person/hello.kapp");
    strlcpy(conf.title, "Hello Window", sizeof conf.title);
    strlcpy(conf.version, "1.\xE2\x80\x8B" "0", sizeof conf.version);
    rootask_package(&r, &conf, sha);
    CHECK(r.phase == ROOTASK_DONE && r.status == -EIO);
    strlcpy(conf.version, "1.0", sizeof conf.version);
    /* ...and an account or app name the same way. */
    CHECK(rootask_init(&r, WM_ROOT_DELETE_ACCOUNT, 0, "x", "bob\xE2\x80\xAE"));
    CHECK(r.phase == ROOTASK_DONE && r.status == -EPERM);
    CHECK(strstr(r.what, "\xE2\x80\xAE") == NULL);
    CHECK(strstr(r.info, "can't show as they are") != NULL);
    CHECK(rootask_init(&r, WM_ROOT_UNINSTALL_APP, 0, "x", "paint"));
    CHECK_EQ(r.phase, ROOTASK_ASKING);
    CHECK_EQ(rootask_what_height(&r), 22);              /* a short line: one line */
    test_package_image();
    root_ready(&r, WM_ROOT_UNINSTALL_APP, WM_ROOT_OPTION_DELETE, "paint");
    CHECK_STR(r.what, "Remove the app \"paint\", and delete its data");
    root_stop_timer(&r);
    root_ready(&r, WM_ROOT_DELETE_ACCOUNT, 0, "sam");
    CHECK_STR(r.what, "Delete the account \"sam\" (its home folder is kept)");
    CHECK_EQ(r.status, -ECANCELED);                     /* closed before the end */
    root_stop_timer(&r);

    /* The job's output: its end is kept, the last line shown plain. */
    root_ready(&r, WM_ROOT_DELETE_ACCOUNT, 0, "sam");
    root_stop_timer(&r);
    static char long_text[3000];
    memset(long_text, 'a', sizeof long_text - 1);
    rootask_output(&r, long_text, sizeof long_text - 1);
    CHECK_EQ(r.output_length, ROOTASK_OUTPUT - 1);
    static const char tail[] = "\nfirst\n\x1b[31mgone\tnow\n\n";
    rootask_output(&r, tail, sizeof tail - 1);
    CHECK_EQ(r.output_length, ROOTASK_OUTPUT - 1);
    char line[64];
    rootask_last_line(&r, line, sizeof line);
    CHECK_STR(line, " [31mgone now");

    /* The secure screen's answers. Not this time - said, asked again on
     * the person's OK (from the person only): */
    root_ready(&r, WM_ROOT_UNINSTALL_APP, 0, "paint");
    root_answer(&r, -ETIMEDOUT);
    CHECK_EQ(r.phase, ROOTASK_ASKING);
    CHECK_EQ(r.poll_timer, 0);
    CHECK(strstr(r.info, "in time") != NULL);
    start_gives = -EINPROGRESS;
    root_send(&r, ROOT_MSG_OK, KUI_SOURCE_PROGRAM, NULL, 0);
    root_send(&r, ROOT_MSG_OK, KUI_SOURCE_AGENT, NULL, 0);
    CHECK_EQ(start_calls, 1);
    CHECK_EQ(r.phase, ROOTASK_ASKING);
    root_send(&r, ROOT_MSG_OK, KUI_SOURCE_PERSON, NULL, 0);
    CHECK_EQ(start_calls, 2);
    CHECK_EQ(r.phase, ROOTASK_SECURE);
    root_answer(&r, -EBUSY);
    CHECK(strstr(r.info, "Another request") != NULL);
    start_gives = -EINPROGRESS;
    root_send(&r, ROOT_MSG_OK, KUI_SOURCE_PERSON, NULL, 0);
    root_answer(&r, -ENOKEY);
    CHECK(strstr(r.info, "built-in password") != NULL);
    start_gives = -EINPROGRESS;
    root_send(&r, ROOT_MSG_OK, KUI_SOURCE_PERSON, NULL, 0);
    root_answer(&r, -EHOSTDOWN);
    CHECK(strstr(r.info, "isn't answering") != NULL);
    CHECK_EQ(r.phase, ROOTASK_ASKING);
    /* Refused for good: Close only. */
    start_gives = -EINPROGRESS;
    root_send(&r, ROOT_MSG_OK, KUI_SOURCE_PERSON, NULL, 0);
    root_answer(&r, -EPERM);
    CHECK(strstr(r.info, "does not allow") != NULL);
    CHECK_EQ(r.phase, ROOTASK_DONE);
    CHECK_EQ(r.status, -EPERM);
    /* A program the kernel refuses after root's password on the secure
     * screen (not the boot image's file): the kernel logged that itself;
     * the dialog never tells it again as refused "before it asked for a
     * password" - not when shown again, not at its end (audit 16, R2-2). */
    refusals_told = 0;
    root_ready(&r, WM_ROOT_RUN_PROGRAM, 0, "/bin/settings");
    CHECK_EQ(r.phase, ROOTASK_SECURE);
    root_answer(&r, -EPERM);
    CHECK(r.phase == ROOTASK_DONE && r.status == -EPERM);
    CHECK(strstr(r.info, "kernel refused") != NULL);
    root_send(&r, ROOT_MSG_SHOWN, KUI_SOURCE_PROGRAM, NULL, 1);
    rootask_tell_refusal(&r);
    CHECK_EQ(refusals_told, 0);
    root_ready(&r, WM_ROOT_UNINSTALL_APP, 0, "paint");
    root_answer(&r, -ESRCH);
    CHECK(strstr(r.info, "program that asked has ended") != NULL);
    CHECK_EQ(r.phase, ROOTASK_DONE);
    CHECK_EQ(r.status, -ECANCELED);
    root_ready(&r, WM_ROOT_UNINSTALL_APP, 0, "paint");
    root_answer(&r, -EPIPE);
    CHECK(strstr(r.info, "desktop that asked") != NULL);
    CHECK_EQ(r.status, -ECANCELED);
    /* Cancel (or Esc) on the secure screen: the program hears cancelled. */
    root_ready(&r, WM_ROOT_UNINSTALL_APP, 0, "paint");
    root_answer(&r, -ECANCELED);
    CHECK_EQ(r.status, -ECANCELED);
    CHECK_EQ(r.phase, ROOTASK_DONE);
    CHECK_EQ(r.poll_timer, 0);

    /* The right password: working; Cancel can't stop a root job half way;
     * the job's last line is the answer; Close ends the window. */
    root_ready(&r, WM_ROOT_UNINSTALL_APP, 0, "paint");
    poll_rounds = 2;
    poll_prints = "Removing paint...\npaint was uninstalled.\n";
    root_answer(&r, 0);
    CHECK_EQ(r.phase, ROOTASK_WORKING);
    CHECK(r.poll_timer > 0);
    root_send(&r, ROOT_MSG_CANCEL, KUI_SOURCE_PERSON, NULL, 0);
    rootask_update(root_app, &r, &esc, NULL);
    CHECK_EQ(r.phase, ROOTASK_WORKING);
    root_send(&r, ROOT_MSG_OK, KUI_SOURCE_PERSON, NULL, 0);
    CHECK_EQ(start_calls, 1);                           /* never again while working */
    for (int i = 0; i < 3; i++)
        root_send(&r, ROOT_MSG_POLL, KUI_SOURCE_PROGRAM, NULL, 0);
    CHECK_EQ(start_calls, 1);
    CHECK_EQ(r.phase, ROOTASK_DONE);
    CHECK_EQ(r.status, 0);
    CHECK_STR(r.info, "paint was uninstalled.");
    CHECK_EQ(r.poll_timer, 0);

    /* A job that fails says its own last line, and answers -EIO. */
    root_ready(&r, WM_ROOT_DELETE_ACCOUNT, WM_ROOT_OPTION_DELETE, "sam");
    poll_code = 1;
    poll_prints = "users: no account 'sam'\n";
    root_answer(&r, 0);
    root_send(&r, ROOT_MSG_POLL, KUI_SOURCE_PROGRAM, NULL, 0);
    CHECK_EQ(r.status, -EIO);
    CHECK_STR(r.info, "users: no account 'sam'");

    /* Create (K1401): no password of any kind in the dialog - the new
     * account's is typed on the secure screen with root's - so it goes
     * there at once when armed, like every other job; the dialog holds
     * nothing secret to hand over or wipe. */
    root_ready(&r, WM_ROOT_CREATE_ACCOUNT, 0, "sam");
    CHECK_EQ(r.phase, ROOTASK_SECURE);
    poll_rounds = 1;
    root_answer(&r, 0);
    CHECK_EQ(start_calls, 1);
    CHECK_EQ(r.phase, ROOTASK_WORKING);
    root_send(&r, ROOT_MSG_POLL, KUI_SOURCE_PROGRAM, NULL, 0);
    root_send(&r, ROOT_MSG_POLL, KUI_SOURCE_PROGRAM, NULL, 0);
    CHECK_EQ(r.phase, ROOTASK_DONE);
    CHECK_EQ(r.status, 0);
    root_stop_timer(&r);
    /* Refused on the secure screen (a mismatch there is refused there and
     * asked again; Cancel ends it): the dialog only hears -ECANCELED. */
    root_ready(&r, WM_ROOT_CREATE_ACCOUNT, 0, "sam");
    root_answer(&r, -ECANCELED);
    CHECK_EQ(r.status, -ECANCELED);
    root_stop_timer(&r);
    kui_app_destroy(root_app);
    root_app = NULL;
    test_root_typing();
}

/* K539: a program as root - the exact program and each argument shown,
 * anything but a boot-image /bin program refused before anything is
 * asked, started (detached) means done; the kernel's own refusal said. */
static void test_root_program(void)
{
    static struct rootask r;
    root_ready(&r, WM_ROOT_RUN_PROGRAM, 0, "/bin/files sleep \"two words\"");
    CHECK(r.phase == ROOTASK_ASKING);
    CHECK(strcmp(r.ok_label, "Run") == 0);
    CHECK(strstr(r.what, "Run as root: /bin/files") != NULL);
    CHECK(strstr(r.what, "\nArgument 1: \"sleep\"") != NULL);
    CHECK(strstr(r.what, "\nArgument 2: \"two words\"") != NULL);
    CHECK(rootask_what_height(&r) >= 48);            /* three lines */
    CHECK(!rootask_init(&r, WM_ROOT_RUN_PROGRAM, WM_ROOT_OPTION_DELETE, "x", "/bin/files"));
    root_ready(&r, WM_ROOT_RUN_PROGRAM, 0, "/bin/files sleep");
    /* An agent's OK counts for nothing. */
    start_gives = 0;
    root_send(&r, ROOT_MSG_OK, KUI_SOURCE_AGENT, NULL, 0);
    CHECK_EQ(start_calls, 0);
    root_send(&r, ROOT_MSG_OK, KUI_SOURCE_PERSON, NULL, 0);
    CHECK_EQ(start_calls, 1);
    CHECK(r.phase == ROOTASK_DONE && r.status == 0);
    CHECK(strstr(r.info, "Started /bin/files as root (process 4242)") != NULL);
    CHECK_EQ(r.poll_timer, 0);                       /* nothing to wait for */
    /* Refused at once, the rule named, Close only: not the boot image's
     * /bin, a path trick, an installed app, a bare name, a service's own,
     * a broken command line. */
    static const char *const refused[] = {
        "/tmp/x", "/bin/../tmp/x", "/bin/sub/x", "/InstalledApps/snake/snake", "spin",
        "/bin/.hidden", "/bin/initk", "/bin/portalk", "\"/bin/files", "",
    };
    for (size_t i = 0; i < sizeof refused / sizeof refused[0]; i++) {
        if (refused[i][0] == '\0') {
            CHECK(!rootask_init(&r, WM_ROOT_RUN_PROGRAM, 0, "x", ""));
            continue;
        }
        root_ready(&r, WM_ROOT_RUN_PROGRAM, 0, refused[i]);
        CHECK(r.phase == ROOTASK_DONE && r.status == -EPERM);
        CHECK(strstr(r.info, "can't run as root") != NULL);
        root_send(&r, ROOT_MSG_OK, KUI_SOURCE_PERSON, NULL, 0);
        CHECK_EQ(start_calls, 0);
    }
    root_ready(&r, WM_ROOT_RUN_PROGRAM, 0, "/bin/initk");
    CHECK(strstr(r.info, "part of the system") != NULL);
    root_ready(&r, WM_ROOT_RUN_PROGRAM, 0, "/bin/../tmp/x");
    CHECK(strstr(r.info, "not a plain full path") != NULL);
    /* The up-front refusal reaches the kernel only once the window has
     * shown (the desktop has named this portalk by then; K488), and once:
     * told at rootask_init, the kernel could refuse it unnamed and the
     * log would miss it (the full test, 27 December 2026). */
    refusals_told = 0;
    CHECK(rootask_init(&r, WM_ROOT_RUN_PROGRAM, 0, "x", "/bin/../tmp/x"));
    CHECK(r.phase == ROOTASK_DONE && r.status == -EPERM);
    CHECK_EQ(refusals_told, 0);         /* not yet: not shown */
    r.armed = true;                     /* headless here: no arm timer */
    root_send(&r, ROOT_MSG_SHOWN, KUI_SOURCE_PERSON, NULL, 1);
    CHECK_EQ(refusals_told, 0);         /* a fake "shown" isn't the toolkit's */
    root_send(&r, ROOT_MSG_SHOWN, KUI_SOURCE_PROGRAM, NULL, 1);
    CHECK_EQ(refusals_told, 1);
    root_send(&r, ROOT_MSG_SHOWN, KUI_SOURCE_PROGRAM, NULL, 0);
    rootask_tell_refusal(&r);           /* the window closed: not again */
    CHECK_EQ(refusals_told, 1);
    CHECK(rootask_init(&r, WM_ROOT_RUN_PROGRAM, 0, "x", "/bin/../tmp/x"));
    rootask_tell_refusal(&r);           /* never shown: told at the end */
    CHECK_EQ(refusals_told, 2);
    CHECK(rootask_init(&r, WM_ROOT_RUN_PROGRAM, 0, "x", "/bin/service restart netk"));
    r.armed = true;
    root_send(&r, ROOT_MSG_SHOWN, KUI_SOURCE_PROGRAM, NULL, 1);
    rootask_tell_refusal(&r);
    CHECK_EQ(refusals_told, 2);         /* asked, not refused: nothing told */
    /* Owner, 25 December 2026: interpreters, shells and file writers are
     * refused with the kernel's words, before anything is asked. */
    root_ready(&r, WM_ROOT_RUN_PROGRAM, 0, "/bin/lua /tmp/x.lua");
    CHECK(r.status == -EPERM && strstr(r.info, LOGIN_ROOT_RULE_ALLOWED) != NULL);
    root_ready(&r, WM_ROOT_RUN_PROGRAM, 0, "/bin/fetch https://example.org -o /bin/x");
    CHECK(r.status == -EPERM && strstr(r.info, LOGIN_ROOT_RULE_ALLOWED) != NULL);
    root_ready(&r, WM_ROOT_RUN_PROGRAM, 0, "/bin/taskmgr --golden-out /bin");
    CHECK(r.status == -EPERM && strstr(r.info, LOGIN_ROOT_RULE_TEST) != NULL);
    /* A command that only prints: refused, its output would go nowhere. */
    root_ready(&r, WM_ROOT_RUN_PROGRAM, 0, "/bin/service list");
    CHECK(r.status == -EPERM && strstr(r.info, LOGIN_ROOT_RULE_PRINTS) != NULL);
    /* A command-line tool started: the answer says its output isn't shown. */
    root_ready(&r, WM_ROOT_RUN_PROGRAM, 0, "/bin/service restart netk");
    CHECK(r.phase == ROOTASK_ASKING);
    start_gives = 0;
    root_send(&r, ROOT_MSG_OK, KUI_SOURCE_PERSON, NULL, 0);
    CHECK(r.phase == ROOTASK_DONE && r.status == 0);
    CHECK(strstr(r.info, "Started service as root (process 4242). Its output isn't shown "
                         "here; to see it, use sudo in a terminal.") != NULL);
    root_ready(&r, WM_ROOT_RUN_PROGRAM, 0, "/tmp/x");
    CHECK(strstr(r.info, "/bin/NAME") != NULL);
    /* The kernel refused where the dialog didn't (the file opened is not
     * the boot image's): said, Close only. */
    root_ready(&r, WM_ROOT_RUN_PROGRAM, 0, "/bin/files");
    start_gives = -EPERM;
    root_send(&r, ROOT_MSG_OK, KUI_SOURCE_PERSON, NULL, 0);
    CHECK_EQ(start_calls, 1);
    CHECK(r.phase == ROOTASK_DONE && r.status == -EPERM);
    CHECK(strstr(r.info, "kernel refused") != NULL);
    /* ...and that refusal is the kernel's own, logged by it: the window
     * coming back to the front, or the dialog ending, never tells it as
     * one "before a password was asked" (audit 16, R2-2). */
    refusals_told = 0;
    root_send(&r, ROOT_MSG_SHOWN, KUI_SOURCE_PROGRAM, NULL, 1);
    rootask_tell_refusal(&r);
    CHECK_EQ(refusals_told, 0);
    /* An argument of spaces, or with spaces at its edges, is shown in
     * quotes: it can't pass for another line or argument (review 5c). */
    root_ready(&r, WM_ROOT_RUN_PROGRAM, 0, "/bin/files \"   \" \" x \"");
    CHECK(r.phase == ROOTASK_ASKING);
    CHECK(strstr(r.what, "\nArgument 1: \"   \"\nArgument 2: \" x \"") != NULL);
    /* Bidi and zero-width characters: refused with the kernel's own rule
     * (review 5b), not as "a control character". */
    static const char *const unshowable[] = {
        "/bin/files a\xE2\x80\xAE" "b",             /* U+202E right-to-left override */
        "/bin/files a\xE2\x80\x8B" "b",             /* U+200B zero-width space */
        "/bin/files a\xEF\xBB\xBF" "b",             /* U+FEFF */
        "/bin/files a\xC0\xAF" "b",                  /* an overlong '/' */
        "/bin/files a\xED\xA0\x80" "b",             /* a surrogate */
    };
    for (size_t i = 0; i < sizeof unshowable / sizeof unshowable[0]; i++) {
        root_ready(&r, WM_ROOT_RUN_PROGRAM, 0, unshowable[i]);
        CHECK(r.phase == ROOTASK_DONE && r.status == -EPERM);
        CHECK(strstr(r.info, "can't show as they are") != NULL);
    }
    CHECK(login_root_text_shown_ok("caf\xC3\xA9 \xF0\x9F\x99\x82"));  /* é and an emoji */
    /* The longest line the dialog shows whole, and one character more:
     * refused before anything is asked, the rule named - never shown cut
     * (the kernel would get it whole). Six arguments of W, grown together. */
    {
        static char line[FILE_PATH_MAX];
        size_t longest = 0, over = 0;
        for (size_t width = 1; width <= 38 && over == 0; width++) {   /* 10 + 6 * 40 < 256 */
            for (size_t extra = 0; extra < 6 && over == 0; extra++) {
                /* arguments 1..extra are one W longer than the rest */
                size_t used = (size_t)snprintf(line, sizeof line, "/bin/files");
                for (size_t a = 0; a < 6; a++) {
                    line[used++] = ' ';
                    size_t n = width + (a < extra ? 1 : 0);
                    for (size_t k = 0; k < n; k++)
                        line[used++] = 'W';
                }
                line[used] = '\0';
                root_ready(&r, WM_ROOT_RUN_PROGRAM, 0, line);
                if (r.phase == ROOTASK_ASKING) {
                    longest = used;
                    /* every argument whole in what is shown */
                    const char *at = r.what;
                    for (size_t a = 0; a < 6 && at != NULL; a++)
                        at = strstr(at, "\nArgument ");
                    CHECK(at != NULL);
                    CHECK(rootask_what_height(&r) <= ROOTASK_WHAT_LINES * 24);
                } else {
                    over = used;
                    CHECK(r.status == -EPERM && strstr(r.info, "too long to show whole") != NULL);
                    CHECK(strstr(r.what, "W\"") == NULL);  /* no argument shown, cut */
                    CHECK_EQ(start_calls, 0);
                }
            }
        }
        CHECK(longest > 0 && over == longest + 1);
    }
    /* Not answered in time: asked again on OK, as for any job. */
    root_ready(&r, WM_ROOT_RUN_PROGRAM, 0, "/bin/files");
    start_gives = -ETIMEDOUT;
    root_send(&r, ROOT_MSG_OK, KUI_SOURCE_PERSON, NULL, 0);
    CHECK(r.phase == ROOTASK_ASKING);
    start_gives = 0;
}

/* The root dialog's look (TK5c), approved by the owner on 21 December 2026;
 * K1400 (31 December 2026): root's password field gone (it is typed on the
 * secure screen), the note about it in its place, "Continue" for a new
 * account, the window 32 points shorter; K1401 (31 December 2026): a new
 * account's password fields gone too, its own OK label. */
#define GOLDEN_ROOT              0x92d80dd65f298abcull
#define GOLDEN_ROOT_CREATE_LIGHT 0x76c6353b65b5291eull
#define GOLDEN_ROOT_DONE         0x467324f6ad3af0d4ull
/* K539: a program as root, in the same look. */
#define GOLDEN_ROOT_RUN          0x2d7e5f3dd2dbd5f3ull

static void root_picture(const char *name, const struct kui_choices *choices, uint32_t action,
                         const char *argument, int how, uint64_t expected)
{
    checks++;
    static struct rootask r;
    root_ready(&r, action, 0, argument);
    if (how == 0) {
        /* K1400: as the person sees it before it arms and the secure
         * screen takes over (OK not yet pressable). */
        r.armed = false;
    } else if (how == 1) {
        /* K1401: a new account - no field either; its password is typed
         * on the secure screen too. */
        r.armed = false;
    } else if (how == 2) {
        r.phase = ROOTASK_DONE;
        r.status = 0;
        r.info_color = KUI_C_GOOD;
        strlcpy(r.info, "paint was uninstalled.", sizeof r.info);
    }
    struct gfx_surface s;
    uint32_t scale = choices != NULL ? choices->scale : 100;
    int32_t height = ROOTASK_HEIGHT + (rootask_what_height(&r) - 22);  /* as main.c */
    if (gfx_surface_alloc(&s, (int32_t)(ROOTASK_WIDTH * scale / 100),
                          (int32_t)((uint32_t)height * scale / 100)) < 0) {
        printf("FAIL picture %s: no memory\n", name);
        failures++;
        return;
    }
    struct kui_app_def def = { .size = sizeof def, .state = &r, .view = rootask_view,
                               .update = rootask_update };
    kui_app *app = NULL;
    int res = kui_app_create(&def, &app);
    if (res == 0 && choices != NULL &&
        kui_app_follow(app, choices, kui_system_theme(choices->dark)) < 0)
        res = -EINVAL;
    if (res == 0)
        res = kui_app_frame(app, s.width, s.height);
    if (res == 0)
        kui_paint(kui_app_ui(app), &s, true);
    if (app != NULL)
        kui_app_destroy(app);
    if (res != 0) {
        printf("FAIL picture %s: not drawn (%d)\n", name, res);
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
    test_places();
    test_save();
    test_arming();
    test_folder_and_cancel();
    test_shortcuts();
    test_pictures();
    test_asking();
    asking_picture("agent", NULL, true, GOLDEN_AGENT);
    struct kui_choices light = *kui_get_choices(NULL);
    light.dark = 0;
    asking_picture("agent-light", &light, false, GOLDEN_AGENT_LIGHT);
    test_micask();
    test_icon_cache();
    micask_picture("mic", NULL, true, false, GOLDEN_MIC);
    micask_picture("mic-light", &light, false, false, GOLDEN_MIC_LIGHT);
    micask_picture("camera", NULL, true, true, GOLDEN_CAMERA);
    test_root();
    root_picture("root", NULL, WM_ROOT_UNINSTALL_APP, "paint", 0, GOLDEN_ROOT);
    root_picture("root-create-light", &light, WM_ROOT_CREATE_ACCOUNT, "sam", 1,
                 GOLDEN_ROOT_CREATE_LIGHT);
    root_picture("root-done", NULL, WM_ROOT_UNINSTALL_APP, "paint", 2, GOLDEN_ROOT_DONE);
    test_root_program();
    root_picture("root-run", NULL, WM_ROOT_RUN_PROGRAM,
                 "/bin/taskmgr --page \"Startup apps\"", 0,
                 GOLDEN_ROOT_RUN);
    remove_scratch();
    printf("portalk selftest: %d checks, %d failed\n", checks, failures);
    return failures == 0 ? 0 : 1;
}

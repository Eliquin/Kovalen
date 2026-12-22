/*
 * selftest.c - `contacts --selftest` (app.h): the model, then the whole
 * window headless, as kui runs it - the file read by its task, choosing,
 * finding, adding in the dialog, the keyboard, saving, deleting, an
 * agent's actions and their refusals, a broken file left alone - and
 * reference pictures in the dark and the light theme.
 *
 * The same file runs on Kovalen (main.c: the installed app, started by
 * the kernel's test) and on the build machine under the sanitizers
 * (tests/host/contacts_test.c): the pictures' hashes are the same on
 * both, as the fonts and the drawing code are.
 *
 * Every failure is printed with its line; the result is how many failed.
 */
#include "app.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* The pictures (golden.h; looked at with --golden-out before a number
 * here is changed). */
#define GOLDEN_LIST        0x99d9e0b1c40fa7b2ull
#define GOLDEN_LIST_LIGHT  0xbf2fe2025179b97cull
#define GOLDEN_DIALOG      0x6cc8cad9369db420ull
#define GOLDEN_EMPTY       0x36cceb9fbb14b05full

#define WIDTH  720
#define HEIGHT 480

static int failures, checks;
static contacts_picture_fn picture_fn;
static const struct kui_theme *light_theme;
static char file[CONTACTS_PATH_MAX];

#define CHECK(cond) do {                                                       \
        checks++;                                                              \
        if (!(cond)) {                                                         \
            failures++;                                                        \
            printf("contacts selftest FAILED, line %d: %s\n", __LINE__, #cond); \
        }                                                                      \
    } while (0)

/* ------------------------------------------------------------ the model -- */

static void test_model(void)
{
    static const char good[] = "kovalen-contacts 1\n"
                               "Ada Lovelace\t+44 20 7946 0000\tada@example.org\n"
                               "alan Turing\t\t\n"
                               "Grace Hopper\t1\\t2\t\\\\@x\n";
    struct contacts c;
    uint32_t line = 0;
    CHECK(contacts_parse(good, sizeof good - 1, &c, &line) == 0 && c.count == 3);
    if (c.count == 3) {
        CHECK(strcmp(c.items[2].name, "Grace Hopper") == 0);
        CHECK(strcmp(c.items[2].phone, "1\t2") == 0);
        CHECK(strcmp(c.items[2].email, "\\@x") == 0);
    }
    char *text = NULL;
    size_t length = 0;
    CHECK(contacts_format(&c, &text, &length) == 0 && length == sizeof good - 1 &&
          memcmp(text, good, length) == 0);
    free(text);

    /* in order of name, whatever the case; a new one goes in its place */
    struct contact x = { .name = "Bea" };
    uint32_t at = 99;
    CHECK(contacts_put(&c, &x, -1, &at) == 0 && at == 2 && c.count == 4);
    /* renamed, it moves */
    snprintf(x.name, sizeof x.name, "Zoe");
    CHECK(contacts_put(&c, &x, 2, &at) == 0 && at == 3 && c.count == 4);
    CHECK(contacts_put(&c, &x, 4, &at) == -ERANGE);
    CHECK(contacts_match(&c.items[0], "LOVE") && contacts_match(&c.items[0], "7946") &&
          !contacts_match(&c.items[0], "turing") && contacts_match(&c.items[0], ""));
    CHECK(contacts_remove(&c, 0) == 0 && c.count == 3 && contacts_remove(&c, 3) == -ERANGE);
    contacts_free(&c);

    /* what is refused, and the line that broke the rule */
    static const struct {
        const char *text;
        int         error;
        uint32_t    line;
    } bad[] = {
        { "kovalen-contacts 2\n", -EINVAL, 1 },
        { "kovalen-contacts 1", -EINVAL, 1 },                 /* no line break   */
        { "kovalen-contacts 1\nB\t\t\nA\t\t\n", -EINVAL, 3 }, /* out of order    */
        { "kovalen-contacts 1\nA\t\n", -EINVAL, 2 },          /* two fields      */
        { "kovalen-contacts 1\nA\t\t\t\n", -EINVAL, 2 },      /* four            */
        { "kovalen-contacts 1\n\t1\t\n", -EINVAL, 2 },        /* no name         */
        { "kovalen-contacts 1\nA\\q\t\t\n", -EINVAL, 2 },     /* a bad escape    */
        { "kovalen-contacts 1\nA\r\t\t\n", -EINVAL, 2 },      /* a raw control   */
        { "kovalen-contacts 1\nA\t\tno-at\n", -EINVAL, 2 },
        { "kovalen-contacts 1\nA\t\ta@b@c\n", -EINVAL, 2 },
        { "kovalen-contacts 1\nA\\nB\t\t\n", -EINVAL, 2 },    /* a name, one line */
        { "kovalen-contacts 1\n\xC3\x28\t\t\n", -EINVAL, 2 }, /* not UTF-8       */
        { "kovalen-contacts 1\n\xED\xA0\x80\t\t\n", -EINVAL, 2 }, /* a surrogate */
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        line = 0;
        int r = contacts_parse(bad[i].text, strlen(bad[i].text), &c, &line);
        CHECK(r == bad[i].error && line == bad[i].line && c.items == NULL);
        if (r != bad[i].error || line != bad[i].line)
            printf("    case %zu: %d at line %u\n", i, r, line);
    }
    /* a field one byte too long; the empty file is an empty list */
    char longer[64 + CONTACT_FIELD_MAX + 2];
    int n = snprintf(longer, sizeof longer, "kovalen-contacts 1\n");
    memset(longer + n, 'a', CONTACT_FIELD_MAX + 1);
    memcpy(longer + n + CONTACT_FIELD_MAX + 1, "\t\t\n", 3);
    CHECK(contacts_parse(longer, (size_t)n + CONTACT_FIELD_MAX + 4, &c, &line) == -EINVAL);
    CHECK(contacts_parse("", 0, &c, &line) == 0 && c.count == 0);
    CHECK(contacts_parse(good, CONTACTS_FILE_MAX + 1, &c, &line) == -E2BIG);
}

/* ----------------------------------------------------------- the window -- */

static uint64_t now = 1000;

static void sleep_ms(long ms)
{
    struct timespec t = { .tv_sec = 0, .tv_nsec = ms * 1000000L };
    nanosleep(&t, NULL);
}

/* What a window's loop does once: the messages, the time, a frame. */
static void step(kui_app *app)
{
    struct kui_event none = { .size = sizeof none };
    kui_app_event(app, &none);
    now += 10;
    kui_app_tick(app, now);
    kui_app_frame(app, WIDTH, HEIGHT);
}

/* Step until no task runs (at most 5 s): the file read, a save. */
static bool settle(kui_app *app)
{
    for (int i = 0; i < 500; i++) {
        step(app);
        if (kui_tasks_running(app) == 0) {
            step(app);
            return true;
        }
        sleep_ms(10);
    }
    return false;
}

static kui_id part(const char *const *keys, int n)
{
    kui_id id = kui_child_id(0, kui_key("kui-root"));
    for (int i = 0; i < n; i++)
        id = kui_child_id(id, kui_key(keys[i]));
    return id;
}

#define PART(...) part((const char *const[]){ __VA_ARGS__ }, \
                       (int)(sizeof((const char *const[]){ __VA_ARGS__ }) / sizeof(char *)))

static kui_id dialog_part(const struct contacts_app *a, const char *row, const char *leaf)
{
    kui_id id = kui_child_id(kui_child_id(0, kui_key("kui-root")),
                             kui_key_n("dialog", a->generation));
    id = kui_child_id(kui_child_id(id, kui_key("content")), kui_key(row));
    return leaf != NULL ? kui_child_id(id, kui_key(leaf)) : id;
}

static int act(kui_app *app, kui_id id, enum kui_source source)
{
    int r = kui_act(kui_app_ui(app), id, KUI_ACT_PRESS, source, source == KUI_SOURCE_AGENT);
    step(app);
    return r;
}

static int type(kui_app *app, kui_id id, const char *text, enum kui_source source)
{
    int r = kui_act_text(kui_app_ui(app), id, text, strlen(text), source,
                         source == KUI_SOURCE_AGENT);
    step(app);
    return r;
}

static void key(kui_app *app, uint32_t k, uint32_t mods)
{
    struct kui_event e = { .size = sizeof e, .kind = KUI_EV_KEY_DOWN, .key = k,
                           .modifiers = mods, .time_ms = now };
    kui_app_event(app, &e);
    step(app);
}

static void picture(kui_app *app, const char *name, uint64_t expected)
{
    struct gfx_surface s;
    checks++;
    uint32_t *pixels = malloc((size_t)WIDTH * HEIGHT * sizeof *pixels);
    if (pixels == NULL || !gfx_surface_init(&s, pixels, WIDTH, HEIGHT, WIDTH)) {
        free(pixels);
        failures++;
        printf("contacts selftest FAILED: no memory for the picture %s\n", name);
        return;
    }
    kui_app_frame(app, WIDTH, HEIGHT);
    kui_paint(kui_app_ui(app), &s, true);
    if (picture_fn(name, &s, expected) != 0)
        failures++;
    free(pixels);
}

static bool put_file(const char *text)
{
    return contacts_store_save(file, text, strlen(text)) == 0;
}

/* The file's bytes now, compared with `want`. */
static bool file_is(const char *want)
{
    char *data = NULL;
    size_t length = 0;
    if (contacts_store_read(file, &data, &length) != 0)
        return false;
    bool same = length == strlen(want) && memcmp(data, want, length) == 0;
    if (!same)
        printf("    the file holds:\n%.*s", (int)length, data);
    free(data);
    return same;
}

static kui_app *open_window(struct contacts_app *a)
{
    contacts_app_init(a, file);
    struct kui_app_def def = contacts_def(a);
    kui_app *app = NULL;
    int r = kui_app_create(&def, &app);
    CHECK(r == 0);
    if (r != 0)
        return NULL;
    step(app);
    CHECK(settle(app));
    return app;
}

static void close_window(kui_app *app, struct contacts_app *a)
{
    kui_app_destroy(app);
    contacts_app_free(a);
}

static const char three[] = "kovalen-contacts 1\n"
                            "Ada Lovelace\t+44 20 7946 0000\tada@example.org\n"
                            "Alan Turing\t+44 161 496 0000\t\n"
                            "Grace Hopper\t\tgrace@example.com\n";

static void test_window(void)
{
    static struct contacts_app a;
    CHECK(put_file(three));
    kui_app *app = open_window(&a);
    if (app == NULL)
        return;
    kui_ui *ui = kui_app_ui(app);
    CHECK(a.phase == PHASE_READY && a.list.count == 3 && a.shown_count == 3);

    /* choosing: the list as a person clicks it */
    kui_id list = PART("contacts", "body", "list");
    CHECK(kui_act_choose(ui, list, KUI_WHAT_PRESS, 1, 0, KUI_SOURCE_PERSON, 0) == 0);
    step(app);
    CHECK(a.chosen == 1 && strcmp(a.list.items[a.chosen].name, "Alan Turing") == 0);
    picture(app, "list", GOLDEN_LIST);

    /* the person's light theme */
    struct kui_choices light = *kui_get_choices(NULL);
    light.dark = false;
    CHECK(kui_app_follow(app, &light, light_theme) >= 0);
    picture(app, "list-light", GOLDEN_LIST_LIGHT);
    struct kui_choices dark = *kui_get_choices(NULL);
    dark.dark = true;
    CHECK(kui_app_follow(app, &dark, NULL) >= 0);
    step(app);

    /* Ctrl+N opens the dialog; Save waits for a name */
    key(app, 'n', KUI_MOD_CTRL);
    CHECK(a.dialog == DLG_EDIT && a.editing == -1);
    CHECK(act(app, dialog_part(&a, "buttons", "yes"), KUI_SOURCE_PERSON) == -EPERM);
    CHECK(type(app, dialog_part(&a, "name", "box"), "Edsger Dijkstra", KUI_SOURCE_PERSON) == 0);
    CHECK(type(app, dialog_part(&a, "email", "box"), "not an address", KUI_SOURCE_PERSON) == 0);
    CHECK(act(app, dialog_part(&a, "buttons", "yes"), KUI_SOURCE_PERSON) == 0);
    CHECK(a.dialog == DLG_EDIT && strstr(a.problem, "@") != NULL);
    step(app);
    picture(app, "dialog", GOLDEN_DIALOG);
    CHECK(type(app, dialog_part(&a, "email", "box"), "ewd@example.nl", KUI_SOURCE_PERSON) == 0);
    CHECK(act(app, dialog_part(&a, "buttons", "yes"), KUI_SOURCE_PERSON) == 0);
    CHECK(a.dialog == DLG_NONE && a.list.count == 4 && a.chosen == 2);
    CHECK(strcmp(a.status, "Added Edsger Dijkstra") == 0);
    CHECK(settle(app) && !a.saving && !a.save_failed);
    CHECK(file_is("kovalen-contacts 1\n"
                  "Ada Lovelace\t+44 20 7946 0000\tada@example.org\n"
                  "Alan Turing\t+44 161 496 0000\t\n"
                  "Edsger Dijkstra\t\tewd@example.nl\n"
                  "Grace Hopper\t\tgrace@example.com\n"));

    /* Escape closes a dialog without a change */
    key(app, 'n', KUI_MOD_CTRL);
    CHECK(a.dialog == DLG_EDIT);
    key(app, KUI_KEY_ESCAPE, 0);
    CHECK(a.dialog == DLG_NONE && a.list.count == 4);

    /* finding */
    CHECK(type(app, PART("contacts", "bar", "find"), "GRA", KUI_SOURCE_PERSON) == 0);
    CHECK(a.shown_count == 1 && a.chosen == -1);
    CHECK(kui_act_choose(ui, list, KUI_WHAT_PRESS, 0, 0, KUI_SOURCE_PERSON, 0) == 0);
    step(app);
    CHECK(a.chosen == 3);
    CHECK(type(app, PART("contacts", "bar", "find"), "nobody", KUI_SOURCE_PERSON) == 0);
    CHECK(a.shown_count == 0 && a.chosen == -1);
    CHECK(type(app, PART("contacts", "bar", "find"), "", KUI_SOURCE_PERSON) == 0);
    CHECK(a.shown_count == 4);

    /* an agent: may choose and change, and the status bar says so */
    CHECK(kui_act_choose(ui, list, KUI_WHAT_ACTIVATE, 0, 0, KUI_SOURCE_AGENT, 1) == 0);
    step(app);
    CHECK(a.dialog == DLG_EDIT && a.editing == 0);
    CHECK(type(app, dialog_part(&a, "phone", "box"), "+44 20 7946 0001", KUI_SOURCE_AGENT) == 0);
    CHECK(act(app, dialog_part(&a, "buttons", "yes"), KUI_SOURCE_AGENT) == 0);
    CHECK(a.dialog == DLG_NONE && strcmp(a.list.items[0].phone, "+44 20 7946 0001") == 0);
    CHECK(strcmp(a.status, "Changed Ada Lovelace (by an agent)") == 0);
    CHECK(settle(app));
    /* ... but never delete: the button, the Del key's command and the
     * dialog's Delete are the person's */
    kui_id del = PART("contacts", "body", "card", "actions", "delete");
    CHECK(act(app, del, KUI_SOURCE_AGENT) == -EACCES);
    CHECK(strstr(kui_refusal(ui), "person") != NULL);
    CHECK(act(app, PART("contacts", "delete-chosen"), KUI_SOURCE_AGENT) == -EACCES);
    CHECK(a.dialog == DLG_NONE && a.list.count == 4);
    CHECK(act(app, del, KUI_SOURCE_PERSON) == 0 && a.dialog == DLG_DELETE);
    /* behind the dialog, a choice changes nothing: Delete stays on Ada */
    kui_act_choose(ui, list, KUI_WHAT_PRESS, 2, 0, KUI_SOURCE_AGENT, 1);
    step(app);
    CHECK(a.chosen == 0);
    CHECK(act(app, dialog_part(&a, "buttons", "yes"), KUI_SOURCE_AGENT) == -EACCES);
    CHECK(a.dialog == DLG_DELETE && a.list.count == 4);
    CHECK(act(app, dialog_part(&a, "buttons", "cancel"), KUI_SOURCE_PERSON) == 0);
    CHECK(a.dialog == DLG_NONE);

    /* the person deletes, with the Del key */
    key(app, KUI_KEY_DELETE, 0);
    CHECK(a.dialog == DLG_DELETE);
    CHECK(act(app, dialog_part(&a, "buttons", "yes"), KUI_SOURCE_PERSON) == 0);
    CHECK(a.dialog == DLG_NONE && a.list.count == 3 && a.chosen == -1);
    CHECK(strcmp(a.status, "Deleted Ada Lovelace") == 0);
    CHECK(settle(app));
    CHECK(file_is("kovalen-contacts 1\n"
                  "Alan Turing\t+44 161 496 0000\t\n"
                  "Edsger Dijkstra\t\tewd@example.nl\n"
                  "Grace Hopper\t\tgrace@example.com\n"));

    /* the window's X quits when nothing is waiting to be saved */
    kui_app_close(app);
    step(app);
    int code = -1;
    CHECK(kui_app_done(app, &code) && code == 0);
    close_window(app, &a);

    /* opened again, it reads what was saved */
    app = open_window(&a);
    if (app == NULL)
        return;
    CHECK(a.phase == PHASE_READY && a.list.count == 3);
    close_window(app, &a);
}

/* A file Contacts can't read is shown as such and never saved over. */
static void test_broken(void)
{
    static const char broken[] = "kovalen-contacts 1\nZed\t\t\nAda\t\t\n";
    static struct contacts_app a;
    CHECK(put_file(broken));
    kui_app *app = open_window(&a);
    if (app == NULL)
        return;
    CHECK(a.phase == PHASE_BROKEN && strstr(a.broken, "Line 3") != NULL);
    CHECK(act(app, PART("contacts", "bar", "new"), KUI_SOURCE_PERSON) == -EPERM);
    key(app, 'n', KUI_MOD_CTRL);
    CHECK(a.dialog == DLG_NONE);
    CHECK(settle(app) && file_is(broken));
    close_window(app, &a);

    /* a file over the limit: refused whole, left as it is */
    {
        FILE *f = fopen(file, "wb");
        CHECK(f != NULL);
        if (f != NULL) {
            CHECK(fputs("kovalen-contacts 1\n", f) >= 0);
            CHECK(fseek(f, CONTACTS_FILE_MAX, SEEK_SET) == 0 && fputc('\n', f) == '\n');
            fclose(f);
        }
        app = open_window(&a);
        if (app == NULL)
            return;
        CHECK(a.phase == PHASE_BROKEN && strstr(a.broken, "bigger") != NULL);
        close_window(app, &a);
    }

    /* no file yet: an empty list, saved at the first change */
    remove(file);
    app = open_window(&a);
    if (app == NULL)
        return;
    CHECK(a.phase == PHASE_READY && a.list.count == 0);
    picture(app, "empty", GOLDEN_EMPTY);
    key(app, 'n', KUI_MOD_CTRL);
    CHECK(type(app, dialog_part(&a, "name", "box"), "Ada", KUI_SOURCE_PERSON) == 0);
    /* Enter in a box keeps the draft, as Save does */
    struct kui_event enter = { .size = sizeof enter, .kind = KUI_EV_KEY_DOWN,
                               .key = KUI_KEY_ENTER, .time_ms = now };
    kui_app_event(app, &enter);
    step(app);
    CHECK(a.dialog == DLG_NONE && a.list.count == 1);
    CHECK(settle(app) && file_is("kovalen-contacts 1\nAda\t\t\n"));
    close_window(app, &a);
}

int contacts_selftest(const struct kui_theme *light, contacts_picture_fn picture,
                      const char *folder)
{
    failures = checks = 0;
    picture_fn = picture;
    light_theme = light;
    if (snprintf(file, sizeof file, "%s/contacts-selftest.list", folder) >= (int)sizeof file) {
        printf("contacts selftest FAILED: the folder's name is too long\n");
        return 1;
    }
    test_model();
    test_window();
    test_broken();
    remove(file);
    printf("contacts selftest: %d checks, %d failed\n", checks, failures);
    return failures;
}

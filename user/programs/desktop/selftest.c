/*
 * selftest.c - `desktop --selftest places` and `desktop --selftest jobs`
 * (also part of the whole `desktop --selftest`, icons.c): the icons'
 * places (places.c, K260) and the copy queue (jobs.c, K261), without a
 * screen, in the self-test's folder of /tmp.
 *
 *   places   the grid sorted with nothing saved; saved places taken
 *            first and the rest around them; two names saved on one
 *            cell; a cell off a smaller grid (placed elsewhere, its
 *            saved place kept); more icons than cells ("N more" in the
 *            last cell); moving one icon and several, onto a taken cell
 *            and off the grid; closing the gaps; and desktop.conf
 *            written and read back - odd names, only new names saved
 *            when asked, names gone pruned, a rename, forgetting, the
 *            limit of PLACES_MAX entries, damaged entries.
 *   jobs     six one-file copies: four run at once, the fifth and sixth
 *            wait; the sixth called off while waiting (it never starts,
 *            is handed back first); the second called off while running
 *            (nothing copied); the fifth starting only after one ended;
 *            each handed back once; then a copy under a taken name
 *            ("x (2)") and a move.
 *   micpill  (in the whole self-test) the microphone pill's memory: a
 *            recording seen once - even one the kernel lists only as
 *            just ended - stays shown for HOLD_MS, in the past tense,
 *            then goes; a new look replaces it.
 */
#include "desktop.h"
#include "transfer/client.h"
#include "transfer/batch.h"

#define CHECK SELFTEST_CHECK

/* ----------------------------------------------------------- the places -- */

static bool at(const struct icon_cell *c, int column, int row)
{
    return c->column == column && c->row == row;
}

/* places_arrange: sorted, saved, collisions, off the grid, too many. */
static void arrange_rules(void)
{
    struct place_want want[8];
    struct icon_cell cells[8];
    bool more;
    memset(want, 0, sizeof want);

    /* Nothing saved: column by column, in name order (3 x 4 cells). */
    size_t shown = places_arrange(want, 5, 3, 4, cells, &more);
    CHECK(shown == 5 && !more, "five shown: %lu", (unsigned long)shown);
    CHECK(at(&cells[0], 0, 0) && at(&cells[3], 0, 3) && at(&cells[4], 1, 0),
          "sorted down the first column, then the next: (%d,%d) (%d,%d) (%d,%d)",
          cells[0].column, cells[0].row, cells[3].column, cells[3].row, cells[4].column,
          cells[4].row);

    /* Saved places first, the rest in the free cells around them. */
    want[0] = (struct place_want){ .saved = true, .column = 2, .row = 3 };
    want[3] = (struct place_want){ .saved = true, .column = 0, .row = 1 };
    places_arrange(want, 5, 3, 4, cells, &more);
    CHECK(at(&cells[0], 2, 3) && at(&cells[3], 0, 1), "the saved ones where they were saved");
    CHECK(at(&cells[1], 0, 0) && at(&cells[2], 0, 2) && at(&cells[4], 0, 3),
          "the others around them, in order: (%d,%d) (%d,%d) (%d,%d)", cells[1].column,
          cells[1].row, cells[2].column, cells[2].row, cells[4].column, cells[4].row);

    /* Two names saved on one cell: the first in name order keeps it. */
    memset(want, 0, sizeof want);
    want[1] = (struct place_want){ .saved = true, .column = 1, .row = 1 };
    want[2] = (struct place_want){ .saved = true, .column = 1, .row = 1 };
    places_arrange(want, 3, 3, 4, cells, &more);
    CHECK(at(&cells[1], 1, 1), "the first keeps the cell");
    CHECK(at(&cells[0], 0, 0) && at(&cells[2], 0, 1), "the other takes a free one: (%d,%d)",
          cells[2].column, cells[2].row);

    /* A cell off a smaller grid (a smaller screen): placed elsewhere; the
     * same want on the big grid puts it back. */
    memset(want, 0, sizeof want);
    want[0] = (struct place_want){ .saved = true, .column = 5, .row = 0 };
    places_arrange(want, 2, 3, 4, cells, &more);
    CHECK(at(&cells[0], 0, 0) && at(&cells[1], 0, 1), "off the grid: the first free cell");
    places_arrange(want, 2, 8, 4, cells, &more);
    CHECK(at(&cells[0], 5, 0) && at(&cells[1], 0, 0), "a big enough grid: back in its cell");

    /* More icons than cells (3 x 2): the last cell says "N more", the
     * last ones in name order are not shown - also when one was saved on
     * the "more" cell. */
    memset(want, 0, sizeof want);
    want[1] = (struct place_want){ .saved = true, .column = 2, .row = 1 };
    shown = places_arrange(want, 8, 3, 2, cells, &more);
    CHECK(more && shown == 5, "eight in six cells: five shown and \"more\" (%lu)",
          (unsigned long)shown);
    bool last_free = true;
    for (int i = 0; i < 8; i++)
        last_free &= !at(&cells[i], 2, 1);
    CHECK(last_free, "nothing in the \"more\" cell");
    CHECK(at(&cells[1], 0, 1) && at(&cells[4], 2, 0) && cells[5].column < 0 &&
          cells[7].column < 0, "the one saved there shown elsewhere (%d,%d), the last "
          "ones not", cells[1].column, cells[1].row);
    shown = places_arrange(want, 6, 3, 2, cells, &more);
    CHECK(!more && shown == 6, "six in six cells: all of them");
}

/* places_move. */
static void move_rules(void)
{
    /* 4 x 3 cells; icons at (0,0) (0,1) (0,2). */
    struct icon_cell start[3] = { { .column = 0, .row = 0 }, { .column = 0, .row = 1 },
                                  { .column = 0, .row = 2 } }, cells[3];
    bool moving[3] = { true, true, false };
    memcpy(cells, start, sizeof cells);
    CHECK(places_move(cells, 3, moving, 0, 2, 0, 4, 3, false), "moved");
    CHECK(at(&cells[0], 2, 0) && at(&cells[1], 2, 1) && at(&cells[2], 0, 2),
          "two moved together two columns right, the third stayed");

    /* One dropped on a taken cell: the nearest free one. */
    memcpy(cells, start, sizeof cells);
    bool one[3] = { true, false, false };
    places_move(cells, 3, one, 0, 0, 2, 4, 3, false);
    CHECK(at(&cells[0], 1, 2) && at(&cells[2], 0, 2),
          "onto a taken cell: the nearest free one (%d,%d)", cells[0].column, cells[0].row);

    /* Several, some pushed off the grid: snapped back onto it. */
    memcpy(cells, start, sizeof cells);
    bool all3[3] = { true, true, true };
    places_move(cells, 3, all3, 2, 3, 1, 4, 3, false);
    bool distinct = !at(&cells[0], cells[1].column, cells[1].row) &&
                    !at(&cells[1], cells[2].column, cells[2].row) &&
                    !at(&cells[0], cells[2].column, cells[2].row);
    bool on = true;
    for (int i = 0; i < 3; i++)
        on &= cells[i].column >= 0 && cells[i].column < 4 && cells[i].row >= 0 &&
              cells[i].row < 3;
    CHECK(at(&cells[2], 3, 2) && on && distinct,
          "the pressed one exactly there, the others on the grid, no two in one cell: "
          "(%d,%d) (%d,%d) (%d,%d)", cells[0].column, cells[0].row, cells[1].column,
          cells[1].row, cells[2].column, cells[2].row);

    /* Never onto the "more" cell. */
    memcpy(cells, start, sizeof cells);
    places_move(cells, 3, one, 0, 3, 2, 4, 3, true);
    CHECK(!at(&cells[0], 3, 2), "not onto \"N more\": (%d,%d)", cells[0].column,
          cells[0].row);

    /* No offset: nothing to do. */
    memcpy(cells, start, sizeof cells);
    CHECK(!places_move(cells, 3, one, 0, 0, 0, 4, 3, false), "no offset: not moved");

}

/* Does `path`'s text contain `part`? */
static bool file_says(const char *path, const char *part)
{
    int h = file_open(path, FILE_READ);
    if (h < 0)
        return false;
    static char text[SETTINGS_FILE_MAX + 1];
    long n = file_read(h, text, SETTINGS_FILE_MAX);
    handle_close(h);
    if (n < 0)
        return false;
    text[n] = '\0';
    return strstr(text, part) != NULL;
}

/* The saved places in a desktop.conf of the self-test's own (in `root`). */
static void settings_round_trip(const char *root)
{
    char path[FILE_PATH_MAX];
    snprintf(path, sizeof path, "%s/desktop.conf", root);
    char long_name[201];
    memset(long_name, 'q', 200);
    long_name[200] = '\0';
    const char *names[] = { "a.txt", "Folder", "odd \"name\", with, commas = [and] \\", long_name };
    struct icon_cell cells[4] = { { .column = 3, .row = 1 }, { .column = 0, .row = 0 },
                                  { .column = 7, .row = 2 }, { .column = 1, .row = 4 } };

    struct settings *s = settings_open_in(root, "desktop");
    CHECK(s != NULL, "opened the settings in %s", root);
    CHECK(places_store(s, names, cells, 4, true) == 0, "saved");
    settings_close(s);
    CHECK(file_says(path, "[icons]") && file_says(path, "\"3,1,a.txt\""),
          "written to %s", path);

    s = settings_open_in(root, "desktop");
    int32_t column, row;
    bool all_back = true;
    for (int i = 0; i < 4; i++)
        all_back &= places_get(s, names[i], &column, &row) && column == cells[i].column &&
                    row == cells[i].row;
    CHECK(all_back, "every place read back, odd and 200-byte names too");
    CHECK(!places_get(s, "b.txt", &column, &row), "no place for a name never saved");
    CHECK(places_count(s) == 4, "four entries: %lu", (unsigned long)places_count(s));

    /* Only new names (a screen change, new icons): the old entries stay. */
    const char *more_names[] = { "a.txt", "new.txt" };
    struct icon_cell moved[2] = { { .column = 0, .row = 3 }, { .column = 2, .row = 2 } };
    places_store(s, more_names, moved, 2, false);
    CHECK(places_get(s, "a.txt", &column, &row) && column == 3 && row == 1,
          "a saved place is not overwritten: (%d,%d)", (int)column, (int)row);
    CHECK(places_get(s, "new.txt", &column, &row) && column == 2 && row == 2,
          "a new name is saved");
    CHECK(places_get(s, "Folder", &column, &row), "names not given are kept");

    /* All (the person moved something): written again, names gone pruned. */
    places_store(s, more_names, moved, 2, true);
    CHECK(places_get(s, "a.txt", &column, &row) && column == 0 && row == 3,
          "moved: the new place saved");
    CHECK(!places_get(s, "Folder", &column, &row) && places_count(s) == 2,
          "names gone are forgotten: %lu left", (unsigned long)places_count(s));

    /* Not shown (no room): its entry stays as it is. */
    struct icon_cell hidden[2] = { { .column = -1, .row = -1 }, { .column = 2, .row = 2 } };
    places_store(s, more_names, hidden, 2, true);
    CHECK(places_get(s, "a.txt", &column, &row) && column == 0 && row == 3,
          "a hidden icon keeps its saved place");

    /* A rename keeps the place. */
    places_rename(s, "a.txt", "renamed.txt");
    CHECK(places_get(s, "renamed.txt", &column, &row) && column == 0 && row == 3 &&
          !places_get(s, "a.txt", &column, &row), "renamed: the place goes with the name");

    /* A damaged entry is ignored, and pruned at the next arranging. */
    settings_set_string(s, "icons", "p0000000000000000", "x,y,broken");
    CHECK(!places_get(s, "broken", &column, &row), "a damaged entry: no place");
    const char *renamed[] = { "renamed.txt", "new.txt" };
    places_store(s, renamed, moved, 2, true);
    CHECK(places_count(s) == 2, "the damaged entry pruned: %lu",
          (unsigned long)places_count(s));

    /* Sort by name: everything forgotten, also in the file. */
    CHECK(places_forget(s) == 0 && places_count(s) == 0, "forgotten");
    settings_close(s);
    s = settings_open_in(root, "desktop");
    CHECK(places_count(s) == 0 && !file_says(path, "renamed.txt"), "forgotten in the file too");

    /* The limit: 400 icons, at most PLACES_MAX (300) saved, and the file
     * still well within what the settings library reads. */
    enum { MANY = 400 };
    static char many_names[MANY][24];
    static const char *many[MANY];
    static struct icon_cell many_cells[MANY];
    for (int i = 0; i < MANY; i++) {
        snprintf(many_names[i], sizeof many_names[i], "file number %03d.txt", i);
        many[i] = many_names[i];
        many_cells[i].column = (int16_t)(i / 20);
        many_cells[i].row = (int16_t)(i % 20);
    }
    CHECK(places_store(s, many, many_cells, MANY, true) == 0, "400 stored (as many as fit)");
    size_t count = places_count(s);
    CHECK(count == 300, "300 saved: %lu", (unsigned long)count);
    struct file_info info;
    CHECK(file_stat(path, &info) == 0 && info.size < 32 * 1024, "the file is %llu bytes",
          (unsigned long long)info.size);
    settings_close(s);
    s = settings_open_in(root, "desktop");
    CHECK(places_count(s) == 300 && settings_problem_count(s) == 0,
          "read back whole: %lu entries, %lu problems", (unsigned long)places_count(s),
          (unsigned long)settings_problem_count(s));
    settings_close(s);
    CHECK(places_store(NULL, many, many_cells, 1, true) < 0 && !places_get(NULL, "x", &column,
                                                                          &row),
          "no settings: nothing saved, nothing read");
    file_delete(path);
}

/* K1023: free places ("@X,Y,NAME") beside cells, written and read back;
 * a rename keeps a free place; a cell store over a free one replaces it. */
static void free_round_trip(const char *root)
{
    char path[FILE_PATH_MAX];
    snprintf(path, sizeof path, "%s/desktop.conf", root);
    const char *names[] = { "free.txt", "cell.txt", "far.txt" };
    struct icon_cell cells[3] = {
        { .column = 3, .row = 2, .free = true, .x = 333, .y = 211 },
        { .column = 1, .row = 4 },
        { .column = 0, .row = 0, .free = true, .x = 99999, .y = 5 },    /* can't be read back */
    };
    struct settings *s = settings_open_in(root, "desktop");
    CHECK(s != NULL && places_store(s, names, cells, 3, true) == 0, "free places saved");
    settings_close(s);
    CHECK(file_says(path, "\"@333,211,free.txt\"") && file_says(path, "\"1,4,cell.txt\""),
          "written as @X,Y and as a cell");
    s = settings_open_in(root, "desktop");
    struct place_want w;
    places_want(s, "free.txt", &w);
    CHECK(w.saved && w.free && w.x == 333 && w.y == 211, "a free place read back");
    int32_t column, row;
    CHECK(!places_get(s, "free.txt", &column, &row), "a free place is not a cell");
    places_want(s, "cell.txt", &w);
    CHECK(w.saved && !w.free && w.column == 1 && w.row == 4, "a cell read back");
    places_want(s, "far.txt", &w);
    CHECK(!w.saved, "a place too far to read back is not saved");
    places_rename(s, "free.txt", "moved.txt");
    places_want(s, "moved.txt", &w);
    CHECK(w.saved && w.free && w.x == 333 && w.y == 211, "renamed: the free place goes with it");
    struct icon_cell snapped[1] = { { .column = 2, .row = 2 } };
    const char *one[] = { "moved.txt" };
    places_store(s, one, snapped, 1, true);
    places_want(s, "moved.txt", &w);
    CHECK(w.saved && !w.free && w.column == 2 && w.row == 2, "snapped: saved as a cell");
    places_forget(s);
    settings_close(s);
    file_delete(path);
}

/* ------------------------------------------------- the microphone pill -- */

void micpill_selftest(void)
{
    struct audio_capture_entry shown[AUDIO_CAPTURE_LIST_MAX], now[2];
    memset(now, 0, sizeof now);
    uint64_t hold = 0;
    size_t count = micpill_hold(shown, 0, &hold, now, 0, 1000);
    CHECK(count == 0, "nobody recorded: nothing shown (%lu)", (unsigned long)count);
    /* A program that opened, read and closed between two looks: the
     * kernel lists it as just ended (streams 0). */
    now[0].pid = 77;
    now[0].streams = 0;
    strlcpy(now[0].name, "quick", sizeof now[0].name);
    count = micpill_hold(shown, count, &hold, now, 1, 2000);
    CHECK(count == 1 && shown[0].pid == 77, "a recording that already ended is shown");
    count = micpill_hold(shown, count, &hold, now, 0, 3000);
    CHECK(count == 1 && shown[0].pid == 77, "and still a second later, with nobody listed");
    count = micpill_hold(shown, count, &hold, now, 0, 5000);
    CHECK(count == 0, "gone %d ms after the last look that found it", 3000);
    /* Recording now, then nobody: the pill stays, in the past tense. */
    now[0].streams = 1;
    count = micpill_hold(shown, count, &hold, now, 1, 6000);
    CHECK(count == 1 && shown[0].streams == 1, "recording now");
    count = micpill_hold(shown, count, &hold, now, 0, 7000);
    CHECK(count == 1 && shown[0].streams == 0, "ended: still shown, as ended");
    /* A new look with others replaces what was held. */
    now[1].pid = 78;
    now[1].streams = 2;
    count = micpill_hold(shown, count, &hold, &now[1], 1, 7500);
    CHECK(count == 1 && shown[0].pid == 78, "a new look replaces what was held");
}

/* K539 final review: a drag reaches only windows of the source's own
 * account - never a root window from a person's program. */
static void drag_rules(void)
{
    CHECK(wm_drag_may_see(1000, 1000), "the same account sees its drag");
    CHECK(!wm_drag_may_see(1000, 0), "a root window never sees a person's drag");
    CHECK(!wm_drag_may_see(0, 1000), "a person's window never sees root's");
    CHECK(!wm_drag_may_see(1000, 1001), "nor another person's");
    CHECK(wm_drag_may_see(0, 0), "root to root");
}

/* K1028: Auto arrange's reorder (places_reorder). */
static bool order_is(const size_t *out, const char *want)
{
    for (size_t i = 0; want[i] != '\0'; i++)
        if (out[i] != (size_t)(want[i] - '0'))
            return false;
    return true;
}

static void reorder_rules(void)
{
    size_t out[8];
    bool none[8] = { false }, two[8] = { false };
    CHECK(places_reorder(6, none, 0, 3, out) && order_is(out, "123045"),
          "forward: the first takes place 3, the ones between shift back");
    CHECK(places_reorder(6, none, 5, 1, out) && order_is(out, "051234"),
          "backward: the last takes place 1, the rest shift on");
    CHECK(!places_reorder(6, none, 2, 2, out) && order_is(out, "012345"), "onto itself: no change");
    CHECK(places_reorder(6, none, 0, 99, out) && order_is(out, "123450"), "past the end: the end");
    CHECK(places_reorder(6, none, 4, -7, out) && order_is(out, "401235"),
          "before the start: first");
    two[1] = two[4] = true;             /* 1 and 4 selected, 4 pressed     */
    CHECK(places_reorder(6, two, 4, 3, out) && order_is(out, "021435"),
          "a block of two in its order, the pressed one at place 3");
    CHECK(places_reorder(6, two, 4, 0, out) && order_is(out, "140235"),
          "the block at the start: the pressed one as near as it goes");
    CHECK(places_reorder(6, two, 1, 5, out) && order_is(out, "023514"), "the block at the end");
    CHECK(!places_reorder(0, none, 0, 0, out) && !places_reorder(3, none, 3, 0, out),
          "nothing, or a pressed one out of range: no change");
    CHECK(!places_reorder(1, none, 0, 0, out) && out[0] == 0, "one icon: stays");
}

void places_selftest(const char *root)
{
    drag_rules();
    arrange_rules();
    move_rules();
    reorder_rules();
    settings_round_trip(root);
    free_round_trip(root);
}

/* ------------------------------------------------------------- the jobs -- */

static void make_file(const char *path, const char *text)
{
    int h = file_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
    CHECK(h >= 0, "made %s", path);
    if (h >= 0) {
        file_write(h, text, strlen(text));
        handle_close(h);
    }
}

static bool there(const char *dir, const char *name)
{
    char path[FILE_PATH_MAX];
    struct file_info info;
    return path_join(dir, name, path) == 0 && file_lstat(path, &info) == 0;
}

/* Hand back finished jobs until none is left (at most 20 s): each one's
 * id, start and end order, started and cancelled, in the order handed
 * back, freed. How many. */
struct handed {
    uint32_t id;
    unsigned start_order, end_order, items, waiting;
    bool     started, cancelled;
    uint64_t tx_job;
    char     why[REPORT_LINE_MAX];      /* its report's first line        */
};

static size_t hand_back(struct handed *out, size_t max)
{
    size_t n = 0;
    for (int waited = 0; jobs_busy() && waited < 20000; waited += 10) {
        struct desk_job *j;
        while ((j = jobs_poll()) != NULL) {
            if (n < max)
                out[n] = (struct handed){ j->id, j->start_order, j->end_order, j->report.items,
                                          j->waiting, j->started, j->report.cancelled,
                                          j->tx_job, "" };
            if (n < max)
                strlcpy(out[n].why, j->report.lines[0], sizeof out[n].why);
            if (j->report.lines[0][0] != '\0')   /* (the checks' words aren't printed) */
                printf("desktop selftest: job %u: %s\n", j->id, j->report.lines[0]);
            n++;
            jobs_free(j);
        }
        if (jobs_busy())
            sleep_ms(10);
    }
    return n;
}

static const struct handed *find(const struct handed *h, size_t n, uint32_t id)
{
    for (size_t i = 0; i < n; i++)
        if (h[i].id == id)
            return &h[i];
    return NULL;
}

/* A transferk of the test's own (TR4): its journals and Trash in the
 * test's folder, published as `name`. Its pid, or a negative errno. */
static int64_t start_transferk(const char *root, const char *name)
{
    char config[FILE_PATH_MAX], trash[FILE_PATH_MAX];
    path_join(root, "transferk", config);
    path_join(root, "tk-trash", trash);
    const char *argv[] = { "/bin/transferk", "--test-port", name, "--config", config,
                           "--trash", trash };
    int64_t pid = spawn("/bin/transferk", argv, 7);
    if (pid <= 0)
        return pid;
    for (uint64_t until = uptime_ms() + 5000;;) {
        struct tc_client c;
        int err = tc_connect_name(&c, name);
        if (err == 0) {
            tc_close(&c);
            return pid;
        }
        if (uptime_ms() >= until) {
            (void)kill(pid);
            int code;
            (void)wait_child(pid, &code);
            return err;
        }
        sleep_ms(10);
    }
}

static void stop_transferk(int64_t pid)
{
    jobs_use_service(NULL);
    if (pid <= 0)
        return;
    (void)kill(pid);
    int code;
    (void)wait_child(pid, &code);
}

static void jobs_checks(const char *root, const char *service);

void jobs_selftest(const char *root)
{
    char name[48];
    snprintf(name, sizeof name, "desktop-selftest-%lld", (long long)getpid());
    int64_t pid = start_transferk(root, name);
    CHECK(pid > 0, "a transferk for the jobs: %s", pid > 0 ? "ok" : error_name((int)pid));
    if (pid <= 0)
        return;
    jobs_use_service(name);
    jobs_checks(root, name);
    stop_transferk(pid);
    /* "Show Transfers": the person's programs may ask, an agent may not
     * (TR4 review); a malformed one is ignored. */
    struct wm_transfer_connect show = { .header = { .type = WM_TRANSFER_SHOW } };
    CHECK(transfers_show_allowed(0, &show, sizeof show), "Show Transfers from a program");
    CHECK(!transfers_show_allowed(3, &show, sizeof show), "Show Transfers from an agent: no");
    CHECK(!transfers_show_allowed(0, &show, sizeof show - 4), "a short Show Transfers: no");
    show.reserved[1] = 1;
    CHECK(!transfers_show_allowed(0, &show, sizeof show), "reserved set: no");
}

static void jobs_checks(const char *root, const char *service)
{
    char src[FILE_PATH_MAX], dest[FILE_PATH_MAX], file[6][FILE_PATH_MAX];
    path_join(root, "jobs-from", src);
    path_join(root, "jobs-to", dest);
    CHECK(dir_create(src) == 0 && dir_create(dest) == 0, "made %s and %s", src, dest);
    for (int i = 0; i < 6; i++) {
        char name[16];
        snprintf(name, sizeof name, "f%d.txt", i + 1);
        path_join(src, name, file[i]);
        make_file(file[i], "a file to copy\n");
    }

    /* Six copies while the worker is held: one runs, five wait. */
    jobs_hold(true);
    struct desk_job *job[6];
    uint32_t id[6];
    for (int i = 0; i < 6; i++) {
        const char *one[] = { file[i] };
        job[i] = jobs_add(one, 1, dest, false, false, false);
        CHECK(job[i] != NULL, "job %d added", i + 1);
        if (job[i] == NULL) {
            jobs_hold(false);
            return;
        }
        id[i] = job[i]->id;
    }
    CHECK(job[0]->started && !job[1]->started && !job[4]->started && !job[5]->started,
          "the first runs, the others wait");
    CHECK(jobs_waiting_before(job[5]) == 4 && jobs_waiting_before(job[1]) == 0,
          "the sixth is behind four");

    /* The sixth called off while waiting: handed back at once, never run. */
    jobs_cancel(job[5]);
    struct desk_job *first = jobs_poll();
    CHECK(first == job[5] && !first->started && first->report.cancelled,
          "the waiting one cancelled: back first, never started");
    jobs_free(first);
    CHECK(!job[4]->started, "the fifth still waits (one runs)");

    /* The second called off while it waits; then the worker goes. */
    jobs_cancel(job[1]);
    jobs_hold(false);
    struct handed h[8];
    size_t n = hand_back(h, 8);
    CHECK(n == 5 && !jobs_busy(), "the other five handed back, once each: %lu",
          (unsigned long)n);
    const struct handed *second = find(h, n, id[1]), *fifth = find(h, n, id[4]);
    CHECK(second != NULL && second->cancelled && second->items == 0 && !second->started,
          "the waiting one cancelled: never started, nothing copied");
    const struct handed *fourth = find(h, n, id[3]);
    CHECK(fifth != NULL && fourth != NULL && fifth->started &&
          fifth->start_order > fourth->end_order,
          "one at a time: the fifth started after the fourth ended (%u > %u)",
          fifth != NULL ? fifth->start_order : 0, fourth != NULL ? fourth->end_order : 0);
    for (int i = 0; i < 5; i++) {
        const struct handed *x = find(h, n, id[i]);
        if (i != 1)
            CHECK(x != NULL && !x->cancelled && x->items == 1, "job %d copied its file: %s",
                  i + 1, x != NULL ? x->why : "not handed back");
    }
    CHECK(there(dest, "f1.txt") && there(dest, "f3.txt") && there(dest, "f4.txt") &&
          there(dest, "f5.txt"), "the four copies are there");
    CHECK(!there(dest, "f2.txt") && !there(dest, "f6.txt"), "the cancelled ones are not");
    CHECK(there(src, "f1.txt"), "a copy leaves the original");

    /* Deletes: at most TRASH_JOBS_AT_ONCE workers, the rest wait (audit
     * 15, r3 F12: each used to start a thread at once). All called off
     * before they do anything. */
    jobs_hold(true);
    struct desk_job *trash_jobs[5];
    size_t del_started = 0;
    for (int i = 0; i < 5; i++) {
        const char *one[] = { file[0] };
        trash_jobs[i] = jobs_add_trash(one, 1);
        CHECK(trash_jobs[i] != NULL, "delete %d added", i + 1);
    }
    for (int i = 0; i < 5; i++)
        del_started += trash_jobs[i] != NULL && trash_jobs[i]->started;
    CHECK(del_started == TRASH_JOBS_AT_ONCE, "%lu of 5 deletes started, at most %d",
          (unsigned long)del_started, TRASH_JOBS_AT_ONCE);
    for (int i = 0; i < 5; i++)
        jobs_cancel(trash_jobs[i]);
    jobs_hold(false);
    n = hand_back(h, 8);
    CHECK(n == 5 && !jobs_busy(), "the five deletes handed back: %lu", (unsigned long)n);
    for (size_t i = 0; i < n; i++)
        CHECK(h[i].cancelled, "a cancelled delete did nothing");
    CHECK(there(src, "f1.txt"), "nothing was deleted");

    /* A taken name is never overwritten. The person's "ask" (the
     * default): it waits for them in Transfers. */
    const char *again[] = { file[0] };
    jobs_add(again, 1, dest, false, false, false);
    n = hand_back(h, 8);
    CHECK(n == 1 && h[0].waiting == 1 && h[0].items == 0 && !there(dest, "f1 (2).txt"),
          "copied again with \"ask\": waits (%u waiting, %u done: %s)",
          n == 1 ? h[0].waiting : 0, n == 1 ? h[0].items : 0, n == 1 ? h[0].why : "");
    if (n == 1 && h[0].tx_job != 0) {   /* the person cancels it there */
        struct tc_client c;
        struct tx_reply r;
        CHECK(tc_connect_name(&c, service) == 0, "connect to cancel");
        if (c.service >= 0) {
            CHECK(tc_control(&c, TX_CANCEL, h[0].tx_job, &r) == 0, "cancelled: %s", r.text);
            tc_close(&c);
        }
    }
    /* "rename": "f1 (2).txt" at once. */
    jobs_add(again, 1, dest, false, true, false);
    n = hand_back(h, 8);
    CHECK(n == 1 && h[0].items == 1 && there(dest, "f1 (2).txt"),
          "copied again with \"rename\" as \"f1 (2).txt\"");
    /* Into its own folder: "f3 - Copy.txt", whatever the setting. */
    char inside[FILE_PATH_MAX];
    path_join(dest, "f3.txt", inside);
    const char *own[] = { inside };
    jobs_add(own, 1, dest, false, false, false);
    n = hand_back(h, 8);
    CHECK(n == 1 && h[0].items == 1 && there(dest, "f3 - Copy.txt"),
          "a copy into its own folder: \"f3 - Copy.txt\"");
    const char *move[] = { file[5] };
    jobs_add(move, 1, dest, true, false, false);
    n = hand_back(h, 8);
    CHECK(n == 1 && there(dest, "f6.txt") && !there(src, "f6.txt"), "moved");
    /* The box's line comes from transferk: while a folder of many small
     * files copies, the name the job reports is a file (or the folder)
     * transferk works on, never another; and its totals, once whole, are
     * the folder's. Many files, not big ones: the test machine has 256 MB
     * and transferk names an item at most four times a second, so the
     * copy must last; each file costs transferk a journal record. (Watched
     * every 2 ms; how often a name was seen and how long the copy took
     * are printed.) */
    enum { MANY = 1500 };
    char many[FILE_PATH_MAX];
    path_join(src, "many", many);
    CHECK(dir_create(many) == 0, "made %s", many);
    for (int i = 0; i < MANY; i++) {
        char item[24], path[FILE_PATH_MAX];
        snprintf(item, sizeof item, "item-%04d.txt", i);
        path_join(many, item, path);
        int h = file_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
        if (h < 0) {
            CHECK(false, "made %s", path);
            break;
        }
        (void)file_write(h, "12345678", 8);
        handle_close(h);
    }
    const char *manys[] = { many };
    uint64_t began = uptime_ms();
    struct desk_job *bj = jobs_add(manys, 1, dest, false, false, false);
    unsigned seen = 0, wrong = 0, names = 0;
    bool whole = false;
    char name[FILE_NAME_MAX], last[FILE_NAME_MAX] = "", bad[FILE_NAME_MAX] = "";
    for (uint64_t until = began + 60000;
         bj != NULL && !__atomic_load_n(&bj->finished, __ATOMIC_ACQUIRE) && uptime_ms() < until;
         sleep_ms(2)) {
        jobs_current_name(bj, name, sizeof name);
        if (name[0] != '\0') {
            /* "many", or "item-NNNN.txt" with NNNN below MANY */
            bool known = strcmp(name, "many") == 0;
            if (strlen(name) == 13 && strncmp(name, "item-", 5) == 0 &&
                strcmp(name + 9, ".txt") == 0) {
                int number = 0;
                bool digits = true;
                for (int k = 5; k < 9; k++) {
                    digits &= name[k] >= '0' && name[k] <= '9';
                    number = number * 10 + (name[k] - '0');
                }
                known |= digits && number < MANY;
            }
            seen++;
            if (strcmp(name, last) != 0) {
                names++;
                strlcpy(last, name, sizeof last);
            }
            if (!known) {
                wrong++;
                strlcpy(bad, name, sizeof bad);
            }
        }
        if (__atomic_load_n(&bj->counted, __ATOMIC_ACQUIRE))
            whole |= __atomic_load_n(&bj->bytes_total, __ATOMIC_ACQUIRE) == 8ull * MANY &&
                     __atomic_load_n(&bj->items_total, __ATOMIC_ACQUIRE) == MANY + 1;
    }
    printf("desktop selftest: %d files copied in %llu ms; a current name seen %u times (%u "
           "names)\n", MANY, (unsigned long long)(uptime_ms() - began), seen, names);
    CHECK(bj != NULL && seen > 0 && wrong == 0, "the box names what transferk copies "
          "(%u seen, %u wrong: \"%s\")", seen, wrong, bad);
    CHECK(whole, "its totals, once whole: %d items of 8 bytes and the folder", MANY);
    n = hand_back(h, 8);
    CHECK(n == 1 && h[0].items == 1 && there(dest, "many"), "the folder copied");
    /* The box's name when more than a page of files comes before the
     * one copied (K931): the folder is copied again; once the job has
     * listed its files it is paused (so the choices are taken at once,
     * however fast the copy runs - on one CPU it outran them), the 500
     * files from row 200 of those left are sent to the end (Last), and
     * it resumes; once the copy is past them the item worked on has
     * hundreds of rows before it among those left. The box's own lookup
     * (tb_current_name) must name it all the same; with TX_FILTER_LEFT's
     * first page it said nothing. (Paused, the box's job may end as
     * paused: the transferk job is followed here to its end.) */
    {
        char later_dest[FILE_PATH_MAX];
        path_join(root, "jobs-later", later_dest);
        CHECK(dir_create(later_dest) == 0, "made %s", later_dest);
        struct tc_client lc;
        bool connected = tc_connect_name(&lc, service) == 0;
        CHECK(connected, "connect to send files to the end");
        struct desk_job *lj = jobs_add(manys, 1, later_dest, false, false, false);
        uint64_t tx = 0;
        unsigned landed = 0, looked = 0, named = 0;
        uint32_t last_sent = 0;
        bool sent = false, ended = false;
        char unnamed_why[64] = "";
        static uint32_t ids[2 * TX_FILES_PER_CALL];
        for (uint64_t until = uptime_ms() + 60000; connected && lj != NULL && !ended &&
                 uptime_ms() < until;
             sleep_ms(1)) {
            struct tx_job_record *all = NULL, rec;
            memset(&rec, 0, sizeof rec);
            uint32_t count = 0;
            struct tx_reply r;
            bool found = false;
            if (tc_list(&lc, &all, &count, &r) == 0)
                for (uint32_t i = 0; i < count; i++)
                    if (strcmp(all[i].dest, later_dest) == 0 &&
                        (tx == 0 || all[i].job == tx)) {
                        rec = all[i];
                        found = true;
                    }
            free(all);
            if (!found)
                continue;
            tx = rec.job;
            ended = rec.state == TX_FINISHED || rec.state == TX_FAILED ||
                    rec.state == TX_CANCELLED;
            if (!sent) {
                /* Listed yet? (Until then Last is refused, -EAGAIN.) */
                struct tx_files_head head;
                struct tx_file_record *recs = NULL;
                uint32_t next = 0;
                if (tc_files(&lc, tx, 200, TX_FILTER_LEFT, &head, &recs, &next, &r) < 0)
                    continue;
                uint32_t probe = head.count > 0 ? recs[0].item : TJ_NONE;
                free(recs);
                if (probe == TJ_NONE || tc_file_act(&lc, tx, probe, TX_FILE_LAST, &r) < 0)
                    continue;
                sent = true;
                CHECK(tc_control(&lc, TX_PAUSE, tx, &r) == 0, "paused: %s", r.text);
                for (int k = 0; k < 5000; k++) {
                    struct tx_job_record *list = NULL;
                    uint32_t c2 = 0;
                    bool paused = false;
                    if (tc_list(&lc, &list, &c2, &r) == 0)
                        for (uint32_t i = 0; i < c2; i++)
                            paused |= list[i].job == tx && list[i].state == TX_PAUSED;
                    free(list);
                    if (paused)
                        break;
                    sleep_ms(1);
                }
                uint32_t got = 0;
                for (uint32_t from = 200; from < 700 && got < 2 * TX_FILES_PER_CALL;) {
                    if (tc_files(&lc, tx, from, TX_FILTER_LEFT, &head, &recs, &next, &r) < 0)
                        break;
                    for (uint32_t k = 0; k < head.count && from + k < 700 &&
                                         got < 2 * TX_FILES_PER_CALL; k++)
                        ids[got++] = recs[k].item;
                    free(recs);
                    recs = NULL;
                    if (head.count == 0)
                        break;
                    from += head.count;
                }
                for (uint32_t k = 0; k < got; k++)
                    if (tc_file_act(&lc, tx, ids[k], TX_FILE_LAST, &r) == 0) {
                        landed++;
                        if (ids[k] > last_sent)
                            last_sent = ids[k];
                    }
                CHECK(tc_control(&lc, TX_RESUME, tx, &r) == 0, "resumed: %s", r.text);
                continue;
            }
            /* Past the files sent to the end, and they still wait: the
             * item worked on has `landed` rows before it. */
            if (rec.state != TX_RUNNING || rec.current == TJ_NONE || rec.current <= last_sent ||
                landed <= TX_FILES_PER_CALL)
                continue;
            char name[FILE_NAME_MAX];
            tb_current_name(&lc, tx, rec.current, name, sizeof name);
            looked++;
            if (name[0] != '\0')
                named++;
            else
                snprintf(unnamed_why, sizeof unnamed_why, "item %u", rec.current);
        }
        printf("desktop selftest: %u files sent to the end; the item worked on after them "
               "looked up %u times, named %u\n", landed, looked, named);
        CHECK(ended, "the job ended");
        CHECK(landed > TX_FILES_PER_CALL, "more than a page sent to the end (%u)", landed);
        CHECK(looked > 0 && named == looked,
              "the box names the item worked on behind %u files sent to the end (%u of %u; "
              "%s)", landed, named, looked, unnamed_why);
        if (connected)
            tc_close(&lc);
        n = hand_back(h, 8);
        CHECK(n == 1 && there(later_dest, "many"), "copied again");
    }
    /* Delete: a transferk Trash job (the Trash's only writer, TR4
     * review), started at once even while copies wait their turn. */
    jobs_hold(true);
    struct desk_job *c1 = jobs_add(again, 1, dest, false, true, false);
    struct desk_job *c2 = jobs_add(again, 1, dest, false, true, false);
    char moved[FILE_PATH_MAX];
    path_join(dest, "f6.txt", moved);
    const char *gone[] = { moved };
    struct desk_job *del = jobs_add_trash(gone, 1);
    uint32_t del_id = del != NULL ? del->id : 0;
    CHECK(c1 != NULL && c2 != NULL && del != NULL && c1->started && !c2->started &&
          del->started, "Delete starts at once, beside a copy, ahead of a waiting one");
    jobs_hold(false);
    n = hand_back(h, 8);
    char tk_trash[FILE_PATH_MAX], trashed[FILE_PATH_MAX];
    path_join(root, "tk-trash", tk_trash);
    path_join(tk_trash, "files", trashed);
    const struct handed *d = del != NULL ? find(h, n, del_id) : NULL;
    CHECK(n == 3 && d != NULL && d->items == 1, "Delete handed back done (%lu back): %s",
          (unsigned long)n, d != NULL ? d->why : "not handed back");
    CHECK(!there(dest, "f6.txt") && there(trashed, "f6.txt"), "Delete: in transferk's Trash");
    /* Without transferk nothing is done, and the job says so. */
    jobs_use_service("desktop-selftest-nobody");
    const char *none[] = { file[2] };
    jobs_add(none, 1, src, false, true, false);
    n = hand_back(h, 8);
    CHECK(n == 1 && h[0].items == 0 && !there(src, "f3 - Copy.txt"),
          "no transferk: nothing done");
    jobs_use_service(service);
}

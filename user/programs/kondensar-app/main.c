/*
 * main.c - Kondensar's window: start-up, the event loop, and what each
 * button and sheet does (see kzapp.h for the whole picture).
 *
 * THE FLOW OF AN EXTRACTION
 *   Extract... -> "Extract to" (a folder; made if it isn't there)
 *   -> the dry run (a job): nothing written, everything checked
 *   -> "Extract?": what will be written, what is already there (you will
 *      be asked), what is skipped or refused, line by line
 *   -> Extract (a job): the progress sheet with Cancel; a file that is
 *      already there becomes a question (Overwrite, Rename, Skip; "do the
 *      same for every file")
 *   -> what was done, or kz_result's message.
 * "Extract here" (from Files) goes straight from a clean dry run to the
 * extraction, and closes the window when done.
 */
#include "kzapp.h"

#define WINDOW_W        820
#define WINDOW_H        540
#define DOUBLE_CLICK_MS 450
#define STATUS_MS       6000

struct app app;
static uint64_t status_until;

/* -------------------------------------------------------- small helps -- */

static void set_status(const char *text, bool error)
{
    strlcpy(app.status, text, sizeof app.status);
    app.status_error = error;
    status_until = uptime_ms() + STATUS_MS;
}

static void set_title(void)
{
    char title[FILE_NAME_MAX + 16];
    if (app.archive != NULL)
        snprintf(title, sizeof title, "%s - Kondensar", path_last(app.path));
    else
        strlcpy(title, "Kondensar", sizeof title);
    if (app.window != NULL)
        wm_window_set_title(app.window, title);
}

static void sheet_open(enum sheet_kind kind, enum sheet_purpose purpose, const char *title,
                       const char *text)
{
    memset(&app.sheet, 0, sizeof app.sheet);
    app.sheet.kind = kind;
    app.sheet.purpose = purpose;
    strlcpy(app.sheet.title, title, sizeof app.sheet.title);
    strlcpy(app.sheet.text, text != NULL ? text : "", sizeof app.sheet.text);
    app.sheet.default_button = 0;
    app.sheet.cancel_button = -1;
    app.hover.kind = app.pressed.kind = HIT_NONE;
}

static void sheet_buttons(int count, const char *a, const char *b, const char *c, const char *d)
{
    const char *labels[SHEET_BUTTONS] = { a, b, c, d };
    app.sheet.button_count = count;
    for (int i = 0; i < count; i++)
        strlcpy(app.sheet.buttons[i], labels[i], sizeof app.sheet.buttons[i]);
    app.sheet.cancel_button = count - 1;
}

static void message(enum sheet_purpose purpose, const char *title, const char *text)
{
    sheet_open(SHEET_MESSAGE, purpose, title, text);
    sheet_buttons(1, "OK", NULL, NULL, NULL);
}

/* An error from the library: its status as the title, its message. */
static void show_result(enum sheet_purpose purpose, const char *doing, const struct kz_result *r)
{
    char text[sizeof app.sheet.text];
    snprintf(text, sizeof text, "%s: %s.", doing, r->message[0] ? r->message
             : kz_status_name(r->status));
    message(purpose, status_title(r->status), text);
}

/* The archive's own folder, or the home, or "/". */
static void start_folder(char *out, size_t size)
{
    if (app.archive != NULL)
        path_folder(app.path, out, size);
    else
        strlcpy(out, app.home[0] ? app.home : "/", size);
}

/* ------------------------------------------------------------- the jobs -- */

static bool job_begin(struct job *j)
{
    j->wake = app.wake[1];
    memset(&app.view, 0, sizeof app.view);
    app.job = j;
    if (job_start(j) != 0) {
        app.job = NULL;
        job_free(j);
        message(FOR_NOTHING, "Can't start", "The work couldn't be started.");
        return false;
    }
    sheet_open(SHEET_PROGRESS, FOR_NOTHING,
               j->kind == JOB_OPEN ? "Opening" : j->kind == JOB_DRY_RUN ? "Checking"
               : j->kind == JOB_EXTRACT ? "Extracting" : j->kind == JOB_TEST ? "Testing"
               : "Creating", NULL);
    sheet_buttons(1, "Cancel", NULL, NULL, NULL);
    app.sheet.default_button = -1;
    return true;
}

static void close_archive(void)
{
    tree_free(&app.tree);
    free(app.entries);
    app.entries = NULL;
    app.entry_count = 0;
    if (app.archive != NULL)
        kz_close(app.archive);
    app.archive = NULL;
    app.top = 0;
    app.focus = app.anchor = -1;
}

static void open_archive(const char *path)
{
    if (app.job != NULL)
        return;
    struct job *j = job_new(JOB_OPEN);
    if (j == NULL) {
        message(FOR_NOTHING, "Not enough memory", "There isn't enough memory to open it.");
        return;
    }
    strlcpy(j->path, path, sizeof j->path);
    job_begin(j);
}

/* The selection's entries for a job (NULL / 0: all). false: a message
 * was shown. */
static bool selection_for(size_t **indices, size_t *count)
{
    int err = tree_selected_entries(&app.tree, app.entry_count, indices, count);
    if (err == -ENOENT) {
        message(FOR_NOTHING, "Nothing to do", "The selected folders hold nothing.");
        return false;
    }
    if (err < 0) {
        message(FOR_NOTHING, "Not enough memory", "There isn't enough memory for that.");
        return false;
    }
    return true;
}

static size_t *copy_indices(const size_t *list, size_t count)
{
    if (list == NULL || count == 0)
        return NULL;
    size_t *copy = malloc(count * sizeof *copy);
    if (copy != NULL)
        memcpy(copy, list, count * sizeof *copy);
    return copy;
}

/* We made the target folder for an extraction that didn't happen: take
 * it away again (only if it is still empty). */
static void forget_target(void)
{
    if (app.made_target)
        dir_delete(app.target);
    app.made_target = false;
}

static void dry_run(const char *target)
{
    char folder[FILE_PATH_MAX];
    if (!path_absolute(app.home[0] ? app.home : "/", target, folder, sizeof folder)) {
        message(FOR_NOTHING, "Not a folder", "That isn't a folder Kondensar can extract into.");
        return;
    }
    strlcpy(app.target, folder, sizeof app.target);
    app.made_target = false;
    struct file_info info;
    if (file_stat(folder, &info) < 0) {
        int err = dir_create(folder);
        if (err < 0) {
            char text[FILE_PATH_MAX + 120];
            snprintf(text, sizeof text, "The folder %s couldn't be made: %s.", folder,
                     error_name(err));
            message(app.mode == START_EXTRACT_HERE ? FOR_QUIT_AFTER : FOR_NOTHING,
                    "Can't extract there", text);
            return;
        }
        app.made_target = true;
    } else if (info.type != FILE_TYPE_DIR) {
        message(FOR_NOTHING, "Not a folder", "Something that is not a folder has that name.");
        return;
    }
    free(app.pending_indices);
    app.pending_indices = NULL;
    app.pending_count = 0;
    if (app.mode != START_EXTRACT_HERE &&
        !selection_for(&app.pending_indices, &app.pending_count)) {
        forget_target();
        return;
    }
    struct job *j = job_new(JOB_DRY_RUN);
    if (j == NULL) {
        forget_target();
        return;
    }
    j->archive = app.archive;
    strlcpy(j->target, folder, sizeof j->target);
    j->indices = copy_indices(app.pending_indices, app.pending_count);
    j->count = app.pending_count;
    if (app.pending_count > 0 && j->indices == NULL) {
        job_free(j);
        forget_target();
        message(FOR_NOTHING, "Not enough memory", "There isn't enough memory for that.");
        return;
    }
    job_begin(j);
}

static void extract(void)
{
    struct job *j = job_new(JOB_EXTRACT);
    if (j == NULL)
        return;
    j->archive = app.archive;
    strlcpy(j->target, app.target, sizeof j->target);
    j->indices = copy_indices(app.pending_indices, app.pending_count);
    j->count = app.pending_count;
    /* The person saw the refused entries listed: leave them out. */
    j->skip_problems = app.summary.refused > 0;
    job_begin(j);
}

static void test_archive(void)
{
    size_t *indices = NULL, count = 0;
    if (!selection_for(&indices, &count))
        return;
    struct job *j = job_new(JOB_TEST);
    if (j == NULL) {
        free(indices);
        return;
    }
    j->archive = app.archive;
    j->indices = indices;
    j->count = count;
    job_begin(j);
}

/* ---------------------------------------------------------- the create -- */

static bool add_source(const char *typed)
{
    struct create_form *c = &app.create;
    char path[FILE_PATH_MAX];
    char base[FILE_PATH_MAX];
    start_folder(base, sizeof base);
    if (!path_absolute(base, typed, path, sizeof path))
        return false;
    for (size_t i = 0; i < c->count; i++)
        if (strcmp(c->sources[i], path) == 0)
            return true;
    if (c->count == MAX_SOURCES)
        return false;
    strlcpy(c->sources[c->count++], path, FILE_PATH_MAX);
    return true;
}

static void create_open(const char *const *sources, size_t count)
{
    struct create_form *c = &app.create;
    if (c->sources == NULL)
        c->sources = malloc(MAX_SOURCES * sizeof *c->sources);
    if (c->sources == NULL) {
        message(FOR_NOTHING, "Not enough memory", "There isn't enough memory for that.");
        return;
    }
    c->count = 0;
    c->selected = -1;
    c->format = KZ_FORMAT_ZIP;
    c->level = 6;
    c->focus = 0;
    for (size_t i = 0; i < count; i++)
        add_source(sources[i]);
    char suggestion[FILE_PATH_MAX];
    if (count > 0) {
        suggest_archive((const char *const *)sources, count, c->format, suggestion,
                        sizeof suggestion);
    } else {
        char folder[FILE_PATH_MAX];
        start_folder(folder, sizeof folder);
        snprintf(suggestion, sizeof suggestion, "%s/Archive.zip",
                 strcmp(folder, "/") == 0 ? "" : folder);
    }
    field_set(&c->path, suggestion);
    field_set(&c->add, "");
    sheet_open(SHEET_CREATE, FOR_NOTHING, "Create an archive", NULL);
    sheet_buttons(2, "Create", "Cancel", NULL, NULL);
}

static void create_reopen(void)
{
    sheet_open(SHEET_CREATE, FOR_NOTHING, "Create an archive", NULL);
    sheet_buttons(2, "Create", "Cancel", NULL, NULL);
}

static void create_set_format(enum kz_format format)
{
    struct create_form *c = &app.create;
    c->format = format;
    char path[FILE_PATH_MAX];
    if (c->path.length > 0) {
        path_with_format(c->path.text, format, path, sizeof path);
        field_set(&c->path, path);
        c->path.anchor = c->path.cursor;
    }
}

static void create_start(bool replace)
{
    struct create_form *c = &app.create;
    char path[FILE_PATH_MAX], base[FILE_PATH_MAX];
    start_folder(base, sizeof base);
    if (c->count == 0) {
        message(FOR_BACK_TO_CREATE, "Nothing to compress",
                "Add the files and folders that go in first.");
        return;
    }
    if (!path_absolute(base, c->path.text, path, sizeof path) || strcmp(path, "/") == 0) {
        message(FOR_BACK_TO_CREATE, "No archive name", "Type where the archive goes, such as "
                "/home/you/Trip.zip.");
        return;
    }
    if (c->format == KZ_FORMAT_GZIP && c->count != 1) {
        message(FOR_BACK_TO_CREATE, "One file only", "A .gz file holds exactly one file. "
                "Choose zip or tar.gz for several.");
        return;
    }
    struct file_info info;
    if (!replace && file_stat(path, &info) == 0) {
        char text[FILE_PATH_MAX + 80];
        snprintf(text, sizeof text, "%s is already there. Replace it with the new archive?",
                 path);
        sheet_open(SHEET_MESSAGE, FOR_REPLACE, "Replace the archive?", text);
        sheet_buttons(2, "Replace", "Cancel", NULL, NULL);
        app.sheet.danger = true;
        return;
    }
    struct job *j = job_new(JOB_CREATE);
    if (j == NULL)
        return;
    j->sources = malloc(c->count * sizeof *j->sources);
    if (j->sources == NULL) {
        job_free(j);
        message(FOR_BACK_TO_CREATE, "Not enough memory", "There isn't enough memory for that.");
        return;
    }
    memcpy(j->sources, c->sources, c->count * sizeof *j->sources);
    j->source_count = c->count;
    strlcpy(j->path, path, sizeof j->path);
    j->format = c->format;
    j->level = c->level;
    j->replace = replace;
    job_begin(j);
}

/* ------------------------------------------------ when a job has ended -- */

static void install_archive(kz_archive *a, const char *path)
{
    close_archive();
    app.archive = a;
    strlcpy(app.path, path, sizeof app.path);
    app.entries = malloc((kz_entry_count(a) ? kz_entry_count(a) : 1) * sizeof *app.entries);
    if (app.entries == NULL) {
        close_archive();
        message(FOR_NOTHING, "Not enough memory", "There isn't enough memory to show it.");
        return;
    }
    app.entry_count = kz_entry_count(a);
    for (size_t i = 0; i < app.entry_count; i++)
        app.entries[i] = kz_entry_at(a, i);
    if (tree_build(&app.tree, app.entries, app.entry_count) < 0) {
        close_archive();
        message(FOR_NOTHING, "Not enough memory", "There isn't enough memory to show it.");
        return;
    }
    app.focus = app.tree.row_count > 0 ? 0 : -1;
    app.anchor = app.focus;
    set_title();
}

static void ask_extract_to(void)
{
    char folder[FILE_PATH_MAX], stem[FILE_NAME_MAX], suggestion[FILE_PATH_MAX];
    path_folder(app.path, folder, sizeof folder);
    archive_stem(path_last(app.path), stem, sizeof stem);
    snprintf(suggestion, sizeof suggestion, "%s/%s", strcmp(folder, "/") == 0 ? "" : folder,
             stem[0] ? stem : "Extracted");
    size_t selected = tree_selected_count(&app.tree);
    char text[200];
    snprintf(text, sizeof text, "Extract %s into this folder (made if it isn't there). Nothing "
             "is written before you have seen what will be.", selected > 0 ? "the selection"
             : "everything");
    sheet_open(SHEET_PROMPT, FOR_EXTRACT_TO, "Extract to", text);
    sheet_buttons(2, "Continue", "Cancel", NULL, NULL);
    field_set(&app.sheet.field, suggestion);
}

static void after_open(struct job *j)
{
    if (j->status != KZ_OK || j->opened == NULL) {
        show_result(app.mode == START_EXTRACT_HERE || app.mode == START_EXTRACT_TO
                    ? FOR_QUIT_AFTER : FOR_NOTHING, path_last(j->path), &j->result);
        if (app.mode != START_EXTRACT_HERE && app.mode != START_EXTRACT_TO)
            app.mode = START_EMPTY;
        return;
    }
    install_archive(j->opened, j->path);
    j->opened = NULL;
    if (app.archive == NULL)
        return;
    if (app.mode == START_EXTRACT_TO) {
        app.mode = START_OPEN;          /* from now on, an ordinary window */
        ask_extract_to();
    } else if (app.mode == START_EXTRACT_HERE) {
        char target[FILE_PATH_MAX];
        bool make = false;
        extract_here_target(app.path, tree_top_count(&app.tree), path_exists, NULL, target,
                            sizeof target, &make);
        dry_run(target);
    }
}

static void after_dry_run(struct job *j)
{
    summary_free(&app.summary);
    app.summary = j->summary;                       /* take its lines */
    summary_init(&j->summary);
    if (j->status != KZ_OK && j->status != KZ_SKIPPED) {
        forget_target();
        show_result(app.mode == START_EXTRACT_HERE ? FOR_QUIT_AFTER : FOR_NOTHING,
                    "Nothing was extracted", &j->result);
        return;
    }
    const struct summary *s = &app.summary;
    if (app.mode == START_EXTRACT_HERE && summary_has_work(s) && s->refused == 0 &&
        s->skipped == 0 && s->existing == 0) {
        extract();                      /* nothing to ask about */
        return;
    }
    char text[sizeof app.sheet.text];
    summary_text(s, app.target, text, sizeof text);
    sheet_open(SHEET_DRY_RUN, app.mode == START_EXTRACT_HERE ? FOR_QUIT_AFTER : FOR_NOTHING,
               summary_has_work(s) ? "Extract?" : "Nothing to extract", text);
    sheet_buttons(2, "Extract", "Cancel", NULL, NULL);
    app.sheet.button_off[0] = !summary_has_work(s);
    if (!summary_has_work(s))
        app.sheet.default_button = 1;
}

static void after_extract(struct job *j)
{
    bool quit = app.mode == START_EXTRACT_HERE;
    char text[sizeof app.sheet.text], bytes[32];
    format_size(j->result.bytes, bytes, sizeof bytes);
    if (j->status == KZ_OK || j->status == KZ_SKIPPED) {
        app.made_target = false;
        size_t at = (size_t)snprintf(text, sizeof text, "%lu %s (%s) extracted to %s.",
                                     (unsigned long)j->result.files,
                                     j->result.files == 1 ? "file" : "files", bytes, app.target);
        if (j->result.renamed > 0 && at < sizeof text)
            at += (size_t)snprintf(text + at, sizeof text - at, " %lu renamed.",
                                   (unsigned long)j->result.renamed);
        if (j->status == KZ_SKIPPED && at < sizeof text) {
            at += (size_t)snprintf(text + at, sizeof text - at, " %lu left out:",
                                   (unsigned long)j->result.skipped);
            for (size_t i = 0; i < j->summary.line_count && i < 6 && at < sizeof text; i++)
                if (j->summary.lines[i].kind == SUM_SKIPPED ||
                    j->summary.lines[i].kind == SUM_REFUSED)
                    at += (size_t)snprintf(text + at, sizeof text - at, "\n%s",
                                           j->summary.lines[i].text);
        }
        if (quit && j->status == KZ_OK) {
            char title[FILE_NAME_MAX + 16];
            snprintf(title, sizeof title, "Extracted %s", path_last(app.path));
            wm_notify(title, text, "archive");
            app.quit = true;
            return;
        }
        message(quit ? FOR_QUIT_AFTER : FOR_NOTHING,
                j->status == KZ_OK ? "Extracted" : "Extracted, some left out", text);
        return;
    }
    forget_target();
    if (j->status == KZ_ERR_CANCELLED) {
        if (quit) {
            app.quit = true;
            return;
        }
        set_status("Cancelled: nothing half-written was left behind.", false);
        return;
    }
    show_result(quit ? FOR_QUIT_AFTER : FOR_NOTHING, "The extraction stopped", &j->result);
}

static void after_test(struct job *j)
{
    char text[sizeof app.sheet.text], bytes[32];
    format_size(j->result.bytes, bytes, sizeof bytes);
    if (j->status == KZ_OK) {
        snprintf(text, sizeof text, "All %lu %s (%s) read back whole: every checksum agrees.",
                 (unsigned long)j->result.files, j->result.files == 1 ? "file" : "files", bytes);
        message(FOR_NOTHING, "The archive is good", text);
        return;
    }
    if (j->status == KZ_ERR_CANCELLED) {
        set_status("Test cancelled.", false);
        return;
    }
    size_t at = (size_t)snprintf(text, sizeof text, "%s.", j->result.message);
    for (size_t i = 0; i < j->summary.line_count && i < 8 && at < sizeof text; i++)
        at += (size_t)snprintf(text + at, sizeof text - at, "\n%s", j->summary.lines[i].text);
    message(FOR_NOTHING, "The test found a problem", text);
}

static void after_create(struct job *j)
{
    if (j->status == KZ_OK || j->status == KZ_SKIPPED) {
        char text[sizeof app.sheet.text], bytes[32], size[32];
        format_size(j->result.bytes, bytes, sizeof bytes);
        struct file_info info;
        format_size(file_stat(j->path, &info) == 0 ? info.size : 0, size, sizeof size);
        snprintf(text, sizeof text, "%s: %lu %s (%s) packed into %s%s.", j->path,
                 (unsigned long)j->result.files, j->result.files == 1 ? "file" : "files", bytes,
                 size, j->status == KZ_SKIPPED ? "; links and special files were left out" : "");
        if (app.mode == START_COMPRESS) {
            wm_notify("Archive created", text, "archive");
            app.quit = true;
            return;
        }
        set_status(text, false);
        open_archive(j->path);
        return;
    }
    if (j->status == KZ_ERR_CANCELLED) {
        set_status("Cancelled: no archive was left half made.", false);
        create_reopen();
        return;
    }
    show_result(FOR_BACK_TO_CREATE, "The archive wasn't made", &j->result);
}

/* Look at the job: redraw its progress, ask its question, or take its
 * result when it has ended. */
static void poll_job(void)
{
    if (app.job == NULL)
        return;
    char drain[64];
    while (file_read(app.wake[0], drain, sizeof drain) > 0) {
    }
    job_snapshot(app.job, &app.view);
    if (app.view.asking && app.sheet.kind != SHEET_EXISTS) {
        char text[FILE_PATH_MAX + 80];
        snprintf(text, sizeof text, "%s is already there. Keep it, replace it with the one "
                 "from the archive, or keep both (the new one gets \" (2)\")?",
                 app.view.ask_path);
        sheet_open(SHEET_EXISTS, FOR_NOTHING, "Already there", text);
        sheet_buttons(4, "Overwrite", "Rename", "Skip", "Cancel");
        app.sheet.default_button = 2;
    }
    if (!app.view.done)
        return;
    struct job *j = app.job;
    job_finish(j);
    app.job = NULL;
    if (app.sheet.kind == SHEET_PROGRESS || app.sheet.kind == SHEET_EXISTS)
        app.sheet.kind = SHEET_NONE;
    switch (j->kind) {
    case JOB_OPEN:    after_open(j); break;
    case JOB_DRY_RUN: after_dry_run(j); break;
    case JOB_EXTRACT: after_extract(j); break;
    case JOB_TEST:    after_test(j); break;
    case JOB_CREATE:  after_create(j); break;
    }
    if (j->opened != NULL)
        kz_close(j->opened);
    job_free(j);
}

/* ------------------------------------------------------ the sheets' buttons -- */

static void sheet_close(void)
{
    app.sheet.kind = SHEET_NONE;
    app.hover.kind = app.pressed.kind = HIT_NONE;
}

static void sheet_choose(int button)
{
    struct sheet *sh = &app.sheet;
    if (button < 0 || button >= sh->button_count || sh->button_off[button])
        return;
    bool cancel = button == sh->cancel_button;
    switch (sh->kind) {
    case SHEET_MESSAGE:
        if (sh->purpose == FOR_REPLACE) {
            if (cancel) {
                create_reopen();
                return;
            }
            sheet_close();
            create_start(true);
            return;
        }
        if (sh->purpose == FOR_QUIT_AFTER) {
            app.quit = true;
            return;
        }
        if (sh->purpose == FOR_BACK_TO_CREATE) {
            create_reopen();
            return;
        }
        sheet_close();
        return;
    case SHEET_PROMPT: {
        enum sheet_purpose purpose = sh->purpose;
        char typed[FILE_PATH_MAX];
        strlcpy(typed, sh->field.text, sizeof typed);
        sheet_close();
        if (cancel || typed[0] == '\0')
            return;
        char base[FILE_PATH_MAX], path[FILE_PATH_MAX];
        start_folder(base, sizeof base);
        if (!path_absolute(base, typed, path, sizeof path)) {
            message(FOR_NOTHING, "Not a valid path", "That path is too long or empty.");
            return;
        }
        if (purpose == FOR_OPEN)
            open_archive(path);
        else if (purpose == FOR_EXTRACT_TO)
            dry_run(path);
        return;
    }
    case SHEET_DRY_RUN: {
        bool quit = sh->purpose == FOR_QUIT_AFTER;
        sheet_close();
        if (cancel) {
            forget_target();
            if (quit)
                app.quit = true;
            return;
        }
        extract();
        return;
    }
    case SHEET_PROGRESS:
        if (app.job != NULL)
            job_cancel(app.job);
        return;
    case SHEET_EXISTS: {
        static const enum kz_answer one[3] = { KZ_ANSWER_OVERWRITE, KZ_ANSWER_RENAME,
                                               KZ_ANSWER_SKIP };
        static const enum kz_answer all[3] = { KZ_ANSWER_OVERWRITE_ALL, KZ_ANSWER_RENAME_ALL,
                                               KZ_ANSWER_SKIP_ALL };
        enum kz_answer answer = cancel ? KZ_ANSWER_CANCEL
                                       : sh->for_all ? all[button] : one[button];
        if (app.job != NULL) {
            job_answer(app.job, answer);
            if (cancel)
                job_cancel(app.job);
        }
        /* Back to the progress. */
        sheet_open(SHEET_PROGRESS, FOR_NOTHING, "Extracting", NULL);
        sheet_buttons(1, "Cancel", NULL, NULL, NULL);
        app.sheet.default_button = -1;
        app.view.asking = false;
        return;
    }
    case SHEET_CREATE:
        if (cancel) {
            sheet_close();
            if (app.mode == START_COMPRESS)
                app.quit = true;
            return;
        }
        sheet_close();
        create_start(false);
        return;
    default:
        sheet_close();
        return;
    }
}

/* ---------------------------------------------------------- the tools -- */

static void run_tool(enum tool t)
{
    if (!tool_enabled(t))
        return;
    switch (t) {
    case TOOL_OPEN: {
        char folder[FILE_PATH_MAX], initial[FILE_PATH_MAX];
        start_folder(folder, sizeof folder);
        snprintf(initial, sizeof initial, "%s/", strcmp(folder, "/") == 0 ? "" : folder);
        sheet_open(SHEET_PROMPT, FOR_OPEN, "Open an archive",
                   "The archive's path (.zip, .tar, .tar.gz, .tgz or .gz):");
        sheet_buttons(2, "Open", "Cancel", NULL, NULL);
        field_set(&app.sheet.field, initial);
        app.sheet.field.anchor = app.sheet.field.cursor;
        break;
    }
    case TOOL_EXTRACT:
        ask_extract_to();
        break;
    case TOOL_TEST:
        test_archive();
        break;
    case TOOL_CREATE:
        create_open(NULL, 0);
        break;
    default:
        break;
    }
}

/* -------------------------------------------------------- the list -- */

/* The surface a golden scene draws into (kzapp_scene): the window's
 * size when there is no window. */
static const struct gfx_surface *scene_surface;

static struct layout current_layout(void)
{
    const struct gfx_surface *s = app.window != NULL ? wm_window_surface(app.window) : scene_surface;
    struct layout l;
    layout_compute(&l, s->width, s->height);
    return l;
}

static void scroll_to(long top)
{
    struct layout l = current_layout();
    long max = (long)app.tree.row_count - visible_rows(&l);
    if (top > max)
        top = max;
    if (top < 0)
        top = 0;
    app.top = top;
}

static void ensure_visible(long row)
{
    struct layout l = current_layout();
    long rows = visible_rows(&l);
    if (row < app.top)
        scroll_to(row);
    else if (rows > 0 && row >= app.top + rows)
        scroll_to(row - rows + 1);
}

static void clear_selection(void)
{
    for (size_t k = 0; k < app.tree.count; k++)
        app.tree.nodes[k].selected = false;
}

static void select_range(long from, long to)
{
    clear_selection();
    if (from > to) {
        long t = from;
        from = to;
        to = t;
    }
    for (long r = from; r <= to && r < (long)app.tree.row_count; r++)
        if (r >= 0)
            app.tree.nodes[app.tree.rows[r]].selected = true;
}

/* Expand or collapse the folder on `row`, keeping it where it is. */
static void toggle_folder(long row, int how)          /* how: -1 close, 1 open, 0 flip */
{
    if (row < 0 || row >= (long)app.tree.row_count)
        return;
    int32_t k = app.tree.rows[row];
    struct tree_node *nd = &app.tree.nodes[k];
    if (!nd->folder)
        return;
    bool open = how == 0 ? !nd->expanded : how > 0;
    if (open == nd->expanded)
        return;
    nd->expanded = open;
    if (tree_flatten(&app.tree) < 0) {
        message(FOR_NOTHING, "Not enough memory", "There isn't enough memory to show that.");
        return;
    }
    for (size_t r = 0; r < app.tree.row_count; r++)
        if (app.tree.rows[r] == k)
            app.focus = (long)r;
    if (app.anchor >= (long)app.tree.row_count)
        app.anchor = app.focus;
    scroll_to(app.top);
}

static void move_focus(long to, uint16_t modifiers)
{
    if (app.tree.row_count == 0)
        return;
    if (to < 0)
        to = 0;
    if (to >= (long)app.tree.row_count)
        to = (long)app.tree.row_count - 1;
    if (modifiers & MOD_SHIFT) {
        if (app.anchor < 0)
            app.anchor = app.focus >= 0 ? app.focus : to;
        select_range(app.anchor, to);
    } else if (!(modifiers & MOD_CTRL)) {
        app.anchor = to;
        select_range(to, to);
    }
    app.focus = to;
    ensure_visible(to);
}

/* ------------------------------------------------------------ input -- */

static bool ctrl_key(const struct input_event *e, enum key_code key)
{
    return (e->modifiers & MOD_CTRL) && e->key == key;
}

static void sheet_key(const struct input_event *e)
{
    struct sheet *sh = &app.sheet;
    if (e->key == KEY_ESCAPE) {
        if (sh->cancel_button >= 0)
            sheet_choose(sh->cancel_button);
        return;
    }
    if (e->key == KEY_ENTER || e->key == KEY_KP_ENTER) {
        if (sh->kind == SHEET_CREATE && app.create.focus == 1) {
            if (app.create.add.length > 0 && add_source(app.create.add.text))
                field_set(&app.create.add, "");
            return;
        }
        if (sh->default_button >= 0)
            sheet_choose(sh->default_button);
        return;
    }
    switch (sh->kind) {
    case SHEET_PROMPT:
        field_key(&sh->field, e);
        return;
    case SHEET_DRY_RUN:
        if (e->key == KEY_DOWN && sh->scroll + ui_sheet_list_rows() < (long)app.summary.line_count)
            sh->scroll++;
        if (e->key == KEY_UP && sh->scroll > 0)
            sh->scroll--;
        return;
    case SHEET_EXISTS:
        if (e->key == KEY_SPACE)
            sh->for_all = !sh->for_all;
        return;
    case SHEET_CREATE: {
        struct create_form *c = &app.create;
        if (e->key == KEY_TAB) {
            c->focus = 1 - c->focus;
            return;
        }
        if (e->key == KEY_DELETE && c->focus == 1 && c->add.length == 0 && c->selected >= 0) {
            memmove(c->sources[c->selected], c->sources[c->selected + 1],
                    (c->count - (size_t)c->selected - 1) * sizeof *c->sources);
            c->count--;
            if (c->selected >= (long)c->count)
                c->selected = (long)c->count - 1;
            return;
        }
        if ((e->modifiers & MOD_ALT) && e->key >= KEY_1 && e->key <= KEY_4) {
            create_set_format(e->key == KEY_1 ? KZ_FORMAT_ZIP : e->key == KEY_2 ? KZ_FORMAT_TAR
                              : e->key == KEY_3 ? KZ_FORMAT_TAR_GZ : KZ_FORMAT_GZIP);
            return;
        }
        field_key(c->focus == 0 ? &c->path : &c->add, e);
        return;
    }
    default:
        return;
    }
}

static void on_key(const struct input_event *e)
{
    if (e->action == KEY_ACTION_RELEASE)
        return;
    if (app.sheet.kind != SHEET_NONE) {
        sheet_key(e);
        return;
    }
    if (ctrl_key(e, KEY_Q) || ctrl_key(e, KEY_W)) {
        app.quit = true;
        return;
    }
    static const struct { enum key_code key; enum tool tool; } shortcuts[] = {
        { KEY_O, TOOL_OPEN }, { KEY_E, TOOL_EXTRACT }, { KEY_T, TOOL_TEST },
        { KEY_N, TOOL_CREATE },
    };
    for (size_t i = 0; i < sizeof shortcuts / sizeof shortcuts[0]; i++)
        if (ctrl_key(e, shortcuts[i].key)) {
            run_tool(shortcuts[i].tool);
            return;
        }
    if (ctrl_key(e, KEY_A)) {
        select_range(0, (long)app.tree.row_count - 1);
        return;
    }
    struct layout l = current_layout();
    long page = visible_rows(&l) > 1 ? visible_rows(&l) - 1 : 1;
    long focus = app.focus;
    switch (e->key) {
    case KEY_UP:        move_focus(focus - 1, e->modifiers); break;
    case KEY_DOWN:      move_focus(focus + 1, e->modifiers); break;
    case KEY_PAGE_UP:   move_focus(focus - page, e->modifiers); break;
    case KEY_PAGE_DOWN: move_focus(focus + page, e->modifiers); break;
    case KEY_HOME:      move_focus(0, e->modifiers); break;
    case KEY_END:       move_focus((long)app.tree.row_count - 1, e->modifiers); break;
    case KEY_RIGHT:
        if (focus >= 0) {
            const struct tree_node *nd = &app.tree.nodes[app.tree.rows[focus]];
            if (nd->folder && !nd->expanded)
                toggle_folder(focus, 1);
            else if (nd->folder && nd->first_child >= 0)
                move_focus(focus + 1, 0);
        }
        break;
    case KEY_LEFT:
        if (focus >= 0) {
            const struct tree_node *nd = &app.tree.nodes[app.tree.rows[focus]];
            if (nd->folder && nd->expanded) {
                toggle_folder(focus, -1);
            } else if (nd->parent > 0) {
                for (long r = focus - 1; r >= 0; r--)
                    if (app.tree.rows[r] == nd->parent) {
                        move_focus(r, 0);
                        break;
                    }
            }
        }
        break;
    case KEY_ENTER:
    case KEY_KP_ENTER:
        if (focus >= 0 && app.tree.nodes[app.tree.rows[focus]].folder)
            toggle_folder(focus, 0);
        else if (app.archive != NULL)
            run_tool(TOOL_EXTRACT);
        break;
    case KEY_SPACE:
        if (focus >= 0) {
            struct tree_node *nd = &app.tree.nodes[app.tree.rows[focus]];
            nd->selected = !nd->selected;
            app.anchor = focus;
        }
        break;
    case KEY_ESCAPE:
        clear_selection();
        break;
    default:
        break;
    }
}

static void sheet_pointer(const struct input_event *e, struct hit h)
{
    bool down = (e->changed & BUTTON_LEFT) && (e->buttons & BUTTON_LEFT);
    bool up = (e->changed & BUTTON_LEFT) && !(e->buttons & BUTTON_LEFT);
    struct sheet *sh = &app.sheet;
    struct create_form *c = &app.create;
    if (e->wheel != 0) {
        long max = sh->kind == SHEET_DRY_RUN ? (long)app.summary.line_count
                                             : (long)app.create.count;
        sh->scroll -= e->wheel * 2;
        if (sh->scroll > max - ui_sheet_list_rows())
            sh->scroll = max - ui_sheet_list_rows();
        if (sh->scroll < 0)
            sh->scroll = 0;
    }
    if (app.dragging_level) {
        struct gfx_rect r = ui_level_rect();
        c->level = (int)((look_slider_value_at(r, e->x) * 9 + 500) / 1000);
        if (up)
            app.dragging_level = false;
        return;
    }
    if (down) {
        app.pressed = h;
        switch (h.kind) {
        case HIT_FIELD:
            if (sh->kind == SHEET_CREATE)
                c->focus = 0;
            break;
        case HIT_ADD_FIELD:
            c->focus = 1;
            break;
        case HIT_FORMAT:
            create_set_format(h.index == 0 ? KZ_FORMAT_ZIP : h.index == 1 ? KZ_FORMAT_TAR
                              : h.index == 2 ? KZ_FORMAT_TAR_GZ : KZ_FORMAT_GZIP);
            break;
        case HIT_LEVEL:
            if (c->format != KZ_FORMAT_TAR) {
                app.dragging_level = true;
                c->level = (int)((look_slider_value_at(ui_level_rect(), e->x) * 9 + 500) / 1000);
            }
            break;
        case HIT_SOURCE:
            c->selected = h.index;
            break;
        case HIT_SOURCE_REMOVE:
            if (h.index >= 0 && h.index < (long)c->count) {
                memmove(c->sources[h.index], c->sources[h.index + 1],
                        (c->count - (size_t)h.index - 1) * sizeof *c->sources);
                c->count--;
                c->selected = -1;
            }
            break;
        case HIT_CHECK:
            sh->for_all = !sh->for_all;
            break;
        default:
            break;
        }
        return;
    }
    if (up) {
        struct hit pressed = app.pressed;
        app.pressed.kind = HIT_NONE;
        if (pressed.kind != h.kind || pressed.index != h.index)
            return;
        if (h.kind == HIT_BUTTON)
            sheet_choose((int)h.index);
        else if (h.kind == HIT_ADD_BUTTON && c->add.length > 0) {
            if (add_source(c->add.text))
                field_set(&c->add, "");
        }
    }
}

static void list_pointer(const struct input_event *e, struct hit h)
{
    bool down = (e->changed & BUTTON_LEFT) && (e->buttons & BUTTON_LEFT);
    bool up = (e->changed & BUTTON_LEFT) && !(e->buttons & BUTTON_LEFT);
    struct layout l = current_layout();
    if (e->wheel != 0)
        scroll_to(app.top - e->wheel * 3);
    if (app.dragging_thumb) {
        struct look_scrollbar sb = list_scrollbar(&l);
        scroll_to((long)look_scrollbar_position_at(&sb, e->y - app.drag_offset));
        if (up)
            app.dragging_thumb = false;
        return;
    }
    if (down) {
        app.pressed = h;
        switch (h.kind) {
        case HIT_SCROLL_THUMB: {
            struct look_scrollbar sb = list_scrollbar(&l);
            app.dragging_thumb = true;
            app.drag_offset = e->y - look_scrollbar_thumb(&sb).y;
            break;
        }
        case HIT_SCROLL_TRACK:
            scroll_to(app.top + (h.index == LOOK_SCROLL_PAGE_BACK ? -1 : 1) *
                      (visible_rows(&l) - 1));
            break;
        case HIT_EXPANDER:
            toggle_folder(h.index, 0);
            break;
        case HIT_ROW: {
            uint64_t now = uptime_ms();
            bool twice = h.index == app.last_click_row && now - app.last_click < DOUBLE_CLICK_MS;
            app.last_click = now;
            app.last_click_row = h.index;
            if (e->modifiers & MOD_CTRL) {
                struct tree_node *nd = &app.tree.nodes[app.tree.rows[h.index]];
                nd->selected = !nd->selected;
                app.focus = app.anchor = h.index;
            } else {
                move_focus(h.index, e->modifiers & MOD_SHIFT);
            }
            if (twice && app.tree.nodes[app.tree.rows[h.index]].folder)
                toggle_folder(h.index, 0);
            break;
        }
        case HIT_LIST:
            clear_selection();
            break;
        default:
            break;
        }
        return;
    }
    if (up) {
        struct hit pressed = app.pressed;
        app.pressed.kind = HIT_NONE;
        if (h.kind == HIT_TOOL && pressed.kind == HIT_TOOL && pressed.index == h.index)
            run_tool((enum tool)h.index);
    }
}

static void on_pointer(const struct input_event *e)
{
    app.pointer_x = e->x;
    app.pointer_y = e->y;
    struct hit h = ui_hit(e->x, e->y);
    app.hover = h;
    if (app.sheet.kind != SHEET_NONE)
        sheet_pointer(e, h);
    else
        list_pointer(e, h);
}

/* ------------------------------------------------------------- start -- */

static void find_home(void)
{
    struct account_entry me;
    struct file_info info;
    app.home[0] = '\0';
    if (identity(&me) == 0 &&
        (size_t)snprintf(app.home, sizeof app.home, "/home/%s", me.name) < sizeof app.home &&
        file_stat(app.home, &info) == 0 && info.type == FILE_TYPE_DIR)
        return;
    app.home[0] = '\0';
}

static void begin(const struct start_args *args)
{
    switch (args->mode) {
    case START_OPEN:
    case START_EXTRACT_HERE:
    case START_EXTRACT_TO:
        open_archive(args->archive);
        break;
    case START_COMPRESS: {
        const char **sources = malloc((args->source_count ? args->source_count : 1) *
                                      sizeof *sources);
        if (sources == NULL) {
            message(FOR_QUIT_AFTER, "Not enough memory", "There isn't enough memory.");
            break;
        }
        for (size_t i = 0; i < args->source_count; i++)
            sources[i] = args->sources[i];
        create_open(sources, args->source_count);
        free(sources);
        break;
    }
    default:
        break;
    }
}

static int run(struct start_args *args)
{
    int err = 0;
    app.focus = app.anchor = -1;
    app.last_click_row = -1;
    app.focused = true;
    app.visible = true;
    app.mode = args->mode;
    find_home();
    if (pipe_create(app.wake, PIPE_NONBLOCK) < 0) {
        app.wake[0] = app.wake[1] = -1;
    }
    bool small = args->mode == START_EXTRACT_HERE;
    app.window = wm_window_open("Kondensar", small ? 560 : WINDOW_W, small ? 300 : WINDOW_H,
                                WM_FLAG_RESIZABLE, "archive", &err);
    if (app.window == NULL) {
        printf("kondensar-app: can't open a window: %s\n", error_name(err));
        return 1;
    }
    begin(args);
    ui_draw();
    while (!app.quit) {
        uint64_t timeout = app.job != NULL ? 100 : app.status[0] ? 1000 : TIMEOUT_FOREVER;
        struct wm_event e;
        uint32_t ready = 0;
        int r = app.wake[0] >= 0 ? wm_wait_event_or(&e, timeout, app.wake[0], &ready)
                                 : wm_wait_event(&e, timeout);
        if (r < 0)
            break;
        while (r == 1 && !app.quit) {
            switch (e.type) {
            case WM_EVENT_KEY:     on_key(&e.input); break;
            case WM_EVENT_POINTER: on_pointer(&e.input); break;
            case WM_EVENT_CLOSE:   app.quit = true; break;
            case WM_EVENT_GONE:    app.quit = true; app.window = NULL; break;
            case WM_EVENT_RESIZE:  scroll_to(app.top); break;
            case WM_EVENT_VISIBLE: app.visible = e.on; break;
            case WM_EVENT_FOCUS:   app.focused = e.on; break;
            default:               break;
            }
            if (app.quit)
                break;
            r = wm_wait_event(&e, 0);
        }
        poll_job();
        if (app.status[0] != '\0' && uptime_ms() > status_until && app.job == NULL)
            app.status[0] = '\0';
        if (!app.quit)
            ui_draw();
    }
    /* A job still running: stop it, and wait (it deletes what it was
     * writing). */
    if (app.job != NULL) {
        job_cancel(app.job);
        job_finish(app.job);
        if (app.job->opened != NULL)
            kz_close(app.job->opened);
        job_free(app.job);
        app.job = NULL;
        forget_target();
    }
    close_archive();
    summary_free(&app.summary);
    free(app.pending_indices);
    free(app.create.sources);
    if (app.window != NULL)
        wm_window_close(app.window);
    if (app.wake[0] >= 0) {
        handle_close(app.wake[0]);
        handle_close(app.wake[1]);
    }
    return 0;
}

/* ------------------------------------------------------ golden scenes -- */

/* The window in fixed states, drawn by the same code the window uses
 * (ui_paint) without opening one. Whatever the scenes changed is put
 * back as a fresh start, so the scenes can run in any order. */
int kzapp_scene(int which, struct gfx_surface *s, const char *archive)
{
    close_archive();
    memset(&app.sheet, 0, sizeof app.sheet);
    app.status[0] = '\0';
    app.focused = app.visible = true;
    app.hover.kind = app.pressed.kind = HIT_NONE;
    app.top = 0;
    scene_surface = s;
    int result = 0;
    if (which >= 1) {
        kz_archive *a = NULL;
        struct kz_result r;
        if (kz_open(archive, NULL, &a, &r) != KZ_OK) {
            result = -1;
        } else {
            install_archive(a, archive);
            toggle_folder(0, 1);        /* the first folder, open */
            move_focus(1, 0);           /* the second row, chosen */
        }
    }
    if (which == 2 && result == 0)
        message(FOR_NOTHING, "Extracted", "3 files were extracted to /home/ana/Downloads.");
    ui_paint(s);
    close_archive();
    memset(&app.sheet, 0, sizeof app.sheet);
    scene_surface = NULL;
    return result;
}

int main(int argc, char **argv)
{
    char cwd[FILE_PATH_MAX], why[200] = "";
    if (getcwd(cwd, sizeof cwd) < 0)
        strlcpy(cwd, "/", sizeof cwd);
    struct start_args args;
    int code = args_parse(argc, (const char *const *)argv, cwd, &args, why, sizeof why);
    if (code != 0) {
        printf("kondensar-app: %s\n"
               "usage: kondensar-app [ARCHIVE]\n"
               "       kondensar-app --extract-here ARCHIVE | --extract-to ARCHIVE\n"
               "       kondensar-app --compress PATH... | --compress-list FILE\n"
               "       kondensar-app --selftest [--golden-out FOLDER]\n", why);
        return code;
    }
    if (args.mode == START_SELFTEST)
        return kzapp_selftest(args.golden_out[0] != '\0' ? args.golden_out : NULL);
    if (args.list_file[0] != '\0') {
        int err = args_read_list(&args, args.list_file, cwd);
        /* Files' own list (/tmp/kondensar-list-*): read once, then gone.
         * Any other file named is only read, never deleted. */
        if (strncmp(args.list_file, "/tmp/kondensar-list-", 20) == 0)
            file_delete(args.list_file);
        if (err < 0 || args.source_count == 0) {
            printf("kondensar-app: %s: %s\n", args.list_file,
                   err < 0 ? error_name(err) : "no paths in it");
            args_free(&args);
            return EXIT_USAGE;
        }
    }
    code = run(&args);
    args_free(&args);
    return code;
}

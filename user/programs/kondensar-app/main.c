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
#define STATUS_MS       6000

struct app app;

/* -------------------------------------------------------- small helps -- */

/* The status line says `text` for a while (STATUS_MS), then the
 * archive's summary again. */
static void set_status(const char *text, bool error)
{
    strlcpy(app.status, text, sizeof app.status);
    app.status_error = error;
    if (app.kui == NULL)
        return;
    if (app.status_timer > 0)
        kui_timer_stop(app.kui, app.status_timer);
    int id = kui_timer_start(app.kui, MSG_STATUS_GONE, STATUS_MS, false);
    app.status_timer = id > 0 ? id : 0;
}

static void set_title(void)
{
    char title[FILE_NAME_MAX + 16];
    if (app.archive != NULL)
        snprintf(title, sizeof title, "%s - Kondensar", path_last(app.path));
    else
        strlcpy(title, "Kondensar", sizeof title);
    if (app.kui != NULL)
        kui_set_title(app.kui, title);
}

static void sheet_open(enum sheet_kind kind, enum sheet_purpose purpose, const char *title,
                       const char *text)
{
    uint32_t generation = app.sheet.generation + 1;   /* a new dialog: new focus */
    memset(&app.sheet, 0, sizeof app.sheet);
    app.sheet.generation = generation;
    app.sheet.kind = kind;
    app.sheet.purpose = purpose;
    strlcpy(app.sheet.title, title, sizeof app.sheet.title);
    strlcpy(app.sheet.text, text != NULL ? text : "", sizeof app.sheet.text);
    app.sheet.default_button = 0;
    app.sheet.cancel_button = -1;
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

/* Wake update when the job writes to its pipe (progress, a question,
 * the end). A watch fires once: poll_job arms it again. Without the pipe
 * (it couldn't be made) or a watch, a 100 ms timer looks instead. */
#define JOB_POLL_MS 100
static void watch_job(void)
{
    if (app.kui == NULL || app.job == NULL)
        return;
    if (app.wake[0] >= 0 && kui_watch(app.kui, app.wake[0], MSG_JOB) == 0)
        return;
    kui_timer_start(app.kui, MSG_JOB, JOB_POLL_MS, false);
}

static bool job_begin(struct job *j)
{
    j->wake = app.wake[1];
    memset(&app.view, 0, sizeof app.view);
    app.job = j;
    if (job_start(j) != 0) {
        app.job = NULL;
        job_free(j);
        message(FOR_NOTHING, "Can't start", "No worker thread could be made, so nothing was "
                "done. Close some programs and try again.");
        return false;
    }
    sheet_open(SHEET_PROGRESS, FOR_NOTHING,
               j->kind == JOB_OPEN ? "Opening" : j->kind == JOB_DRY_RUN ? "Checking"
               : j->kind == JOB_EXTRACT ? "Extracting" : j->kind == JOB_TEST ? "Testing"
               : "Creating", NULL);
    sheet_buttons(1, "Cancel", NULL, NULL, NULL);
    app.sheet.default_button = -1;
    watch_job();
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
    app.focus = -1;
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
        app.sheet.button_person[0] = true;      /* the old archive goes for good */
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
    int built = tree_build(&app.tree, app.entries, app.entry_count);
    if (built < 0) {
        close_archive();
        if (built == -EINVAL)
            message(FOR_NOTHING, "Damaged archive",
                    "Its names make more folders than it can show. Nothing was extracted.");
        else
            message(FOR_NOTHING, "Not enough memory", "There isn't enough memory to show it.");
        return;
    }
    app.focus = app.tree.row_count > 0 ? 0 : -1;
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
    if (!app.view.done)
        watch_job();
    if (app.view.asking && app.sheet.kind != SHEET_EXISTS) {
        char text[FILE_PATH_MAX + 80];
        snprintf(text, sizeof text, "%s is already there. Keep it, replace it with the one "
                 "from the archive, or keep both (the new one gets \" (2)\")?",
                 app.view.ask_path);
        sheet_open(SHEET_EXISTS, FOR_NOTHING, "Already there", text);
        sheet_buttons(4, "Overwrite", "Rename", "Skip", "Cancel");
        app.sheet.default_button = 2;
        /* Overwrite (and "for every file") replaces the person's file for
         * good: theirs alone. Rename, Skip and Cancel keep everything. */
        app.sheet.button_person[0] = true;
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

/* Open by typing a path: when there is no desktop to ask (the system
 * file chooser needs one). */
static void prompt_open(void)
{
    char folder[FILE_PATH_MAX], initial[FILE_PATH_MAX];
    start_folder(folder, sizeof folder);
    snprintf(initial, sizeof initial, "%s/", strcmp(folder, "/") == 0 ? "" : folder);
    sheet_open(SHEET_PROMPT, FOR_OPEN, "Open an archive",
               "The archive's path (.zip, .tar, .tar.gz, .tgz or .gz):");
    sheet_buttons(2, "Open", "Cancel", NULL, NULL);
    field_set(&app.sheet.field, initial);
}

static void run_tool(enum tool t)
{
    if (!tool_enabled(t))
        return;
    switch (t) {
    case TOOL_OPEN: {
        /* The system's file chooser (TK5): it answers with MSG_CHOSEN. */
        char folder[FILE_PATH_MAX];
        start_folder(folder, sizeof folder);
        int r = app.kui != NULL ? kui_choose(app.kui, MSG_CHOSEN, WM_CHOOSE_OPEN, folder, NULL,
                                             "zip tar gz tgz")
                                : -ENOSYS;
        if (r == -ENOSYS || r == -EINVAL)   /* no desktop, or no kui_run (a test) */
            prompt_open();
        else if (r < 0)
            set_status(r == -EBUSY ? "A file chooser is open already."
                                   : "The file chooser couldn't be opened.", true);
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

/* The file chooser's answer: the path is what Kondensar uses (it opens
 * and writes files itself, as the person's program), so the handle it
 * was given is closed again. */
static void chosen(const struct kui_msg *m)
{
    if (m->value >= 0)
        handle_close((int)m->value);
    if (m->value < 0) {
        if (m->value != -ECANCELED)
            set_status("The file chooser failed.", true);
        return;
    }
    char path[FILE_PATH_MAX];
    if (m->text == NULL || m->text_len == 0 || m->text_len >= sizeof path) {
        set_status("That path is too long.", true);
        return;
    }
    memcpy(path, m->text, m->text_len);
    path[m->text_len] = '\0';
    if (m->x == WM_CHOOSE_OPEN) {
        if (app.job == NULL && app.sheet.kind == SHEET_NONE)
            open_archive(path);
    } else if (m->x == WM_CHOOSE_FOLDER) {
        if (app.sheet.kind == SHEET_PROMPT && app.sheet.purpose == FOR_EXTRACT_TO)
            field_set(&app.sheet.field, path);
    }
}

/* -------------------------------------------------------- the list -- */

static bool row_ok(int64_t row)
{
    return row >= 0 && row < (int64_t)app.tree.row_count;
}

static void clear_selection(void)
{
    for (size_t k = 0; k < app.tree.count; k++)
        app.tree.nodes[k].selected = false;
}

/* Mark rows from..to (either order); `only`: unmark the rest first. */
static void select_range(long from, long to, bool only)
{
    if (only)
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

/* Expand or collapse the folder on `row`; the current row stays on it. */
static void toggle_folder(long row, int how)          /* how: -1 close, 1 open, 0 flip */
{
    if (!row_ok(row))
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
    if (!row_ok(app.focus))
        app.focus = app.tree.row_count > 0 ? 0 : -1;
}

/* Only `row` chosen, and the current one. */
static void choose_row(long row)
{
    if (!row_ok(row))
        return;
    select_range(row, row, true);
    app.focus = row;
}

/* What the list said (kui_msg.what, TK3c's several-at-once list). */
static void list_message(const struct kui_msg *m)
{
    long last = (long)app.tree.row_count - 1;
    long v = (long)m->value;
    if (m->what == KUI_WHAT_ALL) {
        select_range(0, last, true);
        return;
    }
    if (!row_ok(m->value))
        return;
    const struct tree_node *nd = &app.tree.nodes[app.tree.rows[v]];
    switch (m->what) {
    case KUI_WHAT_PRESS:
        choose_row(v);
        break;
    case KUI_WHAT_TOGGLE: {
        struct tree_node *it = &app.tree.nodes[app.tree.rows[v]];
        it->selected = !it->selected;
        app.focus = v;
        break;
    }
    case KUI_WHAT_RANGE:
    case KUI_WHAT_RANGE_ADD: {
        long end = m->last < 0 ? 0 : m->last > last ? last : (long)m->last;
        select_range(v, end, m->what == KUI_WHAT_RANGE);
        app.focus = end;
        break;
    }
    case KUI_WHAT_CURRENT:
        app.focus = v;
        break;
    case KUI_WHAT_ACTIVATE:             /* Enter, or a double-click */
        app.focus = v;
        if (nd->folder)
            toggle_folder(v, 0);
        else if (app.archive != NULL)
            run_tool(TOOL_EXTRACT);
        break;
    case KUI_WHAT_EXPAND:               /* Right */
        if (nd->folder && !nd->expanded)
            toggle_folder(v, 1);
        else if (nd->folder && nd->first_child >= 0)
            choose_row(v + 1);
        break;
    case KUI_WHAT_COLLAPSE:             /* Left: close it, or up to its folder */
        if (nd->folder && nd->expanded) {
            toggle_folder(v, -1);
        } else if (nd->parent > 0) {
            for (long r = v - 1; r >= 0; r--)
                if (app.tree.rows[r] == nd->parent) {
                    choose_row(r);
                    break;
                }
        }
        break;
    default:
        break;
    }
}

/* ---------------------------------------------------------- the sheets -- */

static void remove_source(long row)
{
    struct create_form *c = &app.create;
    if (row < 0 || row >= (long)c->count)
        return;
    memmove(c->sources[row], c->sources[row + 1],
            (c->count - (size_t)row - 1) * sizeof *c->sources);
    c->count--;
    if (c->selected >= (long)c->count)
        c->selected = (long)c->count - 1;
}

static void add_typed(void)
{
    struct create_form *c = &app.create;
    if (c->add.length > 0 && add_source(c->add.text))
        field_set(&c->add, "");
}

static void sheet_message(const struct kui_msg *m)
{
    struct sheet *sh = &app.sheet;
    struct create_form *c = &app.create;
    switch (m->msg) {
    case MSG_SHEET:
        if (m->what == KUI_WHAT_CLOSE && sh->cancel_button >= 0)        /* Esc */
            sheet_choose(sh->cancel_button);
        return;
    case MSG_BUTTON:
        if (m->value < 0 || m->value >= sh->button_count)
            return;
        /* kui already refused an agent (KUI_PERSON_ONLY); a press that
         * still isn't the person's never overwrites. */
        if (sh->button_person[m->value] && m->source != KUI_SOURCE_PERSON)
            return;
        sheet_choose((int)m->value);
        return;
    case MSG_FIELD:
        if (sh->kind == SHEET_PROMPT)
            field_take(&sh->field, m->text, m->text_len);
        else if (sh->kind == SHEET_CREATE)
            field_take(&c->path, m->text, m->text_len);
        else
            return;
        if (m->value == KUI_EDIT_SUBMIT && sh->default_button >= 0)       /* Enter */
            sheet_choose(sh->default_button);
        return;
    case MSG_ADD_FIELD:
        if (sh->kind != SHEET_CREATE)
            return;
        field_take(&c->add, m->text, m->text_len);
        if (m->value == KUI_EDIT_SUBMIT)
            add_typed();
        return;
    case MSG_ADD:
        if (sh->kind == SHEET_CREATE)
            add_typed();
        return;
    case MSG_SOURCE:
        if (sh->kind == SHEET_CREATE && m->value >= 0 && m->value < (int64_t)c->count)
            c->selected = (long)m->value;
        return;
    case MSG_REMOVE:
        if (sh->kind == SHEET_CREATE)
            remove_source((long)m->value);
        return;
    case MSG_FORMAT: {
        static const enum kz_format formats[4] = { KZ_FORMAT_ZIP, KZ_FORMAT_TAR,
                                                   KZ_FORMAT_TAR_GZ, KZ_FORMAT_GZIP };
        if (sh->kind == SHEET_CREATE && m->value >= 0 && m->value < 4)
            create_set_format(formats[m->value]);
        return;
    }
    case MSG_LEVEL:
        if (sh->kind == SHEET_CREATE && c->format != KZ_FORMAT_TAR)
            c->level = m->value < 0 ? 0 : m->value > 9 ? 9 : (int)m->value;
        return;
    case MSG_FOR_ALL:
        if (sh->kind == SHEET_EXISTS)
            sh->for_all = m->value != 0;
        return;
    case MSG_LINES:
        if (sh->kind == SHEET_DRY_RUN && m->value >= 0 &&
            m->value < (int64_t)app.summary.line_count)
            sh->line = (long)m->value;
        return;
    case MSG_CHOOSE: {
        if (sh->kind != SHEET_PROMPT || app.kui == NULL)
            return;
        char folder[FILE_PATH_MAX];
        path_folder(sh->field.text, folder, sizeof folder);
        int r = kui_choose(app.kui, MSG_CHOSEN, WM_CHOOSE_FOLDER, folder, NULL, NULL);
        if (r < 0)
            set_status(r == -ENOSYS || r == -EINVAL
                       ? "There is no desktop to choose with: type the folder."
                       : "The file chooser couldn't be opened.", true);
        return;
    }
    default:
        return;
    }
}

/* Keys no element used: Esc clears the choice; Delete takes the chosen
 * source out of Create's list. */
static void key_message(const struct kui_msg *m)
{
    if (m->what != KUI_WHAT_KEY)
        return;
    if (app.sheet.kind == SHEET_CREATE) {
        if (m->value == KUI_KEY_DELETE && m->last == 0 && app.create.selected >= 0)
            remove_source(app.create.selected);
        return;
    }
    if (app.sheet.kind == SHEET_NONE && m->value == KUI_KEY_ESCAPE && m->last == 0)
        clear_selection();
}

/* -------------------------------------------------------------- update -- */

static const struct start_args *starting;       /* for MSG_START          */
static void begin(const struct start_args *args);

void kz_update(kui_app *a, void *state, const struct kui_msg *m, void *user)
{
    (void)state;
    (void)user;
    app.version++;
    if (m->msg >= MSG_FOLD) {           /* a folder's chevron */
        uint32_t row = m->msg - MSG_FOLD;
        if (app.sheet.kind == SHEET_NONE && row_ok(row)) {
            app.focus = (long)row;
            toggle_folder((long)row, m->value ? 1 : -1);
        }
    } else if (m->msg >= MSG_SHEET) {
        if (app.sheet.kind != SHEET_NONE)
            sheet_message(m);
    } else {
        switch (m->msg) {
        case MSG_START:
            kui_act(kui_app_ui(a), kz_list_id(), KUI_ACT_FOCUS, KUI_SOURCE_PROGRAM, 0);
            if (starting != NULL)
                begin(starting);
            starting = NULL;
            break;
        case MSG_KEYS:
            key_message(m);
            break;
        case MSG_CLOSE:
            app.quit = true;
            break;
        case MSG_TOOL:
            if (m->value >= 0 && m->value < TOOL_COUNT)
                run_tool((enum tool)m->value);
            break;
        case MSG_ROW:
            if (app.sheet.kind == SHEET_NONE)
                list_message(m);
            break;
        case MSG_JOB:
            poll_job();
            break;
        case MSG_STATUS_GONE:
            if (m->value == app.status_timer) {
                app.status[0] = '\0';
                app.status_timer = 0;
            }
            break;
        case MSG_CHOSEN:
            if (m->what == KUI_WHAT_CHOSEN)
                chosen(m);
            break;
        default:
            break;
        }
    }
    if (app.quit)
        kui_quit(a, 0);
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

/* Before the first frame: the app's handle for timers, watches and the
 * chooser, then MSG_START (the list gets the keys, the work begins). */
int kz_setup(kui_app *a, void *user)
{
    (void)user;
    app.kui = a;
    return kui_post(a, MSG_START, 0);
}

static int run(struct start_args *args)
{
    app.focus = -1;
    app.mode = args->mode;
    find_home();
    if (pipe_create(app.wake, PIPE_NONBLOCK) < 0)
        app.wake[0] = app.wake[1] = -1;
    starting = args;
    bool small = args->mode == START_EXTRACT_HERE;
    struct kui_app_def def = {
        .size = sizeof def, .title = "Kondensar", .icon = "archive",
        .width = small ? 560 : WINDOW_W, .height = small ? 300 : WINDOW_H, .resizable = true,
        .state = &app, .view = kz_view, .update = kz_update, .keys_msg = MSG_KEYS,
        .close_msg = MSG_CLOSE, .setup = kz_setup,
    };
    int r = kui_run_app(&def);
    app.kui = NULL;                     /* gone with kui_run_app */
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
    if (app.wake[0] >= 0) {
        handle_close(app.wake[0]);
        handle_close(app.wake[1]);
    }
    if (r < 0) {
        printf("kondensar-app: can't open a window: %s\n", error_name(r));
        return 1;
    }
    return 0;
}

/* ------------------------------------------------------ golden scenes -- */

/* The window in fixed states, described by kz_view and drawn by the
 * toolkit with no window (kui_app_create, as kui_run would draw it).
 * Whatever the scenes changed is put back as a fresh start, so the
 * scenes can run in any order. */
int kzapp_scene(int which, struct gfx_surface *s, const char *archive)
{
    close_archive();
    memset(&app.sheet, 0, sizeof app.sheet);
    app.status[0] = '\0';
    int result = 0;
    if (which >= 1) {
        kz_archive *a = NULL;
        struct kz_result r;
        if (kz_open(archive, NULL, &a, &r) != KZ_OK) {
            result = -1;
        } else {
            install_archive(a, archive);
            toggle_folder(0, 1);        /* the first folder, open */
            choose_row(1);              /* the second row, chosen */
        }
    }
    if (which == 2 && result == 0)
        message(FOR_NOTHING, "Extracted", "3 files were extracted to /home/ana/Downloads.");
    if (result == 0) {
        struct kui_app_def def = { .size = sizeof def, .state = &app, .view = kz_view,
                                   .update = kz_update };
        kui_app *a = NULL;
        result = kui_app_create(&def, &a);
        if (result == 0 && which == 3) {
            /* the archive at 150% text (K583): what the runner does
             * when the person chose that size */
            struct kui_choices k = *kui_get_choices(kui_app_ui(a));
            k.text_size = 150;
            int f = kui_app_follow(a, &k, NULL);
            result = f < 0 ? f : 0;
        }
        if (result == 0)
            result = kui_app_frame(a, s->width, s->height);
        if (result == 0) {
            kui_act(kui_app_ui(a), kz_list_id(), KUI_ACT_FOCUS, KUI_SOURCE_PROGRAM, 0);
            struct kui_event none = { .size = sizeof none };
            kui_app_event(a, &none);
            result = kui_app_frame(a, s->width, s->height);
        }
        if (result == 0)
            kui_paint(kui_app_ui(a), s, true);
        kui_app_destroy(a);
    }
    close_archive();
    memset(&app.sheet, 0, sizeof app.sheet);
    return result < 0 ? -1 : 0;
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

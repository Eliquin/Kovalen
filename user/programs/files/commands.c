/*
 * commands.c - what can be done in the explorer: the commands (new,
 * rename, star, cut / copy / paste, move to Trash, delete, restore, empty
 * the Trash...), the work they start (THE JOB), drag and drop, the
 * drives (eject, mount, noticing them come and go), and the right-click
 * menus.
 *
 * Every command is one function here, called the same way from a key,
 * a menu item, a toolbar button or an agent's press of the window's
 * command (view.c's commands(): kui_command, named for the meaning tree).
 * What only the person may do - deleting, emptying the Trash, moving to
 * the Trash, running a program, opening a terminal, installing an app,
 * pasting into a folder that belongs to another account - is
 * KUI_PERSON_ONLY in every place it is offered (command_person_only),
 * and the code that does it checks again (app.agent: the message being
 * handled came from an agent), so no path around the gate is left.
 *
 * Copying, moving and deleting run as kui tasks (jobs.c's file_job_run
 * on a worker thread), one at a time; the window goes on as usual, a
 * timer shows the progress in the status bar, and Esc cancels. Delete's
 * counting (before it asks) and ejecting are tasks too: nothing here
 * blocks the window on a disk.
 */
#include "files.h"
#include "system_prefs.h"
#include "transfer/client.h"

#define JOB_SHOW_MS     100
#define JOB_MESSAGE_MS  2500    /* another message stays this long over it */

/* ---------------------------------------------------------- progress -- */

/* The status bar's line about long work: "Copying photo.jpg ...  42%: 1.2
 * GB of 2.9 GB, 310 files.  Esc to cancel" (with a total, a copy says
 * how much of it is done). */
static void progress_line(const char *verb, const char *name, unsigned files, uint64_t bytes,
                          uint64_t total, char *out, size_t size)
{
    char done[32];
    format_bytes_short(bytes, done, sizeof done);
    if (total > 0 && strcmp(verb, "Copying") == 0) {
        char all[32];
        format_bytes_short(total, all, sizeof all);
        unsigned percent = bytes >= total ? 100 : (unsigned)(bytes * 100 / total);
        snprintf(out, size, "%s %.100s ...   %u%%: %s of %s, %u files.   Esc to cancel", verb,
                 name, percent, done, all, files);
    } else if (strcmp(verb, "Counting") == 0) {
        snprintf(out, size, "Counting %.100s ...   %u files so far.   Esc to cancel", name,
                 files);
    } else {
        snprintf(out, size, "%s %.100s ...   %u files, %s done.   Esc to cancel", verb, name,
                 files, done);
    }
}

/* "3 folders and 25 files", "1 folder", "25 files", "nothing": counts in
 * words, leaving out a count of zero. */
static void count_text(unsigned folders, unsigned files, char *out, size_t size)
{
    if (folders > 0 && files > 0)
        snprintf(out, size, "%u folder%s and %u file%s", folders, folders == 1 ? "" : "s",
                 files, files == 1 ? "" : "s");
    else if (folders > 0)
        snprintf(out, size, "%u folder%s", folders, folders == 1 ? "" : "s");
    else if (files > 0)
        snprintf(out, size, "%u file%s", files, files == 1 ? "" : "s");
    else
        strlcpy(out, "nothing", size);
}

/* "1 item", "12 items": what transferk counts (files and folders). */
static void items_text(unsigned n, char *out, size_t size)
{
    snprintf(out, size, "%u item%s", n, n == 1 ? "" : "s");
}

/*
 * Some of a job waits for the person in Transfers (a name that is taken,
 * a file that failed), or the job paused (a full disk, or the person
 * paused it there): say so after `done` and open the Transfers window,
 * where each one is decided (TR4). true: said - the caller says nothing
 * more.
 */
static bool tell_waiting(const struct file_job *j, const char *done)
{
    if (j->waiting == 0 && !j->paused)
        return false;
    char text[sizeof app.status];
    if (j->paused)
        snprintf(text, sizeof text, "%s Paused: %.120s. It goes on from Transfers.", done,
                 j->paused_why);
    else
        snprintf(text, sizeof text, "%s %u wait%s for you in Transfers.", done, j->waiting,
                 j->waiting == 1 ? "s" : "");
    set_status(text, false);
    if (!file_jobs_testing()) {
        int err = tc_show_window();
        if (err < 0)
            files_log("can't open the Transfers window: %s", error_name(err));
    }
    return true;
}

/* A summary of a report for a message box: the counts, then the lines. */
static void report_text(const struct op_report *r, const char *headline, char *out,
                        size_t size)
{
    size_t n = (size_t)snprintf(out, size, "%s", headline);
    for (int i = 0; i < REPORT_LINES && n < size; i++)
        if (r->lines[i][0] != '\0')
            n += (size_t)snprintf(out + n, size - n, "\n\n%s", r->lines[i]);
    if (r->failures > REPORT_LINES && n < size)
        snprintf(out + n, size - n, "\n\n... and %u more problems.", r->failures - REPORT_LINES);
}

/* An agent asked for what only the person may do: refuse, saying which
 * rule decided (docs/AI.md 3.1: clear refusals). true if refused. */
bool agent_refused(const char *what)
{
    if (!app.agent)
        return false;
    char text[sizeof app.status];
    snprintf(text, sizeof text, "Refused: %s is the person's to do (an agent asked; "
             "Files lets only the person do it).", what);
    files_log("an agent asked to %s: refused (person only)", what);
    set_status(text, true);
    return true;
}

/* ------------------------------------------------------------ the job -- */

/*
 * The job: copying, moving or deleting, as a kui task (jobs.c), one at a
 * time: `job` is it, from job_begin until the window has read its
 * results (job_finish, once its task's message came and no box or menu
 * is open: the answer may be a box, and a menu belongs to the listing a
 * reload replaces). A second paste or delete is refused (job_busy) - one
 * job at a time keeps one status bar honest.
 */
static struct file_job *job;
static int job_task, job_timer;
static bool job_ended;                  /* its message came: finish it    */
static char job_line[sizeof app.status];  /* the progress line shown last   */

bool job_running(void)
{
    return job != NULL;
}

/* Is a job running? Then say so (`what` was refused) and true. */
static bool job_busy(const char *what)
{
    if (job == NULL)
        return false;
    char text[sizeof app.status];
    snprintf(text, sizeof text, "%s must wait: Files is still busy with the work before it "
             "(Esc on the list cancels that).", what);
    set_status(text, true);
    return true;
}

/* The job's progress in the status bar - unless another message came
 * meanwhile (a Copy, a rename's...): that one is left up for a while. */
static void show_job_progress(void)
{
    struct file_job_progress p;
    file_job_progress(job, &p);
    char text[sizeof app.status];
    if (file_job_cancelling(job))
        strlcpy(text, "Cancelling ...", sizeof text);
    else if (p.verb[0] == '\0')
        strlcpy(text, "Starting ...   Esc to cancel", sizeof text);
    else
        progress_line(p.verb, p.current, p.files, p.bytes, p.total, text, sizeof text);
    uint64_t now = uptime_ms();
    bool other = app.status[0] != '\0' && strcmp(app.status, job_line) != 0 &&
                 now + STATUS_SHOW_MS < app.status_until + JOB_MESSAGE_MS;
    strlcpy(job_line, text, sizeof job_line);
    if (!other)
        show_progress(text);
}

static int64_t job_work(void *data, const kui_task *task)
{
    struct file_job *j = data;
    if (kui_task_cancelled(task))
        file_job_cancel(j);
    return file_job_run(j);
}

/* Start `j` (filled in by the caller). On failure nothing was done: say
 * so and free it. */
static void job_begin(struct file_job *j)
{
    if (j == NULL) {
        set_status("Not enough memory to start that.", true);
        return;
    }
    int id = app.kapp != NULL ? kui_task_start(app.kapp, MSG_JOB_DONE, job_work, j) : -ENOSYS;
    if (id < 0) {
        files_log("could not start the work as a task: %s", error_name(id));
        char text[200];
        snprintf(text, sizeof text, "Files could not start the work (%s). Nothing was "
                 "changed.", error_name(id));
        dialog_message("Files", text);
        file_job_free(j);
        return;
    }
    job = j;
    job_task = id;
    job_ended = false;
    job_line[0] = '\0';
    job_timer = files_timer(MSG_JOB_TICK, JOB_SHOW_MS, true);
    show_job_progress();
}

/* Esc on the list: stop the job (it ends at the next file or 64 KiB). */
bool job_cancel(void)
{
    if (job == NULL || job_ended)
        return false;
    file_job_cancel(job);
    kui_task_cancel(app.kapp, job_task);
    show_job_progress();
    return true;
}

/* Whose change is being recorded (UNDO, below): a new one, an undo or a
 * redo - which list its record goes to (undo_add). note_role is ROLE_NEW
 * except while an undo's or redo's change is recorded: around its rename,
 * or while its job's end is handled (job_finish takes job_role). */
enum undo_role { ROLE_NEW, ROLE_UNDO, ROLE_REDO };
static enum undo_role note_role = ROLE_NEW, job_role = ROLE_NEW;
static int note_label, job_label;       /* enum undo_kind: the record's */
static void finish_transfer(struct file_job *j);
static void count_tick_now(void);
static void finish_delete(struct file_job *j);
static void finish_trash(struct file_job *j);
static void finish_restore(struct file_job *j);
static void finish_empty_trash(struct file_job *j);

static void job_finish(void)
{
    struct file_job *j = job;
    job = NULL;
    job_task = 0;
    job_ended = false;
    files_timer_stop(&job_timer);
    clear_status_if(job_line);
    note_role = job_role;               /* its record's list (UNDO) */
    note_label = job_label;
    switch (j->kind) {
    case FILE_JOB_TRANSFER:    finish_transfer(j); break;
    case FILE_JOB_DELETE:      finish_delete(j); break;
    case FILE_JOB_TRASH:       finish_trash(j); break;
    case FILE_JOB_RESTORE:     finish_restore(j); break;
    case FILE_JOB_EMPTY_TRASH: finish_empty_trash(j); break;
    }
    note_role = job_role = ROLE_NEW;
    file_job_free(j);
}

/* MSG_JOB_DONE: the job's task returned. */
void job_done(const struct kui_msg *m)
{
    if (job == NULL || (int)m->last != job_task) {
        files_log("internal: a job's end with no job (task %ld)", (long)m->last);
        return;
    }
    job_ended = true;
    if (!dialog_open() && !menu_is_open())
        job_finish();                   /* else after the box (run_pending) */
}

/* MSG_JOB_TICK: its progress. */
void job_tick(void)
{
    if (job != NULL && !job_ended)
        show_job_progress();
    count_tick_now();
}

/* --------------------------------------------------------- commands -- */

static char pending_path[FILE_PATH_MAX];       /* rename: the item         */

/*
 * UNDO and REDO (Ctrl+Z and Ctrl+Y, and "Undo ..." / "Redo ..." at the
 * top of the folder's menu), as in Windows' File Explorer: the last
 * changes made in this window can be taken back, newest first - a rename
 * (renamed back), a move (moved back under the old names, each into the
 * folder it came from, also when they came from several: Recent,
 * Starred), a move to the Trash and a restore (restored, or moved to the
 * Trash again), a copy and a new file or folder (moved to the Trash: an
 * undo never deletes anything for good, so what it took away is still in
 * the Trash). Deleting for good and emptying the Trash can't be undone,
 * and their question says so.
 *
 * A record says where things are now and where they go back - which is
 * also how the record of an undo is made: undoing is itself a change,
 * recorded the same way, and that record is what Redo runs (undoing a
 * copy moves it to the Trash; redoing it restores it). Undo puts its
 * record on the redo list, Redo puts its record back on the undo list,
 * and any new change empties the redo list, as Windows does. Each record
 * keeps the change it stands for (`label`) for the menu's words.
 *
 * Nothing in a record is trusted when it is used: each thing is looked
 * for again (undo_id), and what isn't where the record says is reported
 * (the job's report, or the rename's message), never guessed at.
 * Records are bounded: UNDO_MAX on each list, UNDO_ITEMS_MAX things each
 * (a bigger change is not offered for undo; the log says so), and
 * UNDO_FOLDERS_MAX folders a record's things may be spread over. Only
 * this window's own changes are recorded, and they live as long as it
 * does (a shared, saved undo log would be the system's: PLAN.md K550).
 *
 * An agent may undo or redo what takes nothing away (renames, moves,
 * restores); one that moves things to the Trash is the person's, like
 * Move to Trash (command_person_only(CMD_UNDO / CMD_REDO) and
 * undo_run check it).
 */
#define UNDO_MAX         8
#define UNDO_ITEMS_MAX   4096

/* What reversing a record does is fixed by its kind:
 *   RENAME   rename now -> back           MOVE     move now -> back
 *   TRASH    restore from the Trash       RESTORE  move to the Trash
 *   COPY, NEW  move to the Trash (what was made) */
enum undo_kind { UNDO_RENAME, UNDO_MOVE, UNDO_COPY, UNDO_TRASH, UNDO_NEW, UNDO_RESTORE };

/*
 * What a thing was when its change was recorded, so that an undo acts on
 * THAT thing and not on whatever has its name by then (a copy deleted and
 * another file saved under the same name must not go to the Trash). The
 * kernel's struct file_info has no file number, so the identity is what
 * it does have: the kind, the creation time (a new file gets its own),
 * and for a file its size and modification time. A folder's own times
 * change as its contents do, so for a folder only kind and creation time
 * count. Anything that differs refuses the undo, saying which item. What
 * a file system can't tell (created 0) is not held against it.
 */
struct undo_id {
    bool     known;                     /* lstat worked when recorded       */
    uint32_t type;
    uint64_t size;
    int64_t  modified, created;
};

static void undo_id_take(struct undo_id *id, const char *path)
{
    struct file_info info;
    memset(id, 0, sizeof *id);
    if (file_lstat(path, &info) < 0)
        return;
    id->known = true;
    id->type = info.type;
    id->size = info.size;
    id->modified = info.modified;
    id->created = info.created;
}

/* Is `path` still the thing `id` describes? */
static bool undo_id_same(const struct undo_id *id, const char *path)
{
    struct file_info info;
    if (!id->known || file_lstat(path, &info) < 0 || info.type != id->type)
        return false;
    if (id->created != 0 && info.created != id->created)
        return false;
    if (info.type == FILE_TYPE_DIR)
        return true;
    return info.size == id->size && info.modified == id->modified;
}

struct undo {
    enum undo_kind kind;                /* what reversing it does (above)  */
    enum undo_kind label;               /* the change it stands for (menu) */
    char   now_folder[FILE_PATH_MAX];   /* where they are now (TRASH: the */
                                        /* Trash's files folder)           */
    char   back_folder[FILE_PATH_MAX];  /* where they go back (TRASH: the */
                                        /* Trash itself, for its notes)    */
    char (*now)[FILE_NAME_MAX];         /* their names where they are now  */
    char (*back)[FILE_NAME_MAX];        /* RENAME, MOVE: their old names   */
    char (*now_dirs)[FILE_PATH_MAX];    /* per thing, when they are in    */
                                        /* several folders (else NULL)     */
    char (*back_dirs)[FILE_PATH_MAX];   /* MOVE: per thing, when they go  */
                                        /* back to several (else NULL)     */
    struct undo_id *ids;                /* what each one was when recorded */
    size_t count;
};

struct undo_list {
    struct undo r[UNDO_MAX];            /* oldest first                    */
    int count;
};
static struct undo_list undos, redos;


static void undo_free(struct undo *u)
{
    free(u->now);
    free(u->back);
    free(u->now_dirs);
    free(u->back_dirs);
    free(u->ids);
    memset(u, 0, sizeof *u);
}

/* Drop the newest record of `l` (it was used, or came out empty). */
static void undo_pop(struct undo_list *l)
{
    if (l->count > 0)
        undo_free(&l->r[--l->count]);
}

static void undo_clear(struct undo_list *l)
{
    while (l->count > 0)
        undo_pop(l);
}

/* Where thing `i` of `u` is now, and the folder it goes back to. */
static const char *undo_now_dir(const struct undo *u, size_t i)
{
    return u->now_dirs != NULL ? u->now_dirs[i] : u->now_folder;
}

static const char *undo_back_dir(const struct undo *u, size_t i)
{
    return u->back_dirs != NULL ? u->back_dirs[i] : u->back_folder;
}

/* Do all `count` paths have the same folder? (Its name goes to `common`.) */
static bool same_parent(char (*paths)[FILE_PATH_MAX], size_t count, char *common)
{
    common[0] = '\0';
    for (size_t i = 0; i < count; i++) {
        char parent[FILE_PATH_MAX];
        path_parent(paths[i], parent);
        if (i == 0)
            strlcpy(common, parent, FILE_PATH_MAX);
        else if (strcmp(common, parent) != 0)
            return false;
    }
    return true;
}

/* Split `paths` into a common folder (`folder`), or per-thing folders
 * (*dirs, malloc'ed) when they differ; the names go to `names`. False:
 * no memory (said in the log). */
static bool undo_split(char (*paths)[FILE_PATH_MAX], size_t count, char *folder,
                       char (**dirs)[FILE_PATH_MAX], char (*names)[FILE_NAME_MAX])
{
    if (!same_parent(paths, count, folder)) {
        folder[0] = '\0';
        *dirs = calloc(count, FILE_PATH_MAX);
        if (*dirs == NULL) {
            files_log("no memory to remember an undo");
            return false;
        }
        for (size_t i = 0; i < count; i++)
            path_parent(paths[i], (*dirs)[i]);
    }
    for (size_t i = 0; i < count; i++)
        strlcpy(names[i], path_name(paths[i]), FILE_NAME_MAX);
    return true;
}

/*
 * Record a change of `count` things that are now at `now` (full paths)
 * and, for a rename or a move, came from `back`; for TRASH, `trash` is
 * the Trash. The record goes on the list note_role says: a new change
 * on the undo list (the redo list is emptied: it no longer follows from
 * what is there), an undo's on the redo list, a redo's on the undo list
 * - the oldest is dropped when the list is full. Too big, or no memory:
 * the change just can't be undone (the log says so).
 */
static void undo_add(enum undo_kind kind, char (*now)[FILE_PATH_MAX],
                     char (*back)[FILE_PATH_MAX], size_t count, const char *trash)
{
    struct undo_list *l = note_role == ROLE_UNDO ? &redos : &undos;
    if (note_role == ROLE_NEW)
        undo_clear(&redos);
    if (count == 0)
        return;
    if (count > UNDO_ITEMS_MAX) {
        files_log("%lu items changed at once: more than Undo keeps (%d)", (unsigned long)count,
                  UNDO_ITEMS_MAX);
        return;
    }
    struct undo u;
    memset(&u, 0, sizeof u);
    u.kind = kind;
    u.label = note_role == ROLE_NEW ? kind : (enum undo_kind)note_label;
    u.count = count;
    u.now = calloc(count, FILE_NAME_MAX);
    u.back = back != NULL ? calloc(count, FILE_NAME_MAX) : NULL;
    u.ids = calloc(count, sizeof *u.ids);
    if (u.now == NULL || (back != NULL && u.back == NULL) || u.ids == NULL ||
        !undo_split(now, count, u.now_folder, &u.now_dirs, u.now) ||
        (back != NULL && !undo_split(back, count, u.back_folder, &u.back_dirs, u.back))) {
        if (u.now == NULL || u.ids == NULL || (back != NULL && u.back == NULL))
            files_log("no memory to remember an undo");
        undo_free(&u);
        return;
    }
    if (kind == UNDO_TRASH)
        strlcpy(u.back_folder, trash, sizeof u.back_folder);
    for (size_t i = 0; i < count; i++)
        undo_id_take(&u.ids[i], now[i]);
    if (l->count == UNDO_MAX) {
        undo_free(&l->r[0]);
        memmove(&l->r[0], &l->r[1], (UNDO_MAX - 1) * sizeof l->r[0]);
        l->count--;
    }
    l->r[l->count++] = u;
}

/* `from` was renamed to `to` (one folder). */
static void undo_note_rename(const char *from, const char *to)
{
    char now[1][FILE_PATH_MAX], back[1][FILE_PATH_MAX];
    strlcpy(now[0], to, FILE_PATH_MAX);
    strlcpy(back[0], from, FILE_PATH_MAX);
    undo_add(UNDO_RENAME, now, back, 1, NULL);
}

/* `path` was made (New folder, New text file). */
static void undo_note_new(const char *path)
{
    char now[1][FILE_PATH_MAX];
    strlcpy(now[0], path, FILE_PATH_MAX);
    undo_add(UNDO_NEW, now, NULL, 1, NULL);
}

/* A transfer, a move to the Trash or a restore has finished: record what
 * got there completely (where it is now, and for a move where from). */
static void undo_note_job(const struct file_job *j)
{
    /* Part of it waits in Transfers, or it paused: what it did isn't
     * settled yet, so nothing is recorded (Transfers has the job). */
    if (j->waiting > 0 || j->paused) {
        if (note_role == ROLE_NEW)
            undo_clear(&redos);
        return;
    }
    enum undo_kind kind;
    switch (j->kind) {
    case FILE_JOB_TRANSFER: kind = j->move ? UNDO_MOVE : UNDO_COPY; break;
    case FILE_JOB_TRASH:    kind = UNDO_TRASH; break;
    case FILE_JOB_RESTORE:  kind = UNDO_RESTORE; break;
    default:                return;
    }
    if ((kind != UNDO_RESTORE && j->landed == NULL) ||
        (kind == UNDO_RESTORE && j->restored == NULL))
        return;
    size_t done = 0;
    for (size_t i = 0; i < j->count; i++)
        done += j->done[i] && (kind == UNDO_RESTORE ? j->restored[i][0] : j->landed[i][0]) != '\0';
    if (done == 0) {
        if (note_role == ROLE_NEW)
            undo_clear(&redos);         /* still a new change (or an attempt) */
        return;
    }
    if (done > UNDO_ITEMS_MAX) {
        undo_add(kind, NULL, NULL, done, NULL);     /* says so, keeps nothing */
        return;
    }
    char (*now)[FILE_PATH_MAX] = calloc(done, FILE_PATH_MAX);
    char (*back)[FILE_PATH_MAX] = kind == UNDO_MOVE ? calloc(done, FILE_PATH_MAX) : NULL;
    if (now == NULL || (kind == UNDO_MOVE && back == NULL)) {
        files_log("no memory to remember an undo");
        free(now);
        free(back);
        return;
    }
    size_t n = 0;
    for (size_t i = 0; i < j->count && n < done; i++) {
        if (!j->done[i])
            continue;
        int err = 0;
        if (kind == UNDO_RESTORE) {
            if (j->restored[i][0] == '\0')
                continue;
            strlcpy(now[n], j->restored[i], FILE_PATH_MAX);
        } else {
            if (j->landed[i][0] == '\0')
                continue;
            const char *folder = kind == UNDO_TRASH ? j->trash_files
                                 : j->dests != NULL ? j->dests[i] : j->dest;
            err = path_join(folder, j->landed[i], now[n]);
        }
        if (err == 0 && back != NULL)
            strlcpy(back[n], j->paths[i], FILE_PATH_MAX);
        if (err == 0)
            n++;
    }
    undo_add(kind, now, back, n, j->trash);
    free(now);
    free(back);
}

static const char *undo_words(enum undo_kind k, bool redo)
{
    switch (k) {
    case UNDO_RENAME:  return redo ? "Redo rename" : "Undo rename";
    case UNDO_MOVE:    return redo ? "Redo move" : "Undo move";
    case UNDO_COPY:    return redo ? "Redo copy" : "Undo copy";
    case UNDO_TRASH:   return redo ? "Redo move to Trash" : "Undo move to Trash";
    case UNDO_NEW:     return redo ? "Redo new item" : "Undo new item";
    case UNDO_RESTORE: return redo ? "Redo restore" : "Undo restore";
    }
    return NULL;
}

/* What Ctrl+Z / Ctrl+Y would do now, for the menu ("Undo rename",
 * "Redo move"); NULL: nothing. */
const char *undo_label(void)
{
    return undos.count > 0 ? undo_words(undos.r[undos.count - 1].label, false) : NULL;
}

const char *redo_label(void)
{
    return redos.count > 0 ? undo_words(redos.r[redos.count - 1].label, true) : NULL;
}

/* Would using the newest record of `l` move things to the Trash (the
 * person's to do)? */
static bool undo_trashes(const struct undo_list *l)
{
    if (l->count == 0)
        return false;
    enum undo_kind k = l->r[l->count - 1].kind;
    return k == UNDO_COPY || k == UNDO_NEW || k == UNDO_RESTORE;
}
static bool can_change_here(void)
{
    if (app.mode != MODE_FOLDER) {
        dialog_message("Can't change this page", "Recent and Starred only show files that "
                       "are elsewhere: open a folder to add things to it.");
        return false;
    }
    const char *problem = app.scene ? NULL : folder_write_problem(app.list.path);
    if (problem != NULL) {
        dialog_message("Can't change this folder", problem);
        return false;
    }
    return true;
}

/* Can the folder holding `path` be changed (rename, delete...)? */
static bool can_change_parent_of(const char *path)
{
    char parent[FILE_PATH_MAX];
    path_parent(path, parent);
    const char *problem = folder_write_problem(parent);
    if (problem != NULL) {
        dialog_message("Can't change this folder", problem);
        return false;
    }
    return true;
}

/* Remove spaces around a typed name (in place). */
static char *trim(char *text)
{
    while (*text == ' ')
        text++;
    size_t n = strlen(text);
    while (n > 0 && text[n - 1] == ' ')
        text[--n] = '\0';
    return text;
}

static bool new_file_is_folder;
/* The self-test's: called just before New file / New folder creates
 * `path` (another program making the name in that moment). */
void (*files_test_before_create)(const char *path);

static bool new_item_done(int button, const char *typed)
{
    if (button != 0)
        return true;
    char text[DIALOG_FIELD_MAX];
    strlcpy(text, typed, sizeof text);
    char *name = trim(text);
    const char *problem = name_problem(name);
    if (problem != NULL) {
        dialog_set_error(problem);
        return false;
    }
    char path[FILE_PATH_MAX];
    if (path_join(app.list.path, name, path) < 0) {
        dialog_set_error("That name makes the path too long.");
        return false;
    }
    int err;
    if (files_test_before_create != NULL)
        files_test_before_create(path);
    if (new_file_is_folder) {
        err = dir_create(path);
    } else {
        /* Made here or not at all (audit 18 F11): a file another program
         * made under that name since the name was typed - or a link left
         * there - is never opened and taken as ours (Undo would then move
         * their file to the Trash). */
        int h = file_open(path, FILE_WRITE | FILE_CREATE | FILE_EXCLUSIVE | FILE_NOFOLLOW);
        err = h < 0 ? h : handle_close(h);
        if (err == -ELOOP)
            err = -EEXIST;              /* a link by that name: it is taken */
    }
    if (err == -EEXIST) {
        dialog_set_error("There is already a file or folder with that name.");
        return false;
    }
    if (err < 0) {
        char message[200];
        snprintf(message, sizeof message, "The %s couldn't be created: %s.",
                 new_file_is_folder ? "folder" : "file", error_name(err));
        dialog_set_error(message);
        return false;
    }
    files_activity("made %s %s", new_file_is_folder ? "the folder" : "the file", path);
    undo_note_new(path);
    const char *names[1] = { name };
    reload(names, 1);
    return true;
}

static void new_item(bool folder)
{
    if (!can_change_here())
        return;
    new_file_is_folder = folder;
    const char *base = folder ? "New folder" : "New text file.txt";
    char path[FILE_PATH_MAX];
    const char *initial = base;
    if (free_destination(app.list.path, base, folder, false, path) == 0)
        initial = path_name(path);
    size_t select_to = strlen(initial);
    const char *ext = folder ? "" : name_extension(initial);
    if (ext[0] != '\0')
        select_to = (size_t)(ext - initial) - 1;
    dialog_input(folder ? "New folder" : "New text file",
                 folder ? "Name of the new folder:" : "Name of the new file:", initial,
                 select_to, new_item_done);
}

/* Does folder `dir` hold an entry named exactly `name` - byte for byte,
 * not "the same but for case"? A case-only rename ("a.txt" -> "A.txt")
 * can't use lstat to see whether the new name is taken: on a volume that
 * ignores case (FAT, exFAT, NTFS) lstat finds the item itself, while on
 * ext4, which tells case apart, "A.txt" may be ANOTHER file - and a
 * rename onto it would replace it. The folder's own list says which.
 * When the folder can't be read, the answer is "taken" (refuse, safe). */
static bool name_taken_exactly(const char *dir, const char *name)
{
    struct listing l;
    memset(&l, 0, sizeof l);
    if (listing_load(&l, dir) < 0)
        return true;
    bool found = false;
    for (size_t i = 0; i < l.count && !found; i++)
        found = strcmp(item_name(&l, &l.items[i]), name) == 0;
    listing_free(&l);
    return found;
}

static bool rename_done(int button, const char *typed)
{
    if (button != 0)
        return true;
    char text[DIALOG_FIELD_MAX];
    strlcpy(text, typed, sizeof text);
    char *name = trim(text);
    /* A shortcut is renamed by the name it shows: its extension (hidden
     * in the box) stays on, so it stays a shortcut. */
    char with[FILE_NAME_MAX];
    if (shortcut_rename_name(path_name(pending_path), name, with, sizeof with) < 0) {
        dialog_set_error("That name is too long.");
        return false;
    }
    name = with;
    if (strcmp(name, path_name(pending_path)) == 0)
        return true;                    /* unchanged */
    const char *problem = name_problem(name);
    if (problem != NULL) {
        dialog_set_error(problem);
        return false;
    }
    char parent[FILE_PATH_MAX], target[FILE_PATH_MAX];
    path_parent(pending_path, parent);
    if (path_join(parent, name, target) < 0) {
        dialog_set_error("That name makes the path too long.");
        return false;
    }
    struct file_info info;
    /* Exists already - unless only the case changes ("a.txt" -> "A.txt":
     * on a volume that ignores case, the name finds the item itself). */
    const char *old_name = path_name(pending_path);
    bool case_only = strlen(name) == strlen(old_name) &&
                     name_starts_with(name, old_name, strlen(old_name));
    if (case_only ? name_taken_exactly(parent, name) : file_lstat(target, &info) == 0) {
        dialog_set_error("There is already a file or folder with that name.");
        return false;
    }
    int err = file_rename(pending_path, target);
    if (err < 0) {
        char message[200];
        if (err == -EBUSY)
            snprintf(message, sizeof message, "It's in use (open in a program): close it "
                     "first.");
        else
            snprintf(message, sizeof message, "It couldn't be renamed: %s.", error_name(err));
        dialog_set_error(message);
        return false;
    }
    files_activity("renamed %s to %s", pending_path, name);
    undo_note_rename(pending_path, target);
    /* A starred item keeps its star under the new name. */
    if (is_starred(pending_path)) {
        set_starred(pending_path, false);
        set_starred(target, true);
    }
    const char *names[1] = { name };
    reload(names, 1);
    return true;
}

static void rename_item(void)
{
    long i = primary_item();
    if (i < 0 || item_path(&app.list, &app.list.items[i], pending_path) < 0)
        return;
    if (path_is_top_level(pending_path)) {
        dialog_message("Rename", "The folders right under / are volumes: they can't be "
                       "renamed.");
        return;
    }
    if (!can_change_parent_of(pending_path))
        return;
    const struct item *it = &app.list.items[i];
    const char *name = item_name(&app.list, it);
    /* Select the name without its extension, like Explorer, so typing
     * replaces just the name. */
    size_t select_to = strlen(name);
    const char *ext = name_extension(name);
    if (it->kind == KIND_SHORTCUT) {
        char shown[FILE_NAME_MAX];      /* the name it shows, all of it */
        shortcut_display_name(name, shown, sizeof shown);
        dialog_input("Rename", "New name:", shown, strlen(shown), rename_done);
        return;
    }
    if (it->kind != KIND_FOLDER && ext[0] != '\0')
        select_to = (size_t)(ext - name) - 1;
    dialog_input("Rename", "New name:", name, select_to, rename_done);
}

/*
 * DELETING
 * Delete (the key, or "Move to Trash") moves the selection to the Trash:
 * nothing is lost, so nothing is asked. Shift+Delete, "Delete
 * permanently", and Delete inside the Trash remove things for good -
 * after a question that says exactly what will go (counted first, as a
 * task: a big folder takes a while). Emptying the Trash asks too. The
 * paths are kept here between the question and the answer; the work
 * itself runs after the box has closed (run_pending).
 */
enum pending_kind { PENDING_NONE, PENDING_DELETE, PENDING_EMPTY_TRASH };
static char (*delete_paths)[FILE_PATH_MAX];
static size_t delete_count;
static enum pending_kind pending_work;
static bool pending_confirmed;

static void forget_delete(void)
{
    free(delete_paths);
    delete_paths = NULL;
    delete_count = 0;
    pending_work = PENDING_NONE;
    pending_confirmed = false;
}

static bool delete_answer(int button, const char *text)
{
    (void)text;
    if (button == 0 && !app.agent)
        pending_confirmed = true;       /* done in run_pending, box closed */
    else
        forget_delete();
    return true;
}

/* None of `paths` is a volume (they can't be deleted or trashed). */
static bool none_is_volume(const char *verb)
{
    for (size_t i = 0; i < delete_count; i++)
        if (path_is_root(delete_paths[i]) || path_is_top_level(delete_paths[i])) {
            char message[200];
            snprintf(message, sizeof message, "The folders right under / are volumes: they "
                     "can't be %s.", verb);
            dialog_message("Files", message);
            return false;
        }
    return true;
}

/* Delete's count, before it asks: a task over paths of its OWN
 * (counting.paths, handed over from delete_paths when it starts and back
 * when its message comes). Other work may free delete_paths meanwhile
 * (forget_delete), so the worker and counted() never read those; and
 * other work on the Trash waits for the count anyway (count_busy). */
static struct count_work {
    char   (*paths)[FILE_PATH_MAX];
    size_t   count;
    struct tree_count total;
    int      error;
    volatile uint32_t cancel;
    volatile uint32_t files;            /* counted so far (progress)    */
    volatile uint32_t at;               /* the path being counted       */
} counting;
static int count_task, count_timer;
static bool count_running;

static bool count_progress(void *context, const struct op_report *r, const char *verb,
                           const char *current)
{
    (void)r;
    (void)verb;
    (void)current;
    struct count_work *w = context;
    return __atomic_load_n(&w->cancel, __ATOMIC_ACQUIRE) == 0;
}

static int64_t count_work(void *data, const kui_task *task)
{
    struct count_work *w = data;
    struct op_context ctx = { count_progress, w, uptime_ms() };
    int error = 0;
    for (size_t i = 0; i < w->count && error == 0; i++) {
        if (kui_task_cancelled(task))
            __atomic_store_n(&w->cancel, 1, __ATOMIC_RELEASE);
        __atomic_store_n(&w->at, (uint32_t)i, __ATOMIC_RELAXED);
        struct tree_count one = { 0, 0, 0 };
        error = tree_count(w->paths[i], &one, &ctx);
        w->total.files += one.files;
        w->total.folders += one.folders;
        w->total.bytes += one.bytes;
        __atomic_store_n(&w->files, w->total.files, __ATOMIC_RELAXED);
    }
    w->error = error;
    return error;
}

static void count_show(void)
{
    char text[sizeof app.status];
    uint32_t at = __atomic_load_n(&counting.at, __ATOMIC_RELAXED);
    const char *name = at < counting.count ? path_name(counting.paths[at]) : "";
    progress_line("Counting", name, __atomic_load_n(&counting.files, __ATOMIC_RELAXED), 0, 0,
                  text, sizeof text);
    show_progress(text);
    strlcpy(job_line, text, sizeof job_line);
}

static void count_tick_now(void)
{
    if (count_running)
        count_show();
}

/* Delete's count is running: other Trash work waits (says so). */
static bool count_busy(void)
{
    if (!count_running)
        return false;
    set_status("Files is counting what Delete would remove: wait for its question, or press "
               "Esc to stop it.", true);
    return true;
}

/* For the self-test: is Delete's count running? */
bool count_pending(void)
{
    return count_running;
}

/* Free the count's own paths (once its task has returned). */
static void count_forget(void)
{
    free(counting.paths);
    counting.paths = NULL;
    counting.count = 0;
}

bool count_cancel(void)
{
    if (!count_running)
        return false;
    __atomic_store_n(&counting.cancel, 1, __ATOMIC_RELEASE);
    kui_task_cancel(app.kapp, count_task);
    return true;
}

static void delete_selected(void)
{
    if (app.selected == 0 || job_busy("Deleting") || count_running)
        return;
    if (agent_refused("deleting for good"))
        return;
    forget_delete();
    delete_paths = selected_paths(&delete_count);
    if (delete_paths == NULL)
        return;
    if (!none_is_volume("deleted") || !can_change_parent_of(delete_paths[0])) {
        forget_delete();
        return;
    }
    count_forget();
    memset(&counting, 0, sizeof counting);
    counting.paths = delete_paths;      /* the count's own from now on */
    counting.count = delete_count;
    delete_paths = NULL;
    delete_count = 0;
    int id = app.kapp != NULL ? kui_task_start(app.kapp, MSG_COUNTED, count_work, &counting)
                              : -ENOSYS;
    if (id < 0) {
        files_log("can't count what Delete would remove as a task: %s", error_name(id));
        dialog_message("Files", "Files could not count what would be deleted. Nothing was "
                       "changed.");
        count_forget();
        return;
    }
    count_task = id;
    count_running = true;
    count_timer = files_timer(MSG_JOB_TICK, JOB_SHOW_MS, true);
    count_show();
}

/* MSG_COUNTED: what Delete would remove is counted: ask. */
void counted(const struct kui_msg *m)
{
    if (!count_running || (int)m->last != count_task)
        return;
    count_running = false;
    count_task = 0;
    files_timer_stop(&count_timer);
    clear_status_if(job_line);
    int count_error = counting.error;
    /* The paths come back from the count (its task has returned). */
    forget_delete();
    delete_paths = counting.paths;
    delete_count = counting.count;
    counting.paths = NULL;
    counting.count = 0;
    if (count_error == -EINTR || count_error == -ECANCELED || counting.cancel ||
        delete_paths == NULL || delete_count == 0) {
        forget_delete();
        set_status("Delete cancelled.", false);
        return;
    }
    struct tree_count total = counting.total;
    char size[32], counts[96], what[160], message[DIALOG_TEXT_MAX];
    format_size(total.bytes, size, sizeof size);
    count_text(total.folders, total.files, counts, sizeof counts);
    snprintf(what, sizeof what, "%s, %s", counts, size);
    const char *name = path_name(delete_paths[0]);
    size_t n;
    if (delete_count == 1 && total.folders == 0)
        n = (size_t)snprintf(message, sizeof message, "Delete \"%.300s\" (%s) for good?", name,
                             size);
    else if (delete_count == 1)
        n = (size_t)snprintf(message, sizeof message, "Delete the folder \"%.300s\" and "
                             "everything in it for good?\n\nIn all: %s.", name, what);
    else
        n = (size_t)snprintf(message, sizeof message, "Delete these %lu items for good?\n\n"
                             "In all: %s.", (unsigned long)delete_count, what);
    if (count_error < 0 && n < sizeof message)
        n += (size_t)snprintf(message + n, sizeof message - n, "\n\n(Not everything could be "
                              "counted: %s.)", error_name(count_error));
    if (n < sizeof message)
        snprintf(message + n, sizeof message - n, "\n\nThis can't be undone.");
    pending_work = PENDING_DELETE;
    dialog_ask_danger("Delete permanently", message, "Delete", "Cancel", delete_answer);
}

/* A job over delete_paths (which it takes), with the Trash's folders. */
static struct file_job *delete_job(enum file_job_kind kind)
{
    struct file_job *j = file_job_new(kind, delete_paths, delete_count);
    delete_paths = NULL;                /* the job's now, whatever happened */
    delete_count = 0;
    forget_delete();
    if (j != NULL) {
        strlcpy(j->trash, app.trash, sizeof j->trash);
        strlcpy(j->trash_files, app.trash_files, sizeof j->trash_files);
    }
    return j;
}

static void run_delete(void)
{
    if (job_busy("Deleting")) {
        forget_delete();
        return;
    }
    files_activity("deleting %lu items in %s for good", (unsigned long)delete_count,
                   app.list.path);
    job_begin(delete_job(FILE_JOB_DELETE));
}

static void finish_delete(struct file_job *j)
{
    const struct op_report *r = &j->report;
    /* What is gone is no longer starred. */
    for (size_t i = 0; i < j->count; i++) {
        struct file_info info;
        if (is_starred(j->paths[i]) && file_lstat(j->paths[i], &info) == -ENOENT)
            set_starred(j->paths[i], false);
    }
    files_log_report("delete for good", r);
    reload_refocus(app.focus);
    char text[DIALOG_TEXT_MAX], headline[300], counts[96];
    items_text(r->files, counts, sizeof counts);
    if (r->failures == 0 && !r->cancelled) {
        snprintf(headline, sizeof headline, "Deleted %s.", counts);
        if (!tell_waiting(j, headline))
            set_status(headline, false);
        return;
    }
    snprintf(headline, sizeof headline, "%s %u of %lu items were deleted completely (%s "
             "deleted in all).",
             r->cancelled ? "Cancelled." : "Not everything could be deleted.", r->items,
             (unsigned long)j->count, counts);
    report_text(r, headline, text, sizeof text);
    dialog_message(r->cancelled ? "Delete cancelled" : "Delete", text);
}

/* Why the selection can't go to the Trash (NULL: it can). */
static const char *trash_problem(void)
{
    if (app.trash[0] == '\0')
        return "You have no home folder, so there is no Trash. Use Shift+Delete to delete "
               "for good.";
    return NULL;
}

/* Move delete_paths to the Trash (on the worker): Delete's work, and a
 * drop on the Trash's (checked by the caller). */
static void trash_delete_paths(void)
{
    if (job_busy("Moving to the Trash")) {
        forget_delete();
        return;
    }
    files_activity("moving %lu items from %s to the Trash", (unsigned long)delete_count,
                   app.list.path);
    job_begin(delete_job(FILE_JOB_TRASH));
}

static void trash_selected(void)
{
    if (app.selected == 0)
        return;
    if (app.in_trash) {
        delete_selected();              /* already there: for good */
        return;
    }
    if (agent_refused("moving to the Trash") || count_busy())
        return;
    const char *problem = trash_problem();
    if (problem != NULL) {
        dialog_message("Move to Trash", problem);
        return;
    }
    if (job_busy("Moving to the Trash"))
        return;
    forget_delete();
    delete_paths = selected_paths(&delete_count);
    if (delete_paths == NULL)
        return;
    if (!none_is_volume("moved to the Trash") || !can_change_parent_of(delete_paths[0])) {
        forget_delete();
        return;
    }
    trash_delete_paths();
}

/* ----------------------------------------------------------- shortcuts -- */

/*
 * "Create shortcut" (here) and "Add shortcut to desktop", as in Windows'
 * File Explorer: one shortcut per selected item, named as the item ("Projects",
 * then "Projects (2)"; fileops/shortcut.c). A shortcut of a shortcut leads
 * to the same target (no chains). Where this folder can't be changed,
 * Create shortcut offers the desktop instead, as Windows does. Writing a
 * small new file loses nothing, so an agent may do it too; it is logged.
 */
static char (*shortcut_paths)[FILE_PATH_MAX];  /* waiting for the desktop question */
static size_t shortcut_count;

static void shortcut_forget(void)
{
    free(shortcut_paths);
    shortcut_paths = NULL;
    shortcut_count = 0;
}

static const char *shortcut_error_text(int err)
{
    switch (err) {
    case -EACCES:
    case -EPERM:        return "you aren't allowed to change that folder";
    case -EROFS:        return "its disk is read-only";
    case -ENOSPC:       return "the disk is full";
    case -ENAMETOOLONG: return "the name or the path is too long";
    case -EEXIST:       return "no free name was left for it";
    case -EINVAL:       return "the item can't have a shortcut";
    default:            return error_name(err);
    }
}

/* Make the shortcuts of shortcut_paths in `dir` (they are used up). */
static void shortcut_make_all(const char *dir, bool desktop)
{
    unsigned made = 0;
    int first_error = 0;
    char failed[FILE_NAME_MAX] = "", last[FILE_PATH_MAX] = "";
    /* What was made, for Undo ("Undo new item": to the Trash). */
    char (*made_paths)[FILE_PATH_MAX] = calloc(shortcut_count, sizeof *made_paths);
    for (size_t i = 0; i < shortcut_count; i++) {
        char target[FILE_PATH_MAX];
        strlcpy(target, shortcut_paths[i], sizeof target);
        int err = 0;
        if (name_is_shortcut(path_name(target))) {
            struct shortcut s;
            err = shortcut_read(target, &s);
            if (err == 0)
                strlcpy(target, s.target, sizeof target);
        }
        if (err == 0)
            err = shortcut_create(dir, target, last, sizeof last);
        if (err == 0) {
            if (made_paths != NULL)
                strlcpy(made_paths[made], last, sizeof made_paths[made]);
            made++;
        } else if (first_error == 0) {
            first_error = err;
            strlcpy(failed, path_name(shortcut_paths[i]), sizeof failed);
        }
    }
    size_t count = shortcut_count;
    shortcut_forget();
    files_activity("made %u of %lu shortcuts in %s", made, (unsigned long)count, dir);
    if (made > 0 && made_paths != NULL)
        undo_add(UNDO_NEW, made_paths, NULL, made, NULL);
    else if (made > 0)
        files_log("no memory to remember an undo");
    free(made_paths);
    if (strcmp(dir, app.list.path) == 0 && made > 0) {
        const char *names[1] = { path_name(last) };
        reload(names, made == 1 ? 1 : 0);
    }
    char text[DIALOG_TEXT_MAX];
    if (first_error == 0) {
        if (count == 1)
            snprintf(text, sizeof text, desktop ? "Added a shortcut to the desktop."
                                                : "Created a shortcut.");
        else
            snprintf(text, sizeof text, desktop ? "Added %u shortcuts to the desktop."
                                                : "Created %u shortcuts.", made);
        set_status(text, false);
        return;
    }
    snprintf(text, sizeof text, "%u of %lu shortcuts were made. The shortcut to \"%.200s\" "
             "couldn't be: %s.", made, (unsigned long)count, failed,
             shortcut_error_text(first_error));
    dialog_message("Create shortcut", text);
}

static bool shortcut_desktop_answer(int button, const char *text)
{
    (void)text;
    char desktop[FILE_PATH_MAX];
    if (button != 0) {
        shortcut_forget();
        return true;
    }
    int err = desktop_folder(desktop, true);
    if (err < 0) {
        shortcut_forget();
        char message[DIALOG_TEXT_MAX];
        snprintf(message, sizeof message, "There is no desktop folder to put it in (%s).",
                 shortcut_error_text(err));
        dialog_message("Create shortcut", message);
        return true;
    }
    shortcut_make_all(desktop, true);
    return true;
}

static void create_shortcuts(bool desktop)
{
    if (app.selected == 0 || app.in_trash)
        return;
    shortcut_forget();
    shortcut_paths = selected_paths(&shortcut_count);
    if (shortcut_paths == NULL)
        return;
    char dir[FILE_PATH_MAX];
    if (desktop) {
        int err = desktop_folder(dir, true);
        if (err < 0) {
            shortcut_forget();
            char message[DIALOG_TEXT_MAX];
            snprintf(message, sizeof message, "There is no desktop folder to put it in (%s).",
                     shortcut_error_text(err));
            dialog_message("Add shortcut to desktop", message);
            return;
        }
        shortcut_make_all(dir, true);
        return;
    }
    if (app.mode != MODE_FOLDER) {
        shortcut_forget();
        return;
    }
    if (app.read_only || (!app.scene && folder_write_problem(app.list.path) != NULL)) {
        dialog_ask("Create shortcut", "A shortcut can't be made in this folder. Put it on the "
                   "desktop instead?", "Put on desktop", "Cancel", shortcut_desktop_answer);
        return;
    }
    shortcut_make_all(app.list.path, false);
}

/* "Open target location": the folder the target is in, with it chosen. */
static void show_shortcut_target(const char *path)
{
    struct shortcut s;
    int err = shortcut_read(path, &s);
    if (err < 0) {
        dialog_message("Open target location", "That shortcut can't be read, or isn't in the "
                       "shortcut format.");
        return;
    }
    struct file_info info;
    if (file_stat(s.target, &info) < 0) {
        char text[DIALOG_TEXT_MAX];
        snprintf(text, sizeof text, "The shortcut leads to %.400s, which isn't there any more.",
                 s.target);
        dialog_message("Open target location", text);
        return;
    }
    navigate_to_item(s.target);
}

/* Move one item, by its path, to the Trash: what "Delete shortcut" does
 * for a shortcut whose target is gone (open_shortcut). The same checks
 * as Delete on a selection, and the same undo. */
void trash_one(const char *path)
{
    if (agent_refused("moving to the Trash") || count_busy())
        return;
    const char *problem = trash_problem();
    if (problem != NULL) {
        dialog_message("Move to Trash", problem);
        return;
    }
    if (job_busy("Moving to the Trash"))
        return;
    forget_delete();
    delete_paths = malloc(sizeof *delete_paths);
    if (delete_paths == NULL) {
        dialog_message("Move to Trash", "There isn't enough memory to do that now.");
        return;
    }
    strlcpy(delete_paths[0], path, sizeof delete_paths[0]);
    delete_count = 1;
    if (!can_change_parent_of(delete_paths[0])) {
        forget_delete();
        return;
    }
    trash_delete_paths();
}

static unsigned done_count(const struct file_job *j)
{
    unsigned n = 0;
    for (size_t i = 0; i < j->count; i++)
        n += j->done[i];
    return n;
}

static void finish_trash(struct file_job *j)
{
    const struct op_report *r = &j->report;
    unsigned moved = done_count(j);
    for (size_t i = 0; i < j->count; i++)
        if (j->done[i] && is_starred(j->paths[i]))
            set_starred(j->paths[i], false);
    files_log_report("move to the Trash", r);
    undo_note_job(j);
    reload_refocus(app.focus);
    char text[DIALOG_TEXT_MAX], headline[300];
    if (r->failures == 0 && !r->cancelled) {
        if (moved == 1)
            snprintf(headline, sizeof headline, "\"%.200s\" was moved to the Trash.",
                     path_name(j->paths[0]));
        else
            snprintf(headline, sizeof headline, "%u items were moved to the Trash.", moved);
        if (!tell_waiting(j, headline))
            set_status(headline, false);
        return;
    }
    snprintf(headline, sizeof headline, "%s %u of %lu items were moved to the Trash.",
             r->cancelled ? "Cancelled." : "Not everything could be moved to the Trash.",
             moved, (unsigned long)j->count);
    report_text(r, headline, text, sizeof text);
    dialog_message("Move to Trash", text);
}

static void restore_selected(void)
{
    if (!app.in_trash || app.selected == 0 || strcmp(app.list.path, app.trash_files) != 0)
        return;
    if (job_busy("Restoring"))
        return;
    size_t count;
    char (*paths)[FILE_PATH_MAX] = selected_paths(&count);
    if (paths == NULL)
        return;
    files_activity("restoring %lu items from the Trash", (unsigned long)count);
    struct file_job *j = file_job_new(FILE_JOB_RESTORE, paths, count);
    if (j != NULL)
        strlcpy(j->trash, app.trash, sizeof j->trash);
    job_begin(j);
}

static void finish_restore(struct file_job *j)
{
    const struct op_report *r = &j->report;
    unsigned restored = done_count(j);
    files_log_report("restore from the Trash", r);
    undo_note_job(j);
    reload_refocus(app.focus);
    char text[DIALOG_TEXT_MAX], headline[300], folder[FILE_PATH_MAX];
    if (r->failures == 0 && !r->cancelled) {
        path_parent(j->restored_to, folder);
        if (restored == 1)
            snprintf(headline, sizeof headline, "Restored \"%.100s\" to %.150s.",
                     path_name(j->restored_to), folder);
        else
            snprintf(headline, sizeof headline, "Restored %u items.", restored);
        if (!tell_waiting(j, headline))
            set_status(headline, false);
        return;
    }
    snprintf(headline, sizeof headline, "%s %u of %lu items were restored.",
             r->cancelled ? "Cancelled." : "Not everything could be restored.", restored,
             (unsigned long)j->count);
    report_text(r, headline, text, sizeof text);
    dialog_message("Restore", text);
}

static void empty_trash(void)
{
    if (app.trash[0] == '\0' || job_busy("Emptying the Trash"))
        return;
    if (agent_refused("emptying the Trash") || count_busy())
        return;
    size_t n = trash_count(app.trash);
    if (n == 0) {
        set_status("The Trash is already empty.", false);
        return;
    }
    char message[300];
    snprintf(message, sizeof message, "Delete the %lu item%s in the Trash for good?\n\nThis "
             "can't be undone.", (unsigned long)n, n == 1 ? "" : "s");
    forget_delete();
    pending_work = PENDING_EMPTY_TRASH;
    dialog_ask_danger("Empty Trash", message, "Empty Trash", "Cancel", delete_answer);
}

static void run_empty_trash(void)
{
    forget_delete();
    if (job_busy("Emptying the Trash"))
        return;
    files_activity("emptying the Trash");
    struct file_job *j = file_job_new(FILE_JOB_EMPTY_TRASH, NULL, 0);
    if (j != NULL)
        strlcpy(j->trash, app.trash, sizeof j->trash);
    job_begin(j);
}

static void finish_empty_trash(struct file_job *j)
{
    const struct op_report *r = &j->report;
    files_log_report("empty the Trash", r);
    reload(NULL, 0);
    if (r->failures == 0 && !r->cancelled) {
        if (!tell_waiting(j, "The Trash was emptied, but for some items."))
            set_status("The Trash was emptied.", false);
        return;
    }
    char text[DIALOG_TEXT_MAX];
    report_text(r, r->cancelled ? "Cancelled: the Trash was emptied only in part."
                                : "Not everything in the Trash could be deleted.",
                text, sizeof text);
    dialog_message("Empty Trash", text);
}

/*
 * THE CLIPBOARD
 * Cut and Copy put the selected paths on the system clipboard
 * (clipboard.h), as files AND as text - so they paste as files into any
 * Files window, and as their paths into Notepad. Paste reads them back
 * at the moment of pasting (another program may have copied something
 * since). What a paste or a drop copies goes into `transfer` - its own
 * list (a drop used to overwrite the clipboard's copy here, so a later
 * cut-paste's bookkeeping could see the drop's paths).
 */
static struct {
    char    (*paths)[FILE_PATH_MAX];
    size_t    count;
    bool      move;
    char      dest[FILE_PATH_MAX];
    bool      from_clipboard;
    uint64_t  sequence;                 /* the clip they came from        */
} transfer;

static void transfer_forget(void)
{
    free(transfer.paths);
    transfer.paths = NULL;
    transfer.count = 0;
}

static void clipboard_set(bool cut)
{
    size_t count;
    char (*paths)[FILE_PATH_MAX] = selected_paths(&count);
    if (paths == NULL)
        return;
    const char **list = malloc(count * sizeof *list);
    int err = -ENOMEM;
    if (list != NULL) {
        for (size_t i = 0; i < count; i++)
            list[i] = paths[i];
        err = clipboard_put_files(list, count, cut, NULL);
        free(list);
    }
    free(paths);
    char text[160];
    if (err < 0) {
        snprintf(text, sizeof text, "Could not put the selection on the clipboard (%s).",
                 err == -EFBIG ? "too many items" : error_name(err));
        files_log("can't put %lu paths on the clipboard: %s", (unsigned long)count,
                  error_name(err));
    } else {
        snprintf(text, sizeof text, "%lu item%s %s. Open the destination folder and press "
                 "Ctrl+V (Paste).", (unsigned long)count, count == 1 ? "" : "s",
                 cut ? "to move" : "copied");
    }
    set_status(text, err < 0);
}

/* Copy path: the paths of the selection (or of the folder) as text. */
static void copy_path(void)
{
    size_t count = 0;
    char (*paths)[FILE_PATH_MAX] = NULL;
    if (app.selected > 0) {
        paths = selected_paths(&count);
        if (paths == NULL)
            return;                     /* (it said why) */
    }
    /* Each path and a newline: count * FILE_PATH_MAX holds them all. */
    char *text = malloc(count > 0 ? count * FILE_PATH_MAX : FILE_PATH_MAX);
    if (text == NULL) {
        free(paths);
        set_status("Not enough memory to copy the paths.", true);
        return;
    }
    size_t used = 0;
    if (count == 0) {
        used = strlcpy(text, app.list.path, FILE_PATH_MAX);
    } else {
        for (size_t i = 0; i < count; i++) {
            size_t n = strlen(paths[i]);
            if (i > 0)
                text[used++] = '\n';
            memcpy(text + used, paths[i], n);
            used += n;
        }
        text[used] = '\0';
    }
    int err = clipboard_put_text(text, used);
    char status[FILE_PATH_MAX + 32];
    if (err < 0)
        snprintf(status, sizeof status, "Could not copy the path (%s).", error_name(err));
    else if (count <= 1)
        snprintf(status, sizeof status, "Copied %s", text);
    else
        snprintf(status, sizeof status, "Copied %lu paths.", (unsigned long)count);
    set_status(status, err < 0);
    free(text);
    free(paths);
}

/* K539 final review: Files run as root pastes only files root itself put
 * on the clipboard - never a list another account's program placed there
 * (a confused deputy, as with a drag: root copying or moving what that
 * program named). The kernel already keeps the clipboard to the person
 * logged in (clipboard_may_use: root in a person's session gets -EPERM);
 * this is the second wall, and says why. `err` is clipboard_info's
 * answer; `sequence` the clip read (0: not read yet). */
bool paste_refused_as_root(int err, const struct clipboard_info *info, uint64_t sequence)
{
    if (!app.as_root)
        return false;
    if (err < 0)
        return true;                    /* not ours to read at all */
    if (sequence != 0 && info->sequence != sequence)
        return true;                    /* changed under us: can't tell whose */
    return info->owner_uid != 0;
}

#define PASTE_AS_ROOT_REFUSED "Files run as root pastes only files copied as root, not " \
                              "files another account put on the clipboard"

/* Read the clipboard's files into `transfer`. false (with a message) if
 * there are none or they can't be read. */
static bool clipboard_load(void)
{
    transfer_forget();
    struct clipboard_files f;
    int err = clipboard_get_files(&f);
    if (app.as_root && err == 0) {
        /* Whose clip it is, asked after reading: the same sequence, or
         * it is refused (it changed in between). */
        struct clipboard_info info;
        int ierr = clipboard_info(&info);
        if (paste_refused_as_root(ierr, &info, f.sequence)) {
            clipboard_files_free(&f);
            set_status(PASTE_AS_ROOT_REFUSED ".", true);
            return false;
        }
    }
    if (err == -ENOENT) {
        set_status("The clipboard holds no files: select some and press Ctrl+C first.",
                   false);
        return false;
    }
    if (err == 0 && f.count > 0) {
        transfer.paths = calloc(f.count, FILE_PATH_MAX);
        if (transfer.paths != NULL) {
            for (size_t i = 0; i < f.count; i++)
                if (strlcpy(transfer.paths[transfer.count], f.paths[i], FILE_PATH_MAX) <
                    FILE_PATH_MAX && f.paths[i][0] == '/')
                    transfer.count++;   /* (a path that can't be ours is left) */
            transfer.move = f.cut;
            transfer.sequence = f.sequence;
        }
    }
    clipboard_files_free(&f);
    if (transfer.count == 0) {
        transfer_forget();
        set_status(err < 0 && err != -ENOMEM ? "The clipboard could not be read."
                                             : "The clipboard could not be read (out of "
                                               "memory).", true);
        return false;
    }
    return true;
}

/* After pasting what was Cut: what was moved is gone from where it was,
 * so take it off the clipboard - but only if nobody copied something
 * else meanwhile. What failed (`kept`) stays on it, to try again. */
static void clipboard_after_move(char (*kept)[FILE_PATH_MAX], size_t count, uint64_t sequence)
{
    if (clipboard_sequence() != sequence)
        return;
    if (count == 0) {
        clipboard_clear(sequence);
        return;
    }
    const char **list = malloc(count * sizeof *list);
    if (list == NULL)
        return;
    for (size_t i = 0; i < count; i++)
        list[i] = kept[i];
    clipboard_put_files(list, count, true, NULL);
    free(list);
}

static bool pending_paste;
/* Who asked for the pending paste, and into which folder: it runs after
 * the message (run_pending), when app.agent says nothing about the asker
 * and the folder shown may have changed - into another account's, say. */
static bool pending_paste_agent;
static char pending_paste_folder[FILE_PATH_MAX];
static char pending_paste_into[FILE_PATH_MAX];  /* "" or the selected folder (K803) */
static bool pending_drop;
/* A drop on the Trash place: delete_paths go to the Trash (run_pending). */
static bool pending_trash_drop;
static bool job_from_clipboard;         /* the job's paths came from it   */
static uint64_t job_clip_sequence;      /* ...from this clip              */

/*
 * Copy (or move) transfer.paths into transfer.dest, as THE JOB, with
 * progress in the status bar (Esc cancels), never overwriting
 * (free_destination); finish_transfer says how it went. A paste, or a
 * drop from another window or the desktop: the same work, the same
 * checks (paste_problem per item). A copy counts its sources first: one
 * that can't fit is refused before it writes anything, and the progress
 * can say how much of it is done.
 */
static void run_transfer(void)
{
    if (job_busy(transfer.from_clipboard ? "Pasting" : transfer.move ? "Moving" : "Copying")) {
        transfer_forget();
        return;
    }
    struct file_job *j = file_job_new(FILE_JOB_TRANSFER, transfer.paths, transfer.count);
    size_t count = transfer.count;
    transfer.paths = NULL;              /* the job's now, whatever happened */
    transfer.count = 0;
    if (j != NULL) {
        strlcpy(j->dest, transfer.dest, sizeof j->dest);
        j->move = transfer.move;
        j->check_room = !transfer.move; /* a move on one volume writes nothing; */
                                        /* across, it's checked as it goes      */
        /* The person's choice for a name that is taken, read now (TR4). */
        j->rename_clashes = system_name_clash_load() == SYSTEM_CLASH_RENAME;
        j->verify_copies = system_verify_copies_load();
    }
    job_from_clipboard = transfer.from_clipboard;
    job_clip_sequence = transfer.sequence;
    files_activity("%s %lu items into %s", transfer.move ? "moving" : "copying",
                   (unsigned long)count, transfer.dest);
    job_begin(j);
}

/* A copy that couldn't fit: nothing was written. */
static void say_no_room(const struct file_job *j)
{
    char need[32], room[32], message[DIALOG_TEXT_MAX];
    format_bytes_short(j->need, need, sizeof need);
    format_bytes_short(j->room, room, sizeof room);
    snprintf(message, sizeof message, "There isn't enough room in %.300s: what you are "
             "pasting takes %s, and only %s is free.\n\nNothing was copied.", j->dest, need,
             room);
    files_log("paste into %s refused: needs %lu bytes, %lu free", j->dest,
              (unsigned long)j->need, (unsigned long)j->room);
    dialog_message("Not enough room", message);
}

static void finish_transfer(struct file_job *j)
{
    const struct op_report *r = &j->report;
    if (j->no_room) {
        say_no_room(j);
        return;
    }
    if (j->cancelled_counting) {
        set_status("Paste cancelled.", false);
        return;
    }
    /* What was moved is gone from where it was: drop it from the
     * clipboard (what failed stays, to try again) - unless something
     * else was put on it meanwhile (clipboard_after_move checks). */
    if (j->move && job_from_clipboard) {
        char (*kept)[FILE_PATH_MAX] = calloc(j->count > 0 ? j->count : 1, FILE_PATH_MAX);
        if (kept != NULL) {
            size_t n = 0;
            for (size_t i = 0; i < j->count; i++)
                if (!j->done[i])
                    memcpy(kept[n++], j->paths[i], FILE_PATH_MAX);
            clipboard_after_move(kept, n, job_clip_sequence);
            free(kept);
        }
    }
    undo_note_job(j);
    files_log_report(job_from_clipboard ? (j->move ? "move (paste)" : "copy (paste)")
                                        : (j->move ? "move (drop)" : "copy (drop)"), r);
    /* Into the folder shown: select what came; elsewhere (a folder row, a
     * place, or another folder opened meanwhile), just read it again. */
    const char **names = calloc(j->made_count > 0 ? j->made_count : 1, sizeof *names);
    if (names != NULL && app.mode == MODE_FOLDER && strcmp(j->dest, app.list.path) == 0) {
        for (size_t i = 0; i < j->made_count; i++)
            names[i] = j->made[i];
        reload(names, j->made_count);
    } else {
        reload(NULL, 0);
    }
    free(names);

    char headline[300], text[DIALOG_TEXT_MAX];
    const char *verb = j->move ? "Moved" : "Copied";
    char size[32], counts[96];
    format_size(r->bytes, size, sizeof size);
    items_text(r->files, counts, sizeof counts);
    if (r->failures == 0 && j->refused == 0 && !r->cancelled) {
        snprintf(headline, sizeof headline, "%s %s, %s%s.", verb, counts, size,
                 r->renamed > 0 ? "; some got a new name, as the old one was taken" : "");
        if (!tell_waiting(j, headline))
            set_status(headline, false);
        return;
    }
    size_t n;
    if (j->refused == j->count)
        n = (size_t)snprintf(headline, sizeof headline, "Nothing was %s.",
                             job_from_clipboard ? "pasted" : j->move ? "moved" : "copied");
    else
        n = (size_t)snprintf(headline, sizeof headline, "%s%s %u of %lu items completely "
                             "(%s, %s in all).",
                             r->cancelled ? "Cancelled. " : "", verb, r->items,
                             (unsigned long)j->count, counts, size);
    for (size_t i = 0; i < j->refused && i < JOB_REFUSALS && n < sizeof headline; i++)
        n += (size_t)snprintf(headline + n, sizeof headline - n, "\n\n%s", j->refusals[i]);
    if (j->refused > JOB_REFUSALS && n < sizeof headline)
        snprintf(headline + n, sizeof headline - n, "\n\n(%lu items were refused in all.)",
                 (unsigned long)j->refused);
    if (j->waiting > 0 || j->paused) {
        n = strlen(headline);
        if (j->paused)
            snprintf(headline + n, sizeof headline - n,
                     "\n\nThe job paused (%.100s); it goes on from Transfers.", j->paused_why);
        else
            snprintf(headline + n, sizeof headline - n, "\n\n%u wait for you in Transfers.",
                     j->waiting);
    }
    report_text(r, headline, text, sizeof text);
    const char *title = job_from_clipboard ? "Paste" : j->move ? "Move" : "Copy";
    char caption[40];
    snprintf(caption, sizeof caption, "%s%s", title, r->cancelled ? " cancelled" : "");
    dialog_message(caption, text);
}

/* Pasting into a folder of another account hands what is pasted over to
 * them: the person's to decide. */
static bool foreign_refused(void)
{
    return app.foreign && agent_refused("putting things into another account's folder");
}

static void run_paste(const char *into)
{
    if (job_busy("Pasting") || !can_change_here() || foreign_refused() || !clipboard_load())
        return;
    /* A subfolder of the folder shown (K803) is on the same volume and in
     * the same home, so the same checks hold; the transfer checks the
     * folder itself again as it writes. */
    strlcpy(transfer.dest, into != NULL ? into : app.list.path, sizeof transfer.dest);
    transfer.from_clipboard = true;
    run_transfer();
}

/* ------------------------------------------------ drives: eject, mount -- */

/*
 * Ejecting writes out what the drive still holds and unmounts it
 * (SYS_VOLUME; the kernel refuses with -EBUSY while files are open
 * there), as a task: writing out a stick takes a moment. Afterwards no
 * view may stay inside it: this window goes Home at once, other Files
 * windows notice on their next look at the drives (watch_tick). The
 * toast says it is safe to pull the stick out; the drive stays in the
 * sidebar, greyed, so it can be mounted again.
 */
static int volume_at(const char *path)
{
    for (int i = 0; i < app.volume_count; i++)
        if (!app.volumes[i].offline && strcmp(app.volumes[i].path, path) == 0)
            return i;
    return -1;
}

static struct eject_work {
    char   paths[MAX_VOLUMES + 1][FILE_PATH_MAX];
    char   names[MAX_VOLUMES + 1][64];
    char   devices[MAX_VOLUMES + 1][16];
    int    count;
    bool   unmount;                     /* a fixed disk (root): unmount   */
    int    done;                        /* ejected so far                 */
    int    error;                       /* the first refusal's            */
} ejecting;
static int eject_task;
static bool eject_running;

static int64_t eject_work(void *data, const kui_task *task)
{
    struct eject_work *w = data;
    for (int k = 0; k < w->count; k++) {
        if (kui_task_cancelled(task))
            return -ECANCELED;
        int err = volume_eject(w->paths[k]);
        if (err < 0) {
            w->error = err;
            return err;                 /* its message says why; the rest stay */
        }
        w->done++;
    }
    return 0;
}

/* Eject the `count` volumes at `paths` (the last says it is safe). */
static void eject_start(char (*paths)[FILE_PATH_MAX], int count)
{
    if (eject_running) {
        set_status("Files is still ejecting a drive: wait a moment.", true);
        return;
    }
    memset(&ejecting, 0, sizeof ejecting);
    for (int k = 0; k < count && k < MAX_VOLUMES + 1; k++) {
        int i = volume_at(paths[k]);
        if (i < 0)
            continue;                   /* gone already */
        strlcpy(ejecting.paths[ejecting.count], paths[k], FILE_PATH_MAX);
        strlcpy(ejecting.names[ejecting.count], app.volumes[i].name, 64);
        strlcpy(ejecting.devices[ejecting.count], app.volumes[i].fs.device, 16);
        ejecting.unmount = drive_action_for(&app.volumes[i], app.is_root) == DRIVE_UNMOUNT;
        ejecting.count++;
    }
    if (ejecting.count == 0) {
        load_places();                  /* gone already: just show that */
        return;
    }
    int id = app.kapp != NULL ? kui_task_start(app.kapp, MSG_EJECTED, eject_work, &ejecting)
                              : -ENOSYS;
    if (id < 0) {
        files_log("can't eject as a task: %s", error_name(id));
        dialog_message("Eject", "Files could not start ejecting the drive. Nothing was "
                       "changed.");
        return;
    }
    eject_task = id;
    eject_running = true;
    set_status(ejecting.unmount ? "Unmounting..." : "Ejecting...", false);
}

/* MSG_EJECTED: the drives are out (or one refused). */
void ejected(const struct kui_msg *m)
{
    if (!eject_running || (int)m->last != eject_task)
        return;
    eject_running = false;
    clear_status_if(ejecting.unmount ? "Unmounting..." : "Ejecting...");
    bool unmount = ejecting.unmount;
    bool shown_gone = false;
    for (int k = 0; k < ejecting.done; k++)
        shown_gone |= app.mode == MODE_FOLDER && path_is_within(app.list.path,
                                                                 ejecting.paths[k]);
    if (shown_gone)
        leave_drive(NULL);
    else
        load_places();
    /* On the Computer page the focus stays on the drive, now greyed:
     * Enter mounts it again. */
    if (ejecting.done > 0)
        for (int k = 0; k < app.volume_count; k++)
            if (app.volumes[k].offline &&
                strcmp(app.volumes[k].device, ejecting.devices[ejecting.done - 1]) == 0)
                app.card_focus = k;
    char message[DIALOG_TEXT_MAX];
    if (m->value < 0 && ejecting.done < ejecting.count) {
        int k = ejecting.done;
        eject_problem_text((int)m->value, ejecting.names[k], unmount, message, sizeof message);
        files_log("can't %s %s (%s): %s", unmount ? "unmount" : "eject", ejecting.names[k],
                  ejecting.paths[k], error_name((int)m->value));
        dialog_message(unmount ? "Unmount" : "Eject", message);
        return;
    }
    const char *name = ejecting.names[ejecting.count - 1];
    if (unmount)
        snprintf(message, sizeof message, "%s is no longer mounted.", name);
    else
        snprintf(message, sizeof message, "%s can be unplugged now.", name);
    /* No desktop (standalone, headless): the status bar says it instead. */
    if (app.headless || wm_notify(unmount ? "Drive unmounted" : "Safe to remove", message,
                                  "disk") < 0)
        set_status(message, false);
    else
        set_status(unmount ? "Unmounted." : "Ejected.", false);
}

/*
 * THE WHOLE STICK (owner, December 2026). A USB stick with several
 * partitions mounts each one; ejecting one leaves the others mounted, and
 * pulling the stick out then loses what they still hold (the Legion lost
 * 8 KiB that way). So ejecting one partition of a stick whose other
 * partitions are mounted asks first: all of them, or only this one.
 */
static char eject_path[FILE_PATH_MAX];  /* the partition asked about        */
static char eject_disk[16];             /* its drive: "usb1"                */
static int  eject_choice = -1;          /* 0 all, 1 only this, -1 none      */

/* The mounted volumes on drive `disk` other than `except`: their paths
 * into `paths` (up to max), their names joined into `names`. */
static int others_on_drive(const char *disk, const char *except,
                           char (*paths)[FILE_PATH_MAX], int max, char *names, size_t size)
{
    int n = 0;
    names[0] = '\0';
    for (int i = 0; i < app.volume_count && n < max; i++) {
        const struct volume *v = &app.volumes[i];
        if (v->offline || v->fs.device[0] == '\0' || strcmp(v->path, except) == 0 ||
            drive_action_for(v, app.is_root) != DRIVE_EJECT)
            continue;
        char d[sizeof eject_disk];
        volume_drive_of(v->fs.device, d, sizeof d);
        if (strcmp(d, disk) != 0)
            continue;
        strlcpy(paths[n++], v->path, FILE_PATH_MAX);
        size_t used = strlen(names);
        if (used < size)
            snprintf(names + used, size - used, "%s%s", used > 0 ? ", " : "", v->name);
    }
    return n;
}

static bool eject_answer(int button, const char *text)
{
    (void)text;
    eject_choice = button == 0 ? 0 : button == 1 ? 1 : -1;
    return true;
}

void eject_drive(const char *path)
{
    int i = volume_at(path);
    static char one[1][FILE_PATH_MAX];
    strlcpy(one[0], path, sizeof one[0]);
    if (i < 0 || drive_action_for(&app.volumes[i], app.is_root) != DRIVE_EJECT) {
        eject_start(one, 1);
        return;
    }
    static char others[MAX_VOLUMES][FILE_PATH_MAX];
    char names[DIALOG_TEXT_MAX / 2];
    volume_drive_of(app.volumes[i].fs.device, eject_disk, sizeof eject_disk);
    int n = others_on_drive(eject_disk, path, others, MAX_VOLUMES, names, sizeof names);
    if (n == 0) {
        eject_start(one, 1);
        return;
    }
    strlcpy(eject_path, path, sizeof eject_path);
    char text[DIALOG_TEXT_MAX];
    snprintf(text, sizeof text, "This drive has %d more partition%s mounted: %s. Unplugging it "
             "with %s still mounted can lose what %s still hold%s. Eject the whole drive?",
             n, n == 1 ? "" : "s", names, n == 1 ? "it" : "them", n == 1 ? "it" : "they",
             n == 1 ? "s" : "");
    dialog_ask("Eject the whole drive?", text, "Eject all", "Only this one", eject_answer);
}

/* After the question has closed (run_pending). */
static void run_eject(void)
{
    int choice = eject_choice;
    eject_choice = -1;
    static char all[MAX_VOLUMES + 1][FILE_PATH_MAX];
    if (choice == 1) {
        strlcpy(all[0], eject_path, FILE_PATH_MAX);
        eject_start(all, 1);
        return;
    }
    if (choice != 0)
        return;
    char names[DIALOG_TEXT_MAX / 2];
    int n = others_on_drive(eject_disk, eject_path, all, MAX_VOLUMES, names, sizeof names);
    strlcpy(all[n++], eject_path, FILE_PATH_MAX);
    eject_start(all, n);
}

/* Mount a drive that is not mounted (ejected, say) and open it. (Quick:
 * the kernel reads the file system's first blocks.) */
static void mount_drive(const char *device)
{
    char name[64] = "";
    for (int i = 0; i < app.volume_count; i++)
        if (app.volumes[i].offline && strcmp(app.volumes[i].device, device) == 0)
            strlcpy(name, app.volumes[i].name, sizeof name);
    if (name[0] == '\0')
        strlcpy(name, device, sizeof name);
    char path[FILE_PATH_MAX] = "";
    int err = volume_mount(device, path);
    if (err < 0) {
        char message[DIALOG_TEXT_MAX];
        mount_problem_text(err, name, message, sizeof message);
        files_log("can't mount %s (%s): %s", name, device, error_name(err));
        dialog_message("Mount", message);
        load_places();                  /* it may have gone meanwhile */
        return;
    }
    load_places();
    int i = volume_at(path);            /* its name now: from its label */
    char message[160];
    snprintf(message, sizeof message, "%s is mounted at %s.",
             i >= 0 ? app.volumes[i].name : name, path);
    if (path[0] == '/')
        navigate(path, true);
    set_status(message, false);
}

/* Open volume `i`: its folder, or - not mounted - mount it first. */
void open_volume(int i)
{
    if (i < 0 || i >= app.volume_count)
        return;
    char target[FILE_PATH_MAX];
    if (app.volumes[i].offline) {
        strlcpy(target, app.volumes[i].device, sizeof target);
        mount_drive(target);
    } else {
        strlcpy(target, app.volumes[i].path, sizeof target);
        navigate(target, true);
    }
}

/*
 * Drives come and go without a word to us: a stick plugged in or pulled
 * out, one ejected in another window or with the shell's `umount`. So
 * every 2 s (MSG_WATCH) the kernel's list is read - one cheap system
 * call - and if anything about the drives changed, the sidebar is read
 * again; a view left on a drive that is gone goes Home. The same tick
 * looks at the folder shown (folder_changed_outside).
 */
static uint32_t drives_signature(void)
{
    struct volume_device devices[MAX_VOLUMES];
    long n = volume_list(devices, MAX_VOLUMES);
    if (n > MAX_VOLUMES)
        n = MAX_VOLUMES;
    uint32_t hash = 2166136261u ^ (uint32_t)(n < 0 ? 0 : n);    /* FNV-1a */
    for (long i = 0; i < n; i++) {
        devices[i].name[sizeof devices[i].name - 1] = '\0';
        devices[i].path[sizeof devices[i].path - 1] = '\0';
        const char *parts[2] = { devices[i].name, devices[i].path };
        for (int k = 0; k < 2; k++)
            for (const char *c = parts[k]; *c != '\0'; c++)
                hash = (hash ^ (uint8_t)*c) * 16777619u;
        hash = (hash ^ devices[i].flags) * 16777619u;
    }
    return hash;
}

static void watch_drives(void)
{
    static uint32_t seen;
    static bool have_seen;
    uint32_t signature = drives_signature();
    if (have_seen && signature == seen)
        return;
    bool first = !have_seen;
    seen = signature;
    have_seen = true;
    if (first)
        return;                         /* the sidebar was read at start-up */
    /* The disk the folder shown is on, before and after: if it is not
     * there any more (the folder is gone, or only an empty folder of
     * memory is left where the drive was mounted), go Home. */
    char was[sizeof app.volumes[0].fs.device] = "";
    if (app.mode == MODE_FOLDER && app.volume >= 0 && app.volume < app.volume_count)
        strlcpy(was, app.volumes[app.volume].fs.device, sizeof was);
    load_places();
    if (app.mode == MODE_FOLDER &&
        (drive_gone(app.list.path) ||
         (was[0] != '\0' && (app.volume < 0 ||
                             strcmp(app.volumes[app.volume].fs.device, was) != 0))))
        leave_drive("The drive that folder was on was ejected or removed.");
}

/* MSG_WATCH: every 2 s - not while the person is in a box or a menu (the
 * listing they act on must not change under them), nor while work runs
 * that changes the folder anyway (it is read again when it ends). */
void watch_tick(void)
{
    if (app.scene || dialog_open() || menu_is_open() || eject_running)
        return;
    watch_drives();
    if (load_pending() || job != NULL || count_running || pending_confirmed || pending_paste)
        return;
    if (folder_changed_outside())
        reload(NULL, 0);
}

/* ------------------------------------------------------ DRAG AND DROP -- */

/*
 * Files dragged between windows and the desktop (wm.h, "DRAG AND DROP";
 * the rules are fileops' drop_decide, the same the desktop uses).
 *
 * As a SOURCE: an item pressed and moved 6 points (kui's KUI_DRAG_ITEMS)
 * drags the selection (the item is selected first if it wasn't) - not
 * from the Trash (Restore takes things out) nor the Computer page.
 * Moving is allowed only out of folders that can be changed. When the
 * drag ends, the folder is read again (things may have moved away).
 *
 * As a TARGET, a drop goes into: a folder's row or icon; a place in the
 * sidebar (Home, Desktop, a starred folder, a drive); anywhere else on
 * the list, the folder shown. Not into Recent, Starred or the Computer
 * page, nor onto the Trash's list. While a drag is over the window, that
 * folder is outlined and the status bar says what a drop would do (or
 * why not). The copy or move itself is a paste's (run_transfer), run
 * once the message is handled.
 *
 * The sidebar's Trash place takes a drop too: always "move to the
 * Trash" (fileops' trash_drop_decide, whatever Ctrl and Shift say), done
 * as Delete does it (trash_delete_paths) and refused in Delete's words.
 */
static uint32_t own_drag;               /* the drag this window started    */

void start_drag(void)
{
    if (app.in_trash || app.mode == MODE_COMPUTER || app.selected == 0)
        return;
    if (app.selected > WM_DRAG_SHARED_PATHS_MAX) {
        char text[120];
        snprintf(text, sizeof text, "Too many items to drag (at most %d): use Cut and "
                 "Paste.", WM_DRAG_SHARED_PATHS_MAX);
        set_status(text, true);
        return;
    }
    size_t count;
    char (*paths)[FILE_PATH_MAX] = selected_paths(&count);
    if (paths == NULL)
        return;
    const char **list = malloc((count + 1) * sizeof *list);
    if (list == NULL) {
        free(paths);
        set_status("Not enough memory to drag the selection.", true);
        return;
    }
    uint32_t actions = WM_DRAG_COPY | WM_DRAG_MOVE;
    for (size_t i = 0; i < count; i++) {
        list[i] = paths[i];
        char parent[FILE_PATH_MAX];
        path_parent(paths[i], parent);
        if (folder_write_problem(parent) != NULL)
            actions = WM_DRAG_COPY;     /* can't take it out of there */
    }
    int err = count > 0 ? kui_drag_start(app.kapp, list, count, actions, &own_drag) : -EINVAL;
    free(list);
    free(paths);
    if (err == 0) {
        files_activity("dragging %lu items", (unsigned long)count);
    } else if (err == -E2BIG) {
        char text[120];
        snprintf(text, sizeof text, "The selection's names are too long to drag together "
                 "(%d MiB at most): use Cut and Paste.", WM_DRAG_SHARED_BYTES_MAX >> 20);
        set_status(text, true);
    } else if (err == -ENOSYS) {
        set_status("Dragging needs the desktop: use Cut and Paste.", false);
    } else if (err != -ECANCELED && err != -EPERM) {
        char text[120];
        snprintf(text, sizeof text, "Couldn't start dragging (%s).", error_name(err));
        set_status(text, true);
    }
}

/* Where a drop at (x, y) (pixels) would go: 0 and the folder in `dest`,
 * with the thing to outline in *what; or -1 (nowhere). The Trash place
 * gives the Trash folder (app.trash): drop_on_trash says so. */
static int drop_destination(int32_t x, int32_t y, char *dest, struct target *what)
{
    struct target t = app.kapp != NULL ? view_target_at(kui_app_ui(app.kapp), x, y)
                                       : (struct target){ TARGET_NONE, 0 };
    what->kind = TARGET_NONE;
    if (t.kind == TARGET_PLACE && t.index < app.place_count &&
        app.places[t.index].kind == PLACE_TRASH) {
        if (app.trash[0] == '\0')
            return -1;
        strlcpy(dest, app.trash, FILE_PATH_MAX);
        *what = t;
        return 0;
    }
    if (t.kind == TARGET_PLACE && t.index < app.place_count) {
        const struct place *p = &app.places[t.index];
        bool folder = p->kind == PLACE_HOME || p->kind == PLACE_DESKTOP ||
                      p->kind == PLACE_BOOKMARK ||
                      (p->kind == PLACE_DRIVE && p->volume >= 0 &&
                       p->volume < app.volume_count && !app.volumes[p->volume].offline);
        if (!folder)
            return -1;
        strlcpy(dest, p->path, FILE_PATH_MAX);
        *what = t;
        return 0;
    }
    if (app.mode == MODE_COMPUTER)
        return -1;
    if (t.kind == TARGET_ITEM && t.index < (long)app.list.count &&
        app.list.items[t.index].kind == KIND_FOLDER && !app.in_trash &&
        item_path(&app.list, &app.list.items[t.index], dest) == 0) {
        *what = t;
        return 0;
    }
    if (t.kind == TARGET_ITEM || t.kind == TARGET_FOLDER) {
        if (app.mode != MODE_FOLDER || app.in_trash)
            return -1;                  /* Recent, Starred, the Trash */
        strlcpy(dest, app.list.path, FILE_PATH_MAX);
        what->kind = TARGET_FOLDER;
        what->index = 0;
        return 0;
    }
    return -1;
}

/* Is drop_destination's `dest` the Trash (its sidebar place)? */
static bool drop_on_trash(const char *dest)
{
    return app.trash[0] != '\0' && strcmp(dest, app.trash) == 0;
}

/* The last answer, so a pointer moving over the same folder costs no
 * file_stat calls. */
static struct {
    uint32_t id;
    char     dest[FILE_PATH_MAX];
    uint32_t modifiers;
    uint32_t action;
} drop_cache;

/* Ready a drop's (or the self-test's) copy or move into `dest`: what
 * isn't allowed is said at once, as a whole, and nothing is done. A path
 * too long to keep refuses the whole drop rather than leave one out. */
static bool transfer_prepare(const char *const *paths, size_t count, const char *dest,
                             bool move)
{
    char why[REPORT_LINE_MAX];
    if (drop_problem(paths, count, dest, move ? DROP_MOVE : DROP_COPY, why,
                     sizeof why) != NULL) {
        dialog_message(move ? "Can't move" : "Can't copy", why);
        return false;
    }
    if (job_busy(move ? "Moving" : "Copying"))
        return false;
    for (size_t i = 0; i < count; i++) {
        if (strlen(paths[i]) >= FILE_PATH_MAX) {
            dialog_message(move ? "Can't move" : "Can't copy", "A path among them is too "
                           "long for Files to work with. Nothing was done.");
            return false;
        }
    }
    transfer_forget();
    transfer.paths = calloc(count > 0 ? count : 1, FILE_PATH_MAX);
    if (transfer.paths == NULL) {
        set_status("Not enough memory for the drop.", true);
        return false;
    }
    for (size_t i = 0; i < count; i++)
        strlcpy(transfer.paths[i], paths[i], FILE_PATH_MAX);
    transfer.count = count;
    transfer.move = move;
    transfer.from_clipboard = false;
    strlcpy(transfer.dest, dest, sizeof transfer.dest);
    return true;
}

/* K539 final review: Files run as root takes no drop from another
 * window - only its own drags (a confused deputy otherwise: root copying
 * or moving what another program named). The desktop already keeps a
 * person's drags away from root windows (wm_drag_may_see); this is the
 * second wall, and says why. */
static bool drop_refused_as_root(const struct wm_drag_info *d)
{
    return app.as_root && d->id != own_drag;
}

#define DROP_AS_ROOT_REFUSED "Files run as root takes no files dropped from another window"

static void drag_over(const struct wm_drag_info *d, bool entering)
{
    if (drop_refused_as_root(d)) {
        app.drop = (struct target){ TARGET_NONE, 0 };
        if (entering)
            set_status(DROP_AS_ROOT_REFUSED ".", true);
        kui_drag_answer(app.kapp, d->id, 0);
        return;
    }
    char dest[FILE_PATH_MAX];
    struct target what;
    uint32_t action = 0;
    char why[REPORT_LINE_MAX] = "";
    if (dialog_open() || menu_is_open() || d->count == 0 || d->paths == NULL ||
        drop_destination(d->x, d->y, dest, &what) < 0) {
        what.kind = TARGET_NONE;
        dest[0] = '\0';
    } else if (!entering && drop_cache.id == d->id && drop_cache.modifiers == d->modifiers &&
               strcmp(drop_cache.dest, dest) == 0) {
        action = drop_cache.action;
    } else {
        bool trash = drop_on_trash(dest);
        if (trash)
            action = trash_drop_decide(d->paths, d->count, app.trash, d->actions, why,
                                       sizeof why);
        else
            action = drop_decide(d->paths, d->count, dest, (d->modifiers & MOD_CTRL) != 0,
                                 (d->modifiers & MOD_SHIFT) != 0, d->actions, why, sizeof why);
        drop_cache.id = d->id;
        drop_cache.modifiers = d->modifiers;
        drop_cache.action = action;
        strlcpy(drop_cache.dest, dest, sizeof drop_cache.dest);
        /* Say what a drop would do (once per folder, not per move). */
        char text[sizeof app.status];
        if (action != 0 && trash)
            snprintf(text, sizeof text, "Move %lu item%s to the Trash", (unsigned long)d->count,
                     d->count == 1 ? "" : "s");
        else if (action != 0)
            snprintf(text, sizeof text, "%s %lu item%s to %.100s", action == DROP_MOVE ? "Move"
                     : "Copy", (unsigned long)d->count, d->count == 1 ? "" : "s",
                     path_name(dest)[0] != '\0' ? path_name(dest) : dest);
        else
            strlcpy(text, why[0] != '\0' ? why : "Can't drop here.", sizeof text);
        set_status(text, false);
    }
    app.drop = action != 0 ? what : (struct target){ TARGET_NONE, 0 };
    kui_drag_answer(app.kapp, d->id, action);
}

static void drag_leave(void)
{
    app.drop.kind = TARGET_NONE;
    drop_cache.id = 0;
    app.status[0] = '\0';
}

/* A drop on the Trash place: checked again now (things may have changed
 * since the pointer came), then moved to the Trash once this message is
 * handled (run_pending), as Delete moves the selection. */
static void drop_on_the_trash(const struct wm_drag_info *d)
{
    char why[REPORT_LINE_MAX];
    if (trash_drop_problem((const char *const *)d->paths, d->count, app.trash, d->actions, why,
                           sizeof why) != NULL) {
        dialog_message("Move to Trash", why);
        return;
    }
    if (job_busy("Moving to the Trash") || count_busy())
        return;
    /* A path too long to keep refuses the whole drop (never one left out). */
    for (size_t i = 0; i < d->count; i++) {
        if (strnlen(d->paths[i], FILE_PATH_MAX) >= FILE_PATH_MAX) {
            dialog_message("Move to Trash", "A path among them is too long for Files to work "
                           "with. Nothing was moved.");
            return;
        }
    }
    forget_delete();
    delete_paths = calloc(d->count > 0 ? d->count : 1, FILE_PATH_MAX);
    if (delete_paths == NULL) {
        set_status("Not enough memory for the drop.", true);
        return;
    }
    for (size_t i = 0; i < d->count; i++)
        strlcpy(delete_paths[i], d->paths[i], FILE_PATH_MAX);
    delete_count = d->count;
    pending_trash_drop = true;
}

/* The drop: copy the paths now (the event's are borrowed), do the work
 * once this message is handled (run_pending), with the checks of a
 * paste. */
static void drop(const struct wm_drag_info *d)
{
    char dest[FILE_PATH_MAX];
    struct target what;
    drag_leave();
    if (drop_refused_as_root(d)) {      /* never answered yes; checked again */
        dialog_message("Can't drop here", DROP_AS_ROOT_REFUSED ".");
        return;
    }
    if (d->paths == NULL || d->count == 0 || dialog_open() ||
        (d->action != DROP_COPY && d->action != DROP_MOVE) ||
        drop_destination(d->x, d->y, dest, &what) < 0)
        return;
    if (drop_on_trash(dest)) {
        drop_on_the_trash(d);
        return;
    }
    if (transfer_prepare((const char *const *)d->paths, d->count, dest,
                         d->action == DROP_MOVE))
        pending_drop = true;            /* after the drag's own end (run_pending) */
}

/* Copy or move `paths` into `dest` as a drop does, now (the self-test's
 * way in; no dialog may be open). */
void files_transfer_paths(const char *const *paths, size_t count, const char *dest, bool move)
{
    if (transfer_prepare(paths, count, dest, move))
        run_transfer();
}

/* MSG_DROP: the desktop's drag over our window, in its phases. */
void drop_message(const struct kui_msg *m)
{
    const struct wm_drag_info *d = m->raw_size >= sizeof *d ? m->raw : NULL;
    switch (m->last) {
    case KUI_DROP_ENTER:
    case KUI_DROP_OVER:
        if (d != NULL)
            drag_over(d, m->last == KUI_DROP_ENTER);
        else
            kui_drag_answer(app.kapp, (uint32_t)m->value, 0);
        break;
    case KUI_DROP_LEAVE:
        drag_leave();
        break;
    case KUI_DROP_DROP:
        if (d != NULL)
            drop(d);
        break;
    case KUI_DROP_DONE:
        /* Our drag ended: dropped somewhere, things may have moved away. */
        if ((uint32_t)m->value == own_drag) {
            own_drag = 0;
            if ((uint32_t)m->x == WM_DRAG_DROPPED)
                reload(NULL, 0);
        }
        break;
    default:
        break;
    }
}

/* ----------------------------------------------------- the pending work -- */

/* Work that starts after a box has closed (the question's, or a message
 * about the drop), and a job's end that waited for one. update calls
 * this after every message. */
void run_pending(void)
{
    if (dialog_open())
        return;
    if (job != NULL && job_ended && !menu_is_open())
        job_finish();
    if (pending_confirmed) {
        pending_confirmed = false;
        if (pending_work == PENDING_DELETE)
            run_delete();
        else if (pending_work == PENDING_EMPTY_TRASH)
            run_empty_trash();
    }
    if (eject_choice >= 0)
        run_eject();
    open_selected_pending();
    if (pending_paste) {
        pending_paste = false;
        /* Checked again as the asker, in the folder it was asked for: an
         * agent's paste never lands in a folder it wasn't asked for (nor
         * in another account's, foreign_refused in run_paste). */
        bool agent = app.agent;
        app.agent = pending_paste_agent;
        if (app.mode != MODE_FOLDER || strcmp(app.list.path, pending_paste_folder) != 0)
            set_status("Nothing was pasted: another folder is shown now. Paste again there if "
                       "that is meant.", true);
        else
            run_paste(pending_paste_into[0] != '\0' ? pending_paste_into : NULL);
        app.agent = agent;
    }
    if (pending_drop) {
        pending_drop = false;
        run_transfer();
    }
    if (pending_trash_drop) {
        pending_trash_drop = false;
        if (delete_paths != NULL && pending_work == PENDING_NONE)
            trash_delete_paths();
    }
}

/* The app is gone (kui_app_destroy waited for every task's worker): free
 * what the work had, keeping its problems in the log. */
void commands_quit(void)
{
    if (job != NULL) {
        files_log_report("work stopped as Files closed", &job->report);
        file_job_free(job);
        job = NULL;
    }
    job_task = job_timer = count_task = count_timer = eject_task = 0;
    job_ended = count_running = eject_running = false;
    forget_delete();
    count_forget();                     /* its task has returned (kui_app_destroy) */
    transfer_forget();
    pending_paste = pending_drop = pending_trash_drop = false;
    eject_choice = -1;
    own_drag = 0;
}

/* ------------------------------------------------------ the other ones -- */

static void star_selected(void)
{
    if (app.selected == 0 || app.in_trash)
        return;
    bool on = !selection_all_starred();
    size_t count;
    char (*paths)[FILE_PATH_MAX] = selected_paths(&count);
    if (paths == NULL)
        return;
    for (size_t i = count; i-- > 0;)    /* the first ends up first */
        set_starred(paths[i], on);
    char text[160];
    if (count == 1)
        snprintf(text, sizeof text, "\"%.80s\" was %s.", path_name(paths[0]),
                 on ? "starred: find it under Starred" : "unstarred");
    else
        snprintf(text, sizeof text, "%lu items were %s.", (unsigned long)count,
                 on ? "starred" : "unstarred");
    free(paths);
    set_status(text, false);
    if (app.mode == MODE_STARRED)
        reload(NULL, 0);
    else
        load_places();                  /* starred folders are in the sidebar */
}

void set_view(bool icons)
{
    if (app.icons == icons)
        return;
    app.icons = icons;
    if (app.focus >= 0 && app.kapp != NULL)
        kui_list_reveal(kui_app_ui(app.kapp), view_list_id(), (uint32_t)app.focus);
}

/* Sort by `key`; the same key again (a heading clicked twice) reverses
 * the order when `flip_if_same`. */
void sort_by(enum sort_key key, bool flip_if_same)
{
    if (app.mode == MODE_RECENT)
        return;
    if (app.sort == key)
        app.descending = flip_if_same ? !app.descending : app.descending;
    else
        app.descending = false;         /* a new key starts A to Z, oldest... */
    app.sort = key;
    resort();
}

/* ---------------------------------------------------------- undo (2) -- */

/* The record's things as full paths where they are now (malloc'ed; NULL:
 * out of memory, a path too long, or a thing that isn't what was
 * recorded - said). */
static char (*undo_paths(const struct undo *u, const char *title))[FILE_PATH_MAX]
{
    char (*paths)[FILE_PATH_MAX] = calloc(u->count, FILE_PATH_MAX);
    if (paths == NULL) {
        set_status("Not enough memory to do that.", true);
        return NULL;
    }
    for (size_t i = 0; i < u->count; i++) {
        const char *folder = undo_now_dir(u, i);
        if (path_join(folder, u->now[i], paths[i]) < 0) {
            free(paths);
            dialog_message(title, "It can't be done: a path got too long.");
            return NULL;
        }
        if (!undo_id_same(&u->ids[i], paths[i])) {
            char message[DIALOG_TEXT_MAX];
            snprintf(message, sizeof message, "It can't be %s: \"%.200s\" in %.300s is "
                     "not what Files %s there - it was changed, replaced or taken away "
                     "since. Nothing was done.", strcmp(title, "Redo") == 0 ? "redone"
                     : "undone", u->now[i], folder,
                     u->kind == UNDO_TRASH ? "put" : u->kind == UNDO_NEW ? "made" : "left");
            files_log("%s refused: %s/%s changed since", title, folder, u->now[i]);
            free(paths);
            dialog_message(title, message);
            return NULL;
        }
    }
    return paths;
}

static void undo_rename(const struct undo *u, const char *title)
{
    char now[FILE_PATH_MAX], back[FILE_PATH_MAX], message[DIALOG_TEXT_MAX];
    if (path_join(undo_now_dir(u, 0), u->now[0], now) < 0 ||
        path_join(undo_back_dir(u, 0), u->back[0], back) < 0)
        return;
    const char *done_word = strcmp(title, "Redo") == 0 ? "redone" : "undone";
    struct file_info info;
    bool case_only = strlen(u->now[0]) == strlen(u->back[0]) &&
                     name_starts_with(u->now[0], u->back[0], strlen(u->back[0]));
    bool taken = case_only ? name_taken_exactly(undo_back_dir(u, 0), u->back[0])
                           : file_lstat(back, &info) == 0;
    int err = file_lstat(now, &info) < 0 ? -ENOENT
              : !undo_id_same(&u->ids[0], now) ? -ESTALE
              : taken ? -EEXIST : file_rename(now, back);
    if (err < 0) {
        if (err == -ESTALE)
            snprintf(message, sizeof message, "The rename can't be %s: \"%.200s\" is not "
                     "the file Files renamed - it was changed or replaced since.", done_word,
                     u->now[0]);
        else if (err == -ENOENT)
            snprintf(message, sizeof message, "The rename can't be %s: \"%.200s\" isn't "
                     "in %.300s any more.", done_word, u->now[0], undo_now_dir(u, 0));
        else if (err == -EEXIST)
            snprintf(message, sizeof message, "The rename can't be %s: there is a new "
                     "\"%.200s\" in that folder now.", done_word, u->back[0]);
        else
            snprintf(message, sizeof message, "The rename can't be %s: %s.", done_word,
                     error_name(err));
        dialog_message(title, message);
        return;
    }
    files_activity("%s a rename: %s is %s again", strcmp(title, "Redo") == 0 ? "redid"
                   : "undid", now, u->back[0]);
    undo_note_rename(now, back);        /* on the other list (note_role) */
    if (is_starred(now)) {
        set_starred(now, false);
        set_starred(back, true);
    }
    const char *names[1] = { u->back[0] };
    if (app.mode == MODE_FOLDER && strcmp(app.list.path, undo_back_dir(u, 0)) == 0)
        reload(names, 1);
    else
        reload(NULL, 0);
    snprintf(message, sizeof message, "%s: \"%.200s\" is called \"%.200s\" again.",
             strcmp(title, "Redo") == 0 ? "Redone" : "Undone", u->now[0], u->back[0]);
    set_status(message, false);
}

/*
 * Ctrl+Z (role ROLE_UNDO, the undo list) and Ctrl+Y (ROLE_REDO, the redo
 * list): reverse the newest record of the list (see UNDO above). The
 * record is used up either way: done, or found stale (said) - then the
 * next one is offered.
 */
static void undo_run(struct undo_list *l, enum undo_role role)
{
    const char *title = role == ROLE_REDO ? "Redo" : "Undo";
    if (l->count == 0) {
        set_status(role == ROLE_REDO ? "There is nothing to redo." : "There is nothing to undo.",
                   false);
        return;
    }
    if (undo_trashes(l) && agent_refused(role == ROLE_REDO ? "redoing by moving things to "
                                         "the Trash" : "undoing by moving things to the Trash"))
        return;
    if (count_busy())
        return;
    struct undo *u = &l->r[l->count - 1];
    if (u->kind == UNDO_RENAME) {
        struct undo used = *u;          /* undo_rename adds to the other list */
        memset(u, 0, sizeof *u);
        l->count--;
        note_role = role;
        note_label = (int)used.label;
        undo_rename(&used, title);
        note_role = ROLE_NEW;
        undo_free(&used);
        return;
    }
    if (job_busy(role == ROLE_REDO ? "Redoing" : "Undoing"))
        return;
    char (*paths)[FILE_PATH_MAX] = undo_paths(u, title);
    if (paths == NULL) {
        undo_pop(l);                    /* stale (said): the next one is offered */
        return;
    }
    enum undo_kind label = u->label;
    struct file_job *j = NULL;
    switch (u->kind) {
    case UNDO_MOVE: {
        char (*names)[FILE_NAME_MAX] = malloc(u->count * FILE_NAME_MAX);
        char (*dests)[FILE_PATH_MAX] = u->back_dirs != NULL ? malloc(u->count * FILE_PATH_MAX)
                                                            : NULL;
        if (names == NULL || (u->back_dirs != NULL && dests == NULL)) {
            free(names);
            free(dests);
            free(paths);
            break;
        }
        j = file_job_new(FILE_JOB_TRANSFER, paths, u->count);
        if (j == NULL) {
            free(names);
            free(dests);
            break;
        }
        memcpy(names, u->back, u->count * FILE_NAME_MAX);
        j->names = names;               /* back under the old names */
        if (dests != NULL) {
            memcpy(dests, u->back_dirs, u->count * FILE_PATH_MAX);
            j->dests = dests;           /* each into the folder it came from */
        } else {
            strlcpy(j->dest, u->back_folder, sizeof j->dest);
        }
        j->move = true;
        job_from_clipboard = false;
        files_activity("%s a move: %lu items back into %s", role == ROLE_REDO ? "redoing"
                       : "undoing", (unsigned long)u->count,
                       dests != NULL ? "their folders" : u->back_folder);
        break;
    }
    case UNDO_TRASH:
        j = file_job_new(FILE_JOB_RESTORE, paths, u->count);
        if (j != NULL)
            strlcpy(j->trash, u->back_folder, sizeof j->trash);
        files_activity("%s a move to the Trash: %lu items", role == ROLE_REDO ? "redoing"
                       : "undoing", (unsigned long)u->count);
        break;
    case UNDO_COPY:
    case UNDO_NEW:
    case UNDO_RESTORE:
        /* Moved to the Trash, never deleted: this can be undone there. */
        if (trash_problem() != NULL) {
            free(paths);
            dialog_message(title, trash_problem());
            return;
        }
        forget_delete();
        delete_paths = paths;
        delete_count = u->count;
        undo_pop(l);
        job_role = role;
        job_label = (int)label;
        trash_delete_paths();
        if (job == NULL)
            job_role = ROLE_NEW;
        return;
    case UNDO_RENAME:
        break;
    }
    undo_pop(l);
    job_role = role;
    job_label = (int)label;
    job_begin(j);                       /* NULL: says there was no memory */
    if (job == NULL)
        job_role = ROLE_NEW;
}
bool command_enabled(enum command c)
{
    long i = primary_item();
    enum item_kind kind = i >= 0 ? (enum item_kind)app.list.items[i].kind : KIND_COUNT;
    bool folder_view = app.mode == MODE_FOLDER;
    char path[FILE_PATH_MAX];
    /* K539: run as administrator, the helpers each start another program
     * (an editor, a viewer, Kondensar, Settings' install): off. Open stays
     * (a folder opens here; a file's program is refused with the reason). */
    if (app.root_task && (c == CMD_OPEN_NOTEPAD || c == CMD_OPEN_IMGVIEW ||
                          c == CMD_OPEN_DEFAULT || c == CMD_CHOOSE_DEFAULT ||
                          c == CMD_OPEN_PAINT || c == CMD_OPEN_MUSIC || c == CMD_OPEN_VIDEO ||
                          c == CMD_EXTRACT_HERE || c == CMD_EXTRACT_TO || c == CMD_COMPRESS ||
                          c == CMD_INSTALL_APP || c == CMD_TERMINAL))
        return false;
    switch (c) {
    case CMD_OPEN:          return app.selected > 0;
    case CMD_OPEN_NOTEPAD:  return app.selected == 1 && kind != KIND_FOLDER && !app.in_trash;
    case CMD_OPEN_IMGVIEW:
    case CMD_OPEN_PAINT:    return app.selected == 1 && kind == KIND_IMAGE && !app.in_trash;
    case CMD_OPEN_MUSIC:    return app.selected == 1 && kind == KIND_AUDIO && !app.in_trash;
    case CMD_OPEN_VIDEO:    return app.selected == 1 && kind == KIND_VIDEO && !app.in_trash;
    case CMD_OPEN_DEFAULT:  return app.selected == 1 && kind != KIND_FOLDER &&
                                   kind != KIND_SHORTCUT && kind != KIND_PROGRAM && !app.in_trash;
    case CMD_CHOOSE_DEFAULT: return !files_standalone();
    case CMD_OPEN_WINDOW:   return app.selected == 1 && kind == KIND_FOLDER && !files_standalone();
    case CMD_OPEN_LOCATION: return app.selected == 1 && app.list.virtual_view;
    case CMD_NEW_FOLDER:
    case CMD_NEW_FILE:      return folder_view && !app.read_only && !app.in_trash;
    case CMD_CUT:           return app.selected > 0 && !app.in_trash &&
                                   (!folder_view || !app.read_only);
    case CMD_COPY:          return app.selected > 0;
    case CMD_PASTE:         return folder_view && !app.read_only && !app.in_trash &&
                                   (app.scene || clipboard_has(CLIPBOARD_FILES));
    case CMD_PASTE_INTO:    return folder_view && !app.read_only && !app.in_trash &&
                                   app.selected == 1 && kind == KIND_FOLDER &&
                                   (app.scene || clipboard_has(CLIPBOARD_FILES));
    case CMD_RENAME:        return app.selected == 1 && !app.in_trash &&
                                   (!folder_view || !app.read_only);
    case CMD_TRASH:         return app.selected > 0 && !app.in_trash && app.trash[0] != '\0' &&
                                   (!folder_view || !app.read_only);
    case CMD_DELETE:        return app.selected > 0 && (!folder_view || !app.read_only);
    case CMD_RESTORE:       return app.selected > 0 && app.in_trash &&
                                   strcmp(app.list.path, app.trash_files) == 0;
    case CMD_EMPTY_TRASH:   return app.trash[0] != '\0' && app.trash_full;
    case CMD_STAR:          return app.selected > 0 && !app.in_trash;
    case CMD_CREATE_SHORTCUT: return app.selected > 0 && !app.in_trash && folder_view;
    case CMD_SHORTCUT_DESKTOP: return app.selected > 0 && !app.in_trash && home_folder(path) == 0;
    case CMD_SHORTCUT_TARGET: return app.selected == 1 && kind == KIND_SHORTCUT && !app.in_trash;
    case CMD_COPY_PATH:     return app.selected > 0 || folder_view;
    case CMD_SELECT_ALL:
    case CMD_INVERT_SELECTION: return app.list.count > 0;
    case CMD_EXTRACT_HERE:  return extract_here_possible();
    case CMD_EXTRACT_TO:    return (selection_archive_actions() & ARCHIVE_EXTRACT) != 0;
    case CMD_COMPRESS:      return (selection_archive_actions() & ARCHIVE_COMPRESS) != 0;
    case CMD_INSTALL_APP:   return (selection_archive_actions() & ARCHIVE_INSTALL) != 0;
    case CMD_REFRESH:       return true;
    case CMD_UNDO:          return undos.count > 0;
    case CMD_REDO:          return redos.count > 0;
    case CMD_PROPERTIES:    return app.selected > 0 || folder_view;
    case CMD_TERMINAL:      terminal_folder(path); return terminal_possible(path);
    case CMD_VIEW_LIST:
    case CMD_VIEW_ICONS:    return app.mode != MODE_COMPUTER;
    case CMD_SORT_NAME: case CMD_SORT_DATE: case CMD_SORT_TYPE: case CMD_SORT_SIZE:
    case CMD_SORT_DESCENDING:
        return app.mode != MODE_RECENT && app.mode != MODE_COMPUTER;
    case CMD_COUNT:         break;
    }
    return false;
}

/* Is a program among the selection (Open would run it)? */
static bool selection_has_program(void)
{
    /* Open opens each selected item (K552): is one of them a program -
     * by its place in /bin, or by what it holds (an ELF file named
     * notes.txt runs too, open_program_for)? This only greys the menu and
     * marks the command for kui; open_selected checks again when it runs. */
    return selection_runs_programs();
}

/*
 * What only the person may do (AGENTS.md, TOOLKIT.md section 9): what
 * can't be taken back (deleting, emptying the Trash - and moving to the
 * Trash, which removes from where it was), running programs (opening a
 * program, a terminal, installing an app), and handing things to another
 * account (pasting into a folder that is theirs). An agent's press of
 * these is refused by kui with the reason; the work checks again.
 */
bool command_person_only(enum command c)
{
    switch (c) {
    case CMD_TRASH:
    case CMD_DELETE:
    case CMD_EMPTY_TRASH:
    case CMD_TERMINAL:
    case CMD_INSTALL_APP:
        return true;
    case CMD_OPEN:
        return selection_has_program();
    case CMD_PASTE:
    case CMD_PASTE_INTO:
        return app.foreign;
    case CMD_UNDO:
        return undo_trashes(&undos);
    case CMD_REDO:
        return undo_trashes(&redos);
    default:
        return false;
    }
}

bool command_run(enum command c)
{
    char path[FILE_PATH_MAX];
    switch (c) {
    case CMD_OPEN:
        /* Several selected: each is opened, as Explorer does (K552). */
        open_selected();
        break;
    case CMD_OPEN_NOTEPAD:
    case CMD_OPEN_IMGVIEW:
    case CMD_OPEN_PAINT:
    case CMD_OPEN_MUSIC:
    case CMD_OPEN_VIDEO:
        if (primary_path(path)) {
            remember_recent(path);
            launch(c == CMD_OPEN_NOTEPAD ? "notepad" : c == CMD_OPEN_PAINT ? "paint"
                   : c == CMD_OPEN_MUSIC ? "music" : c == CMD_OPEN_VIDEO ? "video" : "imgview",
                   path, path_name(path));
        }
        break;
    case CMD_OPEN_DEFAULT:
        open_selected();                /* one file: with its default app */
        break;
    case CMD_CHOOSE_DEFAULT:
        launch("settings", "apps/defaults", "Settings");
        break;
    case CMD_OPEN_WINDOW:
        if (primary_path(path))
            launch("files", path, path_name(path));
        break;
    case CMD_OPEN_LOCATION:
        if (primary_path(path))
            navigate(path, true);       /* a file: its folder, with it selected */
        break;
    case CMD_CREATE_SHORTCUT:   create_shortcuts(false); break;
    case CMD_SHORTCUT_DESKTOP:  create_shortcuts(true); break;
    case CMD_SHORTCUT_TARGET:
        if (primary_path(path))
            show_shortcut_target(path);
        break;
    case CMD_NEW_FOLDER:    new_item(true); break;
    case CMD_NEW_FILE:      new_item(false); break;
    case CMD_CUT:
        if (app.selected > 0 && (app.mode != MODE_FOLDER || can_change_here()))
            clipboard_set(true);
        break;
    case CMD_COPY:          if (app.selected > 0) clipboard_set(false); break;
    case CMD_PASTE_INTO:
        if (!command_enabled(CMD_PASTE_INTO) || !primary_path(path)) {
            set_status("Select one folder to paste into.", false);
            break;
        }
        __attribute__((fallthrough));   /* the same checks, into that folder */
    case CMD_PASTE:
        if (foreign_refused())
            break;
        if (app.as_root && !app.scene) {
            struct clipboard_info info;
            int ierr = clipboard_info(&info);
            if (paste_refused_as_root(ierr, &info, 0)) {
                dialog_message("Can't paste", PASTE_AS_ROOT_REFUSED ".");
                break;
            }
        }
        if (!clipboard_has(CLIPBOARD_FILES))
            set_status("The clipboard holds no files: select some and press Ctrl+C first.",
                       false);
        else {
            pending_paste = true;
            pending_paste_agent = app.agent;
            strlcpy(pending_paste_folder, app.list.path, sizeof pending_paste_folder);
            strlcpy(pending_paste_into, c == CMD_PASTE_INTO ? path : "",
                    sizeof pending_paste_into);
        }
        break;
    case CMD_RENAME:        rename_item(); break;
    case CMD_TRASH:         trash_selected(); break;
    case CMD_DELETE:        delete_selected(); break;
    case CMD_RESTORE:       restore_selected(); break;
    case CMD_EMPTY_TRASH:   empty_trash(); break;
    case CMD_STAR:          star_selected(); break;
    case CMD_COPY_PATH:     copy_path(); break;
    case CMD_UNDO:          undo_run(&undos, ROLE_UNDO); break;
    case CMD_REDO:          undo_run(&redos, ROLE_REDO); break;
    case CMD_SELECT_ALL:
        for (size_t k = 0; k < app.list.count; k++)
            set_selected((long)k, true);
        break;
    case CMD_REFRESH:       reload(NULL, 0); set_status("Refreshed.", false); break;
    case CMD_PROPERTIES:
        /* The selected item's (the focused one of several), else the
         * folder's own. */
        if (!primary_path(path))
            strlcpy(path, app.list.path, sizeof path);
        if (path[0] == '/')
            show_properties(path);
        break;
    case CMD_TERMINAL:
        if (agent_refused("opening a terminal"))
            break;
        terminal_folder(path);
        open_terminal(path);
        break;
    case CMD_VIEW_LIST:     set_view(false); break;
    case CMD_VIEW_ICONS:    set_view(true); break;
    case CMD_SORT_NAME:     sort_by(SORT_NAME, false); break;
    case CMD_SORT_DATE:     sort_by(SORT_DATE, false); break;
    case CMD_SORT_TYPE:     sort_by(SORT_TYPE, false); break;
    case CMD_SORT_SIZE:     sort_by(SORT_SIZE, false); break;
    case CMD_SORT_DESCENDING:
        app.descending = !app.descending;
        resort();
        break;
    case CMD_INVERT_SELECTION:
        for (size_t k = 0; k < app.list.count; k++)
            set_selected((long)k, !app.list.items[k].selected);
        break;
    case CMD_EXTRACT_HERE:  kondensar_extract(true); break;
    case CMD_EXTRACT_TO:    kondensar_extract(false); break;
    case CMD_COMPRESS:      kondensar_compress(); break;
    case CMD_INSTALL_APP:
        if (!agent_refused("installing an app"))
            install_app();
        break;
    case CMD_COUNT:         return false;
    }
    return true;
}

/* ------------------------------------------------------ context menus -- */

/* Menu actions: the commands, and a few for the sidebar's places. */
enum {
    ACTION_PLACE_OPEN = CMD_COUNT, ACTION_PLACE_WINDOW, ACTION_PLACE_PROPERTIES,
    ACTION_PLACE_TERMINAL, ACTION_PLACE_UNSTAR, ACTION_PLACE_EMPTY_TRASH, ACTION_CARD_OPEN,
    ACTION_EJECT, ACTION_MOUNT,
};
static char menu_place[FILE_PATH_MAX];     /* the place right-clicked */
static char menu_device[16];               /* ...when it is not mounted */

static void menu_action(int action)
{
    switch (action) {
    case ACTION_PLACE_OPEN:
    case ACTION_CARD_OPEN:       navigate(menu_place, true); return;
    case ACTION_PLACE_WINDOW:    launch("files", menu_place, path_name(menu_place)); return;
    case ACTION_PLACE_PROPERTIES: show_properties(menu_place); return;
    case ACTION_PLACE_TERMINAL:
        if (!agent_refused("opening a terminal"))
            open_terminal(menu_place);
        return;
    case ACTION_PLACE_UNSTAR:
        set_starred(menu_place, false);
        load_places();
        if (app.mode == MODE_STARRED)
            reload(NULL, 0);
        set_status("Unstarred.", false);
        return;
    case ACTION_PLACE_EMPTY_TRASH: empty_trash(); return;
    case ACTION_EJECT:           eject_drive(menu_place); return;
    case ACTION_MOUNT:           mount_drive(menu_device); return;
    default:
        break;
    }
    if (action >= 0 && action < CMD_COUNT && command_enabled((enum command)action))
        command_run((enum command)action);
}

static struct menu_item command_item(enum command c, const char *shortcut)
{
    return (struct menu_item){ .label = command_label(c), .shortcut = shortcut, .action = (int)c,
                               .enabled = command_enabled(c),
                               .person_only = command_person_only(c) };
}

static const struct menu_item separator = { .label = NULL, .action = -1 };

static struct menu_item place_item(const char *label, int action, bool enabled)
{
    return (struct menu_item){ .label = label, .action = action, .enabled = enabled };
}

/* A command's item with its icon (enum kui_mark). */
static struct menu_item marked(enum command c, const char *shortcut, uint8_t mark)
{
    struct menu_item it = command_item(c, shortcut);
    it.mark = mark;
    return it;
}

/* Submenus must outlive menu_show(): they live here. */
static struct menu_item open_with_items[8], sort_items[6], view_items[2], new_items[2];

static int fill_sort_menu(void)
{
    static const enum command keys[4] = { CMD_SORT_NAME, CMD_SORT_DATE, CMD_SORT_TYPE,
                                          CMD_SORT_SIZE };
    for (int k = 0; k < 4; k++) {
        sort_items[k] = command_item(keys[k], NULL);
        sort_items[k].checked = app.sort == (enum sort_key)k;
    }
    sort_items[4] = separator;
    sort_items[5] = command_item(CMD_SORT_DESCENDING, NULL);
    sort_items[5].checked = app.descending;
    return 6;
}

static void fill_view_menu(void)
{
    view_items[0] = command_item(CMD_VIEW_ICONS, NULL);
    view_items[0].checked = app.icons;
    view_items[1] = command_item(CMD_VIEW_LIST, NULL);
    view_items[1].checked = !app.icons;
}

/* The menu for the selected item(s), or - nothing selected - for the
 * folder shown, at (x, y) (pixels). */
void open_context_menu(int32_t x, int32_t y)
{
    struct menu_item items[24];
    struct menu_tool tools[MENU_TOOLS_MAX];
    int n = 0, tool_count = 0;
    if (app.mode == MODE_COMPUTER)
        return;
    long i = primary_item();
    static char name[FILE_NAME_MAX + 16];
    if (app.selected > 0 && app.in_trash) {
        items[n] = marked(CMD_RESTORE, NULL, KUI_MARK_UNDO);
        items[n++].bold = true;
        items[n++] = separator;
        items[n++] = marked(CMD_COPY, "Ctrl+C", KUI_MARK_COPY);
        items[n++] = marked(CMD_COPY_PATH, NULL, KUI_MARK_PATH);
        items[n++] = separator;
        items[n] = marked(CMD_DELETE, "Delete", KUI_MARK_TRASH);
        items[n++].danger = true;
        items[n++] = separator;
        items[n++] = marked(CMD_PROPERTIES, "Alt+Enter", KUI_MARK_PROPERTIES);
    } else if (app.selected > 0 && i >= 0) {
        /* The owner's design (25 December 2026): a tool row, then the
         * items in the reference's order, each with its icon. */
        enum item_kind kind = (enum item_kind)app.list.items[i].kind;
        static const struct { enum command c; uint8_t mark; const char *name; } row[] = {
            { CMD_CUT, KUI_MARK_CUT, "Cut (Ctrl+X)" }, { CMD_COPY, KUI_MARK_COPY, "Copy (Ctrl+C)" },
            { CMD_PASTE_INTO, KUI_MARK_PASTE, "Paste into this folder" },
            { CMD_RENAME, KUI_MARK_RENAME, "Rename (F2)" },
            { CMD_TRASH, KUI_MARK_TRASH, "Move to Trash (Delete)" },
        };
        for (size_t k = 0; k < sizeof row / sizeof row[0]; k++)
            if (row[k].c != CMD_PASTE_INTO || kind == KIND_FOLDER)
                tools[tool_count++] = (struct menu_tool){ row[k].mark, row[k].name, (int)row[k].c,
                                                      command_enabled(row[k].c),
                                                      command_person_only(row[k].c) };
        items[n] = marked(CMD_OPEN, "Enter", KUI_MARK_OPEN);
        items[n++].bold = true;
        if (kind == KIND_FOLDER) {
            items[n++] = marked(CMD_OPEN_WINDOW, NULL, KUI_MARK_LIST);
        } else {
            /* The person's default app for the type first (Settings >
             * Apps > Default apps), the built-in ones that open the kind
             * (the default's own entry not twice), then a way to choose. */
            int k = 0;
            static char default_label[96];
            char default_program[FILE_PATH_MAX] = "";
            char path[FILE_PATH_MAX];
            if (command_enabled(CMD_OPEN_DEFAULT) && primary_path(path)) {
                struct open_command cmd;
                open_command_for(path, kind, &cmd);
                if (!cmd.runs_itself) {
                    struct default_choice choice;
                    default_app_read(cmd.type, &choice);
                    if (cmd.fell_back)
                        choice.kind = DC_BUILTIN;
                    char title[64];
                    default_choice_title(cmd.type, &choice, title, sizeof title);
                    snprintf(default_label, sizeof default_label, "%s (default)", title);
                    strlcpy(default_program, cmd.program, sizeof default_program);
                    open_with_items[k] = command_item(CMD_OPEN_DEFAULT, NULL);
                    open_with_items[k++].label = default_label;
                }
            }
            static const struct { enum command c; const char *program; } builtins[] = {
                { CMD_OPEN_NOTEPAD, "notepad" }, { CMD_OPEN_IMGVIEW, "imgview" },
                { CMD_OPEN_PAINT, "paint" }, { CMD_OPEN_MUSIC, "music" },
                { CMD_OPEN_VIDEO, "video" },
            };
            for (size_t b = 0; b < sizeof builtins / sizeof builtins[0]; b++) {
                bool fits = builtins[b].c == CMD_OPEN_NOTEPAD ||
                            ((builtins[b].c == CMD_OPEN_IMGVIEW || builtins[b].c == CMD_OPEN_PAINT) &&
                             kind == KIND_IMAGE) ||
                            (builtins[b].c == CMD_OPEN_MUSIC && kind == KIND_AUDIO) ||
                            (builtins[b].c == CMD_OPEN_VIDEO && kind == KIND_VIDEO);
                if (fits && strcmp(builtins[b].program, default_program) != 0)
                    open_with_items[k++] = command_item(builtins[b].c, NULL);
            }
            open_with_items[k++] = command_item(CMD_CHOOSE_DEFAULT, NULL);
            items[n] = marked(CMD_OPEN_NOTEPAD, NULL, KUI_MARK_LIST);
            items[n].label = "Open with";
            items[n].enabled = app.selected == 1;
            items[n].submenu = open_with_items;
            items[n++].submenu_count = k;
        }
        if (app.list.virtual_view)
            items[n++] = marked(CMD_OPEN_LOCATION, NULL, KUI_MARK_FOLDER);
        if (kind == KIND_SHORTCUT)
            items[n++] = marked(CMD_SHORTCUT_TARGET, NULL, KUI_MARK_FOLDER);
        /* Kondensar: extract an archive, install an app, compress anything. */
        unsigned archive = selection_archive_actions();
        if (archive & ARCHIVE_EXTRACT) {
            items[n++] = marked(CMD_EXTRACT_HERE, NULL, KUI_MARK_ARCHIVE);
            items[n++] = marked(CMD_EXTRACT_TO, NULL, KUI_MARK_ARCHIVE);
        }
        if (archive & ARCHIVE_INSTALL)
            items[n++] = marked(CMD_INSTALL_APP, NULL, KUI_MARK_ARCHIVE);
        if (archive & ARCHIVE_COMPRESS)
            items[n++] = marked(CMD_COMPRESS, NULL, KUI_MARK_ARCHIVE);
        items[n++] = marked(CMD_COPY_PATH, NULL, KUI_MARK_PATH);
        items[n++] = marked(CMD_PROPERTIES, "Alt+Enter", KUI_MARK_PROPERTIES);
        if (kind == KIND_FOLDER) {
            items[n++] = separator;
            items[n++] = marked(CMD_TERMINAL, NULL, KUI_MARK_TERMINAL);
        }
        items[n++] = separator;
        items[n++] = marked(CMD_CREATE_SHORTCUT, NULL, KUI_MARK_SHORTCUT);
        items[n++] = marked(CMD_SHORTCUT_DESKTOP, NULL, KUI_MARK_DESKTOP);
        items[n] = marked(CMD_STAR, "Ctrl+D", KUI_MARK_STAR);
        items[n++].label = selection_all_starred() ? "Unstar" : "Star";
    } else {
        /* The folder's own menu: View, Sort by, Refresh | Paste, Undo,
         * New | Open in Terminal, Properties. */
        fill_view_menu();
        items[n] = marked(CMD_VIEW_ICONS, NULL, KUI_MARK_GRID);
        items[n].label = "View";
        items[n].submenu = view_items;
        items[n++].submenu_count = 2;
        if (app.mode != MODE_RECENT) {
            int k = fill_sort_menu();
            items[n] = marked(CMD_SORT_NAME, NULL, KUI_MARK_SORT);
            items[n].label = "Sort by";
            items[n].submenu = sort_items;
            items[n++].submenu_count = k;
        }
        items[n++] = marked(CMD_REFRESH, "F5", KUI_MARK_REFRESH);
        items[n++] = separator;
        bool here = !app.list.virtual_view && !app.in_trash;
        if (here)
            items[n++] = marked(CMD_PASTE, "Ctrl+V", KUI_MARK_PASTE);
        const char *undo = undo_label(), *redo = redo_label();
        if (undo != NULL) {
            items[n] = marked(CMD_UNDO, "Ctrl+Z", KUI_MARK_UNDO);
            items[n++].label = undo;
        }
        if (redo != NULL) {
            items[n] = marked(CMD_REDO, "Ctrl+Y", 0);
            items[n++].label = redo;
        }
        if (here) {
            new_items[0] = marked(CMD_NEW_FOLDER, "Ctrl+Shift+N", KUI_MARK_FOLDER);
            new_items[0].label = "Folder";
            new_items[1] = marked(CMD_NEW_FILE, NULL, KUI_MARK_FILE);
            new_items[1].label = "Text file";
            items[n] = marked(CMD_NEW_FOLDER, NULL, KUI_MARK_NEW);
            items[n].label = "New";
            items[n].enabled = new_items[0].enabled || new_items[1].enabled;
            items[n].submenu = new_items;
            items[n++].submenu_count = 2;
        }
        if (app.in_trash) {
            items[n++] = separator;
            items[n] = command_item(CMD_EMPTY_TRASH, NULL);
            items[n].mark = KUI_MARK_TRASH;
            items[n++].danger = true;
        } else if (app.mode == MODE_FOLDER) {
            items[n++] = separator;
            items[n++] = marked(CMD_TERMINAL, NULL, KUI_MARK_TERMINAL);
            items[n++] = marked(CMD_PROPERTIES, "Alt+Enter", KUI_MARK_PROPERTIES);
        }
    }
    if (app.selected == 1 && i >= 0)
        snprintf(name, sizeof name, "Menu of %s", item_name(&app.list, &app.list.items[i]));
    else if (app.selected > 1)
        snprintf(name, sizeof name, "Menu of %lu items", (unsigned long)app.selected);
    else
        strlcpy(name, "Menu of this folder", sizeof name);
    menu_show_tools(x, y, tools, tool_count, items, n, menu_action, name);
}

/* A drive's "Eject" / "Unmount" item, if it may be taken away. */
static bool add_eject_item(struct menu_item *items, int *n, const struct volume *v)
{
    enum drive_action a = drive_action_for(v, app.is_root);
    if (a == DRIVE_KEEP)
        return false;
    items[(*n)++] = place_item(a == DRIVE_EJECT ? "Eject" : "Unmount", ACTION_EJECT, true);
    return true;
}

/* The menu of a drive that is not mounted: all it can do is mount. */
static void open_offline_menu(const struct volume *v, int32_t x, int32_t y)
{
    strlcpy(menu_device, v->device, sizeof menu_device);
    struct menu_item items[1] = { place_item("Mount", ACTION_MOUNT, true) };
    items[0].bold = true;
    menu_show(x, y, items, 1, menu_action, "Menu of a drive that is not mounted");
}

void open_place_menu(int place, int32_t x, int32_t y)
{
    if (place < 0 || place >= app.place_count)
        return;
    const struct place *p = &app.places[place];
    const struct volume *v = p->kind == PLACE_DRIVE && p->volume >= 0 &&
                             p->volume < app.volume_count ? &app.volumes[p->volume] : NULL;
    if (v != NULL && v->offline) {
        open_offline_menu(v, x, y);
        return;
    }
    strlcpy(menu_place, p->path, sizeof menu_place);
    bool real = p->path[0] == '/';
    struct menu_item items[12];
    int n = 0;
    items[n] = place_item("Open", ACTION_PLACE_OPEN, true);
    items[n++].bold = true;
    if (real) {
        items[n++] = place_item("Open in new window", ACTION_PLACE_WINDOW, !files_standalone());
        items[n] = place_item("Open terminal here", ACTION_PLACE_TERMINAL,
                              terminal_possible(menu_place));
        items[n++].person_only = true;
    }
    if (p->kind == PLACE_BOOKMARK) {
        items[n++] = separator;
        items[n++] = place_item("Unstar", ACTION_PLACE_UNSTAR, true);
    }
    if (p->kind == PLACE_TRASH) {
        items[n++] = separator;
        items[n] = place_item("Empty Trash", ACTION_PLACE_EMPTY_TRASH, app.trash_full);
        items[n].danger = true;
        items[n++].person_only = true;
    }
    if (v != NULL) {
        items[n++] = separator;
        if (!add_eject_item(items, &n, v))
            n--;                        /* no separator for nothing */
    }
    if (real && p->kind != PLACE_TRASH) {
        items[n++] = separator;
        items[n++] = place_item("Properties", ACTION_PLACE_PROPERTIES, true);
    }
    static char name[96];
    snprintf(name, sizeof name, "Menu of %s", p->label);
    menu_show(x, y, items, n, menu_action, name);
}

void open_card_menu(int card, int32_t x, int32_t y)
{
    if (card < 0 || card >= app.volume_count)
        return;
    const struct volume *v = &app.volumes[card];
    if (v->offline) {
        open_offline_menu(v, x, y);
        return;
    }
    strlcpy(menu_place, v->path, sizeof menu_place);
    struct menu_item items[8];
    int n = 0;
    items[n] = place_item("Open", ACTION_CARD_OPEN, true);
    items[n++].bold = true;
    items[n++] = place_item("Open in new window", ACTION_PLACE_WINDOW, !files_standalone());
    items[n] = place_item("Open terminal here", ACTION_PLACE_TERMINAL,
                          terminal_possible(menu_place));
    items[n++].person_only = true;
    items[n++] = separator;
    if (add_eject_item(items, &n, v))
        items[n++] = separator;
    items[n++] = place_item("Properties", ACTION_PLACE_PROPERTIES, true);
    static char name[96];
    snprintf(name, sizeof name, "Menu of %s", v->name);
    menu_show(x, y, items, n, menu_action, name);
}

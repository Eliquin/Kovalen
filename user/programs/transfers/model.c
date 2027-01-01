/*
 * model.c - the Transfers window's state, and talking to transferk
 * (transfers.h has the picture and the rules). Nothing here draws: the
 * self-test drives it through a fake service.
 *
 * WHAT IS READ, AND HOW OFTEN. transferk sends progress events (at most
 * TX_PROGRESS_HZ a second a job) to the window's port; the window watches
 * it (kui_watch) and, when something came, reads the jobs (TX_LIST) and
 * the chosen job's files in sight (TX_FILES from the first row in sight,
 * at most TW_ROWS_MAX) - at most every TW_TICK_MS, and every TW_IDLE_MS
 * when nothing came. A job with files waiting for a decision also has
 * them counted by reason (TX_ITEMS, at most TW_GROUP_PAGES pages: past
 * that the count says "or more"). Nothing is kept of a job but what the
 * service says: the window never guesses a state.
 *
 * THE CHOSEN JOB stays chosen when its state changes: the window follows
 * it to its new section (a job that finishes moves to History under the
 * person's eyes, not away from them). If it goes (forgotten), the first
 * job of the section is chosen.
 */
#include "transfers.h"
#include "transfer/policy.h"
#include "transfer/sumlist.h"

static uint64_t now_ms(struct transfers *t)
{
    return t->io.now_ms(t->io.user);
}

void tw_notice(struct transfers *t, bool error, const char *format, ...)
{
    va_list args;
    va_start(args, format);
    vsnprintf(t->notice, sizeof t->notice, format, args);
    va_end(args);
    t->notice_error = error;
}

/* A refusal, in the service's words and with the rule's name. */
static void refused(struct transfers *t, int err, const struct tx_reply *r, const char *what)
{
    static const char *const rules[] = {
        [TX_RULE_NOT_YOURS] = "not yours", [TX_RULE_AGENT] = "the person's to decide", [TX_RULE_GRANTS] = "outside the agent's grants",
        [TX_RULE_BAD_MESSAGE] = "bad request", [TX_RULE_BAD_PATH] = "bad path",
        [TX_RULE_INTO_ITSELF] = "into itself", [TX_RULE_TOO_MANY] = "too many",
        [TX_RULE_NO_JOB] = "no such job or file", [TX_RULE_NOT_NOW] = "not now",
        [TX_RULE_NOT_ALLOWED] = "not offered", [TX_RULE_NO_HELLO] = "not connected",
        [TX_RULE_TRASH] = "your Trash only", [TX_RULE_FOLDERS] = "one job per folder",
        [TX_RULE_UNDO] = "undo",
    };
    _Static_assert(sizeof rules / sizeof rules[0] == TX_RULE_LAST + 1, "a rule without a name");
    const char *rule = r->rule < sizeof rules / sizeof rules[0] ? rules[r->rule] : NULL;
    if (r->text[0] != '\0' && rule != NULL)
        tw_notice(t, true, "%s: %s (rule: %s)", what, r->text, rule);
    else
        tw_notice(t, true, "%s: %s.", what, error_name(err));
}

enum tw_section tw_section_of(const struct tx_job_record *job)
{
    switch (job->state) {
    case TX_RUNNING: return TW_RUNNING;
    case TX_WAITING:
    case TX_ASKING:  return TW_WAITING;
    case TX_QUEUED:
    case TX_PAUSED:  return TW_QUEUED;
    default:         return TW_HISTORY;
    }
}

uint32_t tw_section_count(const struct transfers *t, enum tw_section s)
{
    uint32_t n = 0;
    for (uint32_t i = 0; i < t->count; i++)
        n += tw_section_of(&t->jobs[i]) == s;
    return n;
}

const struct tx_job_record *tw_section_job(const struct transfers *t, enum tw_section s,
                                           uint32_t index)
{
    for (uint32_t i = 0; i < t->count; i++)
        if (tw_section_of(&t->jobs[i]) == s && index-- == 0)
            return &t->jobs[i];
    return NULL;
}

const struct tx_job_record *tw_chosen(const struct transfers *t)
{
    for (uint32_t i = 0; i < t->count; i++)
        if (t->jobs[i].job == t->chosen)
            return &t->jobs[i];
    return NULL;
}

static void forget_rows(struct transfers *t)
{
    t->rows_first = t->rows_count = 0;
    t->want_first = 0;
    t->rows_ended = false;
    memset(&t->head, 0, sizeof t->head);
    t->group_count = 0;
    t->groups_more = false;
}

void tw_choose_section(struct transfers *t, enum tw_section s)
{
    if (s >= TW_SECTIONS)
        return;
    t->section = s;
    const struct tx_job_record *first = tw_section_job(t, s, 0);
    uint64_t id = first != NULL ? first->job : 0;
    if (id != t->chosen) {
        t->chosen = id;
        forget_rows(t);
    }
    t->next_refresh_ms = 0;
}

void tw_choose_job(struct transfers *t, uint64_t id)
{
    if (id != t->chosen) {
        t->chosen = id;
        forget_rows(t);
    }
    const struct tx_job_record *job = tw_chosen(t);
    if (job != NULL)
        t->section = tw_section_of(job);
    t->next_refresh_ms = 0;
}

void tw_set_filter(struct transfers *t, uint8_t filter)
{
    if (filter > TW_FILTER_LAST || filter == t->filter)
        return;
    t->filter = filter;
    t->rows_first = t->rows_count = t->want_first = 0;
    t->next_refresh_ms = 0;
}

void tw_init(struct transfers *t, const struct tw_io *io)
{
    memset(t, 0, sizeof *t);
    t->io = *io;
    t->watch_handle = -1;
    t->timer = -1;
    snprintf(t->problem, sizeof t->problem, "Connecting to the transfer service...");
}

void tw_free(struct transfers *t)
{
    if (t->connected)
        t->io.disconnect(t->io.user);
    t->connected = false;
    t->watch_handle = -1;
}

static void lost(struct transfers *t, int err)
{
    t->io.disconnect(t->io.user);
    t->connected = false;
    t->watch_handle = -1;
    t->count = 0;
    forget_rows(t);
    snprintf(t->problem, sizeof t->problem,
             "The transfer service stopped (%s). Its jobs are safe; trying again...",
             error_name(err));
    t->next_connect_ms = now_ms(t) + TW_RECONNECT_MS;
}

/* TX_LIST: every job. False if the service went. */
static bool read_jobs(struct transfers *t)
{
    struct tx_job_record *jobs = NULL;
    uint32_t count = 0;
    struct tx_reply r;
    int err = t->io.list(t->io.user, &jobs, &count, &r);
    if (err < 0) {
        free(jobs);
        lost(t, err);
        return false;
    }
    if (count > TX_JOBS_MAX)
        count = TX_JOBS_MAX;
    memcpy(t->jobs, jobs, (size_t)count * sizeof *jobs);
    for (uint32_t i = 0; i < count; i++) {
        t->jobs[i].title[sizeof t->jobs[i].title - 1] = '\0';
        t->jobs[i].text[sizeof t->jobs[i].text - 1] = '\0';
        t->jobs[i].dest[sizeof t->jobs[i].dest - 1] = '\0';
    }
    t->count = count;
    free(jobs);
    const struct tx_job_record *chosen = tw_chosen(t);
    if (chosen != NULL) {
        t->section = tw_section_of(chosen);     /* follow it */
    } else {
        if (t->chosen == 0 && tw_section_count(t, t->section) == 0)
            for (int s = 0; s < TW_SECTIONS; s++)
                if (tw_section_count(t, (enum tw_section)s) > 0) {
                    t->section = (enum tw_section)s;
                    break;
                }
        const struct tx_job_record *first = tw_section_job(t, t->section, 0);
        t->chosen = first != NULL ? first->job : 0;
        forget_rows(t);
    }
    return true;
}

static uint32_t filtered_total(const struct transfers *t)
{
    return t->filter == TX_FILTER_LEFT ? t->head.left
         : t->filter == TX_FILTER_ASIDE ? t->head.aside : t->head.all;
}

/* TX_FILES: the chosen job's rows from want_first on. */
static bool read_rows(struct transfers *t)
{
    const struct tx_job_record *job = tw_chosen(t);
    if (job == NULL || tw_section_of(job) == TW_HISTORY) {
        t->rows_count = 0;
        t->rows_ended = job != NULL;
        return true;
    }
    struct tx_file_record *rows = NULL;
    struct tx_files_head head;
    uint32_t next;
    struct tx_reply r;
    int err = t->io.files(t->io.user, job->job, t->want_first, t->filter, &head, &rows, &next,
                          &r);
    if (err == -EINVAL && r.rule == TX_RULE_NOT_NOW) {
        free(rows);
        t->rows_count = 0;
        t->rows_ended = true;               /* it has just ended */
        return true;
    }
    if (err < 0) {
        free(rows);
        if (err == -ENOENT)                 /* forgotten meanwhile */
            return true;
        lost(t, err);
        return false;
    }
    uint32_t n = head.count < TW_ROWS_MAX ? head.count : TW_ROWS_MAX;
    memcpy(t->rows, rows, (size_t)n * sizeof *rows);
    free(rows);
    t->head = head;
    t->rows_first = t->want_first;
    t->rows_count = n;
    t->rows_ended = false;
    /* The list got shorter (files done under a filter): from the top. */
    if (n == 0 && t->want_first > 0 && t->want_first >= filtered_total(t)) {
        t->want_first = 0;
        return read_rows(t);
    }
    return true;
}

/* TX_ITEMS: the waiting files counted by reason. */
static bool read_groups(struct transfers *t)
{
    const struct tx_job_record *job = tw_chosen(t);
    t->group_count = 0;
    t->groups_more = false;
    if (job == NULL || job->items_aside == 0 || tw_section_of(job) == TW_HISTORY)
        return true;
    uint64_t id = job->job;
    uint32_t from = 0;
    for (int page = 0; page < TW_GROUP_PAGES; page++) {
        struct tx_item_record *items = NULL;
        uint32_t count = 0, next = 0;
        struct tx_reply r;
        int err = t->io.items(t->io.user, id, from, &items, &count, &next, &r);
        if (err < 0) {
            free(items);
            if (err == -ENOENT || (err == -EINVAL && r.rule == TX_RULE_NOT_NOW))
                return true;
            lost(t, err);
            return false;
        }
        for (uint32_t i = 0; i < count; i++) {
            uint8_t reason = items[i].reason;
            if (reason == TJ_REASON_NONE || reason > TJ_REASON_MAX)
                continue;
            uint32_t g = 0;
            while (g < t->group_count && t->groups[g].reason != reason)
                g++;
            if (g == t->group_count)
                t->groups[t->group_count++] = (struct tw_group){ reason, 0, 0 };
            t->groups[g].count++;
            for (uint8_t d = TJ_DECIDE_RETRY; d <= TJ_DECIDE_MAX; d++)
                if (tp_decision_allowed((enum tj_reason)reason, items[i].kind,
                                        tp_seen_kind(items[i].seen_kind, items[i].kind),
                                        (enum tj_decision)d))
                    t->groups[g].allowed |= (uint8_t)(1u << d);
        }
        free(items);
        if (next == 0)
            return true;
        from = next;
    }
    t->groups_more = true;
    return true;
}

/* TX_LEFT (TR5): what the chosen ended undo left as it was, or the files
 * of an ended check not as its list says, read once (an ended job doesn't
 * change), at most TW_LEFT_MAX. */
static bool read_left(struct transfers *t)
{
    const struct tx_job_record *job = tw_chosen(t);
    if (job == NULL || (job->undoes == 0 && job->op != TJ_CHECK) || job->items_left == 0 ||
        tw_section_of(job) != TW_HISTORY || t->left_job == job->job)
        return true;
    t->left_count = 0;
    t->left_more = false;
    uint32_t from = 0;
    do {
        struct tx_item_record *items = NULL;
        uint32_t count = 0, next = 0;
        struct tx_reply r;
        int err = t->io.left(t->io.user, job->job, from, &items, &count, &next, &r);
        if (err < 0) {
            free(items);
            if (err == -ENOENT || err == -EINVAL || err == -ENOMEM)
                return true;            /* (asked again at the next look) */
            lost(t, err);
            return false;
        }
        for (uint32_t i = 0; i < count; i++) {
            if (t->left_count == TW_LEFT_MAX) {
                t->left_more = true;
                break;
            }
            t->left[t->left_count] = items[i];
            t->left[t->left_count].path[sizeof items[i].path - 1] = '\0';
            t->left_count++;
        }
        free(items);
        from = t->left_more ? 0 : next;
    } while (from != 0);
    t->left_job = job->job;
    return true;
}

static void refresh(struct transfers *t)
{
    if (read_jobs(t) && read_rows(t) && read_groups(t))
        read_left(t);
    bool busy = false;
    for (uint32_t i = 0; i < t->count; i++)
        busy |= t->jobs[i].state == TX_RUNNING;
    t->last_refresh_ms = now_ms(t);
    t->next_refresh_ms = t->last_refresh_ms + (busy ? TW_TICK_MS : TW_IDLE_MS);
}

bool tw_tick(struct transfers *t, bool force)
{
    uint64_t now = now_ms(t);
    if (!t->connected) {
        if (now < t->next_connect_ms)
            return false;
        int handle = -1;
        int err = t->io.connect(t->io.user, &handle);
        if (err < 0) {
            snprintf(t->problem, sizeof t->problem,
                     err == -EAGAIN ? "The transfer service is starting..."
                                    : "The transfer service can't be reached (%s); trying "
                                      "again...", error_name(err));
            t->next_connect_ms = now + TW_RECONNECT_MS;
            return true;
        }
        t->connected = true;
        t->watch_handle = handle;
        t->problem[0] = '\0';
        force = true;
    }
    int events = t->io.poll(t->io.user);
    if (events < 0) {
        lost(t, events);
        return true;
    }
    /* Read again: when asked, when the rows in sight are not the ones
     * held, when due, or when the service told something (at most every
     * TW_TICK_MS: progress comes up to TX_PROGRESS_HZ a job). */
    bool rows_moved = t->want_first != t->rows_first;
    bool told = events > 0 && now >= t->last_refresh_ms + TW_TICK_MS;
    if (!force && !rows_moved && !told && now < t->next_refresh_ms)
        return false;
    refresh(t);
    return true;
}

const struct tx_file_record *tw_row(const struct transfers *t, uint32_t row)
{
    if (row < t->rows_first || row - t->rows_first >= t->rows_count)
        return NULL;
    return &t->rows[row - t->rows_first];
}

/* ------------------------------------------------------------ buttons -- */

static int after(struct transfers *t, int err, const struct tx_reply *r, const char *what)
{
    if (err < 0)
        refused(t, err, r, what);
    else
        t->notice[0] = '\0';
    if (t->connected)
        refresh(t);
    return err;
}

bool tw_pressed_on_shown(struct transfers *t, const char *action)
{
    const struct tx_job_record *job = tw_chosen(t);
    if (job != NULL && job->job == t->viewed_job)
        return true;
    tw_notice(t, true, "%s: the window moved on to another job before the press was "
                       "handled. Nothing was done; press again.", action);
    return false;
}

int tw_pause_resume(struct transfers *t, bool resume)
{
    const struct tx_job_record *job = tw_chosen(t);
    if (job == NULL)
        return -ENOENT;
    /* The button's word, not a toggle from the state seen now (audit 17
     * L2): a job that resumed by itself is not paused by "Resume". */
    if (resume != (job->state == TX_PAUSED)) {
        tw_notice(t, true, resume ? "Resume: the job is not paused any more. Nothing was done."
                                  : "Pause: the job is paused already. Nothing was done.");
        return -ESTALE;
    }
    uint16_t type = resume ? TX_RESUME : TX_PAUSE;
    struct tx_reply r = { 0 };
    int err = t->io.control(t->io.user, type, job->job, &r);
    return after(t, err, &r, type == TX_PAUSE ? "Pause" : "Resume");
}

int tw_answer(struct transfers *t, bool allow)
{
    t->ask = TW_ASK_NONE;
    const struct tx_job_record *job = tw_chosen(t);
    if (job == NULL)
        return -ENOENT;
    if (job->state != TX_ASKING) {
        tw_notice(t, true, "That job doesn't wait for your yes.");
        return -EINVAL;
    }
    uint64_t id = job->job;
    struct tx_reply r = { 0 };
    int err = t->io.control(t->io.user, allow ? TX_ALLOW : TX_DENY, id, &r);
    if (err < 0) {
        refused(t, err, &r, allow ? "Allow" : "Deny");
        if (t->connected)
            refresh(t);
        return err;
    }
    if (allow)
        tw_notice(t, false, "Allowed: job %llu goes in the queue.", (unsigned long long)id);
    else
        tw_notice(t, false, "Denied: job %llu won't run.", (unsigned long long)id);
    if (t->connected)
        refresh(t);
    return 0;
}

static const struct tx_job_record *asked_about(struct transfers *t, enum tw_ask what,
                                               const char *action, int *err);

int tw_cancel(struct transfers *t)
{
    /* "Keep what is done" is the Cancel question's answer: for the job it
     * was asked about only (audit 17 L2), as "Remove what it made" is. */
    int asked;
    const struct tx_job_record *job = asked_about(t, TW_ASK_CANCEL, "Cancel", &asked);
    if (job == NULL)
        return asked;
    struct tx_reply r = { 0 };
    int err = t->io.control(t->io.user, TX_CANCEL, job->job, &r);
    return after(t, err, &r, "Cancel");
}

/* ------------------------------------------------------- undo (TR5) -- */

static void count_text(uint64_t n, char *out, size_t size);
static const char *verb(uint8_t op, uint32_t flags, int form);

bool tw_can_undo(const struct tx_job_record *job)
{
    return job != NULL && (job->history & TX_HISTORY_UNDOABLE) && job->undone_by == 0;
}

bool tw_has_sums(const struct tx_job_record *job)
{
    /* A copy reads every file it places; a move across disks too (one on
     * one disk is a rename and has none: transferk then says so). */
    return job != NULL && tw_section_of(job) == TW_HISTORY && job->undoes == 0 &&
           job->items_done > 0 &&
           (job->op == TJ_COPY ||
            (job->op == TJ_MOVE && !(job->flags & (TJ_TRASH | TJ_RESTORE))));
}

void tw_ask(struct transfers *t, enum tw_ask what)
{
    const struct tx_job_record *job = tw_chosen(t);
    t->ask = job != NULL ? what : TW_ASK_NONE;
    t->ask_job = job != NULL ? job->job : 0;
}

/* The job a question was asked about, if it is still the one chosen: a
 * destructive answer goes to that job only, never to one chosen since
 * (the fresh review of TR5: the answer went to whatever was chosen). */
static const struct tx_job_record *asked_about(struct transfers *t, enum tw_ask what,
                                               const char *action, int *err)
{
    enum tw_ask asked = t->ask;
    uint64_t about = t->ask_job;
    t->ask = TW_ASK_NONE;
    const struct tx_job_record *job = tw_chosen(t);
    *err = job == NULL ? -ENOENT : 0;
    if (job != NULL && (asked != what || about != job->job)) {
        tw_notice(t, true, "%s: the question was about another job. Ask again.", action);
        *err = -ESTALE;
    }
    return *err == 0 ? job : NULL;
}

int tw_cancel_remove(struct transfers *t)
{
    int asked;
    const struct tx_job_record *job = asked_about(t, TW_ASK_CANCEL, "Cancel and remove", &asked);
    if (job == NULL)
        return asked;
    struct tx_reply r = { 0 };
    int err = t->io.control(t->io.user, TX_CANCEL_REMOVE, job->job, &r);
    return after(t, err, &r, "Cancel and remove");
}

int tw_check(struct transfers *t, const char *path)
{
    /* The names in a list are relative to the folder it is in. */
    char folder[TJ_PATH_MAX];
    size_t len = strlen(path), cut = len;
    while (cut > 0 && path[cut - 1] != '/')
        cut--;
    if (path[0] != '/' || len >= sizeof folder || cut <= 1 || cut == len) {
        tw_notice(t, true, "Check a folder: a list in a folder is needed (not one in \"/\").");
        return -EINVAL;
    }
    memcpy(folder, path, cut - 1);
    folder[cut - 1] = '\0';
    uint64_t job = 0;
    struct tx_reply r = { 0 };
    int err = t->io.check(t->io.user, path, folder, &job, &r);
    if (err == 0)
        tw_notice(t, false, "Checking %s against %s: job %llu, in Running.", folder,
                  path + cut, (unsigned long long)job);
    else
        refused(t, err, &r, "Check a folder");
    if (t->connected)
        refresh(t);
    return err;
}

int tw_undo(struct transfers *t)
{
    int asked;
    const struct tx_job_record *job = asked_about(t, TW_ASK_UNDO, "Undo", &asked);
    if (job == NULL)
        return asked;
    struct tx_reply r = { 0 };
    int err = t->io.control(t->io.user, TX_UNDO, job->job, &r);
    if (err == 0)
        tw_notice(t, false, "Undoing it: the undo is job %llu, in Running.",
                  (unsigned long long)r.job);
    if (err < 0)
        refused(t, err, &r, "Undo");
    if (t->connected)
        refresh(t);
    return err;
}

void tw_ask_text(const struct transfers *t, char *out, size_t size)
{
    const struct tx_job_record *job = tw_chosen(t);
    out[0] = '\0';
    if (job == NULL || t->ask == TW_ASK_NONE || t->ask_job != job->job)
        return;
    char n[24];
    count_text(job->items_done, n, sizeof n);
    const char *items = job->items_done == 1 ? "item" : "items";
    if (t->ask == TW_ASK_CANCEL) {
        snprintf(out, size, "Cancel this %s? What is done can stay, or what it made so far "
                            "can be removed (a file changed since is left).",
                 verb(job->op, job->flags, 1));
    } else if (job->op == TJ_COPY) {
        snprintf(out, size, "Undo this copy? The %s %s it made are deleted; the originals "
                            "stay where they are. A copy you changed since is left as it is, "
                            "and a file it replaced comes back from the Trash.", n, items);
    } else if (job->flags & TJ_TRASH) {
        snprintf(out, size, "Undo this Move to Trash? The %s %s go back to where they were. "
                            "One whose name is taken there now is left in the Trash.", n, items);
    } else {
        snprintf(out, size, "Undo this move? The %s %s go back to where they came from. One "
                            "you changed since, or whose old name is taken now, is left where "
                            "it is.", n, items);
    }
}

void tw_sums_name(const struct tx_job_record *job, char *out, size_t size)
{
    /* The title as a name: no slashes or control characters, not empty. */
    size_t n = 0;
    for (const char *p = job->title; *p != '\0' && n + 7 < size && n < 64; p++)
        out[n++] = (*p == '/' || (unsigned char)*p < 0x20) ? '_' : *p;
    while (n > 0 && (out[n - 1] == ' ' || out[n - 1] == '.'))
        n--;
    if (n == 0 || (n == 1 && out[0] == '.') || (n == 2 && out[0] == '.' && out[1] == '.'))
        n = (size_t)snprintf(out, size, "checksums");
    snprintf(out + n, size - n, ".b2sum");
}

int tw_write_sums(struct transfers *t, uint64_t job,
                  int (*write)(void *ctx, const void *data, size_t size), void *ctx)
{
    enum { CHUNK = 16384 };
    _Static_assert(TL_LINE_MAX < CHUNK, "a line fits in the buffer");
    char *buf = malloc(CHUNK);
    if (buf == NULL)
        return -ENOMEM;
    size_t used = 0;
    uint32_t from = 0;
    int lines = 0, err = 0;
    do {
        struct tx_sum_record *sums = NULL;
        uint32_t count = 0, next = 0;
        struct tx_reply r;
        err = t->io.sums(t->io.user, job, from, &sums, &count, &next, &r);
        if (err < 0) {
            refused(t, err, &r, "Save checksums");
            break;
        }
        for (uint32_t i = 0; i < count && err == 0; i++) {
            char line[TL_LINE_MAX];
            sums[i].path[sizeof sums[i].path - 1] = '\0';
            int n = tl_line(sums[i].sum, sums[i].path, line, sizeof line);
            if (n < 0)
                continue;
            if (used + (size_t)n > CHUNK) {
                err = write(ctx, buf, used);
                used = 0;
            }
            if (err == 0) {
                memcpy(buf + used, line, (size_t)n);   /* (a line fits: TL_LINE_MAX < CHUNK) */
                used += (size_t)n;
                lines++;
            }
        }
        free(sums);
        from = next;
    } while (from != 0 && err == 0);
    if (err == 0 && used > 0)
        err = write(ctx, buf, used);
    free(buf);
    if (err == 0 && lines == 0) {
        tw_notice(t, true, "This job has no checksums: a move on one disk renames, and reads "
                           "no file.");
        return -ENOENT;
    }
    return err < 0 ? err : lines;
}

int tw_forget(struct transfers *t)
{
    const struct tx_job_record *job = tw_chosen(t);
    if (job == NULL)
        return -ENOENT;
    struct tx_reply r = { 0 };
    int err = t->io.control(t->io.user, TX_FORGET, job->job, &r);
    return after(t, err, &r, "Remove from the history");
}

const struct tx_file_record *tw_row_of_item(const struct transfers *t, uint32_t item)
{
    for (uint32_t i = 0; i < t->rows_count; i++)
        if (t->rows[i].item == item)
            return &t->rows[i];
    return NULL;
}

bool tw_row_offers(const struct tx_file_record *f, uint32_t msg, uint8_t what)
{
    if (f->kind == TJ_DIR)
        return false;
    if (msg == MSG_DECIDE) {
        uint8_t d[TW_ROW_DECISIONS];
        int k = tw_row_decisions(f, d, TW_ROW_DECISIONS);
        for (int i = 0; i < k; i++)
            if (d[i] == what)
                return true;
        return false;
    }
    if (msg != MSG_FILE_ACT)
        return false;
    switch (what) {
    case TX_FILE_STOP: return f->state == TJ_WAITING && f->current;
    case TX_FILE_SKIP: return f->state == TJ_WAITING;
    case TX_FILE_LAST: return f->state == TJ_WAITING && !f->current && !f->later;
    case TX_FILE_UNDO: return f->done == (TJ_DONE_SKIPPED | TJ_DONE_BY_YOU);
    default:           return false;
    }
}

/* The file a press named, still in sight and still offering that button
 * (audit 17 M2): else a notice, and nothing is sent. */
static const struct tx_file_record *pressed_file(struct transfers *t, uint32_t item,
                                                 uint32_t msg, uint8_t what, const char *word,
                                                 int *err)
{
    const struct tx_file_record *f = tw_row_of_item(t, item);
    if (f == NULL) {
        tw_notice(t, true, "%s: that file is no longer in sight (the list moved). Nothing was "
                           "done; find it and press again.", word);
        *err = -ESTALE;
        return NULL;
    }
    if (!tw_row_offers(f, msg, what)) {
        char state[64];
        tw_file_state(t, f, state, sizeof state);
        tw_notice(t, true, "%s: %s is \"%s\" now. Nothing was done.", word, f->name, state);
        *err = -ESTALE;
        return NULL;
    }
    *err = 0;
    return f;
}

int tw_file_act(struct transfers *t, uint32_t item, uint8_t action)
{
    static const char *const words[] = { [TX_FILE_STOP] = "Stop", [TX_FILE_SKIP] = "Skip",
                                         [TX_FILE_LAST] = "Last", [TX_FILE_UNDO] = "Undo" };
    const char *word = action <= TX_FILE_ACTION_MAX && action > 0 ? words[action] : "That";
    const struct tx_job_record *job = tw_chosen(t);
    if (job == NULL)
        return -ENOENT;
    /* Item numbers are the job's own: a press drawn for another job must
     * not reach this one's file of the same number (audit 17 review L-1,
     * K1694). */
    if (!tw_pressed_on_shown(t, word))
        return -ESTALE;
    int err;
    const struct tx_file_record *f = pressed_file(t, item, MSG_FILE_ACT, action, word, &err);
    if (f == NULL)
        return err;
    struct tx_reply r = { 0 };
    err = t->io.file_act(t->io.user, job->job, f->item, action, &r);
    return after(t, err, &r, word);
}

int tw_decide(struct transfers *t, uint32_t item, uint8_t decision)
{
    const struct tx_job_record *job = tw_chosen(t);
    if (job == NULL)
        return -ENOENT;
    if (!tw_pressed_on_shown(t, tw_decision_word(decision)))
        return -ESTALE;                 /* drawn for another job (K1694) */
    int err;
    const struct tx_file_record *f = pressed_file(t, item, MSG_DECIDE, decision,
                                                  tw_decision_word(decision), &err);
    if (f == NULL)
        return err;
    struct tx_reply r = { 0 };
    err = t->io.decide(t->io.user, job->job, f->item, decision, &r);
    return after(t, err, &r, tw_decision_word(decision));
}

int tw_decide_all(struct transfers *t, uint8_t reason, uint8_t decision)
{
    const struct tx_job_record *job = tw_chosen(t);
    if (job == NULL)
        return -ENOENT;
    if (!tw_pressed_on_shown(t, tw_decision_word(decision)))
        return -ESTALE;                 /* drawn for another job (K1694) */
    /* By reason, not by the group's place: the groups are counted again
     * at each refresh (audit 17 M2). */
    const struct tw_group *g = NULL;
    for (uint32_t i = 0; i < t->group_count; i++)
        if (t->groups[i].reason == reason)
            g = &t->groups[i];
    if (g == NULL || decision > TJ_DECIDE_MAX || !(g->allowed & (1u << decision))) {
        tw_notice(t, true, "%s for all: no file waits for that decision any more. Nothing was "
                           "done.", tw_decision_word(decision));
        return -ESTALE;
    }
    struct tx_reply r = { 0 };
    int err = t->io.decide_all(t->io.user, job->job, reason, decision, &r);
    return after(t, err, &r, tw_decision_word(decision));
}

/* -------------------------------------------------------------- words -- */

/* 1,240 */
static void count_text(uint64_t n, char *out, size_t size)
{
    char digits[24];
    int len = snprintf(digits, sizeof digits, "%llu", (unsigned long long)n);
    size_t at = 0;
    for (int i = 0; i < len && at + 2 < size; i++) {
        if (i > 0 && (len - i) % 3 == 0)
            out[at++] = ',';
        out[at++] = digits[i];
    }
    out[at] = '\0';
}

void tw_size_text(uint64_t bytes, char *out, size_t size)
{
    static const char *const units[] = { "bytes", "KB", "MB", "GB", "TB" };
    if (bytes < 1000) {
        snprintf(out, size, "%llu %s", (unsigned long long)bytes, bytes == 1 ? "byte" : "bytes");
        return;
    }
    /* Tenths of a unit, in whole numbers (no floating point needed). */
    int unit = 0;
    uint64_t value = bytes;
    while (value >= 1000 * 1000 && unit < 3) {
        value /= 1000;
        unit++;
    }
    uint64_t tenths = (value * 10 + 500) / 1000;
    unit++;
    if (tenths >= 100 || tenths % 10 == 0)
        snprintf(out, size, "%llu %s", (unsigned long long)((tenths + 5) / 10), units[unit]);
    else
        snprintf(out, size, "%llu.%llu %s", (unsigned long long)(tenths / 10),
                 (unsigned long long)(tenths % 10), units[unit]);
}

/* 0 ing, 1 plain, 2 done. An undo says so (TR5): removing a copy, moving
 * back and restoring are all "undo" to the person; the put-back after an
 * undo of a copy is a Restore of an undo's ("Putting back"). */
static const char *verb(uint8_t op, uint32_t flags, int form)
{
    static const char *const words[7][3] = {
        { "Copying", "copy", "Copied" },
        { "Moving", "move", "Moved" },
        { "Deleting", "delete", "Deleted" },
        { "Restoring", "restore", "Restored" },
        { "Undoing", "undo", "Undone:" },
        { "Putting back", "put back", "Put back" },
        { "Checking", "check", "Checked" },
    };
    int o = op == TJ_MOVE ? 1 : op == TJ_DELETE ? 2 : op == TJ_CHECK ? 6 : 0;
    if (op == TJ_MOVE && (flags & TJ_RESTORE))
        o = (flags & TJ_UNDO) ? 5 : 3;
    else if (flags & TJ_UNDO)
        o = 4;
    return words[o][form];
}

void tw_job_title(const struct tx_job_record *job, char *out, size_t size)
{
    char n[24];
    count_text(job->items_total, n, sizeof n);
    const char *items = job->items_total == 1 ? "item" : "items";
    switch (job->state) {
    case TX_RUNNING:
        snprintf(out, size, "%s %s %s", verb(job->op, job->flags, 0), n, items);
        break;
    case TX_QUEUED:
        snprintf(out, size, "Waiting to %s %s %s", verb(job->op, job->flags, 1), n, items);
        break;
    case TX_PAUSED:
        snprintf(out, size, "Paused: %s %s %s", verb(job->op, job->flags, 1), n, items);
        break;
    case TX_WAITING:
        snprintf(out, size, "%u %s wait%s for you", job->items_aside,
                 job->items_aside == 1 ? "file" : "files", job->items_aside == 1 ? "s" : "");
        break;
    case TX_FINISHED:
        snprintf(out, size, "%s %s %s", verb(job->op, job->flags, 2), n, items);
        break;
    case TX_CANCELLED:
        snprintf(out, size, "Cancelled: %s %s %s", verb(job->op, job->flags, 1), n, items);
        break;
    case TX_ASKING:
        snprintf(out, size, "An agent asks to %s %s %s", verb(job->op, job->flags, 1), n, items);
        break;
    default:
        snprintf(out, size, "Failed: %s %s %s", verb(job->op, job->flags, 1), n, items);
        break;
    }
}

void tw_job_line(const struct tx_job_record *job, char *out, size_t size)
{
    int n;
    if (job->undoes != 0)
        n = snprintf(out, size, "Undoes job %llu \xC2\xB7 %s", (unsigned long long)job->undoes,
                     job->title);
    else if (job->op == TJ_DELETE)
        n = snprintf(out, size, "%s", job->title);
    else if (job->op == TJ_CHECK)
        n = snprintf(out, size, "%s against the list %s", job->title, job->dest);
    else
        n = snprintf(out, size, "From %s to %s", job->title, job->dest);
    if (n < 0 || (size_t)n >= size)
        return;
    if ((job->flags & TJ_VERIFY) && job->op != TJ_DELETE)
        n += snprintf(out + n, size - (size_t)n, " \xC2\xB7 verify on");
    if (n >= 0 && (size_t)n < size && job->agent != 0)
        n += snprintf(out + n, size - (size_t)n, " \xC2\xB7 asked by an agent");
    if (n >= 0 && (size_t)n < size && job->undone_by != 0)
        snprintf(out + n, size - (size_t)n, " \xC2\xB7 undone by job %llu",
                 (unsigned long long)job->undone_by);
}

static uint32_t percent(uint64_t done, uint64_t total)
{
    if (total == 0)
        return 0;
    uint64_t p = done >= total ? 100 : done * 100 / total;
    return (uint32_t)p;
}

void tw_job_status(const struct tx_job_record *job, char *out, size_t size)
{
    if (job->history & TX_HISTORY_REMOVE) {
        snprintf(out, size, "cancelling, then removing");
        return;
    }
    if (job->undone_by != 0) {
        snprintf(out, size, "undone");
        return;
    }
    switch (job->state) {
    case TX_RUNNING:
        snprintf(out, size, "%u%%", percent(job->bytes_done, job->bytes_total));
        return;
    case TX_QUEUED:    snprintf(out, size, "waits for its disk"); return;
    case TX_PAUSED:    snprintf(out, size, "%s", job->text[0] ? job->text : "paused"); return;
    case TX_WAITING:   snprintf(out, size, "%u wait for you", job->items_aside); return;
    case TX_FINISHED:  snprintf(out, size, "finished"); return;
    case TX_CANCELLED: snprintf(out, size, "cancelled"); return;
    case TX_ASKING:    snprintf(out, size, "waits for your yes"); return;
    default:           snprintf(out, size, "failed"); return;
    }
}

void tw_time_left(const struct tx_job_record *job, char *out, size_t size)
{
    if (job->state != TX_RUNNING) {
        snprintf(out, size, "\xE2\x80\x94");                    /* an em dash */
        return;
    }
    if (job->bytes_per_s == 0 || job->bytes_total == 0) {
        snprintf(out, size, "working it out");
        return;
    }
    uint64_t left = job->bytes_total > job->bytes_done ? job->bytes_total - job->bytes_done : 0;
    uint64_t s = (left + job->bytes_per_s - 1) / job->bytes_per_s;
    if (s < 60)
        snprintf(out, size, "about %llu s", (unsigned long long)(s < 1 ? 1 : s));
    else if (s < 3600)
        snprintf(out, size, "about %llu min", (unsigned long long)((s + 30) / 60));
    else
        snprintf(out, size, "about %llu h %llu min", (unsigned long long)(s / 3600),
                 (unsigned long long)(s % 3600 / 60));
}

static const char *error_words(int error)
{
    switch (error) {
    case EACCES:
    case EPERM:     return "no access";
    case ENOSPC:    return "the disk is full";
    case EROFS:     return "the disk is read-only";
    case EIO:       return "the disk failed to read or write";
    case ENAMETOOLONG: return "the name is too long";
    case ENOENT:    return "not there";
    default:        return error_name(-error);
    }
}

static const char *reason_short(uint8_t reason, int error)
{
    switch (reason) {
    case TJ_REASON_CONFLICT:  return "same name there";
    case TJ_REASON_ERROR:     return error_words(error);
    case TJ_REASON_RETRIES:   return "failed three times";
    case TJ_REASON_TOO_BIG:   return "too big for that disk";
    case TJ_REASON_GONE:      return "gone from where it was";
    case TJ_REASON_SAME_NAME: return "two get one name";
    case TJ_REASON_BAD_NAME:  return "name not allowed there";
    case TJ_REASON_UNREAD:    return "folder couldn't be read";
    case TJ_REASON_STOPPED:   return "stopped by you";
    case TJ_REASON_CHANGED:   return "changed since the job";
    case TJ_REASON_NOT_EMPTY: return "holds things the job didn't make";
    case TJ_REASON_DIFFERS:   return "not as the list says";
    default:                  return "waits for you";
    }
}

enum tw_tone tw_file_state(const struct transfers *t, const struct tx_file_record *f,
                           char *out, size_t size)
{
    const struct tx_job_record *job = tw_chosen(t);
    uint8_t op = job != NULL ? job->op : TJ_COPY;
    uint32_t flags = job != NULL ? job->flags : 0;
    switch (f->state) {
    case TJ_WAITING:
        if (f->current) {
            if (job != NULL && job->current == f->item && job->current_size > 0)
                snprintf(out, size, "%s \xC2\xB7 %u%%", verb(op, flags, 0),
                         percent(job->current_done, job->current_size));
            else
                snprintf(out, size, "%s", verb(op, flags, 0));
            return TW_TONE_PLAIN;
        }
        snprintf(out, size, f->later ? "Last in the queue" : "In the queue");
        return TW_TONE_QUIET;
    case TJ_ASIDE:
        if (f->reason == TJ_REASON_STOPPED) {
            snprintf(out, size, "Stopped by you");
            return TW_TONE_WARN;
        }
        snprintf(out, size, "Set aside: %s", reason_short(f->reason, f->error));
        return TW_TONE_WARN;
    default:
        break;
    }
    if (f->done == (TJ_DONE_SKIPPED | TJ_DONE_BY_YOU)) {
        snprintf(out, size, "Skipped by you");
        return TW_TONE_QUIET;
    }
    if ((flags & TJ_UNDO) && (f->done & TJ_DONE_SKIPPED) && f->reason != TJ_REASON_NONE) {
        /* An undo left it as it was (TR5): the person should know. */
        snprintf(out, size, "Left: %s", reason_short(f->reason, f->error));
        return TW_TONE_WARN;
    }
    if (op == TJ_CHECK) {
        /* A check's result: as the list says, or not (or missing). */
        if (f->reason == TJ_REASON_GONE)
            snprintf(out, size, "Missing");
        else if (f->reason != TJ_REASON_NONE)
            snprintf(out, size, "Not as the list says");
        else
            snprintf(out, size, f->kind == TJ_DIR ? "Checked" : "As the list says");
        return f->reason != TJ_REASON_NONE ? TW_TONE_WARN : TW_TONE_GOOD;
    }
    if (f->done & TJ_DONE_SKIPPED) {
        snprintf(out, size, "Skipped");
        return TW_TONE_QUIET;
    }
    if (f->done & TJ_DONE_DELETED)
        snprintf(out, size, "Deleted");
    else if (f->done & TJ_DONE_MOVED)
        snprintf(out, size, "Moved");
    else if (f->done & TJ_DONE_REPLACED)
        snprintf(out, size, "%s, replaced", verb(op, flags, 2));
    else if (f->done & TJ_DONE_FOUND)
        snprintf(out, size, "Already there");
    else if (f->kind == TJ_DIR && (f->done & TJ_DONE_MERGED))
        snprintf(out, size, "Merged");
    else
        snprintf(out, size, "%s%s", verb(op, flags, 2),
                 job != NULL && (job->flags & TJ_VERIFY) && f->kind == TJ_FILE ? ", verified"
                                                                               : "");
    return TW_TONE_GOOD;
}

const uint8_t *tw_decision_order(uint8_t reason)
{
    /* A name conflict is settled by keeping both or replacing (a retry
     * finds the same file there); anything else is first retried. */
    static const uint8_t conflict[TW_DECISIONS] = { TJ_DECIDE_KEEP_BOTH, TJ_DECIDE_REPLACE,
                                                    TJ_DECIDE_SKIP, TJ_DECIDE_RETRY };
    static const uint8_t other[TW_DECISIONS] = { TJ_DECIDE_RETRY, TJ_DECIDE_KEEP_BOTH,
                                                 TJ_DECIDE_REPLACE, TJ_DECIDE_SKIP };
    return reason == TJ_REASON_CONFLICT ? conflict : other;
}

int tw_row_decisions(const struct tx_file_record *f, uint8_t *out, int max)
{
    const uint8_t *order = tw_decision_order(f->reason);
    int n = 0;
    if (f->state != TJ_ASIDE)
        return 0;
    for (size_t i = 0; i < TW_DECISIONS && n < max; i++)
        if (tp_decision_allowed((enum tj_reason)f->reason, f->kind,
                                tp_seen_kind(f->seen_kind, f->kind),
                                (enum tj_decision)order[i]))
            out[n++] = order[i];
    return n;
}

const char *tw_decision_word(uint8_t decision)
{
    switch (decision) {
    case TJ_DECIDE_RETRY:         return "Retry";
    case TJ_DECIDE_REPLACE:       return "Replace";
    case TJ_DECIDE_KEEP_BOTH:     return "Keep both";
    case TJ_DECIDE_SKIP:          return "Skip";
    case TJ_DECIDE_REPLACE_OLDER: return "Replace older";
    default:                      return "Decide";
    }
}

void tw_group_text(const struct tw_group *g, char *out, size_t size)
{
    char n[24];
    count_text(g->count, n, sizeof n);
    const char *files = g->count == 1 ? "file" : "files";
    switch (g->reason) {
    case TJ_REASON_CONFLICT:
        snprintf(out, size, "%s %s %s the same name there", n, files,
                 g->count == 1 ? "has" : "have");
        return;
    case TJ_REASON_STOPPED:
        snprintf(out, size, "%s %s stopped by you", n, files);
        return;
    default:
        snprintf(out, size, "%s %s set aside: %s", n, files, reason_short(g->reason, 0));
        return;
    }
}
